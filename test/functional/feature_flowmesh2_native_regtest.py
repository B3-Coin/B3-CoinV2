#!/usr/bin/env python3
# Copyright (c) 2026 The B3Coin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise FlowMesh V2 vault deposits, settlement and withdrawals on native B3 regtest."""

import json
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from decimal import Decimal
from hashlib import sha256
from pathlib import Path
from threading import Event
from time import monotonic

from feature_flowmesh_release import A2, A3, B3_ARGS, CORRIDOR_END, MODERN_START, FlowMeshReleaseTest
from test_framework.authproxy import AuthServiceProxy, JSONRPCException
from test_framework.messages import CTransaction, CTxOut, tx_from_hex
from test_framework.test_framework import SkipTest
from test_framework.test_node import ErrorMatch, TestNode
from test_framework.util import PortSeed, assert_equal, assert_raises_rpc_error, initialize_datadir, p2p_port, rpc_port


NATIVE_DEPTH = 2  # Less than the fixture's finality checkpoint depth (3).
DEPOSIT_ATOMS = 2_000_000_000
WITHDRAWAL_ATOMS = 25_000_000
PAYOUT_FEE_ATOMS = 1_000_000
B3_ATOMS = 1_000_000_000
NUM_SEATS = 4
FM2_TOOLS = ("fm2d", "fm2-keygen", "fm2-cli")
CHECKPOINT_LINK_BYTES = 8 + 32  # sequence and previous checkpoint hash
SLOT_HEADER_BYTES = 366
FINALITY_FIELDS = ("epoch", "epoch_start", "finalized", "handover_certified", "lineage_broken", "validator_set")
DURABLE_UNDO_FILE = Path("blocks") / "fm2-derived-undo.dat"
CHECKPOINT_AUTHORITY_FILE = Path("blocks") / "fm2-checkpoint-authority"
COLD_RPC_POLLS_PER_SECOND = 100
COLD_REORG_HORIZON = 200  # B3 modern regtest default.
FINALITY_CHECKPOINT_INTERVAL = 5  # B3_ARGS
FINALITY_CHECKPOINT_DEPTH = 3


