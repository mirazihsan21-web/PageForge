"""End-to-end test of pfcache as a Windows service. Needs an administrator
terminal (installing a service needs admin rights).

    python engine\\tests\\service_test.py

It installs a throw-away service named pfcache-test on port 6393 and checks
that it starts, serves data, runs as LocalService, stops cleanly, keeps its
data across a restart and a crash (snapshot), restarts by itself after a
crash, and uninstalls. It removes the service at the end even
if a check fails. Your own "pfcache" service, if you have one, is not touched.
"""
import ctypes
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
BUILD = os.path.join(HERE, "..", "build")
PFCACHE = os.path.abspath(os.path.join(BUILD, "pfcache.exe"))
PFBENCH = os.path.abspath(os.path.join(BUILD, "pfbench.exe"))
NAME, PORT = "pfcache-test", 6393
LOG = os.path.join(os.environ.get("ProgramData", r"C:\ProgramData"), "PageForge", NAME + ".log")
SNAP = os.path.join(os.path.dirname(LOG), NAME + ".snap")

failures = []


def check(ok, what):
    print(("  ok    " if ok else "  FAIL  ") + what)
    if not ok:
        failures.append(what)


def run(*args):
    p = subprocess.run(list(args), capture_output=True, text=True)
    return p.returncode, (p.stdout + p.stderr).strip()


def svc(*args):
    return run(PFCACHE, "service", *args, "--name", NAME)


def status():
    rc, out = svc("status")
    state, pid = "missing", 0
    if rc == 0:
        first = out.splitlines()[0]
        state = first.split(": ", 1)[1].split()[0].rstrip(",")
        if "(pid " in first:
            pid = int(first.split("(pid ")[1].split(")")[0])
    return state, pid


def bench(cmd, keys=5000):
    rc, out = run(PFBENCH, cmd, "--port", str(PORT), "--keys", str(keys), "--size", "500", "--json")
    try:
        return json.loads(out.splitlines()[-1])
    except (ValueError, IndexError):
        return {"error": out}


def process_user(pid):
    rc, out = run("tasklist", "/v", "/fo", "csv", "/nh", "/fi", f"PID eq {pid}")
    return out


def main():
    if not ctypes.windll.shell32.IsUserAnAdmin():
        print("Run this from a terminal opened with 'Run as administrator'.")
        return 2
    if not os.path.exists(PFCACHE):
        print("Build first: pfcache.exe not found at", PFCACHE)
        return 2
    if status()[0] != "missing":
        print(f"Removing a {NAME} service left over from an earlier run")
        svc("uninstall")

    try:
        print("1. install")
        for f in (SNAP, SNAP + ".bad"):
            if os.path.exists(f):
                os.remove(f)
        rc, out = run(PFCACHE, "service", "install", "--name", NAME, "--port", str(PORT), "--maxmemory", "64mb",
                      "--snapshot", SNAP, "--save-every", "1")
        print("   " + out.replace("\n", "\n   "))
        check(rc == 0, "install succeeds")
        rc, out = svc("install")
        check(rc != 0 and "already exists" in out, "a second install is refused with a clear message")
        rc, out = run("sc", "qc", NAME)
        check("AUTO_START" in out, "start type is automatic (starts with Windows)")
        check("LocalService" in out, "runs as the LocalService account")

        print("2. start and serve data")
        rc, out = svc("start")
        print("   " + out)
        state, pid = status()
        check(rc == 0 and state == "running" and pid > 0, "service is running")
        check("LOCAL SERVICE" in process_user(pid).upper(), "the process really runs as LOCAL SERVICE")
        r = bench("fill")
        check(r.get("errors", 1) == 0, "fill 5,000 keys")
        r = bench("verify")
        check(all(r.get(k, 1) == 0 for k in ("corrupt", "missing", "errors")), f"verify all keys byte-exact ({r})")

        print("3. stop and start again")
        rc, out = svc("stop")
        check(rc == 0 and status()[0] == "stopped", "stop works")
        check(os.path.exists(SNAP), "stopping the service saved a snapshot")
        rc, out = svc("start")
        state, pid = status()
        check(rc == 0 and state == "running", "start again works")
        r = bench("verify")
        check(all(r.get(k, 1) == 0 for k in ("corrupt", "missing", "errors")),
              f"all 5,000 keys survived the restart, byte-exact ({r})")

        print("4. crash recovery (killing the process)")
        r = bench("fill", 6000)  # 1,000 more keys, then let the automatic snapshot (every 1 s) catch them
        check(r.get("errors", 1) == 0, "write 1,000 more keys")
        time.sleep(3)
        run("taskkill", "/F", "/PID", str(pid))
        new_pid, waited = 0, 0
        while waited < 20:
            time.sleep(1)
            waited += 1
            state, new_pid = status()
            if state == "running" and new_pid and new_pid != pid:
                break
        check(state == "running" and new_pid != pid, f"Windows restarted it by itself after {waited} s")
        r = bench("verify", 6000)
        check(all(r.get(k, 1) == 0 for k in ("corrupt", "missing", "errors")),
              f"all 6,000 keys survived the crash, from the automatic snapshot ({r})")

        print("5. log file")
        text = open(LOG, encoding="utf-8", errors="replace").read() if os.path.exists(LOG) else ""
        check("starting as Windows service" in text and "ready on" in text and "stopped" in text,
              f"log written to {LOG}")
    finally:
        print("6. uninstall")
        rc, out = svc("uninstall")
        print("   " + out)
        check(rc == 0 and status()[0] == "missing", "uninstall removes the service")
        for f in (SNAP, SNAP + ".bad"):
            if os.path.exists(f):
                os.remove(f)

    print()
    print("PASSED" if not failures else f"FAILED: {len(failures)} check(s)")
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
