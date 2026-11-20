// Copyright (c) 2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <kernel/chainparams.h>

#include <chainparamsseeds.h>
#include <consensus/amount.h>
#include <consensus/era.h>
#include <consensus/merkle.h>
#include <consensus/params.h>
#include <crypto/hex_base.h>
#include <hash.h>
#include <kernel/data/mainnet_fn_genesis_v1.bin.h>
#include <kernel/messagestartchars.h>
#include <legacy/consensus.h>
#include <legacy/primitives.h>
#include <modern/bridge_v2.h>
#include <modern/chain_domain.h>
#include <modern/fn_genesis.h>
#include <modern/fn_genesis_validation.h>
#include <primitives/block.h>
#include <primitives/transaction.h>
#include <script/interpreter.h>
#include <script/script.h>
#include <tinyformat.h>
#include <uint256.h>
#include <util/chaintype.h>
#include <util/log.h>
#include <util/strencodings.h>

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>

using namespace util::hex_literals;

namespace {

// BIP155-serialized CService entries for B3Coin IPv4 bootstrap peers. Each
// entry is:
// IPv4 network id, address length, IPv4 octets, then port 5647 (big-endian).
constexpr std::array<uint8_t, 36 * 8> B3COIN_FIXED_SEEDS{
    0x01, 0x04, 0x65, 0x6f, 0x59, 0x55, 0x16, 0x0f, // 101.111.89.85
    0x01, 0x04, 0xbc, 0x44, 0x34, 0xac, 0x16, 0x0f, // 188.68.52.172
    0x01, 0x04, 0x65, 0xb0, 0x76, 0x67, 0x16, 0x0f, // 101.176.118.103
    0x01, 0x04, 0x67, 0xff, 0x04, 0x36, 0x16, 0x0f, // 103.255.4.54
    0x01, 0x04, 0x68, 0xbd, 0x9f, 0xe4, 0x16, 0x0f, // 104.189.159.228
    0x01, 0x04, 0x6b, 0x96, 0x07, 0x7a, 0x16, 0x0f, // 107.150.7.122
    0x01, 0x04, 0x6b, 0xae, 0x80, 0xb3, 0x16, 0x0f, // 107.174.128.179
    0x01, 0x04, 0x6b, 0xbf, 0x68, 0x50, 0x16, 0x0f, // 107.191.104.80
    0x01, 0x04, 0x6c, 0xc4, 0xb9, 0xa4, 0x16, 0x0f, // 108.196.185.164
    0x01, 0x04, 0x6f, 0xdc, 0x8c, 0x53, 0x16, 0x0f, // 111.220.140.83
    0x01, 0x04, 0x70, 0x4e, 0x08, 0x87, 0x16, 0x0f, // 112.78.8.135
    0x01, 0x04, 0x72, 0x6d, 0xcc, 0x38, 0x16, 0x0f, // 114.109.204.56
    0x01, 0x04, 0x73, 0x91, 0x91, 0x20, 0x16, 0x0f, // 115.145.145.32
    0x01, 0x04, 0x73, 0xb2, 0xff, 0x67, 0x16, 0x0f, // 115.178.255.103
    0x01, 0x04, 0x73, 0x46, 0x95, 0x62, 0x16, 0x0f, // 115.70.149.98
    0x01, 0x04, 0x74, 0x0f, 0x6b, 0xf8, 0x16, 0x0f, // 116.15.107.248
    0x01, 0x04, 0x74, 0xce, 0xdf, 0x6f, 0x16, 0x0f, // 116.206.223.111
    0x01, 0x04, 0x7a, 0xa1, 0xae, 0x26, 0x16, 0x0f, // 122.161.174.38
    0x01, 0x04, 0x0d, 0x52, 0x5d, 0xbd, 0x16, 0x0f, // 13.82.93.189
    0x01, 0x04, 0x0d, 0x5e, 0x9a, 0x67, 0x16, 0x0f, // 13.94.154.103
    0x01, 0x04, 0x86, 0x77, 0xb5, 0x9d, 0x16, 0x0f, // 134.119.181.157
    // Operator-supplied live bootstrap peers.
    0x01, 0x04, 0xae, 0xc5, 0x01, 0xc4, 0x16, 0x0f, // 174.197.1.196
    0x01, 0x04, 0xae, 0xc5, 0x02, 0x1a, 0x16, 0x0f, // 174.197.2.26
    0x01, 0x04, 0xae, 0xf6, 0xc0, 0x25, 0x16, 0x0f, // 174.246.192.37
    0x01, 0x04, 0x2d, 0x4c, 0x24, 0xf9, 0x16, 0x0f, // 45.76.36.249
    0x01, 0x04, 0x46, 0x78, 0xb0, 0x3e, 0x16, 0x0f, // 70.120.176.62
    0x01, 0x04, 0x4d, 0xa9, 0xf6, 0xdc, 0x16, 0x0f, // 77.169.246.220
    0x01, 0x04, 0x51, 0x38, 0x1a, 0x29, 0x16, 0x0f, // 81.56.26.41
    0x01, 0x04, 0x51, 0x38, 0x2d, 0x62, 0x16, 0x0f, // 81.56.45.98
    0x01, 0x04, 0x5f, 0xb3, 0x97, 0xba, 0x16, 0x0f, // 95.179.151.186
    0x01, 0x04, 0x5f, 0xb3, 0x9d, 0x37, 0x16, 0x0f, // 95.179.157.55
    0x01, 0x04, 0x62, 0x61, 0x8f, 0x0e, 0x16, 0x0f, // 98.97.143.14
    // Transition-capable peers are also ordinary fresh-node seeds. Their
    // modern-only duplicate below is used by the bounded recovery path.
    0x01, 0x04, 0x26, 0xbf, 0xf6, 0xa6, 0x16, 0x0f, // 38.191.246.166
    0x01, 0x04, 0x2e, 0x97, 0x8c, 0x05, 0x16, 0x0f, // 46.151.140.5
    0x01, 0x04, 0x4d, 0x4a, 0x53, 0x93, 0x16, 0x0f, // 77.74.83.147
    // Owner-supplied release-v1 seed (ruling 2026-08-23). At least two more
    // independently hosted fixed seeds and an owner-controlled DNS seed are
    // required before the final release; no explorer peers are hardcoded
    // without operator approval.
    0x01, 0x04, 0xb0, 0x1f, 0x0d, 0xc6, 0x16, 0x0f, // 176.31.13.198
};

// Transition-capable recovery peers observed on distinct IPv4 netgroups.
// Keep these separate from the historical seed set: the post-transition
// rescue path must not repeatedly advertise legacy-only peers as modern.
// These are ordinary discovery hints, never trusted consensus sources.
constexpr std::array<uint8_t, 3 * 8> B3COIN_MODERN_RECOVERY_SEEDS{
    0x01, 0x04, 0x26, 0xbf, 0xf6, 0xa6, 0x16, 0x0f, // 38.191.246.166
    0x01, 0x04, 0x2e, 0x97, 0x8c, 0x05, 0x16, 0x0f, // 46.151.140.5
    0x01, 0x04, 0x4d, 0x4a, 0x53, 0x93, 0x16, 0x0f, // 77.74.83.147
};

// Sealed mainnet transition constants. S_H is the exact spendable supply at
// legacy height H. R0 = floor(S_H * 1% / 525,600) is equivalently the single
// integer division below; the remainder is deliberately discarded.
constexpr CAmount MAINNET_SEALED_SUPPLY{1'042'617'596'101'695'152};
constexpr CAmount MAINNET_MODERN_R0{19'836'712'254};
constexpr CAmount MAINNET_R0_DIVISOR{52'560'000};
static_assert(MAINNET_SEALED_SUPPLY / MAINNET_R0_DIVISOR ==
              MAINNET_MODERN_R0);

constexpr size_t MAINNET_FN_MANIFEST_SIZE{186'875};
constexpr size_t MAINNET_FN_MANIFEST_COUNT{3'592};
constexpr uint32_t MAINNET_FN_GENESIS_HEIGHT{810'001};
constexpr uint16_t MAINNET_FN_MANIFEST_VERSION{1};

} // namespace

/**
 * The test chains keep Bitcoin Core's original genesis blocks. Their coinbase
 * value is the stock 50 BTC spelled in stock 1e8 subunits, independent of the
 * B3 COIN unit, so the historical genesis hashes remain byte-exact.
 */
static constexpr CAmount BITCOIN_GENESIS_REWARD{5'000'000'000};

static CBlock CreateGenesisBlock(const char* pszTimestamp, const CScript& genesisOutputScript, uint32_t nTime, uint32_t nNonce, uint32_t nBits, int32_t nVersion, const CAmount& genesisReward)
{
    CMutableTransaction txNew;
    txNew.version = 1;
    txNew.vin.resize(1);
    txNew.vout.resize(1);
    txNew.vin[0].scriptSig = CScript() << 486604799 << CScriptNum(4) << std::vector<unsigned char>((const unsigned char*)pszTimestamp, (const unsigned char*)pszTimestamp + strlen(pszTimestamp));
    txNew.vout[0].nValue = genesisReward;
    txNew.vout[0].scriptPubKey = genesisOutputScript;

    CBlock genesis;
    genesis.nTime    = nTime;
    genesis.nBits    = nBits;
    genesis.nNonce   = nNonce;
    genesis.nVersion = nVersion;
    genesis.vtx.push_back(MakeTransactionRef(std::move(txNew)));
    genesis.hashPrevBlock.SetNull();
    genesis.hashMerkleRoot = BlockMerkleRoot(genesis);
    return genesis;
}

/**
 * Build the genesis block. Note that the output of its generation
 * transaction cannot be spent since it did not originally exist in the
 * database.
 *
 * CBlock(hash=000000000019d6, ver=1, hashPrevBlock=00000000000000, hashMerkleRoot=4a5e1e, nTime=1231006505, nBits=1d00ffff, nNonce=2083236893, vtx=1)
 *   CTransaction(hash=4a5e1e, ver=1, vin.size=1, vout.size=1, nLockTime=0)
 *     CTxIn(COutPoint(000000, -1), coinbase 04ffff001d0104455468652054696d65732030332f4a616e2f32303039204368616e63656c6c6f72206f6e206272696e6b206f66207365636f6e64206261696c6f757420666f722062616e6b73)
 *     CTxOut(nValue=50.00000000, scriptPubKey=0x5F1DF16B2B704C8A578D0B)
 *   vMerkleTree: 4a5e1e
 */
static CBlock CreateGenesisBlock(uint32_t nTime, uint32_t nNonce, uint32_t nBits, int32_t nVersion, const CAmount& genesisReward)
{
    const char* pszTimestamp = "The Times 03/Jan/2009 Chancellor on brink of second bailout for banks";
    const CScript genesisOutputScript = CScript() << "04678afdb0fe5548271967f1a67130b7105cd6a828e03909a67962e0ea1f61deb649f6bc3f4cef38c4f35504e51ec112de5c384df7ba0b8d578a4c702b6bf11d5f"_hex << OP_CHECKSIG;
    return CreateGenesisBlock(pszTimestamp, genesisOutputScript, nTime, nNonce, nBits, nVersion, genesisReward);
}

/**
 * Main network on which people trade goods and services.
 */
class CMainParams : public CChainParams {
public:
    CMainParams() {
        m_chain_type = ChainType::MAIN;
        consensus.legacy_b3coin = true;
        consensus.legacy_last_pow_block = 500;
        // The locked transition design: 1,000 temporary-PoW corridor blocks
        // between the final legacy block H and the first modern-PoS block.
        //
        // H PINNED for the v1 release (owner rulings 2026-08-26/27): the
        // final legacy height H is 810,000 (corridor 810,001..811,000,
        // M = 811,001). NAMING TRAP: this field is the FIRST NON-LEGACY
        // height (LEGACY_FINAL_HEIGHT = hard_fork_height - 1, see
        // consensus/params.h), so H = 810,000 pins as 810,001 here.
        // X is the observed and independently verified hash at sealed height
        // H. Together H/X permanently anchor the legacy history used by the
        // transition corridor and the modern chain domain.
        consensus.hard_fork_height = 810'001;
        consensus.legacy_final_hash = uint256{
            "2413ba59476afb9a01b971c350b2c5a51494b37925055be42dde774f30d865c6"};
        consensus.transition_pow_length = 1000;
        consensus.transition_pow_min_spacing = 60;
        consensus.transition_pow_max_future = 120;
        // RULED 2026-08-23: the canonical corridor difficulty value.
        consensus.transition_pow_bits = 0x1f008000;
        // RATIFIED (owner ruling 2026-08-21): the corridor pays fees only --
        // no subsidy. Stated explicitly because an unset reward fails closed.
        consensus.transition_pow_reward = 0;
        // Historical FN Genesis is mandatory in the first corridor block.
        // Its complete sealed-history manifest is decoded and verified below
        // after the chain genesis hash is assigned.
        consensus.fn_genesis_required = true;
        // Production Ethereum-mainnet USDT <-> bUSD bridge. Both directions
        // activate at the first modern-PoS block; the verifier remains
        // operationally fail-closed until initialized by the approved set.
        Consensus::BridgeAssetParams busd;
        busd.asset = Consensus::ETHEREUM_MAINNET_BUSD_IDENTITY;
        busd.origin_deployment_block =
            Consensus::BUSD_ETHEREUM_ORIGIN_DEPLOYMENT_BLOCK;
        busd.vault_runtime_code_hash =
            Consensus::BUSD_ETHEREUM_VAULT_RUNTIME_CODE_HASH;
        busd.implementation_or_adapter =
            Consensus::BUSD_ETHEREUM_USDT_RUNTIME_CODE_HASH;
        busd.adapter_version =
            Consensus::BRIDGE_ADAPTER_VERSION_DIRECT_TOKEN_V1;
        busd.recipient_encoding_version =
            Consensus::BRIDGE_RECIPIENT_VERSION_P2PKH_V1;
        busd.activation_height = 811'001;
        busd.mint_caps = Consensus::BridgeMintCaps{
            .max_per_block = 10'000'000'000,
            .max_per_epoch = 10'000'000'000,
            .epoch_length_blocks = 1'440,
        };

        Consensus::EthereumLightClientPins light_client;
        light_client.trusted_checkpoint_root =
            Consensus::ETHEREUM_MAINNET_BRIDGE_CHECKPOINT_ROOT;
        light_client.trusted_checkpoint_slot =
            Consensus::ETHEREUM_MAINNET_BRIDGE_CHECKPOINT_SLOT;
        light_client.genesis_validators_root =
            Consensus::ETHEREUM_MAINNET_GENESIS_VALIDATORS_ROOT;
        light_client.fork_schedule = {
            {0, {0x00, 0x00, 0x00, 0x00}},
            {74'240, {0x01, 0x00, 0x00, 0x00}},
            {144'896, {0x02, 0x00, 0x00, 0x00}},
            {194'048, {0x03, 0x00, 0x00, 0x00}},
            {269'568, {0x04, 0x00, 0x00, 0x00}},
            {364'032, {0x05, 0x00, 0x00, 0x00}},
            {411'392, {0x06, 0x00, 0x00, 0x00}},
        };
        light_client.fork_schedule_valid_through_epoch = 479'999;
        light_client.electra_epoch = 364'032;
        light_client.min_sync_committee_participants =
            Consensus::ETHEREUM_SYNC_COMMITTEE_SUPERMAJORITY;
        light_client.max_sync_lag_slots = 8'192;
        busd.light_client = std::move(light_client);

        busd.withdrawal_mode =
            Consensus::BridgeWithdrawalMode::DECENTRALIZED_VERIFIER_V1;
        Consensus::BridgeDecentralizedWithdrawalPins withdrawal;
        withdrawal.ethereum_verifier_address =
            Consensus::BUSD_ETHEREUM_VERIFIER;
        withdrawal.ethereum_verifier_code_hash =
            Consensus::BUSD_ETHEREUM_VERIFIER_RUNTIME_CODE_HASH;
        withdrawal.bootstrap_validator_set_hash =
            Consensus::BUSD_ETHEREUM_BOOTSTRAP_VALIDATOR_SET_HASH;
        withdrawal.withdrawal_rules_version =
            Consensus::DECENTRALIZED_WITHDRAWAL_RULES_VERSION_V1;
        withdrawal.withdrawal_rules_commitment =
            Consensus::DECENTRALIZED_WITHDRAWAL_RULES_COMMITMENT_V1;
        withdrawal.min_bridge_validators = 4;
        withdrawal.max_bridge_validators = 64;
        withdrawal.min_bridge_total_weight = 900;
        withdrawal.max_epoch_lag = 2'592'000;
        busd.decentralized_withdrawal = withdrawal;

        consensus.busd_bridge = std::move(busd);
        consensus.bridge_withdrawal_activation_height = 811'001;
        assert(Consensus::BridgeMintParamsReady(*consensus.busd_bridge));
        assert(consensus.busd_bridge->asset.origin_chain_id ==
               Consensus::BUSD_ETHEREUM_CHAIN_ID);
        // RATIFIED (owner ruling 2026-08-21): minimum STAKE principal is
        // 333 modern B3 (the kB3 nomination: 1 modern B3 = 1,000 legacy B3
        // = 1e9 base units), i.e. 333,000 legacy-denomination B3.
        consensus.min_stake_amount = 333 * CAmount{1'000'000'000};

        Consensus::ModernPosParams modern_pos;
        modern_pos.block_interval_seconds = 60;
        modern_pos.round_seconds = 30;
        modern_pos.f0_num = 1;
        modern_pos.f0_den = 1;
        modern_pos.sentinel_bits = 0x207fffff;
        modern_pos.max_future_seconds = 120;
        modern_pos.reward = MAINNET_MODERN_R0;
        modern_pos.halving_interval = 525'600;
        modern_pos.treasury_percent = 10;
        modern_pos.treasury_script = ParseHex(
            "76a91412602418ffc74640e37f1a73d0cdc255d2a07c3588ac");
        modern_pos.reorg_horizon = 1'440;
        modern_pos.finality_epoch_blocks = 1'440;
        modern_pos.checkpoint_interval = 10;
        modern_pos.checkpoint_depth = 12;
        modern_pos.max_epoch_extension = 10'080;
        // Owner ruling 2026-09-01: two real corridor stakers may bootstrap
        // B3 finality. This is deliberately separate from the Ethereum
        // bridge gate, which remains at four validators plus minimum weight
        // and a >2/3 signer-headcount requirement.
        modern_pos.min_finality_set = 2;
        if (!modern_pos.Valid()) {
            throw std::runtime_error("invalid sealed mainnet Modern PoS parameters");
        }
        consensus.modern_pos = std::move(modern_pos);

        // Ratified post-M activation schedule: permissionless FN PoD at A1,
        // simple-v1 assets and FlowMesh seat/vault preparation at A2, then
        // full FlowMesh trading after a 2,000-block anchor runway at A3.
        consensus.fn_pod_activation_height = 812'000;
        consensus.asset_activation_height = 813'000;
        consensus.flowmesh_activation_height = 815'000;
        if (!Consensus::FnAssetActivationScheduleConfigured(consensus) ||
            !Consensus::FlowMeshSeatBindingScheduleConfigured(consensus) ||
            Consensus::FlowMeshRulesActive(814'999, consensus) ||
            !Consensus::FlowMeshRulesActive(815'000, consensus)) {
            throw std::runtime_error("invalid mainnet feature activation schedule");
        }
        // Historical live-legacy checkpoint rules, ported verbatim.
        consensus.legacy_checkpoints = legacy::MainnetCheckpoints();
        consensus.legacy_checkpoint_span = legacy::LEGACY_CHECKPOINT_SPAN;
        // Harden exact modern-chain identities. The first entry is the first
        // post-legacy corridor block and carries deterministic historical FN
        // Genesis. The second is the agreed live-chain recovery anchor for
        // the one-time finality signer incident below. These are modern
        // SHA256d block identities, not legacy replay checkpoints.
        consensus.modern_checkpoints = {
            {810'001, uint256{"913fb38c75e0f12d8d5e6ea65a0ffce33a22a6908392a94661eab7c8506f6014"}},
            {811'641, uint256{"5dbb0e582be41444933d43c9dda576f15a2922a870c3fb9d1c47b84b473b1f75"}},
        };
        // The historical one-off superblock (chainparams nSuperBlockHeight /
        // vSuperBlockPubKey in the final client, hex verbatim).
        consensus.legacy_superblock_height = 107'488;
        consensus.legacy_superblock_pubkey = ParseHex("0432160bdb95ec14c30a3c76ed742403a34d3b57841f49caec6971eee735bcc68d35d35936c66719910b32c51db72621191437d23659785fe20ee7268e7d340522");
        consensus.signet_blocks = false;
        consensus.signet_challenge.clear();
        consensus.nSubsidyHalvingInterval = 210000;
        consensus.BIP34Height = std::numeric_limits<int>::max();
        consensus.BIP34Hash = uint256{};
        consensus.BIP65Height = std::numeric_limits<int>::max();
        consensus.BIP66Height = std::numeric_limits<int>::max();
        consensus.CSVHeight = std::numeric_limits<int>::max();
        consensus.SegwitHeight = std::numeric_limits<int>::max();
        consensus.MinBIP9WarningHeight = std::numeric_limits<int>::max();
        consensus.powLimit = uint256{"00000fffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"};
        consensus.nPowTargetTimespan = 360 * 20;
        consensus.nPowTargetSpacing = 360;
        consensus.fPowAllowMinDifficultyBlocks = false;
        consensus.enforce_BIP94 = false;
        consensus.fPowNoRetargeting = false;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].bit = 28;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nStartTime = Consensus::BIP9Deployment::NEVER_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].threshold = 1815; // 90%
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].period = 2016;

        // Bitcoin deployments stay disabled until B3Coin's post-fork rules
        // are explicitly specified and activated.
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].bit = 2;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nStartTime = Consensus::BIP9Deployment::NEVER_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].min_activation_height = 0;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].threshold = 1815; // 90%
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].period = 2016;

        consensus.nMinimumChainWork = uint256{};
        consensus.defaultAssumeValid = uint256{};

        /**
         * The message start string is designed to be unlikely to occur in normal data.
         * The characters are rarely used upper ASCII, not valid as UTF-8, and produce
         * a large 32-bit integer with any alignment.
         */
        // Preserve the final legacy B3Coin wire protocol so existing peers
        // can exchange the historical chain with B3Coin Core.
        pchMessageStart[0] = 0xb3;
        pchMessageStart[1] = 0x2e;
        pchMessageStart[2] = 0x1e;
        pchMessageStart[3] = 0xe6;
        nDefaultPort = 5647;
        nPruneAfterHeight = 1000;
        m_assumed_blockchain_size = 0;
        m_assumed_chain_state_size = 0;

        genesis = legacy::CreateCoreGenesisBlock();
        consensus.hashGenesisBlock = genesis.GetHash(consensus, /*height=*/0);
        assert(consensus.hashGenesisBlock == uint256{"4b0d7f133c5267d715d4d8992635a5490d1edd6b7072cce3f8fe116aba983b6a"});
        assert(genesis.hashMerkleRoot == uint256{"4243fd570d4cb2e2930767f5bf18b2f65f1b7c4e16a392552d1efadeec00753d"});

        // The canonical FN Genesis artifact is compiled into the binary, then
        // checked against independently published release pins before any row
        // is installed in consensus parameters. These are runtime checks, not
        // assertions, so a malformed or stale release build cannot start.
        const std::span<const std::byte> embedded_manifest{
            kernel::data::mainnet_fn_genesis_v1};
        if (embedded_manifest.size() != MAINNET_FN_MANIFEST_SIZE) {
            throw std::runtime_error("mainnet FN Genesis artifact size mismatch");
        }
        const std::span<const unsigned char> manifest_bytes{
            reinterpret_cast<const unsigned char*>(embedded_manifest.data()),
            embedded_manifest.size()};
        if (HexStr(modern::FnGenesisManifestFileSha256(manifest_bytes)) !=
            "c80470eec785600f33fa2e69c520ff331c2b354ebf6e0a9bf8cae7d1eb5f9dca") {
            throw std::runtime_error("mainnet FN Genesis artifact SHA256 mismatch");
        }

        std::string manifest_error;
        auto decoded{modern::DecodeFnGenesisManifestFileV1(
            manifest_bytes, &manifest_error)};
        if (!decoded) {
            throw std::runtime_error(
                "invalid mainnet FN Genesis artifact: " + manifest_error);
        }
        const uint256 pinned_domain{
            "6a48d15d8da05571e0e7afe5d49bfae0ca7cd71305297f04461603e92a2651a6"};
        const uint256 pinned_root{
            "e8f282a7dcaa9a8fbcfcc5c22ba4f456e5b50968fcf899aaacdaca65bef898ec"};
        const auto configured_domain{modern::ModernChainDomain(
            consensus.hashGenesisBlock, *consensus.legacy_final_hash)};
        if (!configured_domain || *configured_domain != pinned_domain ||
            decoded->chain_domain != pinned_domain) {
            throw std::runtime_error("mainnet FN Genesis chain-domain mismatch");
        }
        if (decoded->fn_genesis_height != MAINNET_FN_GENESIS_HEIGHT ||
            decoded->fn_genesis_height !=
                static_cast<uint32_t>(*consensus.hard_fork_height)) {
            throw std::runtime_error("mainnet FN Genesis height mismatch");
        }
        if (decoded->manifest_version != MAINNET_FN_MANIFEST_VERSION ||
            decoded->manifest_version !=
                modern::FN_GENESIS_MANIFEST_VERSION_V1) {
            throw std::runtime_error("mainnet FN Genesis version mismatch");
        }
        if (decoded->manifest.size() != MAINNET_FN_MANIFEST_COUNT) {
            throw std::runtime_error("mainnet FN Genesis row-count mismatch");
        }
        if (decoded->rights_root != pinned_root) {
            throw std::runtime_error("mainnet FN Genesis rights-root mismatch");
        }

        consensus.fn_genesis_manifest_version = decoded->manifest_version;
        consensus.fn_genesis_rights_root = pinned_root;
        consensus.fn_genesis_manifest = std::move(decoded->manifest);
        if (!modern::CheckFnGenesisConfiguration(consensus, manifest_error)) {
            throw std::runtime_error(
                "invalid mainnet FN Genesis configuration: " + manifest_error);
        }

        // One-time finality signer recovery pin. The recovery itself changes
        // validator signing behaviour; its anchor is separately enforced as
        // a hardened modern block checkpoint above.
        // Incident: validators signed epoch-0 checkpoint 811,631 on a branch
        // that was later discarded (that block is no longer on any node's
        // active chain), the finalized checkpoint stayed at 811,591, and the
        // locked validators hold 27,000,666 of the 58,782,918 total weight
        // while the quorum needs 39,188,613, so no newer certificate -- the
        // protocol's only unlock proof -- could ever be included. The agreed
        // recovery anchor is the hardened current-chain block at 811,641 (the
        // next scheduled checkpoint above the incident). A journal holding
        // exactly the incident vote moves only its ancestry lock to that
        // anchor once it has the normal 12-block finality-signing depth (tip
        // >= 811,653); the recorded vote is kept and the next signature is
        // 811,651 or later.
        // The 811,591 certificate already certified the epoch-0 handover, so
        // the tracker rotated into epoch 1 at 812,441 on schedule; the pin
        // resolves the incident sets through the {current, current-1}
        // window and therefore still applies after that rotation, and also
        // after the first post-incident (epoch-1) certificate, which is not
        // a protocol unlock proof for an epoch-0 lock. The window closes
        // when epoch 2 starts: the first height >= 812,441 + 1,440 = 813,881
        // once an epoch-1 certificate is included below it (Set_0 then
        // leaves the window), or, should no epoch-1 certificate ever be
        // included, when the lineage breaks at 813,881 + 10,080 = 823,961.
        // Every locked validator must therefore run this build and be
        // recovered before 813,881. Every hash below was taken from
        // independent observations of the live network, never derived here:
        // on the kept chain (tip 812,499 when observed on
        // 2026-09-05) height 811,631 is c45c033d752fabc3dc782f741fe4319e
        // 37260c5c729e6242e01867966a42442e, not the signed block, and height
        // 811,641 is the anchor checkpointed above and repeated below.
        {
            Consensus::FinalitySignerRecovery recovery;
            recovery.chain_domain = pinned_domain;
            recovery.incident_height = 811'631;
            recovery.incident_block_hash = uint256{
                "86297c1075392fa614a6b0733eeb178de0eb8dc11602226b2b10344453426be0"};
            recovery.incident_epoch = 0;
            recovery.incident_signing_set_hash = uint256{
                "ff7c306f539eec01c793cd7fd389672c53a955d10f00758a2807ef0e9d22514e"};
            recovery.incident_successor_set_hash = uint256{
                "6dd7d4575e9f1d74036c7c86175e4fd2e6cf9dc621cddac5b91831b85361d63a"};
            recovery.anchor_height = 811'641;
            recovery.anchor_block_hash = uint256{
                "5dbb0e582be41444933d43c9dda576f15a2922a870c3fb9d1c47b84b473b1f75"};
            const auto anchor_checkpoint{
                consensus.modern_checkpoints.find(recovery.anchor_height)};
            if (!recovery.Valid() ||
                anchor_checkpoint == consensus.modern_checkpoints.end() ||
                anchor_checkpoint->second != recovery.anchor_block_hash) {
                throw std::runtime_error(
                    "invalid mainnet finality signer recovery pin");
            }
            consensus.finality_signer_recoveries.push_back(recovery);
        }

        // Core treats vSeeds as DNS hostnames. These legacy values are literal
        // IPv4 endpoints, so feed them through its fixed-seed path instead.
        // They are historical bootstrap addresses, not a claim that each is
        // still online.
        vSeeds.clear();
        vFixedSeeds.assign(B3COIN_FIXED_SEEDS.begin(), B3COIN_FIXED_SEEDS.end());
        vModernRecoverySeeds.assign(B3COIN_MODERN_RECOVERY_SEEDS.begin(),
                                    B3COIN_MODERN_RECOVERY_SEEDS.end());

        base58Prefixes[PUBKEY_ADDRESS] = std::vector<unsigned char>(1,63);
        base58Prefixes[SCRIPT_ADDRESS] = std::vector<unsigned char>(1,85);
        base58Prefixes[SECRET_KEY] =     std::vector<unsigned char>(1,153);
        base58Prefixes[EXT_PUBLIC_KEY] = {0x04, 0x88, 0xB2, 0x1E};
        base58Prefixes[EXT_SECRET_KEY] = {0x04, 0x88, 0xAD, 0xE4};

        bech32_hrp = "b3";

        fDefaultConsistencyChecks = false;
        m_is_mockable_chain = false;

        m_assumeutxo_data = {
            {
                .height = 840'000,
                .hash_serialized = AssumeutxoHash{uint256{"a2a5521b1b5ab65f67818e5e8eccabb7171a517f9e2382208f77687310768f96"}},
                .m_chain_tx_count = 991032194,
                .blockhash = uint256{"0000000000000000000320283a032748cef8227873ff4872689bf23f1cda83a5"},
            },
            {
                .height = 880'000,
                .hash_serialized = AssumeutxoHash{uint256{"dbd190983eaf433ef7c15f78a278ae42c00ef52e0fd2a54953782175fbadcea9"}},
                .m_chain_tx_count = 1145604538,
                .blockhash = uint256{"000000000000000000010b17283c3c400507969a9c2afd1dcf2082ec5cca2880"},
            },
            {
                .height = 910'000,
                .hash_serialized = AssumeutxoHash{uint256{"4daf8a17b4902498c5787966a2b51c613acdab5df5db73f196fa59a4da2f1568"}},
                .m_chain_tx_count = 1226586151,
                .blockhash = uint256{"0000000000000000000108970acb9522ffd516eae17acddcb1bd16469194a821"},
            },
            {
                .height = 935'000,
                .hash_serialized = AssumeutxoHash{uint256{"e4b90ef9eae834f56c4b64d2d50143cee10ad87994c614d7d04125e2a6025050"}},
                .m_chain_tx_count = 1305397408,
                .blockhash = uint256{"0000000000000000000147034958af1652b2b91bba607beacc5e72a56f0fb5ee"},
            }
        };

        chainTxData = ChainTxData{
            // Data from RPC: getchaintxstats 4096 00000000000000000000ccebd6d74d9194d8dcdc1d177c478e094bfad51ba5ac
            .nTime    = 1772055173,
            .tx_count = 1315805869,
            .dTxRate  = 5.40111006496122,
        };

        // Generated by headerssync-params.py on 2026-02-25.
        m_headers_sync_params = HeadersSyncParams{
            .commitment_period = 641,
            .redownload_buffer_size = 15218, // 15218/641 = ~23.7 commitments
        };

        // No B3Coin AssumeUTXO snapshot has been independently verified yet.
        m_assumeutxo_data.clear();
        chainTxData = ChainTxData{.nTime = 0, .tx_count = 0, .dTxRate = 0.0};
        m_headers_sync_params = HeadersSyncParams{};
    }
};

/**
 * Testnet (v3): public test network which is reset from time to time.
 */
class CTestNetParams : public CChainParams {
public:
    CTestNetParams() {
        m_chain_type = ChainType::TESTNET;
        consensus.signet_blocks = false;
        consensus.signet_challenge.clear();
        consensus.nSubsidyHalvingInterval = 210000;
        consensus.script_flag_exceptions.emplace( // BIP16 exception
            uint256{"00000000dd30457c001f4095d208cc1296b0eed002427aa599874af7a432b105"}, SCRIPT_VERIFY_NONE);
        consensus.BIP34Height = 21111;
        consensus.BIP34Hash = uint256{"0000000023b3a96d3484e5abb3755c413e7d41500f8e2a5c3f0dd01299cd8ef8"};
        consensus.BIP65Height = 581885; // 00000000007f6655f22f98e72ed80d8b06dc761d5da09df0fa1dc4be4f861eb6
        consensus.BIP66Height = 330776; // 000000002104c8c45e99a8853285a3b592602a3ccde2b832481da85e9e4ba182
        consensus.CSVHeight = 770112; // 00000000025e930139bac5c6c31a403776da130831ab85be56578f3fa75369bb
        consensus.SegwitHeight = 834624; // 00000000002b980fcd729daaa248fd9316a5200e9b367f4ff2c42453e84201ca
        consensus.MinBIP9WarningHeight = 836640; // segwit activation height + miner confirmation window
        consensus.powLimit = uint256{"00000000ffffffffffffffffffffffffffffffffffffffffffffffffffffffff"};
        consensus.nPowTargetTimespan = 14 * 24 * 60 * 60; // two weeks
        consensus.nPowTargetSpacing = 10 * 60;
        consensus.fPowAllowMinDifficultyBlocks = true;
        consensus.enforce_BIP94 = false;
        consensus.fPowNoRetargeting = false;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].bit = 28;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nStartTime = Consensus::BIP9Deployment::NEVER_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].threshold = 1512; // 75%
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].period = 2016;

        // Deployment of Taproot (BIPs 340-342)
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].bit = 2;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nStartTime = 1619222400; // April 24th, 2021
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nTimeout = 1628640000; // August 11th, 2021
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].threshold = 1512; // 75%
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].period = 2016;

        consensus.nMinimumChainWork = uint256{"0000000000000000000000000000000000000000000017dde1c649f3708d14b6"};
        consensus.defaultAssumeValid = uint256{"000000007a61e4230b28ac5cb6b5e5a0130de37ac1faf2f8987d2fa6505b67f4"}; // 4842348

        pchMessageStart[0] = 0x0b;
        pchMessageStart[1] = 0x11;
        pchMessageStart[2] = 0x09;
        pchMessageStart[3] = 0x07;
        nDefaultPort = 18333;
        nPruneAfterHeight = 1000;
        m_assumed_blockchain_size = 245;
        m_assumed_chain_state_size = 19;

        genesis = CreateGenesisBlock(1296688602, 414098458, 0x1d00ffff, 1, BITCOIN_GENESIS_REWARD);
        consensus.hashGenesisBlock = genesis.GetHash();
        assert(consensus.hashGenesisBlock == uint256{"000000000933ea01ad0ee984209779baaec3ced90fa3f408719526f8d77f4943"});
        assert(genesis.hashMerkleRoot == uint256{"4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b"});

        vFixedSeeds.clear();
        vSeeds.clear();
        // nodes with support for servicebits filtering should be at the top
        vSeeds.emplace_back("testnet-seed.bitcoin.jonasschnelli.ch.");
        vSeeds.emplace_back("seed.tbtc.petertodd.net.");
        vSeeds.emplace_back("seed.testnet.bitcoin.sprovoost.nl.");
        vSeeds.emplace_back("testnet-seed.bluematt.me."); // Just a static list of stable node(s), only supports x9
        vSeeds.emplace_back("seed.testnet.achownodes.xyz."); // Ava Chow, only supports x1, x5, x9, x49, x809, x849, xd, x400, x404, x408, x448, xc08, xc48, x40c

        base58Prefixes[PUBKEY_ADDRESS] = std::vector<unsigned char>(1,111);
        base58Prefixes[SCRIPT_ADDRESS] = std::vector<unsigned char>(1,196);
        base58Prefixes[SECRET_KEY] =     std::vector<unsigned char>(1,239);
        base58Prefixes[EXT_PUBLIC_KEY] = {0x04, 0x35, 0x87, 0xCF};
        base58Prefixes[EXT_SECRET_KEY] = {0x04, 0x35, 0x83, 0x94};

        bech32_hrp = "tb";

        vFixedSeeds = std::vector<uint8_t>(std::begin(chainparams_seed_test), std::end(chainparams_seed_test));

        fDefaultConsistencyChecks = false;
        m_is_mockable_chain = false;

        m_assumeutxo_data = {
            {
                .height = 2'500'000,
                .hash_serialized = AssumeutxoHash{uint256{"f841584909f68e47897952345234e37fcd9128cd818f41ee6c3ca68db8071be7"}},
                .m_chain_tx_count = 66484552,
                .blockhash = uint256{"0000000000000093bcb68c03a9a168ae252572d348a2eaeba2cdf9231d73206f"},
            },
            {
                .height = 4'840'000,
                .hash_serialized = AssumeutxoHash{uint256{"ce6bb677bb2ee9789c4a1c9d73e6683c53fc20e8fdbedbdaaf468982a0c8db2a"}},
                .m_chain_tx_count = 536078574,
                .blockhash = uint256{"00000000000000f4971a7fb37fbdff89315b69a2e1920c467654a382f0d64786"},
            }
        };

        chainTxData = ChainTxData{
            // Data from RPC: getchaintxstats 4096 000000007a61e4230b28ac5cb6b5e5a0130de37ac1faf2f8987d2fa6505b67f4
            .nTime    = 1772051651,
            .tx_count = 536108416,
            .dTxRate  = 0.02691479016257117,
        };

        // Generated by headerssync-params.py on 2026-02-25.
        m_headers_sync_params = HeadersSyncParams{
            .commitment_period = 673,
            .redownload_buffer_size = 14460, // 14460/673 = ~21.5 commitments
        };
    }
};

/**
 * Testnet (v4): public test network which is reset from time to time.
 */
class CTestNet4Params : public CChainParams {
public:
    CTestNet4Params() {
        m_chain_type = ChainType::TESTNET4;
        consensus.signet_blocks = false;
        consensus.signet_challenge.clear();
        consensus.nSubsidyHalvingInterval = 210000;
        consensus.BIP34Height = 1;
        consensus.BIP34Hash = uint256{};
        consensus.BIP65Height = 1;
        consensus.BIP66Height = 1;
        consensus.CSVHeight = 1;
        consensus.SegwitHeight = 1;
        consensus.MinBIP9WarningHeight = 0;
        consensus.powLimit = uint256{"00000000ffffffffffffffffffffffffffffffffffffffffffffffffffffffff"};
        consensus.nPowTargetTimespan = 14 * 24 * 60 * 60; // two weeks
        consensus.nPowTargetSpacing = 10 * 60;
        consensus.fPowAllowMinDifficultyBlocks = true;
        consensus.enforce_BIP94 = true;
        consensus.fPowNoRetargeting = false;

        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].bit = 28;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nStartTime = Consensus::BIP9Deployment::NEVER_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].threshold = 1512; // 75%
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].period = 2016;

        // Deployment of Taproot (BIPs 340-342)
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].bit = 2;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nStartTime = Consensus::BIP9Deployment::ALWAYS_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].threshold = 1512; // 75%
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].period = 2016;

        consensus.nMinimumChainWork = uint256{"0000000000000000000000000000000000000000000009a0fe15d0177d086304"};
        consensus.defaultAssumeValid = uint256{"0000000002368b1e4ee27e2e85676ae6f9f9e69579b29093e9a82c170bf7cf8a"}; // 123613

        pchMessageStart[0] = 0x1c;
        pchMessageStart[1] = 0x16;
        pchMessageStart[2] = 0x3f;
        pchMessageStart[3] = 0x28;
        nDefaultPort = 48333;
        nPruneAfterHeight = 1000;
        m_assumed_blockchain_size = 31;
        m_assumed_chain_state_size = 2;

        const char* testnet4_genesis_msg = "03/May/2024 000000000000000000001ebd58c244970b3aa9d783bb001011fbe8ea8e98e00e";
        const CScript testnet4_genesis_script = CScript() << "000000000000000000000000000000000000000000000000000000000000000000"_hex << OP_CHECKSIG;
        genesis = CreateGenesisBlock(testnet4_genesis_msg,
                testnet4_genesis_script,
                1714777860,
                393743547,
                0x1d00ffff,
                1,
                BITCOIN_GENESIS_REWARD);
        consensus.hashGenesisBlock = genesis.GetHash();
        assert(consensus.hashGenesisBlock == uint256{"00000000da84f2bafbbc53dee25a72ae507ff4914b867c565be350b0da8bf043"});
        assert(genesis.hashMerkleRoot == uint256{"7aa0a7ae1e223414cb807e40cd57e667b718e42aaf9306db9102fe28912b7b4e"});

        vFixedSeeds.clear();
        vSeeds.clear();
        // nodes with support for servicebits filtering should be at the top
        vSeeds.emplace_back("seed.testnet4.bitcoin.sprovoost.nl."); // Sjors Provoost
        vSeeds.emplace_back("seed.testnet4.wiz.biz."); // Jason Maurice

        base58Prefixes[PUBKEY_ADDRESS] = std::vector<unsigned char>(1,111);
        base58Prefixes[SCRIPT_ADDRESS] = std::vector<unsigned char>(1,196);
        base58Prefixes[SECRET_KEY] =     std::vector<unsigned char>(1,239);
        base58Prefixes[EXT_PUBLIC_KEY] = {0x04, 0x35, 0x87, 0xCF};
        base58Prefixes[EXT_SECRET_KEY] = {0x04, 0x35, 0x83, 0x94};

        bech32_hrp = "tb";

        vFixedSeeds = std::vector<uint8_t>(std::begin(chainparams_seed_testnet4), std::end(chainparams_seed_testnet4));

        fDefaultConsistencyChecks = false;
        m_is_mockable_chain = false;

        m_assumeutxo_data = {
            {
                .height = 90'000,
                .hash_serialized = AssumeutxoHash{uint256{"784fb5e98241de66fdd429f4392155c9e7db5c017148e66e8fdbc95746f8b9b5"}},
                .m_chain_tx_count = 11347043,
                .blockhash = uint256{"0000000002ebe8bcda020e0dd6ccfbdfac531d2f6a81457191b99fc2df2dbe3b"},
            },
            {
                .height = 120'000,
                .hash_serialized = AssumeutxoHash{uint256{"10b05d05ad468d0971162e1b222a4aa66caca89da2bb2a93f8f37fb29c4794b0"}},
                .m_chain_tx_count = 14141057,
                .blockhash = uint256{"000000000bd2317e51b3c5794981c35ba894ce27d3e772d5c39ecd9cbce01dc8"},
            }
        };

        chainTxData = ChainTxData{
            // Data from RPC: getchaintxstats 4096 0000000002368b1e4ee27e2e85676ae6f9f9e69579b29093e9a82c170bf7cf8a
            .nTime    = 1772013387,
            .tx_count = 14191421,
            .dTxRate  = 0.01848579579528412,
        };

        // Generated by headerssync-params.py on 2026-02-25.
        m_headers_sync_params = HeadersSyncParams{
            .commitment_period = 606,
            .redownload_buffer_size = 16092, // 16092/606 = ~26.6 commitments
        };
    }
};

