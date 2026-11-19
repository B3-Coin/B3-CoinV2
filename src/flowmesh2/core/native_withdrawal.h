// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef B3_FLOWMESH2_CORE_NATIVE_WITHDRAWAL_H
#define B3_FLOWMESH2_CORE_NATIVE_WITHDRAWAL_H

#include <flowmesh2/core/amount.h>
#include <flowmesh2/core/codec.h>
#include <uint256.h>

#include <cstddef>
#include <ios>
#include <span>
#include <vector>

namespace flowmesh2 {

inline constexpr size_t MAX_NATIVE_WITHDRAWAL_EFFECTS{64};
//! Above default B3 dust limits for all supported destination scripts.
inline constexpr Atoms MIN_NATIVE_WITHDRAWAL_ATOMS{1'000};
inline constexpr Atoms MAX_NATIVE_WITHDRAWAL_ATOMS{100'000'000};
inline constexpr size_t MAX_NATIVE_WITHDRAWAL_SCRIPT_BYTES{34};

//! Exact P2PKH, P2WPKH or P2TR scriptPubKey.
bool NativeWithdrawalScriptSupported(std::span<const unsigned char> script);

//! One native regtest payout committed by a slot. Id is the signed action id.
struct NativeWithdrawalEffect {
    uint256 id;
    Atoms amount{0};
    std::vector<unsigned char> script;

    static constexpr size_t MAX_ENCODED_BYTES{32 + 8 + 1 + MAX_NATIVE_WITHDRAWAL_SCRIPT_BYTES};

    bool IsCanonical() const;
    //! Empty for a noncanonical effect.
    std::vector<unsigned char> Encode() const;
    static Result<NativeWithdrawalEffect> Decode(std::span<const unsigned char> bytes);
    friend bool operator==(const NativeWithdrawalEffect&, const NativeWithdrawalEffect&) = default;

    template <class Stream>
    void Serialize(Stream& s) const
    {
        s << id << amount;
        WriteCappedVector(s, script, MAX_NATIVE_WITHDRAWAL_SCRIPT_BYTES);
    }

    template <class Stream>
    void Unserialize(Stream& s)
    {
        s >> id >> amount;
        ReadCappedVector(s, script, MAX_NATIVE_WITHDRAWAL_SCRIPT_BYTES);
        if (!IsCanonical()) throw std::ios_base::failure("invalid native withdrawal effect");
    }
};

//! Additional leaf in the signed totals tree when the ordered effect log is nonempty.
uint256 NativeWithdrawalEffectsLeaf(std::span<const NativeWithdrawalEffect> effects);

} // namespace flowmesh2

#endif // B3_FLOWMESH2_CORE_NATIVE_WITHDRAWAL_H
