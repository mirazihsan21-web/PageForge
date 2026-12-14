"""Compares pfcache's two network I/O models on this machine:

    --io iocp     a few worker threads on an I/O completion port (default)
    --io threads  one thread per client

    python engine\\tests\\io_models.py [--rounds 3] [--idle 5000] [--out io.json]

For each model it measures throughput and latency with 1, 50 and 500 active
clients (and 50 with pipelining), then opens --idle extra connections that
each send one PING and stay open, and measures the threads and private
memory the server needs for them and the throughput of 50 active clients
next to them. The two models alternate each round, and medians are reported.
"""
import argparse
import ctypes
import json
import os
import socket
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.abspath(os.path.join(HERE, "..", "build"))

ap = argparse.ArgumentParser()
ap.add_argument("--rounds", type=int, default=3)
ap.add_argument("--idle", type=int, default=5000)
ap.add_argument("--out")
A = ap.parse_args()


class PMC(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)] + [
        (n, ctypes.c_size_t) for n in ("PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage",
                                       "QuotaPagedPoolUsage", "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage",
                                       "PagefileUsage", "PeakPagefileUsage", "PrivateUsage")]


def private_mb(proc):
    c = PMC()
    c.cb = ctypes.sizeof(c)
    f = ctypes.windll.psapi.GetProcessMemoryInfo
    f.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
    if not f(int(proc._handle), ctypes.byref(c), c.cb):
        raise ctypes.WinError()
    return c.PrivateUsage / 2**20


class THREADENTRY32(ctypes.Structure):
    _fields_ = [("dwSize", wintypes.DWORD), ("cntUsage", wintypes.DWORD), ("th32ThreadID", wintypes.DWORD),
                ("th32OwnerProcessID", wintypes.DWORD), ("tpBasePri", wintypes.LONG),
                ("tpDeltaPri", wintypes.LONG), ("dwFlags", wintypes.DWORD)]


def thread_count(pid):
    k = ctypes.windll.kernel32
    k.CreateToolhelp32Snapshot.restype = wintypes.HANDLE
    snap = k.CreateToolhelp32Snapshot(0x4, 0)  # TH32CS_SNAPTHREAD
    e = THREADENTRY32()
    e.dwSize = ctypes.sizeof(e)
    n = 0
    ok = k.Thread32First(snap, ctypes.byref(e))
    while ok:
        if e.th32OwnerProcessID == pid:
            n += 1
        ok = k.Thread32Next(snap, ctypes.byref(e))
    k.CloseHandle(wintypes.HANDLE(snap))
    return n


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start(model):
    port = free_port()
    p = subprocess.Popen([os.path.join(BUILD, "pfcache.exe"), "--port", str(port), "--io", model],
                         stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=tempfile.gettempdir())
    for _ in range(200):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return p, port
        except OSError:
            time.sleep(0.05)
    p.kill()
    raise RuntimeError("pfcache did not start")


def bench(port, mode, *args):
    r = subprocess.run([os.path.join(BUILD, "pfbench.exe"), mode, "--port", str(port), "--keys", "20000",
                        "--size", "1000", "--json", *map(str, args)], capture_output=True, text=True, timeout=600)
    d = json.loads(r.stdout.strip().splitlines()[-1])
    if d.get("errors") or d.get("corrupt"):
        raise RuntimeError("errors from %s: %s" % (mode, d))
    return d


def open_idle(port, n):
    socks = []
    for _ in range(n):
        s = socket.socket()
        # Close with a reset, not FIN: thousands of sockets in TIME_WAIT would
        # use up this PC's client ports for the next round.
        s.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("hh", 1, 0))
        s.connect(("127.0.0.1", port))
        s.settimeout(10)
        s.sendall(b"PING\r\n")
        socks.append(s)
    for s in socks:  # every one of them really is served
        if s.recv(16) != b"+PONG\r\n":
            raise RuntimeError("idle connection got no PONG")
    return socks


def settle(proc, pid):
    time.sleep(1.0)
    return thread_count(pid), private_mb(proc)


def one_round(model):
    p, port = start(model)
    r = {}
    try:
        bench(port, "fill")
        r["threads_quiet"], r["mb_quiet"] = settle(p, p.pid)
        for name, args in (("c1", ["--clients", 1, "--requests", 40000]),
                           ("c50", ["--clients", 50, "--requests", 200000]),
                           ("c50_p16", ["--clients", 50, "--requests", 800000, "--pipeline", 16]),
                           ("c500", ["--clients", 500, "--requests", 200000])):
            d = bench(port, "bench", *args)
            r[name] = {"rps": d["ops"], "p50_us": d["p50_us"], "p99_us": d["p99_us"]}
        t0 = time.perf_counter()
        socks = open_idle(port, A.idle)
        r["idle_open_s"] = time.perf_counter() - t0
        r["threads_idle"], r["mb_idle"] = settle(p, p.pid)
        d = bench(port, "bench", "--clients", 50, "--requests", 200000)
        r["c50_with_idle"] = {"rps": d["ops"], "p50_us": d["p50_us"], "p99_us": d["p99_us"]}
        for s in socks:
            s.close()
        time.sleep(1.5)
        r["threads_after"], r["mb_after"] = settle(p, p.pid)
        v = bench(port, "verify")
        r["verify_ok"] = v["corrupt"] == 0 and v["missing"] == 0
    finally:
        p.kill()
        p.wait()
    return r


def med(rs, *path):
    vals = []
    for r in rs:
        v = r
        for k in path:
            v = v[k]
        vals.append(v)
    return statistics.median(vals)


def main():
    results = {"iocp": [], "threads": []}
    for i in range(A.rounds):
        for model in (("iocp", "threads") if i % 2 == 0 else ("threads", "iocp")):
            print(f"round {i + 1}: {model} ...", flush=True)
            results[model].append(one_round(model))
    print()
    print(f"{'':34}{'iocp':>14}{'threads':>14}")
    rows = [("1 client, req/s", ("c1", "rps")), ("50 clients, req/s", ("c50", "rps")),
            ("50 clients, p99 us", ("c50", "p99_us")), ("50 clients pipeline 16, req/s", ("c50_p16", "rps")),
            ("500 clients, req/s", ("c500", "rps")), ("500 clients, p99 us", ("c500", "p99_us")),
            ("threads, quiet", ("threads_quiet",)), ("private MB, quiet", ("mb_quiet",)),
            (f"threads, {A.idle} idle clients", ("threads_idle",)), (f"private MB, {A.idle} idle", ("mb_idle",)),
            (f"50 clients next to {A.idle} idle, req/s", ("c50_with_idle", "rps")),
            (f"seconds to open {A.idle} idle", ("idle_open_s",)),
            ("threads after they left", ("threads_after",))]
    summary = {}
    for label, path in rows:
        a, b = med(results["iocp"], *path), med(results["threads"], *path)
        summary[label] = {"iocp": a, "threads": b}
        fmt = (lambda x: f"{x:,.1f}") if isinstance(a, float) and a < 1000 else (lambda x: f"{x:,.0f}")
        print(f"{label:34}{fmt(a):>14}{fmt(b):>14}")
    ok = all(r["verify_ok"] for rs in results.values() for r in rs)
    print("\nall data verified byte-exact" if ok else "\nVERIFY FAILED")
    if A.out:
        with open(A.out, "w") as f:
            json.dump({"rounds": results, "summary": summary}, f, indent=1)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
