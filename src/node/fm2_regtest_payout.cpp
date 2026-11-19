// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#include <node/fm2_regtest_payout.h>

#include <coins.h>
#include <flowmesh2/core/native_withdrawal.h>
#include <modern/asset_validation.h>
#include <modern/fm2_regtest_vault.h>
#include <modern/mpa.h>
#include <node/fm2_regtest_checkpoint.h>
#include <primitives/transaction.h>
#include <util/int128.h>

#include <algorithm>

namespace node {

bool CheckFm2RegtestPayout(
    const CTransaction& tx, const std::vector<Coin>& prev_coins, CAmount fee, int height,
    const Consensus::Params& params, const Fm2RegtestWithdrawalReceipt& receipt,
    std::vector<bool>& authorized_inputs, std::string& error)
{
    constexpr size_t MAX_VAULT_INPUTS{64};
    constexpr uint16_t OWNER{static_cast<uint16_t>(modern::PolicyType::OWNER)};
    constexpr uint16_t LEGACY_LOCK{static_cast<uint16_t>(modern::PolicyType::LEGACY_LOCK)};
    authorized_inputs.clear();
    const auto reject{[&error](const char* message) {
        error = message;
        return false;
    }};
    if (!params.fm2_regtest_checkpoint_authority || !Consensus::FlowMeshRulesActive(height, params) ||
        tx.IsCoinBase() || tx.IsCoinStake() || tx.vout.empty() || prev_coins.size() != tx.vin.size() || !MoneyRange(fee) ||
        receipt.amount < flowmesh2::MIN_NATIVE_WITHDRAWAL_ATOMS || receipt.amount > flowmesh2::MAX_NATIVE_WITHDRAWAL_ATOMS ||
        !flowmesh2::NativeWithdrawalScriptSupported(receipt.script)) {
        return reject("invalid native VaultV2 payout context");
    }
    const auto reference{tx.mpa.size() == 1 ? modern::DecodeFm2RegtestPayout(tx.mpa.front()) : std::nullopt};
    if (!reference || reference->checkpoint != receipt.checkpoint) {
        return reject("VaultV2 payout must name its issuing checkpoint");
    }

    util::Signed128 vault_in{0};
    util::Signed128 sponsor_in{0};
    size_t vault_inputs{0};
    std::vector<bool> authorized(tx.vin.size(), false);
    for (size_t i{0}; i < tx.vin.size(); ++i) {
        const Coin& coin{prev_coins[i]};
        const auto input{modern::ViewAssetAwareCoin(coin, height, params, error)};
        if (!input) return false;
        if (modern::IsFm2RegtestVault(*input, params)) {
            const auto change{modern::RecognizeFm2RegtestVaultChange(*input, height, params)};
            const auto deposit{modern::RecognizeFm2RegtestDeposit(*input, height, params)};
            if ((!change && (!deposit || coin.nHeight > receipt.anchor_height)) ||
                !tx.vin[i].scriptSig.empty() || !tx.vin[i].scriptWitness.IsNull() || ++vault_inputs > MAX_VAULT_INPUTS) {
                return reject("VaultV2 payout input must be eligible vault custody with empty unlocking data");
            }
            vault_in += input->amount;
            authorized[i] = true;
        } else {
            if (input->asset != modern::NativeAsset() || (input->policy_type != OWNER && input->policy_type != LEGACY_LOCK)) {
                return reject("VaultV2 payout fees require an ordinary native sponsor input");
            }
            sponsor_in += input->amount;
        }
    }
    if (vault_inputs == 0 || sponsor_in <= 0) return reject("VaultV2 payout requires vault custody and a separate native fee sponsor");

    CAmount vault_change{0};
    util::Signed128 sponsor_out{0};
    for (size_t i{0}; i < tx.vout.size(); ++i) {
        const CTxOut& out{tx.vout[i]};
        const auto output{modern::ViewAssetAwareOutput(out, height, params, error)};
        if (!output) return false;
        if (modern::IsFm2RegtestVault(*output, params)) {
            const auto change{modern::RecognizeFm2RegtestVaultChange(*output, height, params)};
            if (i == 0 || !change || vault_change != 0) return reject("VaultV2 payout permits one canonical change output after its destination");
            vault_change = *change;
            continue;
        }
        if (output->asset != modern::NativeAsset() || output->policy_type != OWNER || out.scriptPubKey.IsUnspendable()) {
            return reject("VaultV2 payout has an unrelated output");
        }
        if (i == 0) {
            if (!std::ranges::equal(out.scriptPubKey, receipt.script) || out.nValue != receipt.amount) {
                return reject("VaultV2 payout output 0 must deliver exactly the certified destination and amount");
            }
        } else {
            sponsor_out += out.nValue;
        }
    }
    if (vault_in != static_cast<util::Signed128>(receipt.amount) + vault_change) {
        return reject("VaultV2 payout must preserve vault value as payout plus change");
    }
    if (sponsor_in - sponsor_out != static_cast<util::Signed128>(fee)) {
        return reject("VaultV2 payout miner fee must come only from native sponsor value");
    }
    authorized_inputs = std::move(authorized);
    return true;
}
} // namespace node
