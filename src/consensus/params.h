// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#ifndef BITCOIN_CONSENSUS_PARAMS_H
#define BITCOIN_CONSENSUS_PARAMS_H

#include <consensus/bridge_params.h>
#include <consensus/finality_signer_recovery.h>
#include <consensus/modern_pos_params.h>
#include <consensus/fn_params.h>
#include <script/verify_flags.h>
#include <uint256.h>

#include <array>
#include <chrono>
#include <limits>
#include <map>
#include <optional>
#include <vector>

namespace modern { class PosValidator; }

namespace Consensus {

/**
 * A buried deployment is one where the height of the activation has been hardcoded into
 * the client implementation long after the consensus change has activated. See BIP 90.
 */
enum BuriedDeployment : int16_t {
    // buried deployments get negative values to avoid overlap with DeploymentPos
    DEPLOYMENT_HEIGHTINCB = std::numeric_limits<int16_t>::min(),
    DEPLOYMENT_CLTV,
    DEPLOYMENT_DERSIG,
    DEPLOYMENT_CSV,
    DEPLOYMENT_SEGWIT,
};
constexpr bool ValidDeployment(BuriedDeployment dep) { return dep <= DEPLOYMENT_SEGWIT; }

enum DeploymentPos : uint16_t {
    DEPLOYMENT_TESTDUMMY,
    DEPLOYMENT_TAPROOT, // Deployment of Schnorr/Taproot (BIPs 340-342)
    // NOTE: Also add new deployments to VersionBitsDeploymentInfo in deploymentinfo.cpp
    MAX_VERSION_BITS_DEPLOYMENTS
};
constexpr bool ValidDeployment(DeploymentPos dep) { return dep < MAX_VERSION_BITS_DEPLOYMENTS; }

/**
 * Struct for each individual consensus rule change using BIP9.
 */
struct BIP9Deployment {
    /** Bit position to select the particular bit in nVersion. */
    int bit{28};
    /** Start MedianTime for version bits miner confirmation. Can be a date in the past */
    int64_t nStartTime{NEVER_ACTIVE};
    /** Timeout/expiry MedianTime for the deployment attempt. */
    int64_t nTimeout{NEVER_ACTIVE};
    /** If lock in occurs, delay activation until at least this block
     *  height.  Note that activation will only occur on a retarget
     *  boundary.
     */
    int min_activation_height{0};
    /** Period of blocks to check signalling in (usually retarget period, ie params.DifficultyAdjustmentInterval()) */
    uint32_t period{2016};
    /**
     * Minimum blocks including miner confirmation of the total of 2016 blocks in a retargeting period,
     * which is also used for BIP9 deployments.
     * Examples: 1916 for 95%, 1512 for testchains.
     */
    uint32_t threshold{1916};

    /** Constant for nTimeout very far in the future. */
    static constexpr int64_t NO_TIMEOUT = std::numeric_limits<int64_t>::max();

    /** Special value for nStartTime indicating that the deployment is always active.
     *  This is useful for testing, as it means tests don't need to deal with the activation
     *  process (which takes at least 3 BIP9 intervals). Only tests that specifically test the
     *  behaviour during activation cannot use this. */
    static constexpr int64_t ALWAYS_ACTIVE = -1;

