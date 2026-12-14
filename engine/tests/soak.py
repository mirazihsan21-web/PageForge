"""Long-run soak test: mixed traffic plus repeated real memory squeezes.

    python engine/tests/soak.py [--minutes 60] [--squeeze-every 150] [--log soak.log]

Two servers run side by side:
  free     no --maxmemory. Nothing may ever be lost, however hard pfhog squeezes.
  limited  --maxmemory 64mb. Keys may be evicted, but a value that is returned
           must be the last one written.
Every worker owns its keys and keeps its own model of them, so EVERY reply is
checked, not only the final state. pfbench adds heavy load at the same time, and
another thread keeps dropping connections half way through a command. Process
memory, handles and threads are sampled to catch leaks. Exit code 0 = passed.
"""
import argparse
import ctypes
import json
import os
import random
import socket
import statistics
import struct
import subprocess
import sys
import threading
import time
from ctypes import wintypes

ap = argparse.ArgumentParser()
ap.add_argument("--minutes", type=float, default=60)
ap.add_argument("--squeeze-every", type=float, default=150)
ap.add_argument("--squeeze-hold", type=float, default=30)
ap.add_argument("--leave-mb", type=int, default=1200, help="free RAM pfhog leaves for everyone else")
# Default: soak.log in the project folder, wherever the command is run from.
ap.add_argument("--log", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "soak.log"))
A = ap.parse_args()
sys.argv = sys.argv[:1]
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import cache_integration as ci  # noqa: E402

BUILD = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build"))
STOP = threading.Event()
LOCK = threading.Lock()
T0 = time.time()
logf = open(A.log, "w", encoding="utf-8")
problems = []
counts = {"checked_replies": 0, "pfbench_requests": 0, "dropped_connections": 0, "squeezes": 0, "skipped_squeezes": 0,
          "mid_run_verifies": 0, "client_port_waits": 0}


def log(msg):
    line = "[%7.1fs] %s" % (time.time() - T0, msg)
    with LOCK:
        print(line, flush=True)
        logf.write(line + "\n")
        logf.flush()


def problem(msg):
    with LOCK:
        problems.append(msg)
        n = len(problems)
    if n <= 50:
        log("PROBLEM " + msg)


def count(name, n=1):
    with LOCK:
        counts[name] += n


CLIENT_OUT_OF_PORTS = (10048, 10055)  # WSAEADDRINUSE, WSAENOBUFS: this PC, not the server


def connect(port):
    """A client connection. When this PC has briefly run out of client ports
    (closed ones stay busy in TIME_WAIT for minutes), wait and retry, as real
    clients and pfbench do. That is a limit of the test machine, not of the
    server, so it is counted, not reported as a problem."""
    for attempt in range(20):
        try:
            return ci.Client(port)
        except OSError as e:
            if getattr(e, "winerror", None) not in CLIENT_OUT_OF_PORTS or attempt == 19:
                raise
            count("client_port_waits")
            time.sleep(0.5)


class PMC(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)] + [(n, ctypes.c_size_t) for n in (
        "peak_ws", "ws", "qpp", "qp", "qpnp", "qnp", "pagefile", "peak_pagefile", "private")]


k32 = ctypes.windll.kernel32
k32.K32GetProcessMemoryInfo.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
k32.GetProcessHandleCount.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]


def proc_stats(p):
    c = PMC()
    c.cb = ctypes.sizeof(c)
    k32.K32GetProcessMemoryInfo(int(p._handle), ctypes.byref(c), c.cb)
    h = wintypes.DWORD()
    k32.GetProcessHandleCount(int(p._handle), ctypes.byref(h))
    return c.private / 2**20, h.value


WORDS = [b'{"id":', b'"user":"alice"', b'"active":true', b'"tags":["a","b"]', b'"score":', b'"city":"Dhaka"', b",", b"}"]


