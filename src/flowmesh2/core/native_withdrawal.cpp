// Copyright (c) 2026 The B3 developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <flowmesh2/core/native_withdrawal.h>

#include <flowmesh2/core/hashes.h>

namespace flowmesh2 {

bool NativeWithdrawalScriptSupported(std::span<const unsigned char> script)
{
    return (script.size() == 25 && script[0] == 0x76 && script[1] == 0xa9 && script[2] == 0x14 &&
            script[23] == 0x88 && script[24] == 0xac) ||
           (script.size() == 22 && script[0] == 0x00 && script[1] == 0x14) ||
           (script.size() == 34 && script[0] == 0x51 && script[1] == 0x20);
}

bool NativeWithdrawalEffect::IsCanonical() const
{
    return !id.IsNull() && amount >= MIN_NATIVE_WITHDRAWAL_ATOMS && amount <= MAX_NATIVE_WITHDRAWAL_ATOMS &&
           NativeWithdrawalScriptSupported(script);
}

std::vector<unsigned char> NativeWithdrawalEffect::Encode() const
{
    if (!IsCanonical()) return std::vector<unsigned char>{};
    return EncodeBytes(*this);
}

Result<NativeWithdrawalEffect> NativeWithdrawalEffect::Decode(std::span<const unsigned char> bytes)
{
    return DecodeExact<NativeWithdrawalEffect>(bytes, MAX_ENCODED_BYTES);
}

uint256 NativeWithdrawalEffectsLeaf(std::span<const NativeWithdrawalEffect> effects)
{
    HashWriter writer{TaggedWriter(HashTag::NATIVE_WITHDRAWAL_EFFECTS)};
    WriteCompactSize(writer, effects.size());
    for (const NativeWithdrawalEffect& effect : effects) writer << effect;
    return writer.GetSHA256();
}

} // namespace flowmesh2
