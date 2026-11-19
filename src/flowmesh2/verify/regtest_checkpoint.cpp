// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <flowmesh2/verify/regtest_checkpoint.h>

#include <flowmesh2/core/codec.h>
#include <flowmesh2/core/merkle.h>
#include <flowmesh2/verify/b3verify.h>
#include <hash.h>

#include <algorithm>
#include <array>
#include <ios>
#include <limits>
#include <optional>
#include <set>
#include <string_view>
#include <utility>

namespace flowmesh2::verify {
namespace {

constexpr size_t MAX_CERTIFICATE_BYTES{32 + 1 + BitmapBytesFor(REGTEST_CHECKPOINT_MAX_SEATS) + bls::SIGNATURE_SIZE};

Error Failed(std::string_view detail) { return Error{ErrorCode::VERIFY_FAILED, detail}; }

} // namespace

std::vector<unsigned char> RegtestCheckpoint::Encode() const
{
    if (registrations.size() < REGTEST_CHECKPOINT_MIN_SEATS || registrations.size() > REGTEST_CHECKPOINT_MAX_SEATS ||
        accounts.size() > REGTEST_CHECKPOINT_MAX_ACCOUNTS || withdrawals.size() > MAX_NATIVE_WITHDRAWAL_EFFECTS ||
        certificate.bitmap.size() > BitmapBytesFor(REGTEST_CHECKPOINT_MAX_SEATS) ||
        !std::ranges::all_of(withdrawals, &NativeWithdrawalEffect::IsCanonical)) {
        return std::vector<unsigned char>{};
    }
    std::vector<unsigned char> out;
    VectorWriter writer{out, 0};
    writer << sequence << parent << header << certificate.Encode() << roots;
    WriteCompactSize(writer, registrations.size());
    for (const SeatRegistration& registration : registrations) {
        writer << registration.key.Compressed() << registration.pop.Compressed();
    }
    WriteCompactSize(writer, accounts.size());
    for (const AccountLeafV0& account : accounts) {
        writer << account.Encode();
        if (out.size() > REGTEST_CHECKPOINT_MAX_BYTES) return std::vector<unsigned char>{};
    }
    if (!withdrawals.empty()) WriteCappedVector(writer, withdrawals, MAX_NATIVE_WITHDRAWAL_EFFECTS);
    if (out.size() > REGTEST_CHECKPOINT_MAX_BYTES) return std::vector<unsigned char>{};
    return out;
}

Result<RegtestCheckpoint> RegtestCheckpoint::Decode(std::span<const unsigned char> bytes)
{
    const Result<ProfileParams> profile{DevRegtestProfile(ChainType::REGTEST)};
    if (!profile.has_value()) return profile.error();
    return DecodeExactWith(bytes, REGTEST_CHECKPOINT_MAX_BYTES, [&](SpanReader& reader) {
        RegtestCheckpoint checkpoint;
        reader >> checkpoint.sequence >> checkpoint.parent >> checkpoint.header;
        std::vector<unsigned char> framed;
        ReadCappedVector(reader, framed, MAX_CERTIFICATE_BYTES);
        Result<SlotCertificate> certificate{SlotCertificate::Decode(framed)};
        if (!certificate.has_value()) throw std::ios_base::failure("malformed checkpoint certificate");
        checkpoint.certificate = std::move(*certificate);
        reader >> checkpoint.roots;

        const uint64_t seat_count{ReadCompactSize(reader, /*range_check=*/false)};
        if (seat_count > REGTEST_CHECKPOINT_MAX_SEATS) throw CapExceeded{"checkpoint seat count exceeds cap"};
        if (seat_count < REGTEST_CHECKPOINT_MIN_SEATS) throw std::ios_base::failure("too few checkpoint seats");
        checkpoint.registrations.reserve(seat_count);
        for (uint64_t i{0}; i < seat_count; ++i) {
            std::array<unsigned char, bls::PUBKEY_SIZE> key_bytes{};
            std::array<unsigned char, bls::SIGNATURE_SIZE> pop_bytes{};
            reader >> key_bytes >> pop_bytes;
            const std::optional<bls::PublicKey> key{bls::PublicKey::Decode(key_bytes)};
            const std::optional<bls::Signature> pop{bls::Signature::Decode(pop_bytes)};
            if (!key || !pop) throw std::ios_base::failure("malformed checkpoint seat key or proof of possession");
            checkpoint.registrations.push_back(SeatRegistration{*key, *pop});
        }

        const uint64_t account_count{ReadCompactSize(reader, /*range_check=*/false)};
        if (account_count > REGTEST_CHECKPOINT_MAX_ACCOUNTS) throw CapExceeded{"checkpoint account count exceeds cap"};
        checkpoint.accounts.reserve(account_count);
        for (uint64_t i{0}; i < account_count; ++i) {
            ReadCappedVector(reader, framed, AccountLeafV0::MaxEncodedSize(*profile));
            Result<AccountLeafV0> account{AccountLeafV0::Decode(framed, *profile)};
            if (!account.has_value()) throw std::ios_base::failure("malformed checkpoint account leaf");
            checkpoint.accounts.push_back(std::move(*account));
        }
        if (!reader.empty()) {
            ReadCappedVector(reader, checkpoint.withdrawals, MAX_NATIVE_WITHDRAWAL_EFFECTS);
            if (checkpoint.withdrawals.empty()) throw std::ios_base::failure("explicit empty checkpoint withdrawal vector");
        }
        return checkpoint;
    });
}

uint256 RegtestCheckpoint::Id() const
{
    HashWriter writer{TaggedHash("B3/FlowMeshV2/RegtestCheckpoint")};
    writer << sequence << parent << header.Hash();
    return writer.GetSHA256();
}

uint256 RegtestCheckpointAuthority(const uint256& vault_id, const uint256& domain, const uint256& seat_set_root)
{
    HashWriter writer{TaggedHash("B3/FlowMeshV2/RegtestCheckpointAuthority")};
    writer << vault_id << domain << seat_set_root;
    return writer.GetSHA256();
}

Result<RegtestCheckpointTotals> VerifyRegtestCheckpoint(const RegtestCheckpoint& checkpoint, const uint256& vault_id,
                                                       const uint256& expected_authority)
{
    const SlotHeaderV2& header{checkpoint.header};
    if (checkpoint.sequence == 0 || (checkpoint.sequence == 1) != checkpoint.parent.IsNull() ||
        header.version != SLOT_HEADER_VERSION || header.commitment_version != COMMITMENT_VERSION_V0 ||
        header.height == 0 || header.authority_epoch != 0 || header.anchor.hash.IsNull() ||
        header.anchor.height == std::numeric_limits<uint32_t>::max() ||
        header.facts_from < FactCursor{1, 0} || header.facts_to < header.facts_from ||
        header.facts_to != FactCursor{header.anchor.height + 1, 0}) {
        return Failed("invalid native regtest checkpoint header");
    }
    if (vault_id.IsNull() || expected_authority.IsNull() || header.domain.IsNull() ||
        RegtestCheckpointAuthority(vault_id, header.domain, header.seat_set_root) != expected_authority) {
        return Failed("checkpoint authority differs from the configured regtest authority");
    }
    const Result<ProfileParams> profile{DevRegtestProfile(ChainType::REGTEST)};
    if (!profile.has_value()) return profile.error();
    if (header.profile_hash != ProfileHash(*profile)) return Failed(PROFILE_MISMATCH);
    if (checkpoint.roots.Root() != header.state_root) return Failed("checkpoint state roots differ from the certified header");
    if (checkpoint.accounts.size() > REGTEST_CHECKPOINT_MAX_ACCOUNTS ||
        checkpoint.withdrawals.size() > MAX_NATIVE_WITHDRAWAL_EFFECTS ||
        checkpoint.registrations.size() < REGTEST_CHECKPOINT_MIN_SEATS ||
        checkpoint.registrations.size() > REGTEST_CHECKPOINT_MAX_SEATS) {
        return Failed("checkpoint witness counts are outside the regtest bounds");
    }

    Atoms liability{0};
    std::vector<uint256> leaves;
    leaves.reserve(checkpoint.accounts.size());
    std::optional<AccountId> previous;
    for (const AccountLeafV0& account : checkpoint.accounts) {
        if (!account.IsCanonical(*profile) || (previous && !(*previous < account.account))) {
            return Failed("checkpoint account leaves are not in canonical order");
        }
        for (const AssetBalance& balance : account.balances) {
            if (balance.asset != AssetId::Native()) return Failed("checkpoint contains a non-native liability");
            const Result<Atoms> balance_sum{AddAtoms(balance.available, balance.reserved)};
            if (!balance_sum.has_value()) return balance_sum.error();
            const Result<Atoms> total{AddAtoms(liability, *balance_sum)};
            if (!total.has_value()) return total.error();
            liability = *total;
        }
        previous = account.account;
        leaves.push_back(account.LeafValue());
    }
    if (MerkleRoot(leaves) != checkpoint.roots.accounts) return Failed("checkpoint account witness does not match the certified root");

    Atoms effects{0};
    std::set<uint256> effect_ids;
    for (const auto& withdrawal : checkpoint.withdrawals) {
        if (!withdrawal.IsCanonical() || !effect_ids.insert(withdrawal.id).second) {
            return Failed("checkpoint withdrawal effects are invalid or repeated");
        }
        const auto sum{AddAtoms(effects, withdrawal.amount)};
        if (!sum.has_value()) return sum.error();
        effects = *sum;
    }
    const auto deposits{AddAtoms(liability, effects)};
    if (!deposits.has_value()) return deposits.error();
    std::vector<uint256> totals;
    if (*deposits != 0) {
        totals.push_back(TotalsLeafV0{AssetId::Native(), AssetTotals{.deposits = *deposits, .effects = effects}}.LeafValue());
    }
    if (!checkpoint.withdrawals.empty()) totals.push_back(NativeWithdrawalEffectsLeaf(checkpoint.withdrawals));
    if (MerkleRoot(totals) != checkpoint.roots.totals) return Failed("checkpoint totals differ from native liabilities and withdrawal effects");

    const Result<SeatSet> seats{SeatSet::FromPoP(checkpoint.registrations)};
    if (!seats.has_value()) return seats.error();
    if (const Result<void> certificate{VerifyCertificate(header, checkpoint.certificate, *seats)}; !certificate.has_value()) {
        return certificate.error();
    }
    return Ok(RegtestCheckpointTotals{liability, effects});
}

} // namespace flowmesh2::verify