class FlowMesh2NativeRegtestTest(FlowMeshReleaseTest):
    def set_test_params(self):
        super().set_test_params()
        self.extra_args = [B3_ARGS.copy() for _ in range(self.num_nodes)]
        self.seats = {}
        self.fingerprints = {}

    def add_options(self, parser):
        parser.add_argument("--fm2bindir", type=Path,
                            help="directory containing fm2d, fm2-keygen and fm2-cli (default: the configured build's bin directory)")
        parser.add_argument("--settlement", action="store_true",
                            help="also qualify native settlement checkpoints")
        parser.add_argument("--withdrawals", action="store_true",
                            help="also qualify payouts through native settlement checkpoints")
        parser.add_argument("--history-blocks", type=int,
                            help="add this many native Modern PoS blocks and compare short and long live-seat fork recovery")
        parser.add_argument("--history-metrics", type=Path,
                            help="write the short and long fork timings to this JSON path")
        parser.add_argument("--peer-fork", action="store_true",
                            help="measure consensus selection of a heavier peer branch with debug-only index checks disabled")
        parser.add_argument("--require-replay-metrics", action="store_true",
                            help="require the native replay counters during the peer-fork test")
        parser.add_argument("--save-cold-dataset", type=Path,
                            help="save the closed synthetic regtest chain and FlowMesh journals for cold-start comparison")
        parser.add_argument("--cold-dataset", type=Path,
                            help="compare process startup and continue custody on a copy of a saved synthetic regtest fixture")
        parser.add_argument("--cold-baseline-bindir", type=Path,
                            help="directory containing the predecessor B3 daemon for the startup comparison")
        parser.add_argument("--cold-metrics", type=Path,
                            help="write the cold-start and first fork measurements to this JSON path")
        parser.add_argument("--cold-corrupt", action="store_true",
                            help="also check replay recovery from a corrupt derived-state file in an isolated copy")
        parser.add_argument("--shadow-replay", action="store_true",
                            help="also compare the replacement branch with a fresh chainstate replay and reject an orphaned snapshot")
        parser.add_argument("--cold-invalidate", action="store_true",
                            help="also check snapshot persistence after disconnecting one block without a replacement")
        parser.add_argument("--cold-fork-depth", type=int, default=1,
                            help="blocks to replace after restarting from durable undo (1 to 200)")
        parser.add_argument("--quorum-loss-recovery", action="store_true",
                            help="rehearse operator-approved and certificate-driven signer recovery after a quorum-losing fork")

    def skip_test_if_missing_module(self):
        super().skip_test_if_missing_module()
        if self.options.history_blocks is not None:
            if self.options.history_blocks <= 0:
                raise AssertionError("--history-blocks must be positive")
            self.options.withdrawals = True
            if self.options.peer_fork:
                for args in self.extra_args:
                    args.append("-checkblockindex=0")
        elif self.options.history_metrics is not None or self.options.peer_fork:
            raise AssertionError("--history-metrics and --peer-fork require --history-blocks")
        if self.options.require_replay_metrics and not self.options.peer_fork:
            raise AssertionError("--require-replay-metrics requires --peer-fork")
        if not 1 <= self.options.cold_fork_depth <= COLD_REORG_HORIZON:
            raise AssertionError("--cold-fork-depth must be within the modern regtest reorg horizon (1 to 200)")
        if self.options.cold_fork_depth != 1 and self.options.cold_dataset is None:
            raise AssertionError("--cold-fork-depth requires --cold-dataset")
        if self.options.quorum_loss_recovery and (self.options.cold_dataset is None or self.options.cold_fork_depth < 10):
            raise AssertionError("--quorum-loss-recovery requires --cold-dataset and at least a ten-block fork")
        if self.options.save_cold_dataset is not None:
            if self.options.history_blocks is None:
                raise AssertionError("--save-cold-dataset requires --history-blocks")
            destination = self.options.save_cold_dataset.resolve()
            if destination.exists() or destination.is_relative_to(Path(self.options.tmpdir).resolve()):
                raise AssertionError("The cold dataset destination must be new and outside the test directory")
        if self.options.cold_dataset is not None:
            if self.options.history_blocks is not None or self.options.cold_baseline_bindir is None:
                raise AssertionError("--cold-dataset requires --cold-baseline-bindir and cannot generate a history")
            if self.options.usecli:
                raise AssertionError("Cold-start timings require direct RPC")
            self.options.withdrawals = True
        elif (self.options.cold_baseline_bindir is not None or self.options.cold_metrics is not None or
              self.options.cold_corrupt or self.options.cold_invalidate):
            raise AssertionError("Cold-start options require --cold-dataset")
        if self.options.shadow_replay and self.options.cold_dataset is None:
            raise AssertionError("--shadow-replay requires --cold-dataset")
        if self.options.withdrawals:
            self.options.settlement = True
        if self.options.settlement and not self.config["components"].getboolean("ENABLE_REGTEST_SETTLEMENT", fallback=False):
            raise SkipTest("Native settlement requires a B3 build with ENABLE_REGTEST_SETTLEMENT=ON.")
        env = self.config["environment"]
        self.fm2bindir = (self.options.fm2bindir or Path(env["BUILDDIR"]) / "bin").resolve()
        self.fm2_suffix = env["EXEEXT"]
        missing = [tool for tool in FM2_TOOLS if not self.fm2_path(tool).is_file()]
        if missing:
            reason = f"Missing {', '.join(missing)} in {self.fm2bindir}"
            if self.options.fm2bindir is not None:
                raise AssertionError(reason)
            raise SkipTest(f"{reason}. Build fm2_all or provide --fm2bindir.")

    def setup_chain(self):
        if self.options.cold_dataset is None:
            super().setup_chain()
            return

        self.dataset = self.options.cold_dataset.resolve()
        self.saved = json.loads((self.dataset / "dataset.json").read_text())
        assert_equal((self.saved["version"], self.saved["chain"]), (1, "regtest"))
        authority = self.saved["checkpoint_authority"]
        assert_equal(len(bytes.fromhex(authority)), 32)
        PortSeed.n = self.saved["port_seed"]
        self.mock_time = self.saved["mock_time"]
        self.cold_args = [
            *B3_ARGS, "-checkblockindex=0", f"-mocktime={self.mock_time}", f"-b3fm2checkpointauth={authority}",
        ]
        self.extra_args = [[*self.cold_args, "-b3fm2durableundo"] for _ in range(self.num_nodes)]
        super().setup_chain()
        tmpdir = Path(self.options.tmpdir)
        for i in range(self.num_nodes):
            shutil.copytree(self.dataset / f"node{i}" / "regtest", tmpdir / f"node{i}" / "regtest")
        shutil.copytree(self.dataset / "flowmesh2", tmpdir / "flowmesh2")

    def setup_network(self):
        if self.options.cold_dataset is None:
            super().setup_network()
        else:
            # Cold measurements have no peers and use copies of the same stopped chain.
            self.add_nodes(self.num_nodes, self.extra_args)

    def fm2_path(self, tool):
        return self.fm2bindir / (tool + self.fm2_suffix)

    def run_fm2(self, tool, *args):
        result = subprocess.run(
            [self.fm2_path(tool), *map(str, args)],
            capture_output=True, text=True, timeout=15 * self.options.timeout_factor,
        )
        if result.returncode != 0:
            raise AssertionError(f"{tool} exited {result.returncode}: {result.stdout}\n{result.stderr}")
        return result.stdout

    def cli(self, *args):
        output = self.run_fm2(
            "fm2-cli", "--genesis", self.genesis, "--key", self.work / "client.key",
            "--pins", self.pins, "--timeout-ms", 2000, *args,
        )
        return json.loads(output)

    def start_seat(self, seat):
        datadir = self.work / f"seat{seat}"
        datadir.mkdir(exist_ok=True)
        ready = datadir / "fm2d.ready"
        ready.unlink(missing_ok=True)
        with (self.work / f"seat{seat}.out").open("ab") as log:
            args = [
                self.fm2_path("fm2d"), "--datadir", datadir, "--genesis", self.genesis,
                "--seat", str(seat), "--keys", self.keys / f"seat{seat}",
                "--b3-rpc-port", str(rpc_port(seat)), "--b3-cookie", self.nodes[seat].chain_path / ".cookie",
                "--b3-depth", str(NATIVE_DEPTH), "--heartbeat-ms", "500", "--log", "both",
            ]
            if self.options.settlement and seat == 0:
                args += ["--b3-checkpoint-out", self.checkpoint_output]
            if sys.platform == "win32":
                stop_file = datadir / "fm2d.stop"
                stop_file.unlink(missing_ok=True)
                args += ["--stop-file", stop_file]
            self.seats[seat] = subprocess.Popen(args, stdout=log, stderr=subprocess.STDOUT)
        return ready

    def check_running(self, seat):
        if (code := self.seats[seat].poll()) is not None:
            tail = (self.work / f"seat{seat}.out").read_text(errors="replace")[-4000:]
            raise AssertionError(f"fm2d seat {seat} exited with {code}:\n{tail}")

    def read_ready(self, seat, path):
        def ready():
            self.check_running(seat)
            return path.is_file()

        self.wait_until(ready, timeout=45, check_interval=0.1)
        data = json.loads(path.read_text())
        assert_equal(data["seat"], seat)
        assert_equal(data["pid"], self.seats[seat].pid)
        pin = data["fingerprint"]
        assert_equal(pin, self.fingerprints.setdefault(str(seat), pin))
        self.pins.write_text(json.dumps(self.fingerprints))
        return data

    def stop_seat(self, seat):
        process = self.seats.pop(seat)
        if process.poll() is None:
            if sys.platform == "win32":
                (self.work / f"seat{seat}" / "fm2d.stop").touch()
            else:
                process.terminate()
        try:
            return process.wait(timeout=15)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
            return process.returncode

    def heights(self):
        for seat in self.seats:
            self.check_running(seat)
        health = self.cli("status")
        for member in health["seats"]:
            assert not member.get("fenced"), member
        return {member["seat"]: member.get("published_height", 0) for member in health["seats"]}

    def wait_for_height(self, minimum):
        def reached():
            heights = self.heights()
            return all(heights.get(seat, 0) >= minimum for seat in self.seats)

        self.wait_until(reached, timeout=60, check_interval=0.25)

    def account_state(self, seat, account):
        state = self.cli("state", "--seat", seat)
        assert_equal(state["account"], account)
        assert_equal(state["seat"], seat)
        assert_equal(state["head_verified"], True)
        return state

    def check_balance(self, state, available=DEPOSIT_ATOMS):
        if state["status"] == "UNKNOWN":
            return False
        assert_equal(state["status"], "FOUND")
        assert_equal(state["verified"], True)
        assert_equal(state["leaf"]["balances"], [{
            "asset": "B3", "asset_id": self.asset_id, "available": available, "reserved": 0,
        }])
        return True

    def setup_b3_finality(self):
        n0 = self.nodes[0]
        self.set_chain_time(self.mock_time)
        self.mine_corridor(101)
        addresses = [node.get_deterministic_priv_key().address for node in self.nodes[1:]]
        funding = [n0.sendtoaddress(address, 120) for address in addresses]
        assert set(funding) <= set(n0.getrawmempool()), "Validator funding failed to enter the B3 mempool"
        self.synchronize_mempools()
        self.mine_corridor(1)
        assert set(funding) <= set(n0.getblock(n0.getbestblockhash())["tx"]), "Validator funding was not mined"
        for node, address in zip(self.nodes[1:], addresses):
            assert_equal(node.getreceivedbyaddress(address, 1), Decimal(120))
        for node, amount in zip(self.nodes, (40, 30, 20, 10)):
            node.createstake(amount)
            node.bindfinalitykey()
        self.synchronize_mempools()
        self.mine_corridor(1)
        self.mine_corridor(CORRIDOR_END - n0.getblockcount())
        assert_equal(n0.getblockcount(), CORRIDOR_END)
        for node in self.nodes:
            self.wait_until(lambda n=node: n.getstakinginfo()["active"] > Decimal("0"), timeout=60)
        self.mine_pos_blocks(A2 - CORRIDOR_END)

    def configure_checkpoint_auth(self, keygen_output):
        pins = [line.split("=", 1)[1] for line in keygen_output.splitlines() if line.startswith("checkpoint_auth=")]
        assert_equal(len(pins), 1)
        assert_equal(len(bytes.fromhex(pins[0])), 32)
        for args in self.extra_args:
            args.append(f"-b3fm2checkpointauth={pins[0]}")
        self.stop_nodes()
        self.start_nodes(extra_args=self.extra_args)
        assert all(not (node.chain_path / CHECKPOINT_AUTHORITY_FILE).exists() for node in self.nodes)
        for i in range(self.num_nodes - 1):
            self.connect_nodes(i + 1, i)
        self.sync_all()

    def run_test(self):
        self.work = Path(self.options.tmpdir) / "flowmesh2"
        self.keys = self.work / "keys"
        self.genesis = self.keys / "genesis.json"
        self.pins = self.work / "pins.json"
        self.checkpoint_output = self.work / "checkpoint.json"
        if self.options.cold_dataset is not None:
            self.run_cold_test()
            return
        self.work.mkdir()

        n0 = self.nodes[0]
        vault = n0.getfm2regtestvault()
        assert_equal(vault["base"], {"height": 0, "hash": n0.getblockhash(0)})
        keygen_output = self.run_fm2(
            "fm2-keygen", "--out", self.keys, "--seats", NUM_SEATS,
            "--mesh-port-base", p2p_port(self.num_nodes), "--api-port-base", rpc_port(self.num_nodes),
            "--b3-genesis", vault["base"]["hash"], "--b3-vault", vault["vault_id"],
        )
        if self.options.settlement:
            self.configure_checkpoint_auth(keygen_output)
            assert_equal(n0.getfm2regtestvault(), vault)
        self.log.info("Fund four B3 validators and activate modern PoS")
        self.setup_b3_finality()
        self.asset_id = json.loads(self.genesis.read_text())["assets"]["B3"]
        account = self.cli("keygen")["account"]

        checkpoints = None
        withdrawal = None
        try:
            deposit_height, vault_input = self.exercise_deposit(n0, vault, account)
            if self.options.settlement:
                checkpoints, second_deposit = self.exercise_settlement(n0, deposit_height, account, vault["vault_id"])
            if self.options.withdrawals:
                withdrawal = self.exercise_withdrawal(n0, account, vault_input, checkpoints[-1], alternate_vault=second_deposit)
            if self.options.history_blocks is not None:
                withdrawal = self.exercise_history(n0, vault, account, *withdrawal)
            for seat in list(self.seats):
                assert_equal(self.stop_seat(seat), 0)
        finally:
            for seat in list(self.seats):
                self.stop_seat(seat)
        if self.options.save_cold_dataset is not None:
            self.save_cold_dataset(n0, vault, account, *withdrawal)
        elif withdrawal is not None:
            self.check_withdrawal_recovery(n0, *withdrawal)
        elif checkpoints is not None:
            self.check_checkpoint_recovery(n0, *checkpoints)

    def broadcast_deposit(self, node, account, vault_id):
        deposit = node.getfm2regtestvault(account, DEPOSIT_ATOMS)
        assert_equal(deposit["vault_id"], vault_id)
        script = bytes.fromhex(deposit["script_pub_key"])
        tx = CTransaction()
        tx.vout = [CTxOut(DEPOSIT_ATOMS, script)]
        funded = node.fundrawtransaction(tx.serialize_without_witness().hex(), {"changePosition": 1}, False)
        signed = node.signrawtransactionwithwallet(funded["hex"])
        assert_equal(signed["complete"], True)
        output = tx_from_hex(signed["hex"]).vout[0]
        assert_equal((output.nValue, output.scriptPubKey), (DEPOSIT_ATOMS, script))
        txid = node.sendrawtransaction(signed["hex"])
        self.synchronize_mempools()
        return txid

    def exercise_deposit(self, n0, vault, account):
        ready = {seat: self.start_seat(seat) for seat in range(NUM_SEATS)}
        for seat, path in ready.items():
            assert_equal(self.read_ready(seat, path)["restart"], False)
        self.wait_for_height(3)

        self.log.info("Broadcast a wallet-funded native B3 vault deposit")
        txid = self.broadcast_deposit(n0, account, vault["vault_id"])
        parent_height = n0.getblockcount()
        parent_hash = n0.getblockhash(parent_height)
        self.mine_pos_blocks(1)
        height = self.transaction_height(n0, txid, parent_height + 1)
        block_hash = n0.getblockhash(height)

        def scan(after, depth=NATIVE_DEPTH):
            result = n0.getfm2regtestchain(after["height"], after["hash"], depth, 1)
            assert_equal(result["vault_id"], vault["vault_id"])
            return result

        self.log.info("Check that enough successor blocks alone do not release the deposit")
        self.mine_pos_blocks(NATIVE_DEPTH)
        pending = scan(vault["base"])
        assert_equal(pending["tip"]["height"], height + NATIVE_DEPTH)
        assert pending["pin"] is None or pending["pin"]["height"] < height, pending
        assert_equal(scan(pending["pin"] or vault["base"])["blocks"], [])
        self.wait_for_height(max(self.heights().values()) + 3)
        for seat in self.seats:
            assert_equal(self.account_state(seat, account)["status"], "UNKNOWN")

        self.log.info("Advance B3's persisted finality pin over the deposit")
        for _ in range(20):
            pin = scan(vault["base"])["pin"]
            if pin is not None and pin["height"] >= height:
                break
            self.mine_pos_blocks(1, allow_overshoot=True)
        else:
            raise AssertionError(f"B3 finality did not reach deposit block {height}: {pin}")
        parent = {"height": parent_height, "hash": parent_hash}
        eligible = scan(parent)
        assert_equal(eligible["blocks"], [{
            "height": height, "hash": block_hash, "parent": parent_hash,
            "deposits": [{"txid": txid, "vout": 0, "account": account, "amount": DEPOSIT_ATOMS}],
        }])
        # A cursor covered by the pin stays valid when a stricter depth moves the cutoff below it.
        stricter_depth = eligible["tip"]["height"] - height + 1
        assert_equal(scan(parent, stricter_depth), {**eligible, "blocks": []})
        assert_equal(scan({"height": height, "hash": block_hash}, stricter_depth), {**eligible, "blocks": []})
        self.wait_until(lambda: all(self.check_balance(self.account_state(seat, account)) for seat in self.seats),
                        timeout=90, check_interval=0.25)
        self.log.info("All four seats credited %d atoms from %s:0 at B3 height %d under finality pin %d",
                      DEPOSIT_ATOMS, txid, height, pin["height"])

        self.log.info("Restart one FlowMesh seat and verify its balance again without another B3 deposit")
        restart_seat = NUM_SEATS - 1
        old_height = self.heights()[restart_seat]
        assert_equal(self.stop_seat(restart_seat), 0)
        self.wait_for_height(old_height + 3)
        assert_equal(self.read_ready(restart_seat, self.start_seat(restart_seat))["restart"], True)
        self.wait_for_height(old_height + 3)
        for seat in self.seats:
            assert self.check_balance(self.account_state(seat, account))
        return height, {"txid": txid, "vout": 0}

    def wait_for_checkpoint_proof(self, min_anchor, min_slot=1, liabilities=DEPOSIT_ATOMS):
        artifact = None

        def ready():
            nonlocal artifact
            self.check_running(0)
            if not self.checkpoint_output.is_file():
                return False
            artifact = json.loads(self.checkpoint_output.read_text())
            return (artifact["slot_height"] >= min_slot and artifact["anchor_height"] >= min_anchor and
                    artifact["facts_height"] == artifact["anchor_height"] + 1 and
                    artifact["liability_atoms"] == liabilities)

        self.wait_until(ready, timeout=90, check_interval=0.25)
        return artifact

    @staticmethod
    def signed_checkpoint(node, proof):
        raw = node.createfm2regtestcheckpoint(proof.hex())
        funded = node.fundrawtransaction(raw, {}, False)
        signed = node.signrawtransactionwithwallet(funded["hex"])
        assert_equal(signed["complete"], True)
        return signed["hex"]

    @staticmethod
    def link_checkpoint(artifact, sequence, parent):
        proof = bytes.fromhex(artifact["proof"])
        return sequence.to_bytes(8, "little") + bytes.fromhex(parent)[::-1] + proof[CHECKPOINT_LINK_BYTES:]

    def assert_checkpoint_rejected(self, node, proof, *reasons):
        signed = self.signed_checkpoint(node, proof)
        result, = node.testmempoolaccept([signed])
        assert_equal(result["allowed"], False)
        assert any(reason in json.dumps(result).lower() for reason in reasons), result

    def publish_checkpoint_v2(self, node, proof, artifact, sequence):
        signed = self.signed_checkpoint(node, proof)
        result, = node.testmempoolaccept([signed])
        assert result["allowed"], result
        txid = node.sendrawtransaction(signed)
        self.synchronize_mempools()
        start = node.getblockcount() + 1
        self.mine_pos_blocks(1, allow_overshoot=True)
        height = self.transaction_height(node, txid, start)
        checkpoint = node.getfm2regtestcheckpoint()
        assert_equal(checkpoint, {
            "id": checkpoint["id"],
            "sequence": sequence,
            "slot": artifact["slot_height"],
            "height": height,
            "blockhash": node.getblockhash(height),
            "liabilities": artifact["liability_atoms"],
        })
        assert_equal(len(bytes.fromhex(checkpoint["id"])), 32)
        for validator in self.nodes:
            assert_equal(validator.getfm2regtestcheckpoint(), checkpoint)
        self.log.info("Four B3 validators accepted checkpoint %d at B3 height %d over %d VaultV2 atoms",
                      sequence, height, artifact["liability_atoms"])
        return checkpoint

    def exercise_settlement(self, n0, deposit_height, account, vault_id):
        assert n0.getblockcount() + 1 < A3
        before_activation = self.wait_for_checkpoint_proof(deposit_height)
        self.assert_checkpoint_rejected(n0, bytes.fromhex(before_activation["proof"]), "mpa-inactive-type")
        self.mine_pos_blocks(A3 - n0.getblockcount())
        assert_equal(n0.getfm2regtestcheckpoint(), None)
        artifact = self.wait_for_checkpoint_proof(deposit_height)
        proof = bytes.fromhex(artifact["proof"])
        assert_equal(proof[:CHECKPOINT_LINK_BYTES], b"\x01" + b"\x00" * (CHECKPOINT_LINK_BYTES - 1))
        # The four-seat certificate fits in a one-byte CompactSize frame.
        certificate_length_pos = CHECKPOINT_LINK_BYTES + SLOT_HEADER_BYTES
        assert_equal(proof[certificate_length_pos], 32 + 1 + 1 + 96)
        accounts_root_pos = certificate_length_pos + 1 + proof[certificate_length_pos]
        forged_root = bytearray(proof)
        forged_root[accounts_root_pos] ^= 1
        forged_signature = bytearray(proof)
        forged_signature[accounts_root_pos - 1] ^= 1
        self.log.info("Reject a changed state root and an invalid seat signature")
        self.assert_checkpoint_rejected(n0, forged_root, "state root")
        self.assert_checkpoint_rejected(n0, forged_signature, "signature", "aggregate")
        assert_equal(n0.getfm2regtestcheckpoint(), None)
        first = self.publish_checkpoint_v2(n0, proof, artifact, 1)
        self.log.info("Reject a replay of the already accepted checkpoint")
        self.assert_checkpoint_rejected(n0, proof, "sequence", "parent")

        txid = self.broadcast_deposit(n0, account, vault_id)
        start = n0.getblockcount() + 1
        self.mine_pos_blocks(1, allow_overshoot=True)
        second_deposit_height = self.transaction_height(n0, txid, start)
        self.advance_finality_through(n0, second_deposit_height)
        assert_equal(n0.getfm2regtestcheckpoint(), first)
        next_artifact = self.wait_for_checkpoint_proof(second_deposit_height, first["slot"] + 1, 2 * DEPOSIT_ATOMS)
        wrong_parent = self.link_checkpoint(next_artifact, 2, "00" * 32)
        self.assert_checkpoint_rejected(n0, wrong_parent, "sequence", "parent")
        next_proof = self.link_checkpoint(next_artifact, 2, first["id"])
        second = self.publish_checkpoint_v2(n0, next_proof, next_artifact, 2)
        return (first, second), {"txid": txid, "vout": 0}

    def advance_finality_through(self, node, height):
        genesis = node.getblockhash(0)
        for _ in range(20):
            status = node.getfm2regtestchain(0, genesis, NATIVE_DEPTH, 1)
            if status["pin"] and status["pin"]["height"] >= height and status["tip"]["height"] - NATIVE_DEPTH >= height:
                return
            self.mine_pos_blocks(1, allow_overshoot=True)
        raise AssertionError(f"B3 finality and depth did not cover height {height}: {status}")

    @staticmethod
    def sponsor_coin(node):
        return next(coin for coin in node.listunspent()
                    if coin["spendable"] and coin["safe"] and coin["amount"] >= Decimal(5))

    def exercise_withdrawal(self, n0, account, vault_input, previous, balance=2 * DEPOSIT_ATOMS, *, alternate_vault=None):
        recipient = self.nodes[1]
        address = recipient.getnewaddress()
        destination = recipient.getaddressinfo(address)["scriptPubKey"]

        self.log.info("Certify a client-signed native B3 withdrawal")
        requested = self.cli(
            "withdraw", "--outbox", self.work / "client-outbox",
            "--amount", WITHDRAWAL_ATOMS, "--destination-script", destination, "--wait", "--wait-ms", 9000,
        )
        action_id = requested["action_id"]
        result = requested["result"]
        assert_equal(result["status"], "INCLUDED")
        assert_equal(result["verified"], True)
        assert_equal(result["outcome"]["code"], "WITHDRAWAL_QUEUED")
        assert_equal(result["outcome"]["deltas"], [{
            "account": account, "asset": "B3", "available_delta": -WITHDRAWAL_ATOMS, "reserved_delta": 0,
        }])
        assert_equal(n0.getfm2regtestwithdrawal(action_id), None)
        assert_equal(recipient.getreceivedbyaddress(address, 0), Decimal(0))

        remaining = balance - WITHDRAWAL_ATOMS
        artifact = self.wait_for_checkpoint_proof(1, result["height"], remaining)
        sequence = previous["sequence"] + 1
        proof = self.link_checkpoint(artifact, sequence, previous["id"])
        checkpoint = self.publish_checkpoint_v2(n0, proof, artifact, sequence)
        expected = {
            "id": action_id, "checkpoint": checkpoint["id"], "amount": WITHDRAWAL_ATOMS,
            "script_pub_key": destination, "paid": None,
        }
        for node in self.nodes:
            assert_equal(node.getfm2regtestwithdrawal(action_id), expected)

        if alternate_vault is not None:
            self.log.info("Refuse a payout whose fee coin has not matured")
            coinbase = n0.getblock(checkpoint["blockhash"], 2)["tx"][0]
            assert coinbase["vout"][0]["value"] > 0
            assert_raises_rpc_error(
                -8, "bad-txns-premature-spend-of-coinbase", n0.createfm2regtestwithdrawal,
                action_id, [vault_input], coinbase["txid"], 0, 1,
            )

        sponsor = self.sponsor_coin(n0)
        raw = n0.createfm2regtestwithdrawal(action_id, [vault_input], sponsor["txid"], sponsor["vout"], PAYOUT_FEE_ATOMS)
        signed = n0.signrawtransactionwithwallet(raw)["hex"]
        decoded = n0.decoderawtransaction(signed)
        payload = bytes.fromhex(checkpoint["id"])[::-1] + bytes.fromhex(action_id)[::-1]
        assert_equal(decoded["mpa"], [{"type": 9, "version": 2, "payload": payload.hex()}])
        inputs = {(txin["txid"], txin["vout"]): txin for txin in decoded["vin"]}
        assert_equal(set(inputs), {(sponsor["txid"], sponsor["vout"]), (vault_input["txid"], vault_input["vout"])})
        sponsor_in = inputs[sponsor["txid"], sponsor["vout"]]
        assert sponsor_in["scriptSig"]["hex"] or sponsor_in.get("txinwitness")
        vault_in = inputs[vault_input["txid"], vault_input["vout"]]
        assert_equal(vault_in["scriptSig"]["hex"], "")
        assert not vault_in.get("txinwitness")
        payment, = [vout for vout in decoded["vout"] if vout["scriptPubKey"]["hex"] == destination]
        value = Decimal(WITHDRAWAL_ATOMS) / B3_ATOMS
        assert_equal(payment["n"], 0)
        assert_equal(payment["value"], value)
        change, = [vout for vout in decoded["vout"] if vout["value"] == Decimal(DEPOSIT_ATOMS - WITHDRAWAL_ATOMS) / B3_ATOMS]
        assert_equal(sum(vout["value"] for vout in decoded["vout"]),
                     sponsor["amount"] + Decimal(DEPOSIT_ATOMS - PAYOUT_FEE_ATOMS) / B3_ATOMS)

        self.log.info("Keep the payout ineligible until its issuing checkpoint finalizes")
        rejected, = n0.testmempoolaccept([signed])
        assert_equal(rejected["allowed"], False)
        assert "finalized" in json.dumps(rejected).lower(), rejected
        self.advance_finality_through(n0, checkpoint["height"])

        accepted, = n0.testmempoolaccept([signed])
        assert accepted["allowed"], accepted
        txid = n0.sendrawtransaction(signed)
        alternate_txid = None
        if alternate_vault is not None:
            self.log.info("Relay a second valid payout for the same withdrawal using separate inputs")
            alternate_sponsor = self.sponsor_coin(n0)
            assert (alternate_sponsor["txid"], alternate_sponsor["vout"]) != (sponsor["txid"], sponsor["vout"])
            # A lower fee for the same-sized transaction makes the original
            # payout win while both transactions are valid in the pool.
            alternate = n0.createfm2regtestwithdrawal(
                action_id, [alternate_vault], alternate_sponsor["txid"], alternate_sponsor["vout"], PAYOUT_FEE_ATOMS // 2,
            )
            alternate_txid = n0.sendrawtransaction(n0.signrawtransactionwithwallet(alternate)["hex"])
            assert {txid, alternate_txid} <= set(n0.getrawmempool())
        self.synchronize_mempools()
        start = n0.getblockcount() + 1
        self.mine_pos_blocks(1, allow_overshoot=True)
        height = self.transaction_height(n0, txid, start)
        paid = {
            "txid": txid, "vout": payment["n"], "height": height, "blockhash": n0.getblockhash(height),
        }
        paid_record = {**expected, "paid": paid}
        for node in self.nodes:
            assert_equal(node.getfm2regtestwithdrawal(action_id), paid_record)
            if alternate_txid is not None:
                assert alternate_txid not in node.getrawmempool()
        assert_equal(n0.gettxout(vault_input["txid"], vault_input["vout"], False), None)
        assert_equal(n0.gettxout(txid, change["n"], False)["value"], change["value"])
        assert_equal(recipient.getreceivedbyaddress(address, 1), value)

        self.log.info("Undo and restore the payout on a shallow B3 branch change")
        n0.invalidateblock(paid["blockhash"])
        assert_equal(n0.getfm2regtestwithdrawal(action_id), expected)
        assert_equal(n0.gettxout(txid, paid["vout"], False), None)
        assert_equal(n0.gettxout(vault_input["txid"], vault_input["vout"], False)["value"], Decimal(DEPOSIT_ATOMS) / B3_ATOMS)
        n0.reconsiderblock(paid["blockhash"])
        assert_equal(n0.getfm2regtestwithdrawal(action_id), paid_record)

        # The old effect stays paid even if a relay supplies fresh fee funds and unspent vault change.
        replacement_sponsor = self.sponsor_coin(n0)
        assert_raises_rpc_error(
            -1, "already paid", n0.createfm2regtestwithdrawal, action_id, [{"txid": txid, "vout": change["n"]}],
            replacement_sponsor["txid"], replacement_sponsor["vout"], PAYOUT_FEE_ATOMS,
        )
        self.advance_finality_through(n0, height)
        anchor_parent = n0.getblockhash(height - 1)
        payout_block, = n0.getfm2regtestchain(height - 1, anchor_parent, NATIVE_DEPTH, 1)["blocks"]
        assert_equal(payout_block["hash"], paid["blockhash"])
        assert_equal(payout_block["deposits"], [])
        self.wait_for_checkpoint_proof(height, result["height"], remaining)
        for seat in self.seats:
            assert self.check_balance(self.account_state(seat, account), remaining)
        assert_equal(recipient.getreceivedbyaddress(address, 1), value)
        self.log.info("All B3 validators confirmed exactly one payout of %d atoms to the requested wallet script", WITHDRAWAL_ATOMS)
        return checkpoint, paid_record

    def measure_tip_replacement(self, n0, label, vault, account, checkpoint, withdrawal):
        self.mine_pos_blocks(1, allow_overshoot=True)
        height = n0.getblockcount()
        old_tip = n0.getbestblockhash()
        fork_point = n0.getblockhash(height - 1)
        before = self.heights()
        replay_before = [self.replay_metrics(node) for node in self.nodes]
        disconnect_ms = []
        self.log.info("%s history: replace native B3 tip %d above finality with live FlowMesh seats", label, height)
        for node in self.nodes:
            status = node.getfm2regtestchain(0, vault["base"]["hash"], NATIVE_DEPTH, 1)
            assert_equal(status["tip"], {"height": height, "hash": old_tip})
            assert status["pin"]["height"] < height, status
            started = monotonic()
            node.invalidateblock(old_tip)
            disconnect_ms.append(round((monotonic() - started) * 1000, 3))
            assert_equal(node.getbestblockhash(), fork_point)
        replay_disconnected = [self.replay_metrics(node) for node in self.nodes]

        # Keep FlowMesh active at the common parent while all B3 nodes have
        # disconnected the old tip. The finalized deposit state is unchanged.
        started = monotonic()
        self.wait_for_height(max(before.values()) + 2)
        seats_progress_ms = round((monotonic() - started) * 1000, 3)
        self.set_chain_time(self.mock_time + 1)
        started = monotonic()
        self.mine_pos_blocks(1, allow_overshoot=True)
        replacement_ms = round((monotonic() - started) * 1000, 3)
        replacement = n0.getblockhash(height)
        replay_replaced = [self.replay_metrics(node) for node in self.nodes]
        assert replacement != old_tip
        assert_equal(n0.getblockheader(replacement)["previousblockhash"], fork_point)
        after = self.check_live_fork_state(account, checkpoint, withdrawal, before)
        return {
            "label": label,
            "method": "invalidateblock_then_stake",
            "height": height,
            "modern_pos_blocks": height - CORRIDOR_END,
            "disconnected_blocks_per_node": 1,
            "old_tip": old_tip,
            "replacement_block": replacement,
            "replacement_tip_height": n0.getblockcount(),
            "invalidateblock_ms": disconnect_ms,
            "live_seat_progress_ms": seats_progress_ms,
            "mine_and_sync_replacement_ms": replacement_ms,
            "seat_heights_before": before,
            "seat_heights_after": after,
            "replay_while_disconnecting": self.replay_delta(replay_before, replay_disconnected),
            "replay_through_replacement": self.replay_delta(replay_before, replay_replaced),
        }

    def check_live_fork_state(self, account, checkpoint, withdrawal, before):
        after = self.heights()
        for seat in self.seats:
            assert after[seat] >= before[seat] + 2
            assert self.check_balance(self.account_state(seat, account), checkpoint["liabilities"])
            assert_equal(self.nodes[seat].getfm2regtestcheckpoint(), checkpoint)
            assert_equal(self.nodes[seat].getfm2regtestwithdrawal(withdrawal["id"]), withdrawal)
        return after

    @staticmethod
    def probe_tip_rpc(node, first_sample, stop):
        rpc = AuthServiceProxy(node.url, timeout=60)
        samples = []
        while not stop.is_set():
            started = monotonic()
            rpc.getblockcount()
            samples.append((started, monotonic()))
            first_sample.set()
            stop.wait(0.001)
        return samples

    def measure_heavier_branch(self, n0, label, vault, account, checkpoint, withdrawal, *, restored_tip=None):
        majority = self.nodes[1:]
        depth = 1 if restored_tip is None else self.options.cold_fork_depth
        fork_height = n0.getblockcount() if restored_tip is None else restored_tip["height"] - depth
        fork_point = n0.getblockhash(fork_height)
        before = self.heights()
        self.log.info("%s history: replace %d B3 blocks above height %d with live seats", label, depth, fork_height)
        status = n0.getfm2regtestchain(0, vault["base"]["hash"], NATIVE_DEPTH, 1)
        assert status["pin"]["height"] <= fork_height, status
        self.disconnect_nodes(1, 0)
        if restored_tip is None:
            self.mine_pos_blocks(1, nodes=[n0])
        else:
            # Build the replacement on the fixture peers. The measured node
            # keeps its restored tip and switches by normal block validation.
            assert_equal(n0.getbestblockhash(), restored_tip["hash"])
            first_orphan = n0.getblockhash(fork_height + 1)
            for node in majority:
                node.invalidateblock(first_orphan)
            self.set_chain_time(self.mock_time + 1)
        old_tip = n0.getbestblockhash()
        orphan_height = fork_height + 1
        assert_equal(n0.getblockcount(), fork_height + depth)
        assert_equal(majority[0].getbestblockhash(), fork_point)

        extended = restored_tip is not None and restored_tip["height"] > self.saved["tip"]["height"]
        producers = majority[-2:] if self.options.quorum_loss_recovery else majority
        self.mine_pos_blocks(depth + 1, allow_overshoot=True, continuous=extended, nodes=producers)
        if self.options.quorum_loss_recovery:
            self.sync_blocks(nodes=majority)
        winning = majority[0]
        replacement = winning.getblockhash(orphan_height)
        winning_tip = winning.getbestblockhash()
        winning_height = winning.getblockcount()
        assert replacement != old_tip
        assert_equal(winning.getblockheader(replacement)["previousblockhash"], fork_point)
        assert int(winning.getblockheader(winning_tip)["chainwork"], 16) > int(n0.getblockheader(old_tip)["chainwork"], 16)
        assert_equal(n0.getbestblockhash(), old_tip)
        blocks = [winning.getblock(winning.getblockhash(height), 0)
                  for height in range(orphan_height, winning_height + 1)]
        replay_before = [self.replay_metrics(node) for node in self.nodes]

        first_sample, stop = Event(), Event()
        with ThreadPoolExecutor(max_workers=1) as pool:
            probe = pool.submit(self.probe_tip_rpc, n0, first_sample, stop)
            try:
                assert first_sample.wait(5), "B3 tip RPC probe did not start"
                started = monotonic()
                for block in blocks:
                    result = n0.submitblock(block)
                    assert result in (None, "inconclusive"), result
                assert_equal(n0.getbestblockhash(), winning_tip)
                finished = monotonic()
            finally:
                stop.set()
            rpc_ms = [round((end - begin) * 1000, 3) for begin, end in probe.result()
                      if begin <= finished and end >= started]

        replacement_ms = round((finished - started) * 1000, 3)
        replay_replaced = [self.replay_metrics(node) for node in self.nodes]
        replay = self.replay_delta(replay_before, replay_replaced)
        if replay is None:
            assert not (self.options.require_replay_metrics or restored_tip is not None), "Native replay metrics RPC is required"
        else:
            for index, trackers in enumerate(replay):
                for name, tracker in trackers.items():
                    assert tracker["rebuilds"] == 0, f"Node {index} rebuilt {name} state during the peer fork: {tracker}"
                    assert tracker["blocks_read"] == 0, f"Node {index} reread {name} history during the peer fork: {tracker}"
                    assert_equal(tracker["undo_disconnects"], depth if index == 0 else 0)
        cold_replay = {}
        if restored_tip is not None:
            for tracker in ("vault", "auxiliary"):
                reads = {key: end - replay_before[0][tracker][key] for key, end in replay_replaced[0][tracker].items()}
                assert all(count == 0 for count in reads.values()), f"Restored fork reread {tracker} history: {reads}"
                cold_replay[tracker] = reads
        self.connect_nodes(1, 0)
        self.sync_blocks()
        started = monotonic()
        self.wait_for_height(max(before.values()) + 2)
        seats_progress_ms = round((monotonic() - started) * 1000, 3)
        after = self.check_live_fork_state(account, checkpoint, withdrawal, before)
        return {
            "label": label,
            "method": "submit_heavier_peer_branch",
            "height": orphan_height,
            "modern_pos_blocks": orphan_height - CORRIDOR_END,
            "disconnected_blocks_on_node0": depth,
            "old_tip": old_tip,
            "old_tip_restored": restored_tip is not None,
            "replacement_block": replacement,
            "replacement_tip_height": winning_height,
            "consensus_replacement_ms": replacement_ms,
            "tip_rpc_ms": rpc_ms,
            "live_seat_progress_ms": seats_progress_ms,
            "seat_heights_before": before,
            "seat_heights_after": after,
            "replay_through_replacement": replay,
            **cold_replay,
        }

    @staticmethod
    def replay_metrics(node):
        try:
            return node.getfm2regtestreplaymetrics()
        except JSONRPCException as error:
            if error.error["code"] != -32601:  # The predecessor lacks this RPC.
                raise
            return None

    @staticmethod
    def replay_delta(before, after):
        assert_equal([value is None for value in before], [value is None for value in after])
        if before[0] is None:
            assert all(value is None for value in before)
            return None
        return [
            {tracker: {key: end[tracker][key] - value for key, value in start[tracker].items()}
             for tracker in ("finality", "stake")}
            for start, end in zip(before, after)
        ]

    def exercise_history(self, n0, vault, account, checkpoint, withdrawal):
        measure = self.measure_heavier_branch if self.options.peer_fork else self.measure_tip_replacement
        short = measure(n0, "short", vault, account, checkpoint, withdrawal)
        self.log.info("Short-history fork measurements: %s", json.dumps(short, sort_keys=True))
        count = self.options.history_blocks
        self.log.info("Advance at least %d signed Modern PoS blocks on all four native B3 nodes", count)
        growth_start = n0.getblockcount()
        started = monotonic()
        while n0.getblockcount() < growth_start + count:
            remaining = growth_start + count - n0.getblockcount()
            self.mine_pos_blocks(min(remaining, 64), allow_overshoot=True, continuous=True)
            self.log.info("Modern PoS history reached B3 height %d", n0.getblockcount())
        actual_growth = n0.getblockcount() - growth_start
        growth_ms = round((monotonic() - started) * 1000, 3)
        long = measure(n0, "long", vault, account, checkpoint, withdrawal)
        self.log.info("Long-history fork measurements: %s", json.dumps(long, sort_keys=True))
        assert long["modern_pos_blocks"] - short["modern_pos_blocks"] >= count + 1

        paid_checkpoint, paid, deposit_height = self.exercise_replacement_branch(n0, vault, account, checkpoint, withdrawal, long)
        metrics = {
            "history_blocks_requested": count,
            "history_blocks_added": actual_growth,
            "history_growth_ms": growth_ms,
            "fork_samples": [short, long],
            "post_fork_deposit_height": deposit_height,
            "post_fork_checkpoint_height": paid_checkpoint["height"],
            "post_fork_payout_height": paid["paid"]["height"],
        }
        encoded = json.dumps(metrics, sort_keys=True)
        self.log.info("Native B3 history and shallow fork measurements: %s", encoded)
        if self.options.history_metrics is not None:
            self.options.history_metrics.write_text(encoded + "\n")
        return paid_checkpoint, paid

    def exercise_replacement_branch(self, n0, vault, account, checkpoint, withdrawal, fork):
        self.log.info("Exercise a new VaultV2 deposit, checkpoint and payout on the replacement branch")
        txid = self.broadcast_deposit(n0, account, vault["vault_id"])
        self.mine_pos_blocks(1, allow_overshoot=True)
        deposit_height = self.transaction_height(n0, txid, fork["height"] + 1)
        assert_equal(n0.getblockhash(fork["height"]), fork["replacement_block"])
        self.advance_finality_through(n0, deposit_height)
        balance = checkpoint["liabilities"] + DEPOSIT_ATOMS
        artifact = self.wait_for_checkpoint_proof(deposit_height, checkpoint["slot"] + 1, balance)
        sequence = checkpoint["sequence"] + 1
        proof = self.link_checkpoint(artifact, sequence, checkpoint["id"])
        funded = self.publish_checkpoint_v2(n0, proof, artifact, sequence)
        paid_checkpoint, paid = self.exercise_withdrawal(n0, account, {"txid": txid, "vout": 0}, funded, balance)
        assert paid["id"] != withdrawal["id"]
        for node in self.nodes:
            assert_equal(node.getfm2regtestwithdrawal(withdrawal["id"]), withdrawal)

        return paid_checkpoint, paid, deposit_height

    def check_checkpoint_recovery(self, n0, first, second):
        self.log.info("Disconnect and reconnect B3's above-pin settlement block")
        n0.invalidateblock(second["blockhash"])
        assert_equal(n0.getfm2regtestcheckpoint(), first)
        n0.reconsiderblock(second["blockhash"])
        assert_equal(n0.getfm2regtestcheckpoint(), second)

        self.log.info("Restart and reindex a B3 validator and recheck its settlement head")
        self.restart_node(0, extra_args=self.extra_args[0])
        assert_equal(n0.getfm2regtestcheckpoint(), second)
        self.restart_node(0, extra_args=[*self.extra_args[0], "-reindex"])
        self.wait_until(lambda: n0.getfm2regtestcheckpoint() == second, timeout=60)

    def check_withdrawal_recovery(self, n0, checkpoint, withdrawal):
        self.log.info("Restart and reindex a B3 node with the finalized payout")
        args = self.extra_args[0]
        if self.options.history_blocks is not None:
            # The validated history may have advanced well beyond wall time.
            args = [*args, f"-mocktime={self.mock_time}"]
            self.restart_node(0, extra_args=args)
        else:
            self.check_checkpoint_authority_restart(n0, args)
        assert_equal(n0.getfm2regtestcheckpoint(), checkpoint)
        assert_equal(n0.getfm2regtestwithdrawal(withdrawal["id"]), withdrawal)
        if self.options.history_blocks is None:
            self.restart_node(0, extra_args=[*args, "-reindex-chainstate"])
            self.wait_until(lambda: n0.getfm2regtestwithdrawal(withdrawal["id"]) == withdrawal, timeout=60)
            assert_equal(n0.getfm2regtestcheckpoint(), checkpoint)
        self.restart_node(0, extra_args=[*args, "-reindex"])
        self.wait_until(lambda: n0.getfm2regtestwithdrawal(withdrawal["id"]) == withdrawal, timeout=60)
        assert_equal(n0.getfm2regtestcheckpoint(), checkpoint)

    def check_checkpoint_authority_restart(self, node, args):
        auth_flag = "-b3fm2checkpointauth="
        auth, = [arg.removeprefix(auth_flag) for arg in args if arg.startswith(auth_flag)]
        base_args = [arg for arg in args if not arg.startswith(auth_flag)]
        wrong = bytes(x ^ 1 for x in bytes.fromhex(auth)).hex()
        record = node.chain_path / CHECKPOINT_AUTHORITY_FILE
        self.stop_node(0)
        assert_equal(record.read_text(), auth + "\n")

        def refuse_invalid_authorities(expected_msg):
            self.log.info("Refuse missing and changed checkpoint authorities before any database wipe")
            for reindex in ([], ["-reindex"], ["-reindex-chainstate"]):
                for config in (base_args, [*base_args, auth_flag + wrong]):
                    with node.assert_debug_log([], unexpected_msgs=["Wiping LevelDB"]):
                        node.assert_start_raises_init_error([*config, *reindex], expected_msg, ErrorMatch.PARTIAL_REGEX)

        refuse_invalid_authorities("requires the recorded -b3fm2checkpointauth")
        record.write_text("invalid\n")
        with node.assert_debug_log([], unexpected_msgs=["Wiping LevelDB"]):
            node.assert_start_raises_init_error(
                [*args, "-reindex"], "Invalid VaultV2 checkpoint authority record", ErrorMatch.PARTIAL_REGEX,
            )

        # Model a pre-upgrade datadir. Refusals must not create an authority record.
        record.unlink()
        refuse_invalid_authorities("requires its original -b3fm2checkpointauth")
        assert not record.exists()

        self.log.info("Recover the authority record from the validated pre-upgrade history")
        self.start_node(0, extra_args=args)
        assert_equal(record.read_text(), auth + "\n")

    def save_cold_dataset(self, n0, vault, account, checkpoint, withdrawal):
        destination = self.options.save_cold_dataset.resolve()
        authority_arg, = [arg for arg in self.extra_args[0] if arg.startswith("-b3fm2checkpointauth=")]
        status = n0.getfm2regtestchain(0, vault["base"]["hash"], NATIVE_DEPTH, 1)
        assert status["pin"]["height"] >= withdrawal["paid"]["height"]
        self.sync_blocks()
        metadata = {
            "version": 1,
            "chain": "regtest",
            "port_seed": self.options.port_seed,
            "mock_time": self.mock_time,
            "checkpoint_authority": authority_arg.split("=", 1)[1],
            "tip": status["tip"],
            "pin": status["pin"],
            "vault": vault,
            "account": account,
            "checkpoint": checkpoint,
            "withdrawal": withdrawal,
        }
        self.stop_nodes()
        incomplete = destination.with_name(destination.name + ".incomplete")
        incomplete.mkdir(mode=0o700)
        omitted = shutil.ignore_patterns("debug.log", "*.out", ".cookie", ".lock", "*.pid")
        for node in self.nodes:
            shutil.copytree(node.chain_path, incomplete / f"node{node.index}" / "regtest", ignore=omitted)
        shutil.copytree(self.work, incomplete / "flowmesh2", ignore=omitted)
        (incomplete / "dataset.json").write_text(json.dumps(metadata, sort_keys=True) + "\n")
        incomplete.rename(destination)
        self.log.info("Saved closed B3 regtest and FlowMesh fixture at height %d to %s", status["tip"]["height"], destination)

    def cold_copy_node(self, index, source, binaries, *, omit_undo=False):
        datadir = initialize_datadir(self.options.tmpdir, index, self.chain)
        ignore = shutil.ignore_patterns(DURABLE_UNDO_FILE.name) if omit_undo else None
        shutil.copytree(source, datadir / self.chain, ignore=ignore)
        return TestNode(
            index, datadir, chain=self.chain, rpchost=None, timewait=self.rpc_timeout,
            timeout_factor=self.options.timeout_factor, binaries=binaries, coverage_dir=self.options.coveragedir,
            cwd=self.options.tmpdir, extra_conf=["bind=127.0.0.1"], uses_wallet=True,
        )

    def measure_cold_start(self, node, args, label, expected):
        started = monotonic()
        node.start(extra_args=args.copy())
        node.wait_for_rpc_connection(poll_per_s=COLD_RPC_POLLS_PER_SECOND)
        rpc_ready = monotonic()
        assert_equal({"height": node.getblockcount(), "hash": node.getbestblockhash()}, expected["tip"])
        finality = node.getfinalitystatus()
        assert finality["active"] and finality["bootstrapped"], finality
        assert node.getstakinginfo()["active"] > 0
        chain = node.getfm2regtestchain(0, expected["vault"]["base"]["hash"], NATIVE_DEPTH, 1)
        assert_equal((chain["tip"], chain["pin"]), (expected["tip"], expected["pin"]))
        assert_equal(node.getfm2regtestcheckpoint(), expected["checkpoint"])
        receipt = node.getfm2regtestwithdrawal(expected["withdrawal"]["id"])
        assert_equal(receipt, expected["withdrawal"])
        counters = self.replay_metrics(node)
        assert_equal(counters["height"], expected["tip"]["height"])
        sample = {
            "rpc_ready_ms": round((rpc_ready - started) * 1000, 3),
            "state_ready_ms": round((monotonic() - started) * 1000, 3),
            "finality_state": {key: finality[key] for key in FINALITY_FIELDS},
            "counters": counters,
        }
        self.log.info("%s native B3 startup: %s", label, json.dumps(sample, sort_keys=True))
        return sample

    @staticmethod
    def check_restored_counters(counters, height):
        assert_equal(counters["durable_undo"]["loads"], 1)
        assert_equal(counters["durable_undo"]["restored_height"], height)
        assert_equal(counters["durable_undo"]["rejected"], 0)
        for tracker in ("finality", "stake"):
            assert_equal((counters[tracker]["blocks_read"], counters[tracker]["rebuilds"]), (0, 0))
        assert_equal(counters["vault"]["blocks_read"], 0)
        assert_equal(counters["auxiliary"], {key: 0 for key in ("bridge", "fn_seats", "legacy_checkpoints", "legacy_vault")})

    def prepare_cold_fork(self, n0, saved):
        depth = self.options.cold_fork_depth
        lose_quorum = self.options.quorum_loss_recovery
        if not lose_quorum and depth <= saved["tip"]["height"] - saved["pin"]["height"]:
            return saved["tip"]

        # The ordinary fork uses one voter on the discarded suffix, leaving
        # quorum on the replacement. The recovery drill fences two voters.
        self.log.info("Extend the saved tip by %d unfinalized PoS blocks before restarting", depth)
        producers = self.nodes[:2] if lose_quorum else self.nodes[1:2]
        self.mine_pos_blocks(depth, continuous=True, nodes=producers)
        self.sync_blocks()
        chain = n0.getfm2regtestchain(0, saved["vault"]["base"]["hash"], NATIVE_DEPTH, 1)
        assert_equal(chain["tip"]["height"], saved["tip"]["height"] + depth)
        assert_equal(chain["pin"], saved["pin"])
        if lose_quorum:
            last_eligible = chain["tip"]["height"] - FINALITY_CHECKPOINT_DEPTH
            checkpoint = last_eligible - (last_eligible - MODERN_START) % FINALITY_CHECKPOINT_INTERVAL
            assert checkpoint > saved["tip"]["height"]
            # Wait at a fixed clock for both real signer journals to record
            # the same mature vote before either node sees the replacement.
            self.start_pos(producers)
            try:
                self.wait_until(lambda: all(
                    node.getfinalityrecoveryinfo()["signer"].get("last_vote", {}).get("height") == checkpoint
                    for node in producers
                ), timeout=30, check_interval=0.05)
                assert_equal(n0.getblockcount(), chain["tip"]["height"])
                self.discarded_finality_votes = [node.getfinalityrecoveryinfo()["signer"]["last_vote"] for node in producers]
                assert_equal(*self.discarded_finality_votes)
                assert_equal(self.discarded_finality_votes[0]["hash"], n0.getblockhash(checkpoint))
            finally:
                self.stop_pos()
        n0.gettxoutsetinfo()
        self.stop_node(0)
        args = [arg for arg in self.extra_args[0] if not arg.startswith("-mocktime=")]
        args.append(f"-mocktime={self.mock_time}")
        expected = {**saved, "tip": chain["tip"]}
        sample = self.measure_cold_start(n0, args, "Extended fork tip restart", expected)
        self.check_restored_counters(sample["counters"], expected["tip"]["height"])
        self.connect_nodes(1, 0)
        self.sync_blocks()
        return chain["tip"]

    def rehearse_cold_finality_recovery(self, n0, saved, fork):
        n1 = self.nodes[1]
        common_height = fork["height"] - 1
        orphaned = []
        minority_vote = None

        def observe_lost_quorum():
            nonlocal orphaned, minority_vote
            orphaned = [node.getfinalityrecoveryinfo() for node in (n0, n1)]
            minority_vote = next((checkpoint for checkpoint in n0.getfinalitystatus().get("verified_checkpoints", [])
                                  if checkpoint["height"] >= fork["height"] and checkpoint["signer_count"] == 2), None)
            return minority_vote is not None and all(
                trial["signer"].get("blocked_on_orphan_vote", False) for trial in orphaned
            )

        self.log.info("Observe two fenced finality signers and a live chain without quorum")
        self.start_pos()
        try:
            self.wait_until(observe_lost_quorum, timeout=20, check_interval=0.05)
            assert_equal([trial["signer"]["last_vote"] for trial in orphaned], self.discarded_finality_votes)
            for trial in orphaned:
                signer = trial["signer"]
                lock = signer["lock"]
                assert signer["journal_open"] and signer["journal_present"] and not signer["permanent_error"], signer
                assert_equal({key: lock[key] for key in ("height", "hash", "digest")}, signer["last_vote"])
                assert_equal(lock["current_chain_hash"], n0.getblockhash(lock["height"]))
                assert lock["hash"] != lock["current_chain_hash"], lock
                assert not trial["operator_recovery"]["configured_for_wallet"], trial
            assert_equal((minority_vote["signer_count"], minority_vote["quorum_count"],
                          minority_vote["signed_weight"], minority_vote["quorum_weight"], minority_vote["quorum_reached"]),
                         (2, 3, 30, 67, False))
            before = n0.getblockcount()
            self.mine_pos_blocks(3, allow_overshoot=True, continuous=True)
            after = n0.getblockcount()
            assert after >= before + 3
            stall_pin = n0.getfinalitystatus()["pin"]
            # Compatible votes already cast on the common prefix can still
            # finalize it. The replacement suffix must stay above the pin.
            assert saved["pin"]["height"] <= stall_pin["height"] <= common_height, stall_pin
        finally:
            self.stop_pos()

        incident = orphaned[0]["signer"]["lock"]
        anchor_height = incident["height"] + FINALITY_CHECKPOINT_INTERVAL
        anchor_hash = n0.getblockhash(anchor_height)
        assert all(node.getblockhash(anchor_height) == anchor_hash for node in self.nodes)
        recovery_height = anchor_height + 20
        assert n0.getblockcount() < recovery_height
        domain = bytes.fromhex(n0.getfinalityset()["chain_domain"])
        manifest = {
            "version": 1,
            "chain_domain": domain[::-1].hex(),  # The set RPC uses wire order.
            "validator_key": orphaned[0]["validator_key"],
            "incident_height": incident["height"],
            "incident_block_hash": incident["hash"],
            "incident_epoch": incident["epoch"],
            "incident_signing_set_hash": incident["signing_set_hash"],
            "incident_successor_set_hash": incident["successor_set_hash"],
            "anchor_height": anchor_height,
            "anchor_block_hash": anchor_hash,
        }
        assert_raises_rpc_error(-8, "anchor hash does not match", n0.setfinalityrecovery, manifest, incident["hash"])
        wrong_incident = {**manifest, "incident_block_hash": incident["current_chain_hash"]}
        assert_raises_rpc_error(-4, "does not exactly match", n0.setfinalityrecovery, wrong_incident, anchor_hash)
        assert_equal(n0.setfinalityrecovery(manifest, anchor_hash), {
            "configured": True, "recovered": False, "state": "configured_for_next_startstaking", "journal_unchanged": True,
            "validator_key": manifest["validator_key"], "anchor_height": anchor_height, "anchor_block_hash": anchor_hash,
        })

        self.log.info("Verify the explicit regtest recovery remains pending at a shallow anchor")
        pending_message = "operator-trusted recovery pending: the trusted anchor is not yet buried"
        self.start_pos([n0])
        try:
            self.wait_until(lambda: pending_message in n0.getfinalityinfo()["signing"].get("last_error", ""),
                            timeout=20, check_interval=0.05)
            pending = n0.getfinalityrecoveryinfo()["signer"]
            assert_equal(pending["last_vote"], orphaned[0]["signer"]["last_vote"])
            assert_equal(pending["lock"], incident)
        finally:
            self.stop_pos()

        self.mine_pos_blocks(recovery_height - n0.getblockcount(), allow_overshoot=True, continuous=True, nodes=self.nodes[2:])
        self.sync_blocks()
        recovery_pin = n0.getfinalitystatus()["pin"]
        assert stall_pin["height"] <= recovery_pin["height"] <= common_height, recovery_pin
        self.log.info("Apply the operator-approved anchor on one signer, then wait for a quorum certificate")
        applied_message = (f"ancestry lock moved from orphaned checkpoint {incident['height']} {incident['hash']} "
                           f"to the trusted anchor {anchor_height} {anchor_hash}; the recorded vote at {incident['height']} remains unchanged")
        with n0.assert_debug_log([applied_message], timeout=20):
            self.start_pos([n0])
            try:
                self.wait_until(lambda: n0.getfinalityrecoveryinfo()["signer"].get("last_vote", {}).get("height", -1) > anchor_height,
                                timeout=20, check_interval=0.05)
                recovered = n0.getfinalityrecoveryinfo()["signer"]
                assert_equal(recovered["state"], "lock_matches_chain")
                assert_equal(recovered["last_vote"]["hash"], n0.getblockhash(recovered["last_vote"]["height"]))
            finally:
                self.stop_pos()
        assert_equal(n0.clearfinalityrecovery(), {"configured": False, "journal_unchanged": True, "startup_options_unchanged": True})
        self.advance_finality_through(n0, anchor_height + 1)
        finalized = n0.getfinalitystatus()["finalized"]
        assert_equal(finalized["epoch"], incident["epoch"])
        assert finalized["height"] > anchor_height, finalized

        # A later signable checkpoint lets the unapproved signer demonstrate
        # a new vote after accepting the normal on-chain certificate.
        self.mine_pos_blocks(FINALITY_CHECKPOINT_INTERVAL, allow_overshoot=True, continuous=True)
        self.start_pos()
        try:
            self.wait_until(lambda: n1.getfinalityrecoveryinfo()["signer"].get("last_vote", {}).get("height", -1) > finalized["height"],
                            timeout=20, check_interval=0.05)
            unapproved = n1.getfinalityrecoveryinfo()
            resumed = unapproved["signer"]
            assert not unapproved["operator_recovery"]["configured_for_wallet"], unapproved
            assert_equal(resumed["state"], "lock_matches_chain")
            assert_equal(resumed["last_vote"]["hash"], n1.getblockhash(resumed["last_vote"]["height"]))
            certificate = resumed["observed_finalized"]
            assert_equal((certificate["epoch"], certificate["signing_set_hash"]), (incident["epoch"], incident["signing_set_hash"]))
            assert certificate["included_at_height"] > certificate["height"] >= finalized["height"], certificate
        finally:
            self.stop_pos()
        return {
            "orphaned_signers": [trial["signer"] for trial in orphaned],
            "stalled_finality_pin": recovery_pin,
            "stalled_tip_heights": [before, after],
            "minority_vote": minority_vote,
            "operator_approved_manifest": manifest,
            "shallow_pending_last_vote": pending["last_vote"],
            "operator_recovered_last_vote": recovered["last_vote"],
            "first_finalized_after_recovery": finalized,
            "unapproved_signer_after_certificate": resumed,
        }

    def check_cold_invalidation(self, n0, args, expected):
        tip = expected["tip"]
        assert tip["height"] > expected["pin"]["height"]
        parent = {"height": tip["height"] - 1, "hash": n0.getblockhash(tip["height"] - 1)}
        before = self.replay_metrics(n0)["durable_undo"]["writes"]
        n0.invalidateblock(tip["hash"])
        assert_equal({"height": n0.getblockcount(), "hash": n0.getbestblockhash()}, parent)

        # Flush before using an RPC that may synchronize the VaultV2 index.
        n0.gettxoutsetinfo()
        writes = self.replay_metrics(n0)["durable_undo"]["writes"] - before
        assert_equal(writes, 1)
        self.stop_node(0)
        restored = self.measure_cold_start(n0, args, "Disconnect-only restart", {**expected, "tip": parent})
        self.check_restored_counters(restored["counters"], parent["height"])
        return {"disconnected_tip": tip, "snapshots_written_after_disconnect": writes, **restored}

    def shadow_state(self, node, expected, finality_state):
        utxo = node.gettxoutsetinfo("hash_serialized_3")
        assert_equal(utxo["bestblock"], expected["tip"]["hash"])
        staking = node.getstakinginfo()
        stake = {key: staking[key] for key in ("validator_key", "active_weight", "total_active_weight", "activation_depth")}
        stake.update({key: str(staking[key]) for key in ("active", "pending", "unconfirmed")})
        stake["stakes"] = [{**item, "amount": str(item["amount"])}
                           for item in sorted(staking["stakes"], key=lambda item: (item["txid"], item["vout"]))]
        receipts = [node.getfm2regtestwithdrawal(expected_receipt["id"])
                    for expected_receipt in (self.saved["withdrawal"], expected["withdrawal"])]
        assert_equal(receipts, [self.saved["withdrawal"], expected["withdrawal"]])
        return {
            "utxo_hash": utxo["hash_serialized_3"],
            "finality_state": finality_state,
            "stake": stake,
            "checkpoint": node.getfm2regtestcheckpoint(),
            "withdrawal_receipts": receipts,
        }

    def check_shadow_replay(self, shadow, args, expected, live_state, live_undo_sha256):
        path = shadow.chain_path / DURABLE_UNDO_FILE
        assert not path.exists()
        try:
            with shadow.assert_debug_log([f"Wiping LevelDB in {shadow.chain_path / 'chainstate'}"]):
                rebuilt = self.measure_cold_start(shadow, [*args, "-reindex-chainstate"], "Shadow chainstate replay", expected)
            assert_equal(rebuilt["counters"]["durable_undo"]["loads"], 0)
            assert_equal(self.shadow_state(shadow, expected, rebuilt["finality_state"]), live_state)
            shadow.stop_node()
            rebuilt_undo_sha256 = sha256(path.read_bytes()).hexdigest()

            orphan_tip = self.orphan_tip
            assert 0 < expected["tip"]["height"] - orphan_tip["height"] <= COLD_REORG_HORIZON
            shutil.copyfile(self.orphan_snapshot, path)
            with shadow.assert_debug_log(["replaying without durable undo (saved tip is outside the recent active chain)"]):
                offbranch = self.measure_cold_start(shadow, args, "Orphan snapshot fallback", expected)
            assert shadow.getblockhash(orphan_tip["height"]) != orphan_tip["hash"]
            undo = offbranch["counters"]["durable_undo"]
            assert_equal((undo["loads"], undo["rejected"]), (0, 1))
            assert offbranch["counters"]["finality"]["blocks_read"] > 0, offbranch
            assert_equal(self.shadow_state(shadow, expected, offbranch["finality_state"]), live_state)
            shadow.stop_node()
            fallback_undo_sha256 = sha256(path.read_bytes()).hexdigest()
        finally:
            if shadow.rpc_connected:
                shadow.stop_node()
        digests = {"live": live_undo_sha256, "reindexed": rebuilt_undo_sha256, "orphan_fallback": fallback_undo_sha256}
        self.log.info("Canonical durable undo SHA-256: %s", json.dumps(digests, sort_keys=True))
        assert_equal((rebuilt_undo_sha256, fallback_undo_sha256), (live_undo_sha256, live_undo_sha256))
        return {"verified_state": live_state, "undo_sha256": digests, "reindex": rebuilt, "orphan_snapshot": {"tip": orphan_tip, **offbranch}}

    def check_advanced_cold_state(self, n0, ancestor_snapshot, index, fork_tip_height, fork_writes, checkpoint, withdrawal):
        saved = self.saved
        chain = n0.getfm2regtestchain(0, saved["vault"]["base"]["hash"], NATIVE_DEPTH, 1)
        expected = {**saved, "tip": chain["tip"], "pin": chain["pin"], "checkpoint": checkpoint, "withdrawal": withdrawal}
        finality = n0.getfinalitystatus()
        finality_state = {key: finality[key] for key in FINALITY_FIELDS}
        n0.gettxoutsetinfo()
        writes = self.replay_metrics(n0)["durable_undo"]["writes"] - fork_writes
        assert writes > 0, "No new durable undo file after the replacement branch payout"
        args = [arg for arg in self.extra_args[0] if not arg.startswith("-mocktime=")]
        args.append(f"-mocktime={self.mock_time}")
        self.stop_node(0)
        clone = self.cold_copy_node(index, n0.chain_path, self.get_binaries())
        shutil.copyfile(ancestor_snapshot, clone.chain_path / DURABLE_UNDO_FILE)
        if self.options.shadow_replay:
            shadow = self.cold_copy_node(index + 1, n0.chain_path, self.get_binaries(), omit_undo=True)
            undo_sha256 = sha256((n0.chain_path / DURABLE_UNDO_FILE).read_bytes()).hexdigest()
        latest = self.measure_cold_start(n0, args, "Post-payout restart", expected)
        self.check_restored_counters(latest["counters"], expected["tip"]["height"])
        assert_equal(latest["finality_state"], finality_state)
        old_withdrawal = saved["withdrawal"]
        assert_equal(n0.getfm2regtestwithdrawal(old_withdrawal["id"]), old_withdrawal)
        assert_equal(self.replay_metrics(n0), latest["counters"])

        try:
            ancestor = self.measure_cold_start(clone, args, "Active ancestor catch-up", expected)
            counters = ancestor["counters"]
            assert_equal(ancestor["finality_state"], finality_state)
            assert_equal(clone.getfm2regtestwithdrawal(old_withdrawal["id"]), old_withdrawal)
            undo = counters["durable_undo"]
            assert_equal((undo["loads"], undo["rejected"], undo["restored_height"]), (1, 0, fork_tip_height))
            suffix = expected["tip"]["height"] - fork_tip_height
            assert 0 < counters["finality"]["blocks_read"] <= suffix, ancestor
            assert 0 < counters["vault"]["blocks_read"] <= suffix, ancestor
            for tracker in ("finality", "stake"):
                assert_equal(counters[tracker]["rebuilds"], 0)
                assert counters[tracker]["blocks_read"] <= suffix, ancestor
            assert_equal(counters["auxiliary"], {key: suffix for key in ("bridge", "fn_seats", "legacy_checkpoints", "legacy_vault")})
        finally:
            if clone.rpc_connected:
                clone.stop_node()
        measurements = {
            "post_payout_restart": {"snapshots_written_since_first_fork": writes, **latest},
            "active_ancestor_restart": {"active_suffix_blocks": suffix, **ancestor},
        }
        if self.options.shadow_replay:
            state = self.shadow_state(n0, expected, latest["finality_state"])
            measurements["shadow_replay"] = self.check_shadow_replay(shadow, args, expected, state, undo_sha256)
        if self.options.cold_invalidate:
            measurements["disconnect_only_restart"] = self.check_cold_invalidation(n0, args, expected)
        return measurements

    def run_cold_test(self):
        n0 = self.nodes[0]
        saved = self.saved
        self.fingerprints = json.loads(self.pins.read_text())
        self.asset_id = json.loads(self.genesis.read_text())["assets"]["B3"]
        extra_index = self.num_nodes + NUM_SEATS  # Leave the FlowMesh ports free.
        baseline = self.cold_copy_node(
            extra_index, self.dataset / "node0" / self.chain,
            self.get_binaries(self.options.cold_baseline_bindir.resolve()),
        )
        try:
            predecessor = self.measure_cold_start(baseline, self.cold_args, "Predecessor", saved)
            for tracker in ("finality", "stake"):
                assert predecessor["counters"][tracker]["blocks_read"] > 0, predecessor
        finally:
            if baseline.rpc_connected:
                baseline.stop_node()

        args = self.extra_args[0]
        seed = self.measure_cold_start(n0, args, "First upgrade", saved)
        assert_equal(seed["counters"]["durable_undo"]["loads"], 0)
        for tracker in ("finality", "stake"):
            assert seed["counters"][tracker]["blocks_read"] > 0, seed
        n0.gettxoutsetinfo()
        self.stop_node(0)
        assert (n0.chain_path / DURABLE_UNDO_FILE).is_file()

        corrupt = None
        if self.options.cold_corrupt:
            corrupt_node = self.cold_copy_node(extra_index + 1, n0.chain_path, self.get_binaries())
            with (corrupt_node.chain_path / DURABLE_UNDO_FILE).open("r+b") as file:
                file.seek(-1, 2)
                last = file.read(1)
                file.seek(-1, 2)
                file.write(bytes([last[0] ^ 1]))
            try:
                corrupt = self.measure_cold_start(corrupt_node, args, "Corrupt snapshot fallback", saved)
                assert_equal(corrupt["counters"]["durable_undo"]["loads"], 0)
                assert corrupt["counters"]["durable_undo"]["rejected"] > 0, corrupt
                for tracker in ("finality", "stake", "vault"):
                    assert corrupt["counters"][tracker]["blocks_read"] > 0, corrupt
            finally:
                if corrupt_node.rpc_connected:
                    corrupt_node.stop_node()

        clean = self.measure_cold_start(n0, args, "Clean restart", saved)
        self.check_restored_counters(clean["counters"], saved["tip"]["height"])
        n0.gettxoutsetinfo()
        n0.kill_process()
        crashed = self.measure_cold_start(n0, args, "Restart after process termination", saved)
        self.check_restored_counters(crashed["counters"], saved["tip"]["height"])
        for sample in (seed, clean, crashed, corrupt):
            if sample is not None:
                assert_equal(sample["finality_state"], predecessor["finality_state"])

        for index in range(1, self.num_nodes):
            self.start_node(index, extra_args=self.extra_args[index])
            self.connect_nodes(index, index - 1)
        self.sync_blocks()
        restored_tip = self.prepare_cold_fork(n0, saved)
        if self.options.shadow_replay:
            self.orphan_tip = restored_tip
            self.orphan_snapshot = Path(self.options.tmpdir) / "orphan-undo.dat"
            shutil.copyfile(n0.chain_path / DURABLE_UNDO_FILE, self.orphan_snapshot)
        vault, account, checkpoint, withdrawal = (saved[key] for key in ("vault", "account", "checkpoint", "withdrawal"))
        recovery = {}
        try:
            ready = {seat: self.start_seat(seat) for seat in range(NUM_SEATS)}
            for seat, path in ready.items():
                assert_equal(self.read_ready(seat, path)["restart"], True)
            self.wait_for_height(3)
            for seat in self.seats:
                assert self.check_balance(self.account_state(seat, account), checkpoint["liabilities"])
            fork = self.measure_heavier_branch(n0, "first restored", vault, account, checkpoint, withdrawal,
                                               restored_tip=restored_tip)
            self.log.info("First restored fork measurements: %s", json.dumps(fork, sort_keys=True))
            ancestor_snapshot = Path(self.options.tmpdir) / "ancestor-undo.dat"
            n0.gettxoutsetinfo()
            shutil.copyfile(n0.chain_path / DURABLE_UNDO_FILE, ancestor_snapshot)
            fork_writes = self.replay_metrics(n0)["durable_undo"]["writes"]
            if self.options.quorum_loss_recovery:
                recovery["quorum_loss_recovery"] = self.rehearse_cold_finality_recovery(n0, saved, fork)
            new_checkpoint, new_withdrawal, deposit_height = self.exercise_replacement_branch(
                n0, vault, account, checkpoint, withdrawal, fork,
            )
            for seat in list(self.seats):
                assert_equal(self.stop_seat(seat), 0)
        finally:
            for seat in list(self.seats):
                self.stop_seat(seat)
        post_payout = self.check_advanced_cold_state(
            n0, ancestor_snapshot, extra_index + 2, fork["replacement_tip_height"], fork_writes, new_checkpoint, new_withdrawal,
        )
        metrics = {
            "saved_tip": saved["tip"],
            "previous_finality_pin": saved["pin"],
            "startup_rpc_poll_interval_ms": 1000 / COLD_RPC_POLLS_PER_SECOND,
            "predecessor": predecessor,
            "upgrade_replay": seed,
            "clean_restart": clean,
            "corrupt_recovery": corrupt,
            "restart_after_process_termination": crashed,
            "first_restored_fork": fork,
            "post_fork_deposit_height": deposit_height,
            "post_fork_checkpoint_height": new_checkpoint["height"],
            "post_fork_payout_height": new_withdrawal["paid"]["height"],
            **recovery,
            **post_payout,
        }
        encoded = json.dumps(metrics, sort_keys=True)
        self.log.info("Native B3 cold-start and custody measurements: %s", encoded)
        if self.options.cold_metrics is not None:
            self.options.cold_metrics.write_text(encoded + "\n")


if __name__ == "__main__":
    FlowMesh2NativeRegtestTest(__file__).main()
