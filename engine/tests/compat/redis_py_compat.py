"""Compatibility test: the official Python client (redis-py) against pfcache.

    pip install redis
    python engine/tests/compat/redis_py_compat.py [port] [2|3]   (RESP version, default 3)

Exercises what applications typically do with redis-py: connect (the client
sends its own handshake commands), strings, counters, expiry, pipelines,
transactions-free batching, connection pools, many threads, decode_responses,
scan_iter, info(), and error handling.
"""
import sys
import threading
import time

import redis

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 6379
failures = 0


def check(name, fn):
    global failures
    try:
        ok = fn()
        detail = ""
    except Exception as e:  # noqa
        ok, detail = False, "%s: %s" % (type(e).__name__, e)
    print(("  ok    " if ok else "  FAIL  ") + name + ("" if ok else "  " + detail))
    if not ok:
        failures += 1


def _raises(exc, fn):
    try:
        fn()
    except exc:
        return True
    return False


def _scan_ok():
    r.mset({"scan:%d" % i: i for i in range(500)})
    got = set(r.scan_iter(match="scan:*", count=50))
    return len(got) == 500


def _pipeline(transaction):
    p = r.pipeline(transaction=transaction)
    for i in range(1000):
        p.set("pp:%d" % i, i)
    p.get("pp:999")
    res = p.execute()
    return res[-1] == b"999" and all(x is True for x in res[:-1])