/**
 * Signet: test network with an additional consensus parameter (see BIP325).
 */
class SigNetParams : public CChainParams {
public:
    explicit SigNetParams(const SigNetOptions& options)
    {
        std::vector<uint8_t> bin;
        vFixedSeeds.clear();
        vSeeds.clear();

        if (!options.challenge) {
            bin = "512103ad5e0edad18cb1f0fc0d28a3d4f1f3e445640337489abb10404f2d1e086be430210359ef5021964fe22d6f8e05b2463c9540ce96883fe3b278760f048f5189f2e6c452ae"_hex_v_u8;
            vFixedSeeds = std::vector<uint8_t>(std::begin(chainparams_seed_signet), std::end(chainparams_seed_signet));
            vSeeds.emplace_back("seed.signet.bitcoin.sprovoost.nl.");
            vSeeds.emplace_back("seed.signet.achownodes.xyz."); // Ava Chow, only supports x1, x5, x9, x49, x809, x849, xd, x400, x404, x408, x448, xc08, xc48, x40c

            consensus.nMinimumChainWork = uint256{"00000000000000000000000000000000000000000000000000000b463ea0a4b8"};
            consensus.defaultAssumeValid = uint256{"00000008414aab61092ef93f1aacc54cf9e9f16af29ddad493b908a01ff5c329"}; // 293175
            m_assumed_blockchain_size = 24;
            m_assumed_chain_state_size = 4;
            chainTxData = ChainTxData{
                // Data from RPC: getchaintxstats 4096 00000008414aab61092ef93f1aacc54cf9e9f16af29ddad493b908a01ff5c329
                .nTime    = 1772055248,
                .tx_count = 28676833,
                .dTxRate  = 0.06736623436338929,
            };
        } else {
            bin = *options.challenge;
            consensus.nMinimumChainWork = uint256{};
            consensus.defaultAssumeValid = uint256{};
            m_assumed_blockchain_size = 0;
            m_assumed_chain_state_size = 0;
            chainTxData = ChainTxData{
                0,
                0,
                0,
            };
            LogInfo("Signet with challenge %s", HexStr(bin));
        }

        if (options.seeds) {
            vSeeds = *options.seeds;
        }

        m_chain_type = ChainType::SIGNET;
        consensus.signet_blocks = true;
        consensus.signet_challenge.assign(bin.begin(), bin.end());
        consensus.nSubsidyHalvingInterval = 210000;
        consensus.BIP34Height = 1;
        consensus.BIP34Hash = uint256{};
        consensus.BIP65Height = 1;
        consensus.BIP66Height = 1;
        consensus.CSVHeight = 1;
        consensus.SegwitHeight = 1;
        consensus.nPowTargetTimespan = 14 * 24 * 60 * 60; // two weeks
        consensus.nPowTargetSpacing = 10 * 60;
        consensus.fPowAllowMinDifficultyBlocks = false;
        consensus.enforce_BIP94 = false;
        consensus.fPowNoRetargeting = false;
        consensus.MinBIP9WarningHeight = 0;
        consensus.powLimit = uint256{"00000377ae000000000000000000000000000000000000000000000000000000"};
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].bit = 28;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nStartTime = Consensus::BIP9Deployment::NEVER_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].threshold = 1815; // 90%
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].period = 2016;

        // Activation of Taproot (BIPs 340-342)
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].bit = 2;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nStartTime = Consensus::BIP9Deployment::ALWAYS_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].threshold = 1815; // 90%
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].period = 2016;

        // message start is defined as the first 4 bytes of the sha256d of the block script
        HashWriter h{};
        h << consensus.signet_challenge;
        uint256 hash = h.GetHash();
        std::copy_n(hash.begin(), 4, pchMessageStart.begin());

        nDefaultPort = 38333;
        nPruneAfterHeight = 1000;

        genesis = CreateGenesisBlock(1598918400, 52613770, 0x1e0377ae, 1, BITCOIN_GENESIS_REWARD);
        consensus.hashGenesisBlock = genesis.GetHash();
        assert(consensus.hashGenesisBlock == uint256{"00000008819873e925422c1ff0f99f7cc9bbb232af63a077a480a3633bee1ef6"});
        assert(genesis.hashMerkleRoot == uint256{"4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b"});

        m_assumeutxo_data = {
            {
                .height = 160'000,
                .hash_serialized = AssumeutxoHash{uint256{"fe0a44309b74d6b5883d246cb419c6221bcccf0b308c9b59b7d70783dbdf928a"}},
                .m_chain_tx_count = 2289496,
                .blockhash = uint256{"0000003ca3c99aff040f2563c2ad8f8ec88bd0fd6b8f0895cfaf1ef90353a62c"},
            },
            {
                .height = 290'000,
                .hash_serialized = AssumeutxoHash{uint256{"97267e000b4b876800167e71b9123f1529d13b14308abec2888bbd2160d14545"}},
                .m_chain_tx_count = 28547497,
                .blockhash = uint256{"0000000577f2741bb30cd9d39d6d71b023afbeb9764f6260786a97969d5c9ac0"},
            }
        };

        base58Prefixes[PUBKEY_ADDRESS] = std::vector<unsigned char>(1,111);
        base58Prefixes[SCRIPT_ADDRESS] = std::vector<unsigned char>(1,196);
        base58Prefixes[SECRET_KEY] =     std::vector<unsigned char>(1,239);
        base58Prefixes[EXT_PUBLIC_KEY] = {0x04, 0x35, 0x87, 0xCF};
        base58Prefixes[EXT_SECRET_KEY] = {0x04, 0x35, 0x83, 0x94};

        bech32_hrp = "tb";

        fDefaultConsistencyChecks = false;
        m_is_mockable_chain = false;

        // Generated by headerssync-params.py on 2026-02-25.
        m_headers_sync_params = HeadersSyncParams{
            .commitment_period = 620,
            .redownload_buffer_size = 15724, // 15724/620 = ~25.4 commitments
        };
    }
};

