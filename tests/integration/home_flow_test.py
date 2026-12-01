"""Real encrypted tracker, two donor TUIs, Segment engines and hosted chat.

Requires one actual small planner-supported checkpoint (not a mock engine).
This loopback integration gate is not a physical LAN or native-platform test.
"""
import argparse
import codecs
import fcntl
import json
import hashlib
import math
import os
from pathlib import Path
import pty
import re
import select
import signal
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import termios
import time

ROOT = Path(__file__).resolve().parents[2]


class TerminalText:
    """PTY reads are byte fragments, not UTF-8 characters or output lines."""
    def __init__(self):
        self.text = ""
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")

    def feed(self, data):
        self.text = (self.text + self.decoder.decode(data))[-200000:]


def checkpoint_files(root):
    return [p for p in root.rglob("*") if p.suffix in (".safetensors", ".gguf")]


def hosted_turn_complete(text):
    # cmd_chat prints timing, transport and final newline in separate calls.
    # A metric prefix is not completion, even on a fast tiny checkpoint.
    # TUI -> editor termios transitions can leave ONLCR active around an
    # already CRLF-terminated stats line on Darwin: CR CR LF is still ONE
    # complete line. A CR without the final LF must remain incomplete.
    return re.search(r"host prefill [^\r\n]* · [1-9][0-9]* generated tokens[^\r\n]* · hosted stream · no local checkpoint(?:\x1b\[[0-9;]*m)*\r*\n", text) is not None


def current_frame(terminal):
    # Historical frames can legitimately say stale while a new selection's
    # refresh is in flight. Assertions about the visible plan use the latest.
    return terminal.text.rsplit("\x1b[H", 1)[-1]


def approval_frame_ready(terminal, model, repeat=False):
    # ui_present emits the footer and final SGR reset only after all rows.
    # A PTY read can stop after the pending heading but before the choices.
    # Never act on a previous offer, or on a partially drawn new frame.
    frame = current_frame(terminal)
    return (frame.endswith("\x1b[0m") and
            "Waiting for your approval" in frame and
            f"Model: {model} (" in frame and
            "Accept this request" in frame and "Decline" in frame and
            "Enter confirm" in frame and
            (not repeat or "Allow repeat loads for 1 hour" in frame))


def assert_stage_record(path, stages=2, expected_source=2):
    record = path.read_bytes()
    assert record[:8] == b"LMB-CAL5", "workload-bound record was not written"
    assert hashlib.sha256(record[:-32]).digest() == record[-32:], "record checksum mismatch"
    # Two Segment ranges, or no complete link chain for Hybrid accelerators.
    link_count = stages
    extension = 20 + 36 * link_count
    workload_nodes = struct.unpack_from("<I", record, len(record)-36)[0]
    assert 0 < workload_nodes <= 32
    source_at = len(record) - 32 - (4 + 52 * workload_nodes) - extension - 4
    source = struct.unpack_from("<I", record, source_at)[0]
    assert source == expected_source, "measurement has the wrong probe/session source"
    preparation, prepared_at, actual_links = struct.unpack_from("<ddI", record, source_at + 4)
    assert actual_links == link_count, "actual Edge-to-Segment links were not observed"
    assert math.isfinite(preparation) and 0 < preparation <= 86400, preparation
    assert 0 < prepared_at <= time.time(), prepared_at
    for i in range(link_count):
        samples, p50, maximum, rate, measured_at = struct.unpack_from("<Idddd", record, source_at + 24 + 36 * i)
        assert samples == 3 and 0 < p50 <= maximum and rate > 0 and measured_at > 0
    offset = source_at - stages * 8 - 4
    assert offset >= 8 and struct.unpack_from("<I", record, offset)[0] == stages, \
        "the complete approved stage profile did not reach the calibration store"
    values = struct.unpack_from("<" + "d" * stages, record, offset + 4)
    assert all(math.isfinite(value) and value > 0 for value in values), values
    return struct.unpack_from("<I", record, offset - 12)[0]  # observed turns under this exact key


