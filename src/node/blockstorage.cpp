// Copyright (c) 2011-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <node/blockstorage.h>

#include <node/finality_pin.h>

#include <arith_uint256.h>
#include <chain.h>
#include <consensus/block_codec.h>
#include <consensus/boundary.h>
#include <consensus/era.h>
#include <consensus/params.h>
#include <legacy/codec.h>
#include <crypto/hex_base.h>
#include <dbwrapper.h>
#include <flatfile.h>
#ifdef B3_REGTEST_SETTLEMENT
#include <flowmesh2/verify/regtest_checkpoint.h>
#endif
#include <hash.h>
#include <kernel/blockmanager_opts.h>
#include <kernel/chainparams.h>
#include <kernel/messagestartchars.h>
#include <kernel/notifications_interface.h>
#include <kernel/types.h>
#include <legacy/consensus.h>
#include <modern/mpa.h>
#include <modern/pos.h>
#include <modern/pos_v1.h>
#include <pow.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <random.h>
#include <serialize.h>
#include <signet.h>
#include <streams.h>
#include <sync.h>
#include <tinyformat.h>
#include <uint256.h>
#include <undo.h>
#include <util/check.h>
#include <util/expected.h>
#include <util/fs.h>
#include <util/fs_helpers.h>
#include <util/log.h>
#include <util/obfuscation.h>
#include <util/overflow.h>
#include <util/readwritefile.h>
#include <util/result.h>
#include <util/signalinterrupt.h>
#include <util/strencodings.h>
#include <util/syserror.h>
#include <util/time.h>
#include <util/translation.h>
#include <validation.h>

#include <algorithm>
#include <cerrno>
#include <compare>
#include <cstddef>
#include <cstdio>
#include <exception>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <stdexcept>
#include <system_error>
#include <unordered_map>

namespace kernel {
static constexpr uint8_t DB_BLOCK_FILES{'f'};
static constexpr uint8_t DB_BLOCK_INDEX{'b'};
static constexpr uint8_t DB_FLAG{'F'};
static constexpr uint8_t DB_REINDEX_FLAG{'R'};
static constexpr uint8_t DB_LAST_BLOCK{'l'};
// Versioned sidecar for the branch-local cumulative modern FN issuance count.
// Kept outside CDiskBlockIndex so existing block-index records remain readable.
static constexpr uint8_t DB_FN_POD_ISSUED_TOTAL{'N'};
// Keys used in previous version that might still be found in the DB:
// BlockTreeDB::DB_TXINDEX_BLOCK{'T'};
// BlockTreeDB::DB_TXINDEX{'t'}

namespace {

struct FnPodIssuedTotalKey {
    uint32_t height{0};
    uint256 block_hash{};

    FnPodIssuedTotalKey() = default;
    explicit FnPodIssuedTotalKey(const CBlockIndex& index)
        : height{static_cast<uint32_t>(index.nHeight)}, block_hash{index.GetBlockHash()}
    {
        assert(index.nHeight >= 0);
    }

    SERIALIZE_METHODS(FnPodIssuedTotalKey, obj)
    {
        uint8_t prefix{DB_FN_POD_ISSUED_TOTAL};
        READWRITE(prefix);
        if (prefix != DB_FN_POD_ISSUED_TOTAL) {
            throw std::ios_base::failure("invalid modern FN issuance sidecar key prefix");
        }
        READWRITE(obj.height, obj.block_hash);
    }
};

struct FnPodIssuedTotalDisk {
    static constexpr uint8_t FORMAT_VERSION{1};

    uint8_t version{FORMAT_VERSION};
    uint32_t issued_total{0};

    SERIALIZE_METHODS(FnPodIssuedTotalDisk, obj)
    {
        READWRITE(obj.version, obj.issued_total);
    }
};

} // namespace
// BlockTreeDB::ReadFlag("txindex")

bool BlockTreeDB::ReadBlockFileInfo(int nFile, CBlockFileInfo& info)
{
    return Read(std::make_pair(DB_BLOCK_FILES, nFile), info);
}

void BlockTreeDB::WriteReindexing(bool fReindexing)
{
    if (fReindexing) {
        Write(DB_REINDEX_FLAG, uint8_t{'1'});
    } else {
        Erase(DB_REINDEX_FLAG);
    }
}

void BlockTreeDB::ReadReindexing(bool& fReindexing)
{
    fReindexing = Exists(DB_REINDEX_FLAG);
}

bool BlockTreeDB::ReadLastBlockFile(int& nFile)
{
    return Read(DB_LAST_BLOCK, nFile);
}

void BlockTreeDB::WriteBatchSync(const std::vector<std::pair<int, const CBlockFileInfo*>>& fileInfo, int nLastFile, const std::vector<const CBlockIndex*>& blockinfo)
{
    CDBBatch batch(*this);
    for (const auto& [file, info] : fileInfo) {
        batch.Write(std::make_pair(DB_BLOCK_FILES, file), *info);
    }
    batch.Write(DB_LAST_BLOCK, nLastFile);
    for (const CBlockIndex* bi : blockinfo) {
        batch.Write(std::make_pair(DB_BLOCK_INDEX, bi->GetBlockHash()), CDiskBlockIndex{bi});
        if (bi->m_fn_pod_issued_total_known) {
            batch.Write(FnPodIssuedTotalKey{*bi},
                        FnPodIssuedTotalDisk{.issued_total = bi->m_fn_pod_issued_total});
        }
    }
    WriteBatch(batch, true);
}

void BlockTreeDB::WriteFlag(const std::string& name, bool fValue)
{
    Write(std::make_pair(DB_FLAG, name), fValue ? uint8_t{'1'} : uint8_t{'0'});
}

bool BlockTreeDB::ReadFlag(const std::string& name, bool& fValue)
{
    uint8_t ch;
    if (!Read(std::make_pair(DB_FLAG, name), ch)) {
        return false;
    }
    fValue = ch == uint8_t{'1'};
    return true;
}

bool BlockTreeDB::LoadBlockIndexGuts(const Consensus::Params& consensusParams, std::function<CBlockIndex*(const uint256&)> insertBlockIndex, const util::SignalInterrupt& interrupt)
{
    AssertLockHeld(::cs_main);
    std::unique_ptr<CDBIterator> pcursor(NewIterator());
    pcursor->Seek(std::make_pair(DB_BLOCK_INDEX, uint256()));

    // Load m_block_index
    while (pcursor->Valid()) {
        if (interrupt) return false;
        std::pair<uint8_t, uint256> key;
        if (pcursor->GetKey(key) && key.first == DB_BLOCK_INDEX) {
            CDiskBlockIndex diskindex;
            if (pcursor->GetValue(diskindex)) {
                // Construct block index object
                CBlockIndex* pindexNew = insertBlockIndex(diskindex.ConstructBlockHash(consensusParams));
                pindexNew->pprev          = insertBlockIndex(diskindex.hashPrev);
                pindexNew->nHeight        = diskindex.nHeight;
                pindexNew->nFile          = diskindex.nFile;
                pindexNew->nDataPos       = diskindex.nDataPos;
                pindexNew->nUndoPos       = diskindex.nUndoPos;
                pindexNew->nVersion       = diskindex.nVersion;
                pindexNew->hashMerkleRoot = diskindex.hashMerkleRoot;
                pindexNew->nTime          = diskindex.nTime;
                pindexNew->nBits          = diskindex.nBits;
                pindexNew->nNonce         = diskindex.nNonce;
                pindexNew->m_legacy_proof_of_stake = diskindex.m_legacy_proof_of_stake;
                pindexNew->m_legacy_stake_modifier_generated = diskindex.m_legacy_stake_modifier_generated;
                pindexNew->m_legacy_stake_modifier = diskindex.m_legacy_stake_modifier;
                pindexNew->m_legacy_hash_proof = diskindex.m_legacy_hash_proof;
                pindexNew->m_legacy_money_supply = diskindex.m_legacy_money_supply;
                pindexNew->m_legacy_fn_integrated = diskindex.m_legacy_fn_integrated;
                // The cached modern-PoS eligibility digest is the NEXT
                // height's seed: without it a restarted node can neither
                // produce nor connect further modern blocks ("modern-PoS
                // seed for the parent is unavailable"). It is persisted by
                // CDiskBlockIndex and must be restored here (found by the
                // multi-node finality soak's restart scenario).
                pindexNew->m_modern_pos_digest = diskindex.m_modern_pos_digest;
                pindexNew->nStatus        = diskindex.nStatus;
                pindexNew->nTx            = diskindex.nTx;

                pcursor->Next();
            } else {
                LogError("%s: failed to read value\n", __func__);
                return false;
            }
        } else {
            break;
        }
    }

    // Load the optional FN issuance sidecars only after every regular block
    // index entry has been materialized. Calling insertBlockIndex now therefore
    // returns the existing branch entry. Including the height in the sidecar
    // key lets us reject an orphan/stale record instead of accidentally
    // accepting a newly inserted default CBlockIndex.
    pcursor->Seek(DB_FN_POD_ISSUED_TOTAL);
    while (pcursor->Valid()) {
        if (interrupt) return false;

        uint8_t prefix{0};
        if (!pcursor->GetKey(prefix)) {
            LogError("%s: failed to read modern FN issuance sidecar key prefix\n", __func__);
            return false;
        }
        if (prefix != DB_FN_POD_ISSUED_TOTAL) break;

        FnPodIssuedTotalKey key;
        FnPodIssuedTotalDisk value;
        if (!pcursor->GetKey(key)) {
            LogError("%s: failed to read modern FN issuance sidecar key\n", __func__);
            return false;
        }
        if (!pcursor->GetValue(value)) {
            LogError("%s: failed to read modern FN issuance sidecar value for %s\n",
                     __func__, key.block_hash.ToString());
            return false;
        }
        if (value.version != FnPodIssuedTotalDisk::FORMAT_VERSION) {
            LogError("%s: unsupported modern FN issuance sidecar version %u for %s\n",
                     __func__, value.version, key.block_hash.ToString());
            return false;
        }

        CBlockIndex* pindex{insertBlockIndex(key.block_hash)};
        const bool is_loaded_genesis{
            key.height == 0 && key.block_hash == consensusParams.hashGenesisBlock};
        if (!pindex || pindex->nHeight < 0 ||
            static_cast<uint32_t>(pindex->nHeight) != key.height ||
            (key.height == 0 && !is_loaded_genesis)) {
            LogError("%s: modern FN issuance sidecar has no matching block-index entry: height=%u hash=%s\n",
                     __func__, key.height, key.block_hash.ToString());
            return false;
        }
        if (pindex->m_fn_pod_issued_total_known &&
            pindex->m_fn_pod_issued_total != value.issued_total) {
            LogError("%s: conflicting modern FN issuance sidecar for %s\n",
                     __func__, key.block_hash.ToString());
            return false;
        }
        pindex->m_fn_pod_issued_total = value.issued_total;
        pindex->m_fn_pod_issued_total_known = true;
        pcursor->Next();
    }

    return true;
}

std::string CBlockFileInfo::ToString() const
{
    return strprintf("CBlockFileInfo(blocks=%u, size=%u, heights=%u...%u, time=%s...%s)", nBlocks, nSize, nHeightFirst, nHeightLast, FormatISO8601Date(nTimeFirst), FormatISO8601Date(nTimeLast));
}
} // namespace kernel

