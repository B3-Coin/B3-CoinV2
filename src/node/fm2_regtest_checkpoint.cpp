// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#include <node/fm2_regtest_checkpoint.h>

#include <chain.h>
#include <consensus/era.h>
#include <flowmesh2/verify/regtest_checkpoint.h>
#include <modern/fm2_regtest_vault.h>
#include <modern/mpa.h>
#include <node/blockstorage.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <util/chaintype.h>

#include <algorithm>
#include <numeric>
#include <string_view>

namespace node {
using flowmesh2::verify::RegtestCheckpoint;

const CMpaRecord* FindFm2RegtestCheckpoint(const CTransaction& tx)
{
    const auto record{std::find_if(tx.mpa.begin(), tx.mpa.end(), modern::IsFm2RegtestCheckpoint)};
    return record == tx.mpa.end() ? nullptr : &*record;
}

CAmount Fm2RegtestCheckpointIndex::DepositsThrough(int height, const Consensus::Params& params) const
{
    const int offset{height - *params.asset_activation_height};
    return offset < 0 ? 0 : m_marks.at(offset).deposits;
}

bool Fm2RegtestCheckpointIndex::Sync(const CChain& chain, const BlockManager& blockman, const Consensus::Params& params,
                                   const CBlockIndex& target, std::string& error)
{
    AssertLockHeld(cs_main);
    if (chain[target.nHeight] != &target || !params.asset_activation_height || !params.fm2_regtest_checkpoint_authority) {
        error = "checkpoint index has no configured active branch";
        return false;
    }
    const int first{*params.asset_activation_height};
    int height{first + static_cast<int>(m_marks.size()) - 1};
    while (!m_marks.empty() && (height > target.nHeight || chain[height]->GetBlockHash() != m_marks.back().hash)) {
        m_marks.pop_back();
        --height;
    }
    while (!m_checkpoints.empty() && m_checkpoints.back().height > height) m_checkpoints.pop_back();
    while (!m_paid_order.empty()) {
        auto& receipt{m_withdrawals.at(m_paid_order.back())};
        if (receipt.paid->height <= height) break;
        receipt.paid.reset();
        m_paid_order.pop_back();
    }
    while (!m_effect_order.empty() && m_withdrawals.at(m_effect_order.back()).height > height) {
        m_withdrawals.erase(m_effect_order.back());
        m_effect_order.pop_back();
    }
    for (++height; height <= target.nHeight; ++height) {
        CBlock block;
        const CBlockIndex& index{*chain[height]};
        if (!blockman.ReadBlock(block, index)) {
            error = "checkpoint index requires unpruned VaultV2 history";
            return false;
        }
        if (!Append(block, index, params, error)) return false;
    }
    return true;
}

bool Fm2RegtestCheckpointIndex::Append(const CBlock& block, const CBlockIndex& index, const Consensus::Params& params,
                                     std::string& error)
{
    AssertLockHeld(cs_main);
    if (!Consensus::FlowMeshVaultPreparationRulesActive(index.nHeight, params)) return true;
    const auto count{static_cast<size_t>(index.nHeight - *params.asset_activation_height)};
    if (m_marks.size() != count || (count != 0 && m_marks.back().hash != index.pprev->GetBlockHash())) {
        error = "checkpoint index must append in parent order";
        return false;
    }
    const auto profile{flowmesh2::DevRegtestProfile(ChainType::REGTEST)};
    if (!profile.has_value()) {
        error = "checkpoint index has no regtest profile";
        return false;
    }
    const auto profile_hash{flowmesh2::ProfileHash(*profile)};
    const auto seat_pool{flowmesh2::SeatPoolAccount(profile_hash).id};
    const auto treasury{flowmesh2::TreasuryAccount(profile_hash).id};
    CAmount deposits{m_marks.empty() ? 0 : m_marks.back().deposits};
    std::optional<Fm2RegtestCheckpointHead> checkpoint;
    std::vector<flowmesh2::NativeWithdrawalEffect> new_effects;
    std::map<uint256, Fm2RegtestPaidWithdrawal> payouts;
    for (const auto& tx : block.vtx) {
        for (const auto& output : tx->vout) {
            const auto deposit{modern::RecognizeFm2RegtestDeposit(output, index.nHeight, params)};
            if (!deposit || deposit->account == seat_pool || deposit->account == treasury) continue;
            if (deposit->amount > MAX_MONEY - deposits) {
                error = "VaultV2 deposits exceed the native money range";
                return false;
            }
            deposits += deposit->amount;
        }
        if (const auto* record{modern::FindFm2RegtestPayout(*tx)}) {
            const auto claim{modern::DecodeFm2RegtestPayout(*record)};
            const auto receipt{claim ? FindWithdrawal(claim->withdrawal) : std::nullopt};
            if (!receipt || receipt->checkpoint != claim->checkpoint ||
                !payouts.emplace(claim->withdrawal, Fm2RegtestPaidWithdrawal{
                    tx->GetHash().ToUint256(), index.nHeight, index.GetBlockHash()}).second) {
                error = "stored payout does not name an unpaid withdrawal";
                return false;
            }
        }
        if (const auto* record{FindFm2RegtestCheckpoint(*tx)}) {
            // Blocks passed consensus before indexing. Recheck the fixed
            // authority so reopening a datadir with different settings fails.
            const auto proof{RegtestCheckpoint::Decode(record->payload)};
            const auto vault{modern::Fm2RegtestVaultId(params)};
            if (!proof.has_value() || !vault ||
                flowmesh2::verify::RegtestCheckpointAuthority(*vault, proof->header.domain, proof->header.seat_set_root) !=
                    params.fm2_regtest_checkpoint_authority) {
                error = "stored checkpoint does not match the configured authority";
                return false;
            }
            const auto& anchor{proof->header.anchor};
            if (anchor.height >= static_cast<uint32_t>(index.nHeight)) {
                error = "stored checkpoint anchor is outside its parent chain";
                return false;
            }
            if (!MatchesWithdrawalPrefix(proof->withdrawals)) {
                error = "stored checkpoint rewrites earlier withdrawals";
                return false;
            }
            const auto effects{std::accumulate(proof->withdrawals.begin(), proof->withdrawals.end(), CAmount{0},
                [](CAmount sum, const auto& effect) { return sum + effect.amount; })};
            const CAmount backed{DepositsThrough(static_cast<int>(anchor.height), params)};
            if (effects > backed) {
                error = "stored checkpoint effects exceed VaultV2 deposits";
                return false;
            }
            checkpoint.emplace(Fm2RegtestCheckpointHead{
                proof->Id(), proof->sequence, proof->header.height, anchor.height,
                index.nHeight, index.GetBlockHash(), backed - effects});
            new_effects.assign(proof->withdrawals.begin() + m_effect_order.size(), proof->withdrawals.end());
        }
    }
    m_marks.push_back({index.GetBlockHash(), deposits});
    if (checkpoint) {
        for (auto& effect : new_effects) {
            m_effect_order.push_back(effect.id);
            m_withdrawals.emplace(effect.id, Fm2RegtestWithdrawalReceipt{
                checkpoint->id, index.nHeight, index.GetBlockHash(), checkpoint->anchor_height,
                effect.amount, std::move(effect.script), std::nullopt});
        }
        m_checkpoints.push_back(*checkpoint);
    }
    for (const auto& [id, paid] : payouts) {
        m_withdrawals.at(id).paid = paid;
        m_paid_order.push_back(id);
    }
    return true;
}

std::optional<Fm2RegtestCheckpointHead> Fm2RegtestCheckpointIndex::Head() const
{
    AssertLockHeld(cs_main);
    if (m_checkpoints.empty()) return std::nullopt;
    return m_checkpoints.back();
}

std::optional<Fm2RegtestWithdrawalReceipt> Fm2RegtestCheckpointIndex::GetWithdrawal(const uint256& id) const
{
    AssertLockHeld(cs_main);
    const auto found{m_withdrawals.find(id)};
    if (found == m_withdrawals.end()) return std::nullopt;
    return found->second;
}

std::optional<Fm2RegtestWithdrawalReceipt> Fm2RegtestCheckpointIndex::FindWithdrawal(const uint256& id) const
{
    auto receipt{GetWithdrawal(id)};
    if (receipt && receipt->paid) return std::nullopt;
    return receipt;
}

bool Fm2RegtestCheckpointIndex::MatchesWithdrawalPrefix(std::span<const flowmesh2::NativeWithdrawalEffect> effects) const
{
    AssertLockHeld(cs_main);
    if (effects.size() < m_effect_order.size()) return false;
    for (size_t i{0}; i < m_effect_order.size(); ++i) {
        const auto& effect{effects[i]};
        const auto& accepted{m_withdrawals.at(m_effect_order[i])};
        if (effect.id != m_effect_order[i] || effect.amount != accepted.amount || effect.script != accepted.script) return false;
    }
    return true;
}

Fm2CheckpointResult Fm2RegtestCheckpointIndex::Check(
    const CMpaRecord& record, const CBlockIndex& parent, const Consensus::Params& params,
    const std::optional<std::pair<int, uint256>>& finalized, std::string& error) const
{
    AssertLockHeld(cs_main);
    const auto reject{[&error](std::string_view message) {
        error = message;
        return Fm2CheckpointResult::INVALID;
    }};
    const auto vault{modern::Fm2RegtestVaultId(params)};
    if (!vault || !params.fm2_regtest_checkpoint_authority) return reject("checkpoint authority is not configured");
    const auto proof{RegtestCheckpoint::Decode(record.payload)};
    if (!proof.has_value()) return reject(proof.error().detail);
    const auto& anchor{proof->header.anchor};
    if (!finalized || finalized->first <= 0 || anchor.height == 0 || anchor.height > static_cast<uint32_t>(finalized->first)) {
        return reject("checkpoint anchor must be finalized on the parent chain");
    }
    const auto* index{parent.GetAncestor(static_cast<int>(anchor.height))};
    if (index == nullptr || index->GetBlockHash() != anchor.hash) {
        return reject("checkpoint anchor is not on the parent chain");
    }
    if (const auto head{Head()}) {
        if (proof->sequence <= head->sequence || proof->sequence - head->sequence != 1 || proof->parent != head->id ||
            proof->header.height <= head->slot || anchor.height < head->anchor_height) {
            return reject("checkpoint sequence, parent or slot does not advance the current head");
        }
    } else if (proof->sequence != 1 || !proof->parent.IsNull()) {
        return reject("first checkpoint requires sequence 1 and an empty parent");
    }
    const auto totals{flowmesh2::verify::VerifyRegtestCheckpoint(*proof, *vault, *params.fm2_regtest_checkpoint_authority)};
    if (!totals.has_value()) return reject(totals.error().detail);
    if (!MatchesWithdrawalPrefix(proof->withdrawals)) return reject("checkpoint rewrites earlier withdrawal effects");
    if (totals->liabilities + totals->effects != DepositsThrough(index->nHeight, params)) {
        return reject("checkpoint liabilities plus withdrawal effects must equal the consumed VaultV2 deposits");
    }
    return Fm2CheckpointResult::OK;
}
} // namespace node
