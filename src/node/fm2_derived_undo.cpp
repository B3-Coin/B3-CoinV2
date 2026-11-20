// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#include <chain.h>
#include <hash.h>
#include <kernel/types.h>
#include <logging.h>
#include <node/blockstorage.h>
#include <node/bridge_state.h>
#include <node/finality_tracker.h>
#include <node/flowmesh_checkpoint_index.h>
#include <node/flowmesh_vault_index.h>
#include <node/fm2_regtest_checkpoint.h>
#include <node/fn_seat_index.h>
#include <streams.h>
#include <util/fs_helpers.h>
#include <validation.h>

#include <algorithm>
#include <array>
#include <span>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace {

constexpr char UNDO_FILENAME[]{"fm2-derived-undo.dat"};
constexpr std::array<uint8_t, 8> UNDO_MAGIC{'B', '3', 'F', 'M', '2', 'U', 'N', 'D'};
constexpr uint32_t UNDO_VERSION{1};
constexpr size_t MAX_FILE_SIZE{128 * 1024 * 1024};
constexpr size_t MAX_SECTION_SIZE{64 * 1024 * 1024};
constexpr int MAX_ANCESTOR_DISTANCE{1'440};

enum Section { FINALITY, VAULT_V2, BRIDGE, FN, CHECKPOINTS, LEGACY_VAULT, SECTION_COUNT };
using Sections = std::array<DataStream, SECTION_COUNT>;
using SectionViews = std::array<std::span<const std::byte>, SECTION_COUNT>;

std::vector<std::byte> ReadFile(const fs::path& path)
{
    if (!fs::is_regular_file(path)) throw std::runtime_error("expected a regular file");
    const auto size{fs::file_size(path)};
    if (size > MAX_FILE_SIZE) throw std::runtime_error("file exceeds size limit");
    AutoFile file{fsbridge::fopen(path, "rb")};
    if (file.IsNull()) throw std::runtime_error("cannot open undo file");
    std::vector<std::byte> data(static_cast<size_t>(size));
    if (!data.empty()) file.read(data);
    return data;
}

// This file is derived from a previously validated chain. Its checksum guards
// against interrupted writes and corruption. The chain and configuration
// checks guard against reusing a valid file on a different history.
SectionViews ReadSections(std::span<const std::byte> bytes, const Consensus::Params& params,
                          const CChain& chain, const CBlockIndex*& saved)
{
    const size_t checksum_size{uint256{}.size()};
    if (bytes.size() <= checksum_size) throw std::runtime_error("truncated file");
    const auto body{bytes.first(bytes.size() - checksum_size)};
    SpanReader footer{bytes.last(checksum_size)};
    uint256 checksum;
    footer >> checksum;
    if (Hash(body) != checksum) throw std::runtime_error("checksum mismatch");

    SpanReader in{body};
    std::array<uint8_t, UNDO_MAGIC.size()> magic;
    uint32_t version;
    uint256 genesis, config, hash;
    int32_t height;
    in >> magic >> version >> genesis >> config >> height >> hash;
    if (magic != UNDO_MAGIC || version != UNDO_VERSION) throw std::runtime_error("unsupported file format");
    if (genesis != params.hashGenesisBlock || config != *params.fm2_durable_undo_config) {
        throw std::runtime_error("different chain configuration");
    }
    const int horizon{params.modern_pos->reorg_horizon.value_or(MAX_ANCESTOR_DISTANCE)};
    if (height < 1 || height > chain.Height() || chain.Height() - height > std::min(horizon, MAX_ANCESTOR_DISTANCE) ||
        chain[height]->GetBlockHash() != hash) {
        throw std::runtime_error("saved tip is outside the recent active chain");
    }
    saved = chain[height];

    SectionViews sections;
    for (auto& section : sections) {
        uint32_t size;
        in >> size;
        if (size > MAX_SECTION_SIZE || size > in.size()) throw std::runtime_error("invalid section size");
        section = body.subspan(body.size() - in.size(), size);
        in.ignore(size);
    }
    if (!in.empty() || sections[FINALITY].empty() || sections[VAULT_V2].empty()) {
        throw std::runtime_error("invalid section layout");
    }
    return sections;
}

void WriteSections(const fs::path& path, const Consensus::Params& params, const CBlockIndex& tip,
                   const Sections& sections)
{
    DataStream header;
    header << UNDO_MAGIC << UNDO_VERSION << params.hashGenesisBlock << *params.fm2_durable_undo_config
           << static_cast<int32_t>(tip.nHeight) << tip.GetBlockHash();
    size_t size{header.size() + uint256{}.size() + sections.size() * sizeof(uint32_t)};
    for (const auto& section : sections) {
        if (section.size() > MAX_SECTION_SIZE) throw std::runtime_error("section exceeds size limit");
        size += section.size();
    }
    if (size > MAX_FILE_SIZE) throw std::runtime_error("file exceeds size limit");

    fs::path tmp{path};
    tmp += ".tmp";
    try {
        AutoFile file{fsbridge::fopen(tmp, "wb")};
        if (file.IsNull()) throw std::runtime_error("cannot open temporary file");
        HashedSourceWriter out{file};
        out.write(std::span{header.data(), header.size()});
        for (const auto& section : sections) {
            out << static_cast<uint32_t>(section.size());
            if (!section.empty()) out.write(std::span{section.data(), section.size()});
        }
        file << out.GetHash();
        if (!file.Commit()) throw std::runtime_error("cannot commit temporary file");
        if (file.fclose() != 0) throw std::runtime_error("cannot close temporary file");
        if (!RenameOver(tmp, path)) throw std::runtime_error("cannot replace undo file");
        DirectoryCommit(path.parent_path());
    } catch (...) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        throw;
    }
}

