"""Integration test for pfcache, using only the Python standard library.

    python engine/tests/cache_integration.py [path/to/pfcache.exe]

Starts pfcache on a free port, talks to it over the Redis protocol, and checks
commands, pipelining, expiry, AUTH and - the point of PageForge - that under
memory pressure the cache COMPRESSES values instead of dropping them, and
every value still reads back byte-exact.
"""
import os
import random
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
EXE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "..", "build", "pfcache.exe")
EXTRA = sys.argv[2:]  # e.g. --io threads: run every check against that I/O model


class Client:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=30)
        self.buf = b""

    def _line(self):
        while b"\r\n" not in self.buf:
            d = self.s.recv(1 << 20)
            if not d:
                raise ConnectionError("closed")
            self.buf += d
        line, self.buf = self.buf.split(b"\r\n", 1)
        return line

    def _exact(self, n):
        while len(self.buf) < n:
            d = self.s.recv(1 << 20)
            if not d:
                raise ConnectionError("closed")
            self.buf += d
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def reply(self):
        line = self._line()
        t, rest = line[:1], line[1:]
        if t == b"+":
            return rest.decode()
        if t == b"-":
            return Error(rest.decode())
        if t == b":":
            return int(rest)
        if t == b"$":
            n = int(rest)
            if n < 0:
                return None
            data = self._exact(n + 2)
            return data[:-2]
        if t == b"*":
            n = int(rest)
            return None if n < 0 else [self.reply() for _ in range(n)]
        raise ValueError("bad reply %r" % line)

    @staticmethod
    def encode(*args):
        out = [b"*%d\r\n" % len(args)]
        for a in args:
            if isinstance(a, int):
                a = str(a)
            if isinstance(a, str):
                a = a.encode()
            out.append(b"$%d\r\n%s\r\n" % (len(a), a))
        return b"".join(out)

    def cmd(self, *args):
        self.s.sendall(self.encode(*args))
        return self.reply()

    def pipeline(self, cmds):
        self.s.sendall(b"".join(self.encode(*c) for c in cmds))
        return [self.reply() for _ in cmds]

    def close(self):
        self.s.close()


class Error(str):
    pass


def info(c, section="pageforge"):
    text = c.cmd("INFO", section).decode()
    d = {}
    for ln in text.split("\r\n"):
        if ":" in ln and not ln.startswith("#"):
            k, v = ln.split(":", 1)
            d[k] = v
    return d


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