namespace node {

bool CBlockIndexWorkComparator::operator()(const CBlockIndex* pa, const CBlockIndex* pb) const
{
    // First sort by most total work, ...
    if (pa->nChainWork > pb->nChainWork) return false;
    if (pa->nChainWork < pb->nChainWork) return true;

    // B3 modern-PoS fork choice (frozen V1 spec section 6), applied within
    // an equal-chainwork class when the modern-PoS rule set is configured.
    // Height decides first (rule 1; with the constant sentinel proof,
    // equal work normally implies equal height — this makes the order total
    // when it does not). For a same-height modern-PoS pair, the first
    // divergent blocks decide: the lower recovery round — equivalently the
    // lower timestamp delta from the shared fork parent, since timestamps
    // are exact — is the provably rarer eligibility and wins (rule 2);
    // equal rounds resolve by lower block hash (rule 3, V1 form). All keys
    // are immutable from header acceptance, so set ordering never mutates.
    if (m_params && m_params->legacy_b3coin && m_params->modern_pos) {
        if (pa->nHeight != pb->nHeight) return pa->nHeight < pb->nHeight;
        if (pa != pb && pa->pprev && pb->pprev &&
            Consensus::GetConsensusPhase(pa->nHeight, *m_params) ==
                Consensus::ConsensusPhase::MODERN_POS) {
            if (const CBlockIndex* fork{LastCommonAncestor(pa, pb)};
                fork && fork->nHeight < pa->nHeight) {
                const CBlockIndex* da{pa->GetAncestor(fork->nHeight + 1)};
                const CBlockIndex* db{pb->GetAncestor(fork->nHeight + 1)};
                if (da && db && da != db) {
                    if (da->nTime != db->nTime) return da->nTime > db->nTime;
                    const uint256 ha{da->GetBlockHash()};
                    const uint256 hb{db->GetBlockHash()};
                    if (ha != hb) return hb < ha;
                }
            }
        }
    }

    // ... then by earliest activatable time, ...
    if (pa->nSequenceId < pb->nSequenceId) return false;
    if (pa->nSequenceId > pb->nSequenceId) return true;

    // Use pointer address as tie breaker (should only happen with blocks
    // loaded from disk, as those share the same id: 0 for blocks on the
    // best chain, 1 for all others).
    if (pa < pb) return false;
    if (pa > pb) return true;

    // Identical blocks.
    return false;
}

bool CBlockIndexHeightOnlyComparator::operator()(const CBlockIndex* pa, const CBlockIndex* pb) const
{
    return pa->nHeight < pb->nHeight;
}

std::vector<CBlockIndex*> BlockManager::GetAllBlockIndices()
{
    AssertLockHeld(cs_main);
    std::vector<CBlockIndex*> rv;
    rv.reserve(m_block_index.size());
    for (auto& [_, block_index] : m_block_index) {
        rv.push_back(&block_index);
    }
    return rv;
}

CBlockIndex* BlockManager::LookupBlockIndex(const uint256& hash)
{
    AssertLockHeld(cs_main);
    BlockMap::iterator it = m_block_index.find(hash);
    return it == m_block_index.end() ? nullptr : &it->second;
}

const CBlockIndex* BlockManager::LookupBlockIndex(const uint256& hash) const
{
    AssertLockHeld(cs_main);
    BlockMap::const_iterator it = m_block_index.find(hash);
    return it == m_block_index.end() ? nullptr : &it->second;
}

namespace {
//! Off-anchor test shared by the legacy boundary X and the finality pin.
bool OffAnchor(const CBlockIndex& block, const CBlockIndex& anchor)
{
    if (block.nHeight <= anchor.nHeight) {
        // At or below the anchor a block is eligible only if it is on the
        // canonical prefix, i.e. it is the anchor itself or one of its ancestors.
        return anchor.GetAncestor(block.nHeight) != &block;
    }
    // Above the anchor a block is eligible only if it descends from it.
    return block.GetAncestor(anchor.nHeight) != &anchor;
}
} // namespace

bool BlockManager::IsAnchorIneligible(const CBlockIndex& block) const
{
    AssertLockHeld(cs_main);

    const Consensus::Params& params{GetConsensus()};
    const std::optional<int> final_height{Consensus::LegacyFinalHeight(params)};
    // Not classifiable unless both the boundary height H and the finalized
    // hash X are configured: without X there is no anchor to measure against.
    if (final_height && params.legacy_final_hash) {
        // X itself not in the index yet: the block's relationship to it is not
        // yet determined; it will be reclassified once X is known.
        if (const CBlockIndex* pindexX{LookupBlockIndex(*params.legacy_final_hash)}) {
            if (OffAnchor(block, *pindexX)) return true;
        }
    }
    // The modern finality pin: the same topological rule against the highest
    // certified checkpoint of this process (see RaiseFinalityAnchor).
    if (m_finality_anchor) {
        // Even before the pinned block has been downloaded, a complete
        // candidate at or above its height proves which hash it contains
        // there. Never activate a conflicting checkpoint as a pure extension.
        const auto& [height, hash]{*m_finality_anchor};
        if (block.nHeight >= height && block.GetAncestor(height)->GetBlockHash() != hash) return true;
        if (const CBlockIndex* pin{LookupBlockIndex(m_finality_anchor->second)}) {
            if (OffAnchor(block, *pin)) return true;
        }
    }
    return false;
}

bool BlockManager::HeaderForksOffFinalityPin(const CBlockIndex& prev, const uint256& hash, const CChain& active) const
{
    AssertLockHeld(cs_main);
    if (!m_finality_anchor) return false;
    const auto& [height, pin_hash]{*m_finality_anchor};
    if (prev.nHeight + 1 == height) return hash != pin_hash;
    if (prev.nHeight + 1 > height) return prev.GetAncestor(height)->GetBlockHash() != pin_hash;
    const CBlockIndex* pin{LookupBlockIndex(m_finality_anchor->second)};
    if (!pin) return false;
    if (active.Contains(pin)) {
        const CBlockIndex* fork{active.FindFork(&prev)};
        return fork && fork->nHeight < pin->nHeight;
    }
    // Below the pin, its indexed ancestry identifies the canonical prefix.
    if (prev.nHeight + 1 <= pin->nHeight) {
        return pin->GetAncestor(prev.nHeight + 1)->GetBlockHash() != hash;
    }
    return prev.GetAncestor(pin->nHeight) != pin;
}

fs::path BlockManager::FinalityPinPath() const
{
    return m_opts.blocks_dir / fs::u8path(FINALITY_PIN_FILENAME);
}

bool BlockManager::RaiseFinalityAnchor(const int height, const uint256& hash)
{
    AssertLockHeld(cs_main);
    if (m_finality_anchor && m_finality_anchor->first >= height) return true;
    // Persist immediately (atomic, fsync, rename-over): a later allowed reorg
    // may remove the certificate carrier, and a crash or restart must not
    // forget the pin. The file itself refuses to go backwards and refuses to
    // replace an invalid file. FAIL CLOSED: a node that cannot persist the
    // pin must not keep running as if it had -- a crash would forget
    // accepted finality.
    try {
        if (!WriteFinalityPin(FinalityPinPath(), m_opts.chainparams.MessageStart(), FinalityPin{height, hash})) {
            m_opts.notifications.fatalError(strprintf(
                _("Failed to persist the finality pin (checkpoint %d %s). See the log; restore or remove an invalid "
                  "%s only after deliberate operator review."),
                height, hash.ToString(), fs::PathToString(FinalityPinPath())));
            return false;
        }
    } catch (const std::runtime_error& error) {
        m_opts.notifications.fatalError(strprintf(_("Failed to persist the finality pin: %s"), error.what()));
        return false;
    }
    m_finality_anchor = std::make_pair(height, hash);
    return true;
}

static constexpr auto FM2_CHECKPOINT_AUTHORITY_FILENAME{"fm2-checkpoint-authority"};

bool BlockManager::RecordFm2CheckpointAuthority()
{
    AssertLockHeld(cs_main);
    if (m_fm2_checkpoint_authority_recorded) return true;
    const auto& authority{GetConsensus().fm2_regtest_checkpoint_authority};
    if (!authority || authority->IsNull() || GetParams().GetChainType() != ChainType::REGTEST) return false;

    const fs::path path{m_opts.blocks_dir / FM2_CHECKPOINT_AUTHORITY_FILENAME};
    const fs::path tmp{path + ".new"};
    try {
        AutoFile file{fsbridge::fopen(tmp, "wb")};
        if (file.IsNull()) throw std::runtime_error{"cannot open temporary record"};
        const std::string encoded{authority->GetHex() + "\n"};
        file.write(MakeByteSpan(encoded));
        if (!file.Commit() || file.fclose() != 0 || !RenameOver(tmp, path)) {
            throw std::runtime_error{"cannot commit authority record"};
        }
        DirectoryCommit(path.parent_path());
    } catch (const std::exception& e) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        LogError("Cannot persist the VaultV2 checkpoint authority: %s", e.what());
        return false;
    }
    m_fm2_checkpoint_authority_recorded = true;
    return true;
}