template <typename Tracker>
std::unique_ptr<Tracker> RestoreSection(std::span<const std::byte> section, const CBlockIndex& tip,
                                       const Consensus::Params& params, const char* name) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (section.empty()) return {};
    auto tracker{std::make_unique<Tracker>()};
    SpanReader in{section};
    if (!tracker->RestoreRegtestWarmState(in, tip, params) || !in.empty()) {
        throw std::runtime_error(strprintf("invalid %s state", name));
    }
    return tracker;
}

template <typename Tracker>
void SaveSection(DataStream& out, const std::unique_ptr<Tracker>& tracker, const CBlockIndex& tip,
                 const Consensus::Params& params) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    if (tracker && !tracker->EncodeRegtestWarmState(out, tip, params)) out.clear();
}

} // namespace

void Chainstate::LoadFm2DerivedUndo(const CBlockIndex& tip)
{
    AssertLockHeld(cs_main);
    const auto role{GetRole()};
    if (m_from_snapshot_blockhash || !role.validated || role.historical || m_blockman.LoadingBlocks()) return;
    const auto& params{m_chainman.GetConsensus()};
    const fs::path path{m_blockman.m_opts.blocks_dir / UNDO_FILENAME};
    try {
        if (fs::exists(path)) {
            const auto data{ReadFile(path)};
            const CBlockIndex* saved{nullptr};
            const auto sections{ReadSections(data, params, m_chain, saved)};
            auto finality{RestoreSection<node::FinalityTracker>(sections[FINALITY], *saved, params, "finality")};
            auto native{RestoreSection<node::Fm2RegtestCheckpointIndex>(sections[VAULT_V2], *saved, params, "VaultV2")};
            auto bridge{RestoreSection<node::BridgeStateTracker>(sections[BRIDGE], *saved, params, "bridge")};
            auto fn{RestoreSection<node::FnSeatTracker>(sections[FN], *saved, params, "FN seats")};
            auto checkpoints{RestoreSection<node::FlowMeshCheckpointTracker>(sections[CHECKPOINTS], *saved, params, "legacy checkpoints")};
            auto vault{RestoreSection<node::FlowMeshVaultTracker>(sections[LEGACY_VAULT], *saved, params, "legacy vault")};
            auto bindings{std::make_unique<node::FinalityBindingTracker>(finality->Bindings())};

            m_finality_tracker = std::move(finality);
            m_finality_bindings = std::move(bindings);
            m_fm2_regtest_checkpoints = std::move(native);
            if (bridge) m_bridge_state = std::move(bridge);
            if (fn) m_fn_seats = std::move(fn);
            if (checkpoints) m_flowmesh_checkpoints = std::move(checkpoints);
            if (vault) m_flowmesh_vaults = std::move(vault);
            m_fm2_undo_written_tip = saved->GetBlockHash();
            m_fm2_undo_restored_height = saved->nHeight;
            ++m_fm2_undo_loads;
            LogInfo("FlowMesh regtest: restored durable undo at height %d (coins tip %d)", saved->nHeight, tip.nHeight);
        }
    } catch (const std::exception& e) {
        ++m_fm2_undo_rejected;
        LogWarning("FlowMesh regtest: replaying without durable undo (%s)", e.what());
    }

    // Catch up a restored ancestor before a new block or flush needs these
    // histories. With no cached state, establish the histories once here.
    if (m_finality_bindings) m_finality_bindings->Sync(m_chain, m_blockman, params, tip);
    bool seats_ready{false};
    if (Consensus::FlowMeshSeatBindingRulesActive(tip.nHeight, params)) {
        seats_ready = ModernFnSeats().Sync(m_chain, m_blockman, params, tip);
    }
    bool vault_ready{false};
    if (Consensus::FlowMeshVaultPreparationRulesActive(tip.nHeight, params)) {
        vault_ready = ModernFlowMeshVaults().Sync(m_chain, m_blockman, params, tip);
    }
    if (seats_ready && vault_ready && Consensus::FlowMeshRulesActive(tip.nHeight, params)) {
        ModernFlowMeshCheckpoints().Sync(m_chain, m_blockman, params, m_fn_seats->Index(), m_flowmesh_vaults->Index(), tip);
    }
}

