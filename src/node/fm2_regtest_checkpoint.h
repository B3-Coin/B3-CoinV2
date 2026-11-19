// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#ifndef B3COIN_NODE_FM2_REGTEST_CHECKPOINT_H
#define B3COIN_NODE_FM2_REGTEST_CHECKPOINT_H

#include <consensus/amount.h>
#include <kernel/cs_main.h>
#include <sync.h>
#include <uint256.h>

#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <utility>

class CBlock;
class CBlockIndex;
class CChain;
class CTransaction;
struct CMpaRecord;
namespace Consensus { struct Params; }
namespace node {
class BlockManager;

struct Fm2RegtestCheckpointHead {
    uint256 id;
    uint64_t sequence;
    uint64_t slot;
    uint32_t anchor_height;
    int height;
    uint256 blockhash;
    CAmount liabilities;
};

enum class Fm2CheckpointResult { OK, INVALID, UNAVAILABLE };

const CMpaRecord* FindFm2RegtestCheckpoint(const CTransaction& tx);

//! Derived regtest state. Each connected block adds one prefix total; branch
//! changes discard a suffix. The first use after restart rebuilds from blocks.
class Fm2RegtestCheckpointIndex
{
public:
    bool Sync(const CChain& chain, const BlockManager& blockman, const Consensus::Params& params,
              const CBlockIndex& target, std::string& error) EXCLUSIVE_LOCKS_REQUIRED(cs_main);
    bool Append(const CBlock& block, const CBlockIndex& index, const Consensus::Params& params, std::string& error)
        EXCLUSIVE_LOCKS_REQUIRED(cs_main);
    std::optional<Fm2RegtestCheckpointHead> Head() const EXCLUSIVE_LOCKS_REQUIRED(cs_main);
    Fm2CheckpointResult Check(const CMpaRecord& record, const CBlockIndex& parent, const Consensus::Params& params,
                              const std::optional<std::pair<int, uint256>>& finalized, std::string& error) const
        EXCLUSIVE_LOCKS_REQUIRED(cs_main);

private:
    struct Mark {
        uint256 hash;
        CAmount deposits;
    };
    CAmount DepositsThrough(int height, const Consensus::Params& params) const EXCLUSIVE_LOCKS_REQUIRED(cs_main);
    std::deque<Mark> m_marks GUARDED_BY(cs_main);
    std::deque<Fm2RegtestCheckpointHead> m_checkpoints GUARDED_BY(cs_main);
};
} // namespace node

#endif // B3COIN_NODE_FM2_REGTEST_CHECKPOINT_H