/**
 * Regression test: intended for private networks only. Has minimal difficulty to ensure that
 * blocks can be found instantly.
 */
class CRegTestParams : public CChainParams
{
public:
    explicit CRegTestParams(const RegTestOptions& opts)
    {
        m_chain_type = ChainType::REGTEST;
        consensus.fm2_regtest_vault = true;
        consensus.signet_blocks = false;
        consensus.signet_challenge.clear();
        consensus.nSubsidyHalvingInterval = 150;
        consensus.BIP34Height = 1; // Always active unless overridden
        consensus.BIP34Hash = uint256();
        consensus.BIP65Height = 1;  // Always active unless overridden
        consensus.BIP66Height = 1;  // Always active unless overridden
        consensus.CSVHeight = 1;    // Always active unless overridden
        consensus.SegwitHeight = 0; // Always active unless overridden
        consensus.MinBIP9WarningHeight = 0;
        consensus.powLimit = uint256{"7fffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"};
        consensus.nPowTargetTimespan = 24 * 60 * 60; // one day
        consensus.nPowTargetSpacing = 10 * 60;
        consensus.fPowAllowMinDifficultyBlocks = true;
        consensus.enforce_BIP94 = opts.enforce_bip94;
        consensus.fPowNoRetargeting = true;

        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].bit = 28;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nStartTime = 0;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].threshold = 108; // 75%
        consensus.vDeployments[Consensus::DEPLOYMENT_TESTDUMMY].period = 144; // Faster than normal for regtest (144 instead of 2016)

        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].bit = 2;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nStartTime = Consensus::BIP9Deployment::ALWAYS_ACTIVE;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].nTimeout = Consensus::BIP9Deployment::NO_TIMEOUT;
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].min_activation_height = 0; // No activation delay
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].threshold = 108; // 75%
        consensus.vDeployments[Consensus::DEPLOYMENT_TAPROOT].period = 144;

        consensus.nMinimumChainWork = uint256{};
        consensus.defaultAssumeValid = uint256{};

        pchMessageStart[0] = 0xfa;
        pchMessageStart[1] = 0xbf;
        pchMessageStart[2] = 0xb5;
        pchMessageStart[3] = 0xda;
        nDefaultPort = 18444;
        nPruneAfterHeight = opts.fastprune ? 100 : 1000;
        m_assumed_blockchain_size = 0;
        m_assumed_chain_state_size = 0;

        for (const auto& [dep, height] : opts.activation_heights) {
            switch (dep) {
            case Consensus::BuriedDeployment::DEPLOYMENT_SEGWIT:
                consensus.SegwitHeight = int{height};
                break;
            case Consensus::BuriedDeployment::DEPLOYMENT_HEIGHTINCB:
                consensus.BIP34Height = int{height};
                break;
            case Consensus::BuriedDeployment::DEPLOYMENT_DERSIG:
                consensus.BIP66Height = int{height};
                break;
            case Consensus::BuriedDeployment::DEPLOYMENT_CLTV:
                consensus.BIP65Height = int{height};
                break;
            case Consensus::BuriedDeployment::DEPLOYMENT_CSV:
                consensus.CSVHeight = int{height};
                break;
            }
        }

        for (const auto& [deployment_pos, version_bits_params] : opts.version_bits_parameters) {
            consensus.vDeployments[deployment_pos].nStartTime = version_bits_params.start_time;
            consensus.vDeployments[deployment_pos].nTimeout = version_bits_params.timeout;
            consensus.vDeployments[deployment_pos].min_activation_height = version_bits_params.min_activation_height;
        }

        genesis = CreateGenesisBlock(1296688602, 2, 0x207fffff, 1, BITCOIN_GENESIS_REWARD);
        consensus.hashGenesisBlock = genesis.GetHash();
        assert(consensus.hashGenesisBlock == uint256{"0f9188f13cb7b2c71f2a335e3a4fc328bf5beb436012afca590b1a11466e2206"});
        assert(genesis.hashMerkleRoot == uint256{"4a5e1e4baab89f3a32518a88c31bc87f618f76673e2cc77ab2127b7afdeda33b"});

        if (opts.b3_modern) {
            // Contract-64 regtest activation overrides: a DISTINCT regtest
            // scaffolding network. H = 0: a deterministic legacy-FORMAT
            // genesis (the legacy era validates block 0 under legacy rules,
            // exactly like the unit fixtures' synthetic genesis; the real
            // B3 mainnet genesis is untouched by construction) is the whole
            // legacy era and X = its hash, known here, so admission is never
            // X-blank; the corridor runs from height 1, modern PoS after it.
            // These pins ARE the F = M activation switch
            // (Consensus::ModernObjectRulesActive): cells, MPA, BLS
            // finality, the pin and the one-stake-universe eligibility come
            // live exactly as on a pinned mainnet, only with scaled
            // scaffolding constants. Deployment posture mirrors B3 mainnet
            // and the fixtures: no SegWit, no BIP34/65/66/CSV heights (the
            // legacy-format genesis predates them; use -addresstype=legacy).
            const B3ModernRegTestOptions& b3{*opts.b3_modern};
            {
                CMutableTransaction coinbase;
                coinbase.version = 1;
                coinbase.nTime = 1'400'000'000;
                coinbase.m_legacy_encoding = true;
                coinbase.vin.resize(1);
                coinbase.vin[0].prevout.SetNull();
                coinbase.vin[0].scriptSig = CScript() << CScriptNum{0} << CScriptNum{42};
                coinbase.vout.emplace_back(0, CScript{});
                genesis = CBlock{};
                genesis.nVersion = 1;
                genesis.hashPrevBlock.SetNull();
                genesis.nTime = 1'400'000'000;
                genesis.nBits = 0x207fffff;
                genesis.nNonce = 0;
                genesis.vtx.push_back(MakeTransactionRef(std::move(coinbase)));
                genesis.hashMerkleRoot = BlockMerkleRoot(genesis);
                consensus.hashGenesisBlock = genesis.GetLegacyB3Hash();
            }
            consensus.BIP34Height = std::numeric_limits<int>::max();
            consensus.BIP34Hash = uint256{};
            consensus.BIP65Height = std::numeric_limits<int>::max();
            consensus.BIP66Height = std::numeric_limits<int>::max();
            consensus.CSVHeight = std::numeric_limits<int>::max();
            consensus.SegwitHeight = std::numeric_limits<int>::max();
            consensus.legacy_b3coin = true;
            consensus.hard_fork_height = 1;
            consensus.legacy_final_hash = consensus.hashGenesisBlock;
            consensus.transition_pow_length = b3.corridor_length;
            consensus.transition_pow_bits = 0x207fffff;
            consensus.transition_pow_min_spacing = b3.corridor_spacing;
            consensus.transition_pow_reward = b3.corridor_reward;
            consensus.min_stake_amount = b3.min_stake_amount;
            Consensus::ModernPosParams pos{};
            pos.block_interval_seconds = b3.block_interval;
            pos.round_seconds = b3.round_seconds;
            pos.reorg_horizon = b3.reorg_horizon;
            pos.finality_epoch_blocks = b3.epoch_length;
            pos.checkpoint_interval = b3.checkpoint_interval;
            pos.checkpoint_depth = b3.checkpoint_depth;
            pos.max_epoch_extension = b3.max_epoch_extension;
            pos.min_finality_set = b3.min_finality_set;
            pos.reward = b3.modern_reward;
            pos.halving_interval = b3.halving_interval;
            pos.treasury_percent = static_cast<uint32_t>(b3.treasury_percent);
            pos.treasury_script = b3.treasury_script;
            if (b3.flowmesh_test && pos.treasury_script.empty()) {
                // Deterministic functional-test wallet #0 legacy P2PKH. The
                // value is test scaffolding only; callers may still override
                // it explicitly with -b3treasuryscript.
                pos.treasury_script = {
                    OP_DUP, OP_HASH160, 0x14,
                    0x2b, 0x45, 0x69, 0x20, 0x36, 0x94, 0xfc, 0x99,
                    0x7e, 0x13, 0xf2, 0xc0, 0xa1, 0x38, 0x3b, 0x9e,
                    0x16, 0xc7, 0x7a, 0x0d,
                    OP_EQUALVERIFY, OP_CHECKSIG,
                };
            }
            assert(pos.Valid());
            consensus.modern_pos = pos;

            if (b3.bridge_pins && !b3.flowmesh_test) {
                throw std::runtime_error("-b3bridgepins requires -b3flowmeshtest");
            }
            if (b3.flowmesh_test) {
                consensus.fm2_regtest_checkpoint_authority = b3.fm2_checkpoint_authority;
                consensus.fm2_durable_undo_config = b3.fm2_durable_undo_config;
                // Four deterministic functional-test wallets share the
                // synthetic historical population. Every right is unique and
                // raw-byte sorted, exactly like a sealed mainnet manifest.
                static constexpr std::array<std::array<unsigned char, 20>, 4>
                    TEST_RECIPIENTS{{
                        {0x2b, 0x45, 0x69, 0x20, 0x36, 0x94, 0xfc, 0x99,
                         0x7e, 0x13, 0xf2, 0xc0, 0xa1, 0x38, 0x3b, 0x9e,
                         0x16, 0xc7, 0x7a, 0x0d},
                        {0x83, 0xa8, 0x8d, 0x66, 0xf7, 0xac, 0x4a, 0xce,
                         0x0d, 0x24, 0xbb, 0x6e, 0x58, 0xb7, 0x5a, 0xbb,
                         0x9f, 0x64, 0x95, 0xe7},
                        {0x4f, 0xf7, 0x85, 0xb8, 0x22, 0x1d, 0xc2, 0x06,
                         0x31, 0x4c, 0xa1, 0x2e, 0x65, 0x77, 0x3a, 0x87,
                         0x6d, 0xff, 0x30, 0xff},
                        {0x6b, 0x6a, 0x33, 0x90, 0xff, 0xbd, 0xdf, 0x97,
                         0xcb, 0x36, 0xf7, 0x10, 0x7c, 0x07, 0x39, 0xb1,
                         0xe3, 0xe5, 0x50, 0xda},
                    }};

                consensus.fn_genesis_required = true;
                consensus.fn_genesis_manifest.reserve(
                    Consensus::HISTORICAL_FN_PROVEN_FLOOR);
                for (uint32_t i{0};
                     i < Consensus::HISTORICAL_FN_PROVEN_FLOOR; ++i) {
                    Consensus::FnGenesisRight right;
                    WriteBE32(right.pod_id.begin(), i + 1);
                    right.recipient_key_hash =
                        TEST_RECIPIENTS[i % TEST_RECIPIENTS.size()];
                    consensus.fn_genesis_manifest.push_back(right);
                }
                const auto domain{modern::ModernChainDomain(
                    consensus.hashGenesisBlock, *consensus.legacy_final_hash)};
                assert(domain.has_value());
                consensus.fn_genesis_rights_root =
                    modern::ComputeFnGenesisManifestRootV1(
                        *domain,
                        static_cast<uint32_t>(*consensus.hard_fork_height),
                        consensus.fn_genesis_manifest);
                assert(consensus.fn_genesis_rights_root.has_value());

                const int modern_start{
                    *consensus.hard_fork_height + b3.corridor_length};
                consensus.fn_pod_activation_height = modern_start + 1;
                consensus.asset_activation_height = modern_start + 2;
                consensus.flowmesh_activation_height =
                    *consensus.asset_activation_height +
                    Consensus::FLOWMESH_ANCHOR_DEPTH;

                // Explicitly complete TEST-ONLY bridge configuration. It
                // exercises the same fail-closed parameter shape while the
                // chain domain ensures this regtest bUSD AssetId cannot equal
                // mainnet's. No value below is a production recommendation.
                Consensus::BridgeAssetParams busd;
                busd.asset = Consensus::ETHEREUM_MAINNET_BUSD_IDENTITY;
                busd.asset.origin_chain_id = 31'337;
                // Synthetic but nonzero: zero is reserved for an incomplete
                // deployment manifest on every network, including regtest.
                busd.origin_deployment_block = 1;
                busd.vault_runtime_code_hash = uint256{uint8_t{6}};
                busd.implementation_or_adapter = uint256{uint8_t{1}};
                busd.adapter_version = 1;
                busd.recipient_encoding_version =
                    Consensus::BRIDGE_RECIPIENT_VERSION_P2PKH_V1;
                busd.activation_height = consensus.flowmesh_activation_height;
                // Test-only chains exercise the complete round trip at the
                // inbound height. Mainnet deliberately leaves the independent
                // outbound gate unset until a later reviewed release.
                consensus.bridge_withdrawal_activation_height =
                    busd.activation_height;
                busd.mint_caps = Consensus::BridgeMintCaps{
                    .max_per_block = B3RegTestBridgePins::DEFAULT_MAX_PER_BLOCK,
                    .max_per_epoch = B3RegTestBridgePins::DEFAULT_MAX_PER_EPOCH,
                    .epoch_length_blocks = static_cast<uint32_t>(b3.epoch_length),
                };
                Consensus::EthereumLightClientPins light_client;
                light_client.trusted_checkpoint_root = uint256{uint8_t{2}};
                light_client.trusted_checkpoint_slot = 1;
                light_client.genesis_validators_root = uint256{uint8_t{3}};
                light_client.fork_schedule = {{0, {0, 0, 0, 0}}};
                light_client.fork_schedule_valid_through_epoch = 1'000'000;
                light_client.min_sync_committee_participants =
                    Consensus::ETHEREUM_SYNC_COMMITTEE_SUPERMAJORITY;
                light_client.max_sync_lag_slots = 8'192;
                busd.light_client = std::move(light_client);
                busd.withdrawal_mode =
                    Consensus::BridgeWithdrawalMode::MANAGED_V1;
                Consensus::BridgeManagedWithdrawalPins withdrawal;
                withdrawal.authority_address.fill(0x42);
                withdrawal.vault_runtime_code_hash =
                    *busd.vault_runtime_code_hash;
                withdrawal.withdrawal_rules_version =
                    Consensus::MANAGED_WITHDRAWAL_RULES_VERSION_V1;
                withdrawal.withdrawal_rules_commitment = uint256{uint8_t{5}};
                busd.managed_withdrawal = withdrawal;
                if (b3.bridge_pins && b3.bridge_pins->has_v1) {
                    // -b3bridgepins (regtest plan section 3.3): point the
                    // synthetic bUSD at a local anvil V1 decentralized
                    // deployment. Chain id 31337 and the A3 activation and
                    // withdrawal heights above are kept, so every pin takes
                    // effect from bridge activation. A file with only a v2
                    // section leaves the synthetic MANAGED_V1 bUSD as is.
                    const B3RegTestBridgePins& pins{*b3.bridge_pins};
                    busd.asset.vault_address = pins.vault;
                    busd.asset.token_address = pins.token;
                    busd.origin_deployment_block = pins.origin_deployment_block;
                    busd.vault_runtime_code_hash = pins.vault_runtime_code_hash;
                    busd.implementation_or_adapter =
                        pins.token_runtime_code_hash;
                    if (pins.max_per_block) {
                        busd.mint_caps->max_per_block = *pins.max_per_block;
                    }
                    if (pins.max_per_epoch) {
                        busd.mint_caps->max_per_epoch = *pins.max_per_epoch;
                    }
                    busd.light_client = pins.light_client;
                    busd.withdrawal_mode = Consensus::BridgeWithdrawalMode::
                        DECENTRALIZED_VERIFIER_V1;
                    busd.managed_withdrawal.reset();
                    busd.decentralized_withdrawal = pins.withdrawal;
                    if (!Consensus::BridgeMintParamsReady(busd)) {
                        throw std::runtime_error(
                            "-b3bridgepins does not form a complete bridge configuration");
                    }
                }
                // The record guard in init.cpp keys on this hash of the whole
                // file, whichever sections it carries.
                if (b3.bridge_pins) {
                    m_b3_bridge_pins_sha256 = b3.bridge_pins->file_sha256;
                }
                assert(Consensus::BridgeMintParamsReady(busd));
                consensus.busd_bridge = std::move(busd);
            }

            // Fresh finality lineage (bridge V2 B-8; regtest plan section
            // 3.3): REGTEST ONLY and only with -b3flowmeshtest. Its genesis
            // G = R_f - 1 is history leaf 0 and must be a V1-grid
            // checkpoint, G >= M and (G - M) mod checkpoint_interval == 0
            // (modern::IsCheckpointHeight). The B-7 staging signer is on
            // whenever the lineage is configured here: on regtest the V1
            // single-vote signer also signs digest V2. No other network
            // sets fresh_lineage.
            if (b3.fresh_max_epoch_extension && !b3.fresh_lineage_height) {
                throw std::runtime_error("-b3freshmaxepochextension requires -b3freshlineageheight");
            }
            if (b3.fresh_key_height && !b3.fresh_lineage_height) {
                throw std::runtime_error("-b3freshkeyheight requires -b3freshlineageheight");
            }
            if (b3.fresh_lineage_height) {
                if (!b3.flowmesh_test) {
                    throw std::runtime_error("-b3freshlineageheight requires -b3flowmeshtest");
                }
                const int fresh_height{*b3.fresh_lineage_height};
                const int extension{b3.fresh_max_epoch_extension.value_or(
                    B3ModernRegTestOptions::DEFAULT_FRESH_MAX_EPOCH_EXTENSION)};
                if (fresh_height <= 1) {
                    throw std::runtime_error("Invalid value for -b3freshlineageheight: must be above 1");
                }
                if (extension <= 0) {
                    throw std::runtime_error("Invalid value for -b3freshmaxepochextension: must be positive");
                }
                const int modern_start{*Consensus::ModernPosStartHeight(consensus)};
                const int genesis_height{fresh_height - 1};
                if (genesis_height < modern_start ||
                    (genesis_height - modern_start) % pos.checkpoint_interval != 0) {
                    throw std::runtime_error(strprintf(
                        "-b3freshlineageheight=%d: genesis checkpoint %d must be a checkpoint height >= M=%d on the %d-block grid",
                        fresh_height, genesis_height, modern_start, pos.checkpoint_interval));
                }
                consensus.fresh_lineage = Consensus::FreshLineageParams{
                    .activation_height = fresh_height,
                    .max_epoch_extension = extension,
                    .staging_signer = true,
                };
                // B-37 per-epoch keys (finality dependency section 6.4):
                // fresh bindings start at R_key, above the legacy era, and
                // the genesis binding window [R_key, R_f - 1] that fixes
                // Set'_0 = Set'_1 must hold at least two blocks, so
                // R_key < R_f - 1 (regtest plan section 3.3).
                if (b3.fresh_key_height) {
                    const int key_height{*b3.fresh_key_height};
                    const int legacy_final{Consensus::LegacyFinalHeight(consensus).value_or(0)};
                    const int lowest{std::max(1, legacy_final + 1)};
                    const int highest{fresh_height - 2};
                    if (key_height < lowest || key_height > highest) {
                        throw std::runtime_error(strprintf(
                            "Invalid value for -b3freshkeyheight: %d must be in [%d, %d] (above the legacy final height %d and below R_f - 1 = %d)",
                            key_height, lowest, highest, legacy_final, genesis_height));
                    }
                    consensus.fresh_lineage->key_height = key_height;
                }
            }

            // H1 producer rotation (finality dependency section 5.1, FD-2;
            // owner ruling R8): REGTEST ONLY and only with -b3flowmeshtest;
            // no other network sets consensus.h1. R_h > M keeps every
            // SetInForceAt(M) Set_0 preview on the V1 rule, and R_escape is
            // bounded by the block assembler's round search.
            if (b3.h1_escape_rounds && !b3.h1_height) {
                throw std::runtime_error("-b3h1escaperounds requires -b3h1height");
            }
            if (b3.h1_height) {
                if (!b3.flowmesh_test) {
                    throw std::runtime_error("-b3h1height requires -b3flowmeshtest");
                }
                const int h1_height{*b3.h1_height};
                const int modern_start{*Consensus::ModernPosStartHeight(consensus)};
                if (h1_height <= modern_start) {
                    throw std::runtime_error(strprintf(
                        "Invalid value for -b3h1height: %d must be above the first modern-PoS height M=%d",
                        h1_height, modern_start));
                }
                const int64_t escape_rounds{b3.h1_escape_rounds.value_or(
                    Consensus::H1Params::DEFAULT_ESCAPE_ROUNDS)};
                if (escape_rounds < 1 ||
                    escape_rounds > B3ModernRegTestOptions::MAX_H1_ESCAPE_ROUNDS) {
                    throw std::runtime_error(strprintf(
                        "Invalid value for -b3h1escaperounds: %d must be in [1, %d]",
                        escape_rounds, B3ModernRegTestOptions::MAX_H1_ESCAPE_ROUNDS));
                }
                consensus.h1 = Consensus::H1Params{
                    .activation_height = h1_height,
                    .escape_rounds = escape_rounds,
                };
            }

            // H2 hardened checkpoints (finality dependency section 5.3):
            // REGTEST ONLY and only with -b3flowmeshtest. They join the
            // existing modern checkpoint table, so header admission and
            // ConnectBlock refuse a different block at a pinned height
            // (bad-modern-checkpoint) and startup checks the active chain.
            if (!b3.h2_checkpoints.empty()) {
                if (!b3.flowmesh_test) {
                    throw std::runtime_error("-b3h2checkpoint requires -b3flowmeshtest");
                }
                const int legacy_final{Consensus::LegacyFinalHeight(consensus).value_or(0)};
                for (const auto& [height, hash] : b3.h2_checkpoints) {
                    if (Consensus::GetB3Era(height, consensus) != Consensus::B3Era::MODERN) {
                        throw std::runtime_error(strprintf(
                            "Invalid -b3h2checkpoint height %d: must be above the legacy final height %d",
                            height, legacy_final));
                    }
                    if (!consensus.modern_checkpoints.emplace(height, hash).second) {
                        throw std::runtime_error(strprintf(
                            "Duplicate -b3h2checkpoint height %d", height));
                    }
                }
            }

            // Bridge V2 (node changes sections 3.1-3.4; regtest plan section
            // 3.3): REGTEST ONLY, from the pin file's v2 section, and the
            // only place any network sets bridge_v2. V2 rides on the V1
            // bridge tracker and on the fresh lineage, whose certificates
            // carry the V2 withdrawal root from V, so V >= A3 and V >= R_f
            // (node changes 3.4 assertion 4; also V > R_f - 1, the
            // verifier's genesis height). V >= A3 also makes the init.cpp
            // record guard OI-3's rule: V2 pins affect no block below A3,
            // and once a block at or above A3 is stored the file can no
            // longer change. The OI-3 code hashes stay unset (31337 only).
            // The same guard freezes an optional B-23 successor, whose rules
            // apply only from its migration height h_m > V, and the optional
            // deposit and exit forwarder pins.
            if (b3.bridge_pins && b3.bridge_pins->v2) {
                const B3RegTestBridgePins::V2Section& v2{*b3.bridge_pins->v2};
                if (!consensus.fresh_lineage) {
                    throw std::runtime_error("-b3bridgepins v2 requires -b3freshlineageheight");
                }
                // -b3bridgepins requires -b3flowmeshtest (checked above),
                // which always configures bUSD at A3.
                assert(consensus.busd_bridge && consensus.busd_bridge->activation_height);
                const Consensus::BridgeAssetParams& v1{*consensus.busd_bridge};
                const int bridge_height{*v1.activation_height};
                const int fresh_height{consensus.fresh_lineage->activation_height};
                const int burn_height{v2.burn_height.value_or(v2.activation_height)};
                if (v2.activation_height < bridge_height) {
                    throw std::runtime_error(strprintf(
                        "-b3bridgepins v2.activation_height (%d) must be at or above the bUSD activation height A3 (%d)",
                        v2.activation_height, bridge_height));
                }
                if (v2.activation_height < fresh_height) {
                    throw std::runtime_error(strprintf(
                        "-b3bridgepins v2.activation_height (%d) must be at or above -b3freshlineageheight (%d)",
                        v2.activation_height, fresh_height));
                }
                if (burn_height < v2.activation_height) {
                    throw std::runtime_error(strprintf(
                        "-b3bridgepins v2.burn_height (%d) must be at or above v2.activation_height (%d)",
                        burn_height, v2.activation_height));
                }
                // A V2 entry on a V1 vault would mint the same deposit
                // twice, once per nullifier namespace; a V2 vault or
                // verifier on any V1 contract, or a V2 token on the V1
                // vault or withdrawal contract, is a misconfiguration.
                std::vector<Consensus::BridgeEthAddress> v1_contracts{
                    v1.asset.vault_address, v1.asset.token_address};
                if (v1.decentralized_withdrawal) {
                    v1_contracts.push_back(v1.decentralized_withdrawal->ethereum_verifier_address);
                }
                if (v1.managed_withdrawal) {
                    v1_contracts.push_back(v1.managed_withdrawal->authority_address);
                }
                const auto is_v1_contract{[&](const Consensus::BridgeEthAddress& address) {
                    return std::ranges::find(v1_contracts, address) != v1_contracts.end();
                }};
                if (is_v1_contract(v2.vault) || is_v1_contract(v2.verifier) ||
                    (v2.token != v1.asset.token_address && is_v1_contract(v2.token))) {
                    throw std::runtime_error(
                        "-b3bridgepins v2 vault and verifier must differ from every V1 bridge contract, and the v2 token may only reuse the V1 token");
                }

                Consensus::BridgeV2Params bridge_v2;
                bridge_v2.activation_height = v2.activation_height;
                bridge_v2.burn_height = burn_height;
                // Owner ruling R10: off unless the file names its height
                // (>= V, checked by the parser and by Valid()).
                bridge_v2.sponsored_sighash_height = v2.sponsored_sighash_height;
                bridge_v2.light_client = v2.light_client;
                bridge_v2.verifier.address = v2.verifier;
                bridge_v2.verifier.min_bridge_validators = v2.min_bridge_validators;
                bridge_v2.verifier.max_bridge_validators = v2.max_bridge_validators;
                bridge_v2.verifier.min_bridge_total_weight = v2.min_bridge_total_weight;
                Consensus::BridgeV2VaultEntry& entry{bridge_v2.vault};
                entry.origin_chain_id = v2.origin_chain_id;
                entry.vault_address = v2.vault;
                entry.token_address = v2.token;
                entry.token_runtime_code_hash = v2.token_runtime_code_hash;
                entry.origin_deployment_block = v2.origin_deployment_block;
                entry.max_deposit_raw = v2.max_deposit_raw;
                entry.mint_caps = Consensus::BridgeMintCaps{
                    .max_per_block = v2.max_per_block.value_or(B3RegTestBridgePins::DEFAULT_V2_MAX_PER_BLOCK),
                    .max_per_epoch = v2.max_per_epoch.value_or(B3RegTestBridgePins::DEFAULT_V2_MAX_PER_EPOCH),
                    .epoch_length_blocks = static_cast<uint32_t>(b3.epoch_length),
                };
                // Burn gate thresholds (node changes section 8.6): regtest
                // profile R, never a pin-file key.
                bridge_v2.gate = Consensus::BridgeV2GateParams::RegtestProfileR();
                // The verifier's MAX_EPOCH_LAG, when the file names it, must
                // be the gate's set expiry (BridgeV2VerifierPins).
                bridge_v2.verifier.max_epoch_lag_seconds = v2.verifier_max_epoch_lag;
                if (v2.verifier_max_epoch_lag &&
                    *v2.verifier_max_epoch_lag != bridge_v2.gate.set_expiry_seconds) {
                    throw std::runtime_error(strprintf(
                        "-b3bridgepins v2.verifier_max_epoch_lag (%d) must equal the regtest burn gate's set expiry (%d)",
                        *v2.verifier_max_epoch_lag, bridge_v2.gate.set_expiry_seconds));
                }
                // B-23 successor v' (node changes section 7.6), pinned with v
                // before the first block >= A3 and applied only from h_m: v's
                // entry with v''s own vault address and deployment bound. Its
                // code hash stays unset like v's (OI-3, 31337 only), and it
                // must carry v's bUSD V2 AssetId recomputed under this
                // chain's domain (section 3.4 assertion 6, B-23 exception).
                if (v2.successor) {
                    const B3RegTestBridgePins::V2Section::SuccessorSection& pinned{*v2.successor};
                    if (is_v1_contract(pinned.vault)) {
                        throw std::runtime_error(
                            "-b3bridgepins v2.successor.vault must differ from every V1 bridge contract");
                    }
                    if (pinned.migration_height <= bridge_v2.activation_height ||
                        pinned.migration_height < bridge_v2.burn_height) {
                        throw std::runtime_error(strprintf(
                            "-b3bridgepins v2.successor.migration_height (%d) must be above v2.activation_height (%d) and at or above v2.burn_height (%d)",
                            pinned.migration_height, bridge_v2.activation_height, bridge_v2.burn_height));
                    }
                    Consensus::BridgeV2SuccessorEntry successor;
                    successor.entry = bridge_v2.vault;
                    successor.entry.vault_address = pinned.vault;
                    successor.entry.vault_runtime_code_hash.reset();
                    successor.entry.origin_deployment_block =
                        pinned.origin_deployment_block.value_or(v2.origin_deployment_block);
                    successor.predecessor = pinned.predecessor;
                    successor.asset_id = pinned.asset_id;
                    successor.migration_height = pinned.migration_height;
                    assert(consensus.legacy_final_hash);
                    const auto domain{modern::ModernChainDomain(
                        consensus.hashGenesisBlock, *consensus.legacy_final_hash)};
                    assert(domain.has_value());
                    if (pinned.asset_id != modern::BridgeAssetIdV2(*domain, bridge_v2.vault)) {
                        throw std::runtime_error(
                            "-b3bridgepins v2.successor.asset_id must equal the launch vault's bUSD V2 AssetId (B-23)");
                    }
                    bridge_v2.successor = std::move(successor);
                }
                // Route (b) and (d3) forwarder factories (node changes
                // section 3.1), pinned with v before the first block >= A3:
                // the DeployV2 deployer's CREATE addresses at nonces n+4 and
                // n+5 and B3Forwarder's init-code hash are known before the
                // fresh lineage starts. Neither may sit on a V1 contract;
                // Valid() keeps them off every V2 contract and apart.
                if ((v2.deposit_forwarder && is_v1_contract(v2.deposit_forwarder->factory)) ||
                    (v2.exit_forwarder && is_v1_contract(v2.exit_forwarder->factory))) {
                    throw std::runtime_error(
                        "-b3bridgepins v2 forwarder factories must differ from every V1 bridge contract");
                }
                bridge_v2.deposit_forwarder = v2.deposit_forwarder;
                bridge_v2.exit_forwarder = v2.exit_forwarder;
                if (!bridge_v2.Valid()) {
                    throw std::runtime_error(
                        "-b3bridgepins v2 does not form a complete bridge V2 configuration");
                }
                consensus.bridge_v2 = std::move(bridge_v2);
            }
        }

        vFixedSeeds.clear(); //!< Regtest mode doesn't have any fixed seeds.
        vSeeds.clear();
        vSeeds.emplace_back("dummySeed.invalid.");

        fDefaultConsistencyChecks = true;
        m_is_mockable_chain = true;

        m_assumeutxo_data = {
            {   // For use by unit tests
                .height = 110,
                .hash_serialized = AssumeutxoHash{uint256{"fd1ec1f3b8d4063995c7cf97556e2d45602ddacd4dd3cd912e066da2f3455685"}},
                .m_chain_tx_count = 111,
                .blockhash = uint256{"76197ca032a8164db4563574e4829518b613a6d95b112ceca064feb9269def1f"},
            },
            {
                // For use by fuzz target src/test/fuzz/utxo_snapshot.cpp
                .height = 200,
                .hash_serialized = AssumeutxoHash{uint256{"17dcc016d188d16068907cdeb38b75691a118d43053b8cd6a25969419381d13a"}},
                .m_chain_tx_count = 201,
                .blockhash = uint256{"385901ccbd69dff6bbd00065d01fb8a9e464dede7cfe0372443884f9b1dcf6b9"},
            },
            {
                // For use by test/functional/feature_assumeutxo.py and test/functional/tool_bitcoin_chainstate.py
                .height = 299,
                .hash_serialized = AssumeutxoHash{uint256{"d2b051ff5e8eef46520350776f4100dd710a63447a8e01d917e92e79751a63e2"}},
                .m_chain_tx_count = 334,
                .blockhash = uint256{"7cc695046fec709f8c9394b6f928f81e81fd3ac20977bb68760fa1faa7916ea2"},
            },
        };

        chainTxData = ChainTxData{
            .nTime = 0,
            .tx_count = 0,
            .dTxRate = 0.001, // Set a non-zero rate to make it testable
        };

        base58Prefixes[PUBKEY_ADDRESS] = std::vector<unsigned char>(1,111);
        base58Prefixes[SCRIPT_ADDRESS] = std::vector<unsigned char>(1,196);
        base58Prefixes[SECRET_KEY] =     std::vector<unsigned char>(1,239);
        base58Prefixes[EXT_PUBLIC_KEY] = {0x04, 0x35, 0x87, 0xCF};
        base58Prefixes[EXT_SECRET_KEY] = {0x04, 0x35, 0x83, 0x94};

        bech32_hrp = "bcrt";

        // Copied from Testnet4.
        m_headers_sync_params = HeadersSyncParams{
            .commitment_period = 275,
            .redownload_buffer_size = 7017, // 7017/275 = ~25.5 commitments
        };
    }
};