    /** Special value for nStartTime indicating that the deployment is never active.
     *  This is useful for integrating the code changes for a new feature
     *  prior to deploying it on some or all networks. */
    static constexpr int64_t NEVER_ACTIVE = -2;
};

/**
 * The fresh finality lineage (bridge V2, B-8; finality-dependency doc
 * section 6): a re-bootstrap of BLS finality at height R_f whose genesis
 * committee comes from Snapshot(R_f - 1) and whose certificates sign the
 * B3/FINALITY/V2 digest under their own lineage id, journal namespace and
 * tracker state. The V1 lineage is unaffected by it.
 *
 * Unset on every shipped network: mainnet and test networks have no
 * activation height until a reviewed hard fork pins one, and mainnet digest
 * V2 only ever comes from V2 P3 (B-7). Regtest sets it solely through the
 * -b3freshlineageheight startup knob.
 */
struct FreshLineageParams {
    //! R_f: first height whose blocks may carry fresh-lineage certificates.
    //! GenesisHeight() = R_f - 1 is a V1-grid checkpoint and history leaf 0
    //! (the contracts' GENESIS_HEIGHT).
    int activation_height{0};
    //! FD-7: the fresh lineage's own maximum epoch extension (blocks); the
    //! V1 lineage keeps ModernPosParams::max_epoch_extension.
    int max_epoch_extension{0};
    //! B-7 staging signer: the V1 single-vote signer additionally signs
    //! digest V2 for this lineage. Regtest only; never true on mainnet.
    bool staging_signer{false};
    //! R_key (B-37; finality dependency section 6.4): from this height the
    //! fresh lineage's committees sit only on independent per-epoch BLS keys
    //! bound under their own binding kind, never on V1 FINALITY_KEY
    //! bindings. Unset means the staging lineage keeps signing with the V1
    //! keys (the pre-B-37 behaviour). When set, 1 <= R_key <= R_f - 2 and
    //! R_key lies above the legacy final height. Regtest's
    //! -b3freshkeyheight is the only setter.
    std::optional<int> key_height;