void BlockManager::CheckFm2CheckpointAuthority()
{
    AssertLockHeld(cs_main);
    if (GetParams().GetChainType() != ChainType::REGTEST) return;
    const auto& params{GetConsensus()};
    const auto& configured{params.fm2_regtest_checkpoint_authority};
    const fs::path path{m_opts.blocks_dir / FM2_CHECKPOINT_AUTHORITY_FILENAME};
    constexpr size_t encoded_size{64 + 1};
    const auto [read, encoded]{ReadBinaryFile(path, encoded_size + 1)};
    if (read || fs::exists(path)) {
        const auto stored{encoded.size() == encoded_size && encoded.back() == '\n'
                              ? uint256::FromHex(std::string_view{encoded}.substr(0, 64)) : std::nullopt};
        if (!stored || stored->IsNull()) throw std::runtime_error{"Invalid VaultV2 checkpoint authority record"};
        if (stored != configured) throw std::runtime_error{"VaultV2 requires the recorded -b3fm2checkpointauth for this blocks directory"};
        m_fm2_checkpoint_authority_recorded = true;
        return;
    }

    // Legacy VaultV2 datadirs did not record the authority. Inspect only
    // stored blocks that passed full validation. Open the old index without
    // wiping it, even when the caller requested either kind of reindex.
    DBParams index_params{m_opts.block_tree_db_params};
    if (!params.legacy_b3coin || index_params.memory_only || !fs::exists(index_params.path / "CURRENT")) return;
    index_params.wipe_data = false;
    BlockTreeDB old_index{index_params};
    std::unique_ptr<CDBIterator> cursor{old_index.NewIterator()};
    cursor->Seek(std::pair{kernel::DB_BLOCK_INDEX, uint256{}});
    bool settled{false};
    for (; cursor->Valid(); cursor->Next()) {
        if (m_interrupt) throw std::runtime_error{"Interrupted checking the VaultV2 checkpoint authority"};
        uint8_t prefix{0};
        if (!cursor->GetKey(prefix)) throw std::runtime_error{"Cannot read the block index to check the VaultV2 checkpoint authority"};
        if (prefix != kernel::DB_BLOCK_INDEX) break;
        std::pair<uint8_t, uint256> key;
        CDiskBlockIndex disk;
        if (!cursor->GetKey(key) || !cursor->GetValue(disk)) {
            throw std::runtime_error{"Cannot read the block index to check the VaultV2 checkpoint authority"};
        }
        if (!Consensus::HasB3BlockCodecV2(disk.nVersion) || (disk.nStatus & BLOCK_VALID_MASK) < BLOCK_VALID_SCRIPTS ||
            !(disk.nStatus & BLOCK_HAVE_DATA)) continue;
        CBlock block;
        if (!ReadBlock(block, disk.GetBlockPos(), key.second)) {
            throw std::runtime_error{"Cannot read stored blocks to check the VaultV2 checkpoint authority"};
        }
        for (const auto& tx : block.vtx) {
            const auto record{std::find_if(tx->mpa.begin(), tx->mpa.end(), modern::IsFm2RegtestCheckpoint)};
            if (record == tx->mpa.end()) continue;
#ifdef B3_REGTEST_SETTLEMENT
            const auto proof{flowmesh2::verify::RegtestCheckpoint::Decode(record->payload)};
            const auto vault{modern::Fm2RegtestVaultId(params)};
            if (configured && proof.has_value() && vault &&
                flowmesh2::verify::RegtestCheckpointAuthority(*vault, proof->header.domain, proof->header.seat_set_root) == *configured) {
                settled = true;
                continue;
            }
#endif
            throw std::runtime_error{"VaultV2 settlement history requires its original -b3fm2checkpointauth"};
        }
    }
    if (settled && !RecordFm2CheckpointAuthority()) {
        throw std::runtime_error{"Cannot record the VaultV2 checkpoint authority for this blocks directory"};
    }
}

CBlockIndex* BlockManager::AddToBlockIndex(const CBlockHeader& block, CBlockIndex*& best_header)
{
    AssertLockHeld(cs_main);

    const Consensus::Params& consensus_params{GetConsensus()};
    // Identity comes from the codec marker, independent of whether the
    // parent (and therefore the height) is known yet; height only decides
    // codec legality in ContextualCheckBlockHeader.
    const uint256 block_hash{block.GetMarkerHash(consensus_params)};
    auto [mi, inserted] = m_block_index.try_emplace(block_hash, block);
    if (!inserted) {
        return &mi->second;
    }
    CBlockIndex* pindexNew = &(*mi).second;

    // We assign the sequence id to blocks only when the full data is available,
    // to avoid miners withholding blocks but broadcasting headers, to get a
    // competitive advantage.
    pindexNew->nSequenceId = SEQ_ID_INIT_FROM_DISK;

    pindexNew->phashBlock = &((*mi).first);
    BlockMap::iterator miPrev = m_block_index.find(block.hashPrevBlock);
    if (miPrev != m_block_index.end()) {
        pindexNew->pprev = &(*miPrev).second;
        pindexNew->nHeight = pindexNew->pprev->nHeight + 1;
        pindexNew->BuildSkip();
    }
    pindexNew->nTimeMax = (pindexNew->pprev ? std::max(pindexNew->pprev->nTimeMax, pindexNew->nTime) : pindexNew->nTime);
    pindexNew->nChainWork = (pindexNew->pprev ? pindexNew->pprev->nChainWork : 0) + GetBlockProof(*pindexNew);
    pindexNew->RaiseValidity(BLOCK_VALID_TREE);
    // A block off the finalized legacy boundary anchor keeps its recorded chain
    // work but must never influence fork choice or sync targeting. Classify it
    // once, here at creation, so the status is authoritative (and persisted)
    // from the moment the index entry exists: it is then excluded from
    // best-header selection below, and from setBlockIndexCandidates when its
    // data arrives. Its chain work is deliberately not erased.
    if (IsAnchorIneligible(*pindexNew)) {
        pindexNew->nStatus |= BLOCK_ANCHOR_INELIGIBLE;
        m_dirty_blockindex.insert(pindexNew);
    }
    if ((best_header == nullptr || best_header->nChainWork < pindexNew->nChainWork) &&
        !(pindexNew->nStatus & BLOCK_ANCHOR_INELIGIBLE)) {
        best_header = pindexNew;
    }

    // Reindex imports genesis through AcceptBlock(), not LoadGenesisBlock().
    // Set the old Peercoin-v1 state here so its first child can inherit the
    // historical stake modifier on either initialization path.
    if (Consensus::GetB3Era(pindexNew->nHeight, consensus_params) == Consensus::B3Era::LEGACY &&
        block_hash == consensus_params.hashGenesisBlock) {
        legacy::InitializeGenesisBlockIndex(*pindexNew, block_hash);
    }

    m_dirty_blockindex.insert(pindexNew);

    return pindexNew;
}

void BlockManager::PruneOneBlockFile(const int fileNumber)
{
    AssertLockHeld(cs_main);
    LOCK(cs_LastBlockFile);

    for (auto& entry : m_block_index) {
        CBlockIndex* pindex = &entry.second;
        if (pindex->nFile == fileNumber) {
            pindex->nStatus &= ~BLOCK_HAVE_DATA;
            pindex->nStatus &= ~BLOCK_HAVE_UNDO;
            pindex->nFile = 0;
            pindex->nDataPos = 0;
            pindex->nUndoPos = 0;
            m_dirty_blockindex.insert(pindex);

            // Prune from m_blocks_unlinked -- any block we prune would have
            // to be downloaded again in order to consider its chain, at which
            // point it would be considered as a candidate for
            // m_blocks_unlinked or setBlockIndexCandidates.
            auto range = m_blocks_unlinked.equal_range(pindex->pprev);
            while (range.first != range.second) {
                std::multimap<CBlockIndex*, CBlockIndex*>::iterator _it = range.first;
                range.first++;
                if (_it->second == pindex) {
                    m_blocks_unlinked.erase(_it);
                }
            }
        }
    }

    m_blockfile_info.at(fileNumber) = CBlockFileInfo{};
    m_dirty_fileinfo.insert(fileNumber);
    m_pending_finality_file_sync.erase(fileNumber);
}

void BlockManager::FindFilesToPruneManual(
    std::set<int>& setFilesToPrune,
    int nManualPruneHeight,
    const Chainstate& chain)
{
    assert(IsPruneMode() && nManualPruneHeight > 0);

    LOCK2(cs_main, cs_LastBlockFile);
    if (chain.m_chain.Height() < 0) {
        return;
    }

    const auto [min_block_to_prune, last_block_can_prune] = chain.GetPruneRange(nManualPruneHeight);

    int count = 0;
    for (int fileNumber = 0; fileNumber < this->MaxBlockfileNum(); fileNumber++) {
        const auto& fileinfo = m_blockfile_info[fileNumber];
        if (fileinfo.nSize == 0 || fileinfo.nHeightLast > (unsigned)last_block_can_prune || fileinfo.nHeightFirst < (unsigned)min_block_to_prune) {
            continue;
        }

        PruneOneBlockFile(fileNumber);
        setFilesToPrune.insert(fileNumber);
        count++;
    }
    LogInfo("[%s] Prune (Manual): prune_height=%d removed %d blk/rev pairs",
        chain.GetRole(), last_block_can_prune, count);
}

void BlockManager::FindFilesToPrune(
    std::set<int>& setFilesToPrune,
    int last_prune,
    const Chainstate& chain,
    ChainstateManager& chainman)
{
    LOCK2(cs_main, cs_LastBlockFile);
    // Compute `target` value with maximum size (in bytes) of blocks below the
    // `last_prune` height which should be preserved and not pruned. The
    // `target` value will be derived from the -prune preference provided by the
    // user. If there is a historical chainstate being used to populate indexes
    // and validate the snapshot, the target is divided by two so half of the
    // block storage will be reserved for the historical chainstate, and the
    // other half will be reserved for the most-work chainstate.
    const int num_chainstates{chainman.HistoricalChainstate() ? 2 : 1};
    const auto target = std::max(
        MIN_DISK_SPACE_FOR_BLOCK_FILES, GetPruneTarget() / num_chainstates);
    const uint64_t target_sync_height = chainman.m_best_header->nHeight;

    if (chain.m_chain.Height() < 0 || target == 0) {
        return;
    }
    if (static_cast<uint64_t>(chain.m_chain.Height()) <= chainman.GetParams().PruneAfterHeight()) {
        return;
    }

    const auto [min_block_to_prune, last_block_can_prune] = chain.GetPruneRange(last_prune);

    uint64_t nCurrentUsage = CalculateCurrentUsage();
    // We don't check to prune until after we've allocated new space for files
    // So we should leave a buffer under our target to account for another allocation
    // before the next pruning.
    uint64_t nBuffer = BLOCKFILE_CHUNK_SIZE + UNDOFILE_CHUNK_SIZE;
    uint64_t nBytesToPrune;
    int count = 0;

    if (nCurrentUsage + nBuffer >= target) {
        // On a prune event, the chainstate DB is flushed.
        // To avoid excessive prune events negating the benefit of high dbcache
        // values, we should not prune too rapidly.
        // So when pruning in IBD, increase the buffer to avoid a re-prune too soon.
        const auto chain_tip_height = chain.m_chain.Height();
        if (chainman.IsInitialBlockDownload() && target_sync_height > (uint64_t)chain_tip_height) {
            // Since this is only relevant during IBD, we assume blocks are at least 1 MB on average
            static constexpr uint64_t average_block_size = 1000000;  /* 1 MB */
            const uint64_t remaining_blocks = target_sync_height - chain_tip_height;
            nBuffer += average_block_size * remaining_blocks;
        }

        for (int fileNumber = 0; fileNumber < this->MaxBlockfileNum(); fileNumber++) {
            const auto& fileinfo = m_blockfile_info[fileNumber];
            nBytesToPrune = fileinfo.nSize + fileinfo.nUndoSize;

            if (fileinfo.nSize == 0) {
                continue;
            }

            if (nCurrentUsage + nBuffer < target) { // are we below our target?
                break;
            }

            // don't prune files that could have a block that's not within the allowable
            // prune range for the chain being pruned.
            if (fileinfo.nHeightLast > (unsigned)last_block_can_prune || fileinfo.nHeightFirst < (unsigned)min_block_to_prune) {
                continue;
            }

            PruneOneBlockFile(fileNumber);
            // Queue up the files for removal
            setFilesToPrune.insert(fileNumber);
            nCurrentUsage -= nBytesToPrune;
            count++;
        }
    }

    LogDebug(BCLog::PRUNE, "[%s] target=%dMiB actual=%dMiB diff=%dMiB min_height=%d max_prune_height=%d removed %d blk/rev pairs\n",
             chain.GetRole(), target / 1024 / 1024, nCurrentUsage / 1024 / 1024,
             (int64_t(target) - int64_t(nCurrentUsage)) / 1024 / 1024,
             min_block_to_prune, last_block_can_prune, count);
}

