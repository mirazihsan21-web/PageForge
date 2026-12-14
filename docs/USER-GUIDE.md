# PageForge Cache: user guide

## Install

Unzip `PageForge-1.0.0-win64.zip` anywhere, for example `C:\Tools\PageForge`. Nothing else is needed for the cache itself: the programs are statically linked, so no Visual C++ or MinGW runtime is required. The dashboard needs [Node.js](https://nodejs.org) 18 or newer.

Windows may show a SmartScreen warning the first time, because the programs are not code-signed. Choose *More info → Run anyway*, or build them yourself (see the README).

## Start and stop

* **Double-click `Start cache.cmd`**, or run `bin\pfcache.exe` in a terminal. It prints `ready on 127.0.0.1:6379`.
* **Stop:** press Ctrl+C in its window, or send the `SHUTDOWN` command.
* **From the dashboard:** run `Start dashboard.cmd`, open the *Cache server* tab, and press *Start the cache*.

### Options

| Option | Default | Meaning |
|---|---|---|
| `--port N` | 6379 | TCP port. Use another if a Redis server already runs on 6379. |
| `--bind ADDR` | 127.0.0.1 | Listen address. `0.0.0.0` accepts other computers; **always set a password then**. |
| `--requirepass PW` | none | Clients must `AUTH PW` first. |
| `--maxmemory SIZE` | none | Hard limit on the RAM the cache uses (values, compressed copies and index). Above it, least-recently-used keys are dropped. Example: `512mb`, `2gb`. |
| `--reserve SIZE` | max(512 MB, 10% of RAM) | Free RAM to leave for other programs. When Windows' free RAM falls below this, the cache compresses. |
| `--capacity SIZE` | 2gb | The most value data the cache can address. This is address space only, not RAM. |
| `--min-ram SIZE` | 8mb | Values always kept uncompressed (the hottest). With `--maxmemory`, the default is a tenth of that limit if it is less than 8 MB. |
| `--no-compress` | off | Behave like a plain cache, to compare. |
| `--stats MS` | off | Print a JSON stats line every MS milliseconds (used by the dashboard). |
| `--log FILE` | console | Append messages to FILE instead of the terminal. |
| `--snapshot FILE` | none | Keep the data across restarts: load FILE at start; save it every `--save-every` seconds if anything changed, on `SAVE`, and when pfcache stops. |
| `--save-every S` | 300 | Seconds between automatic snapshots. `0` = only on `SAVE` and when stopping. |
| `--io MODEL` | iocp | `iocp`: a few worker threads on an I/O completion port serve every client. `threads`: one thread per client (the older model, kept for comparison). |
| `--io-threads N` | one per CPU core | IOCP worker threads (2 to 16 by default). |
| `--max-clients N` | 10000 | Connections above this are refused. |

Sizes accept `kb`, `mb`, `gb`.

### Run it as a Windows service

A service starts with Windows, before anyone logs in, and keeps running after you log out. Open a terminal with **Run as administrator**, go to the PageForge folder, and run:

```bat
bin\pfcache.exe service install --port 6379 --maxmemory 1gb
bin\pfcache.exe service start
```

Any option from the table above can follow `service install`; it is saved with the service. Then:

| Command | What it does |
|---|---|
| `pfcache service status` | running or stopped, its process id, and the saved command line (no admin needed) |
| `pfcache service stop` / `start` | stop or start it now (admin) |
| `pfcache service uninstall` | stop it and remove it (admin) |
| `--name NAME` | add to any of these to run several caches side by side, e.g. `--name cache2 --port 6380` |

What the service does for you:

* **Starts automatically** with Windows.
* **Restarts itself** if it crashes: after 5 s, then 10 s, then 30 s. The count resets after a day without failures.
* **Runs with few rights**, as Windows' built-in *LocalService* account, not as you or as an administrator.
* **Logs** to `%ProgramData%\PageForge\pfcache.log` (`C:\ProgramData\PageForge\pfcache.log`), unless you give `--log`.

Things to know:

* **Keep the folder where it is.** The service runs `pfcache.exe` from where it was installed. To move the folder: uninstall, move, install again.
* **Not inside your user folder.** *LocalService* cannot read `C:\Users\you\...` (Downloads, Desktop), so `install` refuses there. Use a folder such as `C:\PageForge`.
* **To change options:** uninstall, then install again with the new options.
* **Passwords are visible to other local users.** A `--requirepass` password is saved in the service settings, which other users of this PC can read (`sc qc pfcache`).
* **Keep the data across restarts** by adding `--snapshot C:\ProgramData\PageForge\pfcache.snap` to `install`. That folder is already writable by the service. Without `--snapshot`, the cache starts empty after every restart.

`python engine\tests\service_test.py` (admin terminal, from the source tree) checks all of this end to end. It installs a throw-away service named `pfcache-test` on port 6393, checks it, and removes it.

### Start it at login instead (no admin)

To run it only while you are logged in, and without admin rights, use a scheduled task. Run once in a terminal, changing the path to yours:

```bat
schtasks /create /tn "PageForge Cache" /sc onlogon /tr "\"C:\Tools\PageForge\bin\pfcache.exe\" --port 6379 --maxmemory 1gb"
```

To remove it: `schtasks /delete /tn "PageForge Cache" /f`.

### Keep the data across restarts

```bat
bin\pfcache.exe --snapshot C:\PageForge\data\cache.snap
```

* **At start** it loads the file, if there is one, before answering anyone.
* **It saves** every 5 minutes if anything changed (`--save-every`), when you send `SAVE`, and when it stops: Ctrl+C, `SHUTDOWN`, a service stop or Windows shutting down. Closing the window also saves, but Windows allows only about 5 seconds for it, so for big caches stop with Ctrl+C. `SHUTDOWN NOSAVE` stops without saving.
* **A crash** (the process killed, a power cut) loses only what changed since the last snapshot. The file itself is never left half-written: pfcache writes `cache.snap.tmp`, flushes it to the disk, then swaps it in.
* **A damaged file** (for example a disk error) is detected by its checksum. pfcache renames it to `cache.snap.bad`, logs why, and starts empty rather than serving half the data.
* **`SAVE` pauses the cache** for about 0.2 s per 100,000 keys of 1 KB. `INFO persistence` shows the last save: time, keys, size, duration, and changes since.

## Connect from your program

Use any Redis client library and point it at the port.

**Python**
```python
import redis
r = redis.Redis(host="127.0.0.1", port=6379)   # password="..." if you set one
r.set("session:42", payload, ex=1800)
data = r.get("session:42")
```

**Node.js**
```js
import { createClient } from "redis";
const r = createClient({ url: "redis://127.0.0.1:6379" });
await r.connect();
await r.set("page:/home", html, { EX: 300 });
```

**C# (.NET)**
```csharp
var db = ConnectionMultiplexer.Connect("127.0.0.1:6379").GetDatabase();
db.StringSet("user:1", json, TimeSpan.FromMinutes(10));
```

Tested with redis-py 8.2, node-redis 6.4, `redis-cli` and `redis-benchmark` 7.4. Supported commands are listed in the README and in `pfcache --help`. Transactions (`MULTI`/`EXEC`, which redis-py's `pipeline()` uses by default) work; `WATCH` does not. Values are strings or hashes. Strings cover caching of pages, API responses, serialized objects, counters and rate limits (`INCR` + `EXPIRE`). Hashes hold an object's fields under one key, such as a session or a user profile (`HSET user:7 name Ana visits 3`, `HINCRBY user:7 visits 1`, `HGETALL user:7`); `EXPIRE` works on the whole hash. Commands for lists and sets are answered with `ERR unknown command`.

## See what it is doing

```console
> redis-cli info pageforge
pf_state:compressing             relaxed | compressing | shedding (only with --maxmemory)
pf_ram_pages_bytes:10895360      values held uncompressed in RAM
pf_compressed_bytes:29360128     compressed copies
pf_saving_factor:2.88            plain cache size / actual RAM
...
> redis-cli info memory           used_memory, used_memory_plain_equivalent, maxmemory
> redis-cli info stats            hits, misses, evicted_keys, expired_keys
```

The dashboard's *Cache server* tab shows the same numbers live, as a chart.

## Test it on your machine

```bat
bin\pfbench.exe fill   --keys 100000 --size 1000     :: write 95 MB of test values
bin\pfbench.exe verify --keys 100000 --size 1000     :: read them back, compare every byte
bin\pfbench.exe bench  -c 50 -n 200000               :: requests/sec and latency
bin\pfhog.exe --leave 1500mb --seconds 30            :: take real RAM away for 30 s
```

`pfbench` works with any Redis-protocol server, so you can compare pfcache with Redis or Memurai on the same machine. `python engine\tests\compat\vs_redis.py path\to\redis-server.exe` runs the whole comparison from the README. For a deterministic squeeze without starving the whole PC, use the testing command `PF.SIMFREE 40`: the cache then behaves as if only 40 MB were free. `PF.SIMFREE 0` returns to real free RAM.

## Troubleshooting

| Problem | Fix |
|---|---|
| `port 6379 is already in use` | Another pfcache or Redis is running. Stop it, or use `--port 6380`. A pfcache service may be running: `pfcache service status`. |
| `service start` says *did not start* | Read the log, `C:\ProgramData\PageForge\pfcache.log`. Usually the port is taken. |
| `Access is denied` on `service ...` | Open the terminal with *Run as administrator*. |
| Log says *snapshot ... is unusable* | The file was damaged. It was kept as `FILE.bad`; the cache started empty and saves a fresh snapshot later. |
| `SAVE` fails with *cannot create ... .tmp* | The folder does not exist or pfcache may not write there. For the service, use `C:\ProgramData\PageForge\`. |
| Clients get `NOAUTH Authentication required` | The cache was started with `--requirepass`; pass the password to the client. |
| `OOM command not allowed` | One value is larger than `--maxmemory` allows even with every other key dropped. Raise the limit. |
| Keys disappear | Only `--maxmemory` or `EXPIRE`/`EX` remove keys. Check `evicted_keys` and `expired_keys` in `INFO stats`. |
| The dashboard says *engine not built* | The dashboard looks for the programs in `bin\` (package) or `engine\build\` (source tree). |
| Slower than usual | Under memory pressure, reading a compressed value costs a page fault (~15–30 µs). `INFO pageforge` shows `pf_state:compressing`. Free RAM or set a bigger `--reserve` to reduce compression. |
