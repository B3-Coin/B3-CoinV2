// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.
#ifndef B3COIN_MODERN_PAYLOAD_COST_H
#define B3COIN_MODERN_PAYLOAD_COST_H

#include <consensus/consensus.h>
#include <modern/creation_action.h>
#include <modern/finality_types.h>
#include <primitives/block.h>
#include <primitives/transaction.h>

#include <cstdint>
#include <string>

namespace modern {

/**
 * Payload verification-cost accounting (frozen 2026-08-23; plan Commit 8).
 * Every (payload_type, payload_version) declares a DETERMINISTIC cost (1 unit
 * ~ 1 us on the reference machine); consensus bounds the sum per transaction
 * (MAX_TX_PAYLOAD_COST) and per block (MAX_BLOCK_PAYLOAD_COST), and both
 * checks run from the record frames alone -- BEFORE any cryptography -- so a
 * block can never force more BLS/BIP340 work than the budget. Relay prices the
 * same cost into the virtual size (policy/policy.h): vsize = max(weight/4,
 * cost x PAYLOAD_COST_TO_VBYTES), so CPU-heavy records are never cheaper to
 * relay than the CPU they consume.
 *
 * Declared costs (frozen): FINALITY_CERTIFICATE 2,000; FINALITY_KEY_EVIDENCE
 * 700; FLOWMESH_SEAT_BINDING 700; FLOWMESH_CHECKPOINT 6,000;
 * FLOWMESH_VAULT_PROOF 500; BRIDGE_V1 12,000; FINALITY_CERTIFICATE_V2 (fresh
 * lineage, type 11) 2,000 -- the same single FastAggregateVerify as type 4
 * plus a few fixed-size hashes, so a coinbase carrying one V1 and one V2
 * certificate declares 4,000. FRESH_FINALITY_KEY_EVIDENCE (B-37, type 12)
 * 700 -- one BIP340 verification plus one proof of possession, as type 5.
 * A bridge record consumes the
 * complete per-transaction budget because its inner kind may perform a
 * 512-key BLS aggregate check plus SSZ/Keccak/MPT verification. The type-8
 * cost admits at most two checkpoints under the frozen 12,000-unit
 * transaction budget. Retired types 1/2 and the
 * lightweight, non-cryptographic type 3/6 declarations carry cost 0; unknown
 * types are rejected by the registry before cost is consulted.
 */
inline constexpr int64_t FLOWMESH_SEAT_BINDING_VERIFY_COST{700};
inline constexpr int64_t FLOWMESH_CHECKPOINT_VERIFY_COST{6000};
inline constexpr int64_t FLOWMESH_VAULT_PROOF_VERIFY_COST{500};
inline constexpr int64_t BRIDGE_VERIFY_COST{MAX_TX_PAYLOAD_COST};
inline constexpr int64_t FRESH_FINALITY_KEY_EVIDENCE_VERIFY_COST{FINALITY_KEY_EVIDENCE_VERIFY_COST};
static_assert(FRESH_FINALITY_KEY_EVIDENCE_VERIFY_COST == 700);

inline int64_t PayloadRecordVerifyCost(const uint16_t type, const uint16_t version)
{
    if (type == CREATION_ACTION_FLOWMESH_CHECKPOINT && version == 2) return MAX_TX_PAYLOAD_COST;
    if (type == CREATION_ACTION_FLOWMESH_VAULT_PROOF && version == 2) return FLOWMESH_VAULT_PROOF_VERIFY_COST;
    if (version != 1) return 0;
    switch (type) {
    case CREATION_ACTION_FINALITY_CERTIFICATE: return FINALITY_CERTIFICATE_VERIFY_COST;
    case CREATION_ACTION_FINALITY_KEY_EVIDENCE: return FINALITY_KEY_EVIDENCE_VERIFY_COST;
    case CREATION_ACTION_FLOWMESH_SEAT_BINDING: return FLOWMESH_SEAT_BINDING_VERIFY_COST;
    case CREATION_ACTION_FLOWMESH_CHECKPOINT: return FLOWMESH_CHECKPOINT_VERIFY_COST;
    case CREATION_ACTION_FLOWMESH_VAULT_PROOF: return FLOWMESH_VAULT_PROOF_VERIFY_COST;
    case CREATION_ACTION_BRIDGE: return BRIDGE_VERIFY_COST;
    case CREATION_ACTION_FINALITY_CERTIFICATE_V2: return FINALITY_CERTIFICATE_VERIFY_COST;
    case CREATION_ACTION_FRESH_FINALITY_KEY_EVIDENCE: return FRESH_FINALITY_KEY_EVIDENCE_VERIFY_COST;
    default: return 0;
    }
}

inline int64_t PayloadVerifyCost(const CTransaction& tx)
{
    int64_t cost{0};
    for (const CMpaRecord& rec : tx.mpa) cost += PayloadRecordVerifyCost(rec.payload_type, rec.payload_version);
    return cost;
}

inline bool CheckTransactionPayloadCost(const CTransaction& tx, std::string& error)
{
    if (PayloadVerifyCost(tx) > MAX_TX_PAYLOAD_COST) {
        error = "bad-payload-cost";
        return false;
    }
    return true;
}

inline int64_t BlockPayloadVerifyCost(const CBlock& block)
{
    int64_t cost{0};
    for (const auto& tx : block.vtx) cost += PayloadVerifyCost(*tx);
    return cost;
}

inline bool CheckBlockPayloadCost(const CBlock& block, std::string& error)
{
    if (BlockPayloadVerifyCost(block) > MAX_BLOCK_PAYLOAD_COST) {
        error = "bad-block-payload-cost";
        return false;
    }
    return true;
}

} // namespace modern

#endif // B3COIN_MODERN_PAYLOAD_COST_H