std::unique_ptr<const CChainParams> CChainParams::SigNet(const SigNetOptions& options)
{
    return std::make_unique<const SigNetParams>(options);
}

std::unique_ptr<const CChainParams> CChainParams::RegTest(const RegTestOptions& options)
{
    return std::make_unique<const CRegTestParams>(options);
}

std::unique_ptr<const CChainParams> CChainParams::Main()
{
    return std::make_unique<const CMainParams>();
}

std::unique_ptr<const CChainParams> CChainParams::TestNet()
{
    return std::make_unique<const CTestNetParams>();
}

std::unique_ptr<const CChainParams> CChainParams::TestNet4()
{
    return std::make_unique<const CTestNet4Params>();
}

std::vector<int> CChainParams::GetAvailableSnapshotHeights() const
{
    std::vector<int> heights;
    heights.reserve(m_assumeutxo_data.size());

    for (const auto& data : m_assumeutxo_data) {
        heights.emplace_back(data.height);
    }
    return heights;
}

std::optional<ChainType> GetNetworkForMagic(const MessageStartChars& message)
{
    const auto mainnet_msg = CChainParams::Main()->MessageStart();
    const auto testnet_msg = CChainParams::TestNet()->MessageStart();
    const auto testnet4_msg = CChainParams::TestNet4()->MessageStart();
    const auto regtest_msg = CChainParams::RegTest({})->MessageStart();
    const auto signet_msg = CChainParams::SigNet({})->MessageStart();

    if (std::ranges::equal(message, mainnet_msg)) {
        return ChainType::MAIN;
    } else if (std::ranges::equal(message, testnet_msg)) {
        return ChainType::TESTNET;
    } else if (std::ranges::equal(message, testnet4_msg)) {
        return ChainType::TESTNET4;
    } else if (std::ranges::equal(message, regtest_msg)) {
        return ChainType::REGTEST;
    } else if (std::ranges::equal(message, signet_msg)) {
        return ChainType::SIGNET;
    }
    return std::nullopt;
}