def main():
    global ROOT
    parser = argparse.ArgumentParser()
    parser.add_argument("--runtime-dir", type=Path, default=ROOT,
                        help="directory containing the installed household binaries; no source tree fallback")
    parser.add_argument("--models-dir", required=True)
    parser.add_argument("--expect-disjoint-plans", action="store_true",
                        help="verify two simultaneous household chats using different approved compute donors")
    parser.add_argument("--expect-quick-calibration", action="store_true",
                        help="request the optional 8-token probe through the TUI and verify its saved measurement")
    parser.add_argument("--donor-ram-gb", type=float, default=0.5)
    parser.add_argument("--context", type=int, default=128,
                        help="approved context, including the actual family chat template")
    parser.add_argument("--expect-greedy", action="store_true")
    parser.add_argument("--repeat-cached", action="store_true",
                        help="run a separately approved second plan; verify shared weight reuse and source byte counters")
    parser.add_argument("--clear-cached", action="store_true",
                        help="after reuse, clear weights from the donor workspace and verify an approved cold restart")
    parser.add_argument("--expect-metrics", action="store_true",
                        help="require versioned generation timings through Hosted into the TUI")
    parser.add_argument("--expect-gguf-block-layout", action="store_true",
                        help="GGUF fixture: one header block and one assigned-layer block per worker")
    parser.add_argument("--expect-hybrid", action="store_true",
                        help="approve a full resident coordinator and an authenticated expert accelerator")
    parser.add_argument("--expect-hybrid-fanout", action="store_true",
                        help="copy a small OLMoE fixture with top-k=4 and verify three remote experts per round")
    parser.add_argument("--expect-calibration", action="store_true",
                        help="require saved real timings, matching catalogue speed and changed-context invalidation")
    parser.add_argument("--expect-no-fit", action="store_true",
                        help="verify insufficient-memory admission, without starting engines")
    parser.add_argument("--expect-selected-no-fit", "--expect-unused-donor", dest="expect_unused_donor", action="store_true",
                        help="select a donor below the process floor; refuse without silently excluding it")
    parser.add_argument("--kill-donor", action="store_true",
                        help="kill a donor TUI after generation; assert engines and leases are released")
    parser.add_argument("--crash-requester", action="store_true",
                        help="resident contract: lose the chatter, retain weights beyond the control lease, reconnect")
    parser.add_argument("--expect-draft-head", action="store_true",
                        help="LUMABRI_DRAFTS is on and the checkpoint carries a draft head: the Edge host "
                             "loads it and decode rounds carry its proposals")
    parser.add_argument("--resident-default", action="store_true",
                        help="exercise resident household without setting a resident environment flag")
    parser.add_argument("--stall-preparation-ui", action="store_true",
                        help="stop reading requester output beyond the lease interval")
    parser.add_argument("--prepare-timeout", type=int, default=180,
                        help="bounded indexing/loading deadline for a large-checkpoint diagnostic (max 3600 seconds)")
    parser.add_argument("--io-timeout-ms", type=int, default=10000,
                        help="test transport deadline; use the production 300000 ms for large CPU checkpoints")
    args = parser.parse_args()
    if args.expect_hybrid_fanout and not args.expect_hybrid:
        parser.error("--expect-hybrid-fanout requires --expect-hybrid")
    if not 30 <= args.prepare_timeout <= 3600:
        parser.error("--prepare-timeout must be between 30 and 3600 seconds")
    if not 1000 <= args.io_timeout_ms <= 600000:
        parser.error("--io-timeout-ms must be between 1000 and 600000")
    resident = args.resident_default or os.environ.get("LUMABRI_RESIDENT_REQUIRED") == "1"
    if args.expect_hybrid and not resident:
        parser.error("--expect-hybrid requires resident weights")
    if resident and args.repeat_cached:
        parser.error("resident weights persist in RAM; --repeat-cached exercises the legacy disk cache")
    if args.crash_requester and (not resident or args.kill_donor or args.repeat_cached):
        parser.error("--crash-requester requires the resident path and no other termination mode")
    if args.expect_quick_calibration and any((args.expect_disjoint_plans, args.repeat_cached,
        args.expect_no_fit, args.expect_unused_donor, args.kill_donor,
        args.expect_calibration, args.expect_metrics, args.expect_greedy)):
        parser.error("--expect-quick-calibration is a separate measurement test")
    if args.expect_disjoint_plans and any((args.repeat_cached, args.expect_no_fit,
        args.expect_unused_donor, args.kill_donor, args.expect_calibration,
        args.expect_metrics, args.expect_greedy)):
        parser.error("--expect-disjoint-plans is a separate concurrency test")
    if args.clear_cached and not args.repeat_cached:
        parser.error("--clear-cached requires --repeat-cached")
    if args.expect_unused_donor and (args.repeat_cached or args.expect_no_fit or
                                    args.kill_donor or args.expect_calibration):
        parser.error("--expect-unused-donor is a separate single-session admission test")
    ROOT = args.runtime_dir.resolve(strict=True)
    for binary in ("lumabri", "tracker", "maintainer", "segment_node", "segment_chat"):
        if not (ROOT / binary).is_file() or not os.access(ROOT / binary, os.X_OK):
            parser.error(f"missing executable in runtime directory: {binary}")
    if args.repeat_cached and (args.kill_donor or args.expect_no_fit):
        parser.error("--repeat-cached requires a normal completed first session")
    if args.expect_calibration and (args.kill_donor or args.expect_no_fit):
        parser.error("--expect-calibration requires a normally completed session")
    if args.repeat_cached and not (ROOT / "swarm_probe").is_file():
        parser.error("build swarm_probe before running --repeat-cached")
    tmp = Path(tempfile.mkdtemp(prefix="lumabri-home-flow-"))
    if args.expect_hybrid_fanout:
        # Mutate only a private test fixture, never a user's checkpoint.
        # Shape/weights are unchanged; this is not the source fixture's token oracle.
        sources = sorted(Path(args.models_dir).glob("*/config.json"))
        if len(sources) != 1:
            parser.error("fanout requires exactly one small OLMoE test fixture")
        cfg = json.loads(sources[0].read_text())
        size = sum(p.stat().st_size for p in sources[0].parent.rglob("*") if p.is_file())
        if cfg.get("model_type") != "olmoe" or cfg.get("num_experts", 0) < 4 or size > 16 * 1024**2:
            parser.error("fanout accepts only an OLMoE test fixture up to 16 MiB with >=4 experts")
        target = tmp / "fanout-models" / sources[0].parent.name
        shutil.copytree(sources[0].parent, target)
        cfg["num_experts_per_tok"] = 4
        (target / "config.json").write_text(json.dumps(cfg, indent=2) + "\n")
        args.models_dir = str(target.parent)
    children, terminals = [], []
    print(f"Household test logs: {tmp}", flush=True)
    # Reserve and pass the actual listener, exactly as the household launcher
    # does. Closing a port probe before exec races other ephemeral sockets
    # (observed on the second native macOS run: EADDRINUSE).
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(64)
    port = listener.getsockname()[1]
    unreachable_socket = None
    addr = f"127.0.0.1:{port}"
    # Each simulated computer has its own endpoint namespace, just as it
    # would have its own IP on a physical LAN. Reusing one loopback endpoint
    # for two different donor identities must (correctly) fail persistent
    # TOFU authentication; do not erase known_hosts to make a repeat pass.
    service_base = 12000 + (port % 120) * 160
    service_slots = {"donor-a": 1, "donor-b": 2, "reject": 3,
                     "chatter": 4, "chatter-repeat": 5, "chatter-parallel": 6}

    def env(name):
        home = tmp / name
        home.mkdir(exist_ok=True)
        settings = home / ".lumabri" / "home.conf"
        if not settings.exists():
            settings.parent.mkdir(exist_ok=True)
            ram = 0.1 if args.expect_unused_donor and name == "donor-b" else args.donor_ram_gb
            settings.write_text(f"tracker={addr}\ntoken=household-test\nmodels={Path(args.models_dir).resolve()}\nram={ram}\n")
            settings.chmod(0o600)
        result = {**os.environ, "HOME": str(home), "LUMABRI_ENCRYPT": "1",
                "LUMABRI_HOME_HYBRID": "1" if args.expect_hybrid else "0",
                # The default product path is resident. Keep legacy cache
                # regressions explicit; resident tests exercise the TUI too.
                "LUMABRI_RESIDENT_REQUIRED": "1" if resident else "0",
                # This harness explicitly tests the original foreground
                # lifetime, including terminal-death cleanup. The service
                # lifecycle has its own real-model integration mode.
                "LUMABRI_HOME_FOREGROUND": "1",
                "LUMABRI_HOME_PORT_BASE": str(service_base + 16 * service_slots.get(name, 0)),
                "LUMABRI_PEER_KEY": str(home / "peer.key"),
                "LUMABRI_KNOWN_HOSTS": str(home / "known.hosts"),
                "LUMABRI_TOKEN": "household-test", "LUMABRI_NO_DISK_PROBE": "1",
                # An inherited preference must not override CPU-only approval.
                "LUMABRI_ENGINE_BACKEND": "cuda",
                "LUMABRI_RAM_RESERVE_MB": "256", "LUMABRI_IO_TIMEOUT_MS": str(args.io_timeout_ms),
                "OMP_NUM_THREADS": "2", "COLI_NO_OMP_TUNE": "1", "PIN": "off"}
        if args.resident_default:
            result.pop("LUMABRI_RESIDENT_REQUIRED", None)
        if args.expect_hybrid_fanout:
            result["LUMABRI_HOME_HYBRID_POLICY"] = "split"
            result["LUMABRI_HOME_HYBRID_REMOTE_EXPERTS"] = "3"
        # Reopened donor restores the saved key rather than relying on the
        # shell that launched it. Other peers exercise an inherited key.
        if name == "donor-a":
            result.pop("LUMABRI_TOKEN", None)
        return result

    class Terminal(TerminalText):
        def __init__(self, name, argv, environment_name=None):
            super().__init__()
            self.name = name
            self.master, slave = pty.openpty()
            fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack("HHHH", 35, 140, 0, 0))
            self.log = open(tmp / f"{name}.terminal.log", "wb")
            self.p = subprocess.Popen(argv, cwd=ROOT, env=env(environment_name or name),
                                      stdin=slave, stdout=slave, stderr=slave)
            os.close(slave)
            terminals.append(self)
            children.append(self.p)

        def drain(self):
            while select.select([self.master], [], [], 0)[0]:
                try:
                    data = os.read(self.master, 65536)
                except OSError:
                    break
                if not data:
                    break
                self.log.write(data); self.log.flush()
                self.feed(data)

        def send(self, keys):
            os.write(self.master, keys.encode())

        def has(self, text):
            self.drain()
            return text in self.text

    def until(check, seconds=30, message="condition timed out"):
        deadline = time.monotonic() + seconds
        while time.monotonic() < deadline:
            for t in terminals:
                t.drain()
            if check():
                return
            time.sleep(.05)
        raise AssertionError(message)

    def engines_started(name):
        return any((tmp / name).rglob("cache"))

    def source_stats(chat):
        # Source counters are published every ten seconds. Wait for a fresh
        # heartbeat after generation; a startup counter of zero proves nothing.
        model = re.search(r"home-[0-9a-f]{12}-[0-9a-f]{12}-[A-Za-z0-9_-]+", chat.text)
        assert model, "chat did not identify its model session"
        time.sleep(11)
        p = subprocess.run(["./swarm_probe", "--tracker", addr, "--model", model.group()],
                           cwd=ROOT, env=env("observer"), capture_output=True, text=True, timeout=15)
        assert p.returncode == 0, p.stderr
        sources = [row for row in json.loads(p.stdout)["peers"] if row["name"].startswith("home-source-")]
        assert len(sources) == 1 and sources[0]["age_s"] <= 11, sources
        return sources[0]["storage"]

    def cached_weights():
        result = {}
        for name in ("donor-a", "donor-b"):
            home = tmp / name / ".lumabri/home"
            mirrors = list((home / "mirrors").glob("*/cache"))
            assert len(mirrors) == 1 and re.fullmatch(r"[a-z0-9_]+", mirrors[0].parent.name), mirrors
            chunks = {str(p.relative_to(home / "cas")): p.stat().st_ino
                      for p in (home / "cas").glob("*/*") if re.fullmatch(r"[0-9a-f]{64}", p.name)}
            assert chunks, f"{name} did not retain verified content chunks"
            result[name] = (str(mirrors[0]), chunks)
        return result

    base = ["./lumabri", "models", "--models-dir", str(Path(args.models_dir).resolve()),
            "--tracker", addr, "--context", str(args.context), "--max-new", "8"]

    try:
        with open(tmp / "tracker.log", "wb") as log:
            tracker_env = {**env("tracker"), "LUMABRI_HOME_LISTEN_FD": str(listener.fileno())}
            tracker = subprocess.Popen(["./tracker", "--port", str(port), "--token", "household-test",
                "--peer-bindings", str(tmp / "bindings")], cwd=ROOT,
                env=tracker_env, pass_fds=(listener.fileno(),), stdout=log, stderr=subprocess.STDOUT)
        listener.close()
        children.append(tracker)

        def listening():
            if tracker.poll() is not None:
                raise AssertionError("tracker exited before readiness: " +
                                     (tmp / "tracker.log").read_text(errors="replace"))
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=.2):
                    return True
            except OSError:
                return False
        until(listening, message="reserved tracker listener did not become reachable")

        # A signed inventory advert does not prove the donor port is reachable.
        # Fail before indexing or sending an allocation, with a useful reason.
        # Bound but not listening: the negative case stays unreachable without
        # allowing another process to acquire the address during this test.
        unreachable_socket = socket.socket()
        unreachable_socket.bind(("127.0.0.1", 0))
        unreachable = unreachable_socket.getsockname()[1]
        with open(tmp / "offline-worker.log", "wb") as log:
            # This unreachable advert must fit the *whole* model, unlike
            # each real donor below, which only owns a slice. No resources
            # can be allocated on this socket; never increase real budgets.
            offline_ram = args.donor_ram_gb * (1 if args.expect_no_fit else 2)
            offline_worker = subprocess.Popen(["./lumabri", "worker", "--join", addr,
                "--name", "offline-test-donor", "--ram-gb", str(offline_ram), "--disk", str(tmp),
                "--control-address", f"127.0.0.1:{unreachable}"], cwd=ROOT,
                env=env("offline-worker"), stdout=log, stderr=subprocess.STDOUT)
        children.append(offline_worker)
        offline = Terminal("offline-request", base)
        until(lambda: offline.has("2 computers"), message="offline worker advert missing")
        offline.send("\t\x1b[B\r\t")
        time.sleep(.5)
        offline.send("\r")
        if args.expect_no_fit:
            until(lambda: offline.has("Plan: not runnable"), message="undersized offline donor was admitted")
            offline.send("\r")
            time.sleep(.2); offline.drain()
            assert offline.p.poll() is None, "an unfit preview attempted execution"
            assert not offline.has("Cannot reach offline-test-donor"), "unfit plan reached network preflight"
            offline.send("q")
            until(lambda: offline.p.poll() is not None)
            assert offline.p.returncode == 0
        else:
            until(lambda: offline.has("Plan: resident"), message="offline-donor preview did not settle")
            offline.send("\r")
            until(lambda: offline.p.poll() is not None, message="unreachable donor did not fail preflight")
            assert offline.p.returncode != 0 and offline.has("Cannot reach offline-test-donor")
        assert not list((tmp / "offline-request").rglob("home-source-*.log")), "indexed before reachability check"
        offline_worker.terminate(); offline_worker.wait(timeout=5)

        a = Terminal("donor-a", ["./lumabri"])
        b = Terminal("donor-b", ["./lumabri"])
        until(lambda: a.has("your workspace") and b.has("your workspace"))
        a.send("\x1b[B\x1b[B\x1b[B\r"); b.send("\x1b[B\x1b[B\x1b[B\r")
        until(lambda: a.has("Available") and b.has("Available"))
        a.send("\r"); b.send("\r")  # Enter without a request must not stop sharing.
        time.sleep(.3)
        assert a.p.poll() is None and b.p.poll() is None

        def inventory_ready():
            p = subprocess.run(base + ["--json"], cwd=ROOT, env=env("observer"),
                               capture_output=True, text=True, timeout=15)
            return p.returncode == 0 and len(json.loads(p.stdout)["nodes"]) == 3
        until(inventory_ready)
        if args.expect_quick_calibration:
            chat = Terminal("chatter", base)
            until(lambda: chat.has("3 computers"))
            chat.send("\t")
            until(lambda: chat.has("Nothing is selected automatically"))
            chat.send("\x1b[B\r\x1b[B\r\t")
            time.sleep(.5)
            chat.send("/" + "\x1b[B" * 4 + "\r")
            until(lambda: chat.has("Quick calibration") and chat.has("Preparation is not included"))
            assert not a.has("Waiting for your approval") and not b.has("Waiting for your approval")
            assert not list((tmp / "chatter").rglob("home-source-*.log"))
            # Reviewing or dismissing the measurement is not consent to load.
            chat.text = ""; chat.send("\x1b")
            until(lambda: "Space selects" in current_frame(chat) and "/prepare" in current_frame(chat))
            assert not engines_started("donor-a") and not engines_started("donor-b")
            chat.send("/")
            until(lambda: chat.has("/calibrate"))
            chat.text = ""
            # One burst, intentionally: close/reopen actions without a sleep.
            # The catalogue used to swallow '/' while decoding the prior Esc.
            chat.send("\x1b/" + "\x1b[B" * 4 + "\r")
            until(lambda: chat.has("Preparation is not included"))
            chat.send("\r")
            until(lambda: a.has("Waiting for your approval") and b.has("Waiting for your approval"), seconds=60)
            assert not engines_started("donor-a") and not engines_started("donor-b")
            a.send("\x1b[A\r"); b.send("\x1b[A\r")
            until(lambda: chat.p.poll() is not None, seconds=180,
                  message="quick measurement did not return after its one bounded turn")
            assert chat.p.returncode == 0 and chat.has("Quick calibration complete"), chat.text[-2500:]
            assert chat.has("at most 8 tokens, 20 seconds")
            generated = re.findall(r"host prefill [\d.]+s · (\d+) generated tokens", chat.text)
            assert len(generated) == 1 and 2 <= int(generated[0]) <= 8, generated
            assert chat.has("hosted stream") and chat.has("no local checkpoint")
            records = list((tmp / "chatter/.lumabri/calibrations").glob("*.cal"))
            assert len(records) == 1 and records[0].stat().st_mode & 0o077 == 0
            assert_stage_record(records[0], stages=0 if args.expect_hybrid else 2, expected_source=1)
            until(lambda: a.has("Released") and b.has("Released"))
            for name in ("donor-a", "donor-b"):
                for lock in ("compute-donor.lock", "home/weights.lock"):
                    with open(tmp / name / ".lumabri" / lock, "r") as lease:
                        fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
            assert not checkpoint_files(tmp / "chatter")
            reopened = Terminal("probe-catalogue", base, "chatter")
            until(lambda: reopened.has("3 computers"))
            reopened.send("\t\x1b[B\r\x1b[B\r\t")
            until(lambda: reopened.has("tok/s (last)") or reopened.has("stale"), seconds=30,
                  message="the short measurement or revised-range status did not reappear")
            reopened.send("\r")
            until(lambda: reopened.has("Short probe:") or reopened.has("Placement guided by previous stage timings"))
            if "stale" in current_frame(reopened):
                assert reopened.has("Placement guided by previous stage timings")
                assert "tok/s (last)" not in current_frame(reopened), "revised ranges retained the old speed"
            else:
                assert reopened.has(" / " + generated[0] + " generated tokens")
            print("HOME QUICK CALIBRATION: PASS (explicit TUI confirmation and donor approval, one <=8-token turn, real timing saved and reopened, released leases)", flush=True)
            return
        if args.expect_disjoint_plans:
            chats, owners = [], []

            def lease_is_held(donor, lock):
                with open(tmp / donor.name / ".lumabri" / lock, "r") as lease:
                    try:
                        fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    except BlockingIOError:
                        return True
                return False

            def completed_turn(chat):
                return hosted_turn_complete(chat.text)

            def reject_busy(label):
                collision = Terminal(label, base, "reject")
                until(lambda: collision.has("3 computers"))
                collision.send("\t")
                until(lambda: collision.has("Nothing is selected automatically"))
                collision.send("\x1b[B\r\t")
                collision.send("\r")
                until(lambda: collision.has("Plan: resident"), message="collision preview did not settle")
                collision.send("\r")
                until(lambda: collision.p.poll() is not None, seconds=60,
                      message="an occupied donor did not refuse the conflicting plan")
                assert collision.p.returncode != 0 and collision.has("BUSY:"), collision.text[-1500:]
                assert not collision.has("receives the text")

            for index, name in enumerate(("chatter", "chatter-parallel"), 1):
                chat = Terminal(name, base)
                chats.append(chat)
                until(lambda: chat.has("3 computers"))
                chat.send("\t")
                until(lambda: chat.has("Nothing is selected automatically"))
                chat.send("\x1b[B" * index + "\r\t")
                time.sleep(.5)
                chat.send("\r")
                until(lambda: chat.has("Plan: resident"), message="disjoint preview did not settle")
                chat.send("\r")
                available = [donor for donor in (a, b) if donor not in owners]
                until(lambda: any(donor.has("Waiting for your approval") for donor in available)
                      or chat.p.poll() is not None, seconds=60,
                      message="a disjoint plan did not reach its unused donor")
                assert chat.p.poll() is None
                pending = [donor for donor in available if donor.has("Waiting for your approval")]
                assert len(pending) == 1, "single-donor selection was not preserved"
                owner = pending[0]; owners.append(owner)
                assert not chat.has("receives the text"), "a plan started without its owner's approval"
                owner.send("\x1b[A")
                if index == 1:
                    # The owner has selected Accept but has not confirmed it.
                    # Another client's preflight and offer must neither replace
                    # that request nor silently reset Accept to Decline.
                    time.sleep(.3)
                    reject_busy("reject-pending")
                owner.send("\r")
                until(lambda: chat.has("Approved Segment plan: 1 compute donor") or chat.p.poll() is not None,
                      seconds=180, message="an approved independent plan failed to start")
                assert chat.p.poll() is None
            # Both actual hosted sessions and both independent resource/cache
            # leases must coexist. This is not two serial requests relabelled
            # as concurrency, nor two sessions sharing one compute process.
            assert len(set(owner.name for owner in owners)) == 2
            reject_busy("reject-active")
            for owner in owners:
                for lock in ("compute-donor.lock", "home/weights.lock"):
                    assert lease_is_held(owner, lock), "a live plan did not own its reservation"
            for chat, prompt in zip(chats, ("hi", "hello")):
                chat.text = ""; chat.send(prompt + "\n")
            until(lambda: all(completed_turn(chat) for chat in chats)
                  or any(chat.p.poll() is not None for chat in chats), seconds=120,
                  message="simultaneous independent chats did not both generate")
            assert all(chat.p.poll() is None and completed_turn(chat) for chat in chats)
            chats[0].send("/quit\n")
            if resident:
                until(lambda: chats[0].p.poll() is not None and owners[0].has("Weights retained in RAM"))
                assert lease_is_held(owners[0], "compute-donor.lock")
                owners[0].send("x")  # only the owner's Stop releases resident weights
            until(lambda: chats[0].p.poll() is not None and owners[0].has("Released"))
            assert chats[0].p.returncode == 0
            for lock in ("compute-donor.lock", "home/weights.lock"):
                assert not lease_is_held(owners[0], lock)
                assert lease_is_held(owners[1], lock), "closing one plan released the other plan's lease"
            chats[1].text = ""; chats[1].send("again\n")
            until(lambda: completed_turn(chats[1]) or chats[1].p.poll() is not None,
                  seconds=120, message="the surviving chat could not continue")
            assert chats[1].p.poll() is None and completed_turn(chats[1])
            chats[1].send("/quit\n")
            if resident:
                until(lambda: chats[1].p.poll() is not None and owners[1].has("Weights retained in RAM"))
                assert lease_is_held(owners[1], "compute-donor.lock")
                owners[1].send("x")
            until(lambda: chats[1].p.poll() is not None and owners[1].has("Released"))
            assert chats[1].p.returncode == 0
            ranges = []
            for owner in owners:
                for lock in ("compute-donor.lock", "home/weights.lock"):
                    assert not lease_is_held(owner, lock)
                log = (tmp / owner.name / ".lumabri/home/engines.log").read_text(errors="replace")
                runs = re.findall(r"\[segment-node [^\]\n]+ (\d+):(\d+)\] committed_runs=(\d+)", log)
                assert runs, "a selected compute donor did not execute"
                executed = {(int(begin), int(end)) for begin, end, _ in runs}
                assert len(executed) == 1
                ranges.append(next(iter(executed)))
            assert ranges[0] == ranges[1] and ranges[0][0] == 0 and ranges[0][1] > 0
            for chat in chats:
                assert not checkpoint_files(tmp / chat.name)
            print("HOME DISJOINT PLANS: PASS (two simultaneous approved chats, independent engines and leases, closing one preserves the other)", flush=True)
            return
        reject = Terminal("reject", base)
        until(lambda: reject.has("3 computers"))
        reject.send("\t")
        until(lambda: reject.has("Nothing is selected automatically"))
        reject.send("\x1b[B\r\x1b[B\r\t")
        time.sleep(.5)
        if args.expect_no_fit:
            reject.send("\r")
            until(lambda: reject.has("model plan") and reject.has("sizing available"),
                  message="no valid sizing result in model detail")
            assert reject.has("Plan: not runnable"), "undersized donors were admitted"
            assert not a.has("Waiting for your approval") and not b.has("Waiting for your approval")
            assert not engines_started("donor-a") and not engines_started("donor-b")
            assert not list((tmp / "reject").rglob("home-source-*.log"))
            print("HOME ADMISSION: PASS (native memory floor; no offers or engines)", flush=True)
            return
        if args.expect_unused_donor:
            reject.send("\r")
            until(lambda: reject.has("Plan: not runnable"), seconds=30,
                  message="selected undersized donor was silently excluded")
            assert not a.has("Waiting for your approval") and not b.has("Waiting for your approval")
            assert not engines_started("donor-a") and not engines_started("donor-b")
            assert not list((tmp / "reject").rglob("home-source-*.log"))
            print("HOME SELECTED ADMISSION: PASS (all selected donors required; no silent exclusion, offers or engines)", flush=True)
            return
        reject.send("\r")
        until(lambda: reject.has("Plan: resident"), message="rejection preview did not settle")
        reject.send("\r")
        until(lambda: a.has("Waiting for your approval") and b.has("Waiting for your approval"),
              seconds=args.prepare_timeout, message="offers never reached both donor TUIs")
        assert not engines_started("donor-a") and not engines_started("donor-b")
        a.send("\x1b[A\r")
        until(lambda: a.has("Accepted; waiting"))
        assert not engines_started("donor-a") and not engines_started("donor-b")
        b.send("\r")  # Safe default is Decline, not Accept.
        until(lambda: reject.p.poll() is not None, message="rejection did not cancel the whole plan")
        assert reject.p.returncode != 0
        assert not engines_started("donor-a") and not engines_started("donor-b")
        until(lambda: a.has("Released") and b.has("Released"))
        a.text = b.text = ""
        chat = Terminal("chatter", base)
        until(lambda: chat.has("3 computers"))
        chat.send("\t")
        until(lambda: chat.has("Nothing is selected automatically"))
        chat.send("\x1b[B\r\x1b[B\r\t")
        time.sleep(.5)
        chat.send("\r")
        until(lambda: chat.has("Plan: resident"), message="chat preview did not settle")
        chat.send("\r")
        until(lambda: a.has("Waiting for your approval") and b.has("Waiting for your approval"), seconds=args.prepare_timeout)
        a.send("\x1b[A\r"); b.send("\x1b[A\r")
        if args.stall_preparation_ui:
            # Keep donor terminals draining but let requester output block.
            # Do not call until()/chat.has(): those would drain its PTY.
            deadline = time.monotonic() + 20
            while time.monotonic() < deadline:
                a.drain(); b.drain()
                assert "lease expired" not in a.text.lower() + b.text.lower(), "render backpressure expired a healthy donor"
                assert chat.p.poll() is None, "requester died while its terminal was paused"
                time.sleep(.05)
            print("HOME PREPARATION MONITOR: terminal paused 20s; donor leases stayed alive", flush=True)
        until(lambda: chat.has("receives the text") or chat.p.poll() is not None, seconds=args.prepare_timeout,
              message="accepted plan did not reach real hosted chat")
        assert chat.p.poll() is None, "accepted plan failed; inspect donor engine logs"
        # Terminal.text is a bounded tail; repeated redraws during a slower
        # native load may legitimately remove an earlier progress phase.
        preparation = (tmp / "chatter.terminal.log").read_text(errors="replace")
        assert "Transferring weights and loading approved segments" in preparation
        assert "MB served from this computer" in preparation
        assert "remaining time unavailable" in preparation, "transfer invented a denominator"
        assert "Loading the chat host; segments are ready" in preparation
        if args.expect_greedy:
            assert chat.has("greedy decoding"), "greedy-only capability was not shown to the client"
        until(lambda: chat.has("/experts shows tracker activity."),
              message="the accepted compute allocation is missing from chat")
        plan_label = "Approved Hybrid plan: 2 compute donors" if args.expect_hybrid else "Approved Segment plan: 2 compute donors"
        assert plan_label in chat.text
        assert "This chat process runs no model layers" in chat.text
        announced_ranges = sorted((int(begin), int(end)) for begin, end in
                                  re.findall(r"layers \[(\d+),(\d+)\)", chat.text))
        assert len(announced_ranges) == 2, announced_ranges
        chat.send("/he")
        until(lambda: chat.has("List chat commands"), message="slash suggestions did not appear")
        chat.send("\t\n")
        until(lambda: chat.has("Tab completes commands"), message="slash completion did not execute help")
        chat.send("hi\n")
        until(lambda: hosted_turn_complete(chat.text) or chat.has("prompt plus output exceeds context") or
              chat.has("logits are unavailable for sampling") or chat.has("Segment generation failed") or
              chat.has("invalid token count") or chat.has("cannot read DeepSeek V4 embedding") or chat.p.poll() is not None, seconds=120,
              message="real model did not finish a response")
        assert chat.has("tok/s") or chat.has("generated tokens"), "engine failed during generation"
        if args.expect_metrics:
            assert chat.has("host prefill") and chat.has("generated tokens"), "versioned engine timings did not reach the TUI"
            assert not chat.has("timing unavailable"), "inconsistent engine timings"
        assert "hosted stream · no local checkpoint" in chat.text
        executed_ranges = []
        edge_policies = 0
        for donor in ("donor-a", "donor-b"):
            log = (tmp / donor / ".lumabri/home/engines.log").read_text(errors="replace")
            if args.expect_gguf_block_layout:
                fetches=re.findall(r'preparation block cache: (\d+) fetches',log)
                expected=2 if '[segment-chat] backend policy=' in log else 1
                assert fetches==['2']*expected, (donor,fetches,log)
            # The approved policy is the CPU RAM contract. A runtime built with
            # the CUDA tier may also compute on a card, and says so.
            assert ("[segment-node] backend policy=cpu adapter_mask=0x100" in log or
                    "[segment-node] backend policy=cpu adapter_mask=0x300 (resident in RAM, computing on CUDA)" in log), \
                f"{donor} did not enforce the approved CPU policy"
            edge_log = tmp / donor / ".lumabri/home/edge.log"
            if edge_log.exists():
                edge_policies += "[segment-chat] backend policy=cpu adapter_mask=0x100" in edge_log.read_text(errors="replace")
                observations = re.findall(r"\[segment-stage\] request=\d+ (\{[^\n]+\})", edge_log.read_text(errors="replace"))
                assert observations, "the Edge host did not report per-range RUN observations"
                profile = json.loads(observations[-1])
                assert profile["version"] == 1 and profile["valid"], profile
                assert profile["scope"] == "client_run_round_trip"
                assert [(s["begin"], s["end"]) for s in profile["stages"]] == (announced_ranges[:1] if args.expect_hybrid else announced_ranges)
                counts = {s["decode_calls"] for s in profile["stages"]}
                generated = re.findall(r"host prefill [\d.]+s · (\d+) generated tokens", chat.text)
                assert generated, "missing token count for stage-profile validation"
                # EOS on the first sampled token is a valid prefill-only turn.
                # It must not fabricate a decode traversal or a speed sample.
                if args.expect_draft_head:
                    # A round carries several rows; only the rounds that carried
                    # one are timed per range, and every range saw the same ones.
                    text = edge_log.read_text(errors="replace")
                    assert len(counts) == 1 and 0 < min(counts) <= int(generated[-1]) - 1, (counts, generated[-1])
                    assert "draft head resident at the Edge" in text, "the Edge host did not load the draft head"
                    assert re.search(r"\[segment-drafts\] request=\d+ head_proposed=[1-9]", text), \
                        "no decode round carried a proposal of the draft head"
                else:
                    assert counts == {int(generated[-1]) - 1}, (counts, generated[-1])
                for s in profile["stages"]:
                    assert s["prefill_calls"] > 0 and s["prefill_rows"] > 0
                    assert 0 <= s["decode_min_seconds"] <= s["decode_max_seconds"]
                    assert s["decode_min_seconds"] * s["decode_calls"] <= s["decode_seconds"] + 1e-6
                    assert s["decode_seconds"] <= s["decode_max_seconds"] * s["decode_calls"] + 1e-6
            commits = re.findall(r"\[segment-node [^\]\n]+ (\d+):(\d+)\] committed_runs=(\d+)", log)
            if args.expect_hybrid and not edge_log.exists():
                commits = re.findall(r"resident_expert_calls=(\d+) range=(\d+):(\d+)", log)
                commits = [(begin, end, calls) for calls, begin, end in commits]
                assert "weight input sealed" in log and "resident_expert_calls=" in log, log
            elif args.expect_hybrid:
                assert "[home-hybrid] committed_rounds=" in log, "coordinator never ran concurrent local/remote work"
                assert "public discovery disabled" in log, "unapproved discovery was not disabled"
                if args.expect_hybrid_fanout:
                    work = re.findall(r"committed_rounds=(\d+) local_experts=(\d+) remote_experts=(\d+)", log)
                    assert work and all(int(local) == int(rounds) and int(remote) == 3 * int(rounds)
                                        for rounds, local, remote in work), work
                    assert "numeric probe exceeds" not in log, "remote fanout silently became local"
            assert commits, f"{donor} did not report any committed model execution"
            ranges = {(int(begin), int(end)) for begin, end, _ in commits}
            assert len(ranges) == 1, ranges
            executed_ranges.extend(ranges)
        assert sorted(executed_ranges) == announced_ranges, (executed_ranges, announced_ranges)
        assert edge_policies == 1, "the approved Edge host did not enforce CPU execution"
        chat.send("/plan\n")
        until(lambda: chat.text.count(plan_label) >= 2,
              message="/plan did not show the same accepted allocation")
        chat.send("/experts\n")
        until(lambda: chat.has("executor activity"),
              message="hosted chat did not retain its household tracker for diagnostics")
        if args.repeat_cached:
            cold_bytes = source_stats(chat)["bytes_served"]
            assert cold_bytes > 0, "cold run did not exercise the byte source"
        owned_groups = set()
        if args.kill_donor:
            # Always lose the non-Edge worker: random placement used to make
            # this test kill the host half the time, missing the harder case
            # where the surviving host must retire an unreachable KV session.
            edge_on_a = (tmp / "donor-a/.lumabri/home/edge.log").exists()
            victim, survivor = (b, a) if edge_on_a else (a, b)
            survivor_name = "donor-a" if edge_on_a else "donor-b"
            rows = subprocess.check_output(["ps", "-axo", "pid=,ppid=,pgid="], text=True)
            processes = [tuple(map(int, row.split())) for row in rows.splitlines()]
            owned = {victim.p.pid}
            while True:
                descendants = owned | {pid for pid, parent, group in processes if parent in owned}
                if descendants == owned:
                    break
                owned = descendants
            owned_groups = {group for pid, parent, group in processes
                            if pid in owned and group != os.getpgrp() and group == pid}
            assert owned_groups, "test did not find the owned runtime groups"
            victim.p.kill(); victim.p.wait(timeout=5)
            until(lambda: chat.p.poll() is not None, seconds=45,
                  message="lost donor left hosted chat blocked")
            if resident:
                # DETACH can render retention before the host finishes its
                # bounded remote CLOSE. Check the settled state, not that
                # transient frame. No new request or reload is permitted.
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    for terminal in terminals:
                        terminal.drain()
                    time.sleep(0.02)
                survivor.text = ""
                until(lambda: survivor.has("Weights retained in RAM"), message="a failed chat evicted the healthy donor")
                for lock in ("compute-donor.lock", "home/weights.lock"):
                    with open(tmp / survivor_name / ".lumabri" / lock, "r") as lease:
                        try:
                            fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        except BlockingIOError:
                            pass
                        else:
                            raise AssertionError("the healthy donor lost its resident reservation")
                survivor.text = ""; survivor.send("x")
            until(lambda: survivor.has("Released"), message="surviving donor was not released after owner Stop")
        else:
            if args.crash_requester:
                chat.p.kill()
            else:
                chat.send("/quit\n")
            until(lambda: chat.p.poll() is not None, message="quit left hosted chat blocked")
            assert chat.p.returncode == (-signal.SIGKILL if args.crash_requester else 0)
            if resident:
                until(lambda: a.has("Weights retained in RAM") and b.has("Weights retained in RAM"),
                      message="closing chat unloaded the resident donor allocation")
            else:
                until(lambda: a.has("Released") and b.has("Released"), message="donor leases were not released")
        def leases_released():
            for name in ("donor-a", "donor-b"):
                for lock in ("compute-donor.lock", "home/weights.lock"):
                    with open(tmp / name / ".lumabri" / lock, "r") as lease:
                        try:
                            fcntl.flock(lease, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        except BlockingIOError:
                            return False
            return True
        if resident and not args.kill_donor:
            assert not leases_released(), "resident allocation lost its memory reservation"
            if args.crash_requester:
                # Outlive both the old 15-second control lease and the
                # tracker's 30-second checkpoint-source advert TTL.
                deadline = time.monotonic() + 35
                while time.monotonic() < deadline:
                    for terminal in terminals:
                        terminal.drain()
                    assert not leases_released(), "control lease expiration evicted resident weights"
                    time.sleep(.1)
            engine_logs = [tmp / name / ".lumabri/home/engines.log" for name in ("donor-a", "donor-b")]
            def reset_count():
                return sum(path.read_text(errors="replace").count("conversation reset; resident weights retained")
                           for path in engine_logs)
            until(lambda: reset_count() >= 1, message="host reloaded weights instead of resetting its conversation")
            boot_counts = {path: path.read_text(errors="replace").count("weight input sealed") for path in engine_logs}
            endpoint = re.search(r"host (127\.0\.0\.1:[0-9]+) ·", chat.text)
            assert endpoint, "the original host endpoint is missing"
            # A persisted address is not proof of the same checkpoint. Reuse
            # must reject a stale root even with the correct pinned peer key.
            record = (tmp / "chatter/.lumabri/resident-plan").read_bytes()
            offset = 4
            strings = []
            for _ in range(5):
                length = struct.unpack_from("<H", record, offset)[0]
                offset += 2
                strings.append(record[offset:offset+length].decode())
                offset += length
            assert strings[1] == endpoint.group(1)
            wrong_root = ("1" if strings[3][0] == "0" else "0") + strings[3][1:]
            refused = subprocess.run(["./lumabri", "chat", "--host", strings[1],
                "--host-key", strings[2], "--host-root", wrong_root, "--max-new", "4"],
                cwd=ROOT, env=env("chatter"), input="must not reach the engine\n", text=True,
                capture_output=True, timeout=20)
            assert refused.returncode and "checkpoint differs" in refused.stderr, refused.stderr
            # This rejected connection creates no conversation; the host may
            # complete its harmless reset before the next accepted client.
            until(lambda: reset_count() >= 2, message="rejected stale-root client left the host busy")
            resets_before_resume = reset_count()
            # The original requester and its checkpoint-serving child have
            # exited. Reconnect with the same accepted identity: no source,
            # no donor restart and no checkpoint download are available.
            resume = Terminal("resident-resume", ["./lumabri"], "chatter")
            until(lambda: resume.has("New conversation · saved plan"),
                  message="TUI did not recover the approved resident plan after restart")
            resume.send("\r")
            until(lambda: resume.has("receives the text") or resume.p.poll() is not None)
            assert resume.p.poll() is None, "retained host cannot accept a second conversation"
            resume.send("hi\n")
            until(lambda: hosted_turn_complete(resume.text) or resume.p.poll() is not None,
                  seconds=120, message="resident generation failed with the weight source offline")
            assert resume.p.poll() is None and resume.has("generated tokens"), "resident second turn did not generate"
            resume.text = ""
            resume.send("/quit\n")
            until(lambda: resume.has("your workspace"), message="chat did not return to the workspace")
            resume.send("\x1b")
            until(lambda: resume.p.poll() is not None)
            assert resume.p.returncode == 0
            until(lambda: reset_count() > resets_before_resume, message="second conversation was not reset in place")
            for path, count in boot_counts.items():
                assert path.read_text(errors="replace").count("weight input sealed") == count, "resident engine rebooted"
                evidence = []
                for line in path.read_text(errors="replace").splitlines():
                    if line.startswith("[resident-memory] event="):
                        assert "fault=0 " in line, "resident memory fault: " + line
                        evidence.append(json.loads(line[line.index("{"):]))
                assert evidence, f"no OS memory evidence for {path}"
                for memory in evidence:
                    assert memory["schema"] == 1 and memory["rss_bytes"] is not None
                    # Linux reports swap; macOS reports compression, not a
                    # fabricated per-process swap counter. Sampling is not
                    # a claim of an OS-level no-pageout guarantee.
                    assert (memory["swap_bytes"] == 0 or memory["compressed_bytes"] == 0), memory
                    assert memory["swap_bytes"] in (None, 0), memory
                    assert memory["compressed_bytes"] in (None, 0), memory
            for donor in ("donor-a", "donor-b"):
                for weight in checkpoint_files(tmp / donor):
                    assert weight.stat().st_blocks == 0, f"weight payload reached disk: {weight}"
            assert not leases_released(), "second chat released the resident reservation"
            print("HOME RESIDENT PASS: second private conversation, source offline, no reload, no weight mirror writes", flush=True)
            a.text = b.text = ""
            a.send("x"); b.send("x")
            until(lambda: a.has("Released") and b.has("Released"), message="owner Stop did not unload weights")
        until(leases_released, message="an allocation retained its lease after explicit release")
        if args.expect_calibration:
            records = list((tmp / "chatter/.lumabri/calibrations").glob("*.cal"))
            assert len(records) == 1, "completed real generation did not save a bound measurement"
            assert records[0].stat().st_mode & 0o077 == 0, "calibration record is not private"
            # Hybrid's remote expert calls overlap the coordinator; they are
            # not independent Segment stages. Save the measured total rate,
            # but never manufacture per-donor stage costs for placement.
            assert_stage_record(records[0], stages=0 if args.expect_hybrid else 2)
            for condition in ("current", "context", "selection", "runtime"):
                changed = condition != "current"
                if condition == "runtime":
                    a.text = ""; a.send("\x1b")
                    until(lambda: a.has("your workspace"), message="donor did not stop sharing")
                    a.send("\x1b")  # exit the workspace; this PTY has no foreground signal group
                    until(lambda: a.p.poll() is not None, message="donor workspace did not close")
                    a = Terminal("donor-a-restarted", ["./lumabri"], "donor-a")
                    until(lambda: a.has("your workspace"))
                    a.send("\x1b[B\x1b[B\x1b[B\r")
                    until(lambda: a.has("Available"))
                argv = base + (["--context", str(args.context * 2)] if condition == "context" else [])
                view = Terminal("calibration-" + condition, argv, "chatter")
                until(lambda: view.has("3 computers"))
                view.send("\t")
                until(lambda: view.has("Nothing is selected automatically"))
                view.send("\x1b[B\r\t" if condition == "selection" else "\x1b[B\r\x1b[B\r\t")
                until(lambda: "Space selects" in current_frame(view) and "/prepare" in current_frame(view),
                      message="catalogue did not reopen")
                time.sleep(1); view.text = ""
                until(lambda: "stale" in current_frame(view) if changed else ("tok/s" in current_frame(view) or "stale" in current_frame(view)), seconds=30,
                      message=f"changed {condition} did not invalidate the speed" if changed else "matching plan did not recover its measured speed")
                if changed:
                    assert "tok/s" not in current_frame(view), "stale catalogue retained a numerical speed"
                elif "stale" in current_frame(view):
                    view.send("\r")
                    try:
                        until(lambda: "Placement guided by previous stage timings" in current_frame(view) or "tok/s (last)" in current_frame(view),
                              message="current runtime was marked stale without a revised placement")
                    except AssertionError:
                        # Which condition moved is on the screen; a bare timeout does not say.
                        shown = re.sub(r"\x1b\[[0-9;?]*[A-Za-z]", "\n", current_frame(view))
                        print("\n".join(line for line in shown.splitlines() if line.strip()), file=sys.stderr)
                        raise
                    assert "stale" not in current_frame(view) or "tok/s (last)" not in current_frame(view)
                    view.send("\x1b")
                view.send("q")
                until(lambda: view.p.poll() is not None)
                assert view.p.returncode == 0
            print("HOME CALIBRATION: PASS (real timing saved, catalogue reopened; context, selection and donor restart invalidate speed)", flush=True)
        if args.repeat_cached:
            before = cached_weights()
            # The requester and host each inspect config.json directly to
            # select the engine. These metadata reads still cross the wire;
            # do not misreport a warm weight cache as zero network traffic.
            configs = list(Path(args.models_dir).glob("*/config.json"))
            assert len(configs) == 1, "cache counter gate requires one fixture model"
            metadata_bytes = 2 * configs[0].stat().st_size
            assert cold_bytes > metadata_bytes
            for cleared in ([False, True] if args.clear_cached else [False]):
                if cleared:
                    for donor in ("donor-a", "donor-b"):
                        storage = Terminal("storage-" + donor, ["./lumabri"], donor)
                        until(lambda: storage.has("What would you like to do?"))
                        storage.send("/")
                        until(lambda: storage.has("/storage"))
                        storage.send("\x1b[B" * 5 + "\r")
                        until(lambda: storage.has("Household weight storage"))
                        storage.send("\x1b[B\r")
                        until(lambda: storage.has("Clear unused household weights?"))
                        storage.send("\x1b[B\r")
                        until(lambda: storage.has("Household weights cleared"))
                        for tree in ("cas", "mirrors"):
                            assert not list((tmp / donor / ".lumabri/home" / tree).iterdir())
                        storage.text = ""; storage.send("\x1b")
                        until(lambda: storage.has("What would you like to do?"))
                        storage.send("\x1b")
                        until(lambda: storage.p.poll() is not None)
                        assert storage.p.returncode == 0
                a.text = b.text = ""
                repeat = Terminal("chatter-refetch" if cleared else "chatter-repeat", base, "chatter-repeat")
                until(lambda: repeat.has("3 computers"))
                repeat.send("\t")
                until(lambda: repeat.has("Nothing is selected automatically"))
                repeat.send("\x1b[B\r\x1b[B\r\t")
                time.sleep(.5)
                repeat.send("\r")
                until(lambda: repeat.has("Plan: resident"), message="repeat preview did not settle")
                repeat.send("\r")
                until(lambda: a.has("Waiting for your approval") and b.has("Waiting for your approval"), seconds=60)
                # Cached weights do not confer permission to execute again.
                assert not repeat.has("receives the text")
                a.send("\x1b[A\r"); b.send("\x1b[A\r")
                until(lambda: repeat.has("receives the text") or repeat.p.poll() is not None, seconds=180)
                assert repeat.p.poll() is None, "cache reuse/refetch plan failed to start"
                # A returning user's catalogue can already contain a measured
                # tok/s value. Only this new turn's Hosted footer proves that
                # generation finished; old catalogue output is not a response.
                repeat.text = ""
                repeat.send("hi\n")
                until(lambda: hosted_turn_complete(repeat.text) or repeat.p.poll() is not None,
                      seconds=120, message="model did not finish a response after cache reuse/refetch")
                assert repeat.p.poll() is None and (repeat.has("tok/s") or repeat.has("generated tokens"))
                stats = source_stats(repeat)
                if cleared:
                    assert stats["bytes_served"] > metadata_bytes, stats
                    assert cached_weights(), "cleared cache was not rebuilt"
                else:
                    assert stats["reads"] == 2 and stats["bytes_served"] == metadata_bytes, (cold_bytes, stats)
                    assert cached_weights() == before, "the same checkpoint duplicated its persistent weight cache"
                repeat.send("/quit\n")
                until(lambda: repeat.p.poll() is not None)
                assert repeat.p.returncode == 0
                until(lambda: a.has("Released") and b.has("Released"))
                until(leases_released)
                assert not checkpoint_files(tmp / "chatter-repeat")
                if cleared:
                    print("HOME STORAGE: PASS (TUI cleanup, renewed approval, weight refetch, real generation, released leases)", flush=True)
                else:
                    print(f"HOME CACHE: PASS (new approval, same checkpoint cache, source bytes {cold_bytes} -> {stats['bytes_served']}, two config reads remain)", flush=True)
        def no_owned_processes():
            rows = subprocess.check_output(["ps", "-axo", "pgid=,stat="], text=True)
            return not any(int(row.split()[0]) in owned_groups and not row.split()[1].startswith("Z")
                           for row in rows.splitlines())
        if args.kill_donor:
            until(no_owned_processes, message="a donor engine survived its terminated TUI")
        for name in ("chatter", "reject"):
            assert not checkpoint_files(tmp / name), "thin client downloaded weights"
            assert not list((tmp / name).rglob("vroot")), "thin client mounted a checkpoint"
        for donor in ([survivor] if args.kill_donor else [a, b]):
            donor.text = ""
            donor.send("\x1b")
            until(lambda: donor.has("your workspace"))
            donor.send("\x1b")
        until(lambda: a.p.poll() is not None and b.p.poll() is not None)
        execution_kind = "concurrent resident Hybrid" if args.expect_hybrid else "real Segment generation"
        print(f"HOME FLOW: PASS (consent, approved ranges executed, {execution_kind}, {'killed donor cleanup' if args.kill_donor else 'normal cleanup'})", flush=True)
    except Exception:
        # Only test-owned engine logs: no shell environment or real keys.
        for log in tmp.rglob("engines.log"):
            print(f"\n{log.relative_to(tmp)}:\n{log.read_text(errors='replace')[-12000:]}", file=sys.stderr)
        raise
    finally:
        listener.close()
        if unreachable_socket is not None:
            unreachable_socket.close()
        for p in reversed(children):
            if p.poll() is None:
                p.send_signal(signal.SIGTERM)
        for p in reversed(children):
            try:
                p.wait(timeout=8)
            except subprocess.TimeoutExpired:
                p.kill(); p.wait()
        for t in terminals:
            t.drain(); t.log.close(); os.close(t.master)


if __name__ == "__main__":
    main()
