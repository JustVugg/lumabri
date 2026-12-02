#!/usr/bin/env python3
"""A computer that accepts no connections is reached through the tracker.

The donor's address here is one nothing answers at (a reserved documentation
address), as a home computer's private address is from outside its router.
Its service listens on this computer's loopback only. A household program
connecting to that address must end up talking to that service, through the
tracker's rendezvous and the donor's own outbound connections, and only for
the ports the donor named.
"""
import os, re, socket, subprocess, sys, threading, time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
PROBE = os.path.join(ROOT, "build", "tests", "rendezvous-probe")
DONOR = "192.0.2.77"   # TEST-NET-1: never routed


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0)); return s.getsockname()[1]


def echo_service(port, stop):
    server = socket.socket(); server.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    server.bind(("127.0.0.1", port)); server.listen(8); server.settimeout(0.2)

    def serve(conn):
        with conn:
            while True:
                data = conn.recv(4096)
                if not data: return
                conn.sendall(data)
    while not stop.is_set():
        try: conn, _ = server.accept()
        except socket.timeout: continue
        threading.Thread(target=serve, args=(conn,), daemon=True).start()
    server.close()


def wait_port(port, seconds=10):
    until = time.time() + seconds
    while time.time() < until:
        try: socket.create_connection(("127.0.0.1", port), 0.3).close(); return
        except OSError: time.sleep(0.05)
    raise SystemExit("port %d did not open" % port)


def connect(tracker, port, text, times=1, relay=True):
    env = dict(os.environ)
    env.pop("LUMABRI_RELAY_TRACKER", None)
    if relay: env["LUMABRI_RELAY_TRACKER"] = "127.0.0.1:%d" % tracker
    run = subprocess.run([PROBE, "connect", "%s:%d" % (DONOR, port), text, str(times)], env=env,
                         capture_output=True, text=True, timeout=60)
    return run.returncode, run.stdout.strip().splitlines()


def start_tracker(port):
    process = subprocess.Popen([os.path.join(ROOT, "tracker"), "--port", str(port)], cwd=ROOT,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    wait_port(port)
    return process


def main():
    tracker_port, base = free_port(), 0
    while base < 1024 or base > 65000: base = free_port()
    stop = threading.Event()
    threading.Thread(target=echo_service, args=(base, stop), daemon=True).start()
    wait_port(base)
    tracker = start_tracker(tracker_port)
    agent = subprocess.Popen([PROBE, "agent", "127.0.0.1:%d" % tracker_port, DONOR, str(base), str(base + 3)],
                             stdout=subprocess.PIPE, text=True)
    try:
        assert agent.stdout.readline().strip() == "agent started"
        time.sleep(0.5)

        # Without the household's tracker the address is simply unreachable.
        code, lines = connect(tracker_port, base, "alone", relay=False)
        assert code == 1 and lines[0].startswith("refused"), lines

        # Through the rendezvous: the first connection pays one direct attempt,
        # the next ones in the same program go straight through.
        code, lines = connect(tracker_port, base, "through-the-tracker", times=3)
        assert code == 0 and all(line.endswith("echo through-the-tracker") for line in lines), lines
        took = [int(re.search(r"in (\d+) ms", line).group(1)) for line in lines]
        assert took[0] >= 900 and max(took[1:]) < 500, took

        # A longer line arrives whole in both directions.
        big = "x" * 200
        code, lines = connect(tracker_port, base, big)
        assert code == 0 and lines[0].endswith("echo " + big), lines

        # A port the donor named with nothing listening, and a port it did not name.
        code, lines = connect(tracker_port, base + 1, "closed")
        assert code == 1 and lines[0].startswith("refused"), lines
        code, lines = connect(tracker_port, base + 7, "outside")
        assert code == 1 and lines[0].startswith("refused"), lines

        # A second donor may not claim an address and port a live one holds.
        thief = subprocess.Popen([PROBE, "agent", "127.0.0.1:%d" % tracker_port, DONOR, str(base + 2), str(base + 5)],
                                 stdout=subprocess.PIPE, text=True)
        assert thief.stdout.readline().strip() == "agent started"
        time.sleep(0.5)
        code, lines = connect(tracker_port, base, "still-the-first")
        assert code == 0 and lines[0].endswith("echo still-the-first"), lines
        thief.kill(); thief.wait()

        # The tracker restarts: the donor's line comes back by itself.
        tracker.kill(); tracker.wait()
        tracker = start_tracker(tracker_port)
        until = time.time() + 20
        while True:
            code, lines = connect(tracker_port, base, "after-restart")
            if code == 0: break
            assert time.time() < until, lines
            time.sleep(1)
        assert lines[0].endswith("echo after-restart"), lines

        # The donor goes away: its address is refused again.
        agent.kill(); agent.wait()
        time.sleep(1)
        code, lines = connect(tracker_port, base, "gone")
        assert code == 1 and lines[0].startswith("refused"), lines
    finally:
        stop.set()
        for process in (agent, tracker):
            if process.poll() is None: process.kill()
            process.wait()
    print("rendezvous: unreachable address reached through the tracker, only on named ports, "
          "after a tracker restart, and refused once the donor is gone PASS")


if __name__ == "__main__":
    main()
