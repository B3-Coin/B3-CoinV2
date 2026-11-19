#!/usr/bin/env python3
# Copyright (c) 2026 The B3Coin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Exercise FlowMesh V2 vault deposits and settlement on native B3 regtest."""

import json
import subprocess
from decimal import Decimal
from pathlib import Path

from feature_flowmesh_release import A2, A3, B3_ARGS, CORRIDOR_END, FlowMeshReleaseTest
from test_framework.messages import CTransaction, CTxOut, tx_from_hex
from test_framework.test_framework import SkipTest
from test_framework.util import assert_equal, p2p_port, rpc_port


NATIVE_DEPTH = 2  # Less than the fixture's finality checkpoint depth (3).
DEPOSIT_ATOMS = 2_000_000_000
NUM_SEATS = 4
FM2_TOOLS = ("fm2d", "fm2-keygen", "fm2-cli")
CHECKPOINT_LINK_BYTES = 8 + 32  # sequence and previous checkpoint hash
SLOT_HEADER_BYTES = 366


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

    def skip_test_if_missing_module(self):
        super().skip_test_if_missing_module()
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

    def check_balance(self, state):
        if state["status"] == "UNKNOWN":
            return False
        assert_equal(state["status"], "FOUND")
        assert_equal(state["verified"], True)
        assert_equal(state["leaf"]["balances"], [{
            "asset": "B3", "asset_id": self.asset_id, "available": DEPOSIT_ATOMS, "reserved": 0,
        }])
        return True

    def setup_b3_finality(self):
        n0 = self.nodes[0]
        self.set_chain_time(self.mock_time)
        self.mine_corridor(101)
        for node in self.nodes[1:]:
            n0.sendtoaddress(node.get_deterministic_priv_key().address, 120)
        self.synchronize_mempools()
        self.mine_corridor(1)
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
        self.checkpoint_output = self.work / "checkpoint.json"
        for args in self.extra_args:
            args.append(f"-b3fm2checkpointauth={pins[0]}")
        self.stop_nodes()
        self.start_nodes(extra_args=self.extra_args)
        for i in range(self.num_nodes - 1):
            self.connect_nodes(i + 1, i)
        self.sync_all()

    def run_test(self):
        self.work = Path(self.options.tmpdir) / "flowmesh2"
        self.work.mkdir()
        self.keys = self.work / "keys"
        self.genesis = self.keys / "genesis.json"
        self.pins = self.work / "pins.json"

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
        try:
            deposit_height = self.exercise_deposit(n0, vault, account)
            if self.options.settlement:
                checkpoints = self.exercise_settlement(n0, deposit_height, account, vault["vault_id"])
            for seat in list(self.seats):
                assert_equal(self.stop_seat(seat), 0)
        finally:
            for seat in list(self.seats):
                self.stop_seat(seat)
        if checkpoints is not None:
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
            self.mine_pos_blocks(1)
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
        return height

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
        self.mine_pos_blocks(1)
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
        self.mine_pos_blocks(1)
        second_deposit_height = self.transaction_height(n0, txid, start)
        for _ in range(20):
            status = n0.getfm2regtestchain(0, n0.getblockhash(0), NATIVE_DEPTH, 1)
            if status["pin"] and status["pin"]["height"] >= second_deposit_height:
                break
            self.mine_pos_blocks(1)
        else:
            raise AssertionError(f"B3 finality did not reach the second deposit at {second_deposit_height}")
        assert_equal(n0.getfm2regtestcheckpoint(), first)
        next_artifact = self.wait_for_checkpoint_proof(second_deposit_height, first["slot"] + 1, 2 * DEPOSIT_ATOMS)
        wrong_parent = self.link_checkpoint(next_artifact, 2, "00" * 32)
        self.assert_checkpoint_rejected(n0, wrong_parent, "sequence", "parent")
        next_proof = self.link_checkpoint(next_artifact, 2, first["id"])
        second = self.publish_checkpoint_v2(n0, next_proof, next_artifact, 2)
        return first, second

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


if __name__ == "__main__":
    FlowMesh2NativeRegtestTest(__file__).main()
