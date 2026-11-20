// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#ifndef B3COIN_NODE_B3_REGTEST_EMPTY_INDEX_H
#define B3COIN_NODE_B3_REGTEST_EMPTY_INDEX_H

#include <chain.h>
#include <streams.h>

#include <vector>

namespace node {
//! The enclosing checksummed state records that every delta in this span
//! was empty. Their exact identities come from the loaded block index.
inline void EncodeRegtestEmptyIndex(DataStream& out, const CBlockIndex& tip, int activation)
{
    out << activation << tip.nHeight << tip.GetBlockHash();
}

template <typename AppendEmpty>
bool RestoreRegtestEmptyIndex(SpanReader& in, const CBlockIndex& tip, int activation, AppendEmpty append_empty)
{
    try {
        int first, height;
        uint256 hash;
        in >> first >> height >> hash;
        if (first != activation || height != tip.nHeight || hash != tip.GetBlockHash() || !in.empty()) return false;
    } catch (const std::ios_base::failure&) {
        return false;
    }

    std::vector<const CBlockIndex*> history;
    for (const CBlockIndex* block{&tip}; block && block->nHeight >= activation; block = block->pprev) {
        history.push_back(block);
    }
    const auto expected{tip.nHeight < activation ? 0 : static_cast<size_t>(tip.nHeight - activation) + 1};
    if (history.size() != expected) return false;
    for (auto it{history.rbegin()}; it != history.rend(); ++it) {
        if (!append_empty(**it)) return false;
    }
    return true;
}
} // namespace node

#endif // B3COIN_NODE_B3_REGTEST_EMPTY_INDEX_H