def _threads():
    pool = redis.ConnectionPool(port=PORT, max_connections=20, protocol=PROTO)
    errs = []

    def work(n):
        c = redis.Redis(connection_pool=pool)
        for i in range(200):
            k = "th:%d:%d" % (n, i)
            c.set(k, k)
            if c.get(k) != k.encode():
                errs.append(k)

    ts = [threading.Thread(target=work, args=(n,)) for n in range(20)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    return not errs



PROTO = int(sys.argv[2]) if len(sys.argv) > 2 else 3
r = redis.Redis(port=PORT, protocol=PROTO)
s = redis.Redis(port=PORT, decode_responses=True, protocol=PROTO)

print("redis-py %s against port %d, RESP%d" % (redis.__version__, PORT, PROTO))
check("ping", lambda: r.ping() is True)
check("flushdb", lambda: r.flushdb() is True)
check("set/get bytes", lambda: r.set("a", b"\x00\x01") and r.get("a") == b"\x00\x01")
check("decode_responses", lambda: s.set("t", "héllo") and s.get("t") == "héllo")
check("get missing", lambda: r.get("missing") is None)
check("set ex/px", lambda: r.set("e", 1, ex=100) and 99 <= r.ttl("e") <= 100 and r.set("p", 1, px=5000) and r.pttl("p") > 4000)
check("set nx/xx", lambda: r.set("a", "x", nx=True) is None and r.set("zz", "x", xx=True) is None)
check("set get=True", lambda: r.set("a", "new", get=True) == b"\x00\x01")
check("setex/psetex", lambda: r.setex("se", 50, "v") and r.psetex("pe", 50000, "v") and r.ttl("se") > 0)
check("setnx", lambda: r.setnx("nx1", "v") is True and r.setnx("nx1", "w") is False)
check("getset/getdel", lambda: r.getset("gs", "1") is None and r.getset("gs", "2") == b"1" and r.getdel("gs") == b"2" and not r.exists("gs"))
check("incr/decr/incrby", lambda: r.incr("n") == 1 and r.incrby("n", 10) == 11 and r.decr("n") == 10 and r.decrby("n", 5) == 5)
check("incr non-int raises", lambda: _raises(redis.ResponseError, lambda: r.incr("t")))
check("append/strlen/getrange", lambda: r.set("s", "hello") and r.append("s", " world") == 11 and r.strlen("s") == 11 and r.getrange("s", 0, 4) == b"hello")
check("mset/mget", lambda: r.mset({"m1": "1", "m2": "2"}) and r.mget(["m1", "m2", "m3"]) == [b"1", b"2", None])
check("exists/delete", lambda: r.exists("m1", "m2", "nope") == 2 and r.delete("m1", "m2") == 2)
check("unlink", lambda: r.set("u", 1) and r.unlink("u") == 1)
check("expire/persist/ttl", lambda: r.set("x", 1) and r.expire("x", 100) and r.persist("x") and r.ttl("x") == -1)
check("expireat/pexpire", lambda: r.expireat("x", int(time.time()) + 100) and r.pexpire("x", 100000) and r.pttl("x") > 90000)
check("ttl missing = -2", lambda: r.ttl("never") == -2)
check("type", lambda: r.type("x") == b"string" and r.type("never") == b"none")
check("rename/renamenx", lambda: r.rename("x", "y") and r.renamenx("y", "s") is False and r.exists("y") == 1)
check("keys pattern", lambda: sorted(s.keys("m*")) == [] and "y" in s.keys("*"))
check("scan_iter", lambda: _scan_ok())
check("dbsize", lambda: r.dbsize() == len(r.keys("*")))
check("info()", lambda: "used_memory" in r.info() and r.info("pageforge")["pf_state"] in ("relaxed", "compressing", "shedding"))
check("info keyspace parsed", lambda: r.info("keyspace")["db0"]["keys"] == r.dbsize())
check("config_get", lambda: "maxmemory" in r.config_get("maxmemory"))
check("memory_usage", lambda: r.memory_usage("y") > 0)
check("time", lambda: abs(r.time()[0] - time.time()) < 5)
check("echo", lambda: r.echo("hi") == b"hi")
check("unknown command raises", lambda: _raises(redis.ResponseError, lambda: r.lpush("l", 1)))
check("hset/hget/hgetall", lambda: r.hset("h", mapping={"a": "1", "b": b"\x00\xff"}) == 2 and r.hget("h", "b") == b"\x00\xff" and r.hgetall("h") == {b"a": b"1", b"b": b"\x00\xff"})
check("hset existing field = 0 added", lambda: r.hset("h", "a", "2") == 0 and s.hget("h", "a") == "2")
check("hmget/hlen/hexists/hstrlen", lambda: r.hmget("h", ["a", "zz"]) == [b"2", None] and r.hlen("h") == 2 and r.hexists("h", "a") and not r.hexists("h", "zz") and r.hstrlen("h", "b") == 2)
check("hkeys/hvals", lambda: sorted(s.hkeys("h")) == ["a", "b"] and len(r.hvals("h")) == 2)
check("hincrby/hincrbyfloat", lambda: r.hincrby("h", "n", 5) == 5 and r.hincrby("h", "n", -2) == 3 and abs(r.hincrbyfloat("h", "f", 0.1) - 0.1) < 1e-12 and abs(r.hincrbyfloat("h", "f", 0.2) - 0.3) < 1e-12)
check("hsetnx", lambda: r.hsetnx("h", "a", "x") == 0 and r.hsetnx("h", "new", "x") == 1)
check("hscan_iter", lambda: dict(s.hscan_iter("h", match="a*")) == {"a": "2"})
check("type hash", lambda: r.type("h") == b"hash")
check("WRONGTYPE both ways", lambda: _raises(redis.ResponseError, lambda: r.get("h")) and _raises(redis.ResponseError, lambda: r.hget("y", "a")))
check("hdel to empty removes key", lambda: r.hset("h2", "only", "1") == 1 and r.hdel("h2", "only", "nope") == 1 and r.exists("h2") == 0)
check("hash expire + rename", lambda: r.expire("h", 100) and r.rename("h", "h3") and r.ttl("h3") > 90 and r.hlen("h3") == 5)
check("1 MB hash field", lambda: r.hset("hb", "f", b"y" * (1 << 20)) == 1 and r.hget("hb", "f") == b"y" * (1 << 20))
check("pipeline (no transaction)", lambda: _pipeline(False))
check("1 MB value", lambda: r.set("big", b"x" * (1 << 20)) and r.get("big") == b"x" * (1 << 20))
check("connection pool, 20 threads", _threads)
check("client_setname/getname", lambda: r.client_setname("app") is True)
check("select 0", lambda: redis.Redis(port=PORT, db=0, protocol=PROTO).ping())
check("db 1 refused clearly", lambda: _raises(redis.ResponseError, lambda: redis.Redis(port=PORT, db=1, protocol=PROTO).ping()))


check("pipeline() default = MULTI/EXEC transaction", lambda: _pipeline(True))
check("transaction result values", lambda: r.pipeline().set("tx", 5).incr("tx").get("tx").execute() == [True, 6, b"6"])
check("watch refused clearly", lambda: _raises(redis.ResponseError, lambda: r.pipeline().watch("tx")))

print("FAILED: %d" % failures if failures else "all passed")
sys.exit(1 if failures else 0)
