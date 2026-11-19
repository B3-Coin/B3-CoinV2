#!/usr/bin/env python3
# Copyright (c) 2026 The B3Coin Core developers
# Distributed under the MIT software license, see the accompanying
# file COPYING or http://www.opensource.org/licenses/mit-license.php.
"""Fund a FlowMesh V2 account from a real native B3 vault output on regtest."""

import json
import subprocess
from decimal import Decimal
from pathlib import Path

from feature_flowmesh_release import A2, B3_ARGS, CORRIDOR_END, FlowMeshReleaseTest
from test_framework.messages import CTransaction, CTxOut, tx_from_hex
from test_framework.test_framework import SkipTest
from test_framework.util import assert_equal, p2p_port, rpc_port


NATIVE_DEPTH = 2  # Less than the fixture's finality checkpoint depth (3).
DEPOSIT_ATOMS = 2_000_000_000
NUM_SEATS = 4
FM2_TOOLS = ("fm2d", "fm2-keygen", "fm2-cli")


class FlowMesh2NativeRegtestTest(FlowMeshReleaseTest):
    def set_test_params(self):
        super().set_test_params()
        self.extra_args = [B3_ARGS.copy() for _ in range(self.num_nodes)]
        self.seats = {}
        self.fingerprints = {}

    def add_options(self, parser):
        parser.add_argument("--fm2bindir", type=Path,
                            help="directory containing fm2d, fm2-keygen and fm2-cli (default: the configured build's bin directory)")

    def skip_test_if_missing_module(self):
        super().skip_test_if_missing_module()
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
            self.seats[seat] = subprocess.Popen([
                self.fm2_path("fm2d"), "--datadir", datadir, "--genesis", self.genesis,
                "--seat", str(seat), "--keys", self.keys / f"seat{seat}",
                "--b3-rpc-port", str(rpc_port(seat)), "--b3-cookie", self.nodes[seat].chain_path / ".cookie",
                "--b3-depth", str(NATIVE_DEPTH), "--heartbeat-ms", "500", "--log", "both",
            ], stdout=log, stderr=subprocess.STDOUT)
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

    def run_test(self):
        self.work = Path(self.options.tmpdir) / "flowmesh2"
        self.work.mkdir()
        self.keys = self.work / "keys"
        self.genesis = self.keys / "genesis.json"
        self.pins = self.work / "pins.json"

        self.log.info("Fund four B3 validators and activate modern PoS")
        self.setup_b3_finality()
        n0 = self.nodes[0]
        vault = n0.getfm2regtestvault()
        assert_equal(vault["base"], {"height": 0, "hash": n0.getblockhash(0)})
        self.run_fm2(
            "fm2-keygen", "--out", self.keys, "--seats", NUM_SEATS,
            "--mesh-port-base", p2p_port(self.num_nodes), "--api-port-base", rpc_port(self.num_nodes),
            "--b3-genesis", vault["base"]["hash"], "--b3-vault", vault["vault_id"],
        )
        self.asset_id = json.loads(self.genesis.read_text())["assets"]["B3"]
        account = self.cli("keygen")["account"]

        try:
            self.exercise_deposit(n0, vault, account)
        finally:
            for seat in list(self.seats):
                self.stop_seat(seat)

    def exercise_deposit(self, n0, vault, account):
        ready = {seat: self.start_seat(seat) for seat in range(NUM_SEATS)}
        for seat, path in ready.items():
            assert_equal(self.read_ready(seat, path)["restart"], False)
        self.wait_for_height(3)

        self.log.info("Broadcast a wallet-funded native B3 vault deposit")
        deposit = n0.getfm2regtestvault(account, DEPOSIT_ATOMS)
        assert_equal(deposit["vault_id"], vault["vault_id"])
        script = bytes.fromhex(deposit["script_pub_key"])
        tx = CTransaction()
        tx.vout = [CTxOut(DEPOSIT_ATOMS, script)]
        funded = n0.fundrawtransaction(tx.serialize_without_witness().hex(), {"changePosition": 1}, False)
        signed = n0.signrawtransactionwithwallet(funded["hex"])
        assert_equal(signed["complete"], True)
        output = tx_from_hex(signed["hex"]).vout[0]
        assert_equal((output.nValue, output.scriptPubKey), (DEPOSIT_ATOMS, script))
        txid = n0.sendrawtransaction(signed["hex"])
        self.synchronize_mempools()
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
        for seat in list(self.seats):
            assert_equal(self.stop_seat(seat), 0)


if __name__ == "__main__":
    FlowMesh2NativeRegtestTest(__file__).main()
