# Clean-core FlowMesh foundations — C1

New C++ implementation beside V1, not a wrapper around the old runtime.
This first milestone is **infrastructure only**, disabled by default and not
linked into the node, wallet or Qt. It does not execute trades.

- `BoundedMailbox`: opaque FIFO, count and accounted-payload limits, rejection
  preserves input, close refuses new work while retaining queued originals.
- `ReadSlot`: deeply owned one-head opaque snapshots and move-only bounded
  reader leases; readers do not acquire publisher, chain or market locks.
- Actual Bitcoin `Mutex`/`LOCK` and compiler-enforced lock annotations.

Neither component authenticates an action, certifies a result, grants spending
authority or acknowledges disk durability. Read publication is memory visibility
only. Accounted payload length is not a total-heap/DoS bound; caller allocations,
capacity, concurrency and CPU budgets remain integration requirements.

See the [replacement roadmap](../../doc/design/b3-flowmesh-clean-core-20261016.md),
[versioned test profile](TEST_PROFILE.json) and [C1 results](C1_RESULTS.md).

## Reproduce

Use a clean committed checkout, not the unrelated dirty native spot prototype.
Qualified source: `1f05fc748c1c74ad7afff4e63ab21dc81bfb8c88`.
No node, wallet, network, keys or existing datadir are used.

```sh
cmake -S . -B build-flowmesh2-c1 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DBUILD_FLOWMESH2_FOUNDATION_TESTS=ON \
  -DBUILD_TESTS=ON -DBUILD_GUI=OFF -DBUILD_DAEMON=OFF -DBUILD_CLI=OFF \
  -DBUILD_TX=OFF -DBUILD_UTIL=OFF -DBUILD_WALLET_TOOL=OFF \
  -DENABLE_WALLET=OFF -DENABLE_IPC=OFF -DWITH_CCACHE=OFF
cmake --build build-flowmesh2-c1 --target test_flowmesh2_foundations --parallel 4
ctest --test-dir build-flowmesh2-c1 -R '^flowmesh2_foundations$' --no-tests=error --verbose
```

Expected: one CTest executable, **19 internal cases** (12 mailbox + 7 read-slot),
no skips. The executable rejects a changed case count and runs checks even under
`NDEBUG`. Each CTest execution has a 60-second deadline. Compilation uses
`-Wthread-safety -Werror=thread-safety` on supported Clang compilers.

This run qualifies neither full V1 nor full V2. The 200 ms target must later
include original preflight, actual crypto/agreement, durable execution and
durable client verification on isolated regtest. Test runtime is not trading
latency.

## Rebirth outline (branch `rebirth`)

The C1 text above is unchanged and C1 stays frozen. On branch `rebirth` the
whole new core is being laid out as a walking skeleton (slices R1 to R14) that
Codex then completes:

- [ARCHITECTURE.md](ARCHITECTURE.md): module layout, data flow, lock and
  determinism rules, durability barriers, authority versioning, what is real
  versus stubbed, how to build and test, and the walking-skeleton acceptance.
- [TODO.md](TODO.md): the task ledger. Every `// TODO(rebirth:<ID>)` tag in the
  source names a row there, with its status, acceptance test, evidence path and
  the provisional decisions D1 to D9.