def start(*extra):
    port = free_port()
    p = subprocess.Popen([EXE, "--port", str(port), *EXTRA, *extra], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(100):
        try:
            socket.create_connection(("127.0.0.1", port), timeout=1).close()
            return p, port
        except OSError:
            time.sleep(0.05)
    p.kill()
    raise RuntimeError("pfcache did not start")


failures = 0


def check(name, cond, detail=""):
    global failures
    print(("  ok    " if cond else "  FAIL  ") + name + ("" if cond else "  " + str(detail)))
    if not cond:
        failures += 1


def test_commands():
    print("commands")
    p, port = start()
    try:
        c = Client(port)
        check("PING", c.cmd("PING") == "PONG")
        check("SET/GET", c.cmd("SET", "k", "v") == "OK" and c.cmd("GET", "k") == b"v")
        check("GET missing", c.cmd("GET", "nope") is None)
        check("binary value", c.cmd("SET", "bin", b"\x00\r\n\xff" * 1000) == "OK" and c.cmd("GET", "bin") == b"\x00\r\n\xff" * 1000)
        check("empty value", c.cmd("SET", "e", "") == "OK" and c.cmd("GET", "e") == b"")
        check("INCR", c.cmd("INCR", "n") == 1 and c.cmd("INCRBY", "n", 41) == 42 and c.cmd("DECR", "n") == 41)
        check("INCR on text fails", isinstance(c.cmd("INCR", "k"), Error))
        check("APPEND", c.cmd("APPEND", "k", "xyz") == 4 and c.cmd("GET", "k") == b"vxyz")
        check("STRLEN", c.cmd("STRLEN", "k") == 4)
        check("GETRANGE", c.cmd("GETRANGE", "k", 1, -1) == b"xyz")
        check("SET NX", c.cmd("SET", "k", "other", "NX") is None and c.cmd("GET", "k") == b"vxyz")
        check("SET XX", c.cmd("SET", "zz", "1", "XX") is None and c.cmd("EXISTS", "zz") == 0)
        check("SET GET", c.cmd("SET", "k", "new", "GET") == b"vxyz")
        check("MSET/MGET", c.cmd("MSET", "a", "1", "b", "2") == "OK" and c.cmd("MGET", "a", "b", "c") == [b"1", b"2", None])
        check("DEL", c.cmd("DEL", "a", "b", "c") == 2)
        check("RENAME", c.cmd("RENAME", "k", "k2") == "OK" and c.cmd("GET", "k2") == b"new" and c.cmd("EXISTS", "k") == 0)
        check("KEYS", sorted(c.cmd("KEYS", "k*")) == [b"k2"])
        check("TYPE", c.cmd("TYPE", "k2") == "string" and c.cmd("TYPE", "nope") == "none")
        check("unknown command", isinstance(c.cmd("LPUSH", "l", "x"), Error))
        check("wrong arity", isinstance(c.cmd("GET"), Error))
        # grow a value across block sizes, many times
        v = b""
        ok = True
        for i in range(200):
            v += bytes([65 + i % 26]) * (i * 37 % 900 + 1)
            c.cmd("SET", "grow", v)
            ok = ok and c.cmd("GET", "grow") == v
        check("value resized 200 times", ok)
        big = os.urandom(3 << 20)
        check("3 MB value", c.cmd("SET", "big", big) == "OK" and c.cmd("GET", "big") == big)
        check("DBSIZE", c.cmd("DBSIZE") == 6, c.cmd("DBSIZE"))
        # inline command, as typed in telnet
        c.s.sendall(b"SET inline \"hello world\"\r\n")
        check("inline command", c.reply() == "OK" and c.cmd("GET", "inline") == b"hello world")
        # pipelining: 5000 commands in one write
        r = c.pipeline([("SET", "p%d" % i, "val%d" % i) for i in range(5000)])
        r2 = c.pipeline([("GET", "p%d" % i) for i in range(5000)])
        check("pipeline 5000", all(x == "OK" for x in r) and all(r2[i] == b"val%d" % i for i in range(5000)))
        s = c.cmd("SCAN", 0, "MATCH", "p1*", "COUNT", 100000)
        check("SCAN", s[0] == b"0" and len(s[1]) == 1111, len(s[1]))
        # transactions: queued, then run as one batch
        r = c.pipeline([("MULTI",), ("SET", "tx", "1"), ("INCR", "tx"), ("GET", "tx"), ("EXEC",)])
        check("MULTI/EXEC", r[0] == "OK" and r[1:4] == ["QUEUED"] * 3 and r[4] == ["OK", 2, b"2"], r)
        r = c.pipeline([("MULTI",), ("SET", "tx", "9"), ("DISCARD",), ("GET", "tx")])
        check("DISCARD", r[2] == "OK" and r[3] == b"2", r)
        check("EXEC without MULTI", str(c.cmd("EXEC")).startswith("ERR EXEC without MULTI"))
        # RESP3 via HELLO: maps and the RESP3 null
        c.s.sendall(Client.encode("HELLO", "3"))
        line = c._line()
        for _ in range(14):
            c.reply()
        check("HELLO 3 answers with a map", line == b"%7")
        c.s.sendall(Client.encode("GET", "nope"))
        check("RESP3 null", c._line() == b"_")
        c.s.sendall(Client.encode("HELLO", "2"))
        check("HELLO 2 switches back", c.reply()[5] == 2 and c.cmd("GET", "nope") is None)
        check("FLUSHALL", c.cmd("FLUSHALL") == "OK" and c.cmd("DBSIZE") == 0)
        check("works after FLUSHALL", c.cmd("SET", "x", "y") == "OK" and c.cmd("GET", "x") == b"y")
        c.close()
    finally:
        p.kill()


def test_expiry():
    print("expiry")
    p, port = start()
    try:
        c = Client(port)
        c.cmd("SET", "t1", "x", "PX", 150)
        c.cmd("SET", "t2", "x")
        c.cmd("EXPIRE", "t2", 100)
        check("TTL", 99 <= c.cmd("TTL", "t2") <= 100 and c.cmd("TTL", "nokey") == -2)
        check("PERSIST", c.cmd("PERSIST", "t2") == 1 and c.cmd("TTL", "t2") == -1)
        c.cmd("SETEX", "t3", 1, "x")
        for i in range(300):
            c.cmd("SET", "bulk%d" % i, "x", "PX", 100)
        time.sleep(0.4)
        check("expired on read", c.cmd("GET", "t1") is None)
        time.sleep(0.9)
        check("expired by background sweep", c.cmd("DBSIZE") == 1, c.cmd("DBSIZE"))
        c.close()
    finally:
        p.kill()


def test_auth():
    print("auth")
    p, port = start("--requirepass", "s3cret")
    try:
        c = Client(port)
        check("NOAUTH before AUTH", str(c.cmd("GET", "x")).startswith("NOAUTH"))
        check("wrong password", str(c.cmd("AUTH", "bad")).startswith("WRONGPASS"))
        check("AUTH", c.cmd("AUTH", "s3cret") == "OK" and c.cmd("SET", "a", "b") == "OK")
        c.close()
    finally:
        p.kill()


def test_clients():
    print("many clients")
    import threading

    p, port = start()
    errs = []

    def worker(n):
        try:
            c = Client(port)
            for i in range(300):
                k = "c%d:%d" % (n, i)
                c.cmd("SET", k, k * 3)
                if c.cmd("GET", k) != (k * 3).encode():
                    errs.append(k)
            c.close()
        except Exception as e:  # noqa
            errs.append(repr(e))

    try:
        ts = [threading.Thread(target=worker, args=(n,)) for n in range(32)]
        [t.start() for t in ts]
        [t.join() for t in ts]
        c = Client(port)
        check("32 clients x 300 keys, no errors", not errs and c.cmd("DBSIZE") == 9600, errs[:3])
        # A client that writes a whole long pipeline before reading any reply
        # (redis-py's pipeline does): pfcache must keep reading while replies
        # wait, or both sides fill their socket buffers and wait forever.
        c.pipeline([("SET", "big:%d" % i, b"v" * 300) for i in range(1000)])
        n = 100000
        c.s.sendall(b"".join(Client.encode("GET", "big:%d" % (i % 1000)) for i in range(n)))
        t = time.time()
        replies = [c.reply() for _ in range(n)]
        check("100,000 pipelined GETs sent before reading: all answered", replies == [b"v" * 300] * n,
              "%d replies" % len(replies))
        print("    100,000 pipelined replies in %.2f s" % (time.time() - t))
        c.close()
        # A client that sends, then half-closes: every command is still answered.
        c = Client(port)
        c.s.sendall(b"".join(Client.encode("GET", "big:%d" % (i % 1000)) for i in range(5000)))
        c.s.shutdown(socket.SHUT_WR)
        check("half-closed client gets all its replies", [c.reply() for _ in range(5000)] == [b"v" * 300] * 5000)
        c.close()
    finally:
        p.kill()


def make_value(i, size):
    # Realistic cache value: JSON-ish text, compressible like real cached data.
    rnd = random.Random(i)
    parts = []
    while sum(len(x) for x in parts) < size:
        parts.append('{"id":%d,"user":"user%05d","score":%d,"tags":["a","b"],"active":true}' % (i, rnd.randrange(100000), rnd.randrange(1000)))
    return ",".join(parts)[:size].encode()


def test_pressure():
    """The headline: 120 MB of values with only 40 MB of RAM 'free'."""
    print("memory pressure (compress, don't drop)")
    p, port = start("--free-mb", "40", "--min-ram", "4mb")
    try:
        c = Client(port)
        n, size = 30000, 4000  # 120 MB of values
        for start_i in range(0, n, 500):
            c.pipeline([("SET", "obj:%d" % i, make_value(i, size)) for i in range(start_i, min(n, start_i + 500))])
        time.sleep(0.5)
        inf = info(c, "")
        used = int(inf["used_memory"])
        plain = int(inf["used_memory_plain_equivalent"])
        print("    values %.0f MB, RAM used %.1f MB, plain cache would use %.0f MB, state %s, evicted %s"
              % (n * size / 2**20, used / 2**20, plain / 2**20, inf["pf_state"], inf["evicted_keys"]))
        check("all keys kept (compressed, not dropped)", c.cmd("DBSIZE") == n and inf["evicted_keys"] == "0", inf["evicted_keys"])
        check("RAM stays near the 40 MB budget", used < 48 * 2**20, used / 2**20)
        check("it is compressing", inf["pf_state"] == "compressing", inf["pf_state"])
        bad = 0
        for start_i in range(0, n, 1000):
            got = c.pipeline([("GET", "obj:%d" % i) for i in range(start_i, min(n, start_i + 1000))])
            bad += sum(1 for j, g in enumerate(got) if g != make_value(start_i + j, size))
        check("every value reads back byte-exact", bad == 0, bad)
        # Pressure eases: no compression needed any more.
        c.cmd("PF.SIMFREE", 1024)
        time.sleep(0.5)
        check("relaxes when RAM frees up", info(c)["pf_state"] == "relaxed", info(c)["pf_state"])
        # Free RAM far below what even compression can reach: another
        # program's shortage must never cost data. It compresses all it can.
        c.cmd("PF.SIMFREE", 12)
        time.sleep(1.5)
        inf = info(c, "")
        print("    at 12 MB free: %d keys, %s evicted, RAM %.1f MB (compressed size %.1f MB)"
              % (c.cmd("DBSIZE"), inf["evicted_keys"], int(inf["used_memory"]) / 2**20, int(inf["pf_compressed_bytes"]) / 2**20))
        check("free-RAM shortage never drops keys", c.cmd("DBSIZE") == n and inf["evicted_keys"] == "0", inf["evicted_keys"])
        check("shrinks to about its compressed size", int(inf["used_memory"]) < int(inf["pf_compressed_bytes"]) + 12 * 2**20)
        check("newest keys intact", c.cmd("GET", "obj:%d" % (n - 1)) == make_value(n - 1, size))
        c.close()
    finally:
        p.kill()


def test_maxmemory_incompressible():
    print("maxmemory with incompressible data")
    p, port = start("--maxmemory", "32mb", "--min-ram", "4mb")
    try:
        c = Client(port)
        for start_i in range(0, 20000, 500):  # 80 MB of random bytes
            c.pipeline([("SET", "r:%d" % i, os.urandom(4000)) for i in range(start_i, start_i + 500)])
        time.sleep(1.0)
        inf = info(c, "")
        used = int(inf["used_memory"])
        print("    %d keys kept, RAM %.1f MB, evicted %s" % (c.cmd("DBSIZE"), used / 2**20, inf["evicted_keys"]))
        check("random data cannot compress -> LRU eviction keeps RAM bounded", used < 40 * 2**20 and int(inf["evicted_keys"]) > 0, used / 2**20)
        c.close()
    finally:
        p.kill()


def wait_exit(p, timeout=30):
    try:
        p.wait(timeout)
        return True
    except subprocess.TimeoutExpired:
        p.kill()
        return False


def test_persistence():
    print("persistence (snapshots)")
    import tempfile
    d = tempfile.mkdtemp(prefix="pfsnap")
    snap = os.path.join(d, "cache.snap")
    big = os.urandom(3 * 2**20)
    binary = bytes(range(256)) * 4

    # 1. Without --snapshot, SAVE explains itself.
    p, port = start()
    try:
        c = Client(port)
        check("SAVE without --snapshot is refused clearly", isinstance(c.cmd("SAVE"), Error) and "snapshot" in c.cmd("SAVE"))
        c.close()
    finally:
        p.kill()

    HK = 501  # hashes made in part 2
    # 2. SAVE, then SHUTDOWN (which saves), then start again: everything is back.
    p, port = start("--snapshot", snap, "--save-every", "0")
    try:
        c = Client(port)
        n = 20000
        for b in range(0, n, 1000):
            c.pipeline([("SET", "k:%d" % i, make_value(i, 700)) for i in range(b, b + 1000)])
        rnd = [os.urandom(1500) for _ in range(10000)]  # 15 MB that cannot compress
        for b in range(0, 10000, 1000):
            c.pipeline([("SET", "r:%d" % i, rnd[i]) for i in range(b, b + 1000)])
        c.cmd("SET", "bin", binary)
        c.cmd("SET", "big", big)
        c.cmd("SET", "empty", "")
        c.cmd("SET", "ttl", "x", "EX", "1000")
        c.cmd("SET", "dies", "x", "PX", "300")
        # Hashes: 500 of 8 fields (binary and empty values too), one with a TTL.
        hashes = {"user:%d" % i: {b"name": b"user %d" % i, b"bio": make_value(i, 300), b"empty": b"",
                                   b"bin": os.urandom(40), b"n": b"%d" % i, b"a": b"1", b"b": b"2", b"c": b"3"}
                  for i in range(500)}
        for k, fields in hashes.items():
            args = []
            for f, v in fields.items():
                args += [f, v]
            c.cmd("HSET", k, *args)
        c.cmd("HSET", "hash_ttl", "f", "v")
        c.cmd("EXPIRE", "hash_ttl", "1000")
        check("SAVE writes the snapshot", c.cmd("SAVE") == "OK" and os.path.exists(snap))
        inf = info(c, "persistence")
        check("INFO persistence reports the save", inf.get("rdb_changes_since_last_save") == "0"
              and int(inf.get("pf_last_save_keys", 0)) == n + 10005 + HK, inf)
        check("LASTSAVE is a recent time", abs(c.cmd("LASTSAVE") - time.time()) < 60)
        print("    %d keys saved in %s ms, %.1f MB on disk" % (int(inf["pf_last_save_keys"]), inf["pf_last_save_ms"],
                                                           int(inf["pf_last_save_bytes"]) / 2**20))
        c.cmd("SET", "after", "saved by SHUTDOWN")
        c.cmd("DEL", "k:0")
        time.sleep(0.4)  # "dies" expires
        c.cmd("SHUTDOWN")
        c.close()
        check("SHUTDOWN exits", wait_exit(p))
    finally:
        p.kill()
    p, port = start("--snapshot", snap)
    try:
        c = Client(port)
        ok = all(v == make_value(i, 700) for i, v in zip(range(1, n), c.cmd("MGET", *["k:%d" % i for i in range(1, n)])))
        check("every value is back after a restart", ok)
        check("random values are back", c.cmd("MGET", *["r:%d" % i for i in range(10000)]) == rnd)
        check("binary, 3 MB and empty values are back", c.cmd("GET", "bin") == binary and c.cmd("GET", "big") == big
              and c.cmd("GET", "empty") == b"")
        check("changes after SAVE were saved by SHUTDOWN", c.cmd("GET", "after") == b"saved by SHUTDOWN" and c.cmd("GET", "k:0") is None)
        ttl = c.cmd("TTL", "ttl")
        check("expiry times survive", 900 < ttl <= 1000, ttl)
        check("expired keys do not come back", c.cmd("EXISTS", "dies") == 0)
        def as_dict(flat):  # RESP2 HGETALL: field, value, field, value...
            return dict(zip(flat[::2], flat[1::2]))
        bad = [k for k, fields in hashes.items() if as_dict(c.cmd("HGETALL", k)) != fields]
        check("every hash is back, field by field", not bad and c.cmd("TYPE", "user:7") == "hash", bad[:3])
        check("a hash's expiry time survives", 900 < c.cmd("TTL", "hash_ttl") <= 1000)
        loaded = info(c, "persistence")
        print("    loaded %s keys in %s ms" % (loaded["pf_loaded_keys"], loaded["pf_load_ms"]))
        # 3. SHUTDOWN NOSAVE keeps the last snapshot as it was.
        c.cmd("SET", "nosave", "1")
        c.cmd("SHUTDOWN", "NOSAVE")
        c.close()
        wait_exit(p)
    finally:
        p.kill()

    # 4. A crash (process killed) after an automatic snapshot loses only what
    #    came after that snapshot.
    p, port = start("--snapshot", snap, "--save-every", "1")
    try:
        c = Client(port)
        check("SHUTDOWN NOSAVE did not save", c.cmd("EXISTS", "nosave") == 0)
        c.cmd("SET", "auto", "saved automatically")
        time.sleep(2.5)
        c.close()
    finally:
        p.kill()  # TerminateProcess: no chance to save
        p.wait()
    p, port = start("--snapshot", snap)
    try:
        c = Client(port)
        check("after a crash, the automatic snapshot is there", c.cmd("GET", "auto") == b"saved automatically"
              and c.cmd("DBSIZE") == n + 10005 + HK, c.cmd("DBSIZE"))
        c.close()
    finally:
        p.kill()
        p.wait()

    # 5. A smaller --maxmemory on restart keeps the most recently used keys.
    p, port = start("--snapshot", snap, "--maxmemory", "16mb")
    try:
        c = Client(port)
        used = int(info(c, "")["used_memory"])
        check("loading into a smaller limit keeps the newest keys and the limit",
              c.cmd("GET", "auto") == b"saved automatically" and c.cmd("DBSIZE") < n + 10005 + HK and used < 20 * 2**20,
              (c.cmd("DBSIZE"), used / 2**20))
        c.cmd("SHUTDOWN", "NOSAVE")
        c.close()
        wait_exit(p)
    finally:
        p.kill()

    # 6. A damaged snapshot is set aside, never half-loaded.
    with open(snap, "r+b") as f:
        f.seek(os.path.getsize(snap) // 2)
        b = f.read(1)
        f.seek(-1, 1)
        f.write(bytes([b[0] ^ 0xFF]))
    p, port = start("--snapshot", snap)
    try:
        c = Client(port)
        check("a damaged snapshot starts empty and is kept as .bad", c.cmd("DBSIZE") == 0 and os.path.exists(snap + ".bad"))
        c.close()
    finally:
        p.kill()
        p.wait()
    with open(snap + ".bad", "rb") as f:
        data = f.read()
    with open(snap, "wb") as f:
        f.write(data[: len(data) // 3])  # cut off, as if the disk filled up
    p, port = start("--snapshot", snap)
    try:
        c = Client(port)
        check("a cut-off snapshot starts empty too", c.cmd("DBSIZE") == 0)
        c.close()
    finally:
        p.kill()
        p.wait()

    # 7. Crash in the middle of SAVE, many times: thanks to "write a temp file,
    #    flush, then rename", the snapshot on disk is always the old one or the
    #    new one, complete, never a mix.
    for f in (snap, snap + ".bad"):
        if os.path.exists(f):
            os.remove(f)
    p, port = start("--snapshot", snap, "--save-every", "0")
    try:
        c = Client(port)
        for b in range(0, 40000, 1000):
            c.pipeline([("SET", "c:%d" % i, make_value(i, 1000)) for i in range(b, b + 1000)])
        c.cmd("SAVE")
        c.close()
    finally:
        p.kill()
        p.wait()
    rnd = random.Random(7)
    intact, saved_before_kill, have = 0, 0, 40000
    for round_ in range(9):
        p, port = start("--snapshot", snap, "--save-every", "0")
        try:
            c = Client(port)
            if round_:
                # The kill came either before the rename (old snapshot) or after
                # it (new snapshot, one key more). Anything else is a torn file.
                n2 = c.cmd("DBSIZE")
                ok = n2 in (have, have + 1) and not os.path.exists(snap + ".bad")
                intact += ok
                saved_before_kill += n2 == have + 1
                have = n2
            if round_ == 8:
                break
            c.cmd("SET", "c:new%d" % round_, "x")  # so this round's snapshot differs
            c.s.sendall(Client.encode("SAVE"))  # do not wait for the reply
            time.sleep(rnd.uniform(0.0, 0.15))
        finally:
            p.kill()  # mid-save, or just after
            p.wait()
    print("    %d of 8 kills came after the rename, %d before it" % (saved_before_kill, 8 - saved_before_kill))
    check("8 crashes in the middle of SAVE: the snapshot was complete every time", intact == 8, intact)
    import shutil
    shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    if not os.path.exists(EXE):
        sys.exit("pfcache.exe not found at %s - build first" % EXE)
    test_commands()
    test_expiry()
    test_auth()
    test_clients()
    test_pressure()
    test_maxmemory_incompressible()
    test_persistence()
    print("FAILED: %d" % failures if failures else "all passed")
    sys.exit(1 if failures else 0)