void BlockManager::UpdatePruneLock(const std::string& name, const PruneLockInfo& lock_info) {
    AssertLockHeld(::cs_main);
    m_prune_locks[name] = lock_info;
}

CBlockIndex* BlockManager::InsertBlockIndex(const uint256& hash)
{
    AssertLockHeld(cs_main);

    if (hash.IsNull()) {
        return nullptr;
    }

    const auto [mi, inserted]{m_block_index.try_emplace(hash)};
    CBlockIndex* pindex = &(*mi).second;
    if (inserted) {
        pindex->phashBlock = &((*mi).first);
    }
    return pindex;
}

bool BlockManager::LoadBlockIndex(const std::optional<uint256>& snapshot_blockhash)
{
    // Bridge v1 deliberately rebuilds its Ethereum light-client, execution
    // anchors, nullifiers, epoch caps and withdrawal requests from the active
    // block history. Until that state has an atomic durable sidecar, pruning
    // any bridge-active block would make a later restart unable to validate.
    // Fail at startup instead of accepting a configuration that can strand
    // the node. Production mainnet is unaffected while its bridge envelope is
    // incomplete and therefore fail-closed.
    const Consensus::Params& consensus{GetConsensus()};
    if (IsPruneMode() && consensus.busd_bridge &&
        Consensus::BridgeMintParamsReady(*consensus.busd_bridge)) {
        m_opts.notifications.fatalError(Untranslated(
            "The configured B3 bridge requires complete, unpruned block "
            "history. Restart without -prune; bridge prune support requires "
            "a durable bridge-state sidecar."));
        return false;
    }

    if (!m_block_tree_db->LoadBlockIndexGuts(
            GetConsensus(), [this](const uint256& hash) EXCLUSIVE_LOCKS_REQUIRED(cs_main) { return this->InsertBlockIndex(hash); }, m_interrupt)) {
        return false;
    }

    if (snapshot_blockhash) {
        const std::optional<AssumeutxoData> maybe_au_data = GetParams().AssumeutxoForBlockhash(*snapshot_blockhash);
        if (!maybe_au_data) {
            m_opts.notifications.fatalError(strprintf(_("Assumeutxo data not found for the given blockhash '%s'."), snapshot_blockhash->ToString()));
            return false;
        }
        const AssumeutxoData& au_data = *Assert(maybe_au_data);
        const bool skips_fn_genesis{
            consensus.fn_genesis_required && consensus.hard_fork_height &&
            au_data.height >= *consensus.hard_fork_height};
        const bool skips_fn_pod{
            consensus.fn_pod_activation_height &&
            au_data.height >= *consensus.fn_pod_activation_height};
        const bool skips_bridge_history{
            Consensus::BridgeRulesActive(au_data.height, consensus)};
        if (consensus.legacy_b3coin &&
            (skips_fn_genesis || skips_fn_pod || skips_bridge_history)) {
            m_opts.notifications.fatalError(Untranslated(
                "B3 AssumeUTXO snapshots at or after mandatory FN Genesis or "
                "modern FN PoD/bridge activation are unsupported because FN "
                "configuration, issuance state, and bridge light-client/"
                "nullifier/mint-cap state are not committed by the snapshot "
                "metadata."));
            return false;
        }
        m_snapshot_height = au_data.height;
        CBlockIndex* base{LookupBlockIndex(*snapshot_blockhash)};

        // Since m_chain_tx_count (responsible for estimated progress) isn't persisted
        // to disk, we must bootstrap the value for assumedvalid chainstates
        // from the hardcoded assumeutxo chainparams.
        base->m_chain_tx_count = au_data.m_chain_tx_count;
        LogInfo("[snapshot] set m_chain_tx_count=%d for %s", au_data.m_chain_tx_count, snapshot_blockhash->ToString());
    } else {
        // If this isn't called with a snapshot blockhash, make sure the cached snapshot height
        // is null. This is relevant during snapshot completion, when the blockman may be loaded
        // with a height that then needs to be cleared after the snapshot is fully validated.
        m_snapshot_height.reset();
    }

    Assert(m_snapshot_height.has_value() == snapshot_blockhash.has_value());

    // Rebuild skip pointers in height order before performing any ancestry
    // queries below. In particular, IsAnchorIneligible() asks the legacy
    // boundary anchor for an ancestor at every historical height. Leaving the
    // anchor's skip pointers empty until its own turn in the loop makes those
    // queries walk back from the anchor one block at a time, turning startup
    // into quadratic work on a long pinned history.
    std::vector<CBlockIndex*> vSortedByHeight{GetAllBlockIndices()};
    std::sort(vSortedByHeight.begin(), vSortedByHeight.end(),
              CBlockIndexHeightOnlyComparator());

    CBlockIndex* previous_index{nullptr};
    for (CBlockIndex* pindex : vSortedByHeight) {
        if (m_interrupt) return false;
        if (previous_index && pindex->nHeight > previous_index->nHeight + 1) {
            LogError("%s: block index is non-contiguous, index of height %d missing\n", __func__, previous_index->nHeight + 1);
            return false;
        }
        previous_index = pindex;

        if (consensus.legacy_b3coin && pindex->nHeight > 0 &&
            (pindex->pprev == nullptr ||
             pindex->pprev->nHeight != pindex->nHeight - 1)) {
            LogError("%s: B3 block index has an invalid parent height: %s\n",
                     __func__, pindex->ToString());
            return false;
        }

        if (pindex->pprev) pindex->BuildSkip();
    }

    // Calculate nChainWork and restore the remaining derived index state.
    for (CBlockIndex* pindex : vSortedByHeight) {
        if (m_interrupt) return false;
        if (consensus.legacy_b3coin && pindex->nHeight > 0) {
            Assert(pindex->pskip);
        }

        // Parent-dependent deterministic transition rules cannot be checked
        // while LevelDB entries are read in hash order. Validate them now that
        // every entry is materialized and the index is sorted by height.
        //
        // A block-index database is a tree, not just the active chain. Old
        // pre-pin databases can legitimately contain a competing block at H,
        // and failed side branches can contain headers rejected by a newer
        // beta. Those records must not make the whole node unstartable. The
        // finalized-X topology already gives them the persistent
        // BLOCK_ANCHOR_INELIGIBLE classification; other newly-invalid stored
        // headers are quarantined with BLOCK_FAILED_VALID. Descendants inherit
        // that status below and neither class can enter best-header or
        // chain-candidate selection. An active coins tip which depends on a
        // newly failed entry is rejected separately by LoadChainTip().
        if (pindex->nStatus & BLOCK_FAILED_CHILD) {
            // BLOCK_FAILED_CHILD is deprecated, but may still exist on disk.
            pindex->nStatus =
                (pindex->nStatus & ~BLOCK_FAILED_CHILD) | BLOCK_FAILED_VALID;
            m_dirty_blockindex.insert(pindex);
        }
        if (!(pindex->nStatus & BLOCK_FAILED_VALID) && pindex->pprev &&
            (pindex->pprev->nStatus & BLOCK_FAILED_VALID)) {
            // All descendants of invalid blocks are invalid too.
            pindex->nStatus |= BLOCK_FAILED_VALID;
            m_dirty_blockindex.insert(pindex);
        }

        if (!(pindex->nStatus & BLOCK_ANCHOR_INELIGIBLE) &&
            IsAnchorIneligible(*pindex)) {
            // Competing pre-pin history is retained and serveable, but can
            // never influence fork choice after X is pinned.
            pindex->nStatus |= BLOCK_ANCHOR_INELIGIBLE;
            m_dirty_blockindex.insert(pindex);
        }

        const bool eligible_for_selection{
            !(pindex->nStatus &
              (BLOCK_FAILED_VALID | BLOCK_ANCHOR_INELIGIBLE))};
        // Non-B3 networks retain the ordinary stored-header proof check from
        // LoadBlockIndexGuts(). B3 defers proof selection until this
        // height-sorted pass because its legacy, transition-PoW, and modern
        // PoS phases require different rules and, in two phases, the parent.
        // A corrupt non-B3 block-index record must still make startup fail
        // closed rather than becoming selectable without valid proof of work.
        if (!consensus.legacy_b3coin &&
            !CheckProofOfWork(pindex->GetBlockHash(), pindex->nBits,
                              consensus)) {
            LogError("%s: CheckProofOfWork failed: %s\n", __func__,
                     pindex->ToString());
            return false;
        }
        if (consensus.legacy_b3coin && eligible_for_selection) {
            const CBlockHeader header{pindex->GetBlockHeader()};
            std::string invalid_reason;

            if (!Consensus::HasExpectedB3BlockCodec(
                    header.nVersion, pindex->nHeight, consensus)) {
                invalid_reason = "B3 block codec does not match stored height";
            } else if (Consensus::CheckLegacyBoundaryHeader(
                           header, pindex->nHeight, consensus) !=
                       Consensus::BoundaryCheck::OK) {
                invalid_reason = "block violates the pinned legacy boundary";
            } else {
                // Proof validation is selected by consensus phase. The
                // physical future-clock bound is intentionally not repeated
                // at restart: only deterministic rules belong here.
                const Consensus::ConsensusPhase phase{
                    Consensus::GetConsensusPhase(pindex->nHeight, consensus)};
                if (phase == Consensus::ConsensusPhase::TRANSITION_POW) {
                    if (!consensus.transition_pow_bits ||
                        !IsCanonicalCompactBits(
                            *consensus.transition_pow_bits)) {
                        LogError("%s: transition corridor rules are not configured canonically\n",
                                 __func__);
                        return false;
                    }
                    if (header.nBits != *consensus.transition_pow_bits) {
                        invalid_reason = "transition corridor nBits mismatch";
                    } else if (!CheckTransitionPowEligibility(header)) {
                        invalid_reason =
                            "transition corridor scrypt eligibility failed";
                    } else if (pindex->pprev == nullptr ||
                               header.GetBlockTime() <
                                   pindex->pprev->GetBlockTime() +
                                       consensus.transition_pow_min_spacing) {
                        invalid_reason =
                            "transition corridor timestamp is too early";
                    }
                } else if (phase ==
                           Consensus::ConsensusPhase::MODERN_POS) {
                    if (consensus.modern_pos) {
                        if (header.nBits !=
                            consensus.modern_pos->sentinel_bits) {
                            invalid_reason =
                                "modern-PoS sentinel nBits mismatch";
                        } else if (header.nNonce != 0) {
                            invalid_reason = "modern-PoS nNonce is not zero";
                        } else if (pindex->pprev == nullptr ||
                                   !modern::DecodeModernPosRound(
                                       pindex->pprev->GetBlockTime(),
                                       header.GetBlockTime(),
                                       *consensus.modern_pos)) {
                            invalid_reason =
                                "modern-PoS timestamp is not an exact round";
                        }
                    } else if (!CheckProofOfWork(
                                   pindex->GetBlockHash(), pindex->nBits,
                                   consensus)) {
                        invalid_reason = "proof of work failed";
                    }
                }
            }

            if (!invalid_reason.empty()) {
                LogWarning("%s: quarantining stored B3 side branch at height %d hash=%s: %s\n",
                           __func__, pindex->nHeight,
                           pindex->GetBlockHash().ToString(), invalid_reason);
                pindex->nStatus |= BLOCK_FAILED_VALID;
                m_dirty_blockindex.insert(pindex);
            }
        }

        pindex->nChainWork = (pindex->pprev ? pindex->pprev->nChainWork : 0) + GetBlockProof(*pindex);
        pindex->nTimeMax = (pindex->pprev ? std::max(pindex->pprev->nTimeMax, pindex->nTime) : pindex->nTime);

        // We can link the chain of blocks for which we've received transactions at some point, or
        // blocks that are assumed-valid on the basis of snapshot load (see
        // PopulateAndValidateSnapshot()).
        // Pruned nodes may have deleted the block.
        if (pindex->nTx > 0) {
            if (pindex->pprev) {
                if (m_snapshot_height && pindex->nHeight == *m_snapshot_height &&
                        pindex->GetBlockHash() == *snapshot_blockhash) {
                    // Should have been set above; don't disturb it with code below.
                    Assert(pindex->m_chain_tx_count > 0);
                } else if (pindex->pprev->m_chain_tx_count > 0) {
                    pindex->m_chain_tx_count = pindex->pprev->m_chain_tx_count + pindex->nTx;
                } else {
                    pindex->m_chain_tx_count = 0;
                    m_blocks_unlinked.insert(std::make_pair(pindex->pprev, pindex));
                }
            } else {
                pindex->m_chain_tx_count = pindex->nTx;
            }
        }
    }

    return true;
}