Landed so far: **R1**, the `BUILD_FLOWMESH2` gate (default OFF; it requires
`BUILD_TESTS` and `BUILD_FLOWMESH2_FOUNDATION_TESTS`), the `[[nodiscard]]`
`Result`/`Error` model and code registries in `core/`, the Boost.Test binary
`test_flowmesh2` with its case inventory `test/INVENTORY.txt`, and the lint
scripts `contrib/flowmesh2/check_inventory.py` and `check_todo.py`; and
**R2**, the seven guards `contrib/flowmesh2/check_guards.py` with their
fixture self-test, the compile-fail controls in `test/compile_fail/`, the
evidence bundle tool `contrib/flowmesh2/evidence.py`, the sanitizer canaries
(`-DFLOWMESH2_SANITIZER_CANARIES=ON`, default OFF) and the owner-protected CI
workflow `.github/workflows/flowmesh2.yml`, which the outline never runs;
and **R3**, the deterministic core primitives in `core/` (checked amounts, id
types, the `B3/FM2/` tag registry, the exact bounded codec, the provisional
regtest profile with `PROFILE_DEX1_REGTEST.json`, authority types, size-bound
tagged Merkle trees, market descriptors and the slot header); and **R4**, the
signed `ActionV2` with BIP340 verification and `VerifiedAction`, the slot
body, certified outcomes, chain facts (deposits real, five later kinds
stubbed), slot certificates, PoP-checked seat sets, the commitment v0
account leaf and the shared nonce-window and fee spec functions (test keys
in `test/util/keys.h`; the test binary links `bitcoin_common` for `CKey`
only); and **R5**, the first application library `fm2_core` with the shared
spot ledger in `ledger/` (one balance per account and asset across all
markets, nonce windows, fee withholding, atomic operations and a
conservation invariant that holds after every operation; at run time the
engine checks it once per slot, the property tests after each operation)
and state commitment v0 with
account proofs, plus the commitment value types and protocol accounts in
`core/state_root`; and **R6**, the matching engine's first half in
`engine/`: the provisional order book (price-time FIFO, exact
reservations, never crossed), the A2 sweep of same-slot takers (pro-rata
per level by largest remainder, pairing by canonical rank against FIFO
makers, execution at the maker price, the seller fee on each order's
cumulative quote, per-order and per-slot fill caps) that settles through
the ledger, residual-cross detection, and a naive reference matcher in
`test/` that 1,000 seeded batches are compared against; and **R7**, the
slot engine in `engine/engine`: the canonical order of a slot's originals
(seeded by the parent header, each account's actions in nonce order), the
slot validity predicate whose only product is a `ValidatedSlot`, the
engine state with its commitment (now including every resting order's
leaf) and slot-boundary invariants, and `Engine::ApplySlot`, which runs
deposits, transfers, cancels, post-only orders, one joint A2 sweep per
market, resting, fees and a conservation check, and certifies one outcome
per fact and action; and **R8**, durable storage in `storage/`: framed,
CRC-checked and hash-chained journal records, a memory journal with a
fault plan, a file journal on a pre-zeroed segment with strict commits
(`fdatasync`, or `F_FULLFSYNC` on macOS, every error sticky and fatal),
durability tokens that only `Journal::Confirm` mints after a barrier, the
signer log (accepted proposals, intents and signed votes with the
equivocation rule), the seat signer whose `Sign` takes only a
`DurableIntent`, the commit log (decisions with their bodies, and
applications) and `agreement/outbound.h`; group commit, snapshots,
folded signing and the PBFT view-state records are typed stubs (segment
rollover, `ReadAll` and reopen with recovery landed with M4-STO-06 and
M4-STO-01); and **R9**, the state owner in `state/`: the core
state and its genesis, owned committed heads, slot candidates that only
the engine can produce (with the originals in canonical order, so a
permuted proposal gives the same header), the single-writer `StateOwner`
whose `Preview` and `Reexecute` run without its lock and whose `Apply`
installs a candidate only under a `DurableDecision` of its commit journal
and the current authority, and `ReplayDecisions`, which rebuilds every
header and the final state from the commit journal; restoring a head,
pipelined previews and the snapshot and view-state records are typed
stubs; and **R10**, the chain adapter seam in `chain/` (`Poll` answers
facts, BUSY, NEED_DATA or AUTHORITY_CHANGED with a rewind cursor, and every
batch must pass `CheckBatch`), the capped agreement messages and the
`Agreement` and `SafetyRules` interfaces in `agreement/`, and the new
REGTEST-only `fm2_dev` library with a scripted fake chain and the k = 1
dev certifier, which writes `ACCEPTED_PROPOSAL`, `INTENT`, `SIGNED_VOTE`
and `DECISION` in barrier order with both authority checks; inclusion lists, the restart fence and
the trusted-facts b3d adapter are typed stubs (PBFT over k seats, the
leader schedule and the evidence store landed with M4-AGR-01/02/03/07; the
finalized b3d adapter landed with M7-ADP-01, stage 3); and **R11**, certified reads in
`read/`: an immutable `SlotView` per committed slot (header, certificate,
outcomes, v0 account leaves with their tree levels, action and order-fill
indexes), and the `ReadService`, which publishes only after B-APPLIED
(`Publish` takes the slot's `DurableApplied` token) a header-and-certificate
envelope into the C1 `ReadSlot` and answers `Account`, `Action` (INCLUDED,
EXPIRED only with a proof, or UNKNOWN) and `OrderFills` from one lease per
reply with the label `CERTIFIED`; and b3verify in the new library
`fm2_verify`, which links no application code and checks certificates,
outcomes, leaves, fills, balance transitions and EXPIRED proofs with the
engine's own spec functions; liability paths, checkpoints and anchor proofs
are typed stubs; and **R12**, admission in `admission/`: A0..A10 against
one head snapshot (the account, nonce window, expiry and budget are
checked before the BIP340 signature, and an exact resend of a pending or
retained included action is `DUPLICATE` with no signature check), with
per-code counters and a sticky fence, and the bounded `ActionPool`
(`IN_PROPOSAL` without removal, terminal `NONCE_USED`, `NONCE_TOO_LOW` and
`EXPIRED`, a taken slot that always passes the validity predicate); credit
budgets and batch verification are typed stubs, and `fm2_dev` adds the
REGTEST unlimited dev budget; and **R13**, the service lanes in `net/`
(four C1 mailboxes in strict priority CRITICAL > PROPOSAL > ACTION > BULK,
with a reserved tenth of every lane for cancel, status and health, and
BUSY that always means "not queued"), the client API contract and the
in-process API (exactly one reply per request, admission through the
lane, and `GetAction` from one read lease that answers EXPIRED only with
a proof), and the seat mesh interface whose only vote path takes a
durable vote; HTTPS + SSE, streams, the real meshes, sentry
fan-out and the `bridge/`, `futures/` and `governance/` boundaries are
typed stubs (the short-ID codec landed with M4-NET-02); and **R14**, the deterministic simulator in `sim/` (library
`fm2_simlib`, CLI `fm2-sim`): a fake clock and a scheduler seeded from
the run's seed, a fault plan (withhold an action, fail the commit barrier
after a slot's DECISION, bump the authority between Preview and Propose),
a trace recorder over the journals, the seat signer and the chain
authority, a simulated node built from the real components and a client
that signs each action once and verifies everything with b3verify, and
the walking skeleton of ARCHITECTURE.md §14 with all its checks for every
seed; since M4-SIM-01/02 (§14.7) a four-seat PBFT cluster over the
in-process mesh under drop, delay, skew, partition and crash faults
(`pbft_cluster`, checks Q1..Q6); Twins are a typed stub. Every outline slice has landed; Codex's first task
is the audit M0-AUD-01. Nothing is linked into the node, wallet or Qt.

```sh
# From the repository root of the Stage 2 checkout:
cmake -S . -B build-rebirth -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_TESTS=ON -DBUILD_FLOWMESH2_FOUNDATION_TESTS=ON -DBUILD_FLOWMESH2=ON \
  -DBUILD_GUI=OFF -DBUILD_DAEMON=OFF -DBUILD_CLI=OFF -DBUILD_TX=OFF -DBUILD_UTIL=OFF \
  -DBUILD_WALLET_TOOL=OFF -DENABLE_WALLET=OFF -DENABLE_IPC=OFF -DWITH_CCACHE=OFF
cmake --build build-rebirth --target fm2_all --parallel 4
ctest --test-dir build-rebirth -L flowmesh2 --no-tests=error --output-on-failure
build-rebirth/bin/fm2-sim --scenario all --seeds 1-32   # JSON on stdout; exit 0 only if every check passed
```

Expected with Clang: 11 CTests pass
(`flowmesh2_foundations` with its 19 C1 cases, `flowmesh2_sim`,
`flowmesh2_sim_cli_determinism`, `flowmesh2_unit` (see [test inventory](test/INVENTORY.txt)),
`flowmesh2_inventory`, `flowmesh2_todo_lint`, `flowmesh2_guards`,
`flowmesh2_guards_selftest`, `flowmesh2_evidence_selftest`, with Clang
`flowmesh2_negative_compile` with seven negative controls and a positive one, and
`flowmesh2_e2e_regtest`, four `fm2d` processes on loopback and a trade through
`fm2-cli`). After R14 and the review fixes (O-89 to O-92) there were 10 CTests and
526 cases.

For a local Stage 2 preview, use the loopback cluster and synthetic balances.
`ctest --test-dir build-rebirth -R '^flowmesh2_e2e_regtest$' -V` runs a trade
and checks restart catch-up. To run the cluster by hand (ARCHITECTURE.md O-105):

```sh
build-rebirth/bin/fm2-keygen --out /tmp/fm2 --seats 4            # genesis.json, seat<index>/seat.key, seat<index>/transport.key
for i in 0 1 2 3; do
  build-rebirth/bin/fm2d --datadir /tmp/fm2/data$i --genesis /tmp/fm2/genesis.json \
    --seat $i --keys /tmp/fm2/seat$i --devchain /tmp/fm2/devchain.log --log file &
done
cat /tmp/fm2/data0/fm2d.ready                                      # api port, mesh port, SPKI fingerprint
build-rebirth/bin/fm2-devchain --file /tmp/fm2/devchain.log --genesis /tmp/fm2/genesis.json \
  deposit <account-hex> rUSD 1000000000                           # the faucet: one block at the next height
curl -k https://127.0.0.1:18800/v2/health                        # -k: the self-signed regtest certificate
```

Every seat tails the same synthetic chain file through the finalized adapter.
To rehearse depth gating, start every seat with `--dev-finality-depth 1` on
fresh demo datadirs. After each faucet deposit, run `fm2-devchain --file
/tmp/fm2/devchain.log --genesis /tmp/fm2/genesis.json advance` to append an
empty successor block. The default depth of zero preserves immediate synthetic
deposits. The four-seat CTest uses depth one.

The client (`fm2-cli`, M5-CLI-01,
ARCHITECTURE.md O-106) signs once, keeps the exact bytes in a durable outbox,
posts them to every seat and verifies every answer with b3verify against
genesis.json; it pins each seat's SPKI fingerprint (from `fm2d.ready` or
`api.fingerprint`) instead of `-k`:

```sh
python3 -c 'import json; print(json.dumps({str(i): json.load(open(f"/tmp/fm2/data{i}/fm2d.ready"))["fingerprint"] for i in range(4)}))' > /tmp/fm2/pins.json
CLI="build-rebirth/bin/fm2-cli --genesis /tmp/fm2/genesis.json --pins /tmp/fm2/pins.json --key /tmp/fm2/alice.key --outbox /tmp/fm2/alice.outbox"
$CLI keygen                                                        # alice's key and account id
build-rebirth/bin/fm2-devchain --file /tmp/fm2/devchain.log --genesis /tmp/fm2/genesis.json deposit <alice-account> rUSD 1000000000
$CLI state                                                         # the verified leaf
$CLI place --market B3/rUSD --side buy --price 100 --lots 5 --wait # signed once, durable, posted to every seat, verified
$CLI outbox                                                        # what was signed and what became of it
$CLI stream --channel slots --count 3                              # verified slot envelopes
```
R14 itself had 505 cases and four negative controls. The file journal tests write only under
`build-rebirth/fm2-test-tmp/`.
Sanitizer builds and their canaries are described in ARCHITECTURE.md §13.2. Open gates (workspace lock reconciliation, decision
D3) are listed in ARCHITECTURE.md §0. All outline values are provisional and
REGTEST-only.

## Native B3 deposits on regtest (Stage 3)

Use a disposable B3 modern regtest chain with the A2 vault rules active and
B3 finality producing durable pins. Use one FlowMesh cluster per disposable
chain. The deposit vault ID is distinct from the V1 market vaults and is
derived from B3's modern chain domain.

Get `base.hash` and `vault_id` from `b3coin-cli -regtest getfm2regtestvault`
on the configured B3 node. Use fresh seat data directories, and give every
seat the same depth. Each seat connects to its local B3 node over loopback
using that node's RPC cookie.

```sh
build-rebirth/bin/fm2-keygen --out /tmp/fm2-native --seats 4 \
  --b3-genesis "$B3_GENESIS" --b3-vault "$B3_VAULT"
for i in 0 1 2 3; do
  build-rebirth/bin/fm2d --datadir /tmp/fm2-native/data$i --genesis /tmp/fm2-native/genesis.json \
    --seat "$i" --keys "/tmp/fm2-native/seat$i" \
    --b3-rpc-port "$B3_RPC_PORT" --b3-cookie "$B3_COOKIE" --log file &
done
```

Call `getfm2regtestvault <account-id> <amount-in-atoms>` to generate the
script for an explicit FlowMesh account. Put that script and the same
amount in a native B3 transaction output, then fund, sign and broadcast
the transaction. Every seat waits until the output's block is both under
B3's persisted finality pin and at least 30 blocks behind the B3 tip.
`--b3-depth` overrides the default for local testing. The outpoint records
the deposit once. The native withdrawal flow below pays out of the keyless
vault after a settlement checkpoint.

With a wallet-enabled native B3 build and the FlowMesh binaries above,
run the full deposit and restart exercise from the repository root.

```sh
cmake -S . -B build-fm2-native-stage3 -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DBUILD_DAEMON=ON -DBUILD_CLI=ON -DBUILD_TESTS=ON -DENABLE_WALLET=ON \
  -DBUILD_GUI=OFF -DENABLE_IPC=OFF
cmake --build build-fm2-native-stage3 --target b3coind b3coin-cli --parallel 4
python3 -B test/functional/feature_flowmesh2_native_regtest.py \
  --configfile build-fm2-native-stage3/test/config.ini --fm2bindir build-rebirth/bin
```

### Native settlement checkpoints

Build with `-DBUILD_FLOWMESH2=ON -DBUILD_FLOWMESH2_FOUNDATION_TESTS=ON
-DENABLE_REGTEST_SETTLEMENT=ON` in addition to the native B3 flags above.
Use the `checkpoint_auth` printed by native `fm2-keygen` as
`-b3fm2checkpointauth=<hash>` on every node of a fresh unpruned modern
FlowMesh regtest chain. The hash pins the B3 vault, FlowMesh domain and
genesis seats. Add `--b3-checkpoint-out <path>` to one `fm2d` to write the
latest eligible witness from a durably applied slot.

At B3's A3 activation or later, a relay can pass the witness's `proof` hex
to `createfm2regtestcheckpoint`, fund the resulting transaction with
`fundrawtransaction`, sign it with the wallet, and broadcast it.
`getfm2regtestcheckpoint` reports the connected head or null. The first
witness starts at sequence 1 with a zero parent. Subsequent relays replace
the initial 8 bytes with the next sequence in little-endian order and the
next 32 bytes with the previous checkpoint ID in Bitcoin wire byte order.

B3 verifies the FlowMesh quorum and the complete bounded native account
witness. It checks the signed liabilities against indexed VaultV2 deposits
through the certified finalized B3 block. The index advances on block
connection and discards the orphaned suffix on a reorg. Startup and reindex
rebuild the index from block files. Witnesses carry account leaves and should
be used with disposable regtest accounts. Production performance
qualification is tracked separately.

To test settlement with two native deposits, four B3 nodes and four FlowMesh
seats, add `--settlement` to the functional command above.

### Native VaultV2 withdrawals

From a funded FlowMesh account, run `fm2-cli withdraw --amount <atoms>
--destination-script <hex> --wait` using that account's key and trust
options. The signed action certifies one debit and commits the exact B3
destination and amount. This regtest path accepts 1,000 to 100,000,000 atoms,
supports P2PKH, P2WPKH, and P2TR recipient scripts, and keeps up to 64
cumulative effects per cluster.

Relay the exported checkpoint. Each B3 node checks that the checkpoint's
remaining liabilities plus all issued effects equal the VaultV2 deposits
through its certified anchor. After the issuing checkpoint finalizes,
pass the action ID, confirmed vault outpoints, an ordinary wallet outpoint,
and the fee in atoms to `createfm2regtestwithdrawal`. Sign with the fee
wallet and broadcast the resulting hex. Vault inputs carry empty unlocking
data. The wallet can report incomplete signing for those inputs. B3 checks
the exact recipient output and returns unused vault value as locked change
without creating another deposit. `getfm2regtestwithdrawal` reports the
issuing checkpoint and connected payout, if any.

Add `--withdrawals` to the native functional command to test the signed
debit, checkpoint finality, wallet payout, one-time receipt, branch change,
restart, and reindex. The same opt-in B3 build and test authority are used
throughout.

### Long-history B3 reorg exercise

Run the full flow with `--history-blocks 4096 --peer-fork
--require-replay-metrics --history-metrics /tmp/fm2-reorg.json`.
The fixture measures a shallow fork before and after adding signed B3 PoS
blocks with all four FlowMesh seats live. It checks the old payout against
the replacement chain and makes another B3 deposit, checkpoint, and wallet
payout on the new branch. The JSON records B3 height, fork timings,
continued seat progress and the stake and finality work on each node.
Peer-fork mode submits the heavier branch for normal chain selection
and requires zero tracker rebuilds and block rereads during the switch.

In the matched 4,096-block run, the old daemon took 601.652 ms
to switch branches at B3 height 4,284. The rebuilt daemon took 2.792 ms.
On the reorging node, finality and stake each recorded one undo and zero
historical reads or rebuilds. A fresh deposit, checkpoint and payout
succeeded after the switch, and the payout record survived restart and
reindex. The run and machine timings are archived under
`B0/B0-B3D-01/20261120-native-peer-fork-4096/` in the evidence folder.

The warm stake and finality trackers retain per-block undo through the
configured reorg horizon. The fixture reads their diagnostic counters
over `getfm2regtestreplaymetrics`. This RPC observes running state without
synchronizing the trackers.

### Cold B3 startup with durable undo

On the unpruned native VaultV2 regtest profile, enable `-b3fm2durableundo`
alongside `-b3modernregtest`, `-b3flowmeshtest`, and the existing
`-b3fm2checkpointauth` pin. B3 writes `blocks/fm2-derived-undo.dat` after a
successful chainstate flush at a matching tip. The file preserves finality,
stake, binding, and VaultV2 rollback state. It also preserves empty legacy
seat, checkpoint, vault, and Bridge V1 histories when they are fully synced.

B3 checks the checksum, regtest configuration, and active branch before
using the file. It can catch up from a recent ancestor within the retained
horizon. A missing, damaged, or incompatible file falls back to block replay.
The file is local derived state with the same trust assumptions as the local
chainstate database. Reindex still validates from disk. This option is limited
to the VaultV2 test profile and does not cover the fresh finality lineage,
H1/H2, or file-backed bridge overrides.

Save the closed dataset from the long-history command with
`--save-cold-dataset /tmp/fm2-cold-chain`. Then run the native functional test
with `--cold-dataset /tmp/fm2-cold-chain --cold-baseline-bindir <old-bin>` and
`--cold-metrics /tmp/fm2-cold.json`. The test starts from identical copies for
the predecessor and upgraded daemon. It checks clean startup, startup after a
process kill following a durable flush, a peer fork through the restored tip,
and a fresh deposit, checkpoint, and payout. Add `--cold-corrupt` to verify
fallback from a damaged file.

The matched run reused copies of the saved tip at B3 height 4,305 after
adding 4,096 signed PoS blocks. The predecessor reached verified state in
860 ms. The upgraded daemon took 235 ms after a clean stop and 218 ms after
a forced process termination. The measured trackers read no historical
blocks in either restart or the 5.22 ms first fork. The replacement branch
paid 25,000,000 atoms at height 4,326 and both receipts survived a later
restart. A corrupted file triggered normal replay. An active ancestor file
24 blocks behind caught up from the 24 newer blocks. See
`B0/B0-B3D-01/20261120-cold-4096-final/` in the evidence folder.

### Shadow replay after a B3 fork

Add `--cold-fork-depth 200 --shadow-replay` to the saved-dataset command.
The fixture builds an unfinalized suffix with a single PoS producer and
leaves enough unaffected signers to finalize after the fork. It verifies
that the measured node can replace the full 200 blocks allowed by modern
regtest while the four FlowMesh seats are live.
The fork checks exact undo counts and historical block reads, then runs a
fresh VaultV2 deposit, checkpoint, and payout on the winning branch.

The shadow node rebuilds its coin database from the winning chain's block
files. The test compares the UTXO hash, finality and validator set, stake
state, VaultV2 checkpoint and both withdrawal receipts. The rebuilt undo
file must match the one saved by the live node byte for byte. The shadow
then receives the original, checksummed undo file from the discarded branch
and must recover the same state through replay.

On the retained 4,096-block workload, the measured node switched branches
in 7.0 ms at depth 4 and 67.2 ms at depth 200, with zero historical reads
across the measured trackers. On the deeper replacement branch the new
payout confirmed at B3 height 4,526 and both receipts survived restart at
4,530. The live, rebuilt, and fallback undo files were identical in both
runs. See `B0/B0-B3D-01/20261123-shadow-replay-4/` and
`B0/B0-B3D-01/20261123-shadow-replay-200-qualified/` in the evidence folder.

### Finality recovery when validators lose quorum

Add `--cold-fork-depth 32 --quorum-loss-recovery --shadow-replay` to the
saved-dataset command. Two fixture validators record votes on the discarded
branch. After the switch their journals keep those votes and fence both
signers. The other two validators can continue producing blocks but cannot
finalize the replacement branch by themselves.

The test exercises the existing `setfinalityrecovery` wallet RPC for one
validator. It checks the exact incident, requires an explicitly accepted
anchor, and waits for the recovery depth before the signer can vote above
that anchor. An included certificate from the restored quorum lets the
second signer recover through the ordinary same-epoch, same-set rule. The
test then repeats the VaultV2 deposit, checkpoint and payout, restarts, and
compares the resulting state and undo file with a full replay.

The explicit recovery approval relies on operator trust, and old signatures
remain valid. Live recovery requires independent agreement on the incident
and anchor. See the [finality recovery guide](../../doc/finality-recovery-rpc.md).

In the retained 4,096-block fixture, the two fenced validators had both
voted at B3 height 4,331 on the discarded branch. The operator approved
anchor 4,336 for one signer. The restored quorum finalized checkpoint
4,351, and the second signer cast a new vote at 4,356. The next payout
confirmed at 4,381 and the live, rebuilt, and fallback undo files matched.
See `B0/B0-B3D-01/20261130-quorum-loss-recovery-4096-qualified/` in the
evidence folder.