void Chainstate::SaveFm2DerivedUndo(const CBlockIndex& tip)
{
    AssertLockHeld(cs_main);
    const auto role{GetRole()};
    if (m_from_snapshot_blockhash || !role.validated || role.historical || m_blockman.LoadingBlocks() ||
        tip.GetBlockHash() == m_fm2_undo_written_tip) return;
    const auto& params{m_chainman.GetConsensus()};
    try {
        Sections sections;
        SaveSection(sections[FINALITY], m_finality_tracker, tip, params);
        if (sections[FINALITY].empty() || !m_fm2_regtest_checkpoints) return;
        // An explicit invalidation can stop at a shorter tip without a new
        // connection to reconcile the lazy VaultV2 index. Trim its detached
        // suffix before encoding the state for the flushed tip.
        std::string error;
        if (!m_fm2_regtest_checkpoints->Sync(m_chain, m_blockman, params, tip, error)) {
            throw std::runtime_error(error);
        }
        SaveSection(sections[VAULT_V2], m_fm2_regtest_checkpoints, tip, params);
        if (sections[VAULT_V2].empty()) return;
        SaveSection(sections[BRIDGE], m_bridge_state, tip, params);
        SaveSection(sections[FN], m_fn_seats, tip, params);
        SaveSection(sections[CHECKPOINTS], m_flowmesh_checkpoints, tip, params);
        SaveSection(sections[LEGACY_VAULT], m_flowmesh_vaults, tip, params);
        WriteSections(m_blockman.m_opts.blocks_dir / UNDO_FILENAME, params, tip, sections);
        m_fm2_undo_written_tip = tip.GetBlockHash();
        ++m_fm2_undo_writes;
        LogInfo("FlowMesh regtest: persisted durable undo at height %d", tip.nHeight);
    } catch (const std::exception& e) {
        LogWarning("FlowMesh regtest: could not persist durable undo (%s)", e.what());
    }
}