void BlockManager::WriteBlockIndexDB()
{
    AssertLockHeld(::cs_main);
    std::vector<std::pair<int, const CBlockFileInfo*>> vFiles;
    vFiles.reserve(m_dirty_fileinfo.size());
    for (std::set<int>::iterator it = m_dirty_fileinfo.begin(); it != m_dirty_fileinfo.end();) {
        vFiles.emplace_back(*it, &m_blockfile_info[*it]);
        m_dirty_fileinfo.erase(it++);
    }
    std::vector<const CBlockIndex*> vBlocks;
    vBlocks.reserve(m_dirty_blockindex.size());
    for (std::set<CBlockIndex*>::iterator it = m_dirty_blockindex.begin(); it != m_dirty_blockindex.end();) {
        vBlocks.push_back(*it);
        m_dirty_blockindex.erase(it++);
    }
    int max_blockfile = WITH_LOCK(cs_LastBlockFile, return this->MaxBlockfileNum());
    m_block_tree_db->WriteBatchSync(vFiles, max_blockfile, vBlocks);
}

bool BlockManager::LoadBlockIndexDB(const std::optional<uint256>& snapshot_blockhash)
{
    if (!LoadBlockIndex(snapshot_blockhash)) {
        return false;
    }
    int max_blockfile_num{0};

    // Load block file info
    m_block_tree_db->ReadLastBlockFile(max_blockfile_num);
    m_blockfile_info.resize(max_blockfile_num + 1);
    LogInfo("Loading block index db: last block file = %i", max_blockfile_num);
    for (int nFile = 0; nFile <= max_blockfile_num; nFile++) {
        m_block_tree_db->ReadBlockFileInfo(nFile, m_blockfile_info[nFile]);
    }
    LogInfo("Loading block index db: last block file info: %s", m_blockfile_info[max_blockfile_num].ToString());
    for (int nFile = max_blockfile_num + 1; true; nFile++) {
        CBlockFileInfo info;
        if (m_block_tree_db->ReadBlockFileInfo(nFile, info)) {
            m_blockfile_info.push_back(info);
        } else {
            break;
        }
    }

    // Check presence of blk files
    LogInfo("Checking all blk files are present...");
    std::set<int> setBlkDataFiles;
    for (const auto& [_, block_index] : m_block_index) {
        if (block_index.nStatus & BLOCK_HAVE_DATA) {
            setBlkDataFiles.insert(block_index.nFile);
        }
    }
    for (std::set<int>::iterator it = setBlkDataFiles.begin(); it != setBlkDataFiles.end(); it++) {
        FlatFilePos pos(*it, 0);
        if (OpenBlockFile(pos, /*fReadOnly=*/true).IsNull()) {
            return false;
        }
    }

    {
        // Initialize the blockfile cursors.
        LOCK(cs_LastBlockFile);
        for (size_t i = 0; i < m_blockfile_info.size(); ++i) {
            const auto last_height_in_file = m_blockfile_info[i].nHeightLast;
            m_blockfile_cursors[BlockfileTypeForHeight(last_height_in_file)] = {static_cast<int>(i), 0};
        }
    }

    // Check whether we have ever pruned block & undo files
    m_block_tree_db->ReadFlag("prunedblockfiles", m_have_pruned);
    if (m_have_pruned) {
        LogInfo("Loading block index db: Block files have previously been pruned");
    }

    // Check whether we need to continue reindexing
    bool fReindexing = false;
    m_block_tree_db->ReadReindexing(fReindexing);
    if (fReindexing) m_blockfiles_indexed = false;

    return true;
}

void BlockManager::ScanAndUnlinkAlreadyPrunedFiles()
{
    AssertLockHeld(::cs_main);
    int max_blockfile = WITH_LOCK(cs_LastBlockFile, return this->MaxBlockfileNum());
    if (!m_have_pruned) {
        return;
    }

    std::set<int> block_files_to_prune;
    for (int file_number = 0; file_number < max_blockfile; file_number++) {
        if (m_blockfile_info[file_number].nSize == 0) {
            block_files_to_prune.insert(file_number);
        }
    }

    UnlinkPrunedFiles(block_files_to_prune);
}

bool BlockManager::IsBlockPruned(const CBlockIndex& block) const
{
    AssertLockHeld(::cs_main);
    return m_have_pruned && !(block.nStatus & BLOCK_HAVE_DATA) && (block.nTx > 0);
}

const CBlockIndex& BlockManager::GetFirstBlock(const CBlockIndex& upper_block, uint32_t status_mask, const CBlockIndex* lower_block) const
{
    AssertLockHeld(::cs_main);
    const CBlockIndex* last_block = &upper_block;
    assert((last_block->nStatus & status_mask) == status_mask); // 'upper_block' must satisfy the status mask
    while (last_block->pprev && ((last_block->pprev->nStatus & status_mask) == status_mask)) {
        if (lower_block) {
            // Return if we reached the lower_block
            if (last_block == lower_block) return *lower_block;
            // if range was surpassed, means that 'lower_block' is not part of the 'upper_block' chain
            // and so far this is not allowed.
            assert(last_block->nHeight >= lower_block->nHeight);
        }
        last_block = last_block->pprev;
    }
    assert(last_block != nullptr);
    return *last_block;
}

bool BlockManager::CheckBlockDataAvailability(const CBlockIndex& upper_block, const CBlockIndex& lower_block, BlockStatus block_status)
{
    if (!(upper_block.nStatus & block_status)) return false;
    const auto& first_block = GetFirstBlock(upper_block, block_status, &lower_block);
    // Special case: the genesis block has no undo data
    if (block_status & BLOCK_HAVE_UNDO && lower_block.nHeight == 0 && first_block.nHeight == 1) {
        // This might indicate missing data, or it could simply reflect the expected absence of undo data for the genesis block.
        // To distinguish between the two, check if all required block data *except* undo is available up to the genesis block.
        BlockStatus flags{block_status & ~BLOCK_HAVE_UNDO};
        return first_block.pprev && first_block.pprev->nStatus & flags;
    }
    return &first_block == &lower_block;
}

// If we're using -prune with -reindex, then delete block files that will be ignored by the
// reindex.  Since reindexing works by starting at block file 0 and looping until a blockfile
// is missing, do the same here to delete any later block files after a gap.  Also delete all
// rev files since they'll be rewritten by the reindex anyway.  This ensures that m_blockfile_info
// is in sync with what's actually on disk by the time we start downloading, so that pruning
// works correctly.
void BlockManager::CleanupBlockRevFiles() const
{
    std::map<std::string, fs::path> mapBlockFiles;

    // Glob all blk?????.dat and rev?????.dat files from the blocks directory.
    // Remove the rev files immediately and insert the blk file paths into an
    // ordered map keyed by block file index.
    LogInfo("Removing unusable blk?????.dat and rev?????.dat files for -reindex with -prune");
    for (fs::directory_iterator it(m_opts.blocks_dir); it != fs::directory_iterator(); it++) {
        const std::string path = fs::PathToString(it->path().filename());
        if (fs::is_regular_file(*it) &&
            path.length() == 12 &&
            path.ends_with(".dat"))
        {
            if (path.starts_with("blk")) {
                mapBlockFiles[path.substr(3, 5)] = it->path();
            } else if (path.starts_with("rev")) {
                remove(it->path());
            }
        }
    }

    // Remove all block files that aren't part of a contiguous set starting at
    // zero by walking the ordered map (keys are block file indices) by
    // keeping a separate counter.  Once we hit a gap (or if 0 doesn't exist)
    // start removing block files.
    int nContigCounter = 0;
    for (const std::pair<const std::string, fs::path>& item : mapBlockFiles) {
        if (LocaleIndependentAtoi<int>(item.first) == nContigCounter) {
            nContigCounter++;
            continue;
        }
        remove(item.second);
    }
}