    constexpr int GenesisHeight() const { return activation_height - 1; }
    //! True when the lineage uses B-37 per-epoch keys.
    bool FreshKeysEnabled() const { return key_height.has_value(); }
};

/**
 * H1 producer rotation (bridge V2 finality dependency section 5.1, FD-2;
 * owner ruling R8). From R_h the block-producer set no longer follows V1
 * certificate handovers: it rotates every E = ModernPosParams::
 * finality_epoch_blocks blocks on a fixed schedule from R_h, using V1's
 * Snapshot rule, binding requirement and minimum-set carry-over, with no
 * certificate needed. A block whose consensus-checked round is at least
 * R_escape takes its weights from Snapshot(parent) and restarts the
 * schedule at its height (the 24 h escape). The V1 finality lineage,
 * certificates and checkpoint authority are unchanged.
 *
 * Unset on every shipped network: mainnet and test networks have no R_h
 * until a reviewed release pins one after the owner's ruling. Regtest sets
 * it solely through the -b3h1height and -b3h1escaperounds startup knobs.
 */
struct H1Params {
    //! R_escape on mainnet's 30 s rounds: 24 hours (FD-2).
    static constexpr int64_t DEFAULT_ESCAPE_ROUNDS{2'880};
    //! R_h: first height whose producer set comes from the H1 schedule.
    //! Always above the first modern-PoS height M.
    int activation_height{0};
    //! R_escape: the smallest consensus-checked round of an escape block.
    int64_t escape_rounds{DEFAULT_ESCAPE_ROUNDS};
};

/**
 * Parameters that influence chain consensus.
 */
struct Params {
    uint256 hashGenesisBlock;
    int nSubsidyHalvingInterval;
    /**
     * Enables historical B3Coin consensus before the configured hard fork.
     * This is a network property, not a run-time option: nodes must agree on
     * legacy transaction serialization, scrypt PoW, and hybrid PoW/PoS rules.
     */
    bool legacy_b3coin{false};
    /** Last height at which historical B3Coin proof-of-work is allowed. */
    int legacy_last_pow_block{500};
    /**
     * First block height governed by post-fork consensus. When unset, the
     * hard fork is disabled and all heights remain in the legacy era.
     *
     * This must be pinned together with the activation block hash before a
     * production release enables post-fork validation.
     */
    std::optional<int> hard_fork_height;
    /**
     * LEGACY_FINAL_HASH (X): the exact hash required of the final legacy
     * block at LEGACY_FINAL_HEIGHT (hard_fork_height - 1). When set together
     * with hard_fork_height, the block at H must hash to X, the block at
     * H + 1 must reference X, and no disconnect or reorganization may cross
     * H. Unset until a boundary is explicitly finalized.
     */
    std::optional<uint256> legacy_final_hash;
    /**
     * TRANSITION_LENGTH: the number of temporary-PoW corridor blocks between
     * the final legacy block H and the first modern-PoS block. Heights
     * H+1 .. H+transition_pow_length are the corridor: modern-format blocks
     * whose production consensus is the historical B3 scrypt PoW (used only
     * as the eligibility hash against nBits; block identity stays in the
     * modern hash domain). Height H+transition_pow_length+1 is the first
     * modern-PoS block. 0 disables the corridor (modern PoS directly after
     * H). The locked mainnet design length is 1000; it is inert until a
     * mainnet H/X boundary is finalized.
     */
    int transition_pow_length{0};
    /**
     * Corridor PACING (owner ruling 2026-08-23): a corridor block's timestamp
     * must be at least this many seconds after its parent's, and at most
     * `transition_pow_max_future` seconds ahead of the validating node's
     * clock. Together they bound the corridor's wall-clock duration from
     * below (>= length * spacing - max_future) regardless of hashpower, so a
     * large miner cannot compress the window operators need to create and
     * mature STAKE outputs. Consensus rules for every corridor.
     */
    int64_t transition_pow_min_spacing{60};
    int64_t transition_pow_max_future{120};
    /**
     * The compact-bits target every temporary-PoW corridor block must carry
     * (constant corridor difficulty). The block's scrypt eligibility hash
     * must not exceed this target. Unset means the corridor difficulty
     * is unconfigured and corridor blocks FAIL CLOSED. Mainnet pins
     * 0x1f008000; regtest fixtures may set a trivially easy value as test
     * scaffolding.
     */
    std::optional<uint32_t> transition_pow_bits;
    /**
     * The subsidy a temporary-PoW corridor coinbase may claim on top of
     * fees. RATIFIED (owner ruling 2026-08-21): 0 -- fees only -- on
     * mainnet; corridor miners' incentive is bootstrapping their own
     * validator position, not issuance. Unset FAILS CLOSED (corridor
     * blocks are refused), so the reward can never ship as an accidental
     * default: every network states its value explicitly.
     */
    std::optional<int64_t> transition_pow_reward;
    /**
     * MIN_STAKE_AMOUNT: the smallest principal a v1 STAKE output may carry.
     * Unset means the stake economics are unresolved and stake creation
     * FAILS CLOSED. RATIFIED for mainnet (owner ruling 2026-08-21): 333
     * modern B3 = 333e9 base units, stated in chainparams and pinned by
     * modern_pos_tests; regtest fixtures set a small scaffolding value.
     */
    std::optional<int64_t> min_stake_amount;
    /**
     * Modern PoS V1 parameter block (consensus/modern_pos_params.h). Unset
     * means modern-PoS rules are unconfigured and every modern-PoS block
     * FAILS CLOSED (`no-modern-pos-rules`). Mainnet's sealed transition
     * release assigns every value explicitly; other shipped networks leave
     * the block unset.
     */
    std::optional<ModernPosParams> modern_pos;
    /**
     * One-time finality signer journal recovery pins
     * (consensus/finality_signer_recovery.h). Validator signing behaviour
     * only: each lets a journal that holds exactly the pinned orphaned vote,
     * and nothing newer, move its ancestry lock to a recovery anchor which
     * the network separately enforces as a hardened modern block checkpoint.
     * Empty everywhere except a network that has pinned exact incidents and
     * their agreed anchors.
     */
    std::vector<FinalitySignerRecovery> finality_signer_recoveries;
    /**
     * Historical FN Genesis manifest measured from the sealed legacy chain.
     * When populated, every row and the matching commitment are pinned by the
     * transition release. The mandatory FN Genesis event is the first
     * corridor block (hard_fork_height, H+1); there is no claim transaction
     * and no proof carried by an individual holder.
     *
     * The three fields are one fail-closed configuration: an empty manifest,
     * a missing root, or a root that does not commit to these exact rows makes
     * FN Genesis unavailable. Mainnet embeds the canonical artifact produced
     * by the final through-H scan and verifies its published size, SHA256,
     * chain domain, height, version, count and root at startup.
     */
    uint16_t fn_genesis_manifest_version{1};
    std::optional<uint256> fn_genesis_rights_root;
    std::vector<FnGenesisRight> fn_genesis_manifest;
    /**
     * Make the one-time historical FN Genesis event mandatory at H+1. This is
     * an independent belt-and-suspenders guard: mainnet cannot enter the
     * corridor without the complete historical allocation. Synthetic B3 test
     * chains may leave it false unless they explicitly exercise FN Genesis.
     */
    bool fn_genesis_required{false};
    /**
     * First height at which post-genesis PoD transactions may create the
     * remaining FN supply. Kept separate from FN Genesis and transfers:
     * historical FN outputs exist at H+1 and ordinary coinbase maturity is
     * their only delay. Unset means modern FN creation fails closed.
     */
    std::optional<int> fn_pod_activation_height;
    /**
     * First height at which simple-v1 colored-asset issuance, transfer and
     * burn rules are active. Unset means they fail closed; mainnet pins this
     * as A2 after its ratified post-M soak interval.
     */
    std::optional<int> asset_activation_height;
    /**
     * First height of full FlowMesh trading/vault/checkpoint rules (A3).
     * FN-v2 seat pre-binding opens at A2 only when this pin completes a valid
     * schedule with at least FLOWMESH_ANCHOR_DEPTH blocks between A2 and A3.
     * Unset or an insufficient runway makes both seat binding and FlowMesh
     * service fail closed.
     */
    std::optional<int> flowmesh_activation_height;
    //! Enable the separate, deposit-only FlowMesh V2 vault on B3 regtest at A2.
    bool fm2_regtest_vault{false};
    //! Local regtest configuration commits to the one V2 domain and seat set.
    std::optional<uint256> fm2_regtest_checkpoint_authority;
    //! Opt-in local restart state, qualified by the supported regtest configuration.
    std::optional<uint256> fm2_durable_undo_config;
    /**
     * First height at which bridge-backed asset burns may create Ethereum
     * withdrawal leaves. This is deliberately independent from the inbound
     * bridge activation in BridgeAssetParams: a release may enable verified
     * deposits while irreversible B3 burns remain fail-closed. Unset means
     * every managed or decentralized withdrawal record is invalid.
     */
    std::optional<int> bridge_withdrawal_activation_height;
    /**
     * The first bridge-backed asset is bUSD backed 1:1 by Ethereum-mainnet
     * USDT in an exact release-pinned vault. Mainnet may carry its immutable
     * origin identity before activation, but BridgeMintParamsReady remains
     * false until the checkpoint, fork/lag rules, caps, adapter/version,
     * recipient codec, activation height, and withdrawal-security pins have
     * all been explicitly populated. No partial configuration authorizes a
     * mint. Completing those pins does not activate burns: the separate
     * bridge_withdrawal_activation_height must also be ratified and pinned.
     */
    std::optional<BridgeAssetParams> busd_bridge;
    /**
     * Fresh finality lineage (FreshLineageParams above). Unset means no
     * fresh lineage exists and every fresh-lineage rule stays inactive;
     * only regtest's -b3freshlineageheight knob sets it.
     */
    std::optional<FreshLineageParams> fresh_lineage;
    //! True from R_f on a chain that configures the fresh lineage.
    bool FreshLineageRulesActive(int height) const
    {
        return fresh_lineage && height >= fresh_lineage->activation_height;
    }
    //! True from R_key on a chain whose fresh lineage uses B-37 per-epoch
    //! keys: the fresh binding kind is valid and counts from here. False at
    //! every height on every shipped network.
    bool FreshKeyRulesActive(int height) const
    {
        return fresh_lineage && fresh_lineage->key_height &&
               height >= *fresh_lineage->key_height;
    }
    /**
     * H1 producer rotation (H1Params above). Unset means producers follow
     * the V1 finality set at every height; only regtest's -b3h1height knob
     * sets it.
     */
    std::optional<H1Params> h1;
    //! True from R_h on a chain that configures H1. False at every height
    //! on every shipped network.
    bool H1RulesActive(int height) const
    {
        return h1 && height >= h1->activation_height;
    }
    //! True when a block at `height` with consensus-checked round `round`
    //! is an H1 escape block (round >= R_escape from R_h). A missing round
    //! is never an escape.
    bool H1EscapeRound(int height, std::optional<int64_t> round) const
    {
        return H1RulesActive(height) && round && *round >= h1->escape_rounds;
    }
    /**
     * Bridge V2 regime (BridgeV2Params in consensus/bridge_params.h). Unset
     * on every shipped network, which keeps every V2 rule inactive; only the
     * regtest pin file's v2 section sets it until a reviewed release pins
     * every value. A set envelope must be complete: the node refuses to
     * start otherwise (BridgeV2ConfigurationValid, checked in init.cpp on
     * every network), so the Valid() test below is defensive only and never
     * lets the V1 rules continue silently past V on a running node.
     */
    std::optional<BridgeV2Params> bridge_v2;
    //! True from V on a chain whose bridge V2 envelope is complete.
    bool BridgeV2RulesActive(int height) const
    {
        return bridge_v2 && bridge_v2->Valid() &&
               height >= bridge_v2->activation_height;
    }
    //! Node changes section 3.4 startup assertion: unset, or complete.
    bool BridgeV2ConfigurationValid() const
    {
        return !bridge_v2 || bridge_v2->Valid();
    }
    //! True from W2 (>= V): V2 burns may append leaf V2.
    bool BridgeV2BurnRulesActive(int height) const
    {
        return BridgeV2RulesActive(height) && height >= bridge_v2->burn_height;
    }
    //! True from h_m on a chain whose complete envelope pins a B-23
    //! successor: the launch entry is retired and the successor takes
    //! deposits and burns (node changes section 7.6). Never true on a
    //! network that leaves bridge_v2 unset.
    bool BridgeV2MigrationActive(int height) const
    {
        return BridgeV2RulesActive(height) && bridge_v2->successor &&
               height >= bridge_v2->successor->migration_height;
    }
    //! Owner ruling R10 (OI-8): true from the sponsored sighash pin (>= V)
    //! on a chain whose complete envelope sets it; a bridge V2 kind 6 burn
    //! is then script-checked under SCRIPT_VERIFY_BRIDGE_SIGHASH_ALL_OUTPUTS
    //! (node::BridgeV2SponsoredSighashAllowed). Never true on a network that
    //! leaves bridge_v2 or the pin unset.
    bool BridgeV2SponsoredSighashActive(int height) const
    {
        return BridgeV2RulesActive(height) &&
               bridge_v2->sponsored_sighash_height &&
               height >= *bridge_v2->sponsored_sighash_height;
    }
    /**
     * TEST-ONLY override of the historical FN disintegration collateral
     * (Proof of Disintegration). Unset everywhere except regtest fixtures:
     * the mainnet historical collateral schedule (25M/20M/15M B3 by height)
     * is consensus history and must never change.
     */
    std::optional<int64_t> legacy_fn_collateral_test_override;
    /**
     * Historical hardened checkpoints of the live legacy chain (height -> exact
     * block hash), ported verbatim from the historical client. A legacy block
     * accepted at a pinned height must hash to the pinned value. Empty on chains
     * with no legacy history. Applies to live legacy validation only, never to
     * post-X trusted replay (which verifies its own configured checkpoints).
     */
    std::map<int, uint256> legacy_checkpoints;
    /**
     * Hardened checkpoints for the post-legacy B3 chain (height -> exact
     * modern block identity). These are enforced independently of the
     * historical legacy checkpoint table, including while rebuilding the
     * chainstate from an existing block index. Heights in the legacy era are
     * deliberately ignored.
     */
    std::map<int, uint256> modern_checkpoints;
    /**
     * Rolling maximum reorg depth for the live legacy chain (the historical
     * client's nCheckpointSpan). A legacy block whose height is at least this
     * far below the active tip is refused (without peer penalty). Zero disables
     * the rule. Live legacy validation only; never applied during trusted
     * replay of the settled pre-X prefix or in the modern era.
     */
    int legacy_checkpoint_span{0};
    /**
     * The historical client's one-off superblock (chainparams nSuperBlockHeight
     * and vSuperBlockPubKey). At exactly this height the general coinstake
     * reward cap is replaced by a structured rule: the last coinstake output
     * must pay at most legacy::LEGACY_SUPERBLOCK_PAYMENT to the P2PKH script of
     * this public key. Unset on chains without one. Live legacy validation
     * only; trusted replay does not adjudicate rewards.
     */
    std::optional<int> legacy_superblock_height;
    std::vector<unsigned char> legacy_superblock_pubkey;
    /**
     * Test-only injection points, never set by real chainparams. They replace
     * former process-global mutable statics so a test override lives on the
     * chain instance (a test constructs its own Params), never in the
     * production binary's global state, and cannot be flipped by anything but
     * code holding a mutable Params -- which production never does after init.
     *
     * - test_only_modern_pos_validator: an installed modern proof-of-stake
     *   adapter used only by synthetic fixtures. It remains null in
     *   production, where a configured `modern_pos` block selects the real
     *   validator; an absent production block still fails closed.
     * - test_only_asset_policies_active: test-fixture override for simple-v1
     *   asset rules and DEX_VAULT policy. Production simple-v1 assets, seat
     *   binding and vault preparation use the real A2 gate; full FlowMesh
     *   trading/service uses A3. FN-v2 pre-binding requires the complete
     *   schedule.
     *
     * (The former metadata-cell / MPA test switches are gone: those rules
     * activate through the real F = M predicate,
     * Consensus::ModernObjectRulesActive -- H + X + the Modern-PoS rule set.)
     */
    const modern::PosValidator* test_only_modern_pos_validator{nullptr};
    bool test_only_asset_policies_active{false};

