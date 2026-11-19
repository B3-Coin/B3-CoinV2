// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#ifndef B3COIN_MODERN_FM2_REGTEST_VAULT_H
#define B3COIN_MODERN_FM2_REGTEST_VAULT_H

#include <consensus/era.h>
#include <modern/asset_output.h>
#include <modern/chain_domain.h>

#include <optional>
#include <string>

namespace modern {

//! Identity of the V2 regtest vault, independent of all V1 markets.
inline std::optional<uint256> Fm2RegtestVaultId(const Consensus::Params& params)
{
    if (!params.fm2_regtest_vault || !params.legacy_final_hash) return std::nullopt;
    const auto domain{ModernChainDomain(params.hashGenesisBlock, *params.legacy_final_hash)};
    if (!domain) return std::nullopt;
    HashWriter writer{TaggedHash("B3/FlowMeshV2/RegtestVault")};
    writer << *domain;
    return writer.GetSHA256();
}

inline bool IsFm2RegtestVault(const ModernOutput& output, const Consensus::Params& params)
{
    if (output.policy_type != static_cast<uint16_t>(PolicyType::DEX_VAULT)) return false;
    const auto vault{Fm2RegtestVaultId(params)};
    return vault && output.policy_commitment == *vault;
}

struct Fm2RegtestVaultDeposit {
    uint256 account;
    CAmount amount;
};

//! Recognize an A2+ native B3 deposit into the distinct V2 vault.
//! The caller establishes that the output came from a connected, validated block.
inline std::optional<Fm2RegtestVaultDeposit> RecognizeFm2RegtestDeposit(
    const ModernOutput& output, const int height, const Consensus::Params& params)
{
    if (!Consensus::FlowMeshVaultPreparationRulesActive(height, params) ||
        !IsFm2RegtestVault(output, params) || output.policy_version != DEX_VAULT_POLICY_VERSION_V2 ||
        output.asset != NativeAsset() || output.amount <= 0 || !MoneyRange(output.amount)) {
        return std::nullopt;
    }
    const auto vault_params{ParseVaultParams(output.policy_params)};
    if (!vault_params || vault_params->kind != VAULT_KIND_USER_DEPOSIT || !vault_params->account ||
        vault_params->shard != FlowMeshUserDepositShard(output.policy_commitment, *vault_params->account)) {
        return std::nullopt;
    }
    return Fm2RegtestVaultDeposit{*vault_params->account, output.amount};
}

inline std::optional<Fm2RegtestVaultDeposit> RecognizeFm2RegtestDeposit(
    const CTxOut& output, const int height, const Consensus::Params& params)
{
    if (!params.fm2_regtest_vault || !ClaimsAssetOutput(output)) return std::nullopt;
    std::string error;
    const auto parsed{ParseAssetOutput(output, error)};
    return parsed ? RecognizeFm2RegtestDeposit(*parsed, height, params) : std::nullopt;
}

//! Canonical payout change uses the dedicated vault and a fixed shard.
inline std::optional<CAmount> RecognizeFm2RegtestVaultChange(
    const ModernOutput& output, const int height, const Consensus::Params& params)
{
    if (!params.fm2_regtest_checkpoint_authority || !Consensus::FlowMeshRulesActive(height, params) ||
        !IsFm2RegtestVault(output, params) || output.policy_version != DEX_VAULT_POLICY_VERSION_V2 ||
        output.asset != NativeAsset() || output.amount <= 0 || !MoneyRange(output.amount)) {
        return std::nullopt;
    }
    const auto vault_params{ParseVaultParams(output.policy_params)};
    if (!vault_params || vault_params->kind != VAULT_KIND_POOL_CHANGE || vault_params->shard != 0 || vault_params->account) {
        return std::nullopt;
    }
    return output.amount;
}

inline std::optional<CAmount> RecognizeFm2RegtestVaultChange(
    const CTxOut& output, const int height, const Consensus::Params& params)
{
    if (!params.fm2_regtest_checkpoint_authority || !ClaimsAssetOutput(output)) return std::nullopt;
    std::string error;
    const auto parsed{ParseAssetOutput(output, error)};
    return parsed ? RecognizeFm2RegtestVaultChange(*parsed, height, params) : std::nullopt;
}

inline std::optional<CTxOut> MakeFm2RegtestVaultChange(CAmount amount, const Consensus::Params& params)
{
    if (!params.fm2_regtest_checkpoint_authority) return std::nullopt;
    const auto vault{Fm2RegtestVaultId(params)};
    if (!vault) return std::nullopt;
    return MakeDexVaultOutput(NativeAsset(), amount, *vault, VAULT_KIND_POOL_CHANGE, /*shard=*/0);
}

} // namespace modern

#endif // B3COIN_MODERN_FM2_REGTEST_VAULT_H