CBlockFileInfo* BlockManager::GetBlockFileInfo(size_t n)
{
    LOCK(cs_LastBlockFile);

    return &m_blockfile_info.at(n);
}

bool BlockManager::ReadBlockUndo(CBlockUndo& blockundo, const CBlockIndex& index) const
{
    const FlatFilePos pos{WITH_LOCK(::cs_main, return index.GetUndoPos())};

    // Open history file to read
    AutoFile file{OpenUndoFile(pos, true)};
    if (file.IsNull()) {
        LogError("OpenUndoFile failed for %s while reading block undo", pos.ToString());
        return false;
    }
    BufferedReader filein{std::move(file)};

    try {
        // Read block
        HashVerifier verifier{filein}; // Use HashVerifier, as reserializing may lose data, c.f. commit d3424243

        verifier << index.pprev->GetBlockHash();
        verifier >> blockundo;

        uint256 hashChecksum;
        filein >> hashChecksum;

        // Verify checksum
        if (hashChecksum != verifier.GetHash()) {
            LogError("Checksum mismatch at %s while reading block undo", pos.ToString());
            return false;
        }
    } catch (const std::exception& e) {
        LogError("Deserialize or I/O error - %s at %s while reading block undo", e.what(), pos.ToString());
        return false;
    }

    return true;
}

bool BlockManager::FlushUndoFile(int block_file, bool finalize)
{
    FlatFilePos undo_pos_old(block_file, m_blockfile_info[block_file].nUndoSize);
    if (!m_undo_file_seq.Flush(undo_pos_old, finalize)) {
        m_opts.notifications.flushError(_("Flushing undo file to disk failed. This is likely the result of an I/O error."));
        return false;
    }
    return true;
}

bool BlockManager::FlushBlockFile(int blockfile_num, bool fFinalize, bool finalize_undo)
{
    bool success = true;
    LOCK(cs_LastBlockFile);

    if (m_blockfile_info.size() < 1) {
        // Return if we haven't loaded any blockfiles yet. This happens during
        // chainstate init, when we call ChainstateManager::MaybeRebalanceCaches() (which
        // then calls FlushStateToDisk()), resulting in a call to this function before we
        // have populated `m_blockfile_info` via LoadBlockIndexDB().
        return true;
    }
    assert(static_cast<int>(m_blockfile_info.size()) > blockfile_num);

    FlatFilePos block_pos_old(blockfile_num, m_blockfile_info[blockfile_num].nSize);
    if (!m_block_file_seq.Flush(block_pos_old, fFinalize)) {
        m_opts.notifications.flushError(_("Flushing block file to disk failed. This is likely the result of an I/O error."));
        success = false;
    }
    // we do not always flush the undo file, as the chain tip may be lagging behind the incoming blocks,
    // e.g. during IBD or a sync after a node going offline
    if (!fFinalize || finalize_undo) {
        if (!FlushUndoFile(blockfile_num, finalize_undo)) {
            success = false;
        }
        if (success) m_pending_finality_file_sync.erase(blockfile_num);
    }
    return success;
}

BlockfileType BlockManager::BlockfileTypeForHeight(int height)
{
    if (!m_snapshot_height) {
        return BlockfileType::NORMAL;
    }
    return (height >= *m_snapshot_height) ? BlockfileType::ASSUMED : BlockfileType::NORMAL;
}

bool BlockManager::FlushChainstateBlockFile(int tip_height)
{
    LOCK(cs_LastBlockFile);
    auto& cursor = m_blockfile_cursors[BlockfileTypeForHeight(tip_height)];
    // If the cursor does not exist, it means an assumeutxo snapshot is loaded,
    // but no blocks past the snapshot height have been written yet, so there
    // is no data associated with the chainstate, and it is safe not to flush.
    if (cursor) {
        return FlushBlockFile(cursor->file_num, /*fFinalize=*/false, /*finalize_undo=*/false);
    }
    // No need to log warnings in this case.
    return true;
}

bool BlockManager::FlushFinalityReplayFiles()
{
    AssertLockHeld(cs_main);
    LOCK(cs_LastBlockFile);
    // The shared block index can refer to both chainstate cursors and to
    // older files receiving undo writes. Metadata dirtiness alone is not a
    // durability marker, since ordinary index writes clear it independently.
    std::set<int> files{m_pending_finality_file_sync};
    files.insert(m_dirty_fileinfo.begin(), m_dirty_fileinfo.end());
    for (const auto& cursor : m_blockfile_cursors) {
        if (cursor) files.insert(cursor->file_num);
    }
    for (const int file : files) {
        const auto& info{m_blockfile_info.at(file)};
        // Pruning also dirties metadata; do not recreate a pruned file.
        if (info.nSize == 0 && info.nUndoSize == 0) continue;
        if (!FlushBlockFile(file, /*fFinalize=*/false, /*finalize_undo=*/false)) return false;
    }
    return true;
}

uint64_t BlockManager::CalculateCurrentUsage()
{
    LOCK(cs_LastBlockFile);

    uint64_t retval = 0;
    for (const CBlockFileInfo& file : m_blockfile_info) {
        retval += file.nSize + file.nUndoSize;
    }
    return retval;
}

void BlockManager::UnlinkPrunedFiles(const std::set<int>& setFilesToPrune) const
{
    std::error_code ec;
    for (std::set<int>::iterator it = setFilesToPrune.begin(); it != setFilesToPrune.end(); ++it) {
        FlatFilePos pos(*it, 0);
        const bool removed_blockfile{fs::remove(m_block_file_seq.FileName(pos), ec)};
        const bool removed_undofile{fs::remove(m_undo_file_seq.FileName(pos), ec)};
        if (removed_blockfile || removed_undofile) {
            LogDebug(BCLog::BLOCKSTORAGE, "Prune: %s deleted blk/rev (%05u)\n", __func__, *it);
        }
    }
}

AutoFile BlockManager::OpenBlockFile(const FlatFilePos& pos, bool fReadOnly) const
{
    return AutoFile{m_block_file_seq.Open(pos, fReadOnly), m_obfuscation};
}

/** Open an undo file (rev?????.dat) */
AutoFile BlockManager::OpenUndoFile(const FlatFilePos& pos, bool fReadOnly) const
{
    return AutoFile{m_undo_file_seq.Open(pos, fReadOnly), m_obfuscation};
}

fs::path BlockManager::GetBlockPosFilename(const FlatFilePos& pos) const
{
    return m_block_file_seq.FileName(pos);
}

FlatFilePos BlockManager::FindNextBlockPos(unsigned int nAddSize, unsigned int nHeight, uint64_t nTime)
{
    LOCK(cs_LastBlockFile);

    const BlockfileType chain_type = BlockfileTypeForHeight(nHeight);

    if (!m_blockfile_cursors[chain_type]) {
        // If a snapshot is loaded during runtime, we may not have initialized this cursor yet.
        assert(chain_type == BlockfileType::ASSUMED);
        const auto new_cursor = BlockfileCursor{this->MaxBlockfileNum() + 1};
        m_blockfile_cursors[chain_type] = new_cursor;
        LogDebug(BCLog::BLOCKSTORAGE, "[%s] initializing blockfile cursor to %s\n", chain_type, new_cursor);
    }
    const int last_blockfile = m_blockfile_cursors[chain_type]->file_num;

    int nFile = last_blockfile;
    if (static_cast<int>(m_blockfile_info.size()) <= nFile) {
        m_blockfile_info.resize(nFile + 1);
    }

    bool finalize_undo = false;
    unsigned int max_blockfile_size{MAX_BLOCKFILE_SIZE};
    // Use smaller blockfiles in test-only -fastprune mode - but avoid
    // the possibility of having a block not fit into the block file.
    if (m_opts.fast_prune) {
        max_blockfile_size = 0x10000; // 64kiB
        if (nAddSize >= max_blockfile_size) {
            // dynamically adjust the blockfile size to be larger than the added size
            max_blockfile_size = nAddSize + 1;
        }
    }
    assert(nAddSize < max_blockfile_size);

    while (m_blockfile_info[nFile].nSize + nAddSize >= max_blockfile_size) {
        // when the undo file is keeping up with the block file, we want to flush it explicitly
        // when it is lagging behind (more blocks arrive than are being connected), we let the
        // undo block write case handle it
        finalize_undo = (static_cast<int>(m_blockfile_info[nFile].nHeightLast) ==
                         Assert(m_blockfile_cursors[chain_type])->undo_height);

        // Try the next unclaimed blockfile number
        nFile = this->MaxBlockfileNum() + 1;
        // Set to increment MaxBlockfileNum() for next iteration
        m_blockfile_cursors[chain_type] = BlockfileCursor{nFile};

        if (static_cast<int>(m_blockfile_info.size()) <= nFile) {
            m_blockfile_info.resize(nFile + 1);
        }
    }
    FlatFilePos pos;
    pos.nFile = nFile;
    pos.nPos = m_blockfile_info[nFile].nSize;

    if (nFile != last_blockfile) {
        LogDebug(BCLog::BLOCKSTORAGE, "Leaving block file %i: %s (onto %i) (height %i)\n",
                 last_blockfile, m_blockfile_info[last_blockfile].ToString(), nFile, nHeight);

        // Do not propagate the return code. The flush concerns a previous block
        // and undo file that has already been written to. If a flush fails
        // here, and we crash, there is no expected additional block data
        // inconsistency arising from the flush failure here. However, the undo
        // data may be inconsistent after a crash if the flush is called during
        // a reindex. A flush error might also leave some of the data files
        // untrimmed.
        if (!FlushBlockFile(last_blockfile, /*fFinalize=*/true, finalize_undo)) {
            LogWarning(
                          "Failed to flush previous block file %05i (finalize=1, finalize_undo=%i) before opening new block file %05i\n",
                          last_blockfile, finalize_undo, nFile);
        }
        // No undo data yet in the new file, so reset our undo-height tracking.
        m_blockfile_cursors[chain_type] = BlockfileCursor{nFile};
    }

    m_blockfile_info[nFile].AddBlock(nHeight, nTime);
    m_blockfile_info[nFile].nSize += nAddSize;

    bool out_of_space;
    size_t bytes_allocated = m_block_file_seq.Allocate(pos, nAddSize, out_of_space);
    if (out_of_space) {
        m_opts.notifications.fatalError(_("Disk space is too low!"));
        return {};
    }
    if (bytes_allocated != 0 && IsPruneMode()) {
        m_check_for_pruning = true;
    }

    m_dirty_fileinfo.insert(nFile);
    m_pending_finality_file_sync.insert(nFile);
    return pos;
}