    /**
     * Hashes of blocks that
     * - are known to be consensus valid, and
     * - buried in the chain, and
     * - fail if the default script verify flags are applied.
     */
    std::map<uint256, script_verify_flags> script_flag_exceptions;
    /** Block height and hash at which BIP34 becomes active */
    int BIP34Height;
    uint256 BIP34Hash;
    /** Block height at which BIP65 becomes active */
    int BIP65Height;
    /** Block height at which BIP66 becomes active */
    int BIP66Height;
    /** Block height at which CSV (BIP68, BIP112 and BIP113) becomes active */
    int CSVHeight;
    /** Block height at which Segwit (BIP141, BIP143 and BIP147) becomes active.
     * Note that segwit v0 script rules are enforced on all blocks except the
     * BIP 16 exception blocks. */
    int SegwitHeight;
    /** Don't warn about unknown BIP 9 activations below this height.
     * This prevents us from warning about the CSV and segwit activations. */
    int MinBIP9WarningHeight;
    std::array<BIP9Deployment,MAX_VERSION_BITS_DEPLOYMENTS> vDeployments;
    /** Proof of work parameters */
    uint256 powLimit;
    bool fPowAllowMinDifficultyBlocks;
    /**
      * Enforce BIP94 timewarp attack mitigation. On testnet4 this also enforces
      * the block storm mitigation.
      */
    bool enforce_BIP94;
    bool fPowNoRetargeting;
    int64_t nPowTargetSpacing;
    int64_t nPowTargetTimespan;
    std::chrono::seconds PowTargetSpacing() const
    {
        return std::chrono::seconds{nPowTargetSpacing};
    }
    int64_t DifficultyAdjustmentInterval() const { return nPowTargetTimespan / nPowTargetSpacing; }
    /** The best chain should have at least this much work */
    uint256 nMinimumChainWork;
    /** By default assume that the signatures in ancestors of this block are valid */
    uint256 defaultAssumeValid;

    /**
     * If true, witness commitments contain a payload equal to a Bitcoin Script solution
     * to the signet challenge. See BIP325.
     */
    bool signet_blocks{false};
    std::vector<uint8_t> signet_challenge;

    int DeploymentHeight(BuriedDeployment dep) const
    {
        switch (dep) {
        case DEPLOYMENT_HEIGHTINCB:
            return BIP34Height;
        case DEPLOYMENT_CLTV:
            return BIP65Height;
        case DEPLOYMENT_DERSIG:
            return BIP66Height;
        case DEPLOYMENT_CSV:
            return CSVHeight;
        case DEPLOYMENT_SEGWIT:
            return SegwitHeight;
        } // no default case, so the compiler can warn about missing cases
        return std::numeric_limits<int>::max();
    }
};

} // namespace Consensus

#endif // BITCOIN_CONSENSUS_PARAMS_H
