"""Side-by-side benchmark: pfcache vs a real Redis server, both native on Windows.

    python engine/tests/compat/vs_redis.py path/to/redis-server.exe [--rounds 3] [--out results.json]

Same client (pfbench), same machine, same data. Runs alternate between the two
servers and the MEDIAN of the rounds is reported. Process memory is what
Windows charges the process (private bytes), not the server's own number.
"""
import argparse
import ctypes
import json
import os
import socket
import statistics
import subprocess
import tempfile
import time
from ctypes import wintypes

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.abspath(os.path.join(HERE, "..", "..", "build"))
ap = argparse.ArgumentParser()
ap.add_argument("redis")
ap.add_argument("--rounds", type=int, default=3)
ap.add_argument("--keys", type=int, default=100000)
ap.add_argument("--size", type=int, default=1000)
ap.add_argument("--limit", type=int, default=40, help="maxmemory in MB for the limited scenarios")
ap.add_argument("--out")
A = ap.parse_args()


class PMC(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("PageFaultCount", wintypes.DWORD)] + [
        (n, ctypes.c_size_t) for n in ("PeakWorkingSetSize", "WorkingSetSize", "QuotaPeakPagedPoolUsage", "QuotaPagedPoolUsage",
                                       "QuotaPeakNonPagedPoolUsage", "QuotaNonPagedPoolUsage", "PagefileUsage",
                                       "PeakPagefileUsage", "PrivateUsage")]


def private_mb(proc):
    c = PMC()
    c.cb = ctypes.sizeof(c)
    f = ctypes.windll.psapi.GetProcessMemoryInfo
    f.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD]
    if not f(int(proc._handle), ctypes.byref(c), c.cb):
        raise ctypes.WinError()
    return c.PrivateUsage / 2**20


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def start(which, limit_mb):
    port = free_port()
    if which == "redis":
        cmd = [os.path.abspath(A.redis), "--port", str(port), "--bind", "127.0.0.1", "--save", "", "--appendonly", "no"]
        if limit_mb:
            cmd += ["--maxmemory", "%dmb" % limit_mb, "--maxmemory-policy", "allkeys-lru"]
    else:
        cmd = [os.path.join(BUILD, "pfcache.exe"), "--port", str(port)]
        if limit_mb:
            cmd += ["--maxmemory", "%dmb" % limit_mb]
    p = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, cwd=tempfile.gettempdir())
    for _ in range(200):
        if p.poll() is not None:
            raise RuntimeError("%s exited with %s" % (which, p.returncode))
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return p, port
        except OSError:
            time.sleep(0.05)
    p.kill()
    raise RuntimeError(which + " did not start")


def bench(port, mode, *args):
    r = subprocess.run([os.path.join(BUILD, "pfbench.exe"), mode, "--port", str(port), "--keys", str(A.keys),
                        "--size", str(A.size), "--json", *map(str, args)], capture_output=True, text=True, timeout=600)
    d = json.loads(r.stdout.strip().splitlines()[-1])
    if d.get("errors") or d.get("corrupt"):
        raise RuntimeError("errors from %s: %s" % (mode, d))
    return d


def run(which, limit, kind):
    p, port = start(which, limit)
    try:
        bench(port, "fill", "--kind", kind)
        time.sleep(1.5)
        out = {"mem_mb": private_mb(p)}
        if limit:
            v = bench(port, "verify", "--kind", kind)
            out["kept"] = v["keys"] - v["missing"]
            b = bench(port, "bench", "--kind", kind, "--clients", 50, "--requests", 200000, "--get-ratio", 1)
            out["hit_pct"] = 100.0 * b["hits"] / (b["hits"] + b["misses"])
            out["ops_50"] = b["ops"]
            out["p99_us"] = b["p99_us"]
            out["mem_after_mb"] = private_mb(p)
        else:
            for name, c, n, pl in (("1", 1, 50000, 1), ("50", 50, 200000, 1), ("50p16", 50, 2000000, 16)):
                b = bench(port, "bench", "--kind", kind, "--clients", c, "--requests", n, "--pipeline", pl)
                out["ops_" + name] = b["ops"]
                out["p50_us_" + name] = b["p50_us"]
                out["p99_us_" + name] = b["p99_us"]
        return out
    finally:
        p.kill()
        p.wait()


SCENARIOS = [("plenty of RAM, text values", 0, "text"),
             ("maxmemory %d MB, text values" % A.limit, A.limit, "text"),
             ("maxmemory %d MB, random values (cannot compress)" % A.limit, A.limit, "random")]
results = {}
for title, limit, kind in SCENARIOS:
    rows = {"pfcache": [], "redis": []}
    for i in range(A.rounds):
        for w in (("pfcache", "redis") if i % 2 == 0 else ("redis", "pfcache")):
            rows[w].append(run(w, limit, kind))
    print("\n== %s (%d keys x %d bytes, median of %d; [min..max])" % (title, A.keys, A.size, A.rounds))
    results[title] = {}
    for m in rows["pfcache"][0]:
        line = "  %-14s" % m
        results[title][m] = {}
        for w in ("pfcache", "redis"):
            v = [r[m] for r in rows[w]]
            results[title][m][w] = v
            line += "  %s %10.1f [%.1f..%.1f]" % (w, statistics.median(v), min(v), max(v))
        print(line, flush=True)
if A.out:
    with open(A.out, "w", encoding="utf-8") as f:
        json.dump(results, f, indent=1)