void BlockManager::UpdateBlockInfo(const CBlock& block, unsigned int nHeight, const FlatFilePos& pos)
{
    LOCK(cs_LastBlockFile);

    // Update the cursor so it points to the last file.
    const BlockfileType chain_type{BlockfileTypeForHeight(nHeight)};
    auto& cursor{m_blockfile_cursors[chain_type]};
    if (!cursor || cursor->file_num < pos.nFile) {
        m_blockfile_cursors[chain_type] = BlockfileCursor{pos.nFile};
    }

    // Update the file information with the current block.
    const unsigned int added_size = GetConsensus().legacy_b3coin ?
        ::GetSerializeSize(legacy::TX_LEGACY(block)) :
        ::GetSerializeSize(TX_WITH_WITNESS(block));
    const int nFile = pos.nFile;
    if (static_cast<int>(m_blockfile_info.size()) <= nFile) {
        m_blockfile_info.resize(nFile + 1);
    }
    m_blockfile_info[nFile].AddBlock(nHeight, block.GetBlockTime());
    m_blockfile_info[nFile].nSize = std::max(pos.nPos + added_size, m_blockfile_info[nFile].nSize);
    m_dirty_fileinfo.insert(nFile);
    m_pending_finality_file_sync.insert(nFile);
}

bool BlockManager::FindUndoPos(BlockValidationState& state, int nFile, FlatFilePos& pos, unsigned int nAddSize)
{
    pos.nFile = nFile;

    LOCK(cs_LastBlockFile);

    pos.nPos = m_blockfile_info[nFile].nUndoSize;
    m_blockfile_info[nFile].nUndoSize += nAddSize;
    m_dirty_fileinfo.insert(nFile);
    m_pending_finality_file_sync.insert(nFile);

    bool out_of_space;
    size_t bytes_allocated = m_undo_file_seq.Allocate(pos, nAddSize, out_of_space);
    if (out_of_space) {
        return FatalError(m_opts.notifications, state, _("Disk space is too low!"));
    }
    if (bytes_allocated != 0 && IsPruneMode()) {
        m_check_for_pruning = true;
    }

    return true;
}

bool BlockManager::WriteBlockUndo(const CBlockUndo& blockundo, BlockValidationState& state, CBlockIndex& block)
{
    AssertLockHeld(::cs_main);
    const BlockfileType type = BlockfileTypeForHeight(block.nHeight);
    auto& cursor = *Assert(WITH_LOCK(cs_LastBlockFile, return m_blockfile_cursors[type]));

    // Write undo information to disk
    if (block.GetUndoPos().IsNull()) {
        FlatFilePos pos;
        const auto blockundo_size{static_cast<uint32_t>(GetSerializeSize(blockundo))};
        if (!FindUndoPos(state, block.nFile, pos, blockundo_size + UNDO_DATA_DISK_OVERHEAD)) {
            LogError("FindUndoPos failed for %s while writing block undo", pos.ToString());
            return false;
        }

        // Open history file to append
        AutoFile file{OpenUndoFile(pos)};
        if (file.IsNull()) {
            LogError("OpenUndoFile failed for %s while writing block undo", pos.ToString());
            return FatalError(m_opts.notifications, state, _("Failed to write undo data."));
        }
        {
            BufferedWriter fileout{file};

            // Write index header
            fileout << GetParams().MessageStart() << blockundo_size;
            pos.nPos += STORAGE_HEADER_BYTES;
            {
                // Calculate checksum
                HashWriter hasher{};
                hasher << block.pprev->GetBlockHash() << blockundo;
                // Write undo data & checksum
                fileout << blockundo << hasher.GetHash();
            }
            // BufferedWriter will flush pending data to file when fileout goes out of scope.
        }

        // Make sure that the file is closed before we call `FlushUndoFile`.
        if (file.fclose() != 0) {
            LogError("Failed to close block undo file %s: %s", pos.ToString(), SysErrorString(errno));
            return FatalError(m_opts.notifications, state, _("Failed to close block undo file."));
        }

        // rev files are written in block height order, whereas blk files are written as blocks come in (often out of order)
        // we want to flush the rev (undo) file once we've written the last block, which is indicated by the last height
        // in the block file info as below; note that this does not catch the case where the undo writes are keeping up
        // with the block writes (usually when a synced up node is getting newly mined blocks) -- this case is caught in
        // the FindNextBlockPos function
        if (pos.nFile < cursor.file_num && static_cast<uint32_t>(block.nHeight) == m_blockfile_info[pos.nFile].nHeightLast) {
            // Do not propagate the return code, a failed flush here should not
            // be an indication for a failed write. If it were propagated here,
            // the caller would assume the undo data not to be written, when in
            // fact it is. Note though, that a failed flush might leave the data
            // file untrimmed.
            if (!FlushUndoFile(pos.nFile, true)) {
                LogWarning("Failed to flush undo file %05i\n", pos.nFile);
            }
        } else if (pos.nFile == cursor.file_num && block.nHeight > cursor.undo_height) {
            cursor.undo_height = block.nHeight;
        }
        // update nUndoPos in block index
        block.nUndoPos = pos.nPos;
        block.nStatus |= BLOCK_HAVE_UNDO;
        m_dirty_blockindex.insert(&block);
    }

    return true;
}

bool BlockManager::ReadBlock(CBlock& block, const FlatFilePos& pos, const std::optional<uint256>& expected_hash,
                             const std::optional<int> expected_height) const
{
    block.SetNull();

    // Open history file to read
    const auto block_data{ReadRawBlock(pos)};
    if (!block_data) {
        return false;
    }

    try {
        // Read block. Legacy-chain block files hold the exact historical
        // encoding; the codec choice is explicit from the storage context.
        if (GetConsensus().legacy_b3coin) {
            SpanReader{*block_data} >> legacy::TX_LEGACY(block);
        } else {
            SpanReader{*block_data} >> TX_WITH_WITNESS(block);
        }
    } catch (const std::exception& e) {
        LogError("Deserialize or I/O error - %s at %s while reading block", e.what(), pos.ToString());
        return false;
    }

    // Without a recorded height the block's own codec marker selects the
    // hash domain — never an assumed height of zero.
    const auto block_hash{expected_height ? block.GetHash(GetConsensus(), *expected_height)
                                          : block.GetMarkerHash(GetConsensus())};

    // The original B3Coin client constructed the historical genesis block
    // locally and did not run its header PoW check when reading it back. Its
    // fixed scrypt hash does not meet the nominal target, so preserve only
    // this exact genesis exception; every other PoW block remains checked.
    const bool legacy_genesis{Consensus::GetB3Era(/*height=*/0, GetConsensus()) == Consensus::B3Era::LEGACY &&
                              block.hashPrevBlock.IsNull() &&
                              block_hash == GetConsensus().hashGenesisBlock};

    // Legacy B3Coin proof-of-stake blocks carry their proof in the coinstake
    // transaction, not the header hash. Their kernel is checked by
    // Chainstate::ConnectBlock after the UTXO view is available.
    // Marker-modern blocks never take the legacy header-PoW read check; the
    // modern validation path owns them at connect time.
    // Once the boundary (H, X) is pinned, stored legacy blocks are attested
    // history (or stored off-anchor side data awaiting unwinding) and PoW is
    // never re-judged, on read or anywhere else; identity is still verified
    // against the indexed hash below, which is the integrity check that
    // matters.
    const bool legacy_codec_block{GetConsensus().legacy_b3coin &&
                                  !Consensus::HasB3BlockCodecV2(block.nVersion)};
    const bool requires_header_pow{(!GetConsensus().legacy_b3coin ||
                                    (legacy_codec_block && block.IsProofOfWork() &&
                                     !Consensus::LegacyBoundaryPinned(GetConsensus()))) &&
                                   !legacy_genesis};
    if (requires_header_pow && !CheckProofOfWork(block_hash, block.nBits, GetConsensus())) {
        LogError("Errors in block header at %s while reading block", pos.ToString());
        return false;
    }

    // Signet only: check block solution
    if (GetConsensus().signet_blocks && !CheckSignetBlockSolution(block, GetConsensus())) {
        LogError("Errors in block solution at %s while reading block", pos.ToString());
        return false;
    }

    if (expected_hash && block_hash != *expected_hash) {
        LogError("GetHash() doesn't match index at %s while reading block (%s != %s)",
                 pos.ToString(), block_hash.ToString(), expected_hash->ToString());
        return false;
    }

    return true;
}

bool BlockManager::ReadBlock(CBlock& block, const CBlockIndex& index) const
{
    const FlatFilePos block_pos{WITH_LOCK(cs_main, return index.GetBlockPos())};
    const std::optional<int> expected_height{WITH_LOCK(
        cs_main, return index.nStatus & BLOCK_ANCHOR_INELIGIBLE
                            ? std::optional<int>{}
                            : std::optional<int>{index.nHeight})};
    // An old active branch may extend past the boundary before X was pinned.
    // Its stored H+1 block legitimately uses the legacy codec and therefore
    // the legacy identity domain, even though H+1 is modern under the newly
    // installed rules. It is read only so the undo-backed off-anchor recovery
    // can discard it. Use the block's immutable codec marker for that stored
    // side history; canonical blocks keep the height-selected identity check.
    return ReadBlock(block, block_pos, index.GetBlockHash(), expected_height);
}

