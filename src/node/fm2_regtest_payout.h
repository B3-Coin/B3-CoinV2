// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#ifndef B3COIN_NODE_FM2_REGTEST_PAYOUT_H
#define B3COIN_NODE_FM2_REGTEST_PAYOUT_H

#include <consensus/amount.h>

#include <string>
#include <vector>

class Coin;
class CTransaction;
namespace Consensus { struct Params; }
namespace node {
struct Fm2RegtestWithdrawalReceipt;

//! Enforce exact native custody, payout destination and a separate fee sponsor.
//! The caller checks the issuing checkpoint, its finality and the nullifier.
bool CheckFm2RegtestPayout(
    const CTransaction& tx, const std::vector<Coin>& prev_coins, CAmount fee, int height,
    const Consensus::Params& params, const Fm2RegtestWithdrawalReceipt& receipt,
    std::vector<bool>& authorized_inputs, std::string& error);
} // namespace node

#endif // B3COIN_NODE_FM2_REGTEST_PAYOUT_H
