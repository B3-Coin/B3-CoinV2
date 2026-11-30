// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <rpc/blockchain.h>

#include <blockfilter.h>
#include <bridge/ethereum_calldata.h>
#include <bridge/lc_json.h>
#include <bridge/proof.h>
#include <bridge/withdrawal_v2_calldata.h>
#include <chain.h>
#include <chainparams.h>
#include <chainparamsbase.h>
#include <clientversion.h>
#include <coins.h>
#include <common/args.h>
#include <consensus/amount.h>
#include <consensus/params.h>
#include <consensus/tx_check.h>
#include <consensus/tx_verify.h>
#include <consensus/validation.h>
#include <core_io.h>
#include <legacy/codec.h>
#include <deploymentinfo.h>
#include <deploymentstatus.h>
#include <flatfile.h>
#include <hash.h>
#include <index/blockfilterindex.h>
#include <index/coinstatsindex.h>
#include <interfaces/mining.h>
#include <kernel/coinstats.h>
#include <logging/timer.h>
#include <modern/asset_output.h>
#include <modern/asset_validation.h>
#include <modern/bridge_asset.h>
#include <modern/bridge_binding.h>
#include <modern/bridge_forwarder.h>
#include <modern/bridge_v2.h>
#include <modern/chain_domain.h>
#include <modern/finality_certificate.h>
#include <modern/fm2_regtest_vault.h>
#include <modern/fn_pod.h>
#ifdef B3_REGTEST_SETTLEMENT
#include <modern/asset_validation.h>
#include <modern/mpa.h>
#include <node/fm2_regtest_checkpoint.h>
#ifdef B3_REGTEST_SETTLEMENT
#include <node/flowmesh_checkpoint_index.h>
#include <node/flowmesh_vault_index.h>
#include <node/fn_seat_index.h>
#endif
#endif
#include <modern/pos_v1.h>
#include <modern/withdrawal_tree.h>
#include <modern/withdrawal_v2.h>
#include <net.h>
#include <net_processing.h>
#include <node/finality_fresh_export.h>
#include <node/finality_fresh_key_index.h>
#include <node/finality_fresh_lineage.h>
#include <node/finality_signature.h>
#include <node/finality_tracker.h>
#include <consensus/era.h>
#include <node/blockstorage.h>
#include <node/bridge_state.h>
#include <node/context.h>
#include <node/transaction.h>
#include <node/utxo_snapshot.h>
#include <node/warnings.h>
#include <primitives/transaction.h>
#include <rpc/server.h>
#include <rpc/server_util.h>
#include <rpc/util.h>
#include <script/descriptor.h>
#include <serialize.h>
#include <streams.h>
#include <sync.h>
#include <tinyformat.h>
#include <txdb.h>
#include <txmempool.h>
#include <undo.h>
#include <univalue.h>
#include <util/check.h>
#include <util/fs.h>
#include <util/strencodings.h>
#include <util/syserror.h>
#include <util/time.h>
#include <util/translation.h>
#include <validation.h>
#include <validationinterface.h>
#include <versionbits.h>

#include <algorithm>
#include <array>
#include <cstdint>

#include <condition_variable>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using kernel::CCoinsStats;
using kernel::CoinStatsHashType;

using interfaces::BlockRef;
using interfaces::Mining;
using node::BlockManager;
using node::NodeContext;
using node::SnapshotMetadata;
using util::MakeUnorderedList;

std::tuple<std::unique_ptr<CCoinsViewCursor>, CCoinsStats, const CBlockIndex*>
PrepareUTXOSnapshot(
    Chainstate& chainstate,
    const std::function<void()>& interruption_point = {})
    EXCLUSIVE_LOCKS_REQUIRED(::cs_main);

UniValue WriteUTXOSnapshot(
    Chainstate& chainstate,
    CCoinsViewCursor* pcursor,
    CCoinsStats* maybe_stats,
    const CBlockIndex* tip,
    AutoFile&& afile,
    const fs::path& path,
    const fs::path& temppath,
    const std::function<void()>& interruption_point = {});

/* Calculate the difficulty for a given block index.
 */
double GetDifficulty(const CBlockIndex& blockindex)
{
    int nShift = (blockindex.nBits >> 24) & 0xff;
    double dDiff =
        (double)0x0000ffff / (double)(blockindex.nBits & 0x00ffffff);

    while (nShift < 29)
    {
        dDiff *= 256.0;
        nShift++;
    }
    while (nShift > 29)
    {
        dDiff /= 256.0;
        nShift--;
    }

    return dDiff;
}

static int ComputeNextBlockAndDepth(const CBlockIndex& tip, const CBlockIndex& blockindex, const CBlockIndex*& next)
{
    next = tip.GetAncestor(blockindex.nHeight + 1);
    if (next && next->pprev == &blockindex) {
        return tip.nHeight - blockindex.nHeight + 1;
    }
    next = nullptr;
    return &blockindex == &tip ? 1 : -1;
}

static const CBlockIndex* ParseHashOrHeight(const UniValue& param, ChainstateManager& chainman)
{
    LOCK(::cs_main);
    CChain& active_chain = chainman.ActiveChain();

    if (param.isNum()) {
        const int height{param.getInt<int>()};
        if (height < 0) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Target block height %d is negative", height));
        }
        const int current_tip{active_chain.Height()};
        if (height > current_tip) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Target block height %d after current tip %d", height, current_tip));
        }

        return active_chain[height];
    } else {
        const uint256 hash{ParseHashV(param, "hash_or_height")};
        const CBlockIndex* pindex = chainman.m_blockman.LookupBlockIndex(hash);

        if (!pindex) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }

        return pindex;
    }
}

UniValue blockheaderToJSON(const CBlockIndex& tip, const CBlockIndex& blockindex, const Consensus::Params& consensus)
{
    // Serialize passed information without accessing chain state of the active chain!
    AssertLockNotHeld(cs_main); // For performance reasons

    UniValue result(UniValue::VOBJ);
    result.pushKV("hash", blockindex.GetBlockHash().GetHex());
    const CBlockIndex* pnext;
    int confirmations = ComputeNextBlockAndDepth(tip, blockindex, pnext);
    result.pushKV("confirmations", confirmations);
    result.pushKV("height", blockindex.nHeight);
    result.pushKV("version", blockindex.nVersion);
    result.pushKV("versionHex", strprintf("%08x", blockindex.nVersion));
    result.pushKV("merkleroot", blockindex.hashMerkleRoot.GetHex());
    result.pushKV("time", blockindex.nTime);
    result.pushKV("mediantime", blockindex.GetMedianTimePast());
    result.pushKV("nonce", blockindex.nNonce);
    result.pushKV("bits", strprintf("%08x", blockindex.nBits));
    result.pushKV("target", GetTarget(blockindex, consensus).GetHex());
    result.pushKV("difficulty", GetDifficulty(blockindex));
    result.pushKV("chainwork", blockindex.nChainWork.GetHex());
    result.pushKV("nTx", blockindex.nTx);

    if (blockindex.pprev)
        result.pushKV("previousblockhash", blockindex.pprev->GetBlockHash().GetHex());
    if (pnext)
        result.pushKV("nextblockhash", pnext->GetBlockHash().GetHex());
    return result;
}

/** Serialize coinbase transaction metadata */
UniValue coinbaseTxToJSON(const CTransaction& coinbase_tx)
{
    CHECK_NONFATAL(!coinbase_tx.vin.empty());
    const CTxIn& vin_0{coinbase_tx.vin[0]};
    UniValue coinbase_tx_obj(UniValue::VOBJ);
    coinbase_tx_obj.pushKV("version", coinbase_tx.version);
    coinbase_tx_obj.pushKV("locktime", coinbase_tx.nLockTime);
    coinbase_tx_obj.pushKV("sequence", vin_0.nSequence);
    coinbase_tx_obj.pushKV("coinbase", HexStr(vin_0.scriptSig));
    const auto& witness_stack{vin_0.scriptWitness.stack};
    if (!witness_stack.empty()) {
        CHECK_NONFATAL(witness_stack.size() == 1);
        coinbase_tx_obj.pushKV("witness", HexStr(witness_stack[0]));
    }
    return coinbase_tx_obj;
}

UniValue blockToJSON(BlockManager& blockman, const CBlock& block, const CBlockIndex& tip, const CBlockIndex& blockindex, TxVerbosity verbosity, const Consensus::Params& consensus)
{
    UniValue result = blockheaderToJSON(tip, blockindex, consensus);

    result.pushKV("strippedsize", ::GetSerializeSize(TX_NO_WITNESS(block)));
    result.pushKV("size", ::GetSerializeSize(TX_WITH_WITNESS(block)));
    result.pushKV("weight", ::GetBlockWeight(block));

    CHECK_NONFATAL(!block.vtx.empty());
    result.pushKV("coinbase_tx", coinbaseTxToJSON(*block.vtx[0]));

    UniValue txs(UniValue::VARR);
    txs.reserve(block.vtx.size());

    switch (verbosity) {
        case TxVerbosity::SHOW_TXID:
            for (const CTransactionRef& tx : block.vtx) {
                txs.push_back(tx->GetHash().GetHex());
            }
            break;

        case TxVerbosity::SHOW_DETAILS:
        case TxVerbosity::SHOW_DETAILS_AND_PREVOUT:
            CBlockUndo blockUndo;
            const bool is_not_pruned{WITH_LOCK(::cs_main, return !blockman.IsBlockPruned(blockindex))};
            bool have_undo{is_not_pruned && WITH_LOCK(::cs_main, return blockindex.nStatus & BLOCK_HAVE_UNDO)};
            if (have_undo && !blockman.ReadBlockUndo(blockUndo, blockindex)) {
                throw JSONRPCError(RPC_INTERNAL_ERROR, "Undo data expected but can't be read. This could be due to disk corruption or a conflict with a pruning event.");
            }
            for (size_t i = 0; i < block.vtx.size(); ++i) {
                const CTransactionRef& tx = block.vtx.at(i);
                // coinbase transaction (i.e. i == 0) doesn't have undo data
                const CTxUndo* txundo = (have_undo && i > 0) ? &blockUndo.vtxundo.at(i - 1) : nullptr;
                UniValue objTx(UniValue::VOBJ);
                TxToUniv(*tx, /*block_hash=*/uint256(), /*entry=*/objTx, /*include_hex=*/true, txundo, verbosity);
                txs.push_back(std::move(objTx));
            }
            break;
    }

    result.pushKV("tx", std::move(txs));

    return result;
}

static RPCHelpMan getblockcount()
{
    return RPCHelpMan{
        "getblockcount",
        "Returns the height of the most-work fully-validated chain.\n"
                "The genesis block has height 0.\n",
                {},
                RPCResult{
                    RPCResult::Type::NUM, "", "The current block count"},
                RPCExamples{
                    HelpExampleCli("getblockcount", "")
            + HelpExampleRpc("getblockcount", "")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);
    return chainman.ActiveChain().Height();
},
    };
}

static RPCHelpMan getbestblockhash()
{
    return RPCHelpMan{
        "getbestblockhash",
        "Returns the hash of the best (tip) block in the most-work fully-validated chain.\n",
                {},
                RPCResult{
                    RPCResult::Type::STR_HEX, "", "the block hash, hex-encoded"},
                RPCExamples{
                    HelpExampleCli("getbestblockhash", "")
            + HelpExampleRpc("getbestblockhash", "")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);
    return chainman.ActiveChain().Tip()->GetBlockHash().GetHex();
},
    };
}

static RPCHelpMan waitfornewblock()
{
    return RPCHelpMan{
        "waitfornewblock",
        "Waits for any new block and returns useful info about it.\n"
                "\nReturns the current block on timeout or exit.\n"
                "\nMake sure to use no RPC timeout (b3coin-cli -rpcclienttimeout=0)",
                {
                    {"timeout", RPCArg::Type::NUM, RPCArg::Default{0}, "Time in milliseconds to wait for a response. 0 indicates no timeout."},
                    {"current_tip", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "Method waits for the chain tip to differ from this."},
                },
                RPCResult{
                    RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::STR_HEX, "hash", "The blockhash"},
                        {RPCResult::Type::NUM, "height", "Block height"},
                    }},
                RPCExamples{
                    HelpExampleCli("waitfornewblock", "1000")
            + HelpExampleRpc("waitfornewblock", "1000")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    int timeout = 0;
    if (!request.params[0].isNull())
        timeout = request.params[0].getInt<int>();
    if (timeout < 0) throw JSONRPCError(RPC_MISC_ERROR, "Negative timeout");

    NodeContext& node = EnsureAnyNodeContext(request.context);
    Mining& miner = EnsureMining(node);

    // If the caller provided a current_tip value, pass it to waitTipChanged().
    //
    // If the caller did not provide a current tip hash, call getTip() to get
    // one and wait for the tip to be different from this value. This mode is
    // less reliable because if the tip changed between waitfornewblock calls,
    // it will need to change a second time before this call returns.
    BlockRef current_block{CHECK_NONFATAL(miner.getTip()).value()};

    uint256 tip_hash{request.params[1].isNull()
        ? current_block.hash
        : ParseHashV(request.params[1], "current_tip")};

    // If the user provided an invalid current_tip then this call immediately
    // returns the current tip.
    std::optional<BlockRef> block = timeout ? miner.waitTipChanged(tip_hash, std::chrono::milliseconds(timeout)) :
                                              miner.waitTipChanged(tip_hash);

    // Return current block upon shutdown
    if (block) current_block = *block;

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("hash", current_block.hash.GetHex());
    ret.pushKV("height", current_block.height);
    return ret;
},
    };
}

static RPCHelpMan waitforblock()
{
    return RPCHelpMan{
        "waitforblock",
        "Waits for a specific new block and returns useful info about it.\n"
                "\nReturns the current block on timeout or exit.\n"
                "\nMake sure to use no RPC timeout (b3coin-cli -rpcclienttimeout=0)",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Block hash to wait for."},
                    {"timeout", RPCArg::Type::NUM, RPCArg::Default{0}, "Time in milliseconds to wait for a response. 0 indicates no timeout."},
                },
                RPCResult{
                    RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::STR_HEX, "hash", "The blockhash"},
                        {RPCResult::Type::NUM, "height", "Block height"},
                    }},
                RPCExamples{
                    HelpExampleCli("waitforblock", "\"0000000000079f8ef3d2c688c244eb7a4570b24c9ed7b4a8c619eb02596f8862\" 1000")
            + HelpExampleRpc("waitforblock", "\"0000000000079f8ef3d2c688c244eb7a4570b24c9ed7b4a8c619eb02596f8862\", 1000")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    int timeout = 0;

    uint256 hash(ParseHashV(request.params[0], "blockhash"));

    if (!request.params[1].isNull())
        timeout = request.params[1].getInt<int>();
    if (timeout < 0) throw JSONRPCError(RPC_MISC_ERROR, "Negative timeout");

    NodeContext& node = EnsureAnyNodeContext(request.context);
    Mining& miner = EnsureMining(node);

    // Abort if RPC came out of warmup too early
    BlockRef current_block{CHECK_NONFATAL(miner.getTip()).value()};

    const auto deadline{std::chrono::steady_clock::now() + 1ms * timeout};
    while (current_block.hash != hash) {
        std::optional<BlockRef> block;
        if (timeout) {
            auto now{std::chrono::steady_clock::now()};
            if (now >= deadline) break;
            const MillisecondsDouble remaining{deadline - now};
            block = miner.waitTipChanged(current_block.hash, remaining);
        } else {
            block = miner.waitTipChanged(current_block.hash);
        }
        // Return current block upon shutdown
        if (!block) break;
        current_block = *block;
    }

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("hash", current_block.hash.GetHex());
    ret.pushKV("height", current_block.height);
    return ret;
},
    };
}

static RPCHelpMan waitforblockheight()
{
    return RPCHelpMan{
        "waitforblockheight",
        "Waits for (at least) block height and returns the height and hash\n"
                "of the current tip.\n"
                "\nReturns the current block on timeout or exit.\n"
                "\nMake sure to use no RPC timeout (b3coin-cli -rpcclienttimeout=0)",
                {
                    {"height", RPCArg::Type::NUM, RPCArg::Optional::NO, "Block height to wait for."},
                    {"timeout", RPCArg::Type::NUM, RPCArg::Default{0}, "Time in milliseconds to wait for a response. 0 indicates no timeout."},
                },
                RPCResult{
                    RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::STR_HEX, "hash", "The blockhash"},
                        {RPCResult::Type::NUM, "height", "Block height"},
                    }},
                RPCExamples{
                    HelpExampleCli("waitforblockheight", "100 1000")
            + HelpExampleRpc("waitforblockheight", "100, 1000")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    int timeout = 0;

    int height = request.params[0].getInt<int>();

    if (!request.params[1].isNull())
        timeout = request.params[1].getInt<int>();
    if (timeout < 0) throw JSONRPCError(RPC_MISC_ERROR, "Negative timeout");

    NodeContext& node = EnsureAnyNodeContext(request.context);
    Mining& miner = EnsureMining(node);

    // Abort if RPC came out of warmup too early
    BlockRef current_block{CHECK_NONFATAL(miner.getTip()).value()};

    const auto deadline{std::chrono::steady_clock::now() + 1ms * timeout};

    while (current_block.height < height) {
        std::optional<BlockRef> block;
        if (timeout) {
            auto now{std::chrono::steady_clock::now()};
            if (now >= deadline) break;
            const MillisecondsDouble remaining{deadline - now};
            block = miner.waitTipChanged(current_block.hash, remaining);
        } else {
            block = miner.waitTipChanged(current_block.hash);
        }
        // Return current block on shutdown
        if (!block) break;
        current_block = *block;
    }

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("hash", current_block.hash.GetHex());
    ret.pushKV("height", current_block.height);
    return ret;
},
    };
}

static RPCHelpMan syncwithvalidationinterfacequeue()
{
    return RPCHelpMan{
        "syncwithvalidationinterfacequeue",
        "Waits for the validation interface queue to catch up on everything that was there when we entered this function.\n",
                {},
                RPCResult{RPCResult::Type::NONE, "", ""},
                RPCExamples{
                    HelpExampleCli("syncwithvalidationinterfacequeue","")
            + HelpExampleRpc("syncwithvalidationinterfacequeue","")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    NodeContext& node = EnsureAnyNodeContext(request.context);
    CHECK_NONFATAL(node.validation_signals)->SyncWithValidationInterfaceQueue();
    return UniValue::VNULL;
},
    };
}

static RPCHelpMan getdifficulty()
{
    return RPCHelpMan{
        "getdifficulty",
        "Returns the proof-of-work difficulty as a multiple of the minimum difficulty.\n",
                {},
                RPCResult{
                    RPCResult::Type::NUM, "", "the proof-of-work difficulty as a multiple of the minimum difficulty."},
                RPCExamples{
                    HelpExampleCli("getdifficulty", "")
            + HelpExampleRpc("getdifficulty", "")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);
    return GetDifficulty(*CHECK_NONFATAL(chainman.ActiveChain().Tip()));
},
    };
}

static RPCHelpMan getblockfrompeer()
{
    return RPCHelpMan{
        "getblockfrompeer",
        "Attempt to fetch block from a given peer.\n\n"
        "We must have the header for this block, e.g. using submitheader.\n"
        "The block will not have any undo data which can limit the usage of the block data in a context where the undo data is needed.\n"
        "Subsequent calls for the same block may cause the response from the previous peer to be ignored.\n"
        "Peers generally ignore requests for a stale block that they never fully verified, or one that is more than a month old.\n"
        "When a peer does not respond with a block, we will disconnect.\n"
        "Note: The block could be re-pruned as soon as it is received.\n\n"
        "Returns an empty JSON object if the request was successfully scheduled.",
        {
            {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The block hash to try to fetch"},
            {"peer_id", RPCArg::Type::NUM, RPCArg::Optional::NO, "The peer to fetch it from (see getpeerinfo for peer IDs)"},
        },
        RPCResult{RPCResult::Type::OBJ, "", /*optional=*/false, "", {}},
        RPCExamples{
            HelpExampleCli("getblockfrompeer", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\" 0")
            + HelpExampleRpc("getblockfrompeer", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\" 0")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    const NodeContext& node = EnsureAnyNodeContext(request.context);
    ChainstateManager& chainman = EnsureChainman(node);
    PeerManager& peerman = EnsurePeerman(node);

    const uint256& block_hash{ParseHashV(request.params[0], "blockhash")};
    const NodeId peer_id{request.params[1].getInt<int64_t>()};

    const CBlockIndex* const index = WITH_LOCK(cs_main, return chainman.m_blockman.LookupBlockIndex(block_hash););

    if (!index) {
        throw JSONRPCError(RPC_MISC_ERROR, "Block header missing");
    }

    // Fetching blocks before the node has syncing past their height can prevent block files from
    // being pruned, so we avoid it if the node is in prune mode.
    if (chainman.m_blockman.IsPruneMode() && index->nHeight > WITH_LOCK(chainman.GetMutex(), return chainman.ActiveTip()->nHeight)) {
        throw JSONRPCError(RPC_MISC_ERROR, "In prune mode, only blocks that the node has already synced previously can be fetched from a peer");
    }

    const bool block_has_data = WITH_LOCK(::cs_main, return index->nStatus & BLOCK_HAVE_DATA);
    if (block_has_data) {
        throw JSONRPCError(RPC_MISC_ERROR, "Block already downloaded");
    }

    if (const auto res{peerman.FetchBlock(peer_id, *index)}; !res) {
        throw JSONRPCError(RPC_MISC_ERROR, res.error());
    }
    return UniValue::VOBJ;
},
    };
}

static RPCHelpMan getblockhash()
{
    return RPCHelpMan{
        "getblockhash",
        "Returns hash of block in best-block-chain at height provided.\n",
                {
                    {"height", RPCArg::Type::NUM, RPCArg::Optional::NO, "The height index"},
                },
                RPCResult{
                    RPCResult::Type::STR_HEX, "", "The block hash"},
                RPCExamples{
                    HelpExampleCli("getblockhash", "1000")
            + HelpExampleRpc("getblockhash", "1000")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);
    const CChain& active_chain = chainman.ActiveChain();

    int nHeight = request.params[0].getInt<int>();
    if (nHeight < 0 || nHeight > active_chain.Height())
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Block height out of range");

    const CBlockIndex* pblockindex = active_chain[nHeight];
    return pblockindex->GetBlockHash().GetHex();
},
    };
}

static RPCHelpMan getblockheader()
{
    return RPCHelpMan{
        "getblockheader",
        "If verbose is false, returns a string that is serialized, hex-encoded data for blockheader 'hash'.\n"
                "If verbose is true, returns an Object with information about blockheader <hash>.\n",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The block hash"},
                    {"verbose", RPCArg::Type::BOOL, RPCArg::Default{true}, "true for a json object, false for the hex-encoded data"},
                },
                {
                    RPCResult{"for verbose = true",
                        RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::STR_HEX, "hash", "the block hash (same as provided)"},
                            {RPCResult::Type::NUM, "confirmations", "The number of confirmations, or -1 if the block is not on the main chain"},
                            {RPCResult::Type::NUM, "height", "The block height or index"},
                            {RPCResult::Type::NUM, "version", "The block version"},
                            {RPCResult::Type::STR_HEX, "versionHex", "The block version formatted in hexadecimal"},
                            {RPCResult::Type::STR_HEX, "merkleroot", "The merkle root"},
                            {RPCResult::Type::NUM_TIME, "time", "The block time expressed in " + UNIX_EPOCH_TIME},
                            {RPCResult::Type::NUM_TIME, "mediantime", "The median block time expressed in " + UNIX_EPOCH_TIME},
                            {RPCResult::Type::NUM, "nonce", "The nonce"},
                            {RPCResult::Type::STR_HEX, "bits", "nBits: compact representation of the block difficulty target"},
                            {RPCResult::Type::STR_HEX, "target", "The difficulty target"},
                            {RPCResult::Type::NUM, "difficulty", "The difficulty"},
                            {RPCResult::Type::STR_HEX, "chainwork", "Expected number of hashes required to produce the current chain"},
                            {RPCResult::Type::NUM, "nTx", "The number of transactions in the block"},
                            {RPCResult::Type::STR_HEX, "previousblockhash", /*optional=*/true, "The hash of the previous block (if available)"},
                            {RPCResult::Type::STR_HEX, "nextblockhash", /*optional=*/true, "The hash of the next block (if available)"},
                        }},
                    RPCResult{"for verbose=false",
                        RPCResult::Type::STR_HEX, "", "A string that is serialized, hex-encoded data for block 'hash'"},
                },
                RPCExamples{
                    HelpExampleCli("getblockheader", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\"")
            + HelpExampleRpc("getblockheader", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\"")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    uint256 hash(ParseHashV(request.params[0], "hash"));

    bool fVerbose = true;
    if (!request.params[1].isNull())
        fVerbose = request.params[1].get_bool();

    const CBlockIndex* pblockindex;
    const CBlockIndex* tip;
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    {
        LOCK(cs_main);
        pblockindex = chainman.m_blockman.LookupBlockIndex(hash);
        tip = chainman.ActiveChain().Tip();
    }

    if (!pblockindex) {
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
    }

    if (!fVerbose)
    {
        DataStream ssBlock{};
        ssBlock << pblockindex->GetBlockHeader();
        std::string strHex = HexStr(ssBlock);
        return strHex;
    }

    return blockheaderToJSON(*tip, *pblockindex, chainman.GetConsensus());
},
    };
}

void CheckBlockDataAvailability(BlockManager& blockman, const CBlockIndex& blockindex, bool check_for_undo)
{
    AssertLockHeld(cs_main);
    uint32_t flag = check_for_undo ? BLOCK_HAVE_UNDO : BLOCK_HAVE_DATA;
    if (!(blockindex.nStatus & flag)) {
        if (blockman.IsBlockPruned(blockindex)) {
            throw JSONRPCError(RPC_MISC_ERROR, strprintf("%s not available (pruned data)", check_for_undo ? "Undo data" : "Block"));
        }
        if (check_for_undo) {
            throw JSONRPCError(RPC_MISC_ERROR, "Undo data not available");
        }
        throw JSONRPCError(RPC_MISC_ERROR, "Block not available (not fully downloaded)");
    }
}

static CBlock GetBlockChecked(BlockManager& blockman, const CBlockIndex& blockindex)
{
    CBlock block;
    {
        LOCK(cs_main);
        CheckBlockDataAvailability(blockman, blockindex, /*check_for_undo=*/false);
    }

    if (!blockman.ReadBlock(block, blockindex)) {
        // Block not found on disk. This shouldn't normally happen unless the block was
        // pruned right after we released the lock above.
        throw JSONRPCError(RPC_MISC_ERROR, "Block not found on disk");
    }

    return block;
}

static std::vector<std::byte> GetRawBlockChecked(BlockManager& blockman, const CBlockIndex& blockindex)
{
    FlatFilePos pos{};
    {
        LOCK(cs_main);
        CheckBlockDataAvailability(blockman, blockindex, /*check_for_undo=*/false);
        pos = blockindex.GetBlockPos();
    }

    if (auto data{blockman.ReadRawBlock(pos)}) return std::move(*data);
    // Block not found on disk. This shouldn't normally happen unless the block was
    // pruned right after we released the lock above.
    throw JSONRPCError(RPC_MISC_ERROR, "Block not found on disk");
}

static CBlockUndo GetUndoChecked(BlockManager& blockman, const CBlockIndex& blockindex)
{
    CBlockUndo blockUndo;

    // The Genesis block does not have undo data
    if (blockindex.nHeight == 0) return blockUndo;

    {
        LOCK(cs_main);
        CheckBlockDataAvailability(blockman, blockindex, /*check_for_undo=*/true);
    }

    if (!blockman.ReadBlockUndo(blockUndo, blockindex)) {
        throw JSONRPCError(RPC_MISC_ERROR, "Can't read undo data from disk");
    }

    return blockUndo;
}

const RPCResult getblock_vin{
    RPCResult::Type::ARR, "vin", "",
    {
        {RPCResult::Type::OBJ, "", "",
        {
            {RPCResult::Type::ELISION, "", "The same output as verbosity = 2"},
            {RPCResult::Type::OBJ, "prevout", "(Only if undo information is available)",
            {
                {RPCResult::Type::BOOL, "generated", "Coinbase or not"},
                {RPCResult::Type::NUM, "height", "The height of the prevout"},
                {RPCResult::Type::STR_AMOUNT, "value", "The value in " + CURRENCY_UNIT},
                {RPCResult::Type::OBJ, "scriptPubKey", "",
                {
                    {RPCResult::Type::STR, "asm", "Disassembly of the output script"},
                    {RPCResult::Type::STR, "desc", "Inferred descriptor for the output"},
                    {RPCResult::Type::STR_HEX, "hex", "The raw output script bytes, hex-encoded"},
                    {RPCResult::Type::STR, "address", /*optional=*/true, "The Bitcoin address (only if a well-defined address exists)"},
                    {RPCResult::Type::STR, "type", "The type (one of: " + GetAllOutputTypes() + ")"},
                }},
            }},
        }},
    }
};

static RPCHelpMan getblock()
{
    return RPCHelpMan{
        "getblock",
        "If verbosity is 0, returns a string that is serialized, hex-encoded data for block 'hash'.\n"
                "If verbosity is 1, returns an Object with information about block <hash>.\n"
                "If verbosity is 2, returns an Object with information about block <hash> and information about each transaction.\n"
                "If verbosity is 3, returns an Object with information about block <hash> and information about each transaction, including prevout information for inputs (only for unpruned blocks in the current best chain).\n",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The block hash"},
                    {"verbosity|verbose", RPCArg::Type::NUM, RPCArg::Default{1}, "0 for hex-encoded data, 1 for a JSON object, 2 for JSON object with transaction data, and 3 for JSON object with transaction data including prevout information for inputs",
                     RPCArgOptions{.skip_type_check = true}},
                },
                {
                    RPCResult{"for verbosity = 0",
                RPCResult::Type::STR_HEX, "", "A string that is serialized, hex-encoded data for block 'hash'"},
                    RPCResult{"for verbosity = 1",
                RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::STR_HEX, "hash", "the block hash (same as provided)"},
                    {RPCResult::Type::NUM, "confirmations", "The number of confirmations, or -1 if the block is not on the main chain"},
                    {RPCResult::Type::NUM, "size", "The block size"},
                    {RPCResult::Type::NUM, "strippedsize", "The block size excluding witness data"},
                    {RPCResult::Type::NUM, "weight", "The block weight as defined in BIP 141"},
                    {RPCResult::Type::OBJ, "coinbase_tx", "Coinbase transaction metadata",
                    {
                        {RPCResult::Type::NUM, "version", "The coinbase transaction version"},
                        {RPCResult::Type::NUM, "locktime", "The coinbase transaction's locktime (nLockTime)"},
                        {RPCResult::Type::NUM, "sequence", "The coinbase input's sequence number (nSequence)"},
                        {RPCResult::Type::STR_HEX, "coinbase", "The coinbase input's script"},
                        {RPCResult::Type::STR_HEX, "witness", /*optional=*/true, "The coinbase input's first (and only) witness stack element, if present"},
                    }},
                    {RPCResult::Type::NUM, "height", "The block height or index"},
                    {RPCResult::Type::NUM, "version", "The block version"},
                    {RPCResult::Type::STR_HEX, "versionHex", "The block version formatted in hexadecimal"},
                    {RPCResult::Type::STR_HEX, "merkleroot", "The merkle root"},
                    {RPCResult::Type::ARR, "tx", "The transaction ids",
                        {{RPCResult::Type::STR_HEX, "", "The transaction id"}}},
                    {RPCResult::Type::NUM_TIME, "time",       "The block time expressed in " + UNIX_EPOCH_TIME},
                    {RPCResult::Type::NUM_TIME, "mediantime", "The median block time expressed in " + UNIX_EPOCH_TIME},
                    {RPCResult::Type::NUM, "nonce", "The nonce"},
                    {RPCResult::Type::STR_HEX, "bits", "nBits: compact representation of the block difficulty target"},
                    {RPCResult::Type::STR_HEX, "target", "The difficulty target"},
                    {RPCResult::Type::NUM, "difficulty", "The difficulty"},
                    {RPCResult::Type::STR_HEX, "chainwork", "Expected number of hashes required to produce the chain up to this block (in hex)"},
                    {RPCResult::Type::NUM, "nTx", "The number of transactions in the block"},
                    {RPCResult::Type::STR_HEX, "previousblockhash", /*optional=*/true, "The hash of the previous block (if available)"},
                    {RPCResult::Type::STR_HEX, "nextblockhash", /*optional=*/true, "The hash of the next block (if available)"},
                }},
                    RPCResult{"for verbosity = 2",
                RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::ELISION, "", "Same output as verbosity = 1"},
                    {RPCResult::Type::ARR, "tx", "",
                    {
                        {RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::ELISION, "", "The transactions in the format of the getrawtransaction RPC. Different from verbosity = 1 \"tx\" result"},
                            {RPCResult::Type::NUM, "fee", /*optional=*/true, "The transaction fee in " + CURRENCY_UNIT + ", omitted if block undo data is not available"},
                        }},
                    }},
                }},
                    RPCResult{"for verbosity = 3",
                RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::ELISION, "", "Same output as verbosity = 2"},
                    {RPCResult::Type::ARR, "tx", "",
                    {
                        {RPCResult::Type::OBJ, "", "",
                        {
                            getblock_vin,
                        }},
                    }},
                }},
        },
                RPCExamples{
                    HelpExampleCli("getblock", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\"")
            + HelpExampleRpc("getblock", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\"")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    uint256 hash(ParseHashV(request.params[0], "blockhash"));

    int verbosity{ParseVerbosity(request.params[1], /*default_verbosity=*/1, /*allow_bool=*/true)};

    const CBlockIndex* pblockindex;
    const CBlockIndex* tip;
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    {
        LOCK(cs_main);
        pblockindex = chainman.m_blockman.LookupBlockIndex(hash);
        tip = chainman.ActiveChain().Tip();

        if (!pblockindex) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }
    }

    const std::vector<std::byte> block_data{GetRawBlockChecked(chainman.m_blockman, *pblockindex)};

    if (verbosity <= 0) {
        return HexStr(block_data);
    }

    CBlock block{};
    // B3 chains: the raw bytes are the canonical marker-aware encoding
    // (legacy body or modern body + MPA payloads); the stock witness codec
    // cannot parse them (it rejects the MPA optional-data flag).
    if (chainman.GetConsensus().legacy_b3coin) {
        SpanReader{block_data} >> legacy::TX_LEGACY(block);
    } else {
        SpanReader{block_data} >> TX_WITH_WITNESS(block);
    }

    TxVerbosity tx_verbosity;
    if (verbosity == 1) {
        tx_verbosity = TxVerbosity::SHOW_TXID;
    } else if (verbosity == 2) {
        tx_verbosity = TxVerbosity::SHOW_DETAILS;
    } else {
        tx_verbosity = TxVerbosity::SHOW_DETAILS_AND_PREVOUT;
    }

    return blockToJSON(chainman.m_blockman, block, *tip, *pblockindex, tx_verbosity, chainman.GetConsensus());
},
    };
}

//! Return height of highest block that has been pruned, or std::nullopt if no blocks have been pruned
std::optional<int> GetPruneHeight(const BlockManager& blockman, const CChain& chain) {
    AssertLockHeld(::cs_main);

    // Search for the last block missing block data or undo data. Don't let the
    // search consider the genesis block, because the genesis block does not
    // have undo data, but should not be considered pruned.
    const CBlockIndex* first_block{chain[1]};
    const CBlockIndex* chain_tip{chain.Tip()};

    // If there are no blocks after the genesis block, or no blocks at all, nothing is pruned.
    if (!first_block || !chain_tip) return std::nullopt;

    // If the chain tip is pruned, everything is pruned.
    if ((chain_tip->nStatus & BLOCK_HAVE_MASK) != BLOCK_HAVE_MASK) return chain_tip->nHeight;

    const auto& first_unpruned{blockman.GetFirstBlock(*chain_tip, /*status_mask=*/BLOCK_HAVE_MASK, first_block)};
    if (&first_unpruned == first_block) {
        // All blocks between first_block and chain_tip have data, so nothing is pruned.
        return std::nullopt;
    }

    // Block before the first unpruned block is the last pruned block.
    return CHECK_NONFATAL(first_unpruned.pprev)->nHeight;
}

static RPCHelpMan pruneblockchain()
{
    return RPCHelpMan{"pruneblockchain",
                "Attempts to delete block and undo data up to a specified height or timestamp, if eligible for pruning.\n"
                "Requires `-prune` to be enabled at startup. While pruned data may be re-fetched in some cases (e.g., via `getblockfrompeer`), local deletion is irreversible.\n",
                {
                    {"height", RPCArg::Type::NUM, RPCArg::Optional::NO, "The block height to prune up to. May be set to a discrete height, or to a " + UNIX_EPOCH_TIME + "\n"
            "                  to prune blocks whose block time is at least 2 hours older than the provided timestamp."},
                },
                RPCResult{
                    RPCResult::Type::NUM, "", "Height of the last block pruned"},
                RPCExamples{
                    HelpExampleCli("pruneblockchain", "1000")
            + HelpExampleRpc("pruneblockchain", "1000")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    if (!chainman.m_blockman.IsPruneMode()) {
        throw JSONRPCError(RPC_MISC_ERROR, "Cannot prune blocks because node is not in prune mode.");
    }

    LOCK(cs_main);
    Chainstate& active_chainstate = chainman.ActiveChainstate();
    CChain& active_chain = active_chainstate.m_chain;

    int heightParam = request.params[0].getInt<int>();
    if (heightParam < 0) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Negative block height.");
    }

    // Height value more than a billion is too high to be a block height, and
    // too low to be a block time (corresponds to timestamp from Sep 2001).
    if (heightParam > 1000000000) {
        // Add a 2 hour buffer to include blocks which might have had old timestamps
        const CBlockIndex* pindex = active_chain.FindEarliestAtLeast(heightParam - TIMESTAMP_WINDOW, 0);
        if (!pindex) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Could not find block with at least the specified timestamp.");
        }
        heightParam = pindex->nHeight;
    }

    unsigned int height = (unsigned int) heightParam;
    unsigned int chainHeight = (unsigned int) active_chain.Height();
    if (chainHeight < chainman.GetParams().PruneAfterHeight()) {
        throw JSONRPCError(RPC_MISC_ERROR, "Blockchain is too short for pruning.");
    } else if (height > chainHeight) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, "Blockchain is shorter than the attempted prune height.");
    } else if (height > chainHeight - MIN_BLOCKS_TO_KEEP) {
        LogDebug(BCLog::RPC, "Attempt to prune blocks close to the tip.  Retaining the minimum number of blocks.\n");
        height = chainHeight - MIN_BLOCKS_TO_KEEP;
    }

    PruneBlockFilesManual(active_chainstate, height);
    return GetPruneHeight(chainman.m_blockman, active_chain).value_or(-1);
},
    };
}

CoinStatsHashType ParseHashType(std::string_view hash_type_input)
{
    if (hash_type_input == "hash_serialized_3") {
        return CoinStatsHashType::HASH_SERIALIZED;
    } else if (hash_type_input == "muhash") {
        return CoinStatsHashType::MUHASH;
    } else if (hash_type_input == "none") {
        return CoinStatsHashType::NONE;
    } else {
        throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("'%s' is not a valid hash_type", hash_type_input));
    }
}

/**
 * Calculate statistics about the unspent transaction output set
 *
 * @param[in] index_requested Signals if the coinstatsindex should be used (when available).
 */
static std::optional<kernel::CCoinsStats> GetUTXOStats(CCoinsView* view, node::BlockManager& blockman,
                                                       kernel::CoinStatsHashType hash_type,
                                                       const std::function<void()>& interruption_point = {},
                                                       const CBlockIndex* pindex = nullptr,
                                                       bool index_requested = true)
{
    // Use CoinStatsIndex if it is requested and available and a hash_type of Muhash or None was requested
    if ((hash_type == kernel::CoinStatsHashType::MUHASH || hash_type == kernel::CoinStatsHashType::NONE) && g_coin_stats_index && index_requested) {
        if (pindex) {
            return g_coin_stats_index->LookUpStats(*pindex);
        } else {
            CBlockIndex& block_index = *CHECK_NONFATAL(WITH_LOCK(::cs_main, return blockman.LookupBlockIndex(view->GetBestBlock())));
            return g_coin_stats_index->LookUpStats(block_index);
        }
    }

    // If the coinstats index isn't requested or is otherwise not usable, the
    // pindex should either be null or equal to the view's best block. This is
    // because without the coinstats index we can only get coinstats about the
    // best block.
    CHECK_NONFATAL(!pindex || pindex->GetBlockHash() == view->GetBestBlock());

    return kernel::ComputeUTXOStats(hash_type, view, blockman, interruption_point);
}

static RPCHelpMan gettxoutsetinfo()
{
    return RPCHelpMan{
        "gettxoutsetinfo",
        "Returns statistics about the unspent transaction output set.\n"
                "Note this call may take some time if you are not using coinstatsindex.\n",
                {
                    {"hash_type", RPCArg::Type::STR, RPCArg::Default{"hash_serialized_3"}, "Which UTXO set hash should be calculated. Options: 'hash_serialized_3' (the legacy algorithm), 'muhash', 'none'."},
                    {"hash_or_height", RPCArg::Type::NUM, RPCArg::DefaultHint{"the current best block"}, "The block hash or height of the target height (only available with coinstatsindex).",
                     RPCArgOptions{
                         .skip_type_check = true,
                         .type_str = {"", "string or numeric"},
                     }},
                    {"use_index", RPCArg::Type::BOOL, RPCArg::Default{true}, "Use coinstatsindex, if available."},
                },
                RPCResult{
                    RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::NUM, "height", "The block height (index) of the returned statistics"},
                        {RPCResult::Type::STR_HEX, "bestblock", "The hash of the block at which these statistics are calculated"},
                        {RPCResult::Type::NUM, "txouts", "The number of unspent transaction outputs"},
                        {RPCResult::Type::NUM, "bogosize", "Database-independent, meaningless metric indicating the UTXO set size"},
                        {RPCResult::Type::STR_HEX, "hash_serialized_3", /*optional=*/true, "The serialized hash (only present if 'hash_serialized_3' hash_type is chosen)"},
                        {RPCResult::Type::STR_HEX, "muhash", /*optional=*/true, "The serialized hash (only present if 'muhash' hash_type is chosen)"},
                        {RPCResult::Type::NUM, "transactions", /*optional=*/true, "The number of transactions with unspent outputs (not available when coinstatsindex is used)"},
                        {RPCResult::Type::NUM, "disk_size", /*optional=*/true, "The estimated size of the chainstate on disk (not available when coinstatsindex is used)"},
                        {RPCResult::Type::STR_AMOUNT, "total_amount", "The total amount of coins in the UTXO set"},
                        {RPCResult::Type::STR_AMOUNT, "total_unspendable_amount", /*optional=*/true, "The total amount of coins permanently excluded from the UTXO set (only available if coinstatsindex is used)"},
                        {RPCResult::Type::OBJ, "block_info", /*optional=*/true, "Info on amounts in the block at this block height (only available if coinstatsindex is used)",
                        {
                            {RPCResult::Type::STR_AMOUNT, "prevout_spent", "Total amount of all prevouts spent in this block"},
                            {RPCResult::Type::STR_AMOUNT, "coinbase", "Coinbase subsidy amount of this block"},
                            {RPCResult::Type::STR_AMOUNT, "new_outputs_ex_coinbase", "Total amount of new outputs created by this block"},
                            {RPCResult::Type::STR_AMOUNT, "unspendable", "Total amount of unspendable outputs created in this block"},
                            {RPCResult::Type::OBJ, "unspendables", "Detailed view of the unspendable categories",
                            {
                                {RPCResult::Type::STR_AMOUNT, "genesis_block", "The unspendable amount of the Genesis block subsidy"},
                                {RPCResult::Type::STR_AMOUNT, "bip30", "Transactions overridden by duplicates (no longer possible with BIP30)"},
                                {RPCResult::Type::STR_AMOUNT, "scripts", "Amounts sent to scripts that are unspendable (for example OP_RETURN outputs)"},
                                {RPCResult::Type::STR_AMOUNT, "unclaimed_rewards", "Fee rewards that miners did not claim in their coinbase transaction"},
                            }}
                        }},
                    }},
                RPCExamples{
                    HelpExampleCli("gettxoutsetinfo", "") +
                    HelpExampleCli("gettxoutsetinfo", R"("none")") +
                    HelpExampleCli("gettxoutsetinfo", R"("none" 1000)") +
                    HelpExampleCli("gettxoutsetinfo", R"("none" '"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09"')") +
                    HelpExampleCli("-named gettxoutsetinfo", R"(hash_type='muhash' use_index='false')") +
                    HelpExampleRpc("gettxoutsetinfo", "") +
                    HelpExampleRpc("gettxoutsetinfo", R"("none")") +
                    HelpExampleRpc("gettxoutsetinfo", R"("none", 1000)") +
                    HelpExampleRpc("gettxoutsetinfo", R"("none", "00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09")")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    UniValue ret(UniValue::VOBJ);

    const CBlockIndex* pindex{nullptr};
    const CoinStatsHashType hash_type{ParseHashType(self.Arg<std::string_view>("hash_type"))};
    bool index_requested = request.params[2].isNull() || request.params[2].get_bool();

    NodeContext& node = EnsureAnyNodeContext(request.context);
    ChainstateManager& chainman = EnsureChainman(node);
    Chainstate& active_chainstate = chainman.ActiveChainstate();
    active_chainstate.ForceFlushStateToDisk(/*wipe_cache=*/false);

    CCoinsView* coins_view;
    BlockManager* blockman;
    {
        LOCK(::cs_main);
        coins_view = &active_chainstate.CoinsDB();
        blockman = &active_chainstate.m_blockman;
    }

    if (!request.params[1].isNull()) {
        if (!g_coin_stats_index) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Querying specific block heights requires coinstatsindex");
        }

        if (hash_type == CoinStatsHashType::HASH_SERIALIZED) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "hash_serialized_3 hash type cannot be queried for a specific block");
        }

        if (!index_requested) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Cannot set use_index to false when querying for a specific block");
        }
        pindex = ParseHashOrHeight(request.params[1], chainman);
    }

    if (index_requested && g_coin_stats_index) {
        if (!g_coin_stats_index->BlockUntilSyncedToCurrentChain()) {
            const IndexSummary summary{g_coin_stats_index->GetSummary()};

            // If a specific block was requested and the index has already synced past that height, we can return the
            // data already even though the index is not fully synced yet.
            if (pindex && pindex->nHeight > summary.best_block_height) {
                throw JSONRPCError(RPC_INTERNAL_ERROR, strprintf("Unable to get data because coinstatsindex is still syncing. Current height: %d", summary.best_block_height));
            }
        }
    }

    const std::optional<CCoinsStats> maybe_stats = GetUTXOStats(coins_view, *blockman, hash_type, node.rpc_interruption_point, pindex, index_requested);
    if (maybe_stats.has_value()) {
        const CCoinsStats& stats = maybe_stats.value();
        ret.pushKV("height", stats.nHeight);
        ret.pushKV("bestblock", stats.hashBlock.GetHex());
        ret.pushKV("txouts", stats.nTransactionOutputs);
        ret.pushKV("bogosize", stats.nBogoSize);
        if (hash_type == CoinStatsHashType::HASH_SERIALIZED) {
            ret.pushKV("hash_serialized_3", stats.hashSerialized.GetHex());
        }
        if (hash_type == CoinStatsHashType::MUHASH) {
            ret.pushKV("muhash", stats.hashSerialized.GetHex());
        }
        CHECK_NONFATAL(stats.total_amount.has_value());
        ret.pushKV("total_amount", ValueFromAmount(stats.total_amount.value()));
        if (!stats.index_used) {
            ret.pushKV("transactions", stats.nTransactions);
            ret.pushKV("disk_size", stats.nDiskSize);
        } else {
            CCoinsStats prev_stats{};
            if (stats.nHeight > 0) {
                const CBlockIndex& block_index = *CHECK_NONFATAL(WITH_LOCK(::cs_main, return blockman->LookupBlockIndex(stats.hashBlock)));
                const std::optional<CCoinsStats> maybe_prev_stats = GetUTXOStats(coins_view, *blockman, hash_type, node.rpc_interruption_point, block_index.pprev, index_requested);
                if (!maybe_prev_stats) {
                    throw JSONRPCError(RPC_INTERNAL_ERROR, "Unable to read UTXO set");
                }
                prev_stats = maybe_prev_stats.value();
            }

            CAmount block_total_unspendable_amount = stats.total_unspendables_genesis_block +
                                                     stats.total_unspendables_bip30 +
                                                     stats.total_unspendables_scripts +
                                                     stats.total_unspendables_unclaimed_rewards;
            CAmount prev_block_total_unspendable_amount = prev_stats.total_unspendables_genesis_block +
                                                          prev_stats.total_unspendables_bip30 +
                                                          prev_stats.total_unspendables_scripts +
                                                          prev_stats.total_unspendables_unclaimed_rewards;

            ret.pushKV("total_unspendable_amount", ValueFromAmount(block_total_unspendable_amount));

            UniValue block_info(UniValue::VOBJ);
            // These per-block values should fit uint64 under normal circumstances
            arith_uint256 diff_prevout = stats.total_prevout_spent_amount - prev_stats.total_prevout_spent_amount;
            arith_uint256 diff_coinbase = stats.total_coinbase_amount - prev_stats.total_coinbase_amount;
            arith_uint256 diff_outputs = stats.total_new_outputs_ex_coinbase_amount - prev_stats.total_new_outputs_ex_coinbase_amount;
            CAmount prevout_amount = static_cast<CAmount>(diff_prevout.GetLow64());
            CAmount coinbase_amount = static_cast<CAmount>(diff_coinbase.GetLow64());
            CAmount outputs_amount = static_cast<CAmount>(diff_outputs.GetLow64());
            block_info.pushKV("prevout_spent", ValueFromAmount(prevout_amount));
            block_info.pushKV("coinbase", ValueFromAmount(coinbase_amount));
            block_info.pushKV("new_outputs_ex_coinbase", ValueFromAmount(outputs_amount));
            block_info.pushKV("unspendable", ValueFromAmount(block_total_unspendable_amount - prev_block_total_unspendable_amount));

            UniValue unspendables(UniValue::VOBJ);
            unspendables.pushKV("genesis_block", ValueFromAmount(stats.total_unspendables_genesis_block - prev_stats.total_unspendables_genesis_block));
            unspendables.pushKV("bip30", ValueFromAmount(stats.total_unspendables_bip30 - prev_stats.total_unspendables_bip30));
            unspendables.pushKV("scripts", ValueFromAmount(stats.total_unspendables_scripts - prev_stats.total_unspendables_scripts));
            unspendables.pushKV("unclaimed_rewards", ValueFromAmount(stats.total_unspendables_unclaimed_rewards - prev_stats.total_unspendables_unclaimed_rewards));
            block_info.pushKV("unspendables", std::move(unspendables));

            ret.pushKV("block_info", std::move(block_info));
        }
    } else {
        throw JSONRPCError(RPC_INTERNAL_ERROR, "Unable to read UTXO set");
    }
    return ret;
},
    };
}

static RPCHelpMan gettxout()
{
    return RPCHelpMan{
        "gettxout",
        "Returns details about an unspent transaction output.\n",
        {
            {"txid", RPCArg::Type::STR, RPCArg::Optional::NO, "The transaction id"},
            {"n", RPCArg::Type::NUM, RPCArg::Optional::NO, "vout number"},
            {"include_mempool", RPCArg::Type::BOOL, RPCArg::Default{true}, "Whether to include the mempool. Note that an unspent output that is spent in the mempool won't appear."},
        },
        {
            RPCResult{"If the UTXO was not found", RPCResult::Type::NONE, "", ""},
            RPCResult{"Otherwise", RPCResult::Type::OBJ, "", "", {
                {RPCResult::Type::STR_HEX, "bestblock", "The hash of the block at the tip of the chain"},
                {RPCResult::Type::NUM, "confirmations", "The number of confirmations"},
                {RPCResult::Type::STR_AMOUNT, "value", "The transaction value in " + CURRENCY_UNIT},
                {RPCResult::Type::OBJ, "scriptPubKey", "", {
                    {RPCResult::Type::STR, "asm", "Disassembly of the output script"},
                    {RPCResult::Type::STR, "desc", "Inferred descriptor for the output"},
                    {RPCResult::Type::STR_HEX, "hex", "The raw output script bytes, hex-encoded"},
                    {RPCResult::Type::STR, "type", "The type, eg pubkeyhash"},
                    {RPCResult::Type::STR, "address", /*optional=*/true, "The Bitcoin address (only if a well-defined address exists)"},
                }},
                {RPCResult::Type::BOOL, "coinbase", "Coinbase or not"},
            }},
        },
        RPCExamples{
            "\nGet unspent transactions\n"
            + HelpExampleCli("listunspent", "") +
            "\nView the details\n"
            + HelpExampleCli("gettxout", "\"txid\" 1") +
            "\nAs a JSON-RPC call\n"
            + HelpExampleRpc("gettxout", "\"txid\", 1")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    NodeContext& node = EnsureAnyNodeContext(request.context);
    ChainstateManager& chainman = EnsureChainman(node);
    LOCK(cs_main);

    UniValue ret(UniValue::VOBJ);

    auto hash{Txid::FromUint256(ParseHashV(request.params[0], "txid"))};
    COutPoint out{hash, request.params[1].getInt<uint32_t>()};
    bool fMempool = true;
    if (!request.params[2].isNull())
        fMempool = request.params[2].get_bool();

    Chainstate& active_chainstate = chainman.ActiveChainstate();
    CCoinsViewCache* coins_view = &active_chainstate.CoinsTip();

    std::optional<Coin> coin;
    if (fMempool) {
        const CTxMemPool& mempool = EnsureMemPool(node);
        LOCK(mempool.cs);
        CCoinsViewMemPool view(coins_view, mempool);
        if (!mempool.isSpent(out)) coin = view.GetCoin(out);
    } else {
        coin = coins_view->GetCoin(out);
    }
    if (!coin) return UniValue::VNULL;

    const CBlockIndex* pindex = active_chainstate.m_blockman.LookupBlockIndex(coins_view->GetBestBlock());
    ret.pushKV("bestblock", pindex->GetBlockHash().GetHex());
    if (coin->nHeight == MEMPOOL_HEIGHT) {
        ret.pushKV("confirmations", 0);
    } else {
        ret.pushKV("confirmations", pindex->nHeight - coin->nHeight + 1);
    }
    ret.pushKV("value", ValueFromAmount(coin->out.nValue));
    UniValue o(UniValue::VOBJ);
    ScriptToUniv(coin->out.scriptPubKey, /*out=*/o, /*include_hex=*/true, /*include_address=*/true);
    ret.pushKV("scriptPubKey", std::move(o));
    ret.pushKV("coinbase", static_cast<bool>(coin->fCoinBase));

    return ret;
},
    };
}

static RPCHelpMan verifychain()
{
    return RPCHelpMan{
        "verifychain",
        "Verifies blockchain database.\n",
                {
                    {"checklevel", RPCArg::Type::NUM, RPCArg::DefaultHint{strprintf("%d, range=0-4", DEFAULT_CHECKLEVEL)},
                        strprintf("How thorough the block verification is:\n%s", MakeUnorderedList(CHECKLEVEL_DOC))},
                    {"nblocks", RPCArg::Type::NUM, RPCArg::DefaultHint{strprintf("%d, 0=all", DEFAULT_CHECKBLOCKS)}, "The number of blocks to check."},
                },
                RPCResult{
                    RPCResult::Type::BOOL, "", "Verification finished successfully. If false, check debug.log for reason."},
                RPCExamples{
                    HelpExampleCli("verifychain", "")
            + HelpExampleRpc("verifychain", "")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    const int check_level{request.params[0].isNull() ? DEFAULT_CHECKLEVEL : request.params[0].getInt<int>()};
    const int check_depth{request.params[1].isNull() ? DEFAULT_CHECKBLOCKS : request.params[1].getInt<int>()};

    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);

    Chainstate& active_chainstate = chainman.ActiveChainstate();
    return CVerifyDB(chainman.GetNotifications()).VerifyDB(
               active_chainstate, chainman.GetParams().GetConsensus(), active_chainstate.CoinsTip(), check_level, check_depth) == VerifyDBResult::SUCCESS;
},
    };
}

static void SoftForkDescPushBack(const CBlockIndex* blockindex, UniValue& softforks, const ChainstateManager& chainman, Consensus::BuriedDeployment dep)
{
    // For buried deployments.

    if (!DeploymentEnabled(chainman, dep)) return;

    UniValue rv(UniValue::VOBJ);
    rv.pushKV("type", "buried");
    // getdeploymentinfo reports the softfork as active from when the chain height is
    // one below the activation height
    rv.pushKV("active", DeploymentActiveAfter(blockindex, chainman, dep));
    rv.pushKV("height", chainman.GetConsensus().DeploymentHeight(dep));
    softforks.pushKV(DeploymentName(dep), std::move(rv));
}

static void SoftForkDescPushBack(const CBlockIndex* blockindex, UniValue& softforks, const ChainstateManager& chainman, Consensus::DeploymentPos id)
{
    // For BIP9 deployments.
    if (!DeploymentEnabled(chainman, id)) return;
    if (blockindex == nullptr) return;

    UniValue bip9(UniValue::VOBJ);
    BIP9Info info{chainman.m_versionbitscache.Info(*blockindex, chainman.GetConsensus(), id)};
    const auto& depparams{chainman.GetConsensus().vDeployments[id]};

    // BIP9 parameters
    if (info.stats.has_value()) {
        bip9.pushKV("bit", depparams.bit);
    }
    bip9.pushKV("start_time", depparams.nStartTime);
    bip9.pushKV("timeout", depparams.nTimeout);
    bip9.pushKV("min_activation_height", depparams.min_activation_height);

    // BIP9 status
    bip9.pushKV("status", info.current_state);
    bip9.pushKV("since", info.since);
    bip9.pushKV("status_next", info.next_state);

    // BIP9 signalling status, if applicable
    if (info.stats.has_value()) {
        UniValue statsUV(UniValue::VOBJ);
        statsUV.pushKV("period", info.stats->period);
        statsUV.pushKV("elapsed", info.stats->elapsed);
        statsUV.pushKV("count", info.stats->count);
        if (info.stats->threshold > 0 || info.stats->possible) {
            statsUV.pushKV("threshold", info.stats->threshold);
            statsUV.pushKV("possible", info.stats->possible);
        }
        bip9.pushKV("statistics", std::move(statsUV));

        std::string sig;
        sig.reserve(info.signalling_blocks.size());
        for (const bool s : info.signalling_blocks) {
            sig.push_back(s ? '#' : '-');
        }
        bip9.pushKV("signalling", sig);
    }

    UniValue rv(UniValue::VOBJ);
    rv.pushKV("type", "bip9");
    bool is_active = false;
    if (info.active_since.has_value()) {
        rv.pushKV("height", *info.active_since);
        is_active = (*info.active_since <= blockindex->nHeight + 1);
    }
    rv.pushKV("active", is_active);
    rv.pushKV("bip9", bip9);
    softforks.pushKV(DeploymentName(id), std::move(rv));
}

// used by rest.cpp:rest_chaininfo, so cannot be static
RPCHelpMan getblockchaininfo()
{
    return RPCHelpMan{"getblockchaininfo",
        "Returns an object containing various state info regarding blockchain processing.\n",
        {},
        RPCResult{
            RPCResult::Type::OBJ, "", "",
            {
                {RPCResult::Type::STR, "chain", "current network name (" LIST_CHAIN_NAMES ")"},
                {RPCResult::Type::NUM, "blocks", "the height of the most-work fully-validated chain. The genesis block has height 0"},
                {RPCResult::Type::NUM, "headers", "the current number of headers we have validated"},
                {RPCResult::Type::STR, "bestblockhash", "the hash of the currently best block"},
                {RPCResult::Type::STR_HEX, "bits", "nBits: compact representation of the block difficulty target"},
                {RPCResult::Type::STR_HEX, "target", "The difficulty target"},
                {RPCResult::Type::NUM, "difficulty", "the current difficulty"},
                {RPCResult::Type::NUM_TIME, "time", "The block time expressed in " + UNIX_EPOCH_TIME},
                {RPCResult::Type::NUM_TIME, "mediantime", "The median block time expressed in " + UNIX_EPOCH_TIME},
                {RPCResult::Type::NUM, "verificationprogress", "estimate of verification progress [0..1]"},
                {RPCResult::Type::BOOL, "initialblockdownload", "(debug information) estimate of whether this node is in Initial Block Download mode"},
                {RPCResult::Type::STR_HEX, "chainwork", "total amount of work in active chain, in hexadecimal"},
                {RPCResult::Type::NUM, "size_on_disk", "the estimated size of the block and undo files on disk"},
                {RPCResult::Type::BOOL, "pruned", "if the blocks are subject to pruning"},
                {RPCResult::Type::NUM, "pruneheight", /*optional=*/true, "the first block unpruned, all previous blocks were pruned (only present if pruning is enabled)"},
                {RPCResult::Type::BOOL, "automatic_pruning", /*optional=*/true, "whether automatic pruning is enabled (only present if pruning is enabled)"},
                {RPCResult::Type::NUM, "prune_target_size", /*optional=*/true, "the target size used by pruning (only present if automatic pruning is enabled)"},
                {RPCResult::Type::STR_HEX, "signet_challenge", /*optional=*/true, "the block challenge (aka. block script), in hexadecimal (only present if the current network is a signet)"},
                {RPCResult::Type::STR_AMOUNT, "moneysupply", /*optional=*/true, "cumulative money supply at the tip (only present on a legacy B3 chain)"},
                {RPCResult::Type::STR_AMOUNT, "fn_integrated", /*optional=*/true, "total coins destroyed as historical Fundamental Node collateral via proof of integration (only present on a legacy B3 chain)"},
                (IsDeprecatedRPCEnabled("warnings") ?
                    RPCResult{RPCResult::Type::STR, "warnings", "any network and blockchain warnings (DEPRECATED)"} :
                    RPCResult{RPCResult::Type::ARR, "warnings", "any network and blockchain warnings (run with `-deprecatedrpc=warnings` to return the latest warning as a single string)",
                    {
                        {RPCResult::Type::STR, "", "warning"},
                    }
                    }
                ),
            }},
        RPCExamples{
            HelpExampleCli("getblockchaininfo", "")
            + HelpExampleRpc("getblockchaininfo", "")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);
    Chainstate& active_chainstate = chainman.ActiveChainstate();

    const CBlockIndex& tip{*CHECK_NONFATAL(active_chainstate.m_chain.Tip())};
    const int height{tip.nHeight};
    UniValue obj(UniValue::VOBJ);
    obj.pushKV("chain", chainman.GetParams().GetChainTypeString());
    obj.pushKV("blocks", height);
    obj.pushKV("headers", chainman.m_best_header ? chainman.m_best_header->nHeight : -1);
    obj.pushKV("bestblockhash", tip.GetBlockHash().GetHex());
    obj.pushKV("bits", strprintf("%08x", tip.nBits));
    obj.pushKV("target", GetTarget(tip, chainman.GetConsensus()).GetHex());
    obj.pushKV("difficulty", GetDifficulty(tip));
    obj.pushKV("time", tip.GetBlockTime());
    obj.pushKV("mediantime", tip.GetMedianTimePast());
    obj.pushKV("verificationprogress", chainman.GuessVerificationProgress(&tip));
    obj.pushKV("initialblockdownload", chainman.IsInitialBlockDownload());
    obj.pushKV("chainwork", tip.nChainWork.GetHex());
    obj.pushKV("size_on_disk", chainman.m_blockman.CalculateCurrentUsage());
    obj.pushKV("pruned", chainman.m_blockman.IsPruneMode());
    if (chainman.m_blockman.IsPruneMode()) {
        const auto prune_height{GetPruneHeight(chainman.m_blockman, active_chainstate.m_chain)};
        obj.pushKV("pruneheight", prune_height ? prune_height.value() + 1 : 0);

        const bool automatic_pruning{chainman.m_blockman.GetPruneTarget() != BlockManager::PRUNE_TARGET_MANUAL};
        obj.pushKV("automatic_pruning",  automatic_pruning);
        if (automatic_pruning) {
            obj.pushKV("prune_target_size", chainman.m_blockman.GetPruneTarget());
        }
    }
    if (chainman.GetParams().GetChainType() == ChainType::SIGNET) {
        const std::vector<uint8_t>& signet_challenge =
            chainman.GetParams().GetConsensus().signet_challenge;
        obj.pushKV("signet_challenge", HexStr(signet_challenge));
    }
    if (chainman.GetConsensus().legacy_b3coin) {
        obj.pushKV("moneysupply", ValueFromAmount(tip.m_legacy_money_supply));
        obj.pushKV("fn_integrated", ValueFromAmount(tip.m_legacy_fn_integrated));
    }

    NodeContext& node = EnsureAnyNodeContext(request.context);
    obj.pushKV("warnings", node::GetWarningsForRpc(*CHECK_NONFATAL(node.warnings), IsDeprecatedRPCEnabled("warnings")));
    return obj;
},
    };
}

namespace {
const std::vector<RPCResult> RPCHelpForDeployment{
    {RPCResult::Type::STR, "type", "one of \"buried\", \"bip9\""},
    {RPCResult::Type::NUM, "height", /*optional=*/true, "height of the first block which the rules are or will be enforced (only for \"buried\" type, or \"bip9\" type with \"active\" status)"},
    {RPCResult::Type::BOOL, "active", "true if the rules are enforced for the mempool and the next block"},
    {RPCResult::Type::OBJ, "bip9", /*optional=*/true, "status of bip9 softforks (only for \"bip9\" type)",
    {
        {RPCResult::Type::NUM, "bit", /*optional=*/true, "the bit (0-28) in the block version field used to signal this softfork (only for \"started\" and \"locked_in\" status)"},
        {RPCResult::Type::NUM_TIME, "start_time", "the minimum median time past of a block at which the bit gains its meaning"},
        {RPCResult::Type::NUM_TIME, "timeout", "the median time past of a block at which the deployment is considered failed if not yet locked in"},
        {RPCResult::Type::NUM, "min_activation_height", "minimum height of blocks for which the rules may be enforced"},
        {RPCResult::Type::STR, "status", "status of deployment at specified block (one of \"defined\", \"started\", \"locked_in\", \"active\", \"failed\")"},
        {RPCResult::Type::NUM, "since", "height of the first block to which the status applies"},
        {RPCResult::Type::STR, "status_next", "status of deployment at the next block"},
        {RPCResult::Type::OBJ, "statistics", /*optional=*/true, "numeric statistics about signalling for a softfork (only for \"started\" and \"locked_in\" status)",
        {
            {RPCResult::Type::NUM, "period", "the length in blocks of the signalling period"},
            {RPCResult::Type::NUM, "threshold", /*optional=*/true, "the number of blocks with the version bit set required to activate the feature (only for \"started\" status)"},
            {RPCResult::Type::NUM, "elapsed", "the number of blocks elapsed since the beginning of the current period"},
            {RPCResult::Type::NUM, "count", "the number of blocks with the version bit set in the current period"},
            {RPCResult::Type::BOOL, "possible", /*optional=*/true, "returns false if there are not enough blocks left in this period to pass activation threshold (only for \"started\" status)"},
        }},
        {RPCResult::Type::STR, "signalling", /*optional=*/true, "indicates blocks that signalled with a # and blocks that did not with a -"},
    }},
};

UniValue DeploymentInfo(const CBlockIndex* blockindex, const ChainstateManager& chainman)
{
    UniValue softforks(UniValue::VOBJ);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_HEIGHTINCB);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_DERSIG);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_CLTV);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_CSV);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_SEGWIT);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_TESTDUMMY);
    SoftForkDescPushBack(blockindex, softforks, chainman, Consensus::DEPLOYMENT_TAPROOT);
    return softforks;
}
} // anon namespace

RPCHelpMan getdeploymentinfo()
{
    return RPCHelpMan{"getdeploymentinfo",
        "Returns an object containing various state info regarding deployments of consensus changes.",
        {
            {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Default{"hash of current chain tip"}, "The block hash at which to query deployment state"},
        },
        RPCResult{
            RPCResult::Type::OBJ, "", "", {
                {RPCResult::Type::STR, "hash", "requested block hash (or tip)"},
                {RPCResult::Type::NUM, "height", "requested block height (or tip)"},
                {RPCResult::Type::ARR, "script_flags", "script verify flags for the block", {
                    {RPCResult::Type::STR, "flag", "a script verify flag"},
                }},
                {RPCResult::Type::OBJ_DYN, "deployments", "", {
                    {RPCResult::Type::OBJ, "xxxx", "name of the deployment", RPCHelpForDeployment}
                }},
            }
        },
        RPCExamples{ HelpExampleCli("getdeploymentinfo", "") + HelpExampleRpc("getdeploymentinfo", "") },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
        {
            const ChainstateManager& chainman = EnsureAnyChainman(request.context);
            LOCK(cs_main);
            const Chainstate& active_chainstate = chainman.ActiveChainstate();

            const CBlockIndex* blockindex;
            if (request.params[0].isNull()) {
                blockindex = CHECK_NONFATAL(active_chainstate.m_chain.Tip());
            } else {
                const uint256 hash(ParseHashV(request.params[0], "blockhash"));
                blockindex = chainman.m_blockman.LookupBlockIndex(hash);
                if (!blockindex) {
                    throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
                }
            }

            UniValue deploymentinfo(UniValue::VOBJ);
            deploymentinfo.pushKV("hash", blockindex->GetBlockHash().ToString());
            deploymentinfo.pushKV("height", blockindex->nHeight);
            {
                const auto flagnames = GetScriptFlagNames(GetBlockScriptFlags(*blockindex, chainman));
                UniValue uv_flagnames(UniValue::VARR);
                uv_flagnames.push_backV(flagnames.begin(), flagnames.end());
                deploymentinfo.pushKV("script_flags", uv_flagnames);
            }
            deploymentinfo.pushKV("deployments", DeploymentInfo(blockindex, chainman));
            return deploymentinfo;
        },
    };
}

/** Comparison function for sorting the getchaintips heads.  */
struct CompareBlocksByHeight
{
    bool operator()(const CBlockIndex* a, const CBlockIndex* b) const
    {
        /* Make sure that unequal blocks with the same height do not compare
           equal. Use the pointers themselves to make a distinction. */

        if (a->nHeight != b->nHeight)
          return (a->nHeight > b->nHeight);

        return a < b;
    }
};

static RPCHelpMan getchaintips()
{
    return RPCHelpMan{"getchaintips",
                "Return information about all known tips in the block tree,"
                " including the main chain as well as orphaned branches.\n",
                {},
                RPCResult{
                    RPCResult::Type::ARR, "", "",
                    {{RPCResult::Type::OBJ, "", "",
                        {
                            {RPCResult::Type::NUM, "height", "height of the chain tip"},
                            {RPCResult::Type::STR_HEX, "hash", "block hash of the tip"},
                            {RPCResult::Type::NUM, "branchlen", "zero for main chain, otherwise length of branch connecting the tip to the main chain"},
                            {RPCResult::Type::STR, "status", "status of the chain, \"active\" for the main chain\n"
            "Possible values for status:\n"
            "1.  \"invalid\"               This branch contains at least one invalid block\n"
            "2.  \"headers-only\"          Not all blocks for this branch are available, but the headers are valid\n"
            "3.  \"valid-headers\"         All blocks are available for this branch, but they were never fully validated\n"
            "4.  \"valid-fork\"            This branch is not part of the active chain, but is fully validated\n"
            "5.  \"active\"                This is the tip of the active main chain, which is certainly valid"},
                        }}}},
                RPCExamples{
                    HelpExampleCli("getchaintips", "")
            + HelpExampleRpc("getchaintips", "")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    LOCK(cs_main);
    CChain& active_chain = chainman.ActiveChain();

    /*
     * Idea: The set of chain tips is the active chain tip, plus orphan blocks which do not have another orphan building off of them.
     * Algorithm:
     *  - Make one pass through BlockIndex(), picking out the orphan blocks, and also storing a set of the orphan block's pprev pointers.
     *  - Iterate through the orphan blocks. If the block isn't pointed to by another orphan, it is a chain tip.
     *  - Add the active chain tip
     */
    std::set<const CBlockIndex*, CompareBlocksByHeight> setTips;
    std::set<const CBlockIndex*> setOrphans;
    std::set<const CBlockIndex*> setPrevs;

    for (const auto& [_, block_index] : chainman.BlockIndex()) {
        if (!active_chain.Contains(&block_index)) {
            setOrphans.insert(&block_index);
            setPrevs.insert(block_index.pprev);
        }
    }

    for (std::set<const CBlockIndex*>::iterator it = setOrphans.begin(); it != setOrphans.end(); ++it) {
        if (setPrevs.erase(*it) == 0) {
            setTips.insert(*it);
        }
    }

    // Always report the currently active tip.
    setTips.insert(active_chain.Tip());

    /* Construct the output array.  */
    UniValue res(UniValue::VARR);
    for (const CBlockIndex* block : setTips) {
        UniValue obj(UniValue::VOBJ);
        obj.pushKV("height", block->nHeight);
        obj.pushKV("hash", block->phashBlock->GetHex());

        const int branchLen = block->nHeight - active_chain.FindFork(block)->nHeight;
        obj.pushKV("branchlen", branchLen);

        std::string status;
        if (active_chain.Contains(block)) {
            // This block is part of the currently active chain.
            status = "active";
        } else if (block->nStatus & BLOCK_FAILED_VALID) {
            // This block or one of its ancestors is invalid.
            status = "invalid";
        } else if (!block->HaveNumChainTxs()) {
            // This block cannot be connected because full block data for it or one of its parents is missing.
            status = "headers-only";
        } else if (block->IsValid(BLOCK_VALID_SCRIPTS)) {
            // This block is fully validated, but no longer part of the active chain. It was probably the active block once, but was reorganized.
            status = "valid-fork";
        } else if (block->IsValid(BLOCK_VALID_TREE)) {
            // The headers for this block are valid, but it has not been validated. It was probably never part of the most-work chain.
            status = "valid-headers";
        } else {
            // No clue.
            status = "unknown";
        }
        obj.pushKV("status", status);

        res.push_back(std::move(obj));
    }

    return res;
},
    };
}

static RPCHelpMan preciousblock()
{
    return RPCHelpMan{
        "preciousblock",
        "Treats a block as if it were received before others with the same work.\n"
                "\nA later preciousblock call can override the effect of an earlier one.\n"
                "\nThe effects of preciousblock are not retained across restarts.\n",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "the hash of the block to mark as precious"},
                },
                RPCResult{RPCResult::Type::NONE, "", ""},
                RPCExamples{
                    HelpExampleCli("preciousblock", "\"blockhash\"")
            + HelpExampleRpc("preciousblock", "\"blockhash\"")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    uint256 hash(ParseHashV(request.params[0], "blockhash"));
    CBlockIndex* pblockindex;

    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    {
        LOCK(cs_main);
        pblockindex = chainman.m_blockman.LookupBlockIndex(hash);
        if (!pblockindex) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }
    }

    BlockValidationState state;
    chainman.ActiveChainstate().PreciousBlock(state, pblockindex);

    if (!state.IsValid()) {
        throw JSONRPCError(RPC_DATABASE_ERROR, state.ToString());
    }

    return UniValue::VNULL;
},
    };
}

void InvalidateBlock(ChainstateManager& chainman, const uint256 block_hash) {
    BlockValidationState state;
    CBlockIndex* pblockindex;
    {
        LOCK(chainman.GetMutex());
        pblockindex = chainman.m_blockman.LookupBlockIndex(block_hash);
        if (!pblockindex) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }
    }
    chainman.ActiveChainstate().InvalidateBlock(state, pblockindex);

    if (state.IsValid()) {
        chainman.ActiveChainstate().ActivateBestChain(state);
    }

    if (!state.IsValid()) {
        throw JSONRPCError(RPC_DATABASE_ERROR, state.ToString());
    }
}

static RPCHelpMan invalidateblock()
{
    return RPCHelpMan{
        "invalidateblock",
        "Permanently marks a block as invalid, as if it violated a consensus rule.\n",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "the hash of the block to mark as invalid"},
                },
                RPCResult{RPCResult::Type::NONE, "", ""},
                RPCExamples{
                    HelpExampleCli("invalidateblock", "\"blockhash\"")
            + HelpExampleRpc("invalidateblock", "\"blockhash\"")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    uint256 hash(ParseHashV(request.params[0], "blockhash"));

    InvalidateBlock(chainman, hash);

    return UniValue::VNULL;
},
    };
}

void ReconsiderBlock(ChainstateManager& chainman, uint256 block_hash) {
    {
        LOCK(chainman.GetMutex());
        CBlockIndex* pblockindex = chainman.m_blockman.LookupBlockIndex(block_hash);
        if (!pblockindex) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }

        chainman.ActiveChainstate().ResetBlockFailureFlags(pblockindex);
        chainman.RecalculateBestHeader();
    }

    BlockValidationState state;
    chainman.ActiveChainstate().ActivateBestChain(state);

    if (!state.IsValid()) {
        throw JSONRPCError(RPC_DATABASE_ERROR, state.ToString());
    }
}

static RPCHelpMan reconsiderblock()
{
    return RPCHelpMan{
        "reconsiderblock",
        "Removes invalidity status of a block, its ancestors and its descendants, reconsider them for activation.\n"
                "This can be used to undo the effects of invalidateblock.\n",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "the hash of the block to reconsider"},
                },
                RPCResult{RPCResult::Type::NONE, "", ""},
                RPCExamples{
                    HelpExampleCli("reconsiderblock", "\"blockhash\"")
            + HelpExampleRpc("reconsiderblock", "\"blockhash\"")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    uint256 hash(ParseHashV(request.params[0], "blockhash"));

    ReconsiderBlock(chainman, hash);

    return UniValue::VNULL;
},
    };
}

static RPCHelpMan getchaintxstats()
{
    return RPCHelpMan{
        "getchaintxstats",
        "Compute statistics about the total number and rate of transactions in the chain.\n",
                {
                    {"nblocks", RPCArg::Type::NUM, RPCArg::DefaultHint{"one month"}, "Size of the window in number of blocks"},
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::DefaultHint{"chain tip"}, "The hash of the block that ends the window."},
                },
                RPCResult{
                    RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::NUM_TIME, "time", "The timestamp for the final block in the window, expressed in " + UNIX_EPOCH_TIME},
                        {RPCResult::Type::NUM, "txcount", /*optional=*/true,
                         "The total number of transactions in the chain up to that point, if known. "
                         "It may be unknown when using assumeutxo."},
                        {RPCResult::Type::STR_HEX, "window_final_block_hash", "The hash of the final block in the window"},
                        {RPCResult::Type::NUM, "window_final_block_height", "The height of the final block in the window."},
                        {RPCResult::Type::NUM, "window_block_count", "Size of the window in number of blocks"},
                        {RPCResult::Type::NUM, "window_interval", /*optional=*/true, "The elapsed time in the window in seconds. Only returned if \"window_block_count\" is > 0"},
                        {RPCResult::Type::NUM, "window_tx_count", /*optional=*/true,
                         "The number of transactions in the window. "
                         "Only returned if \"window_block_count\" is > 0 and if txcount exists for the start and end of the window."},
                        {RPCResult::Type::NUM, "txrate", /*optional=*/true,
                         "The average rate of transactions per second in the window. "
                         "Only returned if \"window_interval\" is > 0 and if window_tx_count exists."},
                    }},
                RPCExamples{
                    HelpExampleCli("getchaintxstats", "")
            + HelpExampleRpc("getchaintxstats", "2016")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    const CBlockIndex* pindex;
    int blockcount = 30 * 24 * 60 * 60 / chainman.GetParams().GetConsensus().nPowTargetSpacing; // By default: 1 month

    if (request.params[1].isNull()) {
        LOCK(cs_main);
        pindex = chainman.ActiveChain().Tip();
    } else {
        uint256 hash(ParseHashV(request.params[1], "blockhash"));
        LOCK(cs_main);
        pindex = chainman.m_blockman.LookupBlockIndex(hash);
        if (!pindex) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }
        if (!chainman.ActiveChain().Contains(pindex)) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Block is not in main chain");
        }
    }

    CHECK_NONFATAL(pindex != nullptr);

    if (request.params[0].isNull()) {
        blockcount = std::max(0, std::min(blockcount, pindex->nHeight - 1));
    } else {
        blockcount = request.params[0].getInt<int>();

        if (blockcount < 0 || (blockcount > 0 && blockcount >= pindex->nHeight)) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid block count: should be between 0 and the block's height - 1");
        }
    }

    const CBlockIndex& past_block{*CHECK_NONFATAL(pindex->GetAncestor(pindex->nHeight - blockcount))};
    const int64_t nTimeDiff{pindex->GetMedianTimePast() - past_block.GetMedianTimePast()};

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("time", pindex->nTime);
    if (pindex->m_chain_tx_count) {
        ret.pushKV("txcount", pindex->m_chain_tx_count);
    }
    ret.pushKV("window_final_block_hash", pindex->GetBlockHash().GetHex());
    ret.pushKV("window_final_block_height", pindex->nHeight);
    ret.pushKV("window_block_count", blockcount);
    if (blockcount > 0) {
        ret.pushKV("window_interval", nTimeDiff);
        if (pindex->m_chain_tx_count != 0 && past_block.m_chain_tx_count != 0) {
            const auto window_tx_count = pindex->m_chain_tx_count - past_block.m_chain_tx_count;
            ret.pushKV("window_tx_count", window_tx_count);
            if (nTimeDiff > 0) {
                ret.pushKV("txrate", double(window_tx_count) / nTimeDiff);
            }
        }
    }

    return ret;
},
    };
}

template<typename T>
static T CalculateTruncatedMedian(std::vector<T>& scores)
{
    size_t size = scores.size();
    if (size == 0) {
        return 0;
    }

    std::sort(scores.begin(), scores.end());
    if (size % 2 == 0) {
        return (scores[size / 2 - 1] + scores[size / 2]) / 2;
    } else {
        return scores[size / 2];
    }
}

void CalculatePercentilesByWeight(CAmount result[NUM_GETBLOCKSTATS_PERCENTILES], std::vector<std::pair<CAmount, int64_t>>& scores, int64_t total_weight)
{
    if (scores.empty()) {
        return;
    }

    std::sort(scores.begin(), scores.end());

    // 10th, 25th, 50th, 75th, and 90th percentile weight units.
    const double weights[NUM_GETBLOCKSTATS_PERCENTILES] = {
        total_weight / 10.0, total_weight / 4.0, total_weight / 2.0, (total_weight * 3.0) / 4.0, (total_weight * 9.0) / 10.0
    };

    int64_t next_percentile_index = 0;
    int64_t cumulative_weight = 0;
    for (const auto& element : scores) {
        cumulative_weight += element.second;
        while (next_percentile_index < NUM_GETBLOCKSTATS_PERCENTILES && cumulative_weight >= weights[next_percentile_index]) {
            result[next_percentile_index] = element.first;
            ++next_percentile_index;
        }
    }

    // Fill any remaining percentiles with the last value.
    for (int64_t i = next_percentile_index; i < NUM_GETBLOCKSTATS_PERCENTILES; i++) {
        result[i] = scores.back().first;
    }
}

template<typename T>
static inline bool SetHasKeys(const std::set<T>& set) {return false;}
template<typename T, typename Tk, typename... Args>
static inline bool SetHasKeys(const std::set<T>& set, const Tk& key, const Args&... args)
{
    return (set.contains(key)) || SetHasKeys(set, args...);
}

// outpoint (needed for the utxo index) + nHeight + fCoinBase
static constexpr size_t PER_UTXO_OVERHEAD = sizeof(COutPoint) + sizeof(uint32_t) + sizeof(bool);

static RPCHelpMan getblockstats()
{
    return RPCHelpMan{
        "getblockstats",
        "Compute per block statistics for a given window. All amounts are in satoshis.\n"
                "It won't work for some heights with pruning.\n",
                {
                    {"hash_or_height", RPCArg::Type::NUM, RPCArg::Optional::NO, "The block hash or height of the target block",
                     RPCArgOptions{
                         .skip_type_check = true,
                         .type_str = {"", "string or numeric"},
                     }},
                    {"stats", RPCArg::Type::ARR, RPCArg::DefaultHint{"all values"}, "Values to plot (see result below)",
                        {
                            {"height", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "Selected statistic"},
                            {"time", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "Selected statistic"},
                        },
                        RPCArgOptions{.oneline_description="stats"}},
                },
                RPCResult{
            RPCResult::Type::OBJ, "", "",
            {
                {RPCResult::Type::NUM, "avgfee", /*optional=*/true, "Average fee in the block"},
                {RPCResult::Type::NUM, "avgfeerate", /*optional=*/true, "Average feerate (in satoshis per virtual byte)"},
                {RPCResult::Type::NUM, "avgtxsize", /*optional=*/true, "Average transaction size"},
                {RPCResult::Type::STR_HEX, "blockhash", /*optional=*/true, "The block hash (to check for potential reorgs)"},
                {RPCResult::Type::ARR_FIXED, "feerate_percentiles", /*optional=*/true, "Feerates at the 10th, 25th, 50th, 75th, and 90th percentile weight unit (in satoshis per virtual byte)",
                {
                    {RPCResult::Type::NUM, "10th_percentile_feerate", "The 10th percentile feerate"},
                    {RPCResult::Type::NUM, "25th_percentile_feerate", "The 25th percentile feerate"},
                    {RPCResult::Type::NUM, "50th_percentile_feerate", "The 50th percentile feerate"},
                    {RPCResult::Type::NUM, "75th_percentile_feerate", "The 75th percentile feerate"},
                    {RPCResult::Type::NUM, "90th_percentile_feerate", "The 90th percentile feerate"},
                }},
                {RPCResult::Type::NUM, "height", /*optional=*/true, "The height of the block"},
                {RPCResult::Type::NUM, "ins", /*optional=*/true, "The number of inputs (excluding coinbase)"},
                {RPCResult::Type::NUM, "maxfee", /*optional=*/true, "Maximum fee in the block"},
                {RPCResult::Type::NUM, "maxfeerate", /*optional=*/true, "Maximum feerate (in satoshis per virtual byte)"},
                {RPCResult::Type::NUM, "maxtxsize", /*optional=*/true, "Maximum transaction size"},
                {RPCResult::Type::NUM, "medianfee", /*optional=*/true, "Truncated median fee in the block"},
                {RPCResult::Type::NUM, "mediantime", /*optional=*/true, "The block median time past"},
                {RPCResult::Type::NUM, "mediantxsize", /*optional=*/true, "Truncated median transaction size"},
                {RPCResult::Type::NUM, "minfee", /*optional=*/true, "Minimum fee in the block"},
                {RPCResult::Type::NUM, "minfeerate", /*optional=*/true, "Minimum feerate (in satoshis per virtual byte)"},
                {RPCResult::Type::NUM, "mintxsize", /*optional=*/true, "Minimum transaction size"},
                {RPCResult::Type::NUM, "outs", /*optional=*/true, "The number of outputs"},
                {RPCResult::Type::NUM, "subsidy", /*optional=*/true, "The block subsidy"},
                {RPCResult::Type::NUM, "swtotal_size", /*optional=*/true, "Total size of all segwit transactions"},
                {RPCResult::Type::NUM, "swtotal_weight", /*optional=*/true, "Total weight of all segwit transactions"},
                {RPCResult::Type::NUM, "swtxs", /*optional=*/true, "The number of segwit transactions"},
                {RPCResult::Type::NUM, "time", /*optional=*/true, "The block time"},
                {RPCResult::Type::NUM, "total_out", /*optional=*/true, "Total amount in all outputs (excluding coinbase and thus reward [ie subsidy + totalfee])"},
                {RPCResult::Type::NUM, "total_size", /*optional=*/true, "Total size of all non-coinbase transactions"},
                {RPCResult::Type::NUM, "total_weight", /*optional=*/true, "Total weight of all non-coinbase transactions"},
                {RPCResult::Type::NUM, "totalfee", /*optional=*/true, "The fee total"},
                {RPCResult::Type::NUM, "txs", /*optional=*/true, "The number of transactions (including coinbase)"},
                {RPCResult::Type::NUM, "utxo_increase", /*optional=*/true, "The increase/decrease in the number of unspent outputs (not discounting op_return and similar)"},
                {RPCResult::Type::NUM, "utxo_size_inc", /*optional=*/true, "The increase/decrease in size for the utxo index (not discounting op_return and similar)"},
                {RPCResult::Type::NUM, "utxo_increase_actual", /*optional=*/true, "The increase/decrease in the number of unspent outputs, not counting unspendables"},
                {RPCResult::Type::NUM, "utxo_size_inc_actual", /*optional=*/true, "The increase/decrease in size for the utxo index, not counting unspendables"},
            }},
                RPCExamples{
                    HelpExampleCli("getblockstats", R"('"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09"' '["minfeerate","avgfeerate"]')") +
                    HelpExampleCli("getblockstats", R"(1000 '["minfeerate","avgfeerate"]')") +
                    HelpExampleRpc("getblockstats", R"("00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09", ["minfeerate","avgfeerate"])") +
                    HelpExampleRpc("getblockstats", R"(1000, ["minfeerate","avgfeerate"])")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    ChainstateManager& chainman = EnsureAnyChainman(request.context);
    const CBlockIndex& pindex{*CHECK_NONFATAL(ParseHashOrHeight(request.params[0], chainman))};

    std::set<std::string> stats;
    if (!request.params[1].isNull()) {
        const UniValue stats_univalue = request.params[1].get_array();
        for (unsigned int i = 0; i < stats_univalue.size(); i++) {
            const std::string stat = stats_univalue[i].get_str();
            stats.insert(stat);
        }
    }

    const CBlock& block = GetBlockChecked(chainman.m_blockman, pindex);
    const CBlockUndo& blockUndo = GetUndoChecked(chainman.m_blockman, pindex);

    const bool do_all = stats.size() == 0; // Calculate everything if nothing selected (default)
    const bool do_mediantxsize = do_all || stats.contains("mediantxsize");
    const bool do_medianfee = do_all || stats.contains("medianfee");
    const bool do_feerate_percentiles = do_all || stats.contains("feerate_percentiles");
    const bool loop_inputs = do_all || do_medianfee || do_feerate_percentiles ||
        SetHasKeys(stats, "utxo_increase", "utxo_increase_actual", "utxo_size_inc", "utxo_size_inc_actual", "totalfee", "avgfee", "avgfeerate", "minfee", "maxfee", "minfeerate", "maxfeerate");
    const bool loop_outputs = do_all || loop_inputs || stats.contains("total_out");
    const bool do_calculate_size = do_mediantxsize ||
        SetHasKeys(stats, "total_size", "avgtxsize", "mintxsize", "maxtxsize", "swtotal_size");
    const bool do_calculate_weight = do_all || SetHasKeys(stats, "total_weight", "avgfeerate", "swtotal_weight", "avgfeerate", "feerate_percentiles", "minfeerate", "maxfeerate");
    const bool do_calculate_sw = do_all || SetHasKeys(stats, "swtxs", "swtotal_size", "swtotal_weight");

    CAmount maxfee = 0;
    CAmount maxfeerate = 0;
    CAmount minfee = MAX_MONEY;
    CAmount minfeerate = MAX_MONEY;
    CAmount total_out = 0;
    CAmount totalfee = 0;
    int64_t inputs = 0;
    int64_t maxtxsize = 0;
    int64_t mintxsize = MAX_BLOCK_SERIALIZED_SIZE;
    int64_t outputs = 0;
    int64_t swtotal_size = 0;
    int64_t swtotal_weight = 0;
    int64_t swtxs = 0;
    int64_t total_size = 0;
    int64_t total_weight = 0;
    int64_t utxos = 0;
    int64_t utxo_size_inc = 0;
    int64_t utxo_size_inc_actual = 0;
    std::vector<CAmount> fee_array;
    std::vector<std::pair<CAmount, int64_t>> feerate_array;
    std::vector<int64_t> txsize_array;

    for (size_t i = 0; i < block.vtx.size(); ++i) {
        const auto& tx = block.vtx.at(i);
        outputs += tx->vout.size();

        CAmount tx_total_out = 0;
        if (loop_outputs) {
            for (const CTxOut& out : tx->vout) {
                tx_total_out += out.nValue;

                uint64_t out_size{GetSerializeSize(out) + PER_UTXO_OVERHEAD};
                utxo_size_inc += out_size;

                // The Genesis block and the repeated BIP30 block coinbases don't change the UTXO
                // set counts, so they have to be excluded from the statistics
                if (pindex.nHeight == 0 || (IsBIP30Repeat(pindex) && tx->IsCoinBase())) continue;
                // Skip unspendable outputs since they are not included in the UTXO set
                if (out.scriptPubKey.IsUnspendable()) continue;

                ++utxos;
                utxo_size_inc_actual += out_size;
            }
        }

        if (tx->IsCoinBase()) {
            continue;
        }

        inputs += tx->vin.size(); // Don't count coinbase's fake input
        total_out += tx_total_out; // Don't count coinbase reward

        int64_t tx_size = 0;
        if (do_calculate_size) {

            tx_size = tx->ComputeTotalSize();
            if (do_mediantxsize) {
                txsize_array.push_back(tx_size);
            }
            maxtxsize = std::max(maxtxsize, tx_size);
            mintxsize = std::min(mintxsize, tx_size);
            total_size += tx_size;
        }

        int64_t weight = 0;
        if (do_calculate_weight) {
            weight = GetTransactionWeight(*tx);
            total_weight += weight;
        }

        if (do_calculate_sw && tx->HasWitness()) {
            ++swtxs;
            swtotal_size += tx_size;
            swtotal_weight += weight;
        }

        if (loop_inputs) {
            CAmount tx_total_in = 0;
            const auto& txundo = blockUndo.vtxundo.at(i - 1);
            for (const Coin& coin: txundo.vprevout) {
                const CTxOut& prevoutput = coin.out;

                tx_total_in += prevoutput.nValue;
                uint64_t prevout_size{GetSerializeSize(prevoutput) + PER_UTXO_OVERHEAD};
                utxo_size_inc -= prevout_size;
                utxo_size_inc_actual -= prevout_size;
            }

            CAmount txfee = tx_total_in - tx_total_out;
            CHECK_NONFATAL(MoneyRange(txfee));
            if (do_medianfee) {
                fee_array.push_back(txfee);
            }
            maxfee = std::max(maxfee, txfee);
            minfee = std::min(minfee, txfee);
            totalfee += txfee;

            // New feerate uses satoshis per virtual byte instead of per serialized byte
            CAmount feerate = weight ? (txfee * WITNESS_SCALE_FACTOR) / weight : 0;
            if (do_feerate_percentiles) {
                feerate_array.emplace_back(feerate, weight);
            }
            maxfeerate = std::max(maxfeerate, feerate);
            minfeerate = std::min(minfeerate, feerate);
        }
    }

    CAmount feerate_percentiles[NUM_GETBLOCKSTATS_PERCENTILES] = { 0 };
    CalculatePercentilesByWeight(feerate_percentiles, feerate_array, total_weight);

    UniValue feerates_res(UniValue::VARR);
    for (int64_t i = 0; i < NUM_GETBLOCKSTATS_PERCENTILES; i++) {
        feerates_res.push_back(feerate_percentiles[i]);
    }

    UniValue ret_all(UniValue::VOBJ);
    ret_all.pushKV("avgfee", (block.vtx.size() > 1) ? totalfee / (block.vtx.size() - 1) : 0);
    ret_all.pushKV("avgfeerate", total_weight ? (totalfee * WITNESS_SCALE_FACTOR) / total_weight : 0); // Unit: sat/vbyte
    ret_all.pushKV("avgtxsize", (block.vtx.size() > 1) ? total_size / (block.vtx.size() - 1) : 0);
    ret_all.pushKV("blockhash", pindex.GetBlockHash().GetHex());
    ret_all.pushKV("feerate_percentiles", std::move(feerates_res));
    ret_all.pushKV("height", pindex.nHeight);
    ret_all.pushKV("ins", inputs);
    ret_all.pushKV("maxfee", maxfee);
    ret_all.pushKV("maxfeerate", maxfeerate);
    ret_all.pushKV("maxtxsize", maxtxsize);
    ret_all.pushKV("medianfee", CalculateTruncatedMedian(fee_array));
    ret_all.pushKV("mediantime", pindex.GetMedianTimePast());
    ret_all.pushKV("mediantxsize", CalculateTruncatedMedian(txsize_array));
    ret_all.pushKV("minfee", (minfee == MAX_MONEY) ? 0 : minfee);
    ret_all.pushKV("minfeerate", (minfeerate == MAX_MONEY) ? 0 : minfeerate);
    ret_all.pushKV("mintxsize", mintxsize == MAX_BLOCK_SERIALIZED_SIZE ? 0 : mintxsize);
    ret_all.pushKV("outs", outputs);
    ret_all.pushKV("subsidy", GetBlockSubsidy(pindex.nHeight, chainman.GetParams().GetConsensus()));
    ret_all.pushKV("swtotal_size", swtotal_size);
    ret_all.pushKV("swtotal_weight", swtotal_weight);
    ret_all.pushKV("swtxs", swtxs);
    ret_all.pushKV("time", pindex.GetBlockTime());
    ret_all.pushKV("total_out", total_out);
    ret_all.pushKV("total_size", total_size);
    ret_all.pushKV("total_weight", total_weight);
    ret_all.pushKV("totalfee", totalfee);
    ret_all.pushKV("txs", block.vtx.size());
    ret_all.pushKV("utxo_increase", outputs - inputs);
    ret_all.pushKV("utxo_size_inc", utxo_size_inc);
    ret_all.pushKV("utxo_increase_actual", utxos - inputs);
    ret_all.pushKV("utxo_size_inc_actual", utxo_size_inc_actual);

    if (do_all) {
        return ret_all;
    }

    UniValue ret(UniValue::VOBJ);
    for (const std::string& stat : stats) {
        const UniValue& value = ret_all[stat];
        if (value.isNull()) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Invalid selected statistic '%s'", stat));
        }
        ret.pushKV(stat, value);
    }
    return ret;
},
    };
}

namespace {
//! Search for a given set of pubkey scripts
bool FindScriptPubKey(std::atomic<int>& scan_progress, const std::atomic<bool>& should_abort, int64_t& count, CCoinsViewCursor* cursor, const std::set<CScript>& needles, std::map<COutPoint, Coin>& out_results, std::function<void()>& interruption_point)
{
    scan_progress = 0;
    count = 0;
    while (cursor->Valid()) {
        COutPoint key;
        Coin coin;
        if (!cursor->GetKey(key) || !cursor->GetValue(coin)) return false;
        if (++count % 8192 == 0) {
            interruption_point();
            if (should_abort) {
                // allow to abort the scan via the abort reference
                return false;
            }
        }
        if (count % 256 == 0) {
            // update progress reference every 256 item
            uint32_t high = 0x100 * *UCharCast(key.hash.begin()) + *(UCharCast(key.hash.begin()) + 1);
            scan_progress = (int)(high * 100.0 / 65536.0 + 0.5);
        }
        if (needles.contains(coin.out.scriptPubKey)) {
            out_results.emplace(key, coin);
        }
        cursor->Next();
    }
    scan_progress = 100;
    return true;
}
} // namespace

/** RAII object to prevent concurrency issue when scanning the txout set */
static std::atomic<int> g_scan_progress;
static std::atomic<bool> g_scan_in_progress;
static std::atomic<bool> g_should_abort_scan;
class CoinsViewScanReserver
{
private:
    bool m_could_reserve{false};
public:
    explicit CoinsViewScanReserver() = default;

    bool reserve() {
        CHECK_NONFATAL(!m_could_reserve);
        if (g_scan_in_progress.exchange(true)) {
            return false;
        }
        CHECK_NONFATAL(g_scan_progress == 0);
        m_could_reserve = true;
        return true;
    }

    ~CoinsViewScanReserver() {
        if (m_could_reserve) {
            g_scan_in_progress = false;
            g_scan_progress = 0;
        }
    }
};

static const auto scan_action_arg_desc = RPCArg{
    "action", RPCArg::Type::STR, RPCArg::Optional::NO, "The action to execute\n"
        "\"start\" for starting a scan\n"
        "\"abort\" for aborting the current scan (returns true when abort was successful)\n"
        "\"status\" for progress report (in %) of the current scan"
};

static const auto output_descriptor_obj = RPCArg{
    "", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "An object with output descriptor and metadata",
    {
        {"desc", RPCArg::Type::STR, RPCArg::Optional::NO, "An output descriptor"},
        {"range", RPCArg::Type::RANGE, RPCArg::Default{1000}, "The range of HD chain indexes to explore (either end or [begin,end])"},
    }
};

static const auto scan_objects_arg_desc = RPCArg{
    "scanobjects", RPCArg::Type::ARR, RPCArg::Optional::OMITTED, "Array of scan objects. Required for \"start\" action\n"
        "Every scan object is either a string descriptor or an object:",
    {
        {"descriptor", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "An output descriptor"},
        output_descriptor_obj,
    },
    RPCArgOptions{.oneline_description="[scanobjects,...]"},
};

static const auto scan_result_abort = RPCResult{
    "when action=='abort'", RPCResult::Type::BOOL, "success",
    "True if scan will be aborted (not necessarily before this RPC returns), or false if there is no scan to abort"
};
static const auto scan_result_status_none = RPCResult{
    "when action=='status' and no scan is in progress - possibly already completed", RPCResult::Type::NONE, "", ""
};
static const auto scan_result_status_some = RPCResult{
    "when action=='status' and a scan is currently in progress", RPCResult::Type::OBJ, "", "",
    {{RPCResult::Type::NUM, "progress", "Approximate percent complete"},}
};


static RPCHelpMan scantxoutset()
{
    // raw() descriptor corresponding to mainnet address 12cbQLTFMXRnSzktFkuoG3eHoMeFtpTu3S
    const std::string EXAMPLE_DESCRIPTOR_RAW = "raw(76a91411b366edfc0a8b66feebae5c2e25a7b6a5d1cf3188ac)#fm24fxxy";

    return RPCHelpMan{
        "scantxoutset",
        "Scans the unspent transaction output set for entries that match certain output descriptors.\n"
        "Examples of output descriptors are:\n"
        "    addr(<address>)                      Outputs whose output script corresponds to the specified address (does not include P2PK)\n"
        "    raw(<hex script>)                    Outputs whose output script equals the specified hex-encoded bytes\n"
        "    combo(<pubkey>)                      P2PK, P2PKH, P2WPKH, and P2SH-P2WPKH outputs for the given pubkey\n"
        "    pkh(<pubkey>)                        P2PKH outputs for the given pubkey\n"
        "    sh(multi(<n>,<pubkey>,<pubkey>,...)) P2SH-multisig outputs for the given threshold and pubkeys\n"
        "    tr(<pubkey>)                         P2TR\n"
        "    tr(<pubkey>,{pk(<pubkey>)})          P2TR with single fallback pubkey in tapscript\n"
        "    rawtr(<pubkey>)                      P2TR with the specified key as output key rather than inner\n"
        "    wsh(and_v(v:pk(<pubkey>),after(2)))  P2WSH miniscript with mandatory pubkey and a timelock\n"
        "\nIn the above, <pubkey> either refers to a fixed public key in hexadecimal notation, or to an xpub/xprv optionally followed by one\n"
        "or more path elements separated by \"/\", and optionally ending in \"/*\" (unhardened), or \"/*'\" or \"/*h\" (hardened) to specify all\n"
        "unhardened or hardened child keys.\n"
        "In the latter case, a range needs to be specified by below if different from 1000.\n"
        "For more information on output descriptors, see the documentation in the doc/descriptors.md file.\n",
        {
            scan_action_arg_desc,
            scan_objects_arg_desc,
        },
        {
            RPCResult{"when action=='start'; only returns after scan completes", RPCResult::Type::OBJ, "", "", {
                {RPCResult::Type::BOOL, "success", "Whether the scan was completed"},
                {RPCResult::Type::NUM, "txouts", "The number of unspent transaction outputs scanned"},
                {RPCResult::Type::NUM, "height", "The block height at which the scan was done"},
                {RPCResult::Type::STR_HEX, "bestblock", "The hash of the block at the tip of the chain"},
                {RPCResult::Type::ARR, "unspents", "",
                {
                    {RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::STR_HEX, "txid", "The transaction id"},
                        {RPCResult::Type::NUM, "vout", "The vout value"},
                        {RPCResult::Type::STR_HEX, "scriptPubKey", "The output script"},
                        {RPCResult::Type::STR, "desc", "A specialized descriptor for the matched output script"},
                        {RPCResult::Type::STR_AMOUNT, "amount", "The total amount in " + CURRENCY_UNIT + " of the unspent output"},
                        {RPCResult::Type::BOOL, "coinbase", "Whether this is a coinbase output"},
                        {RPCResult::Type::NUM, "height", "Height of the unspent transaction output"},
                        {RPCResult::Type::STR_HEX, "blockhash", "Blockhash of the unspent transaction output"},
                        {RPCResult::Type::NUM, "confirmations", "Number of confirmations of the unspent transaction output when the scan was done"},
                    }},
                }},
                {RPCResult::Type::STR_AMOUNT, "total_amount", "The total amount of all found unspent outputs in " + CURRENCY_UNIT},
            }},
            scan_result_abort,
            scan_result_status_some,
            scan_result_status_none,
        },
        RPCExamples{
            HelpExampleCli("scantxoutset", "start \'[\"" + EXAMPLE_DESCRIPTOR_RAW + "\"]\'") +
            HelpExampleCli("scantxoutset", "status") +
            HelpExampleCli("scantxoutset", "abort") +
            HelpExampleRpc("scantxoutset", "\"start\", [\"" + EXAMPLE_DESCRIPTOR_RAW + "\"]") +
            HelpExampleRpc("scantxoutset", "\"status\"") +
            HelpExampleRpc("scantxoutset", "\"abort\"")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    UniValue result(UniValue::VOBJ);
    const auto action{self.Arg<std::string_view>("action")};
    if (action == "status") {
        CoinsViewScanReserver reserver;
        if (reserver.reserve()) {
            // no scan in progress
            return UniValue::VNULL;
        }
        result.pushKV("progress", g_scan_progress.load());
        return result;
    } else if (action == "abort") {
        CoinsViewScanReserver reserver;
        if (reserver.reserve()) {
            // reserve was possible which means no scan was running
            return false;
        }
        // set the abort flag
        g_should_abort_scan = true;
        return true;
    } else if (action == "start") {
        CoinsViewScanReserver reserver;
        if (!reserver.reserve()) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Scan already in progress, use action \"abort\" or \"status\"");
        }

        if (request.params.size() < 2) {
            throw JSONRPCError(RPC_MISC_ERROR, "scanobjects argument is required for the start action");
        }

        std::set<CScript> needles;
        std::map<CScript, std::string> descriptors;
        CAmount total_in = 0;

        // loop through the scan objects
        for (const UniValue& scanobject : request.params[1].get_array().getValues()) {
            FlatSigningProvider provider;
            auto scripts = EvalDescriptorStringOrObject(scanobject, provider);
            for (CScript& script : scripts) {
                std::string inferred = InferDescriptor(script, provider)->ToString();
                needles.emplace(script);
                descriptors.emplace(std::move(script), std::move(inferred));
            }
        }

        // Scan the unspent transaction output set for inputs
        UniValue unspents(UniValue::VARR);
        std::vector<CTxOut> input_txos;
        std::map<COutPoint, Coin> coins;
        g_should_abort_scan = false;
        int64_t count = 0;
        std::unique_ptr<CCoinsViewCursor> pcursor;
        const CBlockIndex* tip;
        NodeContext& node = EnsureAnyNodeContext(request.context);
        {
            ChainstateManager& chainman = EnsureChainman(node);
            LOCK(cs_main);
            Chainstate& active_chainstate = chainman.ActiveChainstate();
            active_chainstate.ForceFlushStateToDisk(/*wipe_cache=*/false);
            pcursor = CHECK_NONFATAL(active_chainstate.CoinsDB().Cursor());
            tip = CHECK_NONFATAL(active_chainstate.m_chain.Tip());
        }
        bool res = FindScriptPubKey(g_scan_progress, g_should_abort_scan, count, pcursor.get(), needles, coins, node.rpc_interruption_point);
        result.pushKV("success", res);
        result.pushKV("txouts", count);
        result.pushKV("height", tip->nHeight);
        result.pushKV("bestblock", tip->GetBlockHash().GetHex());

        for (const auto& it : coins) {
            const COutPoint& outpoint = it.first;
            const Coin& coin = it.second;
            const CTxOut& txo = coin.out;
            const CBlockIndex& coinb_block{*CHECK_NONFATAL(tip->GetAncestor(coin.nHeight))};
            input_txos.push_back(txo);
            total_in += txo.nValue;

            UniValue unspent(UniValue::VOBJ);
            unspent.pushKV("txid", outpoint.hash.GetHex());
            unspent.pushKV("vout", outpoint.n);
            unspent.pushKV("scriptPubKey", HexStr(txo.scriptPubKey));
            unspent.pushKV("desc", descriptors[txo.scriptPubKey]);
            unspent.pushKV("amount", ValueFromAmount(txo.nValue));
            unspent.pushKV("coinbase", coin.IsCoinBase());
            unspent.pushKV("height", coin.nHeight);
            unspent.pushKV("blockhash", coinb_block.GetBlockHash().GetHex());
            unspent.pushKV("confirmations", tip->nHeight - coin.nHeight + 1);

            unspents.push_back(std::move(unspent));
        }
        result.pushKV("unspents", std::move(unspents));
        result.pushKV("total_amount", ValueFromAmount(total_in));
    } else {
        throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Invalid action '%s'", action));
    }
    return result;
},
    };
}

/** RAII object to prevent concurrency issue when scanning blockfilters */
static std::atomic<int> g_scanfilter_progress;
static std::atomic<int> g_scanfilter_progress_height;
static std::atomic<bool> g_scanfilter_in_progress;
static std::atomic<bool> g_scanfilter_should_abort_scan;
class BlockFiltersScanReserver
{
private:
    bool m_could_reserve{false};
public:
    explicit BlockFiltersScanReserver() = default;

    bool reserve() {
        CHECK_NONFATAL(!m_could_reserve);
        if (g_scanfilter_in_progress.exchange(true)) {
            return false;
        }
        m_could_reserve = true;
        return true;
    }

    ~BlockFiltersScanReserver() {
        if (m_could_reserve) {
            g_scanfilter_in_progress = false;
        }
    }
};

static bool CheckBlockFilterMatches(BlockManager& blockman, const CBlockIndex& blockindex, const GCSFilter::ElementSet& needles)
{
    const CBlock block{GetBlockChecked(blockman, blockindex)};
    const CBlockUndo block_undo{GetUndoChecked(blockman, blockindex)};

    // Check if any of the outputs match the scriptPubKey
    for (const auto& tx : block.vtx) {
        if (std::any_of(tx->vout.cbegin(), tx->vout.cend(), [&](const auto& txout) {
                return needles.contains(std::vector<unsigned char>(txout.scriptPubKey.begin(), txout.scriptPubKey.end()));
            })) {
            return true;
        }
    }
    // Check if any of the inputs match the scriptPubKey
    for (const auto& txundo : block_undo.vtxundo) {
        if (std::any_of(txundo.vprevout.cbegin(), txundo.vprevout.cend(), [&](const auto& coin) {
                return needles.contains(std::vector<unsigned char>(coin.out.scriptPubKey.begin(), coin.out.scriptPubKey.end()));
            })) {
            return true;
        }
    }

    return false;
}

static RPCHelpMan scanblocks()
{
    return RPCHelpMan{
        "scanblocks",
        "Return relevant blockhashes for given descriptors (requires blockfilterindex).\n"
        "This call may take several minutes. Make sure to use no RPC timeout (b3coin-cli -rpcclienttimeout=0)",
        {
            scan_action_arg_desc,
            scan_objects_arg_desc,
            RPCArg{"start_height", RPCArg::Type::NUM, RPCArg::Default{0}, "Height to start to scan from"},
            RPCArg{"stop_height", RPCArg::Type::NUM, RPCArg::DefaultHint{"chain tip"}, "Height to stop to scan"},
            RPCArg{"filtertype", RPCArg::Type::STR, RPCArg::Default{BlockFilterTypeName(BlockFilterType::BASIC)}, "The type name of the filter"},
            RPCArg{"options", RPCArg::Type::OBJ_NAMED_PARAMS, RPCArg::Optional::OMITTED, "",
                {
                    {"filter_false_positives", RPCArg::Type::BOOL, RPCArg::Default{false}, "Filter false positives (slower and may fail on pruned nodes). Otherwise they may occur at a rate of 1/M"},
                },
                RPCArgOptions{.oneline_description="options"}},
        },
        {
            scan_result_status_none,
            RPCResult{"When action=='start'; only returns after scan completes", RPCResult::Type::OBJ, "", "", {
                {RPCResult::Type::NUM, "from_height", "The height we started the scan from"},
                {RPCResult::Type::NUM, "to_height", "The height we ended the scan at"},
                {RPCResult::Type::ARR, "relevant_blocks", "Blocks that may have matched a scanobject.", {
                    {RPCResult::Type::STR_HEX, "blockhash", "A relevant blockhash"},
                }},
                {RPCResult::Type::BOOL, "completed", "true if the scan process was not aborted"}
            }},
            RPCResult{"when action=='status' and a scan is currently in progress", RPCResult::Type::OBJ, "", "", {
                    {RPCResult::Type::NUM, "progress", "Approximate percent complete"},
                    {RPCResult::Type::NUM, "current_height", "Height of the block currently being scanned"},
                },
            },
            scan_result_abort,
        },
        RPCExamples{
            HelpExampleCli("scanblocks", "start '[\"addr(bcrt1q4u4nsgk6ug0sqz7r3rj9tykjxrsl0yy4d0wwte)\"]' 300000") +
            HelpExampleCli("scanblocks", "start '[\"addr(bcrt1q4u4nsgk6ug0sqz7r3rj9tykjxrsl0yy4d0wwte)\"]' 100 150 basic") +
            HelpExampleCli("scanblocks", "status") +
            HelpExampleRpc("scanblocks", "\"start\", [\"addr(bcrt1q4u4nsgk6ug0sqz7r3rj9tykjxrsl0yy4d0wwte)\"], 300000") +
            HelpExampleRpc("scanblocks", "\"start\", [\"addr(bcrt1q4u4nsgk6ug0sqz7r3rj9tykjxrsl0yy4d0wwte)\"], 100, 150, \"basic\"") +
            HelpExampleRpc("scanblocks", "\"status\"")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    UniValue ret(UniValue::VOBJ);
    auto action{self.Arg<std::string_view>("action")};
    if (action == "status") {
        BlockFiltersScanReserver reserver;
        if (reserver.reserve()) {
            // no scan in progress
            return NullUniValue;
        }
        ret.pushKV("progress", g_scanfilter_progress.load());
        ret.pushKV("current_height", g_scanfilter_progress_height.load());
        return ret;
    } else if (action == "abort") {
        BlockFiltersScanReserver reserver;
        if (reserver.reserve()) {
            // reserve was possible which means no scan was running
            return false;
        }
        // set the abort flag
        g_scanfilter_should_abort_scan = true;
        return true;
    } else if (action == "start") {
        BlockFiltersScanReserver reserver;
        if (!reserver.reserve()) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, "Scan already in progress, use action \"abort\" or \"status\"");
        }
        auto filtertype_name{self.Arg<std::string_view>("filtertype")};

        BlockFilterType filtertype;
        if (!BlockFilterTypeByName(filtertype_name, filtertype)) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Unknown filtertype");
        }

        UniValue options{request.params[5].isNull() ? UniValue::VOBJ : request.params[5]};
        bool filter_false_positives{options.exists("filter_false_positives") ? options["filter_false_positives"].get_bool() : false};

        BlockFilterIndex* index = GetBlockFilterIndex(filtertype);
        if (!index) {
            throw JSONRPCError(RPC_MISC_ERROR, tfm::format("Index is not enabled for filtertype %s", filtertype_name));
        }

        NodeContext& node = EnsureAnyNodeContext(request.context);
        ChainstateManager& chainman = EnsureChainman(node);

        // set the start-height
        const CBlockIndex* start_index = nullptr;
        const CBlockIndex* stop_block = nullptr;
        {
            LOCK(cs_main);
            CChain& active_chain = chainman.ActiveChain();
            start_index = active_chain.Genesis();
            stop_block = active_chain.Tip(); // If no stop block is provided, stop at the chain tip.
            if (!request.params[2].isNull()) {
                start_index = active_chain[request.params[2].getInt<int>()];
                if (!start_index) {
                    throw JSONRPCError(RPC_MISC_ERROR, "Invalid start_height");
                }
            }
            if (!request.params[3].isNull()) {
                stop_block = active_chain[request.params[3].getInt<int>()];
                if (!stop_block || stop_block->nHeight < start_index->nHeight) {
                    throw JSONRPCError(RPC_MISC_ERROR, "Invalid stop_height");
                }
            }
        }
        CHECK_NONFATAL(start_index);
        CHECK_NONFATAL(stop_block);

        // loop through the scan objects, add scripts to the needle_set
        GCSFilter::ElementSet needle_set;
        for (const UniValue& scanobject : request.params[1].get_array().getValues()) {
            FlatSigningProvider provider;
            std::vector<CScript> scripts = EvalDescriptorStringOrObject(scanobject, provider);
            for (const CScript& script : scripts) {
                needle_set.emplace(script.begin(), script.end());
            }
        }
        UniValue blocks(UniValue::VARR);
        const int amount_per_chunk = 10000;
        std::vector<BlockFilter> filters;
        int start_block_height = start_index->nHeight; // for progress reporting
        const int total_blocks_to_process = stop_block->nHeight - start_block_height;

        g_scanfilter_should_abort_scan = false;
        g_scanfilter_progress = 0;
        g_scanfilter_progress_height = start_block_height;
        bool completed = true;

        const CBlockIndex* end_range = nullptr;
        do {
            node.rpc_interruption_point(); // allow a clean shutdown
            if (g_scanfilter_should_abort_scan) {
                completed = false;
                break;
            }

            // split the lookup range in chunks if we are deeper than 'amount_per_chunk' blocks from the stopping block
            int start_block = !end_range ? start_index->nHeight : start_index->nHeight + 1; // to not include the previous round 'end_range' block
            end_range = (start_block + amount_per_chunk < stop_block->nHeight) ?
                    WITH_LOCK(::cs_main, return chainman.ActiveChain()[start_block + amount_per_chunk]) :
                    stop_block;

            if (index->LookupFilterRange(start_block, end_range, filters)) {
                for (const BlockFilter& filter : filters) {
                    // compare the elements-set with each filter
                    if (filter.GetFilter().MatchAny(needle_set)) {
                        if (filter_false_positives) {
                            // Double check the filter matches by scanning the block
                            const CBlockIndex& blockindex = *CHECK_NONFATAL(WITH_LOCK(cs_main, return chainman.m_blockman.LookupBlockIndex(filter.GetBlockHash())));

                            if (!CheckBlockFilterMatches(chainman.m_blockman, blockindex, needle_set)) {
                                continue;
                            }
                        }

                        blocks.push_back(filter.GetBlockHash().GetHex());
                    }
                }
            }
            start_index = end_range;

            // update progress
            int blocks_processed = end_range->nHeight - start_block_height;
            if (total_blocks_to_process > 0) { // avoid division by zero
                g_scanfilter_progress = (int)(100.0 / total_blocks_to_process * blocks_processed);
            } else {
                g_scanfilter_progress = 100;
            }
            g_scanfilter_progress_height = end_range->nHeight;

        // Finish if we reached the stop block
        } while (start_index != stop_block);

        ret.pushKV("from_height", start_block_height);
        ret.pushKV("to_height", start_index->nHeight); // start_index is always the last scanned block here
        ret.pushKV("relevant_blocks", std::move(blocks));
        ret.pushKV("completed", completed);
    } else {
        throw JSONRPCError(RPC_INVALID_PARAMETER, tfm::format("Invalid action '%s'", action));
    }
    return ret;
},
    };
}

static RPCHelpMan getdescriptoractivity()
{
    return RPCHelpMan{
        "getdescriptoractivity",
        "Get spend and receive activity associated with a set of descriptors for a set of blocks. "
        "This command pairs well with the `relevant_blocks` output of `scanblocks()`.\n"
        "This call may take several minutes. If you encounter timeouts, try specifying no RPC timeout (b3coin-cli -rpcclienttimeout=0)",
        {
            RPCArg{"blockhashes", RPCArg::Type::ARR, RPCArg::Optional::NO, "The list of blockhashes to examine for activity. Order doesn't matter. Must be along main chain or an error is thrown.\n", {
                {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "A valid blockhash"},
            }},
            RPCArg{"scanobjects", RPCArg::Type::ARR, RPCArg::Optional::NO, "The list of descriptors (scan objects) to examine for activity. Every scan object is either a string descriptor or an object:",
                {
                    {"descriptor", RPCArg::Type::STR, RPCArg::Optional::OMITTED, "An output descriptor"},
                    output_descriptor_obj,
                },
                RPCArgOptions{.oneline_description="[scanobjects,...]"},
            },
            {"include_mempool", RPCArg::Type::BOOL, RPCArg::Default{true}, "Whether to include unconfirmed activity"},
        },
        RPCResult{
            RPCResult::Type::OBJ, "", "", {
                {RPCResult::Type::ARR, "activity", "events", {
                    {RPCResult::Type::OBJ, "", "", {
                        {RPCResult::Type::STR, "type", "always 'spend'"},
                        {RPCResult::Type::STR_AMOUNT, "amount", "The total amount in " + CURRENCY_UNIT + " of the spent output"},
                        {RPCResult::Type::STR_HEX, "blockhash", /*optional=*/true, "The blockhash this spend appears in (omitted if unconfirmed)"},
                        {RPCResult::Type::NUM, "height", /*optional=*/true, "Height of the spend (omitted if unconfirmed)"},
                        {RPCResult::Type::STR_HEX, "spend_txid", "The txid of the spending transaction"},
                        {RPCResult::Type::NUM, "spend_vin", "The input index of the spend"},
                        {RPCResult::Type::STR_HEX, "prevout_txid", "The txid of the prevout"},
                        {RPCResult::Type::NUM, "prevout_vout", "The vout of the prevout"},
                        {RPCResult::Type::OBJ, "prevout_spk", "", ScriptPubKeyDoc()},
                    }},
                    {RPCResult::Type::OBJ, "", "", {
                        {RPCResult::Type::STR, "type", "always 'receive'"},
                        {RPCResult::Type::STR_AMOUNT, "amount", "The total amount in " + CURRENCY_UNIT + " of the new output"},
                        {RPCResult::Type::STR_HEX, "blockhash", /*optional=*/true, "The block that this receive is in (omitted if unconfirmed)"},
                        {RPCResult::Type::NUM, "height", /*optional=*/true, "The height of the receive (omitted if unconfirmed)"},
                        {RPCResult::Type::STR_HEX, "txid", "The txid of the receiving transaction"},
                        {RPCResult::Type::NUM, "vout", "The vout of the receiving output"},
                        {RPCResult::Type::OBJ, "output_spk", "", ScriptPubKeyDoc()},
                    }},
                    // TODO is the skip_type_check avoidable with a heterogeneous ARR?
                }, /*skip_type_check=*/true},
            },
        },
        RPCExamples{
            HelpExampleCli("getdescriptoractivity", "'[\"000000000000000000001347062c12fded7c528943c8ce133987e2e2f5a840ee\"]' '[\"addr(bc1qzl6nsgqzu89a66l50cvwapnkw5shh23zarqkw9)\"]'")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    UniValue ret(UniValue::VOBJ);
    UniValue activity(UniValue::VARR);
    NodeContext& node = EnsureAnyNodeContext(request.context);
    ChainstateManager& chainman = EnsureChainman(node);

    struct CompareByHeightAscending {
        bool operator()(const CBlockIndex* a, const CBlockIndex* b) const {
            return a->nHeight < b->nHeight;
        }
    };

    std::set<const CBlockIndex*, CompareByHeightAscending> blockindexes_sorted;

    {
        // Validate all given blockhashes, and ensure blocks are along a single chain.
        LOCK(::cs_main);
        for (const UniValue& blockhash : request.params[0].get_array().getValues()) {
            uint256 bhash = ParseHashV(blockhash, "blockhash");
            CBlockIndex* pindex = chainman.m_blockman.LookupBlockIndex(bhash);
            if (!pindex) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
            }
            if (!chainman.ActiveChain().Contains(pindex)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Block is not in main chain");
            }
            blockindexes_sorted.insert(pindex);
        }
    }

    std::set<CScript> scripts_to_watch;

    // Determine scripts to watch.
    for (const UniValue& scanobject : request.params[1].get_array().getValues()) {
        FlatSigningProvider provider;
        std::vector<CScript> scripts = EvalDescriptorStringOrObject(scanobject, provider);

        for (const CScript& script : scripts) {
            scripts_to_watch.insert(script);
        }
    }

    const auto AddSpend = [&](
            const CScript& spk,
            const CAmount val,
            const CTransactionRef& tx,
            int vin,
            const CTxIn& txin,
            const CBlockIndex* index
            ) {
        UniValue event(UniValue::VOBJ);
        UniValue spkUv(UniValue::VOBJ);
        ScriptToUniv(spk, /*out=*/spkUv, /*include_hex=*/true, /*include_address=*/true);

        event.pushKV("type", "spend");
        event.pushKV("amount", ValueFromAmount(val));
        if (index) {
            event.pushKV("blockhash", index->GetBlockHash().ToString());
            event.pushKV("height", index->nHeight);
        }
        event.pushKV("spend_txid", tx->GetHash().ToString());
        event.pushKV("spend_vin", vin);
        event.pushKV("prevout_txid", txin.prevout.hash.ToString());
        event.pushKV("prevout_vout", txin.prevout.n);
        event.pushKV("prevout_spk", spkUv);

        return event;
    };

    const auto AddReceive = [&](const CTxOut& txout, const CBlockIndex* index, int vout, const CTransactionRef& tx) {
        UniValue event(UniValue::VOBJ);
        UniValue spkUv(UniValue::VOBJ);
        ScriptToUniv(txout.scriptPubKey, /*out=*/spkUv, /*include_hex=*/true, /*include_address=*/true);

        event.pushKV("type", "receive");
        event.pushKV("amount", ValueFromAmount(txout.nValue));
        if (index) {
            event.pushKV("blockhash", index->GetBlockHash().ToString());
            event.pushKV("height", index->nHeight);
        }
        event.pushKV("txid", tx->GetHash().ToString());
        event.pushKV("vout", vout);
        event.pushKV("output_spk", spkUv);

        return event;
    };

    BlockManager* blockman;
    Chainstate& active_chainstate = chainman.ActiveChainstate();
    {
        LOCK(::cs_main);
        blockman = CHECK_NONFATAL(&active_chainstate.m_blockman);
    }

    for (const CBlockIndex* blockindex : blockindexes_sorted) {
        const CBlock block{GetBlockChecked(chainman.m_blockman, *blockindex)};
        const CBlockUndo block_undo{GetUndoChecked(*blockman, *blockindex)};

        for (size_t i = 0; i < block.vtx.size(); ++i) {
            const auto& tx = block.vtx.at(i);

            if (!tx->IsCoinBase()) {
                // skip coinbase; spends can't happen there.
                const auto& txundo = block_undo.vtxundo.at(i - 1);

                for (size_t vin_idx = 0; vin_idx < tx->vin.size(); ++vin_idx) {
                    const auto& coin = txundo.vprevout.at(vin_idx);
                    const auto& txin = tx->vin.at(vin_idx);
                    if (scripts_to_watch.contains(coin.out.scriptPubKey)) {
                        activity.push_back(AddSpend(
                                    coin.out.scriptPubKey, coin.out.nValue, tx, vin_idx, txin, blockindex));
                    }
                }
            }

            for (size_t vout_idx = 0; vout_idx < tx->vout.size(); ++vout_idx) {
                const auto& vout = tx->vout.at(vout_idx);
                if (scripts_to_watch.contains(vout.scriptPubKey)) {
                    activity.push_back(AddReceive(vout, blockindex, vout_idx, tx));
                }
            }
        }
    }

    bool search_mempool = true;
    if (!request.params[2].isNull()) {
        search_mempool = request.params[2].get_bool();
    }

    if (search_mempool) {
        const CTxMemPool& mempool = EnsureMemPool(node);
        LOCK(::cs_main);
        LOCK(mempool.cs);
        const CCoinsViewCache& coins_view = &active_chainstate.CoinsTip();

        for (const CTxMemPoolEntry& e : mempool.entryAll()) {
            const auto& tx = e.GetSharedTx();

            for (size_t vin_idx = 0; vin_idx < tx->vin.size(); ++vin_idx) {
                CScript scriptPubKey;
                CAmount value;
                const auto& txin = tx->vin.at(vin_idx);
                std::optional<Coin> coin = coins_view.GetCoin(txin.prevout);

                // Check if the previous output is in the chain
                if (!coin) {
                    // If not found in the chain, check the mempool. Likely, this is a
                    // child transaction of another transaction in the mempool.
                    CTransactionRef prev_tx = CHECK_NONFATAL(mempool.get(txin.prevout.hash));

                    if (txin.prevout.n >= prev_tx->vout.size()) {
                        throw std::runtime_error("Invalid output index");
                    }
                    const CTxOut& out = prev_tx->vout[txin.prevout.n];
                    scriptPubKey = out.scriptPubKey;
                    value = out.nValue;
                } else {
                    // Coin found in the chain
                    const CTxOut& out = coin->out;
                    scriptPubKey = out.scriptPubKey;
                    value = out.nValue;
                }

                if (scripts_to_watch.contains(scriptPubKey)) {
                    UniValue event(UniValue::VOBJ);
                    activity.push_back(AddSpend(
                                scriptPubKey, value, tx, vin_idx, txin, nullptr));
                }
            }

            for (size_t vout_idx = 0; vout_idx < tx->vout.size(); ++vout_idx) {
                const auto& vout = tx->vout.at(vout_idx);
                if (scripts_to_watch.contains(vout.scriptPubKey)) {
                    activity.push_back(AddReceive(vout, nullptr, vout_idx, tx));
                }
            }
        }
    }

    ret.pushKV("activity", activity);
    return ret;
},
    };
}

static RPCHelpMan getblockfilter()
{
    return RPCHelpMan{
        "getblockfilter",
        "Retrieve a BIP 157 content filter for a particular block.\n",
                {
                    {"blockhash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The hash of the block"},
                    {"filtertype", RPCArg::Type::STR, RPCArg::Default{BlockFilterTypeName(BlockFilterType::BASIC)}, "The type name of the filter"},
                },
                RPCResult{
                    RPCResult::Type::OBJ, "", "",
                    {
                        {RPCResult::Type::STR_HEX, "filter", "the hex-encoded filter data"},
                        {RPCResult::Type::STR_HEX, "header", "the hex-encoded filter header"},
                    }},
                RPCExamples{
                    HelpExampleCli("getblockfilter", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\" \"basic\"") +
                    HelpExampleRpc("getblockfilter", "\"00000000c937983704a73af28acdec37b049d214adbda81d7e2a3dd146f6ed09\", \"basic\"")
                },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    uint256 block_hash = ParseHashV(request.params[0], "blockhash");
    auto filtertype_name{self.Arg<std::string_view>("filtertype")};

    BlockFilterType filtertype;
    if (!BlockFilterTypeByName(filtertype_name, filtertype)) {
        throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Unknown filtertype");
    }

    BlockFilterIndex* index = GetBlockFilterIndex(filtertype);
    if (!index) {
        throw JSONRPCError(RPC_MISC_ERROR, tfm::format("Index is not enabled for filtertype %s", filtertype_name));
    }

    const CBlockIndex* block_index;
    bool block_was_connected;
    {
        ChainstateManager& chainman = EnsureAnyChainman(request.context);
        LOCK(cs_main);
        block_index = chainman.m_blockman.LookupBlockIndex(block_hash);
        if (!block_index) {
            throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Block not found");
        }
        block_was_connected = block_index->IsValid(BLOCK_VALID_SCRIPTS);
    }

    bool index_ready = index->BlockUntilSyncedToCurrentChain();

    BlockFilter filter;
    uint256 filter_header;
    if (!index->LookupFilter(block_index, filter) ||
        !index->LookupFilterHeader(block_index, filter_header)) {
        int err_code;
        std::string errmsg = "Filter not found.";

        if (!block_was_connected) {
            err_code = RPC_INVALID_ADDRESS_OR_KEY;
            errmsg += " Block was not connected to active chain.";
        } else if (!index_ready) {
            err_code = RPC_MISC_ERROR;
            errmsg += " Block filters are still in the process of being indexed.";
        } else {
            err_code = RPC_INTERNAL_ERROR;
            errmsg += " This error is unexpected and indicates index corruption.";
        }

        throw JSONRPCError(err_code, errmsg);
    }

    UniValue ret(UniValue::VOBJ);
    ret.pushKV("filter", HexStr(filter.GetEncodedFilter()));
    ret.pushKV("header", filter_header.GetHex());
    return ret;
},
    };
}

/**
 * RAII class that disables the network in its constructor and enables it in its
 * destructor.
 */
class NetworkDisable
{
    CConnman& m_connman;
public:
    NetworkDisable(CConnman& connman) : m_connman(connman) {
        m_connman.SetNetworkActive(false);
        if (m_connman.GetNetworkActive()) {
            throw JSONRPCError(RPC_MISC_ERROR, "Network activity could not be suspended.");
        }
    };
    ~NetworkDisable() {
        m_connman.SetNetworkActive(true);
    };
};

/**
 * RAII class that temporarily rolls back the local chain in it's constructor
 * and rolls it forward again in it's destructor.
 */
class TemporaryRollback
{
    ChainstateManager& m_chainman;
    const CBlockIndex& m_invalidate_index;
public:
    TemporaryRollback(ChainstateManager& chainman, const CBlockIndex& index) : m_chainman(chainman), m_invalidate_index(index) {
        InvalidateBlock(m_chainman, m_invalidate_index.GetBlockHash());
    };
    ~TemporaryRollback() {
        ReconsiderBlock(m_chainman, m_invalidate_index.GetBlockHash());
    };
};

/**
 * Serialize the UTXO set to a file for loading elsewhere.
 *
 * @see SnapshotMetadata
 */
static RPCHelpMan dumptxoutset()
{
    return RPCHelpMan{
        "dumptxoutset",
        "Write the serialized UTXO set to a file. This can be used in loadtxoutset afterwards if this snapshot height is supported in the chainparams as well.\n\n"
        "Unless the \"latest\" type is requested, the node will roll back to the requested height and network activity will be suspended during this process. "
        "Because of this it is discouraged to interact with the node in any other way during the execution of this call to avoid inconsistent results and race conditions, particularly RPCs that interact with blockstorage.\n\n"
        "This call may take several minutes. Make sure to use no RPC timeout (b3coin-cli -rpcclienttimeout=0)",
        {
            {"path", RPCArg::Type::STR, RPCArg::Optional::NO, "Path to the output file. If relative, will be prefixed by datadir."},
            {"type", RPCArg::Type::STR, RPCArg::Default(""), "The type of snapshot to create. Can be \"latest\" to create a snapshot of the current UTXO set or \"rollback\" to temporarily roll back the state of the node to a historical block before creating the snapshot of a historical UTXO set. This parameter can be omitted if a separate \"rollback\" named parameter is specified indicating the height or hash of a specific historical block. If \"rollback\" is specified and separate \"rollback\" named parameter is not specified, this will roll back to the latest valid snapshot block that can currently be loaded with loadtxoutset."},
            {"options", RPCArg::Type::OBJ_NAMED_PARAMS, RPCArg::Optional::OMITTED, "",
                {
                    {"rollback", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
                        "Height or hash of the block to roll back to before creating the snapshot. Note: The further this number is from the tip, the longer this process will take. Consider setting a higher -rpcclienttimeout value in this case.",
                    RPCArgOptions{.skip_type_check = true, .type_str = {"", "string or numeric"}}},
                },
            },
        },
        RPCResult{
            RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::NUM, "coins_written", "the number of coins written in the snapshot"},
                    {RPCResult::Type::STR_HEX, "base_hash", "the hash of the base of the snapshot"},
                    {RPCResult::Type::NUM, "base_height", "the height of the base of the snapshot"},
                    {RPCResult::Type::STR, "path", "the absolute path that the snapshot was written to"},
                    {RPCResult::Type::STR_HEX, "txoutset_hash", "the hash of the UTXO set contents"},
                    {RPCResult::Type::NUM, "nchaintx", "the number of transactions in the chain up to and including the base block"},
                }
        },
        RPCExamples{
            HelpExampleCli("-rpcclienttimeout=0 dumptxoutset", "utxo.dat latest") +
            HelpExampleCli("-rpcclienttimeout=0 dumptxoutset", "utxo.dat rollback") +
            HelpExampleCli("-rpcclienttimeout=0 -named dumptxoutset", R"(utxo.dat rollback=853456)")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    NodeContext& node = EnsureAnyNodeContext(request.context);
    const CBlockIndex* tip{WITH_LOCK(::cs_main, return node.chainman->ActiveChain().Tip())};
    const CBlockIndex* target_index{nullptr};
    const auto snapshot_type{self.Arg<std::string_view>("type")};
    const UniValue options{request.params[2].isNull() ? UniValue::VOBJ : request.params[2]};
    if (options.exists("rollback")) {
        if (!snapshot_type.empty() && snapshot_type != "rollback") {
            throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Invalid snapshot type \"%s\" specified with rollback option", snapshot_type));
        }
        target_index = ParseHashOrHeight(options["rollback"], *node.chainman);
    } else if (snapshot_type == "rollback") {
        auto snapshot_heights = node.chainman->GetParams().GetAvailableSnapshotHeights();
        CHECK_NONFATAL(snapshot_heights.size() > 0);
        auto max_height = std::max_element(snapshot_heights.begin(), snapshot_heights.end());
        target_index = ParseHashOrHeight(*max_height, *node.chainman);
    } else if (snapshot_type == "latest") {
        target_index = tip;
    } else {
        throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("Invalid snapshot type \"%s\" specified. Please specify \"rollback\" or \"latest\"", snapshot_type));
    }

    const ArgsManager& args{EnsureAnyArgsman(request.context)};
    const fs::path path = fsbridge::AbsPathJoin(args.GetDataDirNet(), fs::u8path(self.Arg<std::string_view>("path")));
    // Write to a temporary path and then move into `path` on completion
    // to avoid confusion due to an interruption.
    const fs::path temppath = path + ".incomplete";

    if (fs::exists(path)) {
        throw JSONRPCError(
            RPC_INVALID_PARAMETER,
            path.utf8string() + " already exists. If you are sure this is what you want, "
            "move it out of the way first");
    }

    FILE* file{fsbridge::fopen(temppath, "wb")};
    AutoFile afile{file};
    if (afile.IsNull()) {
        throw JSONRPCError(
            RPC_INVALID_PARAMETER,
            "Couldn't open file " + temppath.utf8string() + " for writing.");
    }

    CConnman& connman = EnsureConnman(node);
    const CBlockIndex* invalidate_index{nullptr};
    std::optional<NetworkDisable> disable_network;
    std::optional<TemporaryRollback> temporary_rollback;

    // If the user wants to dump the txoutset of the current tip, we don't have
    // to roll back at all
    if (target_index != tip) {
        // If the node is running in pruned mode we ensure all necessary block
        // data is available before starting to roll back.
        if (node.chainman->m_blockman.IsPruneMode()) {
            LOCK(node.chainman->GetMutex());
            const CBlockIndex* current_tip{node.chainman->ActiveChain().Tip()};
            const CBlockIndex& first_block{node.chainman->m_blockman.GetFirstBlock(*current_tip, /*status_mask=*/BLOCK_HAVE_MASK)};
            if (first_block.nHeight > target_index->nHeight) {
                throw JSONRPCError(RPC_MISC_ERROR, "Could not roll back to requested height since necessary block data is already pruned.");
            }
        }

        // Suspend network activity for the duration of the process when we are
        // rolling back the chain to get a utxo set from a past height. We do
        // this so we don't punish peers that send us that send us data that
        // seems wrong in this temporary state. For example a normal new block
        // would be classified as a block connecting an invalid block.
        // Skip if the network is already disabled because this
        // automatically re-enables the network activity at the end of the
        // process which may not be what the user wants.
        if (connman.GetNetworkActive()) {
            disable_network.emplace(connman);
        }

        invalidate_index = WITH_LOCK(::cs_main, return node.chainman->ActiveChain().Next(target_index));
        temporary_rollback.emplace(*node.chainman, *invalidate_index);
    }

    Chainstate* chainstate;
    std::unique_ptr<CCoinsViewCursor> cursor;
    CCoinsStats stats;
    {
        // Lock the chainstate before calling PrepareUtxoSnapshot, to be able
        // to get a UTXO database cursor while the chain is pointing at the
        // target block. After that, release the lock while calling
        // WriteUTXOSnapshot. The cursor will remain valid and be used by
        // WriteUTXOSnapshot to write a consistent snapshot even if the
        // chainstate changes.
        LOCK(node.chainman->GetMutex());
        chainstate = &node.chainman->ActiveChainstate();
        // In case there is any issue with a block being read from disk we need
        // to stop here, otherwise the dump could still be created for the wrong
        // height.
        // The new tip could also not be the target block if we have a stale
        // sister block of invalidate_index. This block (or a descendant) would
        // be activated as the new tip and we would not get to new_tip_index.
        if (target_index != chainstate->m_chain.Tip()) {
            LogWarning("dumptxoutset failed to roll back to requested height, reverting to tip.\n");
            throw JSONRPCError(RPC_MISC_ERROR, "Could not roll back to requested height.");
        } else {
            std::tie(cursor, stats, tip) = PrepareUTXOSnapshot(*chainstate, node.rpc_interruption_point);
        }
    }

    UniValue result = WriteUTXOSnapshot(*chainstate,
                                        cursor.get(),
                                        &stats,
                                        tip,
                                        std::move(afile),
                                        path,
                                        temppath,
                                        node.rpc_interruption_point);
    fs::rename(temppath, path);

    result.pushKV("path", path.utf8string());
    return result;
},
    };
}

std::tuple<std::unique_ptr<CCoinsViewCursor>, CCoinsStats, const CBlockIndex*>
PrepareUTXOSnapshot(
    Chainstate& chainstate,
    const std::function<void()>& interruption_point)
{
    std::unique_ptr<CCoinsViewCursor> pcursor;
    std::optional<CCoinsStats> maybe_stats;
    const CBlockIndex* tip;

    {
        // We need to lock cs_main to ensure that the coinsdb isn't written to
        // between (i) flushing coins cache to disk (coinsdb), (ii) getting stats
        // based upon the coinsdb, and (iii) constructing a cursor to the
        // coinsdb for use in WriteUTXOSnapshot.
        //
        // Cursors returned by leveldb iterate over snapshots, so the contents
        // of the pcursor will not be affected by simultaneous writes during
        // use below this block.
        //
        // See discussion here:
        //   https://github.com/bitcoin/bitcoin/pull/15606#discussion_r274479369
        //
        AssertLockHeld(::cs_main);

        chainstate.ForceFlushStateToDisk(/*wipe_cache=*/false);

        maybe_stats = GetUTXOStats(&chainstate.CoinsDB(), chainstate.m_blockman, CoinStatsHashType::HASH_SERIALIZED, interruption_point);
        if (!maybe_stats) {
            throw JSONRPCError(RPC_INTERNAL_ERROR, "Unable to read UTXO set");
        }

        pcursor = chainstate.CoinsDB().Cursor();
        tip = CHECK_NONFATAL(chainstate.m_blockman.LookupBlockIndex(maybe_stats->hashBlock));
    }

    return {std::move(pcursor), *CHECK_NONFATAL(maybe_stats), tip};
}

UniValue WriteUTXOSnapshot(
    Chainstate& chainstate,
    CCoinsViewCursor* pcursor,
    CCoinsStats* maybe_stats,
    const CBlockIndex* tip,
    AutoFile&& afile,
    const fs::path& path,
    const fs::path& temppath,
    const std::function<void()>& interruption_point)
{
    LOG_TIME_SECONDS(strprintf("writing UTXO snapshot at height %s (%s) to file %s (via %s)",
        tip->nHeight, tip->GetBlockHash().ToString(),
        fs::PathToString(path), fs::PathToString(temppath)));

    SnapshotMetadata metadata{chainstate.m_chainman.GetParams().MessageStart(), tip->GetBlockHash(), maybe_stats->coins_count};

    afile << metadata;

    COutPoint key;
    Txid last_hash;
    Coin coin;
    unsigned int iter{0};
    size_t written_coins_count{0};
    std::vector<std::pair<uint32_t, Coin>> coins;

    // To reduce space the serialization format of the snapshot avoids
    // duplication of tx hashes. The code takes advantage of the guarantee by
    // leveldb that keys are lexicographically sorted.
    // In the coins vector we collect all coins that belong to a certain tx hash
    // (key.hash) and when we have them all (key.hash != last_hash) we write
    // them to file using the below lambda function.
    // See also https://github.com/bitcoin/bitcoin/issues/25675
    auto write_coins_to_file = [&](AutoFile& afile, const Txid& last_hash, const std::vector<std::pair<uint32_t, Coin>>& coins, size_t& written_coins_count) {
        afile << last_hash;
        WriteCompactSize(afile, coins.size());
        for (const auto& [n, coin] : coins) {
            WriteCompactSize(afile, n);
            afile << coin;
            ++written_coins_count;
        }
    };

    pcursor->GetKey(key);
    last_hash = key.hash;
    while (pcursor->Valid()) {
        if (iter % 5000 == 0) interruption_point();
        ++iter;
        if (pcursor->GetKey(key) && pcursor->GetValue(coin)) {
            if (key.hash != last_hash) {
                write_coins_to_file(afile, last_hash, coins, written_coins_count);
                last_hash = key.hash;
                coins.clear();
            }
            coins.emplace_back(key.n, coin);
        }
        pcursor->Next();
    }

    if (!coins.empty()) {
        write_coins_to_file(afile, last_hash, coins, written_coins_count);
    }

    CHECK_NONFATAL(written_coins_count == maybe_stats->coins_count);

    if (afile.fclose() != 0) {
        throw std::ios_base::failure(
            strprintf("Error closing %s: %s", fs::PathToString(temppath), SysErrorString(errno)));
    }

    UniValue result(UniValue::VOBJ);
    result.pushKV("coins_written", written_coins_count);
    result.pushKV("base_hash", tip->GetBlockHash().ToString());
    result.pushKV("base_height", tip->nHeight);
    result.pushKV("path", path.utf8string());
    result.pushKV("txoutset_hash", maybe_stats->hashSerialized.ToString());
    result.pushKV("nchaintx", tip->m_chain_tx_count);
    return result;
}

UniValue CreateUTXOSnapshot(
    node::NodeContext& node,
    Chainstate& chainstate,
    AutoFile&& afile,
    const fs::path& path,
    const fs::path& tmppath)
{
    auto [cursor, stats, tip]{WITH_LOCK(::cs_main, return PrepareUTXOSnapshot(chainstate, node.rpc_interruption_point))};
    return WriteUTXOSnapshot(chainstate,
                             cursor.get(),
                             &stats,
                             tip,
                             std::move(afile),
                             path,
                             tmppath,
                             node.rpc_interruption_point);
}

static RPCHelpMan loadtxoutset()
{
    return RPCHelpMan{
        "loadtxoutset",
        "Load the serialized UTXO set from a file.\n"
        "Once this snapshot is loaded, its contents will be "
        "deserialized into a second chainstate data structure, which is then used to sync to "
        "the network's tip. "
        "Meanwhile, the original chainstate will complete the initial block download process in "
        "the background, eventually validating up to the block that the snapshot is based upon.\n\n"

        "The result is a usable bitcoind instance that is current with the network tip in a "
        "matter of minutes rather than hours. UTXO snapshot are typically obtained from "
        "third-party sources (HTTP, torrent, etc.) which is reasonable since their "
        "contents are always checked by hash.\n\n"

        "You can find more information on this process in the `assumeutxo` design "
        "document (<https://github.com/bitcoin/bitcoin/blob/master/doc/design/assumeutxo.md>).",
        {
            {"path",
                RPCArg::Type::STR,
                RPCArg::Optional::NO,
                "path to the snapshot file. If relative, will be prefixed by datadir."},
        },
        RPCResult{
            RPCResult::Type::OBJ, "", "",
                {
                    {RPCResult::Type::NUM, "coins_loaded", "the number of coins loaded from the snapshot"},
                    {RPCResult::Type::STR_HEX, "tip_hash", "the hash of the base of the snapshot"},
                    {RPCResult::Type::NUM, "base_height", "the height of the base of the snapshot"},
                    {RPCResult::Type::STR, "path", "the absolute path that the snapshot was loaded from"},
                }
        },
        RPCExamples{
            HelpExampleCli("-rpcclienttimeout=0 loadtxoutset", "utxo.dat")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    NodeContext& node = EnsureAnyNodeContext(request.context);
    ChainstateManager& chainman = EnsureChainman(node);
    const fs::path path{AbsPathForConfigVal(EnsureArgsman(node), fs::u8path(self.Arg<std::string_view>("path")))};

    FILE* file{fsbridge::fopen(path, "rb")};
    AutoFile afile{file};
    if (afile.IsNull()) {
        throw JSONRPCError(
            RPC_INVALID_PARAMETER,
            "Couldn't open file " + path.utf8string() + " for reading.");
    }

    SnapshotMetadata metadata{chainman.GetParams().MessageStart()};
    try {
        afile >> metadata;
    } catch (const std::ios_base::failure& e) {
        throw JSONRPCError(RPC_DESERIALIZATION_ERROR, strprintf("Unable to parse metadata: %s", e.what()));
    }

    auto activation_result{chainman.ActivateSnapshot(afile, metadata, false)};
    if (!activation_result) {
        throw JSONRPCError(RPC_INTERNAL_ERROR, strprintf("Unable to load UTXO snapshot: %s. (%s)", util::ErrorString(activation_result).original, path.utf8string()));
    }

    // Because we can't provide historical blocks during tip or background sync.
    // Update local services to reflect we are a limited peer until we are fully sync.
    node.connman->RemoveLocalServices(NODE_NETWORK);
    // Setting the limited state is usually redundant because the node can always
    // provide the last 288 blocks, but it doesn't hurt to set it.
    node.connman->AddLocalServices(NODE_NETWORK_LIMITED);

    CBlockIndex& snapshot_index{*CHECK_NONFATAL(*activation_result)};

    UniValue result(UniValue::VOBJ);
    result.pushKV("coins_loaded", metadata.m_coins_count);
    result.pushKV("tip_hash", snapshot_index.GetBlockHash().ToString());
    result.pushKV("base_height", snapshot_index.nHeight);
    result.pushKV("path", fs::PathToString(path));
    return result;
},
    };
}

const std::vector<RPCResult> RPCHelpForChainstate{
    {RPCResult::Type::NUM, "blocks", "number of blocks in this chainstate"},
    {RPCResult::Type::STR_HEX, "bestblockhash", "blockhash of the tip"},
    {RPCResult::Type::STR_HEX, "bits", "nBits: compact representation of the block difficulty target"},
    {RPCResult::Type::STR_HEX, "target", "The difficulty target"},
    {RPCResult::Type::NUM, "difficulty", "difficulty of the tip"},
    {RPCResult::Type::NUM, "verificationprogress", "progress towards the network tip"},
    {RPCResult::Type::STR_HEX, "snapshot_blockhash", /*optional=*/true, "the base block of the snapshot this chainstate is based on, if any"},
    {RPCResult::Type::NUM, "coins_db_cache_bytes", "size of the coinsdb cache"},
    {RPCResult::Type::NUM, "coins_tip_cache_bytes", "size of the coinstip cache"},
    {RPCResult::Type::BOOL, "validated", "whether the chainstate is fully validated. True if all blocks in the chainstate were validated, false if the chain is based on a snapshot and the snapshot has not yet been validated."},
};

static RPCHelpMan getchainstates()
{
return RPCHelpMan{
        "getchainstates",
        "Return information about chainstates.\n",
        {},
        RPCResult{
            RPCResult::Type::OBJ, "", "", {
                {RPCResult::Type::NUM, "headers", "the number of headers seen so far"},
                {RPCResult::Type::ARR, "chainstates", "list of the chainstates ordered by work, with the most-work (active) chainstate last", {{RPCResult::Type::OBJ, "", "", RPCHelpForChainstate},}},
            }
        },
        RPCExamples{
            HelpExampleCli("getchainstates", "")
    + HelpExampleRpc("getchainstates", "")
        },
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue
{
    LOCK(cs_main);
    UniValue obj(UniValue::VOBJ);

    ChainstateManager& chainman = EnsureAnyChainman(request.context);

    auto make_chain_data = [&](const Chainstate& cs) EXCLUSIVE_LOCKS_REQUIRED(::cs_main) {
        AssertLockHeld(::cs_main);
        UniValue data(UniValue::VOBJ);
        if (!cs.m_chain.Tip()) {
            return data;
        }
        const CChain& chain = cs.m_chain;
        const CBlockIndex* tip = chain.Tip();

        data.pushKV("blocks", chain.Height());
        data.pushKV("bestblockhash",         tip->GetBlockHash().GetHex());
        data.pushKV("bits", strprintf("%08x", tip->nBits));
        data.pushKV("target", GetTarget(*tip, chainman.GetConsensus()).GetHex());
        data.pushKV("difficulty", GetDifficulty(*tip));
        data.pushKV("verificationprogress", chainman.GuessVerificationProgress(tip));
        data.pushKV("coins_db_cache_bytes",  cs.m_coinsdb_cache_size_bytes);
        data.pushKV("coins_tip_cache_bytes", cs.m_coinstip_cache_size_bytes);
        if (cs.m_from_snapshot_blockhash) {
            data.pushKV("snapshot_blockhash", cs.m_from_snapshot_blockhash->ToString());
        }
        data.pushKV("validated", cs.m_assumeutxo == Assumeutxo::VALIDATED);
        return data;
    };

    obj.pushKV("headers", chainman.m_best_header ? chainman.m_best_header->nHeight : -1);
    UniValue obj_chainstates{UniValue::VARR};
    if (const Chainstate * cs{chainman.HistoricalChainstate()}) {
        obj_chainstates.push_back(make_chain_data(*cs));
    }
    obj_chainstates.push_back(make_chain_data(chainman.CurrentChainstate()));
    obj.pushKV("chainstates", std::move(obj_chainstates));
    return obj;
}
    };
}



//! One H1 producer set in getfinalitystatus.producers (doc and JSON).
static std::vector<RPCResult> ProducerSetDoc()
{
    return {
        {RPCResult::Type::NUM, "epoch", "epoch stamped in the set (producer epoch from R_h, V1 epoch before)"},
        {RPCResult::Type::NUM, "size", "producer count"},
        {RPCResult::Type::NUM, "total_weight", "whole modern B3 (the W of the eligibility rule)"},
        {RPCResult::Type::STR_HEX, "set_hash", ""},
    };
}

static UniValue ProducerSetToJSON(const node::ValidatorSetSnapshot& set)
{
    UniValue out{UniValue::VOBJ};
    out.pushKV("epoch", set.Epoch());
    out.pushKV("size", static_cast<uint64_t>(set.Size()));
    out.pushKV("total_weight", set.TotalWeight());
    out.pushKV("set_hash", set.SetHash().GetHex());
    return out;
}

static RPCHelpMan getfinalitystatus()
{
    return RPCHelpMan{
        "getfinalitystatus",
        "B3 Modern-PoS finality diagnostics (node-level): the epoch state machine, the current\n"
        "validator set, the latest finalized checkpoint, the persisted finality pin and the local\n"
        "signature pool. During the corridor, derived preparation fields may be present while active\n"
        "is false; the exact Set0 preview appears at M-1.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "",
                  {
                      {RPCResult::Type::BOOL, "configured", "modern-PoS rules configured and boundary pinned"},
                      {RPCResult::Type::BOOL, "active", "true once the chain tip has reached the first modern-PoS block"},
                      {RPCResult::Type::BOOL, "bootstrapped", /*optional=*/true, ""},
                      {RPCResult::Type::NUM, "epoch", /*optional=*/true, ""},
                      {RPCResult::Type::NUM, "epoch_start", /*optional=*/true, ""},
                      {RPCResult::Type::BOOL, "handover_certified", /*optional=*/true, ""},
                      {RPCResult::Type::BOOL, "lineage_broken", /*optional=*/true, ""},
                      {RPCResult::Type::OBJ, "set0_preview", /*optional=*/true,
                       "the exact bootstrap set projected for M, present only when the tip is M-1",
                       {
                           {RPCResult::Type::NUM, "snapshot_height", "the Set0 snapshot height M-1"},
                           {RPCResult::Type::NUM, "activation_height", "the first modern-PoS height M"},
                           {RPCResult::Type::BOOL, "ready", "whether the snapshot meets the bootstrap floor"},
                           {RPCResult::Type::NUM, "minimum_size", "minimum validator count required to bootstrap"},
                           {RPCResult::Type::NUM, "size", /*optional=*/true, "validator count"},
                           {RPCResult::Type::NUM, "total_weight", /*optional=*/true, "whole modern B3"},
                           {RPCResult::Type::NUM, "quorum_weight", /*optional=*/true, ""},
                           {RPCResult::Type::STR_HEX, "set_hash", /*optional=*/true, ""},
                       }},
                      {RPCResult::Type::OBJ, "validator_set", /*optional=*/true,
                       "the V1 finality set in force (block producers: see producers when H1 is configured)",
                       {
                           {RPCResult::Type::NUM, "size", ""},
                           {RPCResult::Type::NUM, "total_weight", "whole modern B3"},
                           {RPCResult::Type::NUM, "quorum_weight", ""},
                           {RPCResult::Type::STR_HEX, "set_hash", ""},
                           {RPCResult::Type::STR_HEX, "next_set_hash", ""},
                       }},
                      {RPCResult::Type::OBJ, "producers", /*optional=*/true,
                       "the H1 block-producer schedule for the next block (tip+1), present only when H1 is "
                       "configured (regtest -b3h1height); from R_h producers rotate every epoch-length blocks "
                       "with no certificate, and an escape block (round >= escape_rounds) restarts the schedule",
                       {
                           {RPCResult::Type::NUM, "activation_height", "R_h, the first height whose producers follow the H1 schedule"},
                           {RPCResult::Type::NUM, "escape_rounds", "R_escape, the smallest round of an escape block"},
                           {RPCResult::Type::BOOL, "active", "true when tip+1 >= R_h"},
                           {RPCResult::Type::NUM, "epoch", /*optional=*/true, "producer epoch of tip+1 (active only)"},
                           {RPCResult::Type::NUM, "epoch_start", /*optional=*/true, "first height of that producer epoch (active only)"},
                           {RPCResult::Type::NUM, "next_rotation", /*optional=*/true,
                            "next height whose producer set changes without an escape: epoch_start + epoch length (R_h before activation)"},
                           {RPCResult::Type::NUM, "snapshot_height", /*optional=*/true,
                            "next_rotation - 1, the height of the next producer snapshot (R_h - 1 before activation)"},
                           {RPCResult::Type::NUM, "stake_enters_at", /*optional=*/true,
                            "first height at which a stake that is ACTIVE and bound by snapshot_height produces, unless an "
                            "escape comes first: next_rotation + epoch length (R_h before activation)"},
                           {RPCResult::Type::NUM, "last_escape_height", /*optional=*/true, "height of the latest escape block, -1 when none (active only)"},
                           {RPCResult::Type::NUM, "escapes", /*optional=*/true, "escape blocks since R_h (active only)"},
                           {RPCResult::Type::NUM_TIME, "escape_time", /*optional=*/true,
                            "exact timestamp of an escape block on the current tip: tip time + block interval + "
                            "escape_rounds * round seconds (active only)"},
                           {RPCResult::Type::OBJ, "set", /*optional=*/true,
                            "the producer set for tip+1 in a normal round (the V1 set in force before R_h)", ProducerSetDoc()},
                           {RPCResult::Type::OBJ, "next_set", /*optional=*/true, "the producer set of the next producer epoch (active only)", ProducerSetDoc()},
                           {RPCResult::Type::OBJ, "escape_set", /*optional=*/true,
                            "the producer set of an escape block on the current tip (active only)", ProducerSetDoc()},
                       }},
                      {RPCResult::Type::OBJ, "finalized", /*optional=*/true, "the latest finalized checkpoint",
                       {
                           {RPCResult::Type::NUM, "height", ""},
                           {RPCResult::Type::STR_HEX, "hash", ""},
                           {RPCResult::Type::NUM, "epoch", ""},
                       }},
                      {RPCResult::Type::OBJ, "pin", /*optional=*/true, "the persisted finality pin",
                       {
                           {RPCResult::Type::NUM, "height", ""},
                           {RPCResult::Type::STR_HEX, "hash", ""},
                       }},
                      {RPCResult::Type::NUM, "pool_checkpoints", "checkpoints tracked by the local signature pool"},
                      {RPCResult::Type::ARR, "verified_checkpoints", /*optional=*/true,
                       "Newest-first verified signature observations for this node's active chain; not an online-validator count. Unverified early messages are excluded.",
                       {{RPCResult::Type::OBJ, "", "Checkpoint observation",
                         {
                             {RPCResult::Type::NUM, "epoch", "Signing epoch"},
                             {RPCResult::Type::NUM, "height", "Checkpoint height"},
                             {RPCResult::Type::STR_HEX, "hash", "Checkpoint hash in ordinary B3 display order"},
                             {RPCResult::Type::STR_HEX, "set_hash", "Signing set hash in ordinary B3 display order"},
                             {RPCResult::Type::NUM, "validator_count", "Signing set size"},
                             {RPCResult::Type::NUM, "signer_count", "Distinct verified signatures held locally"},
                             {RPCResult::Type::NUM, "quorum_count", "Required distinct signatures"},
                             {RPCResult::Type::NUM, "signed_weight", "Verified signed stake weight"},
                             {RPCResult::Type::NUM, "total_weight", "Signing set stake weight"},
                             {RPCResult::Type::NUM, "quorum_weight", "Required signed stake weight"},
                             {RPCResult::Type::BOOL, "quorum_reached", "Both count and weight requirements met locally; not final until included in a valid block"},
                             {RPCResult::Type::ARR, "signer_indices", "Indices into getfinalityset for this epoch",
                              {{RPCResult::Type::NUM, "", "Verified member index"}}},
                         }}}},
                  }},
        RPCExamples{HelpExampleCli("getfinalitystatus", "") + HelpExampleRpc("getfinalitystatus", "")},
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue {
            const NodeContext& node{EnsureAnyNodeContext(request.context)};
            ChainstateManager& chainman{EnsureChainman(node)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            UniValue obj(UniValue::VOBJ);
            const bool configured{consensus.legacy_b3coin && consensus.modern_pos.has_value() &&
                                  Consensus::LegacyBoundaryPinned(consensus)};
            obj.pushKV("configured", configured);
            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            const std::optional<int> modern_start{
                Consensus::ModernPosStartHeight(consensus)};
            const bool active{configured && tip && modern_start &&
                              tip->nHeight >= *modern_start};
            obj.pushKV("active", active);
            if (configured && tip) {
                const node::BridgeStateIndex* bridge_index{nullptr};
                if (Consensus::BridgeRulesActive(tip->nHeight, consensus)) {
                    node::BridgeStateTracker& bridge{
                        chainstate.ModernBridgeState()};
                    if (bridge.Sync(chainstate.m_chain,
                                    chainstate.m_blockman, consensus, *tip)) {
                        bridge_index = &bridge.Index();
                    }
                }
                node::FinalityTracker& tracker{chainstate.ModernFinality()};
                if (tracker.Sync(chainstate.m_chain, chainstate.m_blockman,
                                 consensus, *tip, bridge_index)) {
                    const node::FinalityTracker::State& state{tracker.Current()};
                    obj.pushKV("bootstrapped", state.bootstrapped);
                    obj.pushKV("epoch", state.epoch);
                    obj.pushKV("epoch_start", state.epoch_starts.empty() ? -1 : state.epoch_starts.back());
                    obj.pushKV("handover_certified", state.handover_certified);
                    obj.pushKV("lineage_broken", state.lineage_broken);
                    if (modern_start && consensus.modern_pos &&
                        tip->nHeight == *modern_start - 1) {
                        const auto set0{
                            tracker.SetInForceAt(*modern_start, consensus)};
                        UniValue preview(UniValue::VOBJ);
                        preview.pushKV("snapshot_height", *modern_start - 1);
                        preview.pushKV("activation_height", *modern_start);
                        preview.pushKV("ready", set0 != nullptr);
                        preview.pushKV(
                            "minimum_size",
                            consensus.modern_pos->min_finality_set);
                        if (set0) {
                            preview.pushKV(
                                "size",
                                static_cast<uint64_t>(set0->Size()));
                            preview.pushKV("total_weight",
                                           set0->TotalWeight());
                            preview.pushKV("quorum_weight",
                                           set0->QuorumWeight());
                            preview.pushKV("set_hash",
                                           set0->SetHash().GetHex());
                        }
                        obj.pushKV("set0_preview", preview);
                    }
                    if (state.current) {
                        UniValue set(UniValue::VOBJ);
                        set.pushKV("size", static_cast<uint64_t>(state.current->Size()));
                        set.pushKV("total_weight", state.current->TotalWeight());
                        set.pushKV("quorum_weight", state.current->QuorumWeight());
                        set.pushKV("set_hash", state.current->SetHash().GetHex());
                        set.pushKV("next_set_hash", state.next ? state.next->SetHash().GetHex() : "");
                        obj.pushKV("validator_set", set);
                    }
                    if (consensus.h1 && consensus.modern_pos) {
                        // H1 (regtest -b3h1height only): the producer
                        // schedule as seen by the next block, from the same
                        // tracker helpers that validation and production use.
                        const Consensus::H1Params& h1{*consensus.h1};
                        const int E{consensus.modern_pos->finality_epoch_blocks};
                        const int next_height{tip->nHeight + 1};
                        const bool h1_active{consensus.H1RulesActive(next_height)};
                        UniValue producers(UniValue::VOBJ);
                        producers.pushKV("activation_height", h1.activation_height);
                        producers.pushKV("escape_rounds", h1.escape_rounds);
                        producers.pushKV("active", h1_active);
                        // Normal-round schedule of tip+1 (nullopt below R_h,
                        // and only on a tracker inconsistency from R_h).
                        const std::optional<node::ProducerSchedule> schedule{
                            h1_active ? tracker.Projected(next_height, consensus).producers : std::nullopt};
                        if (!h1_active) {
                            producers.pushKV("next_rotation", h1.activation_height);
                            producers.pushKV("snapshot_height", h1.activation_height - 1);
                            producers.pushKV("stake_enters_at", h1.activation_height);
                        } else if (schedule) {
                            const int next_rotation{schedule->epoch_start + E};
                            producers.pushKV("epoch", schedule->epoch);
                            producers.pushKV("epoch_start", schedule->epoch_start);
                            producers.pushKV("next_rotation", next_rotation);
                            producers.pushKV("snapshot_height", next_rotation - 1);
                            producers.pushKV("stake_enters_at", next_rotation + E);
                            producers.pushKV("last_escape_height", schedule->last_escape_height);
                            producers.pushKV("escapes", schedule->escapes);
                            producers.pushKV("escape_time",
                                             modern::ModernPosBlockTime(tip->GetBlockTime(), h1.escape_rounds,
                                                                        *consensus.modern_pos));
                        }
                        if (const auto set{tracker.SetInForceAt(next_height, consensus)}) {
                            producers.pushKV("set", ProducerSetToJSON(*set));
                        }
                        if (h1_active) {
                            if (schedule && schedule->next) {
                                producers.pushKV("next_set", ProducerSetToJSON(*schedule->next));
                            }
                            if (const auto set{tracker.SetInForceAt(next_height, consensus, h1.escape_rounds)}) {
                                producers.pushKV("escape_set", ProducerSetToJSON(*set));
                            }
                        }
                        obj.pushKV("producers", producers);
                    }
                    if (state.finalized) {
                        UniValue fin(UniValue::VOBJ);
                        fin.pushKV("height", state.finalized->height);
                        fin.pushKV("hash", state.finalized->block_hash.GetHex());
                        fin.pushKV("epoch", state.finalized->epoch);
                        obj.pushKV("finalized", fin);
                    }
                    UniValue checkpoints{UniValue::VARR};
                    for (const auto& observed : chainstate.FinalitySignatures().VerifiedCheckpoints(
                             tracker, chainstate.m_chain, consensus, bridge_index)) {
                        UniValue checkpoint{UniValue::VOBJ};
                        checkpoint.pushKV("epoch", observed.checkpoint.epoch);
                        checkpoint.pushKV("height", observed.checkpoint.height);
                        checkpoint.pushKV("hash", observed.checkpoint.block_hash.GetHex());
                        checkpoint.pushKV("set_hash", observed.signing_set_hash.GetHex());
                        checkpoint.pushKV("validator_count", observed.validator_count);
                        checkpoint.pushKV("signer_count", static_cast<uint64_t>(observed.signer_indices.size()));
                        checkpoint.pushKV("quorum_count", observed.quorum_count);
                        checkpoint.pushKV("signed_weight", observed.signed_weight);
                        checkpoint.pushKV("total_weight", observed.total_weight);
                        checkpoint.pushKV("quorum_weight", observed.quorum_weight);
                        checkpoint.pushKV("quorum_reached",
                                          observed.signer_indices.size() >= observed.quorum_count &&
                                              observed.signed_weight >= observed.quorum_weight);
                        UniValue indices{UniValue::VARR};
                        for (const auto index : observed.signer_indices) indices.push_back(index);
                        checkpoint.pushKV("signer_indices", std::move(indices));
                        checkpoints.push_back(std::move(checkpoint));
                    }
                    obj.pushKV("verified_checkpoints", std::move(checkpoints));
                }
            }
            if (const auto pin{chainstate.m_blockman.FinalityAnchor()}) {
                UniValue p(UniValue::VOBJ);
                p.pushKV("height", pin->first);
                p.pushKV("hash", pin->second.GetHex());
                obj.pushKV("pin", p);
            }
            obj.pushKV("pool_checkpoints", static_cast<uint64_t>(chainstate.FinalitySignatures().TrackedCheckpoints()));
            return obj;
        },
    };
}

static RPCHelpMan getfinalityset()
{
    return RPCHelpMan{
        "getfinalityset",
        "Export one reproducible B3 finality validator-set snapshot for an "
        "Ethereum bridge relayer. With no epoch, returns Set_0 at M-1 or the "
        "current set after M. The immutable M-1 Set_0 remains available for "
        "the Ethereum bootstrap; other epochs are limited to current, previous, "
        "or next. Use offset/count to page the public member list.\n",
        {
            {"epoch", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
             "Set epoch (default: Set_0 preview at M-1, otherwise current)"},
            {"offset", RPCArg::Type::NUM, RPCArg::Default{0},
             "First member index"},
            {"count", RPCArg::Type::NUM, RPCArg::Default{256},
             "Maximum members to return (1..1024)"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Canonical validator set",
                  {
                      {RPCResult::Type::STR_HEX, "chain_domain", "B3 modern chain domain in Ethereum/wire byte order"},
                      {RPCResult::Type::STR_HEX, "set_hash", "Keccak hash of encoded header in Ethereum/wire byte order"},
                      {RPCResult::Type::STR_HEX, "encoded_header", "Canonical 110-byte EVM header"},
                      {RPCResult::Type::NUM, "epoch", "Set epoch"},
                      {RPCResult::Type::NUM, "ruleset_version", "Finality ruleset"},
                      {RPCResult::Type::NUM, "validator_count", "Total member count"},
                      {RPCResult::Type::NUM, "total_weight", "Whole modern B3"},
                      {RPCResult::Type::NUM, "quorum_weight", "Required signed weight"},
                      {RPCResult::Type::STR_HEX, "aggregate_pubkey", "Compressed aggregate BLS public key"},
                      {RPCResult::Type::STR_HEX, "members_root", "Depth-13 ordered member-tree root in Ethereum/wire byte order"},
                      {RPCResult::Type::NUM, "snapshot_height", /*optional=*/true, "M-1 for Set_0"},
                      {RPCResult::Type::STR_HEX, "snapshot_block_hash", /*optional=*/true, "Active-chain hash bytes at M-1 in the order used by the Ethereum FinalizedBlock"},
                      {RPCResult::Type::STR_HEX, "snapshot_block_hash_b3", /*optional=*/true, "Active-chain hash at M-1 in ordinary B3 display order"},
                      {RPCResult::Type::NUM, "offset", "First returned index"},
                      {RPCResult::Type::NUM, "next_offset", /*optional=*/true, "Next page offset"},
                      {RPCResult::Type::ARR, "members", "Public ordered members",
                       {{RPCResult::Type::OBJ, "", "Member",
                         {
                             {RPCResult::Type::NUM, "index", "Ordered member index"},
                             {RPCResult::Type::STR_HEX, "validator_key", "B3 x-only validator key"},
                             {RPCResult::Type::STR_HEX, "bls_pubkey", "Compressed BLS public key"},
                             {RPCResult::Type::NUM, "weight", "Whole modern B3"},
                             {RPCResult::Type::STR_HEX, "leaf", "Keccak member leaf in Ethereum/wire byte order"},
                         }}}},
                  }},
        RPCExamples{HelpExampleCli("getfinalityset", "") +
                    HelpExampleCli("getfinalityset", "0 0 256")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            const std::optional<uint64_t> requested_epoch{
                request.params[0].isNull()
                    ? std::nullopt
                    : std::optional<uint64_t>{
                          request.params[0].getInt<uint64_t>()}};
            const int64_t raw_offset{request.params[1].isNull()
                                         ? 0
                                         : request.params[1].getInt<int64_t>()};
            const int64_t raw_count{request.params[2].isNull()
                                        ? 256
                                        : request.params[2].getInt<int64_t>()};
            if (raw_offset < 0 || raw_count < 1 || raw_count > 1024) {
                throw JSONRPCError(RPC_INVALID_PARAMETER,
                                   "offset must be nonnegative and count must be 1..1024");
            }

            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const auto domain{consensus.legacy_final_hash
                                  ? modern::ModernChainDomain(
                                        consensus.hashGenesisBlock,
                                        *consensus.legacy_final_hash)
                                  : std::nullopt};
            const auto modern_start{Consensus::ModernPosStartHeight(consensus)};
            if (!domain || !modern_start || !consensus.modern_pos) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Modern-PoS finality is not fully configured");
            }

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            if (!tip || tip->nHeight < *modern_start - 1) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Set_0 is not available before block M-1");
            }
            node::FinalityTracker& tracker{chainstate.ModernFinality()};
            const node::BridgeStateIndex* bridge_index{nullptr};
            if (Consensus::BridgeRulesActive(tip->nHeight, consensus)) {
                node::BridgeStateTracker& bridge{
                    chainstate.ModernBridgeState()};
                if (!bridge.Sync(chainstate.m_chain,
                                 chainstate.m_blockman, consensus, *tip)) {
                    throw JSONRPCError(RPC_MISC_ERROR,
                                       "Bridge state is unavailable at the active tip");
                }
                bridge_index = &bridge.Index();
            }
            if (!tracker.Sync(chainstate.m_chain, chainstate.m_blockman,
                              consensus, *tip, bridge_index)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Finality state is unavailable at the active tip");
            }

            const node::FinalityTracker::State& state{tracker.Current()};
            std::shared_ptr<const node::ValidatorSetSnapshot> set;
            if (tip->nHeight == *modern_start - 1 &&
                (!requested_epoch || *requested_epoch == 0)) {
                set = tracker.SetInForceAt(*modern_start, consensus);
            } else {
                const uint64_t epoch{requested_epoch.value_or(state.epoch)};
                if (epoch == 0 && state.bootstrap) {
                    set = state.bootstrap;
                } else if (state.current && state.current->Epoch() == epoch) {
                    set = state.current;
                } else if (state.previous && state.previous->Epoch() == epoch) {
                    set = state.previous;
                } else if (state.next && state.next->Epoch() == epoch) {
                    set = state.next;
                }
            }
            if (!set) {
                throw JSONRPCError(
                    RPC_INVALID_PARAMETER,
                    "Requested validator set is not retained in the current finality window");
            }

            const size_t offset{static_cast<size_t>(raw_offset)};
            const size_t count{static_cast<size_t>(raw_count)};
            const size_t end{std::min(set->Size(),
                                      offset > set->Size()
                                          ? set->Size()
                                          : offset + std::min(count, set->Size() - offset))};
            const modern::ValidatorSetHeader& header{set->Header()};
            const auto encoded_header{header.Encode()};
            UniValue result{UniValue::VOBJ};
            result.pushKV("chain_domain", HexStr(*domain));
            result.pushKV("set_hash", HexStr(set->SetHash()));
            result.pushKV("encoded_header", HexStr(encoded_header));
            result.pushKV("epoch", header.epoch);
            result.pushKV("ruleset_version", header.ruleset_version);
            result.pushKV("validator_count", header.validator_count);
            result.pushKV("total_weight", header.total_weight);
            result.pushKV("quorum_weight", header.quorum_weight);
            result.pushKV("aggregate_pubkey", HexStr(header.aggregate_pubkey));
            result.pushKV("members_root", HexStr(header.members_root));
            if (header.epoch == 0) {
                const int snapshot_height{*modern_start - 1};
                if (const CBlockIndex* snapshot{
                        chainstate.m_chain[snapshot_height]}) {
                    result.pushKV("snapshot_height", snapshot_height);
                    result.pushKV("snapshot_block_hash",
                                  HexStr(snapshot->GetBlockHash()));
                    result.pushKV("snapshot_block_hash_b3",
                                  snapshot->GetBlockHash().GetHex());
                }
            }
            result.pushKV("offset", static_cast<uint64_t>(offset));
            if (end < set->Size()) {
                result.pushKV("next_offset", static_cast<uint64_t>(end));
            }
            UniValue members{UniValue::VARR};
            for (size_t i{offset}; i < end; ++i) {
                const node::ValidatorSetMember& member{set->Members()[i]};
                UniValue entry{UniValue::VOBJ};
                entry.pushKV("index", static_cast<uint64_t>(i));
                entry.pushKV("validator_key", HexStr(member.validator_key));
                entry.pushKV("bls_pubkey", HexStr(member.bls_pubkey));
                entry.pushKV("weight", member.weight);
                entry.pushKV("leaf", HexStr(set->Leaves()[i]));
                members.push_back(std::move(entry));
            }
            result.pushKV("members", std::move(members));
            return result;
        },
    };
}

static RPCHelpMan getassetstate()
{
    return RPCHelpMan{
        "getassetstate",
        "Return the activation and branch-local issuance state for FN Coin and simple-v1 assets.\n"
        "Heights and the FN PoD slot are evaluated for the next block.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "", {
            {RPCResult::Type::NUM, "next_height", "Height for which activation is evaluated"},
            {RPCResult::Type::OBJ, "fn", "FN Coin state", {
                {RPCResult::Type::BOOL, "configured", "Whether the sealed FN Genesis configuration is complete"},
                {RPCResult::Type::BOOL, "active", "Whether FN ownership and transfer rules are active at next_height"},
                {RPCResult::Type::STR_HEX, "asset_id", /*optional=*/true, "Chain-scoped FN asset id"},
                {RPCResult::Type::NUM, "genesis_height", /*optional=*/true, "Mandatory historical FN Genesis height"},
                {RPCResult::Type::NUM, "historical_issued", "Number of historical FN units in the sealed manifest"},
                {RPCResult::Type::NUM, "pod_activation_height", /*optional=*/true, "First modern FN PoD height"},
                {RPCResult::Type::BOOL, "pod_active", "Whether modern FN PoD is active at next_height"},
                {RPCResult::Type::BOOL, "counter_known", "Whether the branch-local modern issuance counter is available"},
                {RPCResult::Type::NUM, "modern_issued", /*optional=*/true, "Modern FN units created through the active tip"},
                {RPCResult::Type::NUM, "modern_capacity", /*optional=*/true, "Maximum modern FN units allowed by the historical manifest"},
                {RPCResult::Type::NUM, "next_slot", /*optional=*/true, "Slot the next modern FN PoD must declare"},
                {RPCResult::Type::NUM, "tier", /*optional=*/true, "Disintegration tier for next_slot (1, 2, or 3)"},
                {RPCResult::Type::STR_AMOUNT, "required_disintegration", /*optional=*/true, "Native B3 destroyed by the next modern FN PoD"},
            }},
            {RPCResult::Type::OBJ, "colored", "Simple-v1 colored-asset state", {
                {RPCResult::Type::BOOL, "configured", "Whether the production activation schedule is complete"},
                {RPCResult::Type::NUM, "activation_height", /*optional=*/true, "First simple-v1 asset height"},
                {RPCResult::Type::BOOL, "active", "Whether simple-v1 assets are active at next_height"},
                {RPCResult::Type::STR_AMOUNT, "issuance_fee", "Native B3 treasury payment required for issuance"},
                {RPCResult::Type::STR_HEX, "treasury_script", /*optional=*/true, "Consensus treasury script receiving issuance fees"},
            }},
        }},
        RPCExamples{HelpExampleCli("getassetstate", "") + HelpExampleRpc("getassetstate", "")},
        [&](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};

            LOCK(cs_main);
            const CBlockIndex* tip{chainman.ActiveChainstate().m_chain.Tip()};
            const int next_height{tip ? tip->nHeight + 1 : 0};
            const std::optional<uint32_t> issued{
                GetFnPodIssuedThrough(tip, consensus)};
            const std::optional<uint32_t> capacity{
                modern::ModernFnCapacity(consensus)};

            UniValue result{UniValue::VOBJ};
            result.pushKV("next_height", next_height);

            UniValue fn{UniValue::VOBJ};
            fn.pushKV("configured", Consensus::FnGenesisConfigured(consensus));
            fn.pushKV("active", Consensus::FnRulesActive(next_height, consensus));
            if (const auto asset_id{modern::ConfiguredFnAssetId(consensus)}) {
                fn.pushKV("asset_id", asset_id->GetHex());
            }
            if (consensus.hard_fork_height) {
                fn.pushKV("genesis_height", *consensus.hard_fork_height);
            }
            fn.pushKV("historical_issued",
                      static_cast<uint64_t>(consensus.fn_genesis_manifest.size()));
            if (consensus.fn_pod_activation_height) {
                fn.pushKV("pod_activation_height", *consensus.fn_pod_activation_height);
            }
            fn.pushKV("pod_active", Consensus::FnPodRulesActive(next_height, consensus));
            fn.pushKV("counter_known", issued.has_value());
            if (issued) fn.pushKV("modern_issued", *issued);
            if (capacity) fn.pushKV("modern_capacity", *capacity);
            if (issued && capacity && *issued < *capacity) {
                fn.pushKV("next_slot", *issued);
                const int tier{*issued < 500 ? 1 : (*issued < 1'000 ? 2 : 3)};
                fn.pushKV("tier", tier);
                fn.pushKV("required_disintegration",
                          ValueFromAmount(modern::RequiredFnPodDisintegration(*issued)));
            }
            result.pushKV("fn", std::move(fn));

            UniValue colored{UniValue::VOBJ};
            colored.pushKV("configured",
                           Consensus::FnAssetActivationScheduleConfigured(consensus));
            if (consensus.asset_activation_height) {
                colored.pushKV("activation_height", *consensus.asset_activation_height);
            }
            colored.pushKV("active", Consensus::AssetRulesActive(next_height, consensus));
            colored.pushKV("issuance_fee",
                           ValueFromAmount(modern::ASSET_ISSUANCE_TREASURY_FEE));
            if (consensus.modern_pos && !consensus.modern_pos->treasury_script.empty()) {
                colored.pushKV("treasury_script",
                               HexStr(consensus.modern_pos->treasury_script));
            }
            result.pushKV("colored", std::move(colored));
            return result;
        },
    };
}

namespace {

std::string EvmHex(const std::span<const unsigned char> bytes)
{
    return "0x" + HexStr(bytes);
}

std::string EvmHex(const uint256& value)
{
    return EvmHex(std::span<const unsigned char>{value.begin(), 32});
}

struct BridgeCertificateContext {
    bridge::FinalityRelayArtifacts artifacts;
    int inclusion_height{-1};
    uint256 inclusion_hash{};
};

/** Reconstruct the exact parent-derived epoch state for a historical block. */
std::optional<BridgeCertificateContext> BuildBridgeCertificateContext(
    Chainstate& chainstate, const Consensus::Params& consensus,
    const CBlockIndex& inclusion, std::string& error)
    EXCLUSIVE_LOCKS_REQUIRED(::cs_main)
{
    auto fail{[&](std::string message)
                  -> std::optional<BridgeCertificateContext> {
        error = std::move(message);
        return std::nullopt;
    }};
    if (!consensus.busd_bridge ||
        !Consensus::BridgeMintParamsReady(*consensus.busd_bridge) ||
        !consensus.busd_bridge->withdrawal_mode ||
        *consensus.busd_bridge->withdrawal_mode !=
            Consensus::BridgeWithdrawalMode::DECENTRALIZED_VERIFIER_V1 ||
        !consensus.busd_bridge->decentralized_withdrawal) {
        return fail("decentralized bridge consensus pins are incomplete");
    }
    if (!inclusion.pprev ||
        chainstate.m_chain[inclusion.nHeight] != &inclusion) {
        return fail("certificate block is not on the active chain");
    }
    const auto modern_start{Consensus::ModernPosStartHeight(consensus)};
    const auto chain_domain{
        consensus.legacy_final_hash
            ? modern::ModernChainDomain(consensus.hashGenesisBlock,
                                        *consensus.legacy_final_hash)
            : std::nullopt};
    if (!modern_start || !chain_domain || inclusion.nHeight < *modern_start) {
        return fail("certificate block is before configured B3 finality");
    }

    CBlock block;
    if (!chainstate.m_blockman.ReadBlock(block, inclusion)) {
        return fail("certificate block data is unavailable (possibly pruned)");
    }
    if (block.vtx.empty()) return fail("certificate block has no coinbase");

    // Replaying the public indexes to the inclusion parent makes old
    // certificates reproducible even after their sets leave today's retained
    // previous/current/next window. It also rejects a block from another fork.
    node::BridgeStateTracker bridge_history;
    if (!bridge_history.Sync(chainstate.m_chain, chainstate.m_blockman,
                             consensus, *inclusion.pprev)) {
        return fail("historical bridge state is unavailable at certificate parent");
    }
    const node::BridgeStateIndex& bridge_index{bridge_history.Index()};
    node::FinalityTracker finality_history;
    if (!finality_history.Sync(chainstate.m_chain, chainstate.m_blockman,
                               consensus, *inclusion.pprev, &bridge_index)) {
        return fail("historical finality state is unavailable at certificate parent");
    }
    const node::FinalityTracker::State projected{
        finality_history.Projected(inclusion.nHeight, consensus)};
    std::optional<modern::FinalityCertificatePair> pair;
    if (!modern::MatchFinalityCertificateForEpoch(
            *block.vtx.at(0),
            [&](const uint64_t epoch) { return projected.SetSize(epoch); },
            pair, error)) {
        return std::nullopt;
    }
    if (!pair) return fail("selected block contains no finality certificate");
    if (!finality_history.CheckBlockCertificate(
            block, inclusion, consensus, error, &bridge_index)) {
        return std::nullopt;
    }

    std::shared_ptr<const node::ValidatorSetSnapshot> signing;
    std::shared_ptr<const node::ValidatorSetSnapshot> successor;
    if (projected.current &&
        projected.current->Epoch() == pair->finalized_block.epoch) {
        signing = projected.current;
        successor = projected.next;
    } else if (projected.previous &&
               projected.previous->Epoch() == pair->finalized_block.epoch) {
        signing = projected.previous;
        successor = projected.current;
    }
    if (!signing || !successor) {
        return fail("certificate signing or successor set is unavailable");
    }

    const Consensus::BridgeDecentralizedWithdrawalPins& pins{
        *consensus.busd_bridge->decentralized_withdrawal};
    auto artifacts{bridge::BuildFinalityRelayArtifacts(
        *chain_domain, pair->finalized_block, pair->certificate, *signing,
        *successor, pins.max_bridge_validators, error)};
    if (!artifacts) return std::nullopt;

    BridgeCertificateContext out;
    out.artifacts = std::move(*artifacts);
    out.inclusion_height = inclusion.nHeight;
    out.inclusion_hash = inclusion.GetBlockHash();
    error.clear();
    return out;
}

} // namespace

static RPCHelpMan getbridgeinfo()
{
    return RPCHelpMan{
        "getbridgeinfo",
        "Return the fail-closed configuration and active-chain state of the "
        "Ethereum USDT to bUSD bridge. No private or managed-authority key "
        "material is returned.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "Bridge status", {
            {RPCResult::Type::STR, "status", "unconfigured | incomplete | waiting | active | state-unavailable"},
            {RPCResult::Type::BOOL, "configured", "Whether an origin asset identity is configured"},
            {RPCResult::Type::BOOL, "ready", "Whether every shared inbound/contract safety pin is populated"},
            {RPCResult::Type::BOOL, "active", "Whether inbound light-client and deposit-mint rules are active for the next block"},
            {RPCResult::Type::BOOL, "withdrawal_active", "Whether the separately pinned irreversible burn rules are active for the next block"},
            {RPCResult::Type::BOOL, "mint_approval_open", "Whether the registry's mint-height interval is open for the next block"},
            {RPCResult::Type::NUM, "next_height", "Height evaluated by active and mint_approval_open"},
            {RPCResult::Type::NUM, "activation_height", /*optional=*/true, "First inbound bridge height"},
            {RPCResult::Type::NUM, "withdrawal_activation_height", /*optional=*/true, "First irreversible bridge-burn height"},
            {RPCResult::Type::NUM, "approval_last_height", /*optional=*/true, "Last mint-admission height"},
            {RPCResult::Type::STR_HEX, "asset_id", /*optional=*/true, "Chain-bound bUSD asset id"},
            {RPCResult::Type::STR_HEX, "asset_id_evm", /*optional=*/true, "Raw AssetId bytes used by Solidity bytes32"},
            {RPCResult::Type::STR_HEX, "registry_id", /*optional=*/true, "Approved bridge registry interval id"},
            {RPCResult::Type::STR_HEX, "registry_id_evm", /*optional=*/true, "Raw registry-id bytes used by bridge wire records"},
            {RPCResult::Type::NUM, "ethereum_chain_id", /*optional=*/true, "Pinned Ethereum origin chain id"},
            {RPCResult::Type::NUM, "origin_deployment_block", /*optional=*/true, "First Ethereum block relayers must scan for the pinned vault"},
            {RPCResult::Type::STR_HEX, "vault", /*optional=*/true, "Ethereum vault address"},
            {RPCResult::Type::STR_HEX, "vault_runtime_code_hash", /*optional=*/true, "Pinned extcodehash of the immutable Ethereum vault"},
            {RPCResult::Type::STR_HEX, "token", /*optional=*/true, "Ethereum token address"},
            {RPCResult::Type::STR_HEX, "implementation_or_adapter", /*optional=*/true, "Pinned origin-token implementation or deposit-adapter commitment"},
            {RPCResult::Type::NUM, "adapter_version", /*optional=*/true, "Pinned deposit-adapter rules version"},
            {RPCResult::Type::NUM, "recipient_encoding_version", /*optional=*/true, "Pinned B3 recipient encoding version"},
            {RPCResult::Type::NUM, "origin_decimals", /*optional=*/true, "Pinned origin-token decimals"},
            {RPCResult::Type::NUM, "asset_decimals", /*optional=*/true, "Pinned B3 asset decimals"},
            {RPCResult::Type::STR_HEX, "trusted_checkpoint_root", /*optional=*/true, "Release-pinned Ethereum beacon checkpoint root"},
            {RPCResult::Type::NUM, "trusted_checkpoint_slot", /*optional=*/true, "Release-pinned Ethereum beacon checkpoint slot"},
            {RPCResult::Type::STR_HEX, "genesis_validators_root", /*optional=*/true, "Pinned Ethereum genesis validators root"},
            {RPCResult::Type::ARR, "ethereum_fork_schedule", /*optional=*/true, "Pinned Ethereum fork versions",
             {{RPCResult::Type::OBJ, "", "Fork pin",
               {
                   {RPCResult::Type::NUM, "activation_epoch", "First epoch using this fork version"},
                   {RPCResult::Type::STR_HEX, "fork_version", "Four-byte Ethereum fork version"},
               }}}},
            {RPCResult::Type::NUM, "fork_schedule_valid_through_epoch", /*optional=*/true, "Last Ethereum epoch covered by the pinned fork schedule"},
            {RPCResult::Type::NUM, "electra_epoch", /*optional=*/true, "Pinned first Electra epoch"},
            {RPCResult::Type::NUM, "min_sync_committee_participants", /*optional=*/true, "Required Ethereum sync-committee participation"},
            {RPCResult::Type::NUM, "max_sync_lag_slots", /*optional=*/true, "Maximum accepted Ethereum finality lag in slots"},
            {RPCResult::Type::STR, "withdrawal_mode", /*optional=*/true, "managed-v1 or decentralized-verifier-v1"},
            {RPCResult::Type::STR_HEX, "managed_authority", /*optional=*/true, "Pinned public managed withdrawal authority"},
            {RPCResult::Type::STR_HEX, "decentralized_verifier", /*optional=*/true, "Pinned Ethereum B3 finality verifier address"},
            {RPCResult::Type::STR_HEX, "decentralized_verifier_code_hash", /*optional=*/true, "Pinned verifier runtime-code hash"},
            {RPCResult::Type::STR_HEX, "bootstrap_validator_set_hash", /*optional=*/true, "Pinned four-key deployment bootstrap set hash"},
            {RPCResult::Type::NUM, "withdrawal_rules_version", /*optional=*/true, "Pinned decentralized withdrawal-rules version"},
            {RPCResult::Type::STR_HEX, "withdrawal_rules_commitment", /*optional=*/true, "Pinned decentralized withdrawal-rules commitment"},
            {RPCResult::Type::NUM, "min_bridge_validators", /*optional=*/true, "Minimum bridge-authorizing validator count"},
            {RPCResult::Type::NUM, "max_bridge_validators", /*optional=*/true, "Maximum gas-benchmarked bridge-authorizing validator count"},
            {RPCResult::Type::NUM, "min_bridge_total_weight", /*optional=*/true, "Minimum bridge-authorizing validator weight in whole modern B3"},
            {RPCResult::Type::NUM, "max_epoch_lag", /*optional=*/true, "Maximum verifier epoch lag in seconds"},
            {RPCResult::Type::BOOL, "state_available", "Whether the bridge index is synced to the active tip"},
            {RPCResult::Type::BOOL, "light_client_bootstrapped", "Whether a trusted Ethereum light client is connected"},
            {RPCResult::Type::NUM, "light_client_period", /*optional=*/true, "Current Ethereum sync-committee period"},
            {RPCResult::Type::STR_HEX, "current_sync_committee_root", /*optional=*/true, "SSZ root of the current sync committee"},
            {RPCResult::Type::STR_HEX, "next_sync_committee_root", /*optional=*/true, "SSZ root of the known next sync committee"},
            {RPCResult::Type::NUM, "light_client_connected_height", /*optional=*/true, "B3 height of the latest light-client state change"},
            {RPCResult::Type::STR_HEX, "light_client_connected_block", /*optional=*/true, "B3 block of the latest light-client state change"},
            {RPCResult::Type::NUM, "finalized_beacon_slot", /*optional=*/true, "Latest finalized Ethereum beacon slot"},
            {RPCResult::Type::STR_HEX, "finalized_beacon_root", /*optional=*/true, "SSZ root of the latest finalized beacon header"},
            {RPCResult::Type::NUM, "finalized_execution_block", /*optional=*/true, "Latest finalized Ethereum execution block"},
            {RPCResult::Type::STR_HEX, "finalized_execution_hash", /*optional=*/true, "Latest finalized execution hash"},
            {RPCResult::Type::NUM, "anchors", "Retained finalized/backfilled execution anchors"},
            {RPCResult::Type::NUM, "nullifiers", "Deposits already minted as V1 bUSD (bUSD V2 mints are counted by getbridgev2info)"},
            {RPCResult::Type::NUM, "managed_withdrawals", "Confirmed bUSD burn requests"},
            {RPCResult::Type::NUM, "mint_epoch", /*optional=*/true, "Current B3 bridge mint-cap epoch"},
            {RPCResult::Type::NUM, "minted_this_epoch", /*optional=*/true, "Raw bUSD units minted in the current epoch"},
            {RPCResult::Type::NUM, "max_per_block", /*optional=*/true, "Raw bUSD mint cap per block"},
            {RPCResult::Type::NUM, "max_per_epoch", /*optional=*/true, "Raw bUSD mint cap per epoch"},
            {RPCResult::Type::NUM, "mint_epoch_length_blocks", /*optional=*/true, "Number of B3 blocks in one bridge mint-cap epoch"},
        }},
        RPCExamples{HelpExampleCli("getbridgeinfo", "") +
                    HelpExampleRpc("getbridgeinfo", "")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const auto& configured{consensus.busd_bridge};
            const bool has_identity{
                configured &&
                Consensus::BridgeAssetIdentityValid(configured->asset)};
            const bool ready{configured &&
                             Consensus::BridgeMintParamsReady(*configured)};

            UniValue result{UniValue::VOBJ};
            result.pushKV("configured", has_identity);
            result.pushKV("ready", ready);
            if (has_identity) {
                result.pushKV("ethereum_chain_id",
                              configured->asset.origin_chain_id);
                if (configured->origin_deployment_block) {
                    result.pushKV("origin_deployment_block",
                                  *configured->origin_deployment_block);
                }
                result.pushKV("vault", HexStr(configured->asset.vault_address));
                if (configured->vault_runtime_code_hash) {
                    result.pushKV("vault_runtime_code_hash",
                                  HexStr(*configured->vault_runtime_code_hash));
                }
                result.pushKV("token", HexStr(configured->asset.token_address));
                if (configured->implementation_or_adapter) {
                    result.pushKV("implementation_or_adapter",
                                  HexStr(*configured->implementation_or_adapter));
                }
                if (configured->adapter_version) {
                    result.pushKV("adapter_version",
                                  *configured->adapter_version);
                }
                if (configured->recipient_encoding_version) {
                    result.pushKV("recipient_encoding_version",
                                  *configured->recipient_encoding_version);
                }
                result.pushKV("origin_decimals",
                              configured->asset.origin_decimals);
                result.pushKV("asset_decimals",
                              configured->asset.asset_decimals);
                if (const auto asset{modern::ConfiguredBridgeAssetId(consensus)}) {
                    result.pushKV("asset_id", asset->GetHex());
                    result.pushKV("asset_id_evm", EvmHex(*asset));
                }
            }
            if (ready) {
                if (const auto registry{
                        modern::ConfiguredBridgeRegistryId(consensus)}) {
                    result.pushKV("registry_id", registry->GetHex());
                    result.pushKV("registry_id_evm", EvmHex(*registry));
                }
                result.pushKV("activation_height", *configured->activation_height);
                if (consensus.bridge_withdrawal_activation_height) {
                    result.pushKV(
                        "withdrawal_activation_height",
                        *consensus.bridge_withdrawal_activation_height);
                }
                if (configured->approval_last_height) {
                    result.pushKV("approval_last_height",
                                  *configured->approval_last_height);
                }
                result.pushKV(
                    "withdrawal_mode",
                    *configured->withdrawal_mode ==
                            Consensus::BridgeWithdrawalMode::MANAGED_V1
                        ? "managed-v1"
                        : "decentralized-verifier-v1");
                if (configured->managed_withdrawal) {
                    result.pushKV(
                        "managed_authority",
                        HexStr(configured->managed_withdrawal->authority_address));
                    result.pushKV(
                        "withdrawal_rules_version",
                        configured->managed_withdrawal->withdrawal_rules_version);
                    result.pushKV(
                        "withdrawal_rules_commitment",
                        HexStr(configured->managed_withdrawal
                                   ->withdrawal_rules_commitment));
                }
                if (configured->decentralized_withdrawal) {
                    const auto& withdrawal{
                        *configured->decentralized_withdrawal};
                    result.pushKV(
                        "decentralized_verifier",
                        HexStr(withdrawal.ethereum_verifier_address));
                    result.pushKV(
                        "decentralized_verifier_code_hash",
                        HexStr(withdrawal.ethereum_verifier_code_hash));
                    result.pushKV(
                        "bootstrap_validator_set_hash",
                        HexStr(withdrawal.bootstrap_validator_set_hash));
                    result.pushKV("withdrawal_rules_version",
                                  withdrawal.withdrawal_rules_version);
                    result.pushKV(
                        "withdrawal_rules_commitment",
                        HexStr(withdrawal.withdrawal_rules_commitment));
                    result.pushKV("min_bridge_validators",
                                  withdrawal.min_bridge_validators);
                    result.pushKV("max_bridge_validators",
                                  withdrawal.max_bridge_validators);
                    result.pushKV("min_bridge_total_weight",
                                  withdrawal.min_bridge_total_weight);
                    result.pushKV("max_epoch_lag",
                                  withdrawal.max_epoch_lag);
                }
                result.pushKV(
                    "trusted_checkpoint_root",
                    HexStr(configured->light_client->trusted_checkpoint_root));
                result.pushKV("trusted_checkpoint_slot",
                              configured->light_client->trusted_checkpoint_slot);
                result.pushKV(
                    "genesis_validators_root",
                    HexStr(configured->light_client->genesis_validators_root));
                UniValue forks{UniValue::VARR};
                for (const auto& fork :
                     configured->light_client->fork_schedule) {
                    UniValue entry{UniValue::VOBJ};
                    entry.pushKV("activation_epoch",
                                 fork.activation_epoch);
                    entry.pushKV("fork_version",
                                 HexStr(fork.fork_version));
                    forks.push_back(std::move(entry));
                }
                result.pushKV("ethereum_fork_schedule", std::move(forks));
                result.pushKV(
                    "fork_schedule_valid_through_epoch",
                    configured->light_client->fork_schedule_valid_through_epoch);
                result.pushKV("electra_epoch",
                              configured->light_client->electra_epoch);
                result.pushKV(
                    "min_sync_committee_participants",
                    configured->light_client->min_sync_committee_participants);
                result.pushKV("max_sync_lag_slots",
                              configured->light_client->max_sync_lag_slots);
                result.pushKV("max_per_block",
                              configured->mint_caps->max_per_block);
                result.pushKV("max_per_epoch",
                              configured->mint_caps->max_per_epoch);
                result.pushKV("mint_epoch_length_blocks",
                              configured->mint_caps->epoch_length_blocks);
            }

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            const int next_height{tip ? tip->nHeight + 1 : 0};
            const bool active{
                ready && Consensus::BridgeRulesActive(next_height, consensus)};
            const bool withdrawal_active{
                ready && Consensus::BridgeWithdrawalRulesActive(next_height,
                                                                consensus)};
            const bool approval_open{
                active && next_height >= *configured->activation_height &&
                (!configured->approval_last_height ||
                 next_height <= *configured->approval_last_height)};
            result.pushKV("active", active);
            result.pushKV("withdrawal_active", withdrawal_active);
            result.pushKV("mint_approval_open", approval_open);
            result.pushKV("next_height", next_height);

            bool state_available{false};
            const node::BridgeStateIndex* index{nullptr};
            if (ready && tip != nullptr) {
                node::BridgeStateTracker& tracker{
                    chainstate.ModernBridgeState()};
                state_available = tracker.Sync(
                    chainstate.m_chain, chainstate.m_blockman, consensus,
                    *tip);
                if (state_available) index = &tracker.Index();
            }
            result.pushKV("state_available", state_available);
            result.pushKV("light_client_bootstrapped",
                          index && index->LightClient().has_value());
            result.pushKV("anchors",
                          index ? static_cast<uint64_t>(index->AnchorCount()) : 0);
            // Only V1 keys: from V bUSD V2 mints add namespace-2 keys, which
            // exist only on a chain with a bridge V2 envelope.
            result.pushKV(
                "nullifiers",
                !index ? uint64_t{0}
                : consensus.bridge_v2
                    ? static_cast<uint64_t>(index->NullifierCount(
                          bridge::BRIDGE_NULLIFIER_NAMESPACE_V1))
                    : static_cast<uint64_t>(index->NullifierCount()));
            result.pushKV(
                "managed_withdrawals",
                index ? static_cast<uint64_t>(index->WithdrawalCount()) : 0);
            if (index && index->LightClient()) {
                const bridge::LightClientStore& store{*index->LightClient()};
                const bridge::LightClientHeader& finalized{
                    store.finalized_header};
                result.pushKV("light_client_period", store.period);
                result.pushKV("current_sync_committee_root",
                              HexStr(store.current.HashTreeRoot()));
                if (store.next) {
                    result.pushKV("next_sync_committee_root",
                                  HexStr(store.next->HashTreeRoot()));
                }
                if (const auto& connection{
                        index->LightClientLastConnected()}) {
                    result.pushKV("light_client_connected_height",
                                  connection->height);
                    result.pushKV("light_client_connected_block",
                                  connection->block_hash.GetHex());
                }
                result.pushKV("finalized_beacon_slot", finalized.beacon.slot);
                result.pushKV("finalized_beacon_root",
                              HexStr(finalized.beacon.HashTreeRoot()));
                result.pushKV("finalized_execution_block",
                              finalized.execution.block_number);
                result.pushKV("finalized_execution_hash",
                              HexStr(finalized.execution.block_hash));
            }
            if (index && active) {
                const auto asset{modern::ConfiguredBridgeAssetId(consensus)};
                const uint64_t epoch{
                    static_cast<uint64_t>(next_height -
                                          *configured->activation_height) /
                    configured->mint_caps->epoch_length_blocks};
                result.pushKV("mint_epoch", epoch);
                if (asset) {
                    result.pushKV("minted_this_epoch",
                                  index->EpochMinted(*asset, epoch));
                }
            }

            if (!has_identity) {
                result.pushKV("status", "unconfigured");
            } else if (!ready) {
                result.pushKV("status", "incomplete");
            } else if (!active) {
                result.pushKV("status", "waiting");
            } else if (!state_available) {
                result.pushKV("status", "state-unavailable");
            } else {
                result.pushKV("status", "active");
            }
            return result;
        },
    };
}

static RPCHelpMan getbridgelightclientstore()
{
    return RPCHelpMan{
        "getbridgelightclientstore",
        "Export the newest retained exact Ethereum LightClientStore whose B3 "
        "connection is covered by B3 finality. The result can be saved directly as "
        "store.json for b3-bridge-ethcheck. This RPC fails closed while the "
        "store, its active-chain connection, or B3 finality is unavailable. "
        "From the bridge V2 activation height (regtest only) every light-client "
        "record updates the separate bridge V2 store and the V1 store is frozen, "
        "so the V2 store is exported.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "Finalized light-client store snapshot",
                  {
                      {RPCResult::Type::NUM, "version", "Snapshot format version"},
                      {RPCResult::Type::OBJ, "connection", "B3 block containing the latest store change",
                       {
                           {RPCResult::Type::NUM, "height", "Active-chain B3 height"},
                           {RPCResult::Type::STR_HEX, "block_hash", "B3 block hash in ordinary display order"},
                       }},
                      {RPCResult::Type::OBJ, "b3_finalized", "B3 checkpoint proving the connection is final",
                       {
                           {RPCResult::Type::NUM, "height", "Finalized B3 height"},
                           {RPCResult::Type::STR_HEX, "block_hash", "Finalized B3 block hash in ordinary display order"},
                       }},
                      {RPCResult::Type::OBJ, "store", "Exact Ethereum light-client store",
                       {
                           // The nested objects are the b3-bridge-ethcheck store.json
                           // shape (bridge::lcjson::StoreSnapshotJson); their keys are
                           // not listed here, so -rpcdoccheck must not type-check them.
                           {RPCResult::Type::OBJ, "finalized_header", "Beacon header, execution header, and execution branch", {}, /*skip_type_check=*/true},
                           {RPCResult::Type::NUM, "period", "Current Ethereum sync-committee period"},
                           {RPCResult::Type::OBJ, "current_sync_committee", "All 512 current public keys and aggregate key", {}, /*skip_type_check=*/true},
                           {RPCResult::Type::OBJ, "next_sync_committee", /*optional=*/true, "All 512 next public keys and aggregate key", {}, /*skip_type_check=*/true},
                       }},
                  }},
        RPCExamples{HelpExampleCli("getbridgelightclientstore", "") +
                    HelpExampleRpc("getbridgelightclientstore", "")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            if (!consensus.busd_bridge ||
                !Consensus::BridgeMintParamsReady(*consensus.busd_bridge)) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Bridge consensus pins are incomplete");
            }

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            if (!tip) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Active chain has no tip");
            }
            node::BridgeStateTracker& bridge_tracker{
                chainstate.ModernBridgeState()};
            if (!bridge_tracker.Sync(chainstate.m_chain,
                                     chainstate.m_blockman, consensus, *tip)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Bridge state is unavailable at the active tip");
            }
            const node::BridgeStateIndex& index{bridge_tracker.Index()};
            // From V the next record updates the V2 store (node changes
            // section 3.4); the frozen V1 store would plan nothing valid.
            const bool v2_store{
                consensus.BridgeV2RulesActive(tip->nHeight + 1)};
            if (!(v2_store ? index.LightClientV2() : index.LightClient()) ||
                !(v2_store ? index.LightClientV2LastConnected()
                           : index.LightClientLastConnected())) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Ethereum light client is not connected on B3");
            }

            node::FinalityTracker& finality_tracker{
                chainstate.ModernFinality()};
            if (!finality_tracker.Sync(chainstate.m_chain,
                                       chainstate.m_blockman, consensus, *tip,
                                       &index)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "B3 finality state is unavailable at the active tip");
            }
            const auto& finalized{finality_tracker.Current().finalized};
            if (!finalized) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "B3 has not finalized the light-client connection");
            }
            const auto snapshot{
                v2_store
                    ? index.FinalizedLightClientSnapshotV2(finalized->height)
                    : index.FinalizedLightClientSnapshot(finalized->height)};
            if (!snapshot) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "No retained light-client connection is yet B3-finalized");
            }
            const node::BridgeStateConnection& connection{
                snapshot->connection};
            const CBlockIndex* connection_index{
                chainstate.m_chain[connection.height]};
            const CBlockIndex* finalized_index{
                chainstate.m_chain[finalized->height]};
            if (!connection_index ||
                connection_index->GetBlockHash() != connection.block_hash ||
                !finalized_index ||
                finalized_index->GetBlockHash() != finalized->block_hash) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Light-client snapshot is not tied to the active finalized chain");
            }

            return bridge::lcjson::StoreSnapshotJson(
                snapshot->store,
                static_cast<uint64_t>(connection.height),
                connection.block_hash,
                static_cast<uint64_t>(finalized->height),
                finalized->block_hash);
        },
    };
}

static RPCHelpMan getbridgeanchorforblock()
{
    return RPCHelpMan{
        "getbridgeanchorforblock",
        "Find the nearest retained Ethereum execution anchor at or after a "
        "target block that is usable from B3-finalized bridge state. The "
        "anchor can start a bounded historical ancestry proof, allowing a "
        "fresh relayer to recover older deposits without trusting its local "
        "cursor. Ethereum hashes use ordinary Ethereum byte order. This RPC "
        "fails closed unless bridge state and B3 finality are both available. "
        "From the bridge V2 activation height (regtest only) anchors come from "
        "the bridge V2 store, which every mint then names.\n",
        {
            {"target_block", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "Ethereum execution block that the ancestry proof must reach"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Historical bridge anchor selection",
                  {
                      {RPCResult::Type::NUM, "target_block", "Requested Ethereum execution block"},
                      {RPCResult::Type::BOOL, "found", "Whether a suitable retained anchor exists"},
                      {RPCResult::Type::STR, "store", /*optional=*/true, "Light-client store searched when a bridge V2 envelope is configured (regtest only): v1 below its activation height, v2 from it"},
                      {RPCResult::Type::NUM, "b3_finalized_height", "B3 height covering the selection"},
                      {RPCResult::Type::STR_HEX, "b3_finalized_block", "Active finalized B3 block hash"},
                      {RPCResult::Type::NUM, "block_number", /*optional=*/true, "Selected Ethereum execution block number"},
                      {RPCResult::Type::STR_HEX, "block_hash", /*optional=*/true, "Selected Ethereum execution block hash"},
                      {RPCResult::Type::STR_HEX, "receipts_root", /*optional=*/true, "Selected Ethereum receipts root"},
                      {RPCResult::Type::NUM, "source_finalized_beacon_slot", /*optional=*/true, "Finalized beacon slot from which this anchor descends"},
                      {RPCResult::Type::NUM, "source_finalized_execution_block", /*optional=*/true, "Directly finalized Ethereum execution origin"},
                      {RPCResult::Type::NUM, "execution_timestamp", /*optional=*/true, "Selected Ethereum execution timestamp"},
                      {RPCResult::Type::NUM, "connected_height", /*optional=*/true, "B3 height that retained this anchor"},
                      {RPCResult::Type::STR_HEX, "connected_block", /*optional=*/true, "Active B3 block that retained this anchor"},
                  }},
        RPCExamples{HelpExampleCli("getbridgeanchorforblock", "19000000") +
                    HelpExampleRpc("getbridgeanchorforblock", "19000000")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            const uint64_t target_block{
                request.params[0].getInt<uint64_t>()};
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            if (!consensus.busd_bridge ||
                !Consensus::BridgeMintParamsReady(*consensus.busd_bridge)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Bridge consensus pins are incomplete");
            }

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            if (!tip) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Active chain has no tip");
            }

            node::BridgeStateTracker& bridge_tracker{
                chainstate.ModernBridgeState()};
            if (!bridge_tracker.Sync(chainstate.m_chain,
                                     chainstate.m_blockman, consensus, *tip)) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Bridge state is unavailable at the active tip");
            }
            const node::BridgeStateIndex& index{bridge_tracker.Index()};

            node::FinalityTracker& finality_tracker{
                chainstate.ModernFinality()};
            if (!finality_tracker.Sync(chainstate.m_chain,
                                       chainstate.m_blockman, consensus, *tip,
                                       &index)) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "B3 finality state is unavailable at the active tip");
            }
            const auto& finalized{finality_tracker.Current().finalized};
            if (!finalized) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "B3 has not finalized a bridge execution anchor");
            }
            const CBlockIndex* finalized_index{
                chainstate.m_chain[finalized->height]};
            if (!finalized_index ||
                finalized_index->GetBlockHash() != finalized->block_hash) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "B3 finality checkpoint is not on the active chain");
            }

            // From V every mint names a V2-store anchor (node changes
            // section 3.4); the frozen V1 anchors would plan invalid mints.
            const bool v2_store{
                consensus.BridgeV2RulesActive(tip->nHeight + 1)};
            UniValue result{UniValue::VOBJ};
            result.pushKV("target_block", target_block);
            if (consensus.bridge_v2) {
                result.pushKV("store", v2_store ? "v2" : "v1");
            }
            result.pushKV("b3_finalized_height", finalized->height);
            result.pushKV("b3_finalized_block",
                          finalized->block_hash.GetHex());
            const auto anchor{
                v2_store
                    ? index.AnchorForTargetV2(target_block, finalized->height)
                    : index.AnchorForTarget(target_block, finalized->height)};
            result.pushKV("found", anchor.has_value());
            if (!anchor) return result;

            const CBlockIndex* connection_index{
                anchor->connected_height < 0
                    ? nullptr
                    : chainstate.m_chain[anchor->connected_height]};
            if (!connection_index ||
                connection_index->GetBlockHash() != anchor->connected_block ||
                anchor->connected_height > finalized->height) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Selected bridge anchor is not tied to the active finalized chain");
            }

            result.pushKV("block_number", anchor->block_number);
            result.pushKV("block_hash", HexStr(anchor->block_hash));
            result.pushKV("receipts_root", HexStr(anchor->receipts_root));
            result.pushKV("source_finalized_beacon_slot",
                          anchor->source_finalized_beacon_slot);
            result.pushKV("source_finalized_execution_block",
                          anchor->source_finalized_execution_block);
            result.pushKV("execution_timestamp", anchor->execution_timestamp);
            result.pushKV("connected_height", anchor->connected_height);
            result.pushKV("connected_block", anchor->connected_block.GetHex());
            return result;
        },
    };
}

static RPCHelpMan getbridgeproofstatus()
{
    return RPCHelpMan{
        "getbridgeproofstatus",
        "Query the active-chain bridge state needed for safe relayer crash "
        "recovery. Ethereum hashes use their ordinary byte order (the same "
        "order returned by Ethereum JSON-RPC). A query never changes bridge "
        "state and exposes no wallet data. From the bridge V2 activation height "
        "(regtest only) anchors come from the bridge V2 store and deposit ids "
        "name the Vault V2 entry (nullifier namespace 2); with a pinned B-23 "
        "successor the same id is also reported for the successor vault, "
        "whose deposit ids count separately.\n",
        {
            {"execution_hash", RPCArg::Type::STR_HEX,
             RPCArg::Optional::OMITTED,
             "Ethereum execution block hash to look up (optional 0x prefix)"},
            {"deposit_id", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
             "Configured vault deposit id to check for an existing mint"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Bridge proof status",
                  {
                      {RPCResult::Type::BOOL, "state_available", "Whether the bridge index is synced to the active tip"},
                      {RPCResult::Type::STR, "store", /*optional=*/true, "Bridge store queried when a bridge V2 envelope is configured (regtest only): v1 below its activation height, v2 (V2 anchors, Vault V2 deposits) from it"},
                      {RPCResult::Type::OBJ, "anchor", /*optional=*/true, "Requested execution anchor",
                       {
                           {RPCResult::Type::STR_HEX, "hash", "Requested Ethereum execution hash"},
                           {RPCResult::Type::BOOL, "known", "Whether the anchor is retained"},
                           {RPCResult::Type::NUM, "block_number", /*optional=*/true, "Ethereum execution block number"},
                           {RPCResult::Type::STR_HEX, "receipts_root", /*optional=*/true, "Ethereum receipts root"},
                           {RPCResult::Type::NUM, "source_finalized_beacon_slot", /*optional=*/true, "Finalized beacon slot from which this anchor descends"},
                           {RPCResult::Type::NUM, "execution_timestamp", /*optional=*/true, "Ethereum execution timestamp"},
                           {RPCResult::Type::NUM, "connected_height", /*optional=*/true, "B3 height that retained the anchor"},
                           {RPCResult::Type::STR_HEX, "connected_block", /*optional=*/true, "B3 block that retained the anchor"},
                       }},
                      {RPCResult::Type::OBJ, "deposit", /*optional=*/true, "Requested configured-vault deposit",
                       {
                           {RPCResult::Type::NUM, "deposit_id", "Ethereum vault deposit id"},
                           {RPCResult::Type::BOOL, "claimed", "Whether B3 has already minted this deposit"},
                           {RPCResult::Type::NUM, "claimed_height", /*optional=*/true, "B3 height that claimed the deposit"},
                           {RPCResult::Type::STR_HEX, "claimed_block", /*optional=*/true, "B3 block that claimed the deposit"},
                       }},
                      {RPCResult::Type::OBJ, "successor_deposit", /*optional=*/true, "From the bridge V2 activation height with a pinned B-23 successor only: the same deposit id of the successor Vault V2 (its own nullifiers in namespace 2)",
                       {
                           {RPCResult::Type::NUM, "deposit_id", "Successor vault deposit id"},
                           {RPCResult::Type::BOOL, "claimed", "Whether B3 has already minted this deposit"},
                           {RPCResult::Type::NUM, "claimed_height", /*optional=*/true, "B3 height that claimed the deposit"},
                           {RPCResult::Type::STR_HEX, "claimed_block", /*optional=*/true, "B3 block that claimed the deposit"},
                       }},
                  }},
        RPCExamples{HelpExampleCli(
            "getbridgeproofstatus",
            "\"<ethereum_execution_hash>\" 42")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            std::optional<uint256> requested_hash;
            if (!request.params[0].isNull()) {
                if (!request.params[0].isStr()) {
                    throw JSONRPCError(RPC_TYPE_ERROR,
                                       "execution_hash must be a hexadecimal string");
                }
                std::string hex{request.params[0].get_str()};
                if (hex.starts_with("0x") || hex.starts_with("0X")) {
                    hex.erase(0, 2);
                }
                if (hex.size() != 64 || !IsHex(hex)) {
                    throw JSONRPCError(
                        RPC_INVALID_PARAMETER,
                        "execution_hash must contain exactly 32 hexadecimal bytes");
                }
                const std::vector<unsigned char> bytes{ParseHex(hex)};
                requested_hash.emplace(
                    std::span<const unsigned char>{bytes.data(), bytes.size()});
            }
            const std::optional<uint64_t> deposit_id{
                request.params[1].isNull()
                    ? std::nullopt
                    : std::optional<uint64_t>{
                          request.params[1].getInt<uint64_t>()}};
            if (!requested_hash && !deposit_id) {
                throw JSONRPCError(
                    RPC_INVALID_PARAMETER,
                    "provide execution_hash, deposit_id, or both");
            }

            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            UniValue result{UniValue::VOBJ};
            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            const bool ready{
                consensus.busd_bridge &&
                Consensus::BridgeMintParamsReady(*consensus.busd_bridge)};
            const node::BridgeStateIndex* index{nullptr};
            bool state_available{false};
            if (ready && tip) {
                node::BridgeStateTracker& tracker{
                    chainstate.ModernBridgeState()};
                state_available = tracker.Sync(
                    chainstate.m_chain, chainstate.m_blockman, consensus,
                    *tip);
                if (state_available) index = &tracker.Index();
            }
            result.pushKV("state_available", state_available);
            // From V mints use the V2 store and the Vault V2 entry under
            // nullifier namespace 2 (node changes section 3.4); the V1 store
            // and keys are frozen and would report V2 work as unknown.
            const bool v2_store{
                tip && consensus.BridgeV2RulesActive(tip->nHeight + 1)};
            if (consensus.bridge_v2) {
                result.pushKV("store", v2_store ? "v2" : "v1");
            }

            if (requested_hash) {
                UniValue anchor_json{UniValue::VOBJ};
                anchor_json.pushKV("hash", HexStr(*requested_hash));
                const auto anchor{
                    !index      ? std::nullopt
                    : v2_store ? index->AnchorV2(*requested_hash)
                               : index->Anchor(*requested_hash)};
                anchor_json.pushKV("known", anchor.has_value());
                if (anchor) {
                    anchor_json.pushKV("block_number", anchor->block_number);
                    anchor_json.pushKV("receipts_root",
                                       HexStr(anchor->receipts_root));
                    anchor_json.pushKV("source_finalized_beacon_slot",
                                       anchor->source_finalized_beacon_slot);
                    anchor_json.pushKV("execution_timestamp",
                                       anchor->execution_timestamp);
                    anchor_json.pushKV("connected_height",
                                       anchor->connected_height);
                    anchor_json.pushKV("connected_block",
                                       anchor->connected_block.GetHex());
                }
                result.pushKV("anchor", std::move(anchor_json));
            }
            // One deposit id's mint status under `key`.
            const auto deposit_status{[&](const bridge::BridgeDepositKey& key) {
                UniValue deposit_json{UniValue::VOBJ};
                deposit_json.pushKV("deposit_id", key.deposit_id);
                const bool claimed{
                    index && consensus.busd_bridge && index->IsNullified(key)};
                deposit_json.pushKV("claimed", claimed);
                if (claimed) {
                    if (const auto connection{
                            index->NullifierConnection(key)}) {
                        deposit_json.pushKV("claimed_height",
                                            connection->height);
                        deposit_json.pushKV("claimed_block",
                                            connection->block_hash.GetHex());
                    }
                }
                return deposit_json;
            }};
            if (deposit_id) {
                const bridge::BridgeDepositKey key{
                    v2_store
                        ? bridge::BridgeDepositKey{
                              consensus.bridge_v2->vault.origin_chain_id,
                              consensus.bridge_v2->vault.vault_address,
                              *deposit_id,
                              bridge::BRIDGE_NULLIFIER_NAMESPACE_V2}
                        : bridge::BridgeDepositKey{
                              consensus.busd_bridge
                                  ? consensus.busd_bridge->asset.origin_chain_id
                                  : 0,
                              consensus.busd_bridge
                                  ? consensus.busd_bridge->asset.vault_address
                                  : bridge::EthAddress{},
                              *deposit_id}};
                result.pushKV("deposit", deposit_status(key));
                // B-23 (node changes section 7.6): the successor vault keeps
                // its own deposit ids, so the same id names another deposit.
                if (v2_store && consensus.bridge_v2->successor) {
                    const Consensus::BridgeV2VaultEntry& next{
                        consensus.bridge_v2->successor->entry};
                    result.pushKV("successor_deposit",
                                  deposit_status(bridge::BridgeDepositKey{
                                      next.origin_chain_id, next.vault_address,
                                      *deposit_id,
                                      bridge::BRIDGE_NULLIFIER_NAMESPACE_V2}));
                }
            }
            return result;
        },
    };
}

static RPCHelpMan getbridgefinalityproof()
{
    return RPCHelpMan{
        "getbridgefinalityproof",
        "Build the exact permissionless Ethereum calldata for the B3 finality "
        "certificate carried by an active-chain block. Historical state is "
        "reconstructed from validated block data; pruned, non-active, "
        "malformed, or mismatched certificates fail closed. "
        "This RPC handles no Ethereum private key. The account that submits "
        "the returned calldata pays Ethereum gas.\n",
        {
            {"hash_or_height", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "Active-chain block containing the certificate",
             RPCArgOptions{.skip_type_check = true,
                           .type_str = {"", "string or numeric"}}},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Ethereum finality relay artifacts",
                  {
                      {RPCResult::Type::NUM, "inclusion_height", "B3 certificate inclusion height"},
                      {RPCResult::Type::STR_HEX, "inclusion_block", "B3 display-order inclusion hash"},
                      {RPCResult::Type::STR_HEX, "inclusion_block_evm", "Raw inclusion hash bytes"},
                      {RPCResult::Type::NUM, "finalized_height", "Certified B3 height"},
                      {RPCResult::Type::STR_HEX, "finalized_block", "B3 display-order certified hash"},
                      {RPCResult::Type::STR_HEX, "finalized_block_evm", "Raw certified hash bytes used by Solidity"},
                      {RPCResult::Type::STR_HEX, "withdrawal_root", "Certified withdrawal root"},
                      {RPCResult::Type::NUM, "epoch", "Signing-set epoch"},
                      {RPCResult::Type::STR_HEX, "signing_set_hash", "Signing-set hash"},
                      {RPCResult::Type::STR_HEX, "successor_set_hash", "Committed successor-set hash"},
                      {RPCResult::Type::NUM, "validator_count", "Signing-set member count"},
                      {RPCResult::Type::NUM, "signer_count", "Bitmap signer count"},
                      {RPCResult::Type::NUM, "signed_weight", "Signed weight in whole modern B3"},
                      {RPCResult::Type::STR_HEX, "signer_bitmap", "LSB-first signer bitmap"},
                      {RPCResult::Type::ARR, "absent_indices", "Non-signer indices represented by ordered membership witnesses",
                       {{RPCResult::Type::NUM, "", "Absent validator index"}}},
                      {RPCResult::Type::STR_HEX, "proof", "ABI-encoded BlsCertificateProver proof"},
                      {RPCResult::Type::NUM, "ethereum_chain_id", "Pinned destination chain id"},
                      {RPCResult::Type::STR_HEX, "contract", "Pinned B3FinalityVerifier address"},
                      {RPCResult::Type::STR_HEX, "calldata", "Exact B3FinalityVerifier.submitCertificate calldata"},
                      {RPCResult::Type::BOOL, "private_key_required_by_rpc", "Always false"},
                      {RPCResult::Type::STR, "gas_payer", "Who pays Ethereum transaction gas"},
                  }},
        RPCExamples{HelpExampleCli("getbridgefinalityproof", "811002")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const CBlockIndex* inclusion{
                ParseHashOrHeight(request.params[0], chainman)};
            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            if (!inclusion ||
                chainstate.m_chain[inclusion->nHeight] != inclusion) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
                                   "Certificate block is not on the active chain");
            }
            std::string error;
            auto context{BuildBridgeCertificateContext(
                chainstate, chainman.GetConsensus(), *inclusion, error)};
            if (!context) throw JSONRPCError(RPC_MISC_ERROR, error);
            const bridge::FinalityRelayArtifacts& artifacts{
                context->artifacts};

            UniValue result{UniValue::VOBJ};
            result.pushKV("inclusion_height", context->inclusion_height);
            result.pushKV("inclusion_block", context->inclusion_hash.GetHex());
            result.pushKV("inclusion_block_evm", EvmHex(context->inclusion_hash));
            result.pushKV("finalized_height", artifacts.finalized_block.height);
            result.pushKV("finalized_block",
                          artifacts.finalized_block.block_hash.GetHex());
            result.pushKV("finalized_block_evm",
                          EvmHex(artifacts.finalized_block.block_hash));
            result.pushKV("withdrawal_root",
                          EvmHex(artifacts.finalized_block.withdrawal_root));
            result.pushKV("epoch", artifacts.finalized_block.epoch);
            result.pushKV("signing_set_hash",
                          EvmHex(modern::ValidatorSetHash(
                              artifacts.signing_set)));
            result.pushKV("successor_set_hash",
                          EvmHex(modern::ValidatorSetHash(
                              artifacts.successor_set)));
            result.pushKV("validator_count",
                          artifacts.signing_set.validator_count);
            result.pushKV("signer_count", artifacts.signer_count);
            result.pushKV("signed_weight", artifacts.signed_weight);
            result.pushKV("signer_bitmap", EvmHex(artifacts.signer_bitmap));
            UniValue absent{UniValue::VARR};
            for (const bridge::BootstrapAbsentWitness& witness :
                 artifacts.absent) {
                absent.push_back(witness.index);
            }
            result.pushKV("absent_indices", std::move(absent));
            result.pushKV("proof", EvmHex(artifacts.proof_abi));
            const auto& bridge_params{*chainman.GetConsensus().busd_bridge};
            result.pushKV("ethereum_chain_id",
                          bridge_params.asset.origin_chain_id);
            result.pushKV(
                "contract",
                EvmHex(bridge_params.decentralized_withdrawal
                           ->ethereum_verifier_address));
            result.pushKV("calldata", EvmHex(artifacts.submit_calldata));
            result.pushKV("private_key_required_by_rpc", false);
            result.pushKV("gas_payer", "permissionless Ethereum submitter");
            return result;
        },
    };
}

static RPCHelpMan getbridgewithdrawalproof()
{
    return RPCHelpMan{
        "getbridgewithdrawalproof",
        "Build the exact ordered depth-32 proof and permissionless Ethereum "
        "calldata for a confirmed decentralized bUSD burn, identified by its "
        "stable transaction id and BURN output. The consensus withdrawal id "
        "and leaf are resolved only from active-chain state; an unconfirmed or "
        "reorganized burn fails closed. By default the latest active-chain B3 "
        "certificate is used; certificate_block may select an older active-"
        "chain certificate that already includes the withdrawal. "
        "Its root must still be current in the Ethereum verifier. "
        "Every request field, active-chain connection, leaf, prefix, and "
        "finalized root is recomputed. This RPC handles no Ethereum private "
        "key. The account that submits the returned calldata pays gas.\n",
        {
            {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
             "Confirmed B3 bridge-burn transaction id"},
            {"burn_vout", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "Exact bUSD BURN output index returned by bridgewithdraw"},
            {"certificate_block", RPCArg::Type::NUM, RPCArg::Optional::OMITTED,
             "Active-chain certificate inclusion hash or height (default: latest)",
             RPCArgOptions{.skip_type_check = true,
                           .type_str = {"", "string or numeric"}}},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Ethereum release artifacts",
                  {
                      {RPCResult::Type::NUM, "withdrawal_id", "Withdrawal id"},
                      {RPCResult::Type::STR_HEX, "source_txid", "B3 burn transaction id"},
                      {RPCResult::Type::NUM, "burn_output_index", "Exact bUSD BURN output"},
                      {RPCResult::Type::NUM, "b3_height", "B3 burn height"},
                      {RPCResult::Type::STR_HEX, "b3_block", "Active-chain burn block"},
                      {RPCResult::Type::STR_HEX, "asset_id", "B3 display-order AssetId"},
                      {RPCResult::Type::STR_HEX, "asset_id_evm", "Raw AssetId bytes committed by Solidity"},
                      {RPCResult::Type::STR_HEX, "origin_token", "Pinned Ethereum token"},
                      {RPCResult::Type::STR_HEX, "recipient", "Ethereum recipient"},
                      {RPCResult::Type::NUM, "amount_raw", "Raw six-decimal token amount"},
                      {RPCResult::Type::NUM, "finalized_height", "B3 height whose root is proven"},
                      {RPCResult::Type::STR_HEX, "finalized_block", "B3 display-order finalized hash"},
                      {RPCResult::Type::STR_HEX, "finalized_block_evm", "Raw finalized hash bytes"},
                      {RPCResult::Type::STR_HEX, "withdrawal_leaf", "Recomputed withdrawal leaf"},
                      {RPCResult::Type::STR_HEX, "withdrawal_root", "Recomputed certified root"},
                      {RPCResult::Type::ARR_FIXED, "path", "32 ordered siblings, leaf level first",
                       {{RPCResult::Type::STR_HEX, "", "Sibling hash"}}},
                      {RPCResult::Type::STR_HEX, "vault", "Pinned B3StakerBridge address"},
                      {RPCResult::Type::NUM, "ethereum_chain_id", "Pinned destination chain id"},
                      {RPCResult::Type::STR_HEX, "calldata", "Exact B3StakerBridge.release calldata"},
                      {RPCResult::Type::BOOL, "private_key_required_by_rpc", "Always false"},
                      {RPCResult::Type::STR, "gas_payer", "Who pays Ethereum transaction gas"},
                  }},
        RPCExamples{HelpExampleCli(
            "getbridgewithdrawalproof",
            "\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\" 0")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            const Txid source_txid{Txid::FromUint256(
                ParseHashV(request.params[0], "txid"))};
            const uint64_t raw_burn_output_index{
                request.params[1].getInt<uint64_t>()};
            if (raw_burn_output_index >
                std::numeric_limits<uint32_t>::max()) {
                throw JSONRPCError(RPC_INVALID_PARAMETER,
                                   "burn_vout exceeds uint32");
            }
            const uint32_t burn_output_index{
                static_cast<uint32_t>(raw_burn_output_index)};
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const CBlockIndex* selected_inclusion{nullptr};
            if (!request.params[2].isNull()) {
                selected_inclusion =
                    ParseHashOrHeight(request.params[2], chainman);
            }

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            if (!tip || !consensus.busd_bridge ||
                !Consensus::BridgeMintParamsReady(*consensus.busd_bridge) ||
                !consensus.busd_bridge->withdrawal_mode ||
                *consensus.busd_bridge->withdrawal_mode !=
                    Consensus::BridgeWithdrawalMode::DECENTRALIZED_VERIFIER_V1) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Decentralized bridge consensus pins are incomplete");
            }

            node::BridgeStateTracker& bridge_tracker{
                chainstate.ModernBridgeState()};
            if (!bridge_tracker.Sync(chainstate.m_chain,
                                     chainstate.m_blockman, consensus, *tip)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Bridge state is unavailable at the active tip");
            }
            const node::BridgeStateIndex& index{bridge_tracker.Index()};
            const auto confirmed_withdrawal{index.DecentralizedWithdrawal(
                node::BridgeWithdrawalId{source_txid,
                                         burn_output_index})};
            if (!confirmed_withdrawal) {
                throw JSONRPCError(
                    RPC_INVALID_ADDRESS_OR_KEY,
                    "Burn source is not a confirmed decentralized withdrawal on the active chain");
            }
            const uint64_t withdrawal_id{
                confirmed_withdrawal->withdrawal.withdrawal_id};
            node::FinalityTracker& finality_tracker{
                chainstate.ModernFinality()};
            if (!finality_tracker.Sync(chainstate.m_chain,
                                       chainstate.m_blockman, consensus, *tip,
                                       &index)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Finality state is unavailable at the active tip");
            }
            if (!selected_inclusion) {
                const auto& finalized{finality_tracker.Current().finalized};
                if (!finalized || finalized->certified_at < 0) {
                    throw JSONRPCError(
                        RPC_MISC_ERROR,
                        "B3 has no certificate covering bridge withdrawals");
                }
                selected_inclusion =
                    chainstate.m_chain[finalized->certified_at];
            }
            if (!selected_inclusion ||
                chainstate.m_chain[selected_inclusion->nHeight] !=
                    selected_inclusion) {
                throw JSONRPCError(
                    RPC_INVALID_ADDRESS_OR_KEY,
                    "Certificate block is not on the active chain");
            }

            std::string error;
            const auto certificate{BuildBridgeCertificateContext(
                chainstate, consensus, *selected_inclusion, error)};
            if (!certificate) throw JSONRPCError(RPC_MISC_ERROR, error);
            const modern::FinalizedBlock& finalized{
                certificate->artifacts.finalized_block};
            const auto& withdrawal_pins{
                *consensus.busd_bridge->decentralized_withdrawal};
            const modern::ValidatorSetHeader& signing_set{
                certificate->artifacts.signing_set};
            if (signing_set.validator_count <
                    withdrawal_pins.min_bridge_validators ||
                signing_set.validator_count >
                    withdrawal_pins.max_bridge_validators ||
                signing_set.total_weight <
                    withdrawal_pins.min_bridge_total_weight) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Selected certificate cannot authorize an Ethereum bridge root");
            }
            if (finalized.height > static_cast<uint64_t>(tip->nHeight)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Certificate finalizes beyond the active tip");
            }
            const CBlockIndex* finalized_index{
                chainstate.m_chain[static_cast<int>(finalized.height)]};
            if (!finalized_index ||
                finalized_index->GetBlockHash() != finalized.block_hash) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Certificate finalized block is not on the active chain");
            }
            const auto expected_root{index.WithdrawalRootAtHeight(
                static_cast<int>(finalized.height))};
            if (!expected_root || *expected_root != finalized.withdrawal_root) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Certificate withdrawal root disagrees with active bridge state");
            }
            const auto requests{index.DecentralizedWithdrawalsThrough(
                static_cast<int>(finalized.height))};
            if (!requests || withdrawal_id >= requests->size()) {
                throw JSONRPCError(
                    RPC_INVALID_ADDRESS_OR_KEY,
                    "Withdrawal is not present in the selected finalized root");
            }
            if (!(requests->at(withdrawal_id) == *confirmed_withdrawal)) {
                throw JSONRPCError(
                    RPC_MISC_ERROR,
                    "Confirmed burn source does not match the finalized withdrawal prefix");
            }

            const auto configured_asset{modern::ConfiguredBridgeAssetId(
                consensus)};
            if (!configured_asset) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Configured bridge AssetId is unavailable");
            }
            std::vector<modern::BridgeWithdrawalV1> withdrawals;
            withdrawals.reserve(requests->size());
            for (const node::BridgeDecentralizedWithdrawalRequest& request :
                 *requests) {
                const auto leaf{
                    modern::BridgeWithdrawalLeafV1(request.withdrawal)};
                const CBlockIndex* connected{
                    request.connected_height < 0
                        ? nullptr
                        : chainstate.m_chain[request.connected_height]};
                if (!leaf || *leaf != request.leaf || !connected ||
                    connected->GetBlockHash() != request.connected_block ||
                    request.withdrawal.origin_chain_id !=
                        consensus.busd_bridge->asset.origin_chain_id ||
                    request.withdrawal.asset_id != *configured_asset ||
                    request.withdrawal.origin_token !=
                        consensus.busd_bridge->asset.token_address) {
                    throw JSONRPCError(
                        RPC_MISC_ERROR,
                        "Withdrawal prefix contains mismatched active-chain or asset data");
                }
                withdrawals.push_back(request.withdrawal);
            }
            auto proof{bridge::BuildWithdrawalRelayArtifacts(
                withdrawals, withdrawal_id, *expected_root, error)};
            if (!proof) throw JSONRPCError(RPC_MISC_ERROR, error);
            const node::BridgeDecentralizedWithdrawalRequest& withdrawal_request{
                requests->at(withdrawal_id)};
            const CBlockIndex* burn_block{
                chainstate.m_chain[withdrawal_request.connected_height]};

            UniValue result{UniValue::VOBJ};
            result.pushKV("withdrawal_id", withdrawal_id);
            result.pushKV("source_txid",
                          withdrawal_request.transaction_id.GetHex());
            result.pushKV("burn_output_index",
                          withdrawal_request.burn_output_index);
            result.pushKV("b3_height",
                          withdrawal_request.withdrawal.b3_height);
            result.pushKV("b3_block", burn_block->GetBlockHash().GetHex());
            result.pushKV("asset_id", configured_asset->GetHex());
            result.pushKV("asset_id_evm", EvmHex(*configured_asset));
            result.pushKV("origin_token",
                          EvmHex(withdrawal_request.withdrawal.origin_token));
            result.pushKV(
                "recipient", EvmHex(withdrawal_request.withdrawal.recipient));
            result.pushKV("amount_raw",
                          withdrawal_request.withdrawal.amount);
            result.pushKV("finalized_height", finalized.height);
            result.pushKV("finalized_block", finalized.block_hash.GetHex());
            result.pushKV("finalized_block_evm",
                          EvmHex(finalized.block_hash));
            result.pushKV("withdrawal_leaf", EvmHex(proof->leaf));
            result.pushKV("withdrawal_root", EvmHex(proof->root));
            UniValue path{UniValue::VARR};
            for (const uint256& sibling : proof->path) {
                path.push_back(EvmHex(sibling));
            }
            result.pushKV("path", std::move(path));
            result.pushKV("vault",
                          EvmHex(consensus.busd_bridge->asset.vault_address));
            result.pushKV("ethereum_chain_id",
                          consensus.busd_bridge->asset.origin_chain_id);
            result.pushKV("calldata", EvmHex(proof->release_calldata));
            result.pushKV("private_key_required_by_rpc", false);
            result.pushKV("gas_payer", "permissionless Ethereum submitter");
            return result;
        },
    };
}

// ------------------------------------------------------------------------
// Fresh finality lineage (bridge V2 stage S3, regtest-only knob): status,
// Verifier V2 calldata export and the hidden vote relay. Every value
// consumed by Ethereum is "0x"-prefixed raw (EVM-order) bytes, as in
// getbridgefinalityproof; B3 block hashes without an _evm suffix are in
// ordinary display order.

namespace {

std::optional<uint256> FreshLineageChainDomain(const Consensus::Params& consensus)
{
    if (!consensus.legacy_final_hash) return std::nullopt;
    return modern::ModernChainDomain(consensus.hashGenesisBlock, *consensus.legacy_final_hash);
}

void EnsureFreshLineageConfigured(const Consensus::Params& consensus)
{
    if (!consensus.fresh_lineage || !consensus.modern_pos) {
        throw JSONRPCError(RPC_MISC_ERROR,
                           "The fresh finality lineage is not configured on this chain "
                           "(regtest-only -b3freshlineageheight)");
    }
}

/** Bring the live bridge index (when its rules are active at the tip) and the
 *  live finality tracker to the active tip; nullptr when unavailable. */
node::FinalityTracker* SyncFinalityAtTip(Chainstate& chainstate, const Consensus::Params& consensus,
                                         const node::BridgeStateIndex*& bridge_index)
    EXCLUSIVE_LOCKS_REQUIRED(::cs_main)
{
    bridge_index = nullptr;
    const CBlockIndex* tip{chainstate.m_chain.Tip()};
    if (!tip) return nullptr;
    if (Consensus::BridgeRulesActive(tip->nHeight, consensus)) {
        node::BridgeStateTracker& bridge{chainstate.ModernBridgeState()};
        if (!bridge.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *tip)) return nullptr;
        bridge_index = &bridge.Index();
    }
    node::FinalityTracker& tracker{chainstate.ModernFinality()};
    if (!tracker.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *tip, bridge_index)) return nullptr;
    return &tracker;
}

std::vector<RPCResult> FreshSetHeaderDoc()
{
    return {
        {RPCResult::Type::NUM, "epoch", "Fresh-lineage epoch stamped in the header"},
        {RPCResult::Type::NUM, "ruleset_version", "Always 2 (V1's 110-byte header layout)"},
        {RPCResult::Type::NUM, "validator_count", "Committee member count"},
        {RPCResult::Type::NUM, "total_weight", "Whole modern B3"},
        {RPCResult::Type::NUM, "quorum_weight", "Required signed weight, floor(2W/3)+1"},
        {RPCResult::Type::STR_HEX, "aggregate_pubkey", "Compressed aggregate BLS public key"},
        {RPCResult::Type::STR_HEX, "members_root", "Depth-13 ordered member-tree root"},
        {RPCResult::Type::STR_HEX, "set_hash", "keccak256(encoded_header)"},
        {RPCResult::Type::STR_HEX, "encoded_header", "Canonical 110-byte header"},
    };
}

UniValue FreshSetHeaderToJSON(const modern::ValidatorSetHeader& header, const uint256& set_hash)
{
    UniValue out{UniValue::VOBJ};
    out.pushKV("epoch", header.epoch);
    out.pushKV("ruleset_version", header.ruleset_version);
    out.pushKV("validator_count", header.validator_count);
    out.pushKV("total_weight", header.total_weight);
    out.pushKV("quorum_weight", header.quorum_weight);
    out.pushKV("aggregate_pubkey", EvmHex(header.aggregate_pubkey));
    out.pushKV("members_root", EvmHex(header.members_root));
    out.pushKV("set_hash", EvmHex(set_hash));
    out.pushKV("encoded_header", EvmHex(header.Encode()));
    return out;
}

UniValue FreshHistoryPathToJSON(const modern::FinalityHistoryPathV2& path)
{
    UniValue out{UniValue::VARR};
    for (const uint256& sibling : path) out.push_back(EvmHex(sibling));
    return out;
}

struct FreshCertificateContext {
    node::FreshLineageRelayArtifacts artifacts;
    int inclusion_height{-1};
    uint256 inclusion_hash{};
    int genesis_height{-1};
    uint256 genesis_block_hash{};
    int prev_height{-1};
    uint256 prev_block_hash{};
    uint256 digest{};
    uint256 cert_id{};
};

/** Reconstruct the exact parent-derived fresh-lineage state for a historical
 *  block, re-judge its type-11 record and build the Verifier V2 artifacts
 *  (the fresh counterpart of BuildBridgeCertificateContext). */
std::optional<FreshCertificateContext> BuildFreshCertificateContext(
    Chainstate& chainstate, const Consensus::Params& consensus, const CBlockIndex& inclusion,
    const std::optional<uint64_t> requested_prev_index, std::string& error) EXCLUSIVE_LOCKS_REQUIRED(::cs_main)
{
    auto fail{[&](std::string message) -> std::optional<FreshCertificateContext> {
        error = std::move(message);
        return std::nullopt;
    }};
    if (!consensus.fresh_lineage || !consensus.modern_pos) return fail("fresh finality lineage is not configured");
    const Consensus::FreshLineageParams& fl{*consensus.fresh_lineage};
    const int interval{consensus.modern_pos->checkpoint_interval};
    if (!inclusion.pprev || chainstate.m_chain[inclusion.nHeight] != &inclusion) {
        return fail("certificate block is not on the active chain");
    }
    const auto chain_domain{FreshLineageChainDomain(consensus)};
    if (!chain_domain) return fail("the finality chain domain is not pinned");
    if (inclusion.nHeight < fl.activation_height) {
        return fail("certificate block is below the fresh lineage activation height");
    }

    CBlock block;
    if (!chainstate.m_blockman.ReadBlock(block, inclusion)) {
        return fail("certificate block data is unavailable (possibly pruned)");
    }
    if (block.vtx.empty()) return fail("certificate block has no coinbase");

    // Replay the public indexes to the inclusion parent (as for V1): old
    // certificates stay reproducible after their committees leave the
    // retained window, and a block from another fork is rejected.
    node::BridgeStateTracker bridge_history;
    const node::BridgeStateIndex* bridge_index{nullptr};
    if (Consensus::BridgeRulesActive(inclusion.pprev->nHeight, consensus)) {
        if (!bridge_history.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *inclusion.pprev)) {
            return fail("historical bridge state is unavailable at certificate parent");
        }
        bridge_index = &bridge_history.Index();
    }
    node::FinalityTracker finality_history;
    if (!finality_history.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *inclusion.pprev,
                               bridge_index)) {
        return fail("historical finality state is unavailable at certificate parent");
    }
    const node::FinalityTracker::State projected{finality_history.Projected(inclusion.nHeight, consensus)};
    if (!projected.fresh || !projected.fresh->bootstrapped) {
        return fail("the fresh lineage is not bootstrapped at the certificate block");
    }
    const node::FreshLineageState& fresh{*projected.fresh};
    std::optional<modern::FinalityCertificateV2Record> record;
    if (!modern::MatchFinalityCertificateV2ForEpoch(
            *block.vtx.at(0), [&fresh](const uint64_t epoch) { return fresh.SetSize(epoch); }, record, error)) {
        return std::nullopt;
    }
    if (!record) return fail("selected block contains no fresh-lineage certificate");
    if (!finality_history.CheckBlockCertificate(block, inclusion, consensus, error, bridge_index)) {
        return std::nullopt;
    }
    const modern::FinalizedBlockV2& fb{record->finalized_block};
    const auto signing{fresh.SetForEpoch(fb.epoch)};
    const auto successor{fb.epoch == fresh.epoch ? fresh.next : fresh.current};
    if (!signing || !successor) return fail("certificate signing or successor committee is unavailable");

    // History leaves 0..k-1 of this chain (leaf i at G + i * interval).
    const uint64_t k{fb.checkpoint_index};
    std::vector<uint256> leaves;
    leaves.reserve(k);
    for (uint64_t i{0}; i < k; ++i) {
        const int64_t h{int64_t{fresh.genesis_height} + static_cast<int64_t>(i) * interval};
        const CBlockIndex* ancestor{h <= inclusion.nHeight ? inclusion.GetAncestor(static_cast<int>(h)) : nullptr};
        if (!ancestor) return fail("a checkpoint history block is unavailable");
        leaves.push_back(modern::FinalityHistoryLeaf(static_cast<uint64_t>(h), ancestor->GetBlockHash()));
    }
    // The verifier's latest accepted checkpoint, by default the previous
    // fresh-finalized checkpoint of this chain (index 0 = GENESIS_HEIGHT).
    const uint64_t prev_index{requested_prev_index.value_or(fresh.finalized ? fresh.finalized->checkpoint_index : 0)};
    if (prev_index >= k) {
        return fail(strprintf("prev_index %u must be below the certificate's checkpoint index %u", prev_index, k));
    }
    auto artifacts{node::BuildFreshLineageRelayArtifacts(*chain_domain, fb, record->certificate, *signing,
                                                         *successor, leaves, prev_index, error)};
    if (!artifacts) return std::nullopt;

    FreshCertificateContext out;
    out.artifacts = std::move(*artifacts);
    out.inclusion_height = inclusion.nHeight;
    out.inclusion_hash = inclusion.GetBlockHash();
    out.genesis_height = fresh.genesis_height;
    out.genesis_block_hash = fresh.genesis_block_hash;
    out.prev_height = fresh.genesis_height + static_cast<int>(prev_index) * interval;
    out.prev_block_hash = inclusion.GetAncestor(out.prev_height)->GetBlockHash();
    out.digest = modern::FinalityDigestV2(*chain_domain, fb);
    out.cert_id = modern::FinalityCertIdV2(fb);
    error.clear();
    return out;
}

} // namespace

static RPCHelpMan getfinalitylineage()
{
    return RPCHelpMan{
        "getfinalitylineage",
        "B3 fresh finality lineage (digest V2) status for the active chain: configuration, lineage id,\n"
        "genesis checkpoint R_f-1, committee headers by fresh epoch, the finalized V2 checkpoint and the\n"
        "checkpoint-history frontier. Configured only by the regtest-only -b3freshlineageheight knob;\n"
        "otherwise only configured=false is returned. Ethereum-facing values are 0x-prefixed EVM-order\n"
        "bytes; block hashes without an _evm suffix are in ordinary B3 display order.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "",
                  {
                      {RPCResult::Type::BOOL, "configured", "Whether this chain configures a fresh finality lineage"},
                      {RPCResult::Type::BOOL, "staging_signer", /*optional=*/true, "Whether the V1 single-vote signer also signs digest V2 (regtest staging): with the V1 binding keys, or in key mode (-b3freshkeyheight, fresh_keys present) only with this node's fresh per-epoch keys"},
                      {RPCResult::Type::NUM, "activation_height", /*optional=*/true, "R_f, the first block that can carry a fresh-lineage certificate"},
                      {RPCResult::Type::NUM, "genesis_height", /*optional=*/true, "GENESIS_HEIGHT = R_f-1, history leaf 0"},
                      {RPCResult::Type::NUM, "max_epoch_extension", /*optional=*/true, "Blocks a fresh epoch may run past E before the lineage breaks"},
                      {RPCResult::Type::NUM, "checkpoint_interval", /*optional=*/true, "Checkpoint grid spacing"},
                      {RPCResult::Type::STR_HEX, "chain_domain", /*optional=*/true, "B3 modern chain domain"},
                      {RPCResult::Type::NUM, "tip_height", /*optional=*/true, "Active tip height"},
                      {RPCResult::Type::BOOL, "state_available", /*optional=*/true, "Whether the finality state could be derived at the tip"},
                      {RPCResult::Type::BOOL, "bootstrapped", /*optional=*/true, "Whether Set'_0 exists on this chain"},
                      {RPCResult::Type::STR_HEX, "genesis_block_hash", /*optional=*/true, "Block hash at R_f-1 (display order)"},
                      {RPCResult::Type::STR_HEX, "genesis_block_hash_evm", /*optional=*/true, "Block hash at R_f-1 as signed (raw bytes)"},
                      {RPCResult::Type::STR_HEX, "genesis_leaf", /*optional=*/true, "historyLeaf(R_f-1, its hash)"},
                      {RPCResult::Type::STR_HEX, "lineage_id", /*optional=*/true, "TaggedHash(\"B3/FINALITY/LINEAGE/V2\", chain_domain || R_f-1 || hash || genesis_set_hash)"},
                      {RPCResult::Type::STR_HEX, "genesis_set_hash", /*optional=*/true, "setHash(Set'_0)"},
                      {RPCResult::Type::NUM, "epoch", /*optional=*/true, "Current fresh-lineage epoch"},
                      {RPCResult::Type::ARR, "epoch_starts", /*optional=*/true, "First height of every fresh epoch",
                       {{RPCResult::Type::NUM, "", "Epoch start height"}}},
                      {RPCResult::Type::BOOL, "handover_certified", /*optional=*/true, "Whether the current epoch's handover certificate is included"},
                      {RPCResult::Type::BOOL, "lineage_broken", /*optional=*/true, "Whether the lineage broke for good (no further V2 certificate is valid)"},
                      {RPCResult::Type::NUM, "break_height", /*optional=*/true, "First height at which the current epoch breaks without a handover"},
                      {RPCResult::Type::OBJ, "genesis_set", /*optional=*/true, "Set'_0 (epoch 0)", FreshSetHeaderDoc()},
                      {RPCResult::Type::OBJ, "previous_set", /*optional=*/true, "Set'_{epoch-1}", FreshSetHeaderDoc()},
                      {RPCResult::Type::OBJ, "current_set", /*optional=*/true, "Set'_epoch", FreshSetHeaderDoc()},
                      {RPCResult::Type::OBJ, "next_set", /*optional=*/true, "Set'_{epoch+1}", FreshSetHeaderDoc()},
                      {RPCResult::Type::OBJ, "finalized", /*optional=*/true, "The latest fresh-finalized checkpoint",
                       {
                           {RPCResult::Type::NUM, "height", "Certified height"},
                           {RPCResult::Type::STR_HEX, "block_hash", "Certified hash (display order)"},
                           {RPCResult::Type::STR_HEX, "block_hash_evm", "Certified hash as signed (raw bytes)"},
                           {RPCResult::Type::NUM, "epoch", "Signing epoch"},
                           {RPCResult::Type::NUM, "checkpoint_index", "History index"},
                           {RPCResult::Type::STR_HEX, "checkpoint_history_root", "Root over history leaves 0..checkpoint_index-1"},
                           {RPCResult::Type::STR_HEX, "cert_id", "keccak256(FinalizedBlockV2)"},
                           {RPCResult::Type::NUM, "certified_at", "Height of the block that carried the certificate"},
                       }},
                      {RPCResult::Type::OBJ, "history", /*optional=*/true, "Checkpoint-history frontier at the tip",
                       {
                           {RPCResult::Type::NUM, "checkpoint_count", "Grid checkpoints from R_f-1 through the tip (history leaves 0..count-1)"},
                           {RPCResult::Type::NUM, "last_checkpoint_height", "Height of leaf checkpoint_count-1"},
                           {RPCResult::Type::STR_HEX, "root", "Depth-32 root over leaves 0..checkpoint_count-1"},
                           {RPCResult::Type::NUM, "finalized_leaf_count", "Leaves held by the consensus accumulator (through the finalized index)"},
                       }},
                      {RPCResult::Type::NUM, "pool_checkpoints", /*optional=*/true, "Checkpoints tracked by the local fresh-lineage vote pool (finalized ones are reclaimed on the next submission, as in the V1 pool)"},
                      {RPCResult::Type::OBJ, "local_signer", /*optional=*/true, "Node-local staging signer status, present once this node's finality signer ran a fresh-lineage pass (the staking status reports the V1 signer only; fresh votes travel over the P2P message finsigv2, and the hidden getfinalitylineagevotes / submitfinalitylineagevote remain for drills)",
                       {
                           {RPCResult::Type::NUM, "last_signed_height", "Anti-repeat watermark: the highest fresh checkpoint this node's signer recorded, or -1"},
                           {RPCResult::Type::STR, "last_error", "Why fresh-lineage signing is currently disabled (absent journal, orphan lock, journal failure; in key mode also an unreadable fresh key store or a current seat without a held key), or empty"},
                           {RPCResult::Type::ARR, "fresh_keys", /*optional=*/true, "Key mode only: the signer's fresh keys (its fresh key store's records, in creation order)",
                            {{RPCResult::Type::OBJ, "", "",
                              {
                                  {RPCResult::Type::NUM, "epoch", /*optional=*/true, "Target fresh epoch (absent for an offline key the chain has not bound)"},
                                  {RPCResult::Type::STR_HEX, "bls_pubkey", "BLS public key"},
                                  {RPCResult::Type::BOOL, "held", "Whether the signer still holds the secret (false once erased)"},
                                  {RPCResult::Type::ARR, "seated_epochs", "Retained committees (epoch-2 .. epoch+1) that seat this validator on this key",
                                   {{RPCResult::Type::NUM, "", "Fresh epoch"}}},
                              }}}},
                           {RPCResult::Type::ARR, "missing_seats", /*optional=*/true, "Key mode only: seats of this validator in Set'_{epoch-1}, Set'_epoch and Set'_{epoch+1} without a held key",
                            {{RPCResult::Type::OBJ, "", "",
                              {
                                  {RPCResult::Type::NUM, "epoch", "Fresh epoch of the committee"},
                                  {RPCResult::Type::STR_HEX, "bls_pubkey", "The seated key"},
                              }}}},
                           {RPCResult::Type::ARR, "alerts", /*optional=*/true, "Key mode only: chain bindings of this validator the signer's store does not hold, held keys claimed first by another binding, and void seats",
                            {{RPCResult::Type::STR, "", "Alert"}}},
                       }},
                      {RPCResult::Type::OBJ, "fresh_keys", /*optional=*/true, "B-37 per-epoch committee keys, present only in key mode (regtest-only -b3freshkeyheight)",
                       {
                           {RPCResult::Type::NUM, "key_height", "R_key, the first height that accepts a fresh binding"},
                           {RPCResult::Type::BOOL, "state_available", "Whether the fresh key index could be derived at the tip"},
                           {RPCResult::Type::STR, "next_binding_window", "open, not-active (below R_key) or lineage-unavailable (from R_f without an intact lineage): the window of the next block"},
                           {RPCResult::Type::NUM, "next_binding_epoch", /*optional=*/true, "The one target epoch a binding included in the next block counts for (0 from R_key to R_f-1, then epoch+2)"},
                           {RPCResult::Type::NUM, "window_start", /*optional=*/true, "First height of that window"},
                           {RPCResult::Type::ARR, "bindings", "Fresh bindings naming epoch-2 or later (every epoch before the lineage), each the first claim of its key; ordered by validator, epoch, height",
                            {{RPCResult::Type::OBJ, "", "",
                              {
                                  {RPCResult::Type::STR_HEX, "validator_key", "x-only validator key"},
                                  {RPCResult::Type::NUM, "epoch", "Target fresh epoch"},
                                  {RPCResult::Type::STR_HEX, "bls_pubkey", "Bound BLS public key"},
                                  {RPCResult::Type::NUM, "height", "Including block"},
                                  {RPCResult::Type::BOOL, "counted", "Included inside the window that counts its epoch"},
                                  {RPCResult::Type::BOOL, "void", "Two or more counted bindings of this validator name this epoch: no seat for it"},
                              }}}},
                           {RPCResult::Type::ARR, "committees", "Set'_{epoch-1}, Set'_epoch and Set'_{epoch+1} on their fresh keys (empty before the lineage)",
                            {{RPCResult::Type::OBJ, "", "",
                              {
                                  {RPCResult::Type::NUM, "epoch", "Fresh epoch"},
                                  {RPCResult::Type::ARR, "members", "Seated members in committee order",
                                   {{RPCResult::Type::OBJ, "", "",
                                     {
                                         {RPCResult::Type::STR_HEX, "validator_key", "x-only validator key"},
                                         {RPCResult::Type::STR_HEX, "bls_pubkey", "Fresh BLS public key of the seat"},
                                         {RPCResult::Type::NUM, "weight", "Whole modern B3"},
                                     }}}},
                              }}}},
                       }},
                  }},
        RPCExamples{HelpExampleCli("getfinalitylineage", "") + HelpExampleRpc("getfinalitylineage", "")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            UniValue result{UniValue::VOBJ};
            const bool configured{consensus.fresh_lineage.has_value() && consensus.modern_pos.has_value()};
            result.pushKV("configured", configured);
            if (!configured) return result;
            const Consensus::FreshLineageParams& fl{*consensus.fresh_lineage};
            const int interval{consensus.modern_pos->checkpoint_interval};
            result.pushKV("staging_signer", fl.staging_signer);
            result.pushKV("activation_height", fl.activation_height);
            result.pushKV("genesis_height", fl.GenesisHeight());
            result.pushKV("max_epoch_extension", fl.max_epoch_extension);
            result.pushKV("checkpoint_interval", interval);
            if (const auto domain{FreshLineageChainDomain(consensus)}) result.pushKV("chain_domain", EvmHex(*domain));

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            result.pushKV("tip_height", tip ? tip->nHeight : -1);
            const node::BridgeStateIndex* bridge_index{nullptr};
            const node::FinalityTracker* tracker{SyncFinalityAtTip(chainstate, consensus, bridge_index)};
            result.pushKV("state_available", tracker != nullptr);
            if (tracker) {
                const std::optional<node::FreshLineageState>& fresh{tracker->Current().fresh};
                result.pushKV("bootstrapped", fresh.has_value() && fresh->bootstrapped);
                if (fresh) {
                    result.pushKV("genesis_block_hash", fresh->genesis_block_hash.GetHex());
                    result.pushKV("genesis_block_hash_evm", EvmHex(fresh->genesis_block_hash));
                    result.pushKV("genesis_leaf",
                                  EvmHex(modern::FinalityHistoryLeaf(static_cast<uint64_t>(fresh->genesis_height),
                                                                     fresh->genesis_block_hash)));
                }
                if (fresh && fresh->bootstrapped) {
                    result.pushKV("lineage_id", EvmHex(fresh->lineage_id));
                    if (fresh->genesis) result.pushKV("genesis_set_hash", EvmHex(fresh->genesis->set_hash));
                    result.pushKV("epoch", fresh->epoch);
                    UniValue starts{UniValue::VARR};
                    for (const int start : fresh->epoch_starts) starts.push_back(start);
                    result.pushKV("epoch_starts", std::move(starts));
                    result.pushKV("handover_certified", fresh->handover_certified);
                    result.pushKV("lineage_broken", fresh->lineage_broken);
                    if (!fresh->epoch_starts.empty()) {
                        result.pushKV("break_height", int64_t{fresh->epoch_starts.back()} +
                                                          consensus.modern_pos->finality_epoch_blocks +
                                                          fl.max_epoch_extension);
                    }
                    const auto push_set{[&result](const std::string& key,
                                                  const std::shared_ptr<const node::FreshLineageSet>& set) {
                        if (set) result.pushKV(key, FreshSetHeaderToJSON(set->header, set->set_hash));
                    }};
                    push_set("genesis_set", fresh->genesis);
                    push_set("previous_set", fresh->previous);
                    push_set("current_set", fresh->current);
                    push_set("next_set", fresh->next);
                    if (fresh->finalized) {
                        const node::FreshFinalizedCheckpoint& f{*fresh->finalized};
                        UniValue fin{UniValue::VOBJ};
                        fin.pushKV("height", f.height);
                        fin.pushKV("block_hash", f.block_hash.GetHex());
                        fin.pushKV("block_hash_evm", EvmHex(f.block_hash));
                        fin.pushKV("epoch", f.epoch);
                        fin.pushKV("checkpoint_index", f.checkpoint_index);
                        fin.pushKV("checkpoint_history_root", EvmHex(f.history_root));
                        fin.pushKV("cert_id", EvmHex(f.cert_id));
                        fin.pushKV("certified_at", f.certified_at);
                        result.pushKV("finalized", std::move(fin));
                    }
                    if (tip && tip->nHeight >= fresh->genesis_height && interval > 0) {
                        const uint64_t count{static_cast<uint64_t>((tip->nHeight - fresh->genesis_height) / interval) + 1};
                        const auto hash_at{[&chainstate](const int h) -> std::optional<uint256> {
                            const CBlockIndex* index{chainstate.m_chain[h]};
                            if (!index) return std::nullopt;
                            return index->GetBlockHash();
                        }};
                        if (const auto root{node::FreshHistoryRootAt(*fresh, count, hash_at, interval)}) {
                            UniValue history{UniValue::VOBJ};
                            history.pushKV("checkpoint_count", count);
                            history.pushKV("last_checkpoint_height",
                                           fresh->genesis_height + static_cast<int>(count - 1) * interval);
                            history.pushKV("root", EvmHex(*root));
                            history.pushKV("finalized_leaf_count", fresh->history.count);
                            result.pushKV("history", std::move(history));
                        }
                    }
                }
            }
            const node::FreshLineageSignaturePool& fresh_pool{chainstate.FinalitySignatures().Fresh()};
            result.pushKV("pool_checkpoints", static_cast<uint64_t>(fresh_pool.TrackedCheckpoints()));
            const bool key_mode{node::FreshKeyModeConfigured(consensus)};
            if (const auto& signer{fresh_pool.LocalSigner()}) {
                UniValue local{UniValue::VOBJ};
                local.pushKV("last_signed_height", signer->last_signed_height);
                local.pushKV("last_error", signer->last_error);
                if (key_mode) {
                    UniValue keys{UniValue::VARR};
                    for (const node::FreshSignerKeyEntry& key : signer->fresh_keys) {
                        UniValue entry{UniValue::VOBJ};
                        if (key.epoch) entry.pushKV("epoch", *key.epoch);
                        entry.pushKV("bls_pubkey", HexStr(key.bls_pubkey));
                        entry.pushKV("held", key.held);
                        UniValue seated{UniValue::VARR};
                        for (const uint64_t e : key.seated_epochs) seated.push_back(e);
                        entry.pushKV("seated_epochs", std::move(seated));
                        keys.push_back(std::move(entry));
                    }
                    local.pushKV("fresh_keys", std::move(keys));
                    UniValue missing{UniValue::VARR};
                    for (const node::FreshMissingSeat& seat : signer->missing_seats) {
                        UniValue entry{UniValue::VOBJ};
                        entry.pushKV("epoch", seat.epoch);
                        entry.pushKV("bls_pubkey", HexStr(seat.bls_pubkey));
                        missing.push_back(std::move(entry));
                    }
                    local.pushKV("missing_seats", std::move(missing));
                    UniValue alerts{UniValue::VARR};
                    for (const std::string& alert : signer->alerts) alerts.push_back(alert);
                    local.pushKV("alerts", std::move(alerts));
                }
                result.pushKV("local_signer", std::move(local));
            }
            if (key_mode) {
                // B-37 key status (FreshKeyStatusAt reports only the
                // configuration when the tracker could not be synced).
                const node::FreshKeyChainStatus status{node::FreshKeyStatusAt(
                    chainstate.ModernFinality(), chainstate.m_chain, consensus, /*validator_key=*/std::nullopt)};
                UniValue keys{UniValue::VOBJ};
                keys.pushKV("key_height", status.key_height.value_or(-1));
                keys.pushKV("state_available", status.available);
                keys.pushKV("next_binding_window", node::FreshBindingWindowStatusName(status.window_status));
                if (status.next_binding_epoch) keys.pushKV("next_binding_epoch", *status.next_binding_epoch);
                if (status.window_start) keys.pushKV("window_start", *status.window_start);
                UniValue bindings{UniValue::VARR};
                for (const node::FreshKeyChainStatus::Binding& binding : status.bindings) {
                    UniValue entry{UniValue::VOBJ};
                    entry.pushKV("validator_key", HexStr(binding.validator_key));
                    entry.pushKV("epoch", binding.epoch);
                    entry.pushKV("bls_pubkey", HexStr(binding.bls_pubkey));
                    entry.pushKV("height", binding.height);
                    entry.pushKV("counted", binding.counted);
                    entry.pushKV("void", binding.voided);
                    bindings.push_back(std::move(entry));
                }
                keys.pushKV("bindings", std::move(bindings));
                UniValue committees{UniValue::VARR};
                for (size_t i{0}; i < status.seats.size();) {
                    const uint64_t epoch{status.seats[i].epoch};
                    UniValue members{UniValue::VARR};
                    for (; i < status.seats.size() && status.seats[i].epoch == epoch; ++i) {
                        const node::FreshKeyChainStatus::Seat& seat{status.seats[i]};
                        UniValue member{UniValue::VOBJ};
                        member.pushKV("validator_key", HexStr(seat.validator_key));
                        member.pushKV("bls_pubkey", HexStr(seat.bls_pubkey));
                        member.pushKV("weight", seat.weight);
                        members.push_back(std::move(member));
                    }
                    UniValue committee{UniValue::VOBJ};
                    committee.pushKV("epoch", epoch);
                    committee.pushKV("members", std::move(members));
                    committees.push_back(std::move(committee));
                }
                keys.pushKV("committees", std::move(committees));
                result.pushKV("fresh_keys", std::move(keys));
            }
            return result;
        },
    };
}

static RPCHelpMan getfinalitylineagecertificate()
{
    return RPCHelpMan{
        "getfinalitylineagecertificate",
        "Export the fresh-lineage (digest V2) certificate carried by an active-chain block as the exact\n"
        "permissionless B3FinalityVerifierV2.submitCertificate calldata, with the finalized block V2\n"
        "fields, both ruleset-2 set headers, the BLS proof witness and the checkpoint-history paths.\n"
        "Historical state is reconstructed from validated block data; pruned, non-active, malformed or\n"
        "mismatched certificates fail closed. Configured only by the regtest-only -b3freshlineageheight\n"
        "knob. This RPC handles no Ethereum private key.\n",
        {
            {"hash_or_height", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "Active-chain block whose coinbase carries the fresh-lineage certificate",
             RPCArgOptions{.skip_type_check = true, .type_str = {"", "string or numeric"}}},
            {"prev_index", RPCArg::Type::NUM,
             RPCArg::DefaultHint{"the previous fresh-finalized checkpoint index on this chain, or 0"},
             "History index of the verifier's latest accepted checkpoint, placed by ancestry_path "
             "(below checkpoint_index; 0 is R_f-1)"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Verifier V2 relay artifacts",
                  {
                      {RPCResult::Type::NUM, "inclusion_height", "B3 certificate inclusion height"},
                      {RPCResult::Type::STR_HEX, "inclusion_block", "Inclusion hash (display order)"},
                      {RPCResult::Type::STR_HEX, "inclusion_block_evm", "Inclusion hash (raw bytes)"},
                      {RPCResult::Type::STR_HEX, "lineage_id", "FinalizedBlockV2.lineageId"},
                      {RPCResult::Type::NUM, "height", "FinalizedBlockV2.height, the certified checkpoint"},
                      {RPCResult::Type::STR_HEX, "block_hash", "Certified hash (display order)"},
                      {RPCResult::Type::STR_HEX, "block_hash_evm", "FinalizedBlockV2.blockHash (raw bytes)"},
                      {RPCResult::Type::STR_HEX, "withdrawal_root", "FinalizedBlockV2.withdrawalRoot"},
                      {RPCResult::Type::STR_HEX, "validator_set_hash", "FinalizedBlockV2.validatorSetHash (successor set hash)"},
                      {RPCResult::Type::NUM, "epoch", "FinalizedBlockV2.epoch (signing epoch)"},
                      {RPCResult::Type::NUM, "checkpoint_index", "FinalizedBlockV2.checkpointIndex"},
                      {RPCResult::Type::STR_HEX, "checkpoint_history_root", "FinalizedBlockV2.checkpointHistoryRoot"},
                      {RPCResult::Type::NUM, "bridge_flags", "FinalizedBlockV2.bridgeFlags"},
                      {RPCResult::Type::STR_HEX, "encoded", "The 185-byte FinalizedBlockV2"},
                      {RPCResult::Type::STR_HEX, "digest_v2", "TaggedHash(\"B3/FINALITY/V2\", chain_domain || encoded), the BLS message"},
                      {RPCResult::Type::STR_HEX, "cert_id", "keccak256(encoded)"},
                      {RPCResult::Type::OBJ, "signing_set", "SetHeader signingSet", FreshSetHeaderDoc()},
                      {RPCResult::Type::OBJ, "successor_set", "SetHeader successor", FreshSetHeaderDoc()},
                      {RPCResult::Type::NUM, "validator_count", "Signing-committee member count"},
                      {RPCResult::Type::STR_HEX, "signer_bitmap", "LSB-first signer bitmap"},
                      {RPCResult::Type::NUM, "signer_count", "Bitmap signer count"},
                      {RPCResult::Type::NUM, "signed_weight", "Signed weight in whole modern B3"},
                      {RPCResult::Type::ARR, "absent_indices", "Non-signer indices carried as membership witnesses",
                       {{RPCResult::Type::NUM, "", "Absent member index"}}},
                      {RPCResult::Type::STR_HEX, "proof", "ABI-encoded BlsDigestProver proof"},
                      {RPCResult::Type::OBJ, "history", "Checkpoint-history paths under checkpoint_history_root",
                       {
                           {RPCResult::Type::NUM, "prev_index", "Index placed by ancestry_path"},
                           {RPCResult::Type::NUM, "prev_height", "Checkpoint height of prev_index"},
                           {RPCResult::Type::STR_HEX, "prev_block_hash", "Hash at prev_height (display order)"},
                           {RPCResult::Type::STR_HEX, "prev_block_hash_evm", "Hash at prev_height (raw bytes)"},
                           {RPCResult::Type::STR_HEX, "prev_leaf", "historyLeaf(prev_height, prev_block_hash_evm)"},
                           {RPCResult::Type::ARR, "ancestry_path", "bytes32[32] ancestryPath (leaf level first)",
                            {{RPCResult::Type::STR_HEX, "", "Sibling"}}},
                           {RPCResult::Type::NUM, "genesis_height", "R_f-1, history index 0"},
                           {RPCResult::Type::STR_HEX, "genesis_leaf", "historyLeaf(R_f-1, its hash)"},
                           {RPCResult::Type::ARR, "leaf0_path", "Path of the genesis leaf (index 0), the K_OF_N bootstrap's leaf0Path",
                            {{RPCResult::Type::STR_HEX, "", "Sibling"}}},
                       }},
                      {RPCResult::Type::STR, "function", "Solidity signature of the encoded call"},
                      {RPCResult::Type::STR_HEX, "calldata", "Exact B3FinalityVerifierV2.submitCertificate calldata"},
                      {RPCResult::Type::BOOL, "private_key_required_by_rpc", "Always false"},
                      {RPCResult::Type::STR, "abi_note", "How the calldata is assembled"},
                  }},
        RPCExamples{HelpExampleCli("getfinalitylineagecertificate", "272") +
                    HelpExampleCli("getfinalitylineagecertificate", "272 1")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            EnsureFreshLineageConfigured(consensus);
            std::optional<uint64_t> prev_index;
            if (!request.params[1].isNull()) {
                const int64_t raw{request.params[1].getInt<int64_t>()};
                if (raw < 0) throw JSONRPCError(RPC_INVALID_PARAMETER, "prev_index must be nonnegative");
                prev_index = static_cast<uint64_t>(raw);
            }
            const CBlockIndex* inclusion{ParseHashOrHeight(request.params[0], chainman)};
            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            if (!inclusion || chainstate.m_chain[inclusion->nHeight] != inclusion) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Certificate block is not on the active chain");
            }
            std::string error;
            const auto context{BuildFreshCertificateContext(chainstate, consensus, *inclusion, prev_index, error)};
            if (!context) throw JSONRPCError(RPC_MISC_ERROR, error);
            const node::FreshLineageRelayArtifacts& a{context->artifacts};
            const modern::FinalizedBlockV2& fb{a.fb};

            UniValue result{UniValue::VOBJ};
            result.pushKV("inclusion_height", context->inclusion_height);
            result.pushKV("inclusion_block", context->inclusion_hash.GetHex());
            result.pushKV("inclusion_block_evm", EvmHex(context->inclusion_hash));
            result.pushKV("lineage_id", EvmHex(fb.lineage_id));
            result.pushKV("height", fb.height);
            result.pushKV("block_hash", fb.block_hash.GetHex());
            result.pushKV("block_hash_evm", EvmHex(fb.block_hash));
            result.pushKV("withdrawal_root", EvmHex(fb.withdrawal_root));
            result.pushKV("validator_set_hash", EvmHex(fb.validator_set_hash));
            result.pushKV("epoch", fb.epoch);
            result.pushKV("checkpoint_index", fb.checkpoint_index);
            result.pushKV("checkpoint_history_root", EvmHex(fb.checkpoint_history_root));
            result.pushKV("bridge_flags", fb.bridge_flags);
            result.pushKV("encoded", EvmHex(fb.Encode()));
            result.pushKV("digest_v2", EvmHex(context->digest));
            result.pushKV("cert_id", EvmHex(context->cert_id));
            result.pushKV("signing_set", FreshSetHeaderToJSON(a.signing_header, a.signing_set_hash));
            result.pushKV("successor_set", FreshSetHeaderToJSON(a.successor_header, a.successor_set_hash));
            result.pushKV("validator_count", a.signing_header.validator_count);
            result.pushKV("signer_bitmap", EvmHex(a.bitmap));
            result.pushKV("signer_count", a.signer_count);
            result.pushKV("signed_weight", a.signed_weight);
            UniValue absent{UniValue::VARR};
            for (const bridge::BootstrapAbsentWitness& witness : a.absent) absent.push_back(witness.index);
            result.pushKV("absent_indices", std::move(absent));
            result.pushKV("proof", EvmHex(a.proof_abi));
            UniValue history{UniValue::VOBJ};
            history.pushKV("prev_index", a.prev_index);
            history.pushKV("prev_height", context->prev_height);
            history.pushKV("prev_block_hash", context->prev_block_hash.GetHex());
            history.pushKV("prev_block_hash_evm", EvmHex(context->prev_block_hash));
            history.pushKV("prev_leaf", EvmHex(a.prev_leaf));
            history.pushKV("ancestry_path", FreshHistoryPathToJSON(a.ancestry_path));
            history.pushKV("genesis_height", context->genesis_height);
            history.pushKV("genesis_leaf", EvmHex(a.leaf0));
            history.pushKV("leaf0_path", FreshHistoryPathToJSON(a.leaf0_path));
            result.pushKV("history", std::move(history));
            result.pushKV("function", std::string{node::FRESH_SUBMIT_CERTIFICATE_SIGNATURE});
            result.pushKV("calldata", EvmHex(a.submit_calldata));
            result.pushKV("private_key_required_by_rpc", false);
            result.pushKV("abi_note",
                          "submitCertificate(fb, signingSet, successor, ancestryPath, proof) on "
                          "B3FinalityVerifierV2 (contracts spec section 3.3): 4-byte selector, a 44-word head "
                          "(9 fb words, signingSet offset, successor offset, 32 ancestryPath words, proof "
                          "offset), then both SetHeader tuples and the proof bytes. ancestry_path places "
                          "history.prev_index, which must be the verifier's latest accepted index; when the "
                          "verifier holds a different checkpoint pass its index as prev_index. "
                          "withdrawal_root is zero below the bridge V2 activation height V (and on a chain "
                          "without a bridge V2 configuration) and the V2 withdrawal-tree root from V, which is "
                          "non-zero even for the empty tree (getbridgev2info, getbridgewithdrawalproofv2); "
                          "bridge_flags is 0, except bit 0 (deposits closed for good) from the first checkpoint "
                          "at or after the block that set the sticky bridge V2 conflict (getbridgev2info.conflict).");
            return result;
        },
    };
}

// ------------------------------------------------------------------------
// Bridge V2 relayer RPCs (node changes section 11.1, first slice: one fresh
// Ethereum vault). A separate getbridgev2info keeps the V1 getbridgeinfo
// and its tests byte-for-byte unchanged. Hex conventions as for the fresh
// lineage above: Ethereum-facing values are "0x"-prefixed raw bytes, B3 ids
// and block hashes without an _evm suffix are in ordinary display order.

namespace {

const Consensus::BridgeV2Params& EnsureBridgeV2Configured(const Consensus::Params& consensus)
{
    if (!consensus.bridge_v2) {
        throw JSONRPCError(RPC_MISC_ERROR,
                           "Bridge V2 is not configured on this chain (regtest-only -b3bridgepins v2 section)");
    }
    return *consensus.bridge_v2;
}

// -- Kind 9 ETH_STATE_OBSERVATION rendering (node changes section 8.2) ------

//! Every kind 9 subject, in slot order: VERIFIER_E, RESERVE_E, TOKEN_FLAGS
//! and the B-23 successor's RESERVE_E_SUCCESSOR and TOKEN_FLAGS_SUCCESSOR
//! (node changes section 7.6). Written out in full: a list shorter than the
//! array would zero-fill, and subject 0 has no slot.
constexpr std::array<uint8_t, node::BRIDGE_V2_OBSERVATION_SUBJECTS> BRIDGE_V2_OBSERVATION_SUBJECT_LIST{
    bridge::ETH_OBSERVATION_SUBJECT_VERIFIER, bridge::ETH_OBSERVATION_SUBJECT_RESERVE,
    bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS, bridge::ETH_OBSERVATION_SUBJECT_RESERVE_SUCCESSOR,
    bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS_SUCCESSOR};
static_assert([] {
    for (size_t i{0}; i < BRIDGE_V2_OBSERVATION_SUBJECT_LIST.size(); ++i) {
        if (node::BridgeObservationSlotV2(BRIDGE_V2_OBSERVATION_SUBJECT_LIST[i]) != i) return false;
    }
    return true;
}());

//! Whether a kind 9 subject reads the B-23 successor vault v'.
bool IsSuccessorObservationSubject(const uint8_t subject)
{
    return bridge::EthObservationBaseSubject(subject) != 0 &&
           bridge::EthObservationEntryRole(subject) == Consensus::BridgeV2EntryRole::SUCCESSOR;
}

const char* ObservationSubjectName(const uint8_t subject)
{
    switch (subject) {
    case bridge::ETH_OBSERVATION_SUBJECT_VERIFIER: return "VERIFIER_E";
    case bridge::ETH_OBSERVATION_SUBJECT_RESERVE: return "RESERVE_E";
    case bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS: return "TOKEN_FLAGS";
    case bridge::ETH_OBSERVATION_SUBJECT_RESERVE_SUCCESSOR: return "RESERVE_E_SUCCESSOR";
    case bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS_SUCCESSOR: return "TOKEN_FLAGS_SUCCESSOR";
    }
    return "unknown";
}

//! The getbridgev2info "observations" key of a subject.
const char* ObservationSubjectKey(const uint8_t subject)
{
    switch (subject) {
    case bridge::ETH_OBSERVATION_SUBJECT_VERIFIER: return "verifier_e";
    case bridge::ETH_OBSERVATION_SUBJECT_RESERVE: return "reserve_e";
    case bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS: return "token_flags";
    case bridge::ETH_OBSERVATION_SUBJECT_RESERVE_SUCCESSOR: return "reserve_e_successor";
    case bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS_SUCCESSOR: return "token_flags_successor";
    }
    return "unknown";
}

const char* VerifierStatusName(const uint8_t status)
{
    switch (status) {
    case bridge::VERIFIER_STATUS_UNINITIALIZED: return "UNINITIALIZED";
    case bridge::VERIFIER_STATUS_LIVE: return "LIVE";
    case bridge::VERIFIER_STATUS_HALTED_CONFLICT: return "HALTED_CONFLICT";
    case bridge::VERIFIER_STATUS_CANCELLED: return "CANCELLED";
    }
    return "unknown";
}

const char* BridgeV2ConflictName(const uint8_t reason)
{
    switch (reason) {
    case bridge::BRIDGE_V2_CONFLICT_E5: return "E5";
    case bridge::BRIDGE_V2_CONFLICT_E8: return "E8";
    case bridge::BRIDGE_V2_CONFLICT_KIND13: return "kind13";
    }
    return "unknown";
}

/**
 * The decoded fields of an observation of `subject`, or (nullopt) of every
 * subject with each field optional, for buildbridgeobservationv2 whose
 * subject is an argument. A field shared by two subjects is listed once.
 */
std::vector<RPCResult> ObservedValueResults(const std::optional<uint8_t> subject)
{
    const bool optional{!subject};
    // A successor subject decodes as its base subject, read from v'.
    const std::optional<uint8_t> base{subject ? std::optional<uint8_t>{bridge::EthObservationBaseSubject(*subject)}
                                              : std::nullopt};
    std::vector<RPCResult> out;
    std::set<std::string> seen;
    const auto add{[&](const RPCResult::Type type, const std::string& key, const std::string& description) {
        if (seen.insert(key).second) out.emplace_back(type, key, optional, description);
    }};
    using T = RPCResult::Type;
    if (!base || *base == bridge::ETH_OBSERVATION_SUBJECT_VERIFIER) {
        add(T::NUM, "current_epoch", "VERIFIER_E: Liveness.currentEpoch (e_E)");
        add(T::NUM, "last_rotation_time", "VERIFIER_E: Liveness.lastRotationTime (Unix seconds)");
        add(T::NUM, "last_certificate_time", "VERIFIER_E: Liveness.lastCertificateTime (Unix seconds)");
        add(T::NUM, "latest_bridge_height", "VERIFIER_E: Liveness.latestBridgeHeight");
        add(T::NUM, "status", "VERIFIER_E: Liveness.status (0 UNINITIALIZED, 1 LIVE, 2 HALTED_CONFLICT, 3 CANCELLED)");
        add(T::STR, "status_name", "VERIFIER_E: status by name");
        add(T::BOOL, "deposits_closed", "VERIFIER_E: Liveness.depositsClosed");
        add(T::STR_HEX, "current_set_hash", "VERIFIER_E: currentSetHash (slot 1, raw bytes)");
        add(T::STR_HEX, "next_set_hash", "VERIFIER_E: nextSetHash (slot 2, raw bytes)");
        add(T::NUM, "latest_height", "VERIFIER_E: Latest.height");
        add(T::NUM, "latest_index", "VERIFIER_E: Latest.index");
        add(T::NUM, "latest_init_time", "VERIFIER_E: Latest.initTime (Unix seconds)");
        add(T::STR_HEX, "latest_cert_id", "VERIFIER_E: latestCertId (slot 6, raw bytes)");
        add(T::STR_HEX, "verifier_code_hash", "VERIFIER_E: observed Verifier V2 extcodehash");
    }
    if (!base || *base == bridge::ETH_OBSERVATION_SUBJECT_RESERVE) {
        add(T::NUM, "next_deposit_id", "RESERVE_E: Vault V2 nextDepositId, the cut of P_pre / P_post");
        add(T::NUM, "locked", "RESERVE_E: Vault V2 locked (raw six-decimal units)");
        add(T::NUM, "absorbed_total", "RESERVE_E: Vault V2 absorbedTotal (raw)");
        add(T::NUM, "balance", "RESERVE_E: the token's balances[vault], B (raw)");
        add(T::STR_HEX, "vault_code_hash", "RESERVE_E: observed Vault V2 extcodehash");
    }
    if (!base || *base == bridge::ETH_OBSERVATION_SUBJECT_RESERVE ||
        *base == bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS) {
        add(T::STR_HEX, "token_code_hash", "RESERVE_E and TOKEN_FLAGS: observed token extcodehash (equal to its pin)");
    }
    if (!base || *base == bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS) {
        add(T::STR_HEX, "owner", "TOKEN_FLAGS: token owner (slot 0)");
        add(T::BOOL, "paused", "TOKEN_FLAGS: token paused (slot 0)");
        add(T::STR_HEX, "upgraded_address", "TOKEN_FLAGS: token upgradedAddress (slot 10)");
        add(T::BOOL, "deprecated", "TOKEN_FLAGS: token deprecated (slot 10)");
        add(T::BOOL, "vault_blacklisted", "TOKEN_FLAGS: isBlackListed[vault]");
    }
    return out;
}

UniValue ObservedValuesJson(const bridge::ObservedStateV2& state)
{
    UniValue out{UniValue::VOBJ};
    if (const auto* verifier{std::get_if<bridge::VerifierStateV2>(&state)}) {
        out.pushKV("current_epoch", verifier->current_epoch);
        out.pushKV("last_rotation_time", verifier->last_rotation_time);
        out.pushKV("last_certificate_time", verifier->last_certificate_time);
        out.pushKV("latest_bridge_height", verifier->latest_bridge_height);
        out.pushKV("status", int{verifier->status});
        out.pushKV("status_name", VerifierStatusName(verifier->status));
        out.pushKV("deposits_closed", verifier->deposits_closed);
        out.pushKV("current_set_hash", EvmHex(verifier->current_set_hash));
        out.pushKV("next_set_hash", EvmHex(verifier->next_set_hash));
        out.pushKV("latest_height", verifier->latest_height);
        out.pushKV("latest_index", verifier->latest_index);
        out.pushKV("latest_init_time", verifier->latest_init_time);
        out.pushKV("latest_cert_id", EvmHex(verifier->latest_cert_id));
        out.pushKV("verifier_code_hash", EvmHex(verifier->verifier_code_hash));
    } else if (const auto* reserve{std::get_if<bridge::ReserveStateV2>(&state)}) {
        out.pushKV("next_deposit_id", reserve->next_deposit_id);
        out.pushKV("locked", reserve->locked);
        out.pushKV("absorbed_total", reserve->absorbed_total);
        out.pushKV("balance", reserve->balance);
        out.pushKV("vault_code_hash", EvmHex(reserve->vault_code_hash));
        out.pushKV("token_code_hash", EvmHex(reserve->token_code_hash));
    } else if (const auto* token{std::get_if<bridge::TokenFlagsV2>(&state)}) {
        out.pushKV("token_code_hash", EvmHex(token->token_code_hash));
        out.pushKV("owner", EvmHex(token->owner));
        out.pushKV("paused", token->paused);
        out.pushKV("upgraded_address", EvmHex(token->upgraded_address));
        out.pushKV("deprecated", token->deprecated);
        out.pushKV("vault_blacklisted", token->vault_blacklisted);
    }
    return out;
}

//! getbridgev2info's documentation of one connected observation.
RPCResult ObservationRecordResult(const uint8_t subject)
{
    return {RPCResult::Type::OBJ, ObservationSubjectKey(subject), /*optional=*/true,
            std::string{"Latest connected "} + ObservationSubjectName(subject) + " observation (absent before the first)",
            {
                {RPCResult::Type::NUM, "subject", "Kind 9 subject number"},
                {RPCResult::Type::STR, "name", "Subject name"},
                {RPCResult::Type::NUM, "anchor_block", "Ethereum execution block of the anchor it was proven against"},
                {RPCResult::Type::STR_HEX, "anchor_hash_evm", "That anchor's hash (raw bytes)"},
                {RPCResult::Type::NUM, "t_obs", "The anchor's execution timestamp, the observation time the gate ages"},
                {RPCResult::Type::NUM, "verdict", "Recorded verdict: VERIFIER_E bit 0 SETS_MISMATCH (E4), bit 1 CERT_CONFLICT (E5); 0 for the other subjects"},
                {RPCResult::Type::NUM, "connected_height", "B3 height that connected it"},
                {RPCResult::Type::STR_HEX, "connected_block", "B3 block that connected it"},
                {RPCResult::Type::OBJ, "values", "Decoded storage values and observed code hashes", ObservedValueResults(subject)},
            }};
}

UniValue ObservationRecordJson(const node::BridgeObservationRecordV2& record)
{
    UniValue out{UniValue::VOBJ};
    out.pushKV("subject", int{record.subject});
    out.pushKV("name", ObservationSubjectName(record.subject));
    out.pushKV("anchor_block", record.anchor_block);
    out.pushKV("anchor_hash_evm", EvmHex(record.anchor_hash));
    out.pushKV("t_obs", record.t_obs);
    out.pushKV("verdict", int{record.verdict});
    out.pushKV("connected_height", record.connected_height);
    out.pushKV("connected_block", record.connected_block.GetHex());
    out.pushKV("values", ObservedValuesJson(record.state));
    return out;
}

/**
 * getbridgev2info's observation_plan: the newest retained V2 anchor with a
 * state root and, per subject, the eth_getProof calls (accounts and storage
 * keys, in record order) a relayer makes at that anchor's block. The B-23
 * successor subjects (0x12 and 0x13) are listed only when `migration_active`
 * (the next block may carry them), each planned with the pins of its own
 * vault entry.
 */
UniValue ObservationPlanJson(const Consensus::BridgeV2Params& v2, const bool migration_active,
                             const node::BridgeStateIndex* index)
{
    UniValue plan{UniValue::VOBJ};
    const auto anchor{index ? index->NewestStateAnchorV2() : std::nullopt};
    if (anchor) {
        UniValue a{UniValue::VOBJ};
        a.pushKV("hash_evm", EvmHex(anchor->block_hash));
        a.pushKV("number", anchor->block_number);
        a.pushKV("timestamp", anchor->execution_timestamp);
        a.pushKV("connected_height", anchor->connected_height);
        a.pushKV("connected_block", anchor->connected_block.GetHex());
        plan.pushKV("anchor", std::move(a));
    }
    UniValue subjects{UniValue::VARR};
    for (const uint8_t subject : BRIDGE_V2_OBSERVATION_SUBJECT_LIST) {
        if (IsSuccessorObservationSubject(subject) && !migration_active) continue;
        const bridge::ObservationPins pins{
            bridge::ObservationPinsFromParams(v2, bridge::EthObservationEntryRole(subject))};
        UniValue entry{UniValue::VOBJ};
        entry.pushKV("subject", int{subject});
        entry.pushKV("name", ObservationSubjectName(subject));
        const auto latest{index ? index->LatestObservationV2(subject) : std::nullopt};
        if (latest) entry.pushKV("latest_anchor_block", latest->anchor_block);
        if (anchor) entry.pushKV("anchor_is_newer", !latest || anchor->block_number > latest->anchor_block);
        UniValue accounts{UniValue::VARR};
        for (const bridge::ObservationAccountRequest& request : bridge::ObservationRequests(subject, pins)) {
            UniValue account{UniValue::VOBJ};
            account.pushKV("role", bridge::ObservationAccountRoleName(request.role));
            account.pushKV("address", EvmHex(request.address));
            UniValue slots{UniValue::VARR};
            for (const bridge::StorageWord& slot : request.slots) slots.push_back(EvmHex(slot));
            account.pushKV("slots", std::move(slots));
            accounts.push_back(std::move(account));
        }
        entry.pushKV("accounts", std::move(accounts));
        subjects.push_back(std::move(entry));
    }
    plan.pushKV("subjects", std::move(subjects));
    return plan;
}

//! getbridgev2info's documentation of a vault entry's reserve ledger (the
//! launch entry's "reserve" and the successor's "successor.reserve").
std::vector<RPCResult> ReserveLedgerResults()
{
    return {
        {RPCResult::Type::NUM, "minted", "bUSD V2 minted against proven deposits"},
        {RPCResult::Type::NUM, "burned", "burned_v: leaf V2 amounts appended"},
        {RPCResult::Type::NUM, "credited", "C_v: migration amounts credited on proven arrival"},
        {RPCResult::Type::NUM, "transit", "transit_v: amounts paid toward this entry and not yet credited"},
        {RPCResult::Type::NUM, "reserve", /*optional=*/true, "reserve_v = minted + credited - burned, the bound of burn check 2"},
        {RPCResult::Type::NUM, "proven_deposits", "Number of Vault V2 deposits proven (minted)"},
        {RPCResult::Type::NUM, "invariant_r_margin", /*optional=*/true, "With a RESERVE_E: observed locked - (P_pre + credited - burned) on the current ledger; invariant R holds while it is at least zero (a failure when the observation connected set the sticky E8 conflict)"},
        {RPCResult::Type::NUM, "wind_down_headroom", /*optional=*/true, "With a RESERVE_E: the largest first burn of the next block that burn check 3 (the wind-down bound) admits; negative when the appended leaves already exceed it"},
    };
}

/**
 * The reserve ledger of vault entry `role` and, given that entry's latest
 * RESERVE_E (RESERVE_E_SUCCESSOR for v'), its invariant R margin and
 * wind-down headroom at that observation's cut, as burn check 3 and
 * invariant R take them (no deposits pending in a block).
 */
UniValue ReserveLedgerJson(const node::BridgeStateIndex& index, const Consensus::BridgeV2Params& v2,
                           const Consensus::BridgeV2EntryRole role)
{
    const bridge::ReserveLedgerV2& ledger{index.ReserveLedgerV2(role)};
    UniValue reserve{UniValue::VOBJ};
    reserve.pushKV("minted", ledger.minted);
    reserve.pushKV("burned", ledger.burned);
    reserve.pushKV("credited", ledger.credited);
    reserve.pushKV("transit", ledger.transit);
    if (const auto amount{ledger.Reserve()}) reserve.pushKV("reserve", *amount);
    reserve.pushKV("proven_deposits", static_cast<uint64_t>(index.ProvenDepositsV2(role).size()));
    const uint8_t subject{role == Consensus::BridgeV2EntryRole::SUCCESSOR
                              ? bridge::ETH_OBSERVATION_SUBJECT_RESERVE_SUCCESSOR
                              : bridge::ETH_OBSERVATION_SUBJECT_RESERVE};
    const auto observed{index.LatestObservationV2(subject)};
    const auto* state{observed ? std::get_if<bridge::ReserveStateV2>(&observed->state) : nullptr};
    if (state) {
        const auto sums{index.ProvenDepositSumsAtV2(role, state->next_deposit_id)};
        if (sums) {
            if (const auto margin{bridge::InvariantRMarginV2(state->locked, sums->below_cut, ledger)}) {
                reserve.pushKV("invariant_r_margin", *margin);
            }
            if (const auto terms{bridge::ComputeWindDownTerms(*state, *sums, ledger, v2.gate.wind_down_margin_ppm)}) {
                reserve.pushKV("wind_down_headroom", terms->headroom);
            }
        }
    }
    return reserve;
}

/**
 * getbridgev2info successor.sweep.amount: what a kind 16 sweep in the next
 * block would move on the connected state, the launch entry's reserve
 * capped by the wind-down headroom of its latest RESERVE_E
 * (bridge::VaultSweepAmountV2, as VerifyVaultSweepV2 takes it). 0 when the
 * reserve or the headroom is not positive (nothing to sweep now); nullopt
 * while the reserve is positive but no launch RESERVE_E is connected.
 */
std::optional<CAmount> VaultSweepAmountJson(const node::BridgeStateIndex& index,
                                            const Consensus::BridgeV2Params& v2)
{
    const bridge::ReserveLedgerV2& ledger{index.ReserveLedgerV2(Consensus::BridgeV2EntryRole::LAUNCH)};
    const auto reserve{ledger.Reserve()};
    if (!reserve) return std::nullopt;
    if (*reserve <= 0) return CAmount{0};
    const auto observed{index.LatestObservationV2(bridge::ETH_OBSERVATION_SUBJECT_RESERVE)};
    const auto* state{observed ? std::get_if<bridge::ReserveStateV2>(&observed->state) : nullptr};
    if (!state) return std::nullopt;
    const auto sums{index.ProvenDepositSumsAtV2(Consensus::BridgeV2EntryRole::LAUNCH, state->next_deposit_id)};
    if (!sums) return std::nullopt;
    return bridge::VaultSweepAmountV2(ledger, *state, *sums, v2.gate.wind_down_margin_ppm).value_or(0);
}

//! getbridgev2info's documentation of one gate evaluation (burn_gate and
//! successor.sweep.gate).
std::vector<RPCResult> BridgeV2GateResults()
{
    return {
        {RPCResult::Type::STR, "status", "READY, NOT_READY or UNAVAILABLE"},
        {RPCResult::Type::STR, "row", /*optional=*/true, "NOT_READY only: the first failed row, C1-C4 or E1-E8"},
        {RPCResult::Type::STR, "reason", "Why that row failed, or why the gate is UNAVAILABLE; empty when READY"},
        {RPCResult::Type::NUM, "now_eff", /*optional=*/true, "The gate's time: max(candidate time, the V2 light client's finalized execution timestamp) (absent when no lineage context could be built)"},
        {RPCResult::Type::NUM, "closes_at", /*optional=*/true, "READY only: the first now_eff at which an observation age or the rotation age closes the gate"},
    };
}

/**
 * One gate evaluation as getbridgev2info renders it: UNAVAILABLE with
 * `unavailable_reason` when none could run (no bridge state or lineage
 * context), otherwise its status, first failed row, reason, now_eff and,
 * when READY, closes_at.
 */
UniValue BridgeV2GateJson(const std::optional<node::BridgeV2GateResult>& evaluated,
                          const std::string& unavailable_reason)
{
    std::string status{"UNAVAILABLE"};
    std::string reason{unavailable_reason};
    if (evaluated) {
        switch (evaluated->readiness) {
        case node::BridgeBurnReadiness::READY:
            status = "READY";
            reason.clear();
            break;
        case node::BridgeBurnReadiness::NOT_READY:
            status = "NOT_READY";
            reason = evaluated->reason;
            break;
        case node::BridgeBurnReadiness::UNAVAILABLE:
            reason = evaluated->reason;
            break;
        }
    }
    UniValue gate{UniValue::VOBJ};
    gate.pushKV("status", status);
    if (evaluated && evaluated->readiness == node::BridgeBurnReadiness::NOT_READY) {
        gate.pushKV("row", bridge::BurnGateRowName(evaluated->row));
    }
    gate.pushKV("reason", reason);
    if (evaluated) {
        gate.pushKV("now_eff", evaluated->now_eff);
        if (evaluated->readiness == node::BridgeBurnReadiness::READY && evaluated->closes_at) {
            gate.pushKV("closes_at", *evaluated->closes_at);
        }
    }
    return gate;
}

/**
 * The canonical type-10 payload of the one kind 16 VAULT_SWEEP record a
 * migration takes (node changes section 7.6): exactly 0x10 || 0x00 ||
 * the launch vault entry id. Every sweep is the same record; consensus
 * derives its amount, leaf id and both vaults. nullopt when the configured
 * identities are unavailable.
 */
std::optional<std::vector<unsigned char>> VaultSweepPayload(const Consensus::Params& consensus)
{
    const auto launch_id{modern::ConfiguredBridgeV2EntryId(consensus, Consensus::BridgeV2EntryRole::LAUNCH)};
    if (!launch_id) return std::nullopt;
    const bridge::BridgeRecordV1 record{bridge::BridgeRecordKindV1::VAULT_SWEEP,
                                        bridge::BridgeVaultSweepV2{*launch_id}};
    const auto mpa{bridge::MakeBridgeMpaRecord(record, bridge::BRIDGE_MPT_LIMITS_V2)};
    if (!mpa) return std::nullopt;
    return mpa->payload;
}

// -- buildbridgeobservationv2 argument parsing ------------------------------

//! A hex string with an optional 0x prefix (eth_getProof's form).
std::string EvmHexDigits(const UniValue& value, const std::string& name)
{
    if (!value.isStr()) {
        throw JSONRPCError(RPC_TYPE_ERROR, name + " must be a hexadecimal string");
    }
    std::string hex{value.get_str()};
    if (hex.starts_with("0x") || hex.starts_with("0X")) hex.erase(0, 2);
    return hex;
}

uint256 ParseEvmHash(const UniValue& value, const std::string& name)
{
    const std::string hex{EvmHexDigits(value, name)};
    if (hex.size() != 64 || !IsHex(hex)) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, name + " must contain exactly 32 hexadecimal bytes");
    }
    const std::vector<unsigned char> bytes{ParseHex(hex)};
    return uint256{std::span<const unsigned char>{bytes.data(), bytes.size()}};
}

bridge::EthAddress ParseEvmAddress(const UniValue& value, const std::string& name)
{
    const std::string hex{EvmHexDigits(value, name)};
    if (hex.size() != 40 || !IsHex(hex)) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, name + " must be a 20-byte hexadecimal address");
    }
    const std::vector<unsigned char> bytes{ParseHex(hex)};
    bridge::EthAddress out;
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

//! An eth_getProof storage key: a 32-byte word, also accepted as a shorter
//! quantity ("0x0"), which it left-pads.
bridge::StorageWord ParseStorageKey(const UniValue& value, const std::string& name)
{
    std::string hex{EvmHexDigits(value, name)};
    if (hex.empty() || hex.size() > 64) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, name + " must be a storage key of at most 32 hexadecimal bytes");
    }
    hex.insert(0, 64 - hex.size(), '0');
    if (!IsHex(hex)) {
        throw JSONRPCError(RPC_INVALID_PARAMETER, name + " must be a storage key of at most 32 hexadecimal bytes");
    }
    const std::vector<unsigned char> bytes{ParseHex(hex)};
    bridge::StorageWord out;
    std::copy(bytes.begin(), bytes.end(), out.begin());
    return out;
}

//! A proof node list (eth_getProof accountProof or storageProof[i].proof).
std::vector<std::vector<unsigned char>> ParseProofNodes(const UniValue& value, const std::string& name)
{
    if (!value.isArray()) {
        throw JSONRPCError(RPC_TYPE_ERROR, name + " must be an array of hexadecimal trie nodes");
    }
    if (value.size() > bridge::MAX_BRIDGE_MPT_NODES) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("%s has %u nodes; a kind 9 node list holds at most %u", name, value.size(),
                                     bridge::MAX_BRIDGE_MPT_NODES));
    }
    std::vector<std::vector<unsigned char>> nodes;
    nodes.reserve(value.size());
    for (size_t i{0}; i < value.size(); ++i) {
        const std::string node_name{strprintf("%s[%u]", name, i)};
        const std::string hex{EvmHexDigits(value[i], node_name)};
        if (!IsHex(hex)) {
            throw JSONRPCError(RPC_INVALID_PARAMETER, node_name + " must be non-empty hexadecimal bytes");
        }
        nodes.push_back(ParseHex(hex));
    }
    return nodes;
}

/**
 * The account proofs of a kind 9 record from eth_getProof results, which
 * must name exactly the plan's accounts and storage keys, in order. Fields
 * other than address, accountProof and storageProof[].{key, proof} are
 * ignored: the record carries only the trie nodes, and the values come from
 * verifying them.
 */
std::vector<bridge::BridgeEthAccountProofV2> ParseObservationProofs(
    const UniValue& proofs, const std::vector<bridge::ObservationAccountRequest>& plan)
{
    if (!proofs.isArray()) {
        throw JSONRPCError(RPC_TYPE_ERROR, "proofs must be an array of eth_getProof results");
    }
    if (proofs.size() != plan.size()) {
        throw JSONRPCError(RPC_INVALID_PARAMETER,
                           strprintf("proofs holds %u eth_getProof results; this subject's plan has %u accounts",
                                     proofs.size(), plan.size()));
    }
    std::vector<bridge::BridgeEthAccountProofV2> accounts;
    for (size_t i{0}; i < plan.size(); ++i) {
        const bridge::ObservationAccountRequest& request{plan[i]};
        const std::string role{bridge::ObservationAccountRoleName(request.role)};
        const std::string name{strprintf("proofs[%u]", i)};
        const UniValue& result{proofs[i]};
        if (!result.isObject()) {
            throw JSONRPCError(RPC_TYPE_ERROR, name + " must be an eth_getProof result object");
        }
        if (ParseEvmAddress(result.find_value("address"), name + ".address") != request.address) {
            throw JSONRPCError(RPC_INVALID_PARAMETER,
                               strprintf("%s.address is not the plan's %s %s", name, role, EvmHex(request.address)));
        }
        bridge::BridgeEthAccountProofV2 account;
        account.account_nodes = ParseProofNodes(result.find_value("accountProof"), name + ".accountProof");
        const UniValue& storage{result.find_value("storageProof")};
        if (!storage.isArray()) {
            throw JSONRPCError(RPC_TYPE_ERROR, name + ".storageProof must be an array");
        }
        if (storage.size() != request.slots.size()) {
            throw JSONRPCError(RPC_INVALID_PARAMETER,
                               strprintf("%s.storageProof proves %u slots; the plan's %s needs %u", name,
                                         storage.size(), role, request.slots.size()));
        }
        for (size_t j{0}; j < storage.size(); ++j) {
            const std::string slot_name{strprintf("%s.storageProof[%u]", name, j)};
            if (!storage[j].isObject()) {
                throw JSONRPCError(RPC_TYPE_ERROR, slot_name + " must be an object");
            }
            if (ParseStorageKey(storage[j].find_value("key"), slot_name + ".key") != request.slots[j]) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, strprintf("%s.key is not the plan's slot %s", slot_name,
                                                                    EvmHex(request.slots[j])));
            }
            std::vector<std::vector<unsigned char>> nodes{
                ParseProofNodes(storage[j].find_value("proof"), slot_name + ".proof")};
            // An account without storage: some clients (anvil among them)
            // prove a slot with the empty trie's only node, 0x80, whose hash
            // is the empty root. Consensus takes only the canonical empty
            // proof there (bridge/state_proof.h refuses nodes for the empty
            // root), and 0x80 alone can prove nothing else, so it is dropped.
            if (nodes.size() == 1 && nodes[0] == std::vector<unsigned char>{0x80}) nodes.clear();
            account.storage_nodes.push_back(std::move(nodes));
        }
        accounts.push_back(std::move(account));
    }
    return accounts;
}

} // namespace

static RPCHelpMan getbridgev2info()
{
    return RPCHelpMan{
        "getbridgev2info",
        "Bridge V2 configuration and active-chain state for its one fresh Ethereum vault: V and W2, the\n"
        "vault entry, its bUSD V2 AssetId and entry id, caps, the Verifier V2 pins, the separate V2\n"
        "light-client store, namespace-2 nullifiers, the V2 withdrawal tree, the V2 burn gate (node\n"
        "changes section 8.4 rows C1-C4 and E1-E8), the latest kind 9 Ethereum state observations, the\n"
        "vault entry's reserve ledger, the sticky conflict, whether B3 has closed deposits for good, and\n"
        "the eth_getProof plan for the next observations (buildbridgeobservationv2). A pinned B-23\n"
        "successor vault entry (node changes section 7.6) adds retired, deposit_vault and successor:\n"
        "from its migration height the launch entry is retired and the successor takes deposits and\n"
        "burns, and kind 16 VAULT_SWEEP records move the launch entry's reserve to it. Pinned route (b)\n"
        "and (d3) forwarder factories (contracts spec sections 7 and 8) add forwarders. Configured only by\n"
        "the regtest-only -b3bridgepins v2 section (every other chain returns an error); getbridgeinfo\n"
        "keeps reporting the V1 bridge.\n"
        "Ethereum-facing values are 0x-prefixed EVM-order bytes; B3 ids and block hashes without an _evm\n"
        "suffix are in ordinary display order. Amounts are raw six-decimal units. No private key material\n"
        "is returned.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "Bridge V2 status",
                  {
                      {RPCResult::Type::BOOL, "configured", "Whether the bridge V2 envelope is complete (V2 rules stay inactive otherwise)"},
                      {RPCResult::Type::NUM, "activation_height", "V: first height of V2 records, the V2 light-client store and the V2 withdrawal tree (the Verifier V2 BRIDGE_ACTIVATION_HEIGHT)"},
                      {RPCResult::Type::NUM, "burn_height", "W2 (>= V): first height of V2 burns"},
                      {RPCResult::Type::NUM, "next_height", "Height evaluated by active, burns_active, mint_epoch and burn_gate"},
                      {RPCResult::Type::BOOL, "active", "Whether V2 rules are active for the next block"},
                      {RPCResult::Type::BOOL, "burns_active", "Whether V2 burns are active for the next block (height >= W2)"},
                      {RPCResult::Type::BOOL, "retired", /*optional=*/true, "With a pinned successor only: whether the launch vault entry is retired for the next block (next_height >= successor.migration_height); a retired entry takes no new burns, and its later proven deposits are swept to the successor"},
                      {RPCResult::Type::STR_HEX, "deposit_vault", /*optional=*/true, "With a pinned successor only: the Vault V2 address that takes new deposits for the next block (vault below successor.migration_height, successor.vault from it), as getbridgedepositrecipient returns it"},
                      {RPCResult::Type::NUM, "origin_chain_id", "Ethereum chain id of the vault entry"},
                      {RPCResult::Type::STR_HEX, "vault", "Vault V2 address"},
                      {RPCResult::Type::STR_HEX, "vault_runtime_code_hash", /*optional=*/true, "Pinned Vault V2 extcodehash (absent while unpinned, see unpinned)"},
                      {RPCResult::Type::STR_HEX, "token", "Origin token address"},
                      {RPCResult::Type::STR_HEX, "token_runtime_code_hash", "Pinned origin-token extcodehash"},
                      {RPCResult::Type::NUM, "origin_deployment_block", "First Ethereum block relayers must scan for vault events"},
                      {RPCResult::Type::STR_HEX, "verifier", "B3FinalityVerifierV2 address"},
                      {RPCResult::Type::STR_HEX, "verifier_runtime_code_hash", /*optional=*/true, "Pinned Verifier V2 extcodehash (absent while unpinned, see unpinned)"},
                      {RPCResult::Type::NUM, "min_bridge_validators", "Verifier V2 MIN_BRIDGE_VALIDATORS"},
                      {RPCResult::Type::NUM, "max_bridge_validators", "Verifier V2 MAX_BRIDGE_VALIDATORS"},
                      {RPCResult::Type::NUM, "min_bridge_total_weight", "Verifier V2 MIN_BRIDGE_TOTAL_WEIGHT in whole modern B3"},
                      {RPCResult::Type::NUM, "verifier_max_epoch_lag", /*optional=*/true, "Pinned Verifier V2 MAX_EPOCH_LAG in seconds, equal to the burn gate's set expiry (absent while unpinned, see unpinned)"},
                      {RPCResult::Type::NUM, "max_deposit_raw", "Largest admitted deposit (raw six-decimal units)"},
                      {RPCResult::Type::NUM, "max_per_block", "Raw bUSD V2 mint cap per block"},
                      {RPCResult::Type::NUM, "max_per_epoch", "Raw bUSD V2 mint cap per epoch"},
                      {RPCResult::Type::NUM, "epoch_length_blocks", "B3 blocks per V2 mint-cap epoch, counted from V"},
                      {RPCResult::Type::STR_HEX, "asset_id", /*optional=*/true, "bUSD V2 AssetId (display order)"},
                      {RPCResult::Type::STR_HEX, "asset_id_evm", /*optional=*/true, "Raw bUSD V2 AssetId bytes (Vault V2 B3_ASSET_ID)"},
                      {RPCResult::Type::STR_HEX, "vault_entry_id", /*optional=*/true, "Vault entry id (display order): the registry_id that kind 3 mint and kind 6 burn records name"},
                      {RPCResult::Type::STR_HEX, "vault_entry_id_evm", /*optional=*/true, "Raw vault entry id bytes as carried by the records"},
                      {RPCResult::Type::STR_HEX, "registry_id_evm", /*optional=*/true, "Raw registry id V2 bytes (approval identity over every pin but V and W2; records never name it)"},
                      {RPCResult::Type::OBJ, "forwarders", /*optional=*/true, "Route (b) and (d3) forwarder factory pins (contracts spec sections 7 and 8), present only when the envelope pins one; each enters registry_id_evm. A forwarder account is the CREATE2 address of B3Forwarder under its factory, so wallets derive it offline from these pins",
                       {
                           {RPCResult::Type::OBJ, "deposit", /*optional=*/true, "Deposit forwarder F_d factory (route b): derivation only, never a mint condition",
                            {
                                {RPCResult::Type::STR_HEX, "factory", "B3DepositForwarderFactory address"},
                                {RPCResult::Type::STR_HEX, "init_code_hash", "Its FORWARDER_INIT_CODE_HASH, keccak256 of the B3Forwarder creation code (raw bytes)"},
                            }},
                           {RPCResult::Type::OBJ, "exit", /*optional=*/true, "Exit forwarder F_x factory (route d3): a burn's exit block must name an F_x under it",
                            {
                                {RPCResult::Type::STR_HEX, "factory", "B3OftExitFactory address"},
                                {RPCResult::Type::STR_HEX, "init_code_hash", "Its FORWARDER_INIT_CODE_HASH, keccak256 of the B3Forwarder creation code (raw bytes)"},
                                {RPCResult::Type::NUM, "dst_eid", "Its DST_EID: the LayerZero destination endpoint id every exit block names"},
                            }},
                       }},
                      {RPCResult::Type::ARR, "unpinned", "Pins this envelope leaves unset (OI-3)",
                       {{RPCResult::Type::STR, "", "Pin name"}}},
                      {RPCResult::Type::STR, "unpinned_note", "Why those pins are unset"},
                      {RPCResult::Type::BOOL, "state_available", "Whether the bridge index is synced to the active tip"},
                      {RPCResult::Type::OBJ, "light_client", "V2 light-client pins and the separate V2 store (empty below V)",
                       {
                           {RPCResult::Type::STR_HEX, "trusted_checkpoint_root", "Pinned Ethereum beacon checkpoint root"},
                           {RPCResult::Type::NUM, "trusted_checkpoint_slot", "Pinned Ethereum beacon checkpoint slot"},
                           {RPCResult::Type::STR_HEX, "genesis_validators_root", "Pinned Ethereum genesis validators root"},
                           {RPCResult::Type::NUM, "fork_schedule_valid_through_epoch", "Last Ethereum epoch covered by the pinned fork schedule"},
                           {RPCResult::Type::BOOL, "bootstrapped", "Whether a kind 1 bootstrap connected the V2 store"},
                           {RPCResult::Type::NUM, "period", /*optional=*/true, "Current Ethereum sync-committee period"},
                           {RPCResult::Type::NUM, "finalized_beacon_slot", /*optional=*/true, "Latest finalized Ethereum beacon slot"},
                           {RPCResult::Type::STR_HEX, "finalized_beacon_root", /*optional=*/true, "SSZ root of the latest finalized beacon header"},
                           {RPCResult::Type::NUM, "finalized_execution_block", /*optional=*/true, "Latest finalized Ethereum execution block"},
                           {RPCResult::Type::STR_HEX, "finalized_execution_hash", /*optional=*/true, "Latest finalized Ethereum execution hash"},
                           {RPCResult::Type::NUM, "finalized_execution_timestamp", /*optional=*/true, "Unix timestamp of the latest finalized Ethereum execution block"},
                           {RPCResult::Type::NUM, "stale_after", /*optional=*/true, "finalized_execution_timestamp + max_sync_lag_slots x 12: from a candidate time beyond it the mint rules refuse mints and kind 9 observations as stale until a light-client update connects"},
                           {RPCResult::Type::BOOL, "fresh", /*optional=*/true, "Whether the mempool's candidate time max(now, median time past + 1) is at most stale_after"},
                           {RPCResult::Type::NUM, "horizon_time", /*optional=*/true, "Estimated Unix time at which the pinned fork schedule ends (the first slot after fork_schedule_valid_through_epoch, extrapolated from the finalized head at 12 seconds per slot; untimed on a regtest synthetic beacon). Mints stop beyond it until an extension hard fork; wallets refuse route (b) forwarders within 7 days of it and end their not_after 24 hours before it (node changes section 12.3)"},
                           {RPCResult::Type::NUM, "connected_height", /*optional=*/true, "B3 height of the latest V2 store change"},
                           {RPCResult::Type::STR_HEX, "connected_block", /*optional=*/true, "B3 block of the latest V2 store change"},
                           {RPCResult::Type::NUM, "anchors", "Retained V2 execution anchors"},
                       }},
                      {RPCResult::Type::NUM, "nullifiers", "Deposits minted as bUSD V2 (nullifier namespace 2)"},
                      {RPCResult::Type::NUM, "mint_epoch", /*optional=*/true, "V2 mint-cap epoch of the next block, (next_height - V) / epoch_length_blocks"},
                      {RPCResult::Type::NUM, "epoch_minted", /*optional=*/true, "Raw bUSD V2 minted in mint_epoch so far"},
                      {RPCResult::Type::NUM, "epoch_mint_headroom", /*optional=*/true, "max_per_epoch - epoch_minted: the largest mint mint_epoch still admits (a single mint is also bounded by max_per_block); relayers refuse a flush above it"},
                      {RPCResult::Type::NUM, "withdrawals", "Confirmed V2 burns (leaves V2 appended)"},
                      {RPCResult::Type::STR_HEX, "withdrawal_root_evm", /*optional=*/true, "V2 withdrawal-tree root at the active tip"},
                      {RPCResult::Type::STR_HEX, "empty_withdrawal_root_evm", "Root of the empty depth-32 tree (non-zero; signed from V until the first burn)"},
                      {RPCResult::Type::OBJ, "burn_gate", "V2 burn gate (node changes section 8.4 rows C1-C4 and E1-E8), evaluated as the mempool does: on the fresh lineage projected for the next block, the connected kind 9 observations and the sticky conflict, at the mempool's candidate time max(now, median time past + 1). It is the gate of the entry that takes burns: the launch entry, or from a successor's migration height the successor, whose E7 and E8 read TOKEN_FLAGS_SUCCESSOR and RESERVE_E_SUCCESSOR. A burn also needs burns_active, the gate READY again at its position in a block (after that block's earlier kind 9 records), and the per-burn reserve and wind-down bounds (reserve, or successor.reserve), and the mempool refuses one whose gate closes within its close margin",
                       BridgeV2GateResults()},
                      {RPCResult::Type::OBJ, "deposits", "Whether B3 has closed bridge V2 deposits for good (node changes section 8.5), on the lineage the gate reads: a sticky conflict (kind 13, E5 or E8), a broken fresh lineage, or a latest VERIFIER_E showing the verifier halted, cancelled or expired at the observation, or Verifier V2 depositsClosed. B3 still mints every proven deposit (the vault cannot refund), so a deposit made after the close mints bUSD V2 that can never be redeemed; wallets (getbridgedepositrecipient) and relayers refuse deposits and flushes once it is CLOSED_FOR_GOOD. OPEN only means B3 has not closed them: it does not mean Verifier V2 depositsOpen() is true",
                       {
                           {RPCResult::Type::STR, "status", "OPEN, CLOSED_FOR_GOOD or UNAVAILABLE (bridge V2 rules inactive for the next block, or no bridge state or lineage at the active tip)"},
                           {RPCResult::Type::STR, "reason", /*optional=*/true, "CLOSED_FOR_GOOD: why B3 closed deposits; UNAVAILABLE: why the status cannot be evaluated"},
                       }},
                      {RPCResult::Type::OBJ, "observations", "Latest connected kind 9 observation per subject (empty while the bridge state is unavailable)",
                       {
                           ObservationRecordResult(bridge::ETH_OBSERVATION_SUBJECT_VERIFIER),
                           ObservationRecordResult(bridge::ETH_OBSERVATION_SUBJECT_RESERVE),
                           ObservationRecordResult(bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS),
                           ObservationRecordResult(bridge::ETH_OBSERVATION_SUBJECT_RESERVE_SUCCESSOR),
                           ObservationRecordResult(bridge::ETH_OBSERVATION_SUBJECT_TOKEN_FLAGS_SUCCESSOR),
                       }},
                      {RPCResult::Type::OBJ, "reserve", /*optional=*/true, "The launch vault entry's reserve ledger (node changes sections 7.1-7.2 and 7.6; absent while the bridge state is unavailable); a vault sweep counts in its burned",
                       ReserveLedgerResults()},
                      {RPCResult::Type::OBJ, "successor", /*optional=*/true, "The B-23 successor vault entry v' (node changes sections 3.2 and 7.6), present only when the envelope pins one. It shares the launch entry's chain, token, decimals, caps and bUSD V2 AssetId; from migration_height the launch entry is retired and v' takes deposits and burns",
                       {
                           {RPCResult::Type::STR_HEX, "vault", "Successor Vault V2 address"},
                           {RPCResult::Type::STR_HEX, "vault_runtime_code_hash", /*optional=*/true, "Pinned successor Vault V2 extcodehash (absent while unpinned, see unpinned)"},
                           {RPCResult::Type::STR_HEX, "predecessor", "The launch vault the successor names as its predecessor (vault)"},
                           {RPCResult::Type::STR_HEX, "asset_id_evm", "Raw bUSD V2 AssetId bytes the successor carries (its B3_ASSET_ID, equal to asset_id_evm)"},
                           {RPCResult::Type::STR_HEX, "vault_entry_id", /*optional=*/true, "Successor vault entry id (display order): the registry_id kind 3 mint and kind 6 burn records name for it from migration_height"},
                           {RPCResult::Type::STR_HEX, "vault_entry_id_evm", /*optional=*/true, "Raw successor vault entry id bytes as carried by the records"},
                           {RPCResult::Type::NUM, "origin_deployment_block", "First Ethereum block relayers must scan for the successor's events"},
                           {RPCResult::Type::NUM, "max_deposit_raw", "Largest deposit into the successor that B3 admits (raw six-decimal units)"},
                           {RPCResult::Type::NUM, "migration_height", "h_m: first height at which the launch entry is retired and the successor takes deposits, burns and its kind 9 subjects"},
                           {RPCResult::Type::BOOL, "active", "Whether the migration is active for the next block (next_height >= migration_height)"},
                           {RPCResult::Type::OBJ, "reserve", /*optional=*/true, "The successor's reserve ledger (absent while the bridge state is unavailable): a sweep adds to its transit, which a RESERVE_E_SUCCESSOR observation credits only up to the successor's observed absorbedTotal",
                            ReserveLedgerResults()},
                           {RPCResult::Type::OBJ, "sweep", "The kind 16 VAULT_SWEEP record (node changes section 7.6): one leaf V2 naming the launch vault and paying the successor vault the launch entry's reserve, capped by the wind-down headroom of the launch entry's latest RESERVE_E (the migration leaf first, later whatever remains: deposits proven into the retired vault since, or a part an earlier headroom held back), allowed only from migration_height while the launch entry's gate would be READY but for retirement; submit it with submitbridgecarrier and prove its leaf with getbridgewithdrawalproofv2 at the carrier's binding output",
                            {
                                {RPCResult::Type::STR_HEX, "payload_hex", /*optional=*/true, "Canonical type-10 v1 payload for submitbridgecarrier (34 bytes: kind 16, 0, the launch vault_entry_id_evm); every sweep is this same record"},
                                {RPCResult::Type::NUM, "amount", /*optional=*/true, "With the migration active and the bridge state available: what a sweep in the next block would move, the launch entry's reserve capped by the wind-down headroom of its latest RESERVE_E (0: the reserve or the headroom is not positive, nothing to sweep now; absent while the reserve is positive and no launch RESERVE_E is connected)"},
                                {RPCResult::Type::OBJ, "gate", /*optional=*/true, "With the migration active: the launch entry's burn gate but for retirement (subjects 1, 2 and 3, the shared lineage and sticky conflict), evaluated as burn_gate is; a sweep also needs it READY at its position in a block and a positive amount",
                                 BridgeV2GateResults()},
                            }},
                       }},
                      {RPCResult::Type::OBJ, "conflict", /*optional=*/true, "The sticky bridge V2 conflict closing the gate (row C4); absent when none is set",
                       {
                           {RPCResult::Type::STR, "reason", "E5 (a LIVE VERIFIER_E whose latestCertId is not B3's statement), E8 (a RESERVE_E failing invariant R) or kind13 (FINALITY_CONFLICT evidence: a digest-V2 certificate of the lineage's current or next committee differing from B3's statement)"},
                           {RPCResult::Type::NUM, "height", "B3 height of the block that set it"},
                           {RPCResult::Type::STR_HEX, "block", "That B3 block"},
                           {RPCResult::Type::NUM, "anchor_block", "Ethereum execution block of the observation that set it (0 for kind13)"},
                           {RPCResult::Type::STR_HEX, "evidence_cert_id_evm", /*optional=*/true, "kind13 only: certId (keccak256 of the FinalizedBlockV2) of the conflicting certificate"},
                           {RPCResult::Type::NUM, "evidence_checkpoint_index", /*optional=*/true, "kind13 only: its checkpoint index"},
                           {RPCResult::Type::NUM, "evidence_epoch", /*optional=*/true, "kind13 only: its epoch (the signing committee's)"},
                       }},
                      {RPCResult::Type::OBJ, "observation_plan", "What the next kind 9 observations prove: call eth_getProof(address, slots, anchor.number) for each account of a subject, in order, and pass the results to buildbridgeobservationv2 with anchor.hash_evm",
                       {
                           {RPCResult::Type::OBJ, "anchor", /*optional=*/true, "Newest retained V2 execution anchor carrying a state root (absent without one)",
                            {
                                {RPCResult::Type::STR_HEX, "hash_evm", "Ethereum execution block hash (raw bytes)"},
                                {RPCResult::Type::NUM, "number", "Ethereum execution block number"},
                                {RPCResult::Type::NUM, "timestamp", "Ethereum execution timestamp, the t_obs of observations proven against it"},
                                {RPCResult::Type::NUM, "connected_height", "B3 height that retained the anchor"},
                                {RPCResult::Type::STR_HEX, "connected_block", "B3 block that retained the anchor"},
                            }},
                           {RPCResult::Type::ARR, "subjects", "One entry per kind 9 subject the next block may carry: 1-3, and from a successor's migration height also 18 (RESERVE_E_SUCCESSOR) and 19 (TOKEN_FLAGS_SUCCESSOR), planned with the successor vault",
                            {
                                {RPCResult::Type::OBJ, "", "",
                                 {
                                     {RPCResult::Type::NUM, "subject", "Kind 9 subject number (buildbridgeobservationv2 subject)"},
                                     {RPCResult::Type::STR, "name", "VERIFIER_E, RESERVE_E, TOKEN_FLAGS, RESERVE_E_SUCCESSOR or TOKEN_FLAGS_SUCCESSOR"},
                                     {RPCResult::Type::NUM, "latest_anchor_block", /*optional=*/true, "Anchor block of the subject's latest observation"},
                                     {RPCResult::Type::BOOL, "anchor_is_newer", /*optional=*/true, "With an anchor: whether it is newer than the subject's latest observation, as a new one must be"},
                                     {RPCResult::Type::ARR, "accounts", "eth_getProof calls, in record order",
                                      {
                                          {RPCResult::Type::OBJ, "", "",
                                           {
                                               {RPCResult::Type::STR, "role", "verifier, vault or token"},
                                               {RPCResult::Type::STR_HEX, "address", "Account address (pinned)"},
                                               {RPCResult::Type::ARR, "slots", "Storage keys, in order",
                                                {{RPCResult::Type::STR_HEX, "", "32-byte storage key"}}},
                                           }},
                                      }},
                                 }},
                            }},
                       }},
                  }},
        RPCExamples{HelpExampleCli("getbridgev2info", "") + HelpExampleRpc("getbridgev2info", "")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const Consensus::BridgeV2Params& v2{EnsureBridgeV2Configured(consensus)};
            const Consensus::BridgeV2VaultEntry& entry{v2.vault};

            UniValue result{UniValue::VOBJ};
            result.pushKV("configured", v2.Valid());
            result.pushKV("activation_height", v2.activation_height);
            result.pushKV("burn_height", v2.burn_height);
            result.pushKV("origin_chain_id", entry.origin_chain_id);
            result.pushKV("vault", EvmHex(entry.vault_address));
            if (entry.vault_runtime_code_hash) {
                result.pushKV("vault_runtime_code_hash", EvmHex(*entry.vault_runtime_code_hash));
            }
            result.pushKV("token", EvmHex(entry.token_address));
            result.pushKV("token_runtime_code_hash", EvmHex(entry.token_runtime_code_hash));
            result.pushKV("origin_deployment_block", entry.origin_deployment_block);
            result.pushKV("verifier", EvmHex(v2.verifier.address));
            if (v2.verifier.runtime_code_hash) {
                result.pushKV("verifier_runtime_code_hash", EvmHex(*v2.verifier.runtime_code_hash));
            }
            result.pushKV("min_bridge_validators", v2.verifier.min_bridge_validators);
            result.pushKV("max_bridge_validators", v2.verifier.max_bridge_validators);
            result.pushKV("min_bridge_total_weight", v2.verifier.min_bridge_total_weight);
            if (v2.verifier.max_epoch_lag_seconds) {
                result.pushKV("verifier_max_epoch_lag", *v2.verifier.max_epoch_lag_seconds);
            }
            result.pushKV("max_deposit_raw", entry.max_deposit_raw);
            result.pushKV("max_per_block", entry.mint_caps.max_per_block);
            result.pushKV("max_per_epoch", entry.mint_caps.max_per_epoch);
            result.pushKV("epoch_length_blocks", entry.mint_caps.epoch_length_blocks);
            const auto asset{modern::ConfiguredBridgeV2AssetId(consensus)};
            if (asset) {
                result.pushKV("asset_id", asset->GetHex());
                result.pushKV("asset_id_evm", EvmHex(*asset));
            }
            if (const auto entry_id{modern::ConfiguredBridgeV2EntryId(consensus)}) {
                result.pushKV("vault_entry_id", entry_id->GetHex());
                result.pushKV("vault_entry_id_evm", EvmHex(*entry_id));
            }
            if (const auto registry_id{modern::ConfiguredBridgeV2RegistryId(consensus)}) {
                result.pushKV("registry_id_evm", EvmHex(*registry_id));
            }
            // Route (b) and (d3) factories. They are knowable before the
            // first start (DeployV2 nonces n+4 and n+5), so they never join
            // `unpinned`; an envelope without them omits the object.
            if (v2.deposit_forwarder || v2.exit_forwarder) {
                UniValue forwarders{UniValue::VOBJ};
                if (v2.deposit_forwarder) {
                    UniValue deposit{UniValue::VOBJ};
                    deposit.pushKV("factory", EvmHex(v2.deposit_forwarder->factory));
                    deposit.pushKV("init_code_hash", EvmHex(v2.deposit_forwarder->init_code_hash));
                    forwarders.pushKV("deposit", std::move(deposit));
                }
                if (v2.exit_forwarder) {
                    UniValue exit_pins{UniValue::VOBJ};
                    exit_pins.pushKV("factory", EvmHex(v2.exit_forwarder->factory));
                    exit_pins.pushKV("init_code_hash", EvmHex(v2.exit_forwarder->init_code_hash));
                    exit_pins.pushKV("dst_eid", v2.exit_forwarder->dst_eid);
                    forwarders.pushKV("exit", std::move(exit_pins));
                }
                result.pushKV("forwarders", std::move(forwarders));
            }
            UniValue unpinned{UniValue::VARR};
            if (!entry.vault_runtime_code_hash) unpinned.push_back("vault_runtime_code_hash");
            if (!v2.verifier.runtime_code_hash) unpinned.push_back("verifier_runtime_code_hash");
            if (!v2.verifier.max_epoch_lag_seconds) unpinned.push_back("verifier_max_epoch_lag");
            if (v2.successor && !v2.successor->entry.vault_runtime_code_hash) {
                unpinned.push_back("successor_vault_runtime_code_hash");
            }
            unpinned.push_back("lineage_id");
            result.pushKV("unpinned", std::move(unpinned));
            result.pushKV("unpinned_note",
                          "OI-3: the Vault V2 and Verifier V2 runtime code and the fresh lineage id commit to "
                          "blockHash(R_f - 1), which does not exist before the first block at or above A, so a "
                          "regtest pin file supplied before first start cannot carry them. B3 checks the "
                          "contracts through the certificates and leaves they accept; every one of these pins "
                          "is required before any non-regtest activation.");

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            const int next_height{tip ? tip->nHeight + 1 : 0};
            const bool active{consensus.BridgeV2RulesActive(next_height)};
            // B-23 (node changes section 7.6): from h_m the launch entry is
            // retired and the successor takes deposits and burns.
            const bool migration_active{consensus.BridgeV2MigrationActive(next_height)};
            result.pushKV("next_height", next_height);
            result.pushKV("active", active);
            result.pushKV("burns_active", consensus.BridgeV2BurnRulesActive(next_height));
            if (v2.successor) {
                result.pushKV("retired", migration_active);
                const Consensus::BridgeV2VaultEntry* deposit_entry{
                    v2.Entry(modern::ActiveBridgeV2Role(consensus, next_height))};
                result.pushKV("deposit_vault", EvmHex(deposit_entry->vault_address));
            }

            bool state_available{false};
            const node::BridgeStateIndex* index{nullptr};
            if (tip != nullptr) {
                node::BridgeStateTracker& tracker{chainstate.ModernBridgeState()};
                state_available = tracker.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *tip);
                if (state_available) index = &tracker.Index();
            }
            result.pushKV("state_available", state_available);

            UniValue light{UniValue::VOBJ};
            light.pushKV("trusted_checkpoint_root", EvmHex(v2.light_client.trusted_checkpoint_root));
            light.pushKV("trusted_checkpoint_slot", v2.light_client.trusted_checkpoint_slot);
            light.pushKV("genesis_validators_root", EvmHex(v2.light_client.genesis_validators_root));
            light.pushKV("fork_schedule_valid_through_epoch", v2.light_client.fork_schedule_valid_through_epoch);
            light.pushKV("bootstrapped", index && index->LightClientV2().has_value());
            if (index && index->LightClientV2()) {
                const bridge::LightClientStore& store{*index->LightClientV2()};
                const bridge::LightClientHeader& finalized{store.finalized_header};
                light.pushKV("period", store.period);
                light.pushKV("finalized_beacon_slot", finalized.beacon.slot);
                light.pushKV("finalized_beacon_root", EvmHex(finalized.beacon.HashTreeRoot()));
                light.pushKV("finalized_execution_block", finalized.execution.block_number);
                light.pushKV("finalized_execution_hash", EvmHex(finalized.execution.block_hash));
                // The mint rules' freshness bound (FinalizedHeadFresh, which
                // admits no lag at all when max_sync_lag_slots x 12 overflows)
                // and the wallets' horizon estimate
                // (modern::BridgeV2LightClientHorizonTime).
                const uint64_t finalized_time{finalized.execution.timestamp};
                const uint64_t lag_slots{v2.light_client.max_sync_lag_slots};
                const uint64_t lag_seconds{
                    lag_slots > std::numeric_limits<uint64_t>::max() / modern::BRIDGE_ETHEREUM_SECONDS_PER_SLOT
                        ? 0
                        : lag_slots * modern::BRIDGE_ETHEREUM_SECONDS_PER_SLOT};
                const uint64_t stale_after{finalized_time > std::numeric_limits<uint64_t>::max() - lag_seconds
                                               ? std::numeric_limits<uint64_t>::max()
                                               : finalized_time + lag_seconds};
                const int64_t candidate_time{tip ? std::max<int64_t>(GetTime(), tip->GetMedianTimePast() + 1) : 0};
                light.pushKV("finalized_execution_timestamp", finalized_time);
                light.pushKV("stale_after", stale_after);
                light.pushKV("fresh", candidate_time >= 0 && static_cast<uint64_t>(candidate_time) <= stale_after);
                light.pushKV("horizon_time", modern::BridgeV2LightClientHorizonTime(
                                                 v2.light_client.fork_schedule_valid_through_epoch,
                                                 finalized.beacon.slot, finalized_time));
                if (const auto& connection{index->LightClientV2LastConnected()}) {
                    light.pushKV("connected_height", connection->height);
                    light.pushKV("connected_block", connection->block_hash.GetHex());
                }
            }
            light.pushKV("anchors", index ? static_cast<uint64_t>(index->AnchorCountV2()) : 0);
            result.pushKV("light_client", std::move(light));

            result.pushKV("nullifiers",
                          index ? static_cast<uint64_t>(index->NullifierCount(bridge::BRIDGE_NULLIFIER_NAMESPACE_V2))
                                : 0);
            if (index && active && asset && entry.mint_caps.epoch_length_blocks > 0) {
                const uint64_t epoch{static_cast<uint64_t>(next_height - v2.activation_height) /
                                     entry.mint_caps.epoch_length_blocks};
                const CAmount minted{index->EpochMinted(*asset, epoch)};
                result.pushKV("mint_epoch", epoch);
                result.pushKV("epoch_minted", minted);
                result.pushKV("epoch_mint_headroom", std::max<CAmount>(0, entry.mint_caps.max_per_epoch - minted));
            }
            result.pushKV("withdrawals", index ? static_cast<uint64_t>(index->WithdrawalV2Count()) : 0);
            if (index) result.pushKV("withdrawal_root_evm", EvmHex(index->WithdrawalTreeV2().root));
            result.pushKV("empty_withdrawal_root_evm",
                          EvmHex(modern::WithdrawalZeroHashes()[modern::WITHDRAWAL_TREE_DEPTH]));

            // The fresh lineage projected for the next block from the synced
            // tip, as the mempool builds it; the burn gate and the deposit
            // status read it.
            std::string lineage_reason{"the bridge state is unavailable at the active tip"};
            std::optional<node::BridgeV2LineageContext> lineage;
            if (state_available && index) {
                lineage = node::MakeBridgeV2LineageContext(chainstate.ModernFinality(), chainstate.m_chain,
                                                           chainstate.m_blockman, consensus, *tip, *index,
                                                           lineage_reason);
            }

            // The mempool's V2 burn gate (validation.cpp): that lineage, the
            // connected kind 9 observations and the sticky conflict, at the
            // mempool's candidate time. It is the gate of the entry that
            // takes burns (the successor from h_m).
            const bool gate_evaluable{state_available && index && lineage};
            const int64_t candidate_time{
                gate_evaluable ? std::max<int64_t>(GetTime(), tip->GetMedianTimePast() + 1) : 0};
            std::optional<node::BridgeV2GateResult> burn_gate;
            if (gate_evaluable) {
                burn_gate = node::EvaluateBridgeV2BurnGate(&*lineage, *index, consensus, next_height, candidate_time);
            }
            result.pushKV("burn_gate", BridgeV2GateJson(burn_gate, lineage_reason));

            // Whether B3 has closed deposits for good (node changes section
            // 8.5): a closing row outranks an unavailable lineage, as in the
            // wallet's interfaces::Chain::bridgeV2DepositStatus.
            UniValue deposits{UniValue::VOBJ};
            {
                std::optional<std::string> closed;
                if (state_available && index && active) {
                    closed = node::BridgeV2DepositsClosedReason(*index, lineage ? &*lineage : nullptr, consensus);
                }
                if (closed) {
                    deposits.pushKV("status", "CLOSED_FOR_GOOD");
                    deposits.pushKV("reason", *closed);
                } else if (!active) {
                    deposits.pushKV("status", "UNAVAILABLE");
                    deposits.pushKV("reason", "bridge V2 rules are not active for the next block");
                } else if (!lineage) {
                    deposits.pushKV("status", "UNAVAILABLE");
                    deposits.pushKV("reason", lineage_reason);
                } else {
                    deposits.pushKV("status", "OPEN");
                }
            }
            result.pushKV("deposits", std::move(deposits));

            // Kind 9 observations, the reserve ledger and the sticky conflict
            // (node changes sections 7.1-7.2, 7.6 and 8.2-8.5).
            UniValue observations{UniValue::VOBJ};
            if (index) {
                for (const uint8_t subject : BRIDGE_V2_OBSERVATION_SUBJECT_LIST) {
                    if (const auto record{index->LatestObservationV2(subject)}) {
                        observations.pushKV(ObservationSubjectKey(subject), ObservationRecordJson(*record));
                    }
                }
            }
            result.pushKV("observations", std::move(observations));
            if (index) {
                result.pushKV("reserve", ReserveLedgerJson(*index, v2, Consensus::BridgeV2EntryRole::LAUNCH));
                if (const auto& conflict{index->ConflictV2()}) {
                    UniValue c{UniValue::VOBJ};
                    c.pushKV("reason", BridgeV2ConflictName(conflict->reason));
                    c.pushKV("height", conflict->height);
                    c.pushKV("block", conflict->block_hash.GetHex());
                    c.pushKV("anchor_block", conflict->anchor_block);
                    if (conflict->reason == bridge::BRIDGE_V2_CONFLICT_KIND13) {
                        c.pushKV("evidence_cert_id_evm", EvmHex(conflict->evidence_cert_id));
                        c.pushKV("evidence_checkpoint_index", conflict->evidence_checkpoint_index);
                        c.pushKV("evidence_epoch", conflict->evidence_epoch);
                    }
                    result.pushKV("conflict", std::move(c));
                }
            }
            if (v2.successor) {
                // The B-23 successor v' (node changes section 7.6).
                const Consensus::BridgeV2SuccessorEntry& s{*v2.successor};
                UniValue successor{UniValue::VOBJ};
                successor.pushKV("vault", EvmHex(s.entry.vault_address));
                if (s.entry.vault_runtime_code_hash) {
                    successor.pushKV("vault_runtime_code_hash", EvmHex(*s.entry.vault_runtime_code_hash));
                }
                successor.pushKV("predecessor", EvmHex(s.predecessor));
                successor.pushKV("asset_id_evm", EvmHex(s.asset_id));
                if (const auto successor_id{
                        modern::ConfiguredBridgeV2EntryId(consensus, Consensus::BridgeV2EntryRole::SUCCESSOR)}) {
                    successor.pushKV("vault_entry_id", successor_id->GetHex());
                    successor.pushKV("vault_entry_id_evm", EvmHex(*successor_id));
                }
                successor.pushKV("origin_deployment_block", s.entry.origin_deployment_block);
                successor.pushKV("max_deposit_raw", s.entry.max_deposit_raw);
                successor.pushKV("migration_height", s.migration_height);
                successor.pushKV("active", migration_active);
                if (index) {
                    successor.pushKV("reserve",
                                     ReserveLedgerJson(*index, v2, Consensus::BridgeV2EntryRole::SUCCESSOR));
                }
                UniValue sweep{UniValue::VOBJ};
                if (const auto payload{VaultSweepPayload(consensus)}) sweep.pushKV("payload_hex", HexStr(*payload));
                if (migration_active) {
                    // A sweep in the next block moves the launch entry's
                    // reserve capped by the wind-down headroom of its
                    // latest RESERVE_E (bridge::VaultSweepAmountV2), past
                    // its gate but for retirement.
                    if (index) {
                        if (const auto amount{VaultSweepAmountJson(*index, v2)}) sweep.pushKV("amount", *amount);
                    }
                    std::optional<node::BridgeV2GateResult> sweep_gate;
                    if (gate_evaluable) {
                        sweep_gate = node::EvaluateBridgeV2SweepGate(&*lineage, *index, consensus, next_height,
                                                                     candidate_time);
                    }
                    sweep.pushKV("gate", BridgeV2GateJson(sweep_gate, lineage_reason));
                }
                successor.pushKV("sweep", std::move(sweep));
                result.pushKV("successor", std::move(successor));
            }
            result.pushKV("observation_plan", ObservationPlanJson(v2, migration_active, index));
            return result;
        },
    };
}

static RPCHelpMan buildbridgeobservationv2()
{
    return RPCHelpMan{
        "buildbridgeobservationv2",
        "Build the canonical bridge payload of a kind 9 ETH_STATE_OBSERVATION record (node changes\n"
        "section 8.2) from eth_getProof results, for submitbridgecarrier. Take the subject's accounts and\n"
        "storage keys from getbridgev2info observation_plan, call eth_getProof(address, slots, block) at\n"
        "the anchor's execution block for each account, in order, and pass the results unchanged. The node\n"
        "requires exactly the plan's accounts and keys, verifies every account and storage proof (zero\n"
        "slots by exclusion) against the retained bridge V2 execution anchor's state root with the pinned\n"
        "code hashes, records B3's VERIFIER_E verdict for the next block on the fresh lineage projected\n"
        "from the active tip, and checks the record against the bridge state as the next block would at\n"
        "the current time, so it refuses a record the mempool would refuse (an anchor not newer than the\n"
        "subject's latest observation, a stale light client, an unjudgeable verifier). Addresses, slots\n"
        "and values never travel in the record. The B-23 successor subjects 18 and 19 are accepted only\n"
        "from the successor's migration height (getbridgev2info successor). Configured only by the\n"
        "regtest-only -b3bridgepins v2 section (every other chain returns an error). No private key is\n"
        "involved.\n",
        {
            {"subject", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "1 VERIFIER_E (Verifier V2 slots 0, 1, 2, 4, 6), 2 RESERVE_E (Vault V2 slots 0, 1, 3 and the "
             "token's balances[vault]), 3 TOKEN_FLAGS (token slots 0, 10 and isBlackListed[vault]), or, from "
             "a B-23 successor's migration height, 18 RESERVE_E_SUCCESSOR and 19 TOKEN_FLAGS_SUCCESSOR (the "
             "same reads of the successor vault)"},
            {"anchor_hash_evm", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
             "Retained bridge V2 execution anchor carrying a state root, as a raw Ethereum block hash "
             "(getbridgev2info observation_plan.anchor.hash_evm; optional 0x prefix)"},
            {"proofs", RPCArg::Type::ARR, RPCArg::Optional::NO,
             "eth_getProof results at the anchor's block, one per plan account, in plan order; other fields "
             "of the results are ignored",
             {
                 {"", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "One eth_getProof result",
                  {
                      {"address", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The plan account's address"},
                      {"accountProof", RPCArg::Type::ARR, RPCArg::Optional::NO, "State-trie nodes (1-64)",
                       {{"node", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "RLP trie node"}}},
                      {"storageProof", RPCArg::Type::ARR, RPCArg::Optional::NO, "One entry per plan slot, in order",
                       {
                           {"", RPCArg::Type::OBJ, RPCArg::Optional::OMITTED, "",
                            {
                                {"key", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "The plan slot (32 bytes, or a shorter quantity)"},
                                {"proof", RPCArg::Type::ARR, RPCArg::Optional::NO, "Storage-trie nodes (0-64); for an account without storage the empty proof, or the empty trie's single node 0x80 as some clients return it (the record carries the empty proof)",
                                 {{"node", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "RLP trie node"}}},
                            }},
                       }},
                  }},
             }},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Kind 9 record",
                  {
                      {RPCResult::Type::STR_HEX, "payload_hex", "Canonical type-10 v1 bridge payload for submitbridgecarrier"},
                      {RPCResult::Type::NUM, "subject", "Kind 9 subject number"},
                      {RPCResult::Type::STR, "name", "VERIFIER_E, RESERVE_E, TOKEN_FLAGS, RESERVE_E_SUCCESSOR or TOKEN_FLAGS_SUCCESSOR"},
                      {RPCResult::Type::NUM, "verdict", "Recorded verdict: for a LIVE VERIFIER_E, B3's bit 0 SETS_MISMATCH (E4) and bit 1 CERT_CONFLICT (E5, which sets the sticky conflict when the record connects); otherwise 0"},
                      {RPCResult::Type::NUM, "anchor_block", "Ethereum execution block of the anchor"},
                      {RPCResult::Type::STR_HEX, "anchor_hash_evm", "The anchor's hash (raw bytes)"},
                      {RPCResult::Type::NUM, "t_obs", "The anchor's execution timestamp, the observation time the gate ages"},
                      {RPCResult::Type::NUM, "next_height", "B3 height the record was checked for"},
                      {RPCResult::Type::OBJ, "values", "Decoded storage values and observed code hashes (the fields of the subject)",
                       ObservedValueResults(std::nullopt)},
                  }},
        RPCExamples{HelpExampleCli("buildbridgeobservationv2",
                                   "2 \"0x<anchor_hash>\" '[{\"address\":\"0x<vault>\",\"accountProof\":[\"0x<node>\"],"
                                   "\"storageProof\":[{\"key\":\"0x<slot>\",\"proof\":[\"0x<node>\"]}]}, ...]'")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const Consensus::BridgeV2Params& v2{EnsureBridgeV2Configured(consensus)};
            if (!v2.Valid()) {
                throw JSONRPCError(RPC_MISC_ERROR, "The bridge V2 configuration is incomplete; kind 9 records stay inactive");
            }
            const int64_t subject_number{request.params[0].getInt<int64_t>()};
            if (subject_number < 0 || subject_number > std::numeric_limits<uint8_t>::max() ||
                !node::BridgeObservationSlotV2(static_cast<uint8_t>(subject_number))) {
                throw JSONRPCError(RPC_INVALID_PARAMETER,
                                   "subject must be 1 (VERIFIER_E), 2 (RESERVE_E) or 3 (TOKEN_FLAGS), or from a "
                                   "successor's migration height 18 (RESERVE_E_SUCCESSOR) or 19 "
                                   "(TOKEN_FLAGS_SUCCESSOR)");
            }
            const uint8_t subject{static_cast<uint8_t>(subject_number)};
            // B-23 successor subjects (node changes section 7.6) exist only
            // from h_m; refuse them before reading proofs planned against a
            // vault that is not active yet. The block check below repeats it
            // at the definitive next height.
            const bool successor_subject{IsSuccessorObservationSubject(subject)};
            const auto require_successor_active{[&](const int next_height) {
                if (!consensus.BridgeV2MigrationActive(next_height)) {
                    throw JSONRPCError(
                        RPC_MISC_ERROR,
                        v2.successor ? strprintf("Successor observations are not active for the next block (height "
                                                 "%d; successor migration height %d)",
                                                 next_height, v2.successor->migration_height)
                                     : std::string{"Successor observations are not active for the next block (no "
                                                   "successor vault entry is pinned)"});
                }
            }};
            if (successor_subject) {
                require_successor_active(WITH_LOCK(cs_main, return chainman.ActiveChain().Height() + 1));
            }
            const uint256 anchor_hash{ParseEvmHash(request.params[1], "anchor_hash_evm")};
            const bridge::ObservationPins pins{
                bridge::ObservationPinsFromParams(v2, bridge::EthObservationEntryRole(subject))};
            const std::vector<bridge::ObservationAccountRequest> plan{bridge::ObservationRequests(subject, pins)};
            bridge::BridgeEthStateObservationV2 observation;
            observation.subject = subject;
            observation.anchor_hash = anchor_hash;
            observation.accounts = ParseObservationProofs(request.params[2], plan);

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            if (tip == nullptr) throw JSONRPCError(RPC_MISC_ERROR, "The active chain has no tip");
            const int next_height{tip->nHeight + 1};
            if (!consensus.BridgeV2RulesActive(next_height)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   strprintf("Kind 9 records are not active for the next block (height %d; bridge V2 "
                                             "activation height %d)",
                                             next_height, v2.activation_height));
            }
            if (successor_subject) require_successor_active(next_height);
            node::BridgeStateTracker& tracker{chainstate.ModernBridgeState()};
            if (!tracker.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *tip)) {
                throw JSONRPCError(RPC_MISC_ERROR, "The bridge state is unavailable at the active tip");
            }
            const node::BridgeStateIndex& index{tracker.Index()};
            const auto anchor{index.AnchorV2(anchor_hash)};
            if (!anchor) {
                throw JSONRPCError(RPC_INVALID_PARAMETER,
                                   "anchor_hash_evm is not a retained bridge V2 execution anchor on the active chain");
            }
            if (anchor->state_root.IsNull()) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "The anchor's execution header carried no state root");
            }
            std::string error;
            const auto observed{bridge::VerifyEthStateObservationV2(observation, anchor->state_root, pins, error)};
            if (!observed) {
                throw JSONRPCError(RPC_VERIFY_ERROR, "The proofs do not verify against the anchor: " + error);
            }

            // The fresh lineage projected for the next block, as mempool
            // admission builds it for every kind 9 record.
            const auto lineage{node::MakeBridgeV2LineageContext(chainstate.ModernFinality(), chainstate.m_chain,
                                                                chainstate.m_blockman, consensus, *tip, index,
                                                                error)};
            if (!lineage) {
                throw JSONRPCError(RPC_MISC_ERROR, "The fresh finality lineage is unavailable at the active tip: " + error);
            }
            const auto* verifier{std::get_if<bridge::VerifierStateV2>(&*observed)};
            if (verifier && verifier->status == bridge::VERIFIER_STATUS_LIVE) {
                const auto verdict{node::VerifierVerdictV2(*verifier, *lineage, consensus, index, next_height, error)};
                if (!verdict) {
                    throw JSONRPCError(RPC_VERIFY_ERROR, "B3 cannot judge this VERIFIER_E observation: " + error);
                }
                observation.verdict = *verdict;
            }

            const bridge::BridgeRecordV1 record{bridge::BridgeRecordKindV1::ETH_STATE_OBSERVATION, observation};
            const auto mpa{bridge::MakeBridgeMpaRecord(record, bridge::BRIDGE_MPT_LIMITS_V2)};
            const auto binding{mpa ? modern::MakeBridgeBindingOutput(*mpa) : std::nullopt};
            if (!mpa || !binding) {
                throw JSONRPCError(RPC_INVALID_PARAMETER,
                                   "The proofs exceed the kind 9 record limits (64 nodes of at most 1,024 bytes and "
                                   "11,264 bytes per node list; 32 KiB per record)");
            }
            // The bridge state's own verdict for the next block, as wallet
            // prevalidation runs it: a carrier-shaped probe with the binding
            // output (its input is never looked up).
            CMutableTransaction probe;
            probe.version = CTransaction::CURRENT_VERSION;
            probe.vin.resize(1);
            probe.vin[0].prevout = COutPoint{Txid::FromUint256(uint256::ONE), 0};
            probe.vout = {*binding};
            probe.mpa = {*mpa};
            const int64_t candidate_time{std::max<int64_t>(GetTime(), tip->GetMedianTimePast() + 1)};
            node::BridgeTxAuthorization authorization;
            if (!index.VerifyTransaction(CTransaction{probe}, next_height, candidate_time, consensus, authorization,
                                         error, &*lineage)) {
                throw JSONRPCError(RPC_VERIFY_REJECTED, "The next block would refuse this observation: " + error);
            }

            UniValue result{UniValue::VOBJ};
            result.pushKV("payload_hex", HexStr(mpa->payload));
            result.pushKV("subject", int{subject});
            result.pushKV("name", ObservationSubjectName(subject));
            result.pushKV("verdict", int{observation.verdict});
            result.pushKV("anchor_block", anchor->block_number);
            result.pushKV("anchor_hash_evm", EvmHex(anchor->block_hash));
            result.pushKV("t_obs", static_cast<int64_t>(anchor->execution_timestamp));
            result.pushKV("next_height", next_height);
            result.pushKV("values", ObservedValuesJson(*observed));
            return result;
        },
    };
}

//! RPC result fields of a stored route (d3) exit block (node changes section
//! 7.2 item 5): ExitParams p, the pinned factory, F_x and its salt.
static std::vector<RPCResult> BridgeExitParamsResultsV2()
{
    return {
        {RPCResult::Type::NUM, "version", "Exit block version (1)"},
        {RPCResult::Type::NUM, "dst_eid", "ExitParams.dstEid: LayerZero destination endpoint id, the pinned exit factory's DST_EID"},
        {RPCResult::Type::STR_HEX, "to", "ExitParams.to: 32-byte destination address word (raw bytes)"},
        {RPCResult::Type::NUM, "max_bridge_fee_bps", "ExitParams.maxBridgeFeeBps: OFT slippage bound in basis points (at most 50)"},
        {RPCResult::Type::NUM, "fee_cap", "ExitParams.feeCap: largest relayer fee one forward may take (raw six-decimal units)"},
        {RPCResult::Type::STR_HEX, "refund_eoa", "ExitParams.refundEOA: the only account that may withdraw an unforwarded balance on Ethereum"},
        {RPCResult::Type::STR_HEX, "factory", "Pinned B3OftExitFactory address"},
        {RPCResult::Type::STR_HEX, "account", "F_x = factory.accountOf(p), the leaf's recipient"},
        {RPCResult::Type::STR_HEX, "salt", "exitSalt(p), the CREATE2 salt (raw bytes)"},
    };
}

static UniValue BridgeExitParamsJsonV2(const Consensus::BridgeV2ExitForwarderPins& pins,
                                       const modern::ExitForwarderParamsV2& p)
{
    UniValue out{UniValue::VOBJ};
    out.pushKV("version", modern::EXIT_FORWARDER_BLOCK_VERSION_V1);
    out.pushKV("dst_eid", p.dst_eid);
    out.pushKV("to", EvmHex(p.to));
    out.pushKV("max_bridge_fee_bps", p.max_bridge_fee_bps);
    out.pushKV("fee_cap", p.fee_cap);
    out.pushKV("refund_eoa", EvmHex(p.refund_eoa));
    out.pushKV("factory", EvmHex(pins.factory));
    out.pushKV("account", EvmHex(modern::ExitForwarderAddressV2(pins, p)));
    out.pushKV("salt", EvmHex(modern::ExitForwarderSaltV2(p)));
    return out;
}

static RPCHelpMan getbridgewithdrawals()
{
    return RPCHelpMan{
        "getbridgewithdrawals",
        "List the confirmed bridge V2 withdrawals (leaves V2) of the active chain in withdrawal id order,\n"
        "from from_id, at most count of them (node changes section 11.1). A route (d3) burn's exit block,\n"
        "stored with its leaf, is returned as exit, so the exit parameters p of its exit forwarder F_x stay\n"
        "recoverable without the burning wallet (C-7): refund_eoa can withdrawOnEthereum(p, ...) a balance\n"
        "no forward sent. Prove a leaf with getbridgewithdrawalproofv2 (source_txid, burn_output_index).\n"
        "Configured only by the regtest-only -b3bridgepins v2 section.\n",
        {
            {"from_id", RPCArg::Type::NUM, RPCArg::Default{0}, "First withdrawal id"},
            {"count", RPCArg::Type::NUM, RPCArg::Default{100}, "Most withdrawals returned, 1 to 1000"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "Bridge V2 withdrawals",
                  {
                      {RPCResult::Type::NUM, "withdrawals_total", "Confirmed V2 withdrawals on the active chain"},
                      {RPCResult::Type::ARR, "withdrawals", "From from_id, in id order",
                       {
                           {RPCResult::Type::OBJ, "", "",
                            {
                                {RPCResult::Type::NUM, "withdrawal_id", "Leaf V2 id"},
                                {RPCResult::Type::STR_HEX, "source_txid", "Burn transaction id (a sweep: its carrier)"},
                                {RPCResult::Type::NUM, "burn_output_index", "Burn output index (a sweep: the carrier's binding output)"},
                                {RPCResult::Type::NUM, "b3_height", "B3 height of the leaf"},
                                {RPCResult::Type::STR_HEX, "b3_block", "B3 block that connected the leaf"},
                                {RPCResult::Type::STR, "entry", "Vault entry whose ledger counts the leaf: launch or successor"},
                                {RPCResult::Type::BOOL, "sweep", "Whether the leaf is a kind 16 vault sweep"},
                                {RPCResult::Type::STR_HEX, "vault", "Vault the leaf names"},
                                {RPCResult::Type::STR_HEX, "token", "Origin token"},
                                {RPCResult::Type::STR_HEX, "recipient", "Ethereum recipient (route d3: F_x)"},
                                {RPCResult::Type::NUM, "amount_raw", "Raw six-decimal token amount"},
                                {RPCResult::Type::STR_HEX, "withdrawal_leaf", "keccak256 of the 180-byte leaf V2 preimage"},
                                {RPCResult::Type::OBJ, "exit", /*optional=*/true, "Route (d3) only: the burn's exit block", BridgeExitParamsResultsV2()},
                            }},
                       }},
                  }},
        RPCExamples{HelpExampleCli("getbridgewithdrawals", "") + HelpExampleCli("getbridgewithdrawals", "0 10") +
                    HelpExampleRpc("getbridgewithdrawals", "0, 10")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            const uint64_t from_id{request.params[0].isNull() ? 0 : request.params[0].getInt<uint64_t>()};
            const int count{request.params[1].isNull() ? 100 : request.params[1].getInt<int>()};
            if (count < 1 || count > 1000) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "count must be in the range [1, 1000]");
            }
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const Consensus::BridgeV2Params& v2{EnsureBridgeV2Configured(consensus)};

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            node::BridgeStateTracker& tracker{chainstate.ModernBridgeState()};
            if (!tip || !tracker.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *tip)) {
                throw JSONRPCError(RPC_MISC_ERROR, "Bridge state is unavailable at the active tip");
            }
            const node::BridgeStateIndex& index{tracker.Index()};
            const uint64_t total{index.WithdrawalV2Count()};
            UniValue withdrawals{UniValue::VARR};
            for (uint64_t id{from_id}; id < total && id - from_id < static_cast<uint64_t>(count); ++id) {
                const auto confirmed{index.WithdrawalV2(id)};
                if (!confirmed) {
                    throw JSONRPCError(RPC_MISC_ERROR, "Bridge V2 withdrawal ids are not contiguous");
                }
                const modern::BridgeWithdrawalV2& w{confirmed->withdrawal};
                UniValue item{UniValue::VOBJ};
                item.pushKV("withdrawal_id", w.withdrawal_id);
                item.pushKV("source_txid", confirmed->transaction_id.GetHex());
                item.pushKV("burn_output_index", confirmed->burn_output_index);
                item.pushKV("b3_height", w.b3_height);
                item.pushKV("b3_block", confirmed->connected_block.GetHex());
                item.pushKV("entry", confirmed->entry == static_cast<uint8_t>(Consensus::BridgeV2EntryRole::SUCCESSOR)
                                         ? "successor"
                                         : "launch");
                item.pushKV("sweep", confirmed->sweep);
                item.pushKV("vault", EvmHex(w.vault));
                item.pushKV("token", EvmHex(w.token));
                item.pushKV("recipient", EvmHex(w.recipient));
                item.pushKV("amount_raw", w.amount);
                item.pushKV("withdrawal_leaf", EvmHex(confirmed->leaf));
                if (confirmed->exit) {
                    if (!v2.exit_forwarder) {
                        throw JSONRPCError(RPC_MISC_ERROR, "A stored exit block has no pinned exit forwarder");
                    }
                    item.pushKV("exit", BridgeExitParamsJsonV2(*v2.exit_forwarder, *confirmed->exit));
                }
                withdrawals.push_back(std::move(item));
            }
            UniValue result{UniValue::VOBJ};
            result.pushKV("withdrawals_total", total);
            result.pushKV("withdrawals", std::move(withdrawals));
            return result;
        },
    };
}

static RPCHelpMan getbridgewithdrawalproofv2()
{
    return RPCHelpMan{
        "getbridgewithdrawalproofv2",
        "Build the exact B3VaultV2.release artifacts for a confirmed bUSD V2 burn, identified by its\n"
        "stable transaction id and BURN output, under the fresh-lineage (digest V2) certificate carried\n"
        "by certificate_block. The withdrawal id and leaf V2 come only from active-chain state, so an\n"
        "unconfirmed or reorganized burn fails closed. The certificate is re-judged from validated block\n"
        "data (as getfinalitylineagecertificate does) and must certify a height at or above the burn,\n"
        "carry the active V2 withdrawal root and be signed by a committee the Verifier V2 pins qualify\n"
        "to record a root. Relay that certificate first (getfinalitylineagecertificate); the vault then\n"
        "pays under any root the verifier accepted at or above b3_height, once per withdrawal id. Every\n"
        "leaf of the prefix, its active-chain connection and the root are recomputed. With a B-23\n"
        "successor (node changes section 7.6) a leaf names the launch vault or the successor vault, and a\n"
        "kind 16 VAULT_SWEEP leaf names the launch vault and pays the successor vault. A route (d3) burn's\n"
        "exit block, stored with its leaf by the bridge index (no block is read), is returned as exit: the\n"
        "leaf pays its exit forwarder F_x, which B3OftExitFactory.forward then sends through the OFT\n"
        "adapter (B3RelayBatch.relayWithForwards releases and forwards in one call). Configured\n"
        "only by the regtest-only -b3bridgepins v2 section. This RPC handles no Ethereum private key; the\n"
        "account that submits the calldata pays gas.\n",
        {
            {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
             "Confirmed B3 bridge V2 burn (or kind 16 vault-sweep carrier) transaction id"},
            {"burn_vout", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "Exact bUSD V2 BURN output index returned by bridgewithdraw; for a kind 16 vault sweep, the "
             "carrier's binding output (binding_vout of submitbridgecarrier, 1)"},
            {"certificate_block", RPCArg::Type::NUM, RPCArg::Optional::NO,
             "Active-chain block (hash or height) whose coinbase carries the fresh-lineage certificate",
             RPCArgOptions{.skip_type_check = true, .type_str = {"", "string or numeric"}}},
        },
        RPCResult{RPCResult::Type::OBJ, "", "B3VaultV2 release artifacts",
                  {
                      {RPCResult::Type::NUM, "withdrawal_id", "Consensus-assigned V2 withdrawal id"},
                      {RPCResult::Type::STR_HEX, "source_txid", "B3 burn transaction id"},
                      {RPCResult::Type::NUM, "burn_output_index", "Exact bUSD V2 BURN output (a vault sweep's binding output)"},
                      {RPCResult::Type::NUM, "b3_height", "B3 burn height (leaf b3Height)"},
                      {RPCResult::Type::STR_HEX, "b3_block", "Active-chain burn block (display order)"},
                      {RPCResult::Type::STR_HEX, "asset_id", "bUSD V2 AssetId (display order)"},
                      {RPCResult::Type::STR_HEX, "asset_id_evm", "Raw AssetId bytes (Vault V2 B3_ASSET_ID)"},
                      {RPCResult::Type::NUM, "destination_chain_id", "Ethereum chain id the leaf names"},
                      {RPCResult::Type::STR_HEX, "vault", "Vault V2 address the leaf names"},
                      {RPCResult::Type::STR_HEX, "token", "Origin token the leaf names"},
                      {RPCResult::Type::STR_HEX, "recipient", "Ethereum recipient"},
                      {RPCResult::Type::NUM, "amount_raw", "Raw six-decimal token amount"},
                      {RPCResult::Type::BOOL, "sweep", /*optional=*/true, "With a pinned B-23 successor only: whether the leaf is a kind 16 vault sweep (it names the launch vault and pays the successor vault, which counts it once absorb() runs)"},
                      {RPCResult::Type::OBJ, "exit", /*optional=*/true, "Only when the burn's kind 6 record carries a route (d3) exit block (node changes section 7.2 item 5): its ExitParams p, as the bridge index stores them with the leaf. The recipient is F_x = accountOf(p); forward it with B3OftExitFactory.forward(p, fee, feeRecipient, nativeRefundTo), fee <= fee_cap, or B3RelayBatch.relayWithForwards",
                       BridgeExitParamsResultsV2()},
                      {RPCResult::Type::STR_HEX, "leaf_preimage", "The 180-byte leaf V2 preimage"},
                      {RPCResult::Type::STR_HEX, "withdrawal_leaf", "keccak256(leaf_preimage)"},
                      {RPCResult::Type::STR_HEX, "withdrawal_root", "V2 withdrawal root the certificate carries"},
                      {RPCResult::Type::ARR_FIXED, "path", "32 ordered siblings, leaf level first",
                       {{RPCResult::Type::STR_HEX, "", "Sibling hash"}}},
                      {RPCResult::Type::OBJ, "certificate", "The selected fresh-lineage certificate",
                       {
                           {RPCResult::Type::NUM, "inclusion_height", "B3 certificate inclusion height"},
                           {RPCResult::Type::STR_HEX, "inclusion_block", "Inclusion hash (display order)"},
                           {RPCResult::Type::NUM, "height", "FinalizedBlockV2.height, the certified checkpoint"},
                           {RPCResult::Type::STR_HEX, "block_hash", "Certified hash (display order)"},
                           {RPCResult::Type::NUM, "epoch", "FinalizedBlockV2.epoch (signing epoch)"},
                           {RPCResult::Type::NUM, "checkpoint_index", "FinalizedBlockV2.checkpointIndex"},
                           {RPCResult::Type::STR_HEX, "cert_id", "keccak256(FinalizedBlockV2)"},
                           {RPCResult::Type::NUM, "signing_validator_count", "Signing-committee member count"},
                           {RPCResult::Type::NUM, "signing_total_weight", "Signing-committee weight in whole modern B3"},
                       }},
                      {RPCResult::Type::STR, "function", "Solidity signature of the encoded call"},
                      {RPCResult::Type::STR_HEX, "calldata", "Exact B3VaultV2.release calldata"},
                      {RPCResult::Type::BOOL, "private_key_required_by_rpc", "Always false"},
                      {RPCResult::Type::STR, "gas_payer", "Who pays Ethereum transaction gas"},
                  }},
        RPCExamples{HelpExampleCli(
            "getbridgewithdrawalproofv2",
            "\"0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\" 0 300")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            const Txid source_txid{Txid::FromUint256(ParseHashV(request.params[0], "txid"))};
            const uint64_t raw_burn_output_index{request.params[1].getInt<uint64_t>()};
            if (raw_burn_output_index > std::numeric_limits<uint32_t>::max()) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "burn_vout exceeds uint32");
            }
            const uint32_t burn_output_index{static_cast<uint32_t>(raw_burn_output_index)};
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            const Consensus::BridgeV2Params& v2{EnsureBridgeV2Configured(consensus)};
            EnsureFreshLineageConfigured(consensus);
            const CBlockIndex* inclusion{ParseHashOrHeight(request.params[2], chainman)};

            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const CBlockIndex* tip{chainstate.m_chain.Tip()};
            const auto asset{modern::ConfiguredBridgeV2AssetId(consensus)};
            if (!tip || !asset) {
                throw JSONRPCError(RPC_MISC_ERROR, "Bridge V2 consensus pins are incomplete");
            }
            node::BridgeStateTracker& bridge_tracker{chainstate.ModernBridgeState()};
            if (!bridge_tracker.Sync(chainstate.m_chain, chainstate.m_blockman, consensus, *tip)) {
                throw JSONRPCError(RPC_MISC_ERROR, "Bridge state is unavailable at the active tip");
            }
            const node::BridgeStateIndex& index{bridge_tracker.Index()};
            const auto confirmed{index.WithdrawalV2(node::BridgeWithdrawalId{source_txid, burn_output_index})};
            if (!confirmed) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
                                   "Burn source is not a confirmed V2 withdrawal on the active chain");
            }
            if (!inclusion || chainstate.m_chain[inclusion->nHeight] != inclusion) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY, "Certificate block is not on the active chain");
            }

            std::string error;
            const auto context{BuildFreshCertificateContext(chainstate, consensus, *inclusion, std::nullopt, error)};
            if (!context) throw JSONRPCError(RPC_MISC_ERROR, error);
            const node::FreshLineageRelayArtifacts& artifacts{context->artifacts};
            const modern::FinalizedBlockV2& fb{artifacts.fb};
            if (fb.height < static_cast<uint64_t>(v2.activation_height)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Selected certificate is below the bridge V2 activation height and carries no "
                                   "withdrawal root");
            }
            if (fb.height < confirmed->withdrawal.b3_height) {
                throw JSONRPCError(RPC_MISC_ERROR, "Selected certificate does not cover the withdrawal");
            }
            if (fb.height > static_cast<uint64_t>(tip->nHeight)) {
                throw JSONRPCError(RPC_MISC_ERROR, "Certificate finalizes beyond the active tip");
            }
            const int certified_height{static_cast<int>(fb.height)};
            const CBlockIndex* certified_index{chainstate.m_chain[certified_height]};
            if (!certified_index || certified_index->GetBlockHash() != fb.block_hash) {
                throw JSONRPCError(RPC_MISC_ERROR, "Certificate finalized block is not on the active chain");
            }
            // Verifier V2 step 9 records a root only from a qualified signing
            // committee; any other certificate would leave the leaf unpayable.
            const modern::ValidatorSetHeader& signing{artifacts.signing_header};
            if (signing.validator_count < v2.verifier.min_bridge_validators ||
                signing.validator_count > v2.verifier.max_bridge_validators ||
                signing.total_weight < v2.verifier.min_bridge_total_weight) {
                throw JSONRPCError(RPC_MISC_ERROR, "Selected certificate cannot authorize a Verifier V2 root");
            }
            const auto expected_root{index.WithdrawalRootV2AtHeight(certified_height)};
            if (!expected_root || *expected_root != fb.withdrawal_root) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Certificate withdrawal root disagrees with active bridge V2 state");
            }
            const uint64_t withdrawal_id{confirmed->withdrawal.withdrawal_id};
            const auto requests{index.WithdrawalsV2Through(certified_height)};
            if (!requests || withdrawal_id >= requests->size()) {
                throw JSONRPCError(RPC_INVALID_ADDRESS_OR_KEY,
                                   "Withdrawal is not present in the selected certificate's root");
            }
            if (!(requests->at(withdrawal_id) == *confirmed)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Confirmed burn source does not match the certified withdrawal prefix");
            }
            std::vector<modern::BridgeWithdrawalV2> withdrawals;
            withdrawals.reserve(requests->size());
            for (const node::BridgeWithdrawalV2Request& prefix_request : *requests) {
                const modern::BridgeWithdrawalV2& w{prefix_request.withdrawal};
                const auto leaf{modern::BridgeWithdrawalLeafV2(w)};
                const CBlockIndex* connected{prefix_request.connected_height < 0
                                                 ? nullptr
                                                 : chainstate.m_chain[prefix_request.connected_height]};
                // A leaf names the vault entry whose ledger counts it: the
                // launch vault, or from a B-23 migration the successor (same
                // chain, token and AssetId). A sweep names the launch vault
                // and pays the successor vault.
                const Consensus::BridgeV2VaultEntry* named{
                    prefix_request.entry <= static_cast<uint8_t>(Consensus::BridgeV2EntryRole::SUCCESSOR)
                        ? v2.Entry(static_cast<Consensus::BridgeV2EntryRole>(prefix_request.entry))
                        : nullptr};
                const bool sweep_consistent{
                    !prefix_request.sweep ||
                    (prefix_request.entry == static_cast<uint8_t>(Consensus::BridgeV2EntryRole::LAUNCH) &&
                     v2.successor && w.recipient == v2.successor->entry.vault_address)};
                if (!leaf || *leaf != prefix_request.leaf || !connected ||
                    connected->GetBlockHash() != prefix_request.connected_block || !named || !sweep_consistent ||
                    w.destination_chain_id != named->origin_chain_id || w.asset_id != *asset ||
                    w.vault != named->vault_address || w.token != named->token_address) {
                    throw JSONRPCError(RPC_MISC_ERROR,
                                       "Withdrawal V2 prefix contains mismatched active-chain or vault-entry data");
                }
                withdrawals.push_back(w);
            }
            const auto proof{bridge::BuildWithdrawalV2RelayArtifacts(withdrawals, withdrawal_id, *expected_root, error)};
            if (!proof) throw JSONRPCError(RPC_MISC_ERROR, error);
            const node::BridgeWithdrawalV2Request& burn{requests->at(withdrawal_id)};
            // Route (d3): the exit block check 5 verified, stored with the
            // leaf (consensus admits one only under a pinned exit forwarder).
            const std::optional<modern::ExitForwarderParamsV2>& exit_params{burn.exit};
            if (exit_params &&
                (!v2.exit_forwarder ||
                 modern::ExitForwarderAddressV2(*v2.exit_forwarder, *exit_params) != proof->withdrawal.recipient)) {
                throw JSONRPCError(RPC_MISC_ERROR,
                                   "Burn exit forwarder does not match the withdrawal recipient");
            }

            UniValue result{UniValue::VOBJ};
            result.pushKV("withdrawal_id", withdrawal_id);
            result.pushKV("source_txid", burn.transaction_id.GetHex());
            result.pushKV("burn_output_index", burn.burn_output_index);
            result.pushKV("b3_height", proof->withdrawal.b3_height);
            result.pushKV("b3_block", burn.connected_block.GetHex());
            result.pushKV("asset_id", asset->GetHex());
            result.pushKV("asset_id_evm", EvmHex(*asset));
            result.pushKV("destination_chain_id", proof->withdrawal.destination_chain_id);
            result.pushKV("vault", EvmHex(proof->withdrawal.vault));
            result.pushKV("token", EvmHex(proof->withdrawal.token));
            result.pushKV("recipient", EvmHex(proof->withdrawal.recipient));
            result.pushKV("amount_raw", proof->withdrawal.amount);
            if (v2.successor) result.pushKV("sweep", burn.sweep);
            if (exit_params) result.pushKV("exit", BridgeExitParamsJsonV2(*v2.exit_forwarder, *exit_params));
            result.pushKV("leaf_preimage", EvmHex(proof->leaf_preimage));
            result.pushKV("withdrawal_leaf", EvmHex(proof->leaf));
            result.pushKV("withdrawal_root", EvmHex(proof->root));
            UniValue path{UniValue::VARR};
            for (const uint256& sibling : proof->path) path.push_back(EvmHex(sibling));
            result.pushKV("path", std::move(path));
            UniValue certificate{UniValue::VOBJ};
            certificate.pushKV("inclusion_height", context->inclusion_height);
            certificate.pushKV("inclusion_block", context->inclusion_hash.GetHex());
            certificate.pushKV("height", fb.height);
            certificate.pushKV("block_hash", fb.block_hash.GetHex());
            certificate.pushKV("epoch", fb.epoch);
            certificate.pushKV("checkpoint_index", fb.checkpoint_index);
            certificate.pushKV("cert_id", EvmHex(context->cert_id));
            certificate.pushKV("signing_validator_count", signing.validator_count);
            certificate.pushKV("signing_total_weight", signing.total_weight);
            result.pushKV("certificate", std::move(certificate));
            result.pushKV("function", std::string{bridge::VAULT_V2_RELEASE_SIGNATURE});
            result.pushKV("calldata", EvmHex(proof->release_calldata));
            result.pushKV("private_key_required_by_rpc", false);
            result.pushKV("gas_payer", "permissionless Ethereum submitter");
            return result;
        },
    };
}

static RPCHelpMan getfinalitylineagevotes()
{
    return RPCHelpMan{
        "getfinalitylineagevotes",
        "Return the verified fresh-lineage votes held by the local pool that are still useful on the\n"
        "active chain (regtest drill: the same votes are gossiped over the P2P message finsigv2).\n",
        {},
        RPCResult{RPCResult::Type::ARR, "", "Votes, newest checkpoint first",
                  {{RPCResult::Type::OBJ, "", "Vote",
                    {
                        {RPCResult::Type::STR_HEX, "lineage_id", "Fresh lineage id"},
                        {RPCResult::Type::NUM, "epoch", "Signing fresh epoch"},
                        {RPCResult::Type::NUM, "height", "Checkpoint height"},
                        {RPCResult::Type::NUM, "index", "Member index in Set'_epoch"},
                        {RPCResult::Type::STR_HEX, "signature", "Compressed BLS signature over digest V2"},
                        {RPCResult::Type::STR_HEX, "hex", "The 148-byte serialized vote for submitfinalitylineagevote"},
                    }}}},
        RPCExamples{HelpExampleCli("getfinalitylineagevotes", "")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            EnsureFreshLineageConfigured(consensus);
            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const node::BridgeStateIndex* bridge_index{nullptr};
            const node::FinalityTracker* tracker{SyncFinalityAtTip(chainstate, consensus, bridge_index)};
            if (!tracker) throw JSONRPCError(RPC_MISC_ERROR, "Finality state is unavailable at the active tip");
            UniValue out{UniValue::VARR};
            for (const node::FreshLineageSig& sig : chainstate.FinalitySignatures().Fresh().VerifiedSignatures(
                     *tracker, chainstate.m_chain, consensus, bridge_index)) {
                DataStream ss;
                ss << sig;
                UniValue vote{UniValue::VOBJ};
                vote.pushKV("lineage_id", EvmHex(sig.lineage_id));
                vote.pushKV("epoch", sig.epoch);
                vote.pushKV("height", sig.height);
                vote.pushKV("index", sig.index);
                vote.pushKV("signature", HexStr(sig.signature));
                vote.pushKV("hex", HexStr(ss));
                out.push_back(std::move(vote));
            }
            return out;
        },
    };
}

static RPCHelpMan submitfinalitylineagevote()
{
    return RPCHelpMan{
        "submitfinalitylineagevote",
        "Submit one serialized fresh-lineage vote to the local pool (regtest drill; votes normally travel\n"
        "over the P2P message finsigv2, and an accepted vote is replayed to peers from the pool). The vote\n"
        "is fully verified (lineage id, grid, depth, epoch, member index, BLS over digest V2) before it is kept.\n",
        {
            {"hex", RPCArg::Type::STR_HEX, RPCArg::Optional::NO,
             "The 148-byte serialized vote (getfinalitylineagevotes \"hex\")"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "",
                  {
                      {RPCResult::Type::STR, "result",
                       "accepted, duplicate, stale, unconfigured, lineage-mismatch, unknown-epoch, not-checkpoint, "
                       "too-shallow, bad-index, pool-full, verification-deferred (P2P budget only, never returned "
                       "here) or bad-signature"},
                  }},
        RPCExamples{HelpExampleCli("submitfinalitylineagevote", "\"hex\"")},
        [&](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const Consensus::Params& consensus{chainman.GetConsensus()};
            EnsureFreshLineageConfigured(consensus);
            const std::vector<unsigned char> bytes{ParseHexV(request.params[0], "hex")};
            if (bytes.size() != node::FreshLineageSig::SERIALIZED_SIZE) {
                throw JSONRPCError(RPC_DESERIALIZATION_ERROR,
                                   strprintf("A fresh-lineage vote is exactly %u bytes",
                                             node::FreshLineageSig::SERIALIZED_SIZE));
            }
            node::FreshLineageSig sig;
            DataStream ss{bytes};
            ss >> sig;
            LOCK(cs_main);
            Chainstate& chainstate{chainman.ActiveChainstate()};
            const node::BridgeStateIndex* bridge_index{nullptr};
            const node::FinalityTracker* tracker{SyncFinalityAtTip(chainstate, consensus, bridge_index)};
            if (!tracker) throw JSONRPCError(RPC_MISC_ERROR, "Finality state is unavailable at the active tip");
            const auto accept{chainstate.FinalitySignatures().Fresh().Submit(sig, *tracker, chainstate.m_chain,
                                                                             consensus, bridge_index)};
            UniValue result{UniValue::VOBJ};
            result.pushKV("result", node::FreshLineageSignaturePool::AcceptName(accept));
            return result;
        },
    };
}

static uint256 RequireFm2RegtestVault(const ChainstateManager& chainman)
{
    if (chainman.GetParams().GetChainType() == ChainType::REGTEST) {
        if (const auto vault{modern::Fm2RegtestVaultId(chainman.GetConsensus())}) return *vault;
    }
    throw JSONRPCError(RPC_MISC_ERROR, "The FlowMesh V2 vault is available only on regtest with the dedicated vault rule enabled");
}

static UniValue Fm2RegtestAnchorJson(int height, const uint256& hash)
{
    UniValue out{UniValue::VOBJ};
    out.pushKV("height", height);
    out.pushKV("hash", hash.GetHex());
    return out;
}

static std::vector<RPCResult> Fm2RegtestAnchorDoc()
{
    return {
        {RPCResult::Type::NUM, "height", "Block height"},
        {RPCResult::Type::STR_HEX, "hash", "Block hash"},
    };
}

static RPCHelpMan getfm2regtestchain()
{
    constexpr int MAX_BLOCKS{8};
    const std::vector<RPCResult> deposit_fields{
        {RPCResult::Type::STR_HEX, "txid", "Deposit transaction ID"},
        {RPCResult::Type::NUM, "vout", "Deposit output index"},
        {RPCResult::Type::STR_HEX, "account", "FlowMesh V2 account ID"},
        {RPCResult::Type::NUM, "amount", "Deposit amount in native B3 atoms"},
    };
    const std::vector<RPCResult> block_fields{
        {RPCResult::Type::NUM, "height", "Block height"},
        {RPCResult::Type::STR_HEX, "hash", "Block hash"},
        {RPCResult::Type::STR_HEX, "parent", "Parent block hash"},
        {RPCResult::Type::ARR, "deposits", "Native B3 deposits in transaction and output order",
         {{RPCResult::Type::OBJ, "", "", deposit_fields}}},
    };
    return RPCHelpMan{
        "getfm2regtestchain",
        "Read a contiguous active-chain range and its native B3 FlowMesh V2 vault deposits.\n"
        "Returns only blocks covered by the persisted finality pin and the requested depth.\n"
        "Available only on regtest with the dedicated vault rule enabled.\n",
        {
            {"after_height", RPCArg::Type::NUM, RPCArg::Optional::NO, "Height of the last block already read, or 0 for genesis"},
            {"after_hash", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Hash of that active-chain block"},
            {"depth", RPCArg::Type::NUM, RPCArg::Optional::NO, "Minimum distance in blocks below the active tip, at least 0"},
            {"limit", RPCArg::Type::NUM, RPCArg::Default{MAX_BLOCKS}, "Maximum blocks to return (1 to 8)"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "",
                  {
                      {RPCResult::Type::STR_HEX, "vault_id", "The dedicated FlowMesh V2 regtest vault"},
                      {RPCResult::Type::OBJ, "tip", "Active chain tip", Fm2RegtestAnchorDoc()},
                      {RPCResult::Type::OBJ, "pin", "Persisted active finality pin, or null if absent", Fm2RegtestAnchorDoc(),
                       /*skip_type_check=*/true},
                      {RPCResult::Type::ARR, "blocks", "Eligible blocks strictly after the supplied anchor, in height order",
                       {{RPCResult::Type::OBJ, "", "", block_fields}}},
                  }},
        RPCExamples{HelpExampleCli("getfm2regtestchain", "0 \"<genesis-hash>\" 0")},
        [](const RPCHelpMan& self, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const uint256 vault{RequireFm2RegtestVault(chainman)};
            const int after_height{request.params[0].getInt<int>()};
            const uint256 after_hash{ParseHashV(request.params[1], "after_hash")};
            const int depth{request.params[2].getInt<int>()};
            const int limit{self.Arg<int>("limit")};
            if (after_height < 0 || depth < 0) throw JSONRPCError(RPC_INVALID_PARAMETER, "after_height and depth must be nonnegative");
            if (limit < 1 || limit > MAX_BLOCKS) throw JSONRPCError(RPC_INVALID_PARAMETER, "limit must be between 1 and 8");

            // The anchor, persisted pin, and output order must come from the same active chain.
            // Keep that snapshot stable across the bounded block reads on this regtest-only path.
            LOCK(cs_main);
            const CChain& chain{chainman.ActiveChain()};
            const CBlockIndex* tip{chain.Tip()};
            if (!tip) throw JSONRPCError(RPC_MISC_ERROR, "Active chain is unavailable");
            const CBlockIndex* after{chain[after_height]};
            if (!after || after->GetBlockHash() != after_hash) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "after_height and after_hash do not identify an active-chain block");
            }

            const auto pin{chainman.m_blockman.FinalityAnchor()};
            int eligible_height{0};
            UniValue pin_json;
            if (pin) {
                const CBlockIndex* pin_index{chain[pin->first]};
                if (!pin_index || pin_index->GetBlockHash() != pin->second) {
                    throw JSONRPCError(RPC_MISC_ERROR, "Persisted finality pin is not on the active chain");
                }
                eligible_height = std::min(pin->first, tip->nHeight - depth);
                pin_json = Fm2RegtestAnchorJson(pin->first, pin->second);
            }
            if (after_height != 0 && (!pin || after_height > pin->first)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "The supplied anchor is above the persisted finality pin");
            }

            const Consensus::Params& consensus{chainman.GetConsensus()};
            const int count{std::min(limit, std::max(0, eligible_height - after_height))};
            UniValue blocks{UniValue::VARR};
            for (int i{0}; i < count; ++i) {
                const CBlockIndex& index{*chain[after_height + i + 1]};
                UniValue entry{Fm2RegtestAnchorJson(index.nHeight, index.GetBlockHash())};
                entry.pushKV("parent", index.pprev->GetBlockHash().GetHex());
                UniValue deposits{UniValue::VARR};
                if (Consensus::FlowMeshVaultPreparationRulesActive(index.nHeight, consensus)) {
                    const CBlock block{GetBlockChecked(chainman.m_blockman, index)};
                    for (const CTransactionRef& tx : block.vtx) {
                        for (size_t vout{0}; vout < tx->vout.size(); ++vout) {
                            const auto deposit{modern::RecognizeFm2RegtestDeposit(tx->vout[vout], index.nHeight, consensus)};
                            if (!deposit) continue;
                            UniValue out{UniValue::VOBJ};
                            out.pushKV("txid", tx->GetHash().GetHex());
                            out.pushKV("vout", static_cast<uint64_t>(vout));
                            out.pushKV("account", deposit->account.GetHex());
                            out.pushKV("amount", deposit->amount);
                            deposits.push_back(std::move(out));
                        }
                    }
                }
                entry.pushKV("deposits", std::move(deposits));
                blocks.push_back(std::move(entry));
            }

            UniValue result{UniValue::VOBJ};
            result.pushKV("vault_id", vault.GetHex());
            result.pushKV("tip", Fm2RegtestAnchorJson(tip->nHeight, tip->GetBlockHash()));
            result.pushKV("pin", std::move(pin_json));
            result.pushKV("blocks", std::move(blocks));
            return result;
        },
    };
}

static RPCHelpMan getfm2regtestvault()
{
    return RPCHelpMan{
        "getfm2regtestvault",
        "Show the dedicated FlowMesh V2 regtest vault and chain genesis. With both input arguments,\n"
        "also return a keyless native B3 deposit script. Available only on regtest with the dedicated vault rule enabled.\n",
        {
            {"account", RPCArg::Type::STR_HEX, RPCArg::Optional::OMITTED, "FlowMesh V2 account ID"},
            {"amount", RPCArg::Type::NUM, RPCArg::Optional::OMITTED, "Positive native B3 amount in atoms"},
        },
        RPCResult{RPCResult::Type::OBJ, "", "",
                  {
                      {RPCResult::Type::STR_HEX, "vault_id", "The dedicated FlowMesh V2 regtest vault"},
                      {RPCResult::Type::OBJ, "base", "Chain genesis", Fm2RegtestAnchorDoc()},
                      {RPCResult::Type::STR_HEX, "script_pub_key", /*optional=*/true, "Deposit script, when both arguments are provided"},
                  }},
        RPCExamples{HelpExampleCli("getfm2regtestvault", "") + HelpExampleCli("getfm2regtestvault", "\"<account-id>\" 1000000")},
        [](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            const uint256 vault{RequireFm2RegtestVault(chainman)};
            if (request.params[0].isNull() != request.params[1].isNull()) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Provide account and amount together");
            }

            UniValue result{UniValue::VOBJ};
            result.pushKV("vault_id", vault.GetHex());
            result.pushKV("base", Fm2RegtestAnchorJson(0, chainman.GetConsensus().hashGenesisBlock));
            if (!request.params[0].isNull()) {
                const uint256 account{ParseHashV(request.params[0], "account")};
                const CAmount amount{request.params[1].getInt<CAmount>()};
                const auto output{modern::MakeDexVaultOutput(modern::NativeAsset(), amount, vault, modern::VAULT_KIND_USER_DEPOSIT,
                                                             modern::FlowMeshUserDepositShard(vault, account), account)};
                if (!output) throw JSONRPCError(RPC_INVALID_PARAMETER, "Invalid account or amount for a native B3 deposit");
                result.pushKV("script_pub_key", HexStr(output->scriptPubKey));
            }
            return result;
        },
    };
}

#ifdef B3_REGTEST_SETTLEMENT
static void RequireFm2RegtestCheckpoint(const ChainstateManager& chainman)
{
    (void)RequireFm2RegtestVault(chainman);
    if (!chainman.GetConsensus().fm2_regtest_checkpoint_authority) {
        throw JSONRPCError(RPC_MISC_ERROR, "Configure the isolated regtest checkpoint authority with -b3fm2checkpointauth");
    }
}

static RPCHelpMan getfm2regtestreplaymetrics()
{
    const std::vector<RPCResult> counters{
        {RPCResult::Type::NUM, "rebuilds", "Historical index rebuilds in this process"},
        {RPCResult::Type::NUM, "blocks_read", "Blocks read by tracker synchronization"},
        {RPCResult::Type::NUM, "undo_disconnects", "Tips disconnected using retained undo"},
    };
    return RPCHelpMan{
        "getfm2regtestreplaymetrics",
        "Read diagnostic counters for derived-state replay and rollback on the configured FlowMesh regtest chain.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "",
                  {
                      {RPCResult::Type::NUM, "height", "Active B3 tip height"},
                      {RPCResult::Type::OBJ, "finality", "Finality tracker counters", counters},
                      {RPCResult::Type::OBJ, "stake", "Stake tracker counters used by modern finality", counters},
                      {RPCResult::Type::OBJ, "vault", "Native VaultV2 counters", {{RPCResult::Type::NUM, "blocks_read", "Blocks read to synchronize VaultV2"}}},
                      {RPCResult::Type::OBJ, "auxiliary", "Blocks read by other derived trackers",
                       {
                           {RPCResult::Type::NUM, "bridge", "Bridge state"},
                           {RPCResult::Type::NUM, "fn_seats", "FN seats"},
                           {RPCResult::Type::NUM, "legacy_checkpoints", "Legacy FlowMesh checkpoints"},
                           {RPCResult::Type::NUM, "legacy_vault", "Legacy FlowMesh vault"},
                       }},
                      {RPCResult::Type::OBJ, "durable_undo", "Derived undo file counters for this process",
                       {
                           {RPCResult::Type::NUM, "loads", "Successful restores"},
                           {RPCResult::Type::NUM, "writes", "Successful file replacements"},
                           {RPCResult::Type::NUM, "rejected", "Files ignored after validation failed"},
                           {RPCResult::Type::NUM, "restored_height", "Last restored height, or -1"},
                       }},
                  }},
        RPCExamples{HelpExampleCli("getfm2regtestreplaymetrics", "")},
        [](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            RequireFm2RegtestCheckpoint(chainman);
            LOCK(cs_main);
            auto& chainstate{chainman.ActiveChainstate()};
            const auto& finality{chainstate.ModernFinality()};
            const auto counters_json{[](const auto& tracker) {
                UniValue out{UniValue::VOBJ};
                out.pushKV("rebuilds", tracker.Rebuilds());
                out.pushKV("blocks_read", tracker.BlocksRead());
                out.pushKV("undo_disconnects", tracker.UndoDisconnects());
                return out;
            }};
            UniValue result{UniValue::VOBJ};
            result.pushKV("height", chainstate.m_chain.Height());
            result.pushKV("finality", counters_json(finality));
            result.pushKV("stake", counters_json(finality.Stakes()));
            UniValue vault{UniValue::VOBJ};
            vault.pushKV("blocks_read", chainstate.Fm2RegtestCheckpoints().BlocksRead());
            result.pushKV("vault", std::move(vault));
            UniValue auxiliary{UniValue::VOBJ};
            auxiliary.pushKV("bridge", chainstate.ModernBridgeState().BlocksRead());
            auxiliary.pushKV("fn_seats", chainstate.ModernFnSeats().BlocksRead());
            auxiliary.pushKV("legacy_checkpoints", chainstate.ModernFlowMeshCheckpoints().BlocksRead());
            auxiliary.pushKV("legacy_vault", chainstate.ModernFlowMeshVaults().BlocksRead());
            result.pushKV("auxiliary", std::move(auxiliary));
            const auto stats{chainstate.GetFm2DurableUndoStats()};
            UniValue undo{UniValue::VOBJ};
            undo.pushKV("loads", stats.loads);
            undo.pushKV("writes", stats.writes);
            undo.pushKV("rejected", stats.rejected);
            undo.pushKV("restored_height", stats.restored_height);
            result.pushKV("durable_undo", std::move(undo));
            return result;
        },
    };
}

static RPCHelpMan createfm2regtestcheckpoint()
{
    return RPCHelpMan{
        "createfm2regtestcheckpoint",
        "Wrap an isolated regtest settlement witness in an unsigned B3 transaction. The wallet funds and signs it.\n",
        {{"proof", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Encoded FlowMesh V2 settlement witness"}},
        RPCResult{RPCResult::Type::STR_HEX, "", "Unsigned and unfunded B3 transaction"},
        RPCExamples{HelpExampleCli("createfm2regtestcheckpoint", "\"<proof-hex>\"")},
        [](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            const ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            RequireFm2RegtestCheckpoint(chainman);
            const auto& hex{request.params[0].get_str()};
            if (hex.empty() || hex.size() > 2 * MAX_PAYLOAD_RECORD_SIZE || !IsHex(hex)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Expected a nonempty hex checkpoint witness within the MPA size limit");
            }
            CMutableTransaction tx;
            tx.vout.emplace_back(0, CScript{} << OP_RETURN);
            tx.mpa.push_back(CMpaRecord{modern::MPA_TYPE_FLOWMESH_CHECKPOINT, modern::FM2_REGTEST_CHECKPOINT_VERSION, ParseHex(hex)});
            return EncodeHexTx(CTransaction{tx});
        },
    };
}

static RPCHelpMan getfm2regtestcheckpoint()
{
    return RPCHelpMan{
        "getfm2regtestcheckpoint",
        "Read the latest connected VaultV2 settlement checkpoint on the isolated B3 regtest chain.\n",
        {},
        RPCResult{RPCResult::Type::OBJ, "", "Latest checkpoint, or null if none",
                  {
                      {RPCResult::Type::STR_HEX, "id", "Checkpoint ID"},
                      {RPCResult::Type::NUM, "sequence", "Checkpoint sequence"},
                      {RPCResult::Type::NUM, "slot", "Certified FlowMesh slot"},
                      {RPCResult::Type::NUM, "height", "B3 height that recorded the checkpoint"},
                      {RPCResult::Type::STR_HEX, "blockhash", "B3 block that recorded the checkpoint"},
                      {RPCResult::Type::NUM, "liabilities", "Native B3 liabilities in atoms"},
                  }, /*skip_type_check=*/true},
        RPCExamples{HelpExampleCli("getfm2regtestcheckpoint", "")},
        [](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            RequireFm2RegtestCheckpoint(chainman);
            LOCK(cs_main);
            auto& chainstate{chainman.ActiveChainstate()};
            const auto* tip{chainstate.m_chain.Tip()};
            if (!tip) throw JSONRPCError(RPC_MISC_ERROR, "Active chain is unavailable");
            auto& index{chainstate.Fm2RegtestCheckpoints()};
            std::string error;
            if (!index.Sync(chainstate.m_chain, chainman.m_blockman, chainman.GetConsensus(), *tip, error)) {
                throw JSONRPCError(RPC_MISC_ERROR, error);
            }
            const auto head{index.Head()};
            if (!head) return UniValue::VNULL;
            UniValue result{UniValue::VOBJ};
            result.pushKV("id", head->id.GetHex());
            result.pushKV("sequence", head->sequence);
            result.pushKV("slot", head->slot);
            result.pushKV("height", head->height);
            result.pushKV("blockhash", head->blockhash.GetHex());
            result.pushKV("liabilities", head->liabilities);
            return result;
        },
    };
}

static node::Fm2RegtestCheckpointIndex& Fm2IndexAtTip(Chainstate& chainstate) EXCLUSIVE_LOCKS_REQUIRED(cs_main)
{
    const auto* tip{chainstate.m_chain.Tip()};
    if (!tip) throw JSONRPCError(RPC_MISC_ERROR, "Active chain is unavailable");
    auto& index{chainstate.Fm2RegtestCheckpoints()};
    std::string error;
    if (!index.Sync(chainstate.m_chain, chainstate.m_blockman, chainstate.m_chainman.GetConsensus(), *tip, error)) {
        throw JSONRPCError(RPC_MISC_ERROR, error);
    }
    return index;
}

static RPCHelpMan getfm2regtestwithdrawal()
{
    return RPCHelpMan{
        "getfm2regtestwithdrawal",
        "Read a native VaultV2 withdrawal authorized by a connected regtest checkpoint.\n",
        {{"id", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Signed FlowMesh withdrawal action ID"}},
        RPCResult{RPCResult::Type::OBJ, "", "Connected withdrawal, or null if unknown",
                  {
                      {RPCResult::Type::STR_HEX, "id", "Withdrawal ID"},
                      {RPCResult::Type::STR_HEX, "checkpoint", "Issuing checkpoint ID"},
                      {RPCResult::Type::NUM, "amount", "Payout in native atoms"},
                      {RPCResult::Type::STR_HEX, "script_pub_key", "Exact recipient script"},
                      {RPCResult::Type::OBJ, "paid", "Connected payout, or null if unpaid",
                       {
                           {RPCResult::Type::STR_HEX, "txid", "Payout transaction ID"},
                           {RPCResult::Type::NUM, "vout", "Recipient output index"},
                           {RPCResult::Type::NUM, "height", "Payout height"},
                           {RPCResult::Type::STR_HEX, "blockhash", "Payout block hash"},
                       }, /*skip_type_check=*/true},
                  }, /*skip_type_check=*/true},
        RPCExamples{HelpExampleCli("getfm2regtestwithdrawal", "\"<withdrawal-id>\"")},
        [](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            RequireFm2RegtestCheckpoint(chainman);
            const uint256 id{ParseHashV(request.params[0], "id")};
            LOCK(cs_main);
            const auto receipt{Fm2IndexAtTip(chainman.ActiveChainstate()).GetWithdrawal(id)};
            if (!receipt) return UniValue::VNULL;
            UniValue result{UniValue::VOBJ};
            result.pushKV("id", id.GetHex());
            result.pushKV("checkpoint", receipt->checkpoint.GetHex());
            result.pushKV("amount", receipt->amount);
            result.pushKV("script_pub_key", HexStr(receipt->script));
            UniValue paid;
            if (receipt->paid) {
                paid.setObject();
                paid.pushKV("txid", receipt->paid->txid.GetHex());
                paid.pushKV("vout", 0);
                paid.pushKV("height", receipt->paid->height);
                paid.pushKV("blockhash", receipt->paid->blockhash.GetHex());
            }
            result.pushKV("paid", std::move(paid));
            return result;
        },
    };
}

static COutPoint Fm2PayoutOutPoint(const UniValue& txid, const UniValue& vout)
{
    return COutPoint{Txid::FromUint256(ParseHashV(txid, "txid")), vout.getInt<uint32_t>()};
}

static RPCHelpMan createfm2regtestwithdrawal()
{
    return RPCHelpMan{
        "createfm2regtestwithdrawal",
        "Build an unsigned VaultV2 regtest payout using explicitly selected confirmed inputs. "
        "Sign the fee input with its wallet and relay after the issuing checkpoint is finalized.\n",
        {
            {"id", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Withdrawal action ID"},
            {"vault_inputs", RPCArg::Type::ARR, RPCArg::Optional::NO, "One to 64 VaultV2 inputs", {
                {"input", RPCArg::Type::OBJ, RPCArg::Optional::NO, "", {
                    {"txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Vault transaction ID"},
                    {"vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Vault output index"},
                }},
            }},
            {"fee_txid", RPCArg::Type::STR_HEX, RPCArg::Optional::NO, "Ordinary native fee sponsor transaction ID"},
            {"fee_vout", RPCArg::Type::NUM, RPCArg::Optional::NO, "Fee sponsor output index"},
            {"fee_atoms", RPCArg::Type::NUM, RPCArg::Optional::NO, "Miner fee in native atoms"},
        },
        RPCResult{RPCResult::Type::STR_HEX, "", "Unsigned payout transaction"},
        RPCExamples{HelpExampleCli("createfm2regtestwithdrawal",
            "'<withdrawal-id>' '[{\"txid\":\"<vault-txid>\",\"vout\":0}]' '<fee-txid>' 0 5000")},
        [](const RPCHelpMan&, const JSONRPCRequest& request) -> UniValue {
            ChainstateManager& chainman{EnsureAnyChainman(request.context)};
            RequireFm2RegtestCheckpoint(chainman);
            const auto& params{chainman.GetConsensus()};
            const uint256 id{ParseHashV(request.params[0], "id")};
            const UniValue& inputs{request.params[1].get_array()};
            const COutPoint sponsor{Fm2PayoutOutPoint(request.params[2], request.params[3])};
            const CAmount fee{request.params[4].getInt<CAmount>()};
            if (inputs.empty() || inputs.size() > 64 || fee <= 0 || !MoneyRange(fee)) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Specify one to 64 vault inputs and a positive native fee");
            }

            LOCK(cs_main);
            auto& chainstate{chainman.ActiveChainstate()};
            const auto receipt{Fm2IndexAtTip(chainstate).GetWithdrawal(id)};
            if (!receipt) throw JSONRPCError(RPC_MISC_ERROR, "unknown withdrawal");
            if (receipt->paid) throw JSONRPCError(RPC_MISC_ERROR, "withdrawal is already paid");

            const int height{chainstate.m_chain.Height() + 1};
            auto& coins{chainstate.CoinsTip()};
            const Coin& fee_coin{coins.AccessCoin(sponsor)};
            std::string error;
            const auto ordinary{fee_coin.IsSpent() ? std::nullopt : modern::ViewAssetAwareCoin(fee_coin, height, params, error)};
            if (!ordinary || ordinary->asset != modern::NativeAsset() || ordinary->amount < fee ||
                (ordinary->policy_type != static_cast<uint16_t>(modern::PolicyType::OWNER) &&
                 ordinary->policy_type != static_cast<uint16_t>(modern::PolicyType::LEGACY_LOCK))) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, "Fee sponsor must be a confirmed ordinary native output covering the fee");
            }
            const CTxOut sponsor_output{ordinary->amount - fee, fee_coin.out.scriptPubKey};

            CMutableTransaction tx;
            std::set<COutPoint> seen{sponsor};
            CAmount custody{0};
            for (size_t i{0}; i < inputs.size(); ++i) {
                const UniValue& entry{inputs[i].get_obj()};
                const COutPoint input{Fm2PayoutOutPoint(entry["txid"], entry["vout"])};
                if (!seen.insert(input).second) throw JSONRPCError(RPC_INVALID_PARAMETER, "Duplicate payout input");
                const Coin& coin{coins.AccessCoin(input)};
                if (coin.IsSpent()) throw JSONRPCError(RPC_INVALID_PARAMETER, "Vault input is missing or spent");
                auto amount{modern::RecognizeFm2RegtestVaultChange(coin.out, height, params)};
                if (!amount && coin.nHeight <= receipt->anchor_height) {
                    if (const auto deposit{modern::RecognizeFm2RegtestDeposit(coin.out, height, params)}) amount = deposit->amount;
                }
                if (!amount || *amount > MAX_MONEY - custody) {
                    throw JSONRPCError(RPC_INVALID_PARAMETER, "Vault input is outside the eligible checkpoint custody");
                }
                custody += *amount;
                tx.vin.emplace_back(input);
            }
            if (custody < receipt->amount) throw JSONRPCError(RPC_INVALID_PARAMETER, "Insufficient eligible VaultV2 value");

            tx.vin.emplace_back(sponsor);
            tx.vout.emplace_back(receipt->amount, CScript(receipt->script.begin(), receipt->script.end()));
            if (custody > receipt->amount) {
                const auto change{modern::MakeFm2RegtestVaultChange(custody - receipt->amount, params)};
                if (!change) throw JSONRPCError(RPC_INTERNAL_ERROR, "Unable to create VaultV2 change");
                tx.vout.push_back(*change);
            }
            if (sponsor_output.nValue > 0) tx.vout.push_back(sponsor_output);
            std::vector<unsigned char> proof(receipt->checkpoint.begin(), receipt->checkpoint.end());
            proof.insert(proof.end(), id.begin(), id.end());
            tx.mpa.push_back({modern::MPA_TYPE_FLOWMESH_VAULT_PROOF, modern::FM2_REGTEST_PAYOUT_VERSION, std::move(proof)});
            const CTransaction payout{std::move(tx)};
            TxValidationState state;
            CAmount confirmed_fee{0};
            if (!CheckTransaction(payout, state) ||
                !Consensus::CheckTxInputs(payout, state, coins, height, confirmed_fee, Consensus::LegacyFinalHeight(params))) {
                throw JSONRPCError(RPC_INVALID_PARAMETER, state.ToString());
            }
            if (confirmed_fee != fee) throw JSONRPCError(RPC_INTERNAL_ERROR, "Constructed payout does not match the requested fee");
            return EncodeHexTx(payout);
        },
    };
}
#endif

void RegisterBlockchainRPCCommands(CRPCTable& t)
{
    static const CRPCCommand commands[]{
        {"blockchain", &getblockchaininfo},
        {"blockchain", &getchaintxstats},
        {"blockchain", &getblockstats},
        {"blockchain", &getbestblockhash},
        {"blockchain", &getblockcount},
        {"blockchain", &getblock},
        {"blockchain", &getblockfrompeer},
        {"blockchain", &getblockhash},
        {"blockchain", &getblockheader},
        {"blockchain", &getchaintips},
        {"blockchain", &getdifficulty},
        {"blockchain", &getdeploymentinfo},
        {"blockchain", &gettxout},
        {"blockchain", &gettxoutsetinfo},
        {"blockchain", &pruneblockchain},
        {"blockchain", &verifychain},
        {"blockchain", &preciousblock},
        {"blockchain", &scantxoutset},
        {"blockchain", &scanblocks},
        {"blockchain", &getdescriptoractivity},
        {"blockchain", &getblockfilter},
        {"blockchain", &dumptxoutset},
        {"blockchain", &loadtxoutset},
        {"blockchain", &getchainstates},
        {"blockchain", &getfinalitystatus},
        {"blockchain", &getfm2regtestchain},
        {"blockchain", &getfm2regtestvault},
#ifdef B3_REGTEST_SETTLEMENT
        {"blockchain", &createfm2regtestcheckpoint},
        {"blockchain", &getfm2regtestcheckpoint},
        {"blockchain", &getfm2regtestreplaymetrics},
        {"blockchain", &createfm2regtestwithdrawal},
        {"blockchain", &getfm2regtestwithdrawal},
#endif
        {"blockchain", &getfinalityset},
        {"blockchain", &getassetstate},
        {"blockchain", &getbridgeinfo},
        {"blockchain", &getbridgelightclientstore},
        {"blockchain", &getbridgeanchorforblock},
        {"blockchain", &getbridgeproofstatus},
        {"blockchain", &getbridgefinalityproof},
        {"blockchain", &getbridgewithdrawalproof},
        {"blockchain", &getfinalitylineage},
        {"blockchain", &getfinalitylineagecertificate},
        {"blockchain", &getbridgev2info},
        {"blockchain", &buildbridgeobservationv2},
        {"blockchain", &getbridgewithdrawalproofv2},
        {"blockchain", &getbridgewithdrawals},
        {"hidden", &getfinalitylineagevotes},
        {"hidden", &submitfinalitylineagevote},
        {"hidden", &invalidateblock},
        {"hidden", &reconsiderblock},
        {"blockchain", &waitfornewblock},
        {"blockchain", &waitforblock},
        {"blockchain", &waitforblockheight},
        {"hidden", &syncwithvalidationinterfacequeue},
    };
    for (const auto& c : commands) {
        t.appendCommand(c.name, &c);
    }
}