BlockManager::ReadRawBlockResult BlockManager::ReadRawBlock(const FlatFilePos& pos, std::optional<std::pair<size_t, size_t>> block_part) const
{
    if (pos.nPos < STORAGE_HEADER_BYTES) {
        // If nPos is less than STORAGE_HEADER_BYTES, we can't read the header that precedes the block data
        // This would cause an unsigned integer underflow when trying to position the file cursor
        // This can happen after pruning or default constructed positions
        LogError("Failed for %s while reading raw block storage header", pos.ToString());
        return util::Unexpected{ReadRawError::IO};
    }
    AutoFile filein{OpenBlockFile({pos.nFile, pos.nPos - STORAGE_HEADER_BYTES}, /*fReadOnly=*/true)};
    if (filein.IsNull()) {
        LogError("OpenBlockFile failed for %s while reading raw block", pos.ToString());
        return util::Unexpected{ReadRawError::IO};
    }

    try {
        MessageStartChars blk_start;
        unsigned int blk_size;

        filein >> blk_start >> blk_size;

        if (blk_start != GetParams().MessageStart()) {
            LogError("Block magic mismatch for %s: %s versus expected %s while reading raw block",
                pos.ToString(), HexStr(blk_start), HexStr(GetParams().MessageStart()));
            return util::Unexpected{ReadRawError::IO};
        }

        if (blk_size > MAX_SIZE) {
            LogError("Block data is larger than maximum deserialization size for %s: %s versus %s while reading raw block",
                pos.ToString(), blk_size, MAX_SIZE);
            return util::Unexpected{ReadRawError::IO};
        }

        if (block_part) {
            const auto [offset, size]{*block_part};
            if (size == 0 || SaturatingAdd(offset, size) > blk_size) {
                return util::Unexpected{ReadRawError::BadPartRange}; // Avoid logging - offset/size come from untrusted REST input
            }
            filein.seek(offset, SEEK_CUR);
            blk_size = size;
        }

        std::vector<std::byte> data(blk_size); // Zeroing of memory is intentional here
        filein.read(data);
        return data;
    } catch (const std::exception& e) {
        LogError("Read from block file failed: %s for %s while reading raw block", e.what(), pos.ToString());
        return util::Unexpected{ReadRawError::IO};
    }
}

FlatFilePos BlockManager::WriteBlock(const CBlock& block, int nHeight)
{
    const bool legacy_storage{GetConsensus().legacy_b3coin};
    const unsigned int block_size{static_cast<unsigned int>(
        legacy_storage ? GetSerializeSize(legacy::TX_LEGACY(block))
                       : GetSerializeSize(TX_WITH_WITNESS(block)))};
    FlatFilePos pos{FindNextBlockPos(block_size + STORAGE_HEADER_BYTES, nHeight, block.GetBlockTime())};
    if (pos.IsNull()) {
        LogError("FindNextBlockPos failed for %s while writing block", pos.ToString());
        return FlatFilePos();
    }
    AutoFile file{OpenBlockFile(pos, /*fReadOnly=*/false)};
    if (file.IsNull()) {
        LogError("OpenBlockFile failed for %s while writing block", pos.ToString());
        m_opts.notifications.fatalError(_("Failed to write block."));
        return FlatFilePos();
    }
    {
        BufferedWriter fileout{file};

        // Write index header
        fileout << GetParams().MessageStart() << block_size;
        pos.nPos += STORAGE_HEADER_BYTES;
        // Write block
        if (legacy_storage) {
            fileout << legacy::TX_LEGACY(block);
        } else {
            fileout << TX_WITH_WITNESS(block);
        }
    }

    if (file.fclose() != 0) {
        LogError("Failed to close block file %s: %s", pos.ToString(), SysErrorString(errno));
        m_opts.notifications.fatalError(_("Failed to close file when writing block."));
        return FlatFilePos();
    }

    return pos;
}

static auto InitBlocksdirXorKey(const BlockManager::Options& opts)
{
    // Bytes are serialized without length indicator, so this is also the exact
    // size of the XOR-key file.
    std::array<std::byte, Obfuscation::KEY_SIZE> obfuscation{};

    // Consider this to be the first run if the blocksdir contains only hidden
    // files (those which start with a .). Checking for a fully-empty dir would
    // be too aggressive as a .lock file may have already been written.
    bool first_run = true;
    for (const auto& entry : fs::directory_iterator(opts.blocks_dir)) {
        const std::string path = fs::PathToString(entry.path().filename());
        if (!entry.is_regular_file() || !path.starts_with('.')) {
            first_run = false;
            break;
        }
    }

    if (opts.use_xor && first_run) {
        // Only use random fresh key when the boolean option is set and on the
        // very first start of the program.
        FastRandomContext{}.fillrand(obfuscation);
    }

    const fs::path xor_key_path{opts.blocks_dir / "xor.dat"};
    if (fs::exists(xor_key_path)) {
        // A pre-existing xor key file has priority.
        AutoFile xor_key_file{fsbridge::fopen(xor_key_path, "rb")};
        xor_key_file >> obfuscation;
    } else {
        // Create initial or missing xor key file
        AutoFile xor_key_file{fsbridge::fopen(xor_key_path,
#ifdef __MINGW64__
            "wb" // Temporary workaround for https://github.com/bitcoin/bitcoin/issues/30210
#else
            "wbx"
#endif
        )};
        xor_key_file << obfuscation;
        if (xor_key_file.fclose() != 0) {
            throw std::runtime_error{strprintf("Error closing XOR key file %s: %s",
                                               fs::PathToString(xor_key_path),
                                               SysErrorString(errno))};
        }
    }
    // If the user disabled the key, it must be zero.
    if (!opts.use_xor && obfuscation != decltype(obfuscation){}) {
        throw std::runtime_error{
            strprintf("The blocksdir XOR-key can not be disabled when a random key was already stored! "
                      "Stored key: '%s', stored path: '%s'.",
                      HexStr(obfuscation), fs::PathToString(xor_key_path)),
        };
    }
    LogInfo("Using obfuscation key for blocksdir *.dat files (%s): '%s'\n", fs::PathToString(opts.blocks_dir), HexStr(obfuscation));
    return Obfuscation{obfuscation};
}

BlockManager::BlockManager(const util::SignalInterrupt& interrupt, Options opts)
    : m_prune_mode{opts.prune_target > 0},
      m_obfuscation{InitBlocksdirXorKey(opts)},
      m_opts{std::move(opts)},
      m_block_file_seq{FlatFileSeq{m_opts.blocks_dir, "blk", m_opts.fast_prune ? 0x4000 /* 16kB */ : BLOCKFILE_CHUNK_SIZE}},
      m_undo_file_seq{FlatFileSeq{m_opts.blocks_dir, "rev", UNDOFILE_CHUNK_SIZE}},
      m_interrupt{interrupt}
{
    WITH_LOCK(cs_main, CheckFm2CheckpointAuthority());
    m_block_tree_db = std::make_unique<BlockTreeDB>(m_opts.block_tree_db_params);

    // The persisted finality pin outlives both databases (it lives beside the
    // block files) so no reindex or restart can reopen a fork below accepted
    // finality. Until its hash is present in the index it is a pending pin:
    // it already bounds RaiseFinalityAnchor (monotone) and starts being
    // enforced the moment the block is (re)indexed. FAIL CLOSED: a pin file
    // that exists but cannot be validated refuses startup -- running without
    // the protection it was supposed to carry is never the silent default.
    {
        FinalityPin pin;
        std::string pin_error;
        switch (ReadFinalityPinFile(FinalityPinPath(), m_opts.chainparams.MessageStart(), pin, pin_error)) {
        case FinalityPinFileStatus::ABSENT:
            break;
        case FinalityPinFileStatus::VALID:
            m_finality_anchor = std::make_pair(pin.height, pin.hash);
            LogInfo("finality pin: loaded checkpoint %d %s", pin.height, pin.hash.ToString());
            break;
        case FinalityPinFileStatus::INVALID:
            throw std::runtime_error{strprintf(
                "The finality pin file is invalid: %s. Refusing to start without the finality protection it "
                "recorded. Restore the file from a backup, or delete it only after deliberate operator review.",
                pin_error)};
        }
    }

    if (m_opts.block_tree_db_params.wipe_data) {
        m_block_tree_db->WriteReindexing(true);
        m_blockfiles_indexed = false;
        // If we're reindexing in prune mode, wipe away unusable block files and all undo data files
        if (m_prune_mode) {
            CleanupBlockRevFiles();
        }
    }
}

class ImportingNow
{
    std::atomic<bool>& m_importing;

public:
    ImportingNow(std::atomic<bool>& importing) : m_importing{importing}
    {
        assert(m_importing == false);
        m_importing = true;
    }
    ~ImportingNow()
    {
        assert(m_importing == true);
        m_importing = false;
    }
};

void ImportBlocks(ChainstateManager& chainman, std::span<const fs::path> import_paths)
{
    ImportingNow imp{chainman.m_blockman.m_importing};

    // -reindex
    if (!chainman.m_blockman.m_blockfiles_indexed) {
        int total_files{0};
        while (fs::exists(chainman.m_blockman.GetBlockPosFilename(FlatFilePos(total_files, 0)))) {
            total_files++;
        }

        // Map of disk positions for blocks with unknown parent (only used for reindex);
        // parent hash -> child disk position, multiple children can have the same parent.
        std::multimap<uint256, FlatFilePos> blocks_with_unknown_parent;

        for (int nFile{0}; nFile < total_files; ++nFile) {
            FlatFilePos pos(nFile, 0);
            AutoFile file{chainman.m_blockman.OpenBlockFile(pos, /*fReadOnly=*/true)};
            if (file.IsNull()) {
                break; // This error is logged in OpenBlockFile
            }
            LogInfo("Reindexing block file blk%05u.dat (%d%% complete)...", (unsigned int)nFile, nFile * 100 / total_files);
            chainman.LoadExternalBlockFile(file, &pos, &blocks_with_unknown_parent);
            if (chainman.m_interrupt) {
                LogInfo("Interrupt requested. Exit reindexing.");
                return;
            }
        }
        WITH_LOCK(::cs_main, chainman.m_blockman.m_block_tree_db->WriteReindexing(false));
        chainman.m_blockman.m_blockfiles_indexed = true;
        LogInfo("Reindexing finished");
        // To avoid ending up in a situation without genesis block, re-try initializing (no-op if reindexing worked):
        chainman.ActiveChainstate().LoadGenesisBlock();
    }

    // -loadblock=
    for (const fs::path& path : import_paths) {
        AutoFile file{fsbridge::fopen(path, "rb")};
        if (!file.IsNull()) {
            LogInfo("Importing blocks file %s...", fs::PathToString(path));
            chainman.LoadExternalBlockFile(file);
            if (chainman.m_interrupt) {
                LogInfo("Interrupt requested. Exit block importing.");
                return;
            }
        } else {
            LogWarning("Could not open blocks file %s", fs::PathToString(path));
        }
    }

    // scan for better chains in the block chain database, that are not yet connected in the active best chain
    if (auto result = chainman.ActivateBestChains(); !result) {
        chainman.GetNotifications().fatalError(util::ErrorString(result));
    }
    // End scope of ImportingNow
}

std::ostream& operator<<(std::ostream& os, const BlockfileType& type) {
    switch(type) {
        case BlockfileType::NORMAL: os << "normal"; break;
        case BlockfileType::ASSUMED: os << "assumed"; break;
        default: os.setstate(std::ios_base::failbit);
    }
    return os;
}

std::ostream& operator<<(std::ostream& os, const BlockfileCursor& cursor) {
    os << strprintf("BlockfileCursor(file_num=%d, undo_height=%d)", cursor.file_num, cursor.undo_height);
    return os;
}
} // namespace node
