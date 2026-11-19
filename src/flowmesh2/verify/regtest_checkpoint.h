// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef B3_FLOWMESH2_VERIFY_REGTEST_CHECKPOINT_H
#define B3_FLOWMESH2_VERIFY_REGTEST_CHECKPOINT_H

#include <flowmesh2/core/account_leaf.h>
#include <flowmesh2/core/certificate.h>
#include <flowmesh2/core/state_root.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace flowmesh2::verify {

inline constexpr size_t REGTEST_CHECKPOINT_MAX_BYTES{32'768};
inline constexpr size_t REGTEST_CHECKPOINT_MIN_SEATS{4};
inline constexpr size_t REGTEST_CHECKPOINT_MAX_SEATS{32};
inline constexpr size_t REGTEST_CHECKPOINT_MAX_ACCOUNTS{256};

/** Settlement witness for the deposit-only native B3 regtest vault.
 * Wire order: sequence, parent, fixed slot header, CompactSize-framed slot
 * certificate, five state roots, CompactSize count of (BLS key, PoP) pairs,
 * CompactSize count of individually CompactSize-framed account leaves.
 * The signed account tree authenticates every leaf in this bounded witness.
 */
struct RegtestCheckpoint {
    uint64_t sequence{0};
    uint256 parent;
    SlotHeaderV2 header;
    SlotCertificate certificate;
    StateRootsV0 roots;
    std::vector<SeatRegistration> registrations;
    std::vector<AccountLeafV0> accounts;

    //! Empty if the encoding would exceed a checkpoint bound.
    std::vector<unsigned char> Encode() const;
    static Result<RegtestCheckpoint> Decode(std::span<const unsigned char> bytes);
    //! Identity binds sequence, parent and slot header independently of the certificate's quorum subset.
    uint256 Id() const;
};

//! Configure this digest on the B3 regtest node from the FlowMesh genesis and native vault.
uint256 RegtestCheckpointAuthority(const uint256& vault_id, const uint256& domain, const uint256& seat_set_root);

/** Verify the certificate, state roots, and complete native liability witness
 * with zero effects. The caller checks sequence, B3 ancestry and equality
 * with the deposit prefix for the certified facts cursor.
 */
Result<Atoms> VerifyRegtestCheckpoint(const RegtestCheckpoint& checkpoint, const uint256& vault_id,
                                      const uint256& expected_authority);

} // namespace flowmesh2::verify

#endif // B3_FLOWMESH2_VERIFY_REGTEST_CHECKPOINT_H
