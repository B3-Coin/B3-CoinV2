// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#include <node/finality_tracker.h>

#include <chain.h>
#include <consensus/era.h>
#include <crypto/bls.h>
#include <hash.h>
#include <serialize.h>
#include <streams.h>

#include <algorithm>
#include <array>
#include <ios>
#include <limits>
#include <map>
#include <span>

namespace node {
namespace {

constexpr uint16_t WARM_VERSION{1};
constexpr size_t MAX_WARM_BYTES{64U * 1024 * 1024};
constexpr int MAX_WARM_UNDO{1'440};

struct WarmContext {
    int legacy_height;
    int first_pos_height;
    int undo_depth;
    uint256 configuration;
};

std::optional<WarmContext> GetWarmContext(const Consensus::Params& params)
{
    if (!params.fm2_regtest_vault || !params.fm2_regtest_checkpoint_authority ||
        params.fm2_regtest_checkpoint_authority->IsNull() || !params.legacy_final_hash ||
        params.legacy_final_hash->IsNull() || !params.modern_pos || !params.modern_pos->Valid() ||
        params.fresh_lineage || params.h1) return std::nullopt;
    const auto legacy{Consensus::LegacyFinalHeight(params)};
    const auto first_pos{Consensus::ModernPosStartHeight(params)};
    if (!legacy || !first_pos) return std::nullopt;
    const auto& pos{*params.modern_pos};
    HashWriter hash;
    hash << params.hashGenesisBlock << *params.legacy_final_hash << *params.fm2_regtest_checkpoint_authority
         << *legacy << *first_pos << pos.finality_epoch_blocks << pos.checkpoint_interval
         << pos.checkpoint_depth << pos.max_epoch_extension << pos.min_finality_set
         << pos.reorg_horizon.value_or(-1);
    return WarmContext{*legacy, *first_pos, std::min(MAX_WARM_UNDO, pos.reorg_horizon.value_or(MAX_WARM_UNDO)),
                       hash.GetHash()};
}

class WarmWriter
{
public:
    void write(std::span<const std::byte> in)
    {
        if (in.size() > MAX_WARM_BYTES - bytes.size()) throw std::ios_base::failure("warm finality component exceeds cap");
        bytes.write(in);
    }

    template <typename T>
    WarmWriter& operator<<(const T& value)
    {
        ::Serialize(*this, value);
        return *this;
    }

    DataStream bytes;
};

void Require(bool condition)
{
    if (!condition) throw std::ios_base::failure("invalid warm finality component");
}

size_t Count(SpanReader& in, size_t cap, size_t minimum_record_bytes)
{
    const uint64_t count{ReadCompactSize(in, /*range_check=*/false)};
    Require(count <= cap && count <= in.size() / minimum_record_bytes);
    return static_cast<size_t>(count);
}

bool ReadFlag(SpanReader& in)
{
    uint8_t flag;
    in >> flag;
    Require(flag <= 1);
    return flag != 0;
}

bool HasNonzeroKey(std::span<const unsigned char> key)
{
    return std::any_of(key.begin(), key.end(), [](unsigned char c) { return c != 0; });
}

using SnapshotPtr = std::shared_ptr<const ValidatorSetSnapshot>;

std::array<SnapshotPtr, 4> StateSnapshots(const FinalityTracker::State& state)
{
    return {state.bootstrap, state.previous, state.current, state.next};
}

} // namespace

bool FinalityTracker::EncodeRegtestWarmState(DataStream& out, const CBlockIndex& tip, const Consensus::Params& params) const
{
    const auto context{GetWarmContext(params)};
    const auto tip_hash{tip.GetBlockHash()};
    if (!context || tip.nHeight < context->first_pos_height || !Synced(tip_hash) ||
        !m_stakes.Synced(tip_hash) || !m_bindings.Synced(tip_hash)) return false;

    const auto count{std::min({m_undo.size(), m_stakes.m_undo.size(), static_cast<size_t>(context->undo_depth),
                               static_cast<size_t>(static_cast<int64_t>(tip.nHeight) - m_bindings.m_warm_undo_floor)})};
    const int floor{tip.nHeight - static_cast<int>(count)};
    const size_t first{m_undo.size() - count};
    const size_t first_stake{m_stakes.m_undo.size() - count};
    std::map<const ValidatorSetSnapshot*, uint32_t> ids;
    std::vector<SnapshotPtr> sets;
    const auto add_snapshots{[&](const State& state) {
        for (const auto& set : StateSnapshots(state)) {
            if (set && ids.try_emplace(set.get(), static_cast<uint32_t>(sets.size() + 1)).second) sets.push_back(set);
        }
    }};
    add_snapshots(m_state);
    for (size_t i{first}; i < m_undo.size(); ++i) {
        if (m_undo[i].previous) add_snapshots(*m_undo[i].previous);
    }

    try {
        WarmWriter writer;
        writer << WARM_VERSION << context->configuration << tip_hash << tip.nHeight;
        WriteCompactSize(writer, count);
        WriteCompactSize(writer, sets.size());
        for (const auto& set : sets) {
            writer << set->Epoch() << set->SetHash();
            WriteCompactSize(writer, set->Members().size());
            for (const auto& member : set->Members()) {
                writer << member.validator_key << member.bls_pubkey << member.weight << member.binding_seq;
            }
        }

        const auto write_state{[&](const State& state) {
            writer << uint8_t{state.bootstrapped} << state.epoch;
            for (const auto& set : StateSnapshots(state)) writer << (set ? ids.at(set.get()) : uint32_t{0});
            writer << uint8_t{state.handover_certified} << uint8_t{state.lineage_broken}
                   << uint8_t{state.finalized.has_value()};
            if (state.finalized) {
                writer << state.finalized->height << state.finalized->block_hash << state.finalized->epoch
                       << state.finalized->certified_at;
            }
        }};
        writer << m_state.epoch_starts;
        write_state(m_state);
        for (size_t i{first}; i < m_undo.size(); ++i) {
            const auto& undo{m_undo[i]};
            writer << undo.block_hash << uint8_t{undo.previous.has_value()};
            if (undo.previous) {
                WriteCompactSize(writer, undo.epoch_count);
                write_state(*undo.previous);
            }
        }

        const auto write_stake{[&](const StakeTracker::Entry& entry) {
            writer << entry.amount << entry.key << entry.creation_height;
        }};
        WriteCompactSize(writer, m_stakes.m_stakes.size());
        for (const auto& [outpoint, entry] : m_stakes.m_stakes) {
            writer << outpoint;
            write_stake(entry);
        }
        for (size_t i{first_stake}; i < m_stakes.m_undo.size(); ++i) {
            const auto& undo{m_stakes.m_undo[i]};
            writer << undo.hash;
            WriteCompactSize(writer, undo.changes.size());
            for (const auto& [outpoint, entry] : undo.changes) {
                writer << outpoint << uint8_t{entry.has_value()};
                if (entry) write_stake(*entry);
            }
        }

        const auto write_binding{[&](const modern::BindingRecord& record) {
            writer << record.bls_pubkey << record.seq << record.height;
        }};
        const auto& bindings{m_bindings.m_index};
        WriteCompactSize(writer, bindings.m_by_validator.size());
        for (const auto& [key, record] : bindings.m_by_validator) {
            writer << key;
            write_binding(record);
        }
        const auto binding_start{std::upper_bound(bindings.m_heights.begin(), bindings.m_heights.end(), floor)};
        WriteCompactSize(writer, bindings.m_heights.end() - binding_start);
        for (auto it{binding_start}; it != bindings.m_heights.end(); ++it) {
            writer << *it;
            const auto& changes{bindings.m_undo[it - bindings.m_heights.begin()]};
            WriteCompactSize(writer, changes.size());
            for (const auto& undo : changes) {
                writer << undo.validator_key << uint8_t{undo.previous.has_value()};
                if (undo.previous) write_binding(*undo.previous);
            }
        }
        out.write(std::span{writer.bytes.data(), writer.bytes.size()});
        return true;
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

bool FinalityTracker::RestoreRegtestWarmState(SpanReader& in, const CBlockIndex& tip, const Consensus::Params& params)
{
    const auto context{GetWarmContext(params)};
    if (!context || tip.nHeight < context->first_pos_height || in.size() > MAX_WARM_BYTES) return false;

    try {
        uint16_t version;
        uint256 configuration, tip_hash;
        int tip_height;
        in >> version >> configuration >> tip_hash >> tip_height;
        Require(version == WARM_VERSION && configuration == context->configuration &&
                tip_height == tip.nHeight && tip_hash == tip.GetBlockHash());
        const size_t depth{Count(in, std::min(context->undo_depth, tip_height - context->legacy_height), 33)};
        const int floor{tip_height - static_cast<int>(depth)};
        std::vector<const CBlockIndex*> suffix(depth);
        const CBlockIndex* block{&tip};
        for (size_t i{depth}; i > 0; --i) {
            Require(block && block->nHeight == floor + static_cast<int>(i));
            suffix[i - 1] = block;
            block = block->pprev;
        }

        std::vector<SnapshotPtr> sets{nullptr};
        const size_t set_count{Count(in, 4 * (depth + 1), 41)};
        for (size_t i{0}; i < set_count; ++i) {
            uint64_t epoch;
            uint256 hash;
            in >> epoch >> hash;
            const size_t members{Count(in, modern::MAX_FINALITY_SET, 92)};
            Require(members != 0 && epoch <= static_cast<uint64_t>(tip_height - context->first_pos_height + 1));
            std::map<ValidatorKey, CAmount> weights;
            FinalityBindingIndex bindings;
            constexpr auto max_weight{static_cast<uint64_t>(std::numeric_limits<CAmount>::max() / modern::FINALITY_WEIGHT_UNIT)};
            for (size_t member{0}; member < members; ++member) {
                modern::ValidatorKeyBytes key;
                modern::BindingRecord binding;
                uint64_t weight;
                in >> key >> binding.bls_pubkey >> weight >> binding.seq;
                Require(HasNonzeroKey(key) && !binding.IsRevoked() && !bindings.OwnerOf(binding.bls_pubkey) &&
                        (weights.empty() || weights.rbegin()->first < key) && weight != 0 && weight <= max_weight);
                const CAmount amount{static_cast<CAmount>(weight * modern::FINALITY_WEIGHT_UNIT)};
                weights.emplace(key, amount);
                bindings.Set(key, binding);
            }
            auto set{ValidatorSetSnapshot::Build(epoch, weights, bindings)};
            Require(set && set->SetHash() == hash);
            sets.push_back(std::make_shared<const ValidatorSetSnapshot>(std::move(*set)));
        }

        FinalityTracker decoded;
        const size_t epoch_count{Count(in, tip_height - context->first_pos_height + 1, sizeof(int))};
        Require(epoch_count != 0);
        auto& epochs{decoded.m_state.epoch_starts};
        epochs.reserve(epoch_count);
        for (size_t i{0}; i < epoch_count; ++i) {
            int start;
            in >> start;
            Require(start <= tip_height && (epochs.empty() ? start == context->first_pos_height :
                        start > epochs.back() && start - epochs.back() >= params.modern_pos->finality_epoch_blocks));
            epochs.push_back(start);
        }
        const auto read_state{[&](State& state, const int height, const size_t count) {
            state.bootstrapped = ReadFlag(in);
            in >> state.epoch;
            for (auto* set : {&state.bootstrap, &state.previous, &state.current, &state.next}) {
                uint32_t id;
                in >> id;
                Require(id < sets.size());
                *set = sets[id];
            }
            state.handover_certified = ReadFlag(in);
            state.lineage_broken = ReadFlag(in);
            if (ReadFlag(in)) {
                FinalizedCheckpoint finalized;
                in >> finalized.height >> finalized.block_hash >> finalized.epoch >> finalized.certified_at;
                Require(finalized.height >= context->first_pos_height && finalized.height < finalized.certified_at &&
                        finalized.certified_at <= height && finalized.epoch <= state.epoch);
                const auto* checkpoint{tip.GetAncestor(finalized.height)};
                Require(checkpoint && checkpoint->GetBlockHash() == finalized.block_hash);
                state.finalized = finalized;
            }
            Require(count <= epochs.size() && (count == 0 || epochs[count - 1] <= height) &&
                    (count == epochs.size() || epochs[count] > height) &&
                    (count == 0 ? state.epoch == 0 : state.epoch == count - 1));
            if (state.bootstrapped) {
                Require(count != 0 && state.bootstrap && state.bootstrap->Epoch() == 0 && state.current &&
                        state.current->Epoch() == state.epoch && state.next && state.next->Epoch() == state.epoch + 1 &&
                        (state.epoch == 0 ? !state.previous : state.previous && state.previous->Epoch() == state.epoch - 1) &&
                        (!state.handover_certified || (state.finalized && state.finalized->epoch == state.epoch)) &&
                        (!state.handover_certified || !state.lineage_broken));
            } else {
                Require(!state.bootstrap && !state.previous && !state.current && !state.next &&
                        !state.finalized && !state.handover_certified && !state.lineage_broken && count <= 1);
            }
        }};
        read_state(decoded.m_state, tip_height, epochs.size());
        for (const auto* index : suffix) {
            Undo& undo{decoded.m_undo.emplace_back()};
            in >> undo.block_hash;
            Require(undo.block_hash == index->GetBlockHash());
            const bool has_state{ReadFlag(in)};
            Require(has_state == (index->nHeight >= context->first_pos_height));
            if (has_state) {
                undo.epoch_count = Count(in, epochs.size(), 1);
                read_state(undo.previous.emplace(), index->nHeight - 1, undo.epoch_count);
            }
        }

        const auto read_stake{[&](StakeTracker::Entry& entry, int max_height) {
            in >> entry.amount >> entry.key >> entry.creation_height;
            Require(entry.amount > 0 && MoneyRange(entry.amount) && HasNonzeroKey(entry.key) &&
                    entry.creation_height > context->legacy_height && entry.creation_height <= max_height);
        }};
        auto& stakes{decoded.m_stakes};
        const size_t stake_count{Count(in, MAX_WARM_BYTES / 80, 80)};
        for (size_t i{0}; i < stake_count; ++i) {
            COutPoint outpoint;
            StakeTracker::Entry entry;
            in >> outpoint;
            read_stake(entry, tip_height);
            Require(!outpoint.IsNull() && (stakes.m_stakes.empty() || stakes.m_stakes.rbegin()->first < outpoint));
            stakes.m_stakes.emplace(outpoint, entry);
        }
        for (const auto* index : suffix) {
            auto& undo{stakes.m_undo.emplace_back()};
            in >> undo.hash;
            Require(undo.hash == index->GetBlockHash());
            const size_t touched{Count(in, MAX_WARM_BYTES / 37, 37)};
            for (size_t i{0}; i < touched; ++i) {
                auto& [outpoint, previous]{undo.changes.emplace_back()};
                in >> outpoint;
                Require(!outpoint.IsNull());
                if (ReadFlag(in)) read_stake(previous.emplace(), index->nHeight);
            }
        }

        const auto read_binding{[&](modern::BindingRecord& binding, int max_height) {
            in >> binding.bls_pubkey >> binding.seq >> binding.height;
            Require(binding.height > context->legacy_height && binding.height <= max_height &&
                    (binding.IsRevoked() || bls::PublicKey::Decode(binding.bls_pubkey).has_value()));
        }};
        auto& bindings{decoded.m_bindings.m_index};
        const size_t binding_count{Count(in, MAX_WARM_BYTES / 88, 88)};
        for (size_t i{0}; i < binding_count; ++i) {
            modern::ValidatorKeyBytes key;
            modern::BindingRecord binding;
            in >> key;
            read_binding(binding, tip_height);
            Require(HasNonzeroKey(key) && (bindings.m_by_validator.empty() || bindings.m_by_validator.rbegin()->first < key) &&
                    !bindings.OwnerOf(binding.bls_pubkey));
            bindings.Set(key, binding);
        }
        const size_t binding_undo_count{Count(in, depth, 5)};
        int previous_height{floor};
        for (size_t i{0}; i < binding_undo_count; ++i) {
            int height;
            in >> height;
            Require(height > previous_height && height <= tip_height);
            previous_height = height;
            bindings.m_heights.push_back(height);
            const size_t touched{Count(in, MAX_WARM_BYTES / 33, 33)};
            Require(touched != 0);
            auto& changes{bindings.m_undo.emplace_back()};
            for (size_t j{0}; j < touched; ++j) {
                auto& undo{changes.emplace_back()};
                in >> undo.validator_key;
                Require(HasNonzeroKey(undo.validator_key));
                if (ReadFlag(in)) read_binding(undo.previous.emplace(), height);
            }
        }
        Require(in.empty());

        // Check the undo stream against its tip maps in scratch space. This
        // walks only retained deltas and rejects malformed rollback records
        // before any live tracker state has been replaced.
        auto stake_check{stakes.m_stakes};
        for (size_t i{depth}; i > 0; --i) {
            const int height{suffix[i - 1]->nHeight};
            const auto& changes{stakes.m_undo[i - 1].changes};
            for (auto it{changes.rbegin()}; it != changes.rend(); ++it) {
                const auto& [outpoint, previous]{*it};
                if (previous) {
                    Require(stake_check.emplace(outpoint, *previous).second);
                } else {
                    const auto found{stake_check.find(outpoint)};
                    Require(found != stake_check.end() && found->second.creation_height == height);
                    stake_check.erase(found);
                }
            }
        }
        FinalityBindingIndex binding_check;
        binding_check.m_by_validator = bindings.m_by_validator;
        binding_check.m_owner_of_key = bindings.m_owner_of_key;
        for (size_t i{bindings.m_heights.size()}; i > 0; --i) {
            const int height{bindings.m_heights[i - 1]};
            const auto& changes{bindings.m_undo[i - 1]};
            for (auto it{changes.rbegin()}; it != changes.rend(); ++it) {
                const auto current{binding_check.Get(it->validator_key)};
                Require(current && current->height == height);
                if (it->previous) {
                    const auto owner{binding_check.OwnerOf(it->previous->bls_pubkey)};
                    Require(it->previous->seq != std::numeric_limits<uint32_t>::max() &&
                            current->seq == it->previous->seq + 1 && (!owner || *owner == it->validator_key));
                } else {
                    Require(current->seq == 0);
                }
                binding_check.Restore(*it);
            }
        }

        decoded.m_synced_tip = stakes.m_synced_tip = decoded.m_bindings.m_synced_tip = tip_hash;
        decoded.m_synced_height = stakes.m_synced_height = decoded.m_bindings.m_synced_height = tip_height;
        decoded.m_bindings.m_warm_undo_floor = floor;
        decoded.m_dirty = stakes.m_dirty = decoded.m_bindings.m_dirty = false;
        decoded.m_rebuilds = m_rebuilds;
        decoded.m_blocks_read = m_blocks_read;
        decoded.m_undo_disconnects = m_undo_disconnects;
        stakes.m_rebuilds = m_stakes.m_rebuilds;
        stakes.m_blocks_read = m_stakes.m_blocks_read;
        stakes.m_undo_disconnects = m_stakes.m_undo_disconnects;
        *this = std::move(decoded);
        return true;
    } catch (const std::ios_base::failure&) {
        return false;
    }
}

} // namespace node