def value(seed):
    """Deterministic value: half text-like, half random, 0 B to 200 KB."""
    r = random.Random(seed)
    n = r.choice((0, 1, 20, 100, 500, 1000, 1000, 3000, 5000, 20000)) if r.random() > 0.01 else 200000
    if r.random() < 0.5:
        return r.randbytes(n)
    block = b"".join(r.choice(WORDS) + str(r.randrange(1000)).encode() for _ in range(40))
    return (block * (n // len(block) + 1))[:n]


class Worker(threading.Thread):
    KEYS = 1500

    def __init__(self, name, port, wid, may_evict):
        super().__init__(daemon=True)
        self.tag, self.port, self.wid, self.may_evict = name, port, wid, may_evict
        self.r = random.Random(wid * 7919 + 1)
        # key -> [seed, suffix, live_until, gone_after]
        self.m = {}
        self.ctr = {}
        self.c = None
        self.next_reconnect = 0.0

    def bad(self, what):
        problem("%s worker %d: %s" % (self.tag, self.wid, what))

    def check_get(self, k, got, before, after):
        count("checked_replies")
        e = self.m.get(k)
        if e and e[3] is not None and before > e[3]:
            self.m.pop(k)
            e = None
        if e is None:
            if got is not None:
                self.bad("%s should not exist, got %d bytes" % (k, len(got)))
            return
        if got is None:
            if not self.may_evict and (e[2] is None or after < e[2]):
                self.bad("%s was LOST" % k)
            self.m.pop(k)
            return
        want = value(e[0]) + e[1]
        if got != want:
            self.bad("%s is WRONG (%s bytes, wanted %d)" % (k, len(got) if isinstance(got, bytes) else got, len(want)))

    def expect(self, got, want, what):
        count("checked_replies")
        if got != want:
            self.bad("%s replied %r, wanted %r" % (what, got, want))

    def key(self):
        return "w%d:%d" % (self.wid, self.r.randrange(self.KEYS))

    def step(self):
        r, c, x = self.r, self.c, self.r.random()
        k = self.key()
        if x < 0.45:
            b = time.time()
            got = c.cmd("GET", k)
            self.check_get(k, got, b, time.time())
        elif x < 0.65:
            s = r.getrandbits(60)
            self.expect(c.cmd("SET", k, value(s)), "OK", "SET")
            self.m[k] = [s, b"", None, None]
        elif x < 0.72:  # SET with expiry; 1 s of slack around the deadline
            s, ms = r.getrandbits(60), r.randrange(1500, 20000)
            b = time.time()
            self.expect(c.cmd("SET", k, value(s), "PX", ms), "OK", "SET PX")
            self.m[k] = [s, b"", b + ms / 1000 - 1, time.time() + ms / 1000 + 1]
        elif x < 0.78:
            got = c.cmd("DEL", k)
            count("checked_replies")
            e = self.m.pop(k, None)
            if (e is None and got != 0) or (e and e[2] is None and not self.may_evict and got != 1):
                self.bad("DEL %s replied %r" % (k, got))
        elif x < 0.82:
            e = self.m.get(k)
            if e and e[2] is None and not self.may_evict:
                suf = b"+%d" % r.randrange(1000)
                e[1] += suf
                self.expect(c.cmd("APPEND", k, suf), len(value(e[0]) + e[1]), "APPEND")
        elif x < 0.87:
            n = "c%d:%d" % (self.wid, r.randrange(20))
            got, old = c.cmd("INCR", n), self.ctr.get(n, 0)
            count("checked_replies")
            if got != old + 1 and not (self.may_evict and got == 1):
                self.bad("INCR %s replied %r after %d" % (n, got, old))
            self.ctr[n] = got if isinstance(got, int) else old
        elif x < 0.95:
            ks = [self.key() for _ in range(20)]
            b = time.time()
            got = c.pipeline([("GET", q) for q in ks])
            a = time.time()
            for q, g in zip(ks, got):
                # A key read twice in one batch may expire between the reads.
                if ks.count(q) == 1:
                    self.check_get(q, g, b, a)
        elif x < 0.99:
            s1, s2, k2 = r.getrandbits(60), r.getrandbits(60), self.key()
            if k2 != k:
                got = c.pipeline([("MULTI",), ("SET", k, value(s1)), ("SET", k2, value(s2)), ("GET", k2), ("EXEC",)])
                self.expect(got[-1], ["OK", "OK", value(s2)], "EXEC")
                self.m[k], self.m[k2] = [s1, b"", None, None], [s2, b"", None, None]
        elif time.time() >= self.next_reconnect:
            # A clean reconnect, at most every 2 s: Windows keeps each closed
            # client port busy for minutes, so reconnecting without a limit
            # runs the PC out of ports (error 10048).
            self.next_reconnect = time.time() + 2
            c.close()
            self.c = connect(self.port)

    def run(self):
        try:
            self.c = connect(self.port)
            while not STOP.is_set():
                self.step()
        except Exception as e:  # noqa: BLE001 - any failure fails the test
            self.bad("stopped: %r" % e)

    def final_check(self):
        c = connect(self.port)
        n = 0
        for k in ["w%d:%d" % (self.wid, i) for i in range(self.KEYS)]:
            b = time.time()
            got = c.cmd("GET", k)
            n += got is not None
            self.check_get(k, got, b, time.time())
        for k, v in self.ctr.items():
            got = c.cmd("GET", k)
            if got != str(v).encode() and not (self.may_evict and got is None):
                self.bad("counter %s is %r, wanted %d" % (k, got, v))
        c.close()
        return n


def pfbench(port, mode, kind, *args):
    r = subprocess.run([os.path.join(BUILD, "pfbench.exe"), mode, "--port", str(port), "--kind", kind, "--json",
                        *map(str, args)], capture_output=True, text=True, timeout=600)
    try:
        return json.loads(r.stdout.strip().splitlines()[-1])
    except (IndexError, ValueError):
        return {"errors": 1, "stderr": r.stderr[-300:]}


def check_bench(name, d, may_evict):
    if d.get("errors") or d.get("corrupt") or (not may_evict and (d.get("missing") or d.get("misses"))):
        problem("%s pfbench: %s" % (name, d))


def load_loop(name, port, kind, may_evict):
    i = 0
    while not STOP.is_set():
        i += 1
        if i % 10 == 0:
            d = pfbench(port, "verify", kind)
            count("mid_run_verifies")
        else:
            d = pfbench(port, "bench", kind, "--clients", (1, 20, 50, 200)[i % 4], "--requests", (20000, 200000, 200000, 200000)[i % 4],
                        "--pipeline", (1, 1, 16, 1)[i % 4], "--get-ratio", 0.8)
            count("pfbench_requests", d.get("requests", 0))
        check_bench(name, d, may_evict)
        STOP.wait(1)


def rude_clients(ports):
    """Connections that vanish (RST) in the middle of a command or a reply."""
    r = random.Random(5)
    junk = (b"*3\r\n$3\r\nSET\r\n$5\r\nrude", b"*2\r\n$3\r\nGET\r\n$5\r\nkey:1\r\n" * 200, b"*1\r\n$5\r\nMULTI\r\n*2\r\n$3\r\nGET",
            b"$$$garbage\r\n", b"")
    while not STOP.wait(0.2):
        try:
            s = socket.create_connection(("127.0.0.1", r.choice(ports)), timeout=10)
            s.sendall(r.choice(junk))
            s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("hh", 1, 0))
            s.close()
            count("dropped_connections")
        except OSError as e:
            if getattr(e, "winerror", None) in CLIENT_OUT_OF_PORTS:
                count("client_port_waits")
            else:
                problem("could not connect: %r" % e)


def main():
    k32.SetThreadExecutionState(0x80000000 | 0x00000001)  # keep the PC awake while this process runs
    servers, hog = [], None
    try:
        for name, kind, args, evict in (("free", "text", (), False), ("limited", "random", ("--maxmemory", "64mb"), True)):
            p, port = ci.start(*args)
            servers.append({"name": name, "kind": kind, "p": p, "port": port, "evict": evict, "samples": []})
            check_bench(name, pfbench(port, "fill", kind), evict)
        log("started: " + ", ".join("%s on port %d (pid %d)" % (s["name"], s["port"], s["p"].pid) for s in servers))
        workers = [Worker(s["name"], s["port"], i * 10 + j, s["evict"]) for i, s in enumerate(servers) for j in range(3)]
        loads = [threading.Thread(target=load_loop, args=(s["name"], s["port"], s["kind"], s["evict"]), daemon=True) for s in servers]
        rude = threading.Thread(target=rude_clients, args=([s["port"] for s in servers],), daemon=True)
        for t in workers + loads + [rude]:
            t.start()
        mon = [ci.Client(s["port"]) for s in servers]
        end, next_squeeze, last_log = time.time() + A.minutes * 60, time.time() + min(30, A.squeeze_every), 0
        low = None
        while time.time() < end:
            time.sleep(1)
            for s, c in zip(servers, mon):
                if s["p"].poll() is not None:
                    problem("%s server EXITED with code %s" % (s["name"], s["p"].returncode))
                    return finish(servers, workers, loads)
                i = ci.info(c, "")
                priv, handles = proc_stats(s["p"])
                s["now"] = (time.time() - T0, int(i["used_memory"]) / 2**20, priv, handles, int(i["evicted_keys"]), i["pf_state"])
                s["samples"].append(s["now"])
            free_mb = int(i["pf_free_ram_bytes"]) >> 20
            if hog:
                low = min(low, servers[0]["now"][1])
                if hog.poll() is not None:
                    log("squeeze %d over: free cache went down to %.0f MB, evicted %d" % (counts["squeezes"], low, servers[0]["now"][4]))
                    hog = None
                    next_squeeze = time.time() + A.squeeze_every - A.squeeze_hold
            elif time.time() >= next_squeeze and time.time() + A.squeeze_hold + 5 < end:
                if free_mb < A.leave_mb + 400:
                    count("skipped_squeezes")  # the user's own programs need the RAM
                    next_squeeze = time.time() + 30
                else:
                    count("squeezes")
                    low = servers[0]["now"][1]
                    hog = subprocess.Popen([os.path.join(BUILD, "pfhog.exe"), "--leave", "%dmb" % A.leave_mb, "--seconds",
                                            str(int(A.squeeze_hold))], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if time.time() - last_log >= 60:
                last_log = time.time()
                log("; ".join("%s used %.0f MB, process %.0f MB, %d handles, %d evicted, %s" % ((s["name"],) + s["now"][1:]) for s in servers)
                    + "; free RAM %d MB; %d replies checked; %d problems" % (free_mb, counts["checked_replies"], len(problems)))
        return finish(servers, workers, loads)
    finally:
        STOP.set()
        if hog and hog.poll() is None:
            hog.kill()
        for s in servers:
            if s["p"].poll() is None:
                s["p"].kill()


def finish(servers, workers, loads):
    log("traffic stopping, checking everything")
    STOP.set()
    for t in workers + loads:
        t.join(300)
        if t.is_alive():
            problem("a client thread is stuck")
    result = {"minutes": round((time.time() - T0) / 60, 1), "servers": {}}
    for s in servers:
        if s["p"].poll() is not None:
            continue
        d = pfbench(s["port"], "verify", s["kind"])
        check_bench(s["name"], d, s["evict"])
        kept = sum(w.final_check() for w in workers if w.port == s["port"])
        S = s["samples"]
        # Compare memory outside the data (process - used) early and late: that is where a leak shows.
        warm = [x for x in S if x[0] > S[-1][0] * 0.1]
        q = max(1, len(warm) // 4)
        med = lambda rows, f: round(statistics.median(f(x) for x in rows), 1)  # noqa: E731
        c = ci.Client(s["port"])
        time.sleep(1)
        result["servers"][s["name"]] = {
            "pfbench_keys_ok": d.get("keys", 0) - d.get("missing", 0), "worker_keys_ok": kept, "corrupt": d.get("corrupt"),
            "evicted": int(ci.info(c, "")["evicted_keys"]),
            "overhead_mb_first_last_quarter": [med(warm[:q], lambda x: x[2] - x[1]), med(warm[-q:], lambda x: x[2] - x[1])],
            "process_mb_first_last_quarter": [med(warm[:q], lambda x: x[2]), med(warm[-q:], lambda x: x[2])],
            "handles_after_clients_left": proc_stats(s["p"])[1],
            "peak_used_mb": round(max(x[1] for x in S), 1), "peak_process_mb": round(max(x[2] for x in S), 1)}
        try:
            c.cmd("SHUTDOWN")
        except (ConnectionError, OSError):
            pass
        try:
            s["p"].wait(20)
        except subprocess.TimeoutExpired:
            problem("%s did not shut down" % s["name"])
    result.update(counts)
    result["problems"] = len(problems)
    log("RESULT " + json.dumps(result, indent=1))
    log("PASSED" if not problems else "FAILED: %d problems" % len(problems))
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
