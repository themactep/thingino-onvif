#!/usr/bin/env python3
"""wsd-pidfile-race.py -- start wsd_simple_server the way the firmware's
S96onvif_discovery does, many times, and count the starts that leave no
daemon running.

    wsd-pidfile-race.py TREE [--runs N] [--no-m] [--busybox PATH]

TREE is a host build of thingino-onvif (wsd_simple_server and res/). The
script re-runs itself as PID 1 of a new user, PID, mount and network
namespace (unshare -rnpfm --mount-proc), where it reaps orphans as BusyBox
init's main loop does after boot (wait, reap, sleep 1 s; --boot: at once,
as during rcS), puts 192.0.2.2/24 on a dummy onvif0, and runs
    start-stop-daemon -S -b [-m] -p PIDFILE -x wsd_simple_server -- -i onvif0 ... -p PIDFILE
--runs times (default 50) with the host build of the camera's BusyBox
1.38.0. After each start it waits 1.5 s, notes whether a daemon runs and
whose PID the pidfile holds, then stops it as the init script does.

With -m (the default, as thingino-raptor, prudynt-t and strero start it)
start-stop-daemon writes the pidfile with the PID it execs; the daemon then
forks twice and its grandchild finds that PID still alive (the first
parent, a zombie init has not yet reaped) and exits with "Program is already running".
--no-m starts it as timps and S97onvif_notify do. Nothing leaves the
namespace; nothing touches a camera.
"""
import argparse
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

BUSYBOX = shutil.which("busybox") or "busybox"


def daemons(exe):
    out = []
    for d in pathlib.Path("/proc").iterdir():
        if not d.name.isdigit():
            continue
        try:
            if os.readlink(d / "exe") == str(exe):
                st = (d / "stat").read_text().rsplit(")", 1)[1].split()[0]
                if st != "Z":
                    out.append(int(d.name))
        except OSError:
            pass
    return out


def inner(a):
    def reap_loop():
        # BusyBox init's main loop after boot (init/init.c): wait for a child,
        # reap whatever else has exited, then sleep1() before waiting again.
        # During sysinit (rcS at boot) it reaps at once instead: --boot.
        while True:
            try:
                os.waitpid(-1, 0)
            except ChildProcessError:
                time.sleep(0.01)
                continue
            while True:
                try:
                    if os.waitpid(-1, os.WNOHANG)[0] == 0:
                        break
                except ChildProcessError:
                    break
            if not a.boot:
                time.sleep(1)

    threading.Thread(target=reap_loop, daemon=True).start()
    for cmd in (["ip", "link", "set", "lo", "up"], ["ip", "link", "add", "onvif0", "type", "dummy"],
                ["ip", "addr", "add", "192.0.2.2/24", "dev", "onvif0"],
                ["ip", "link", "set", "onvif0", "multicast", "on", "up"]):
        subprocess.run(cmd, check=True)
    tree = pathlib.Path(a.tree).resolve()
    exe = tree / "wsd_simple_server"
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="wsdrace-"))
    conf = tmp / "onvif.json"
    shutil.copy(tree / "res" / "onvif.json", conf)
    pf = tmp / "wsd.pid"
    ok = 0
    rows = []
    for i in range(a.runs):
        args = [str(a.busybox), "start-stop-daemon", "-S", "-b"] + ([] if a.no_m else ["-m"]) + [
            "-p", str(pf), "-x", str(exe), "--", "-i", "onvif0", "-x", "http://%s/onvif/device_service",
            "-n", "thingino", "-c", str(conf), "-t", str(tree / "res" / "wsd_files"), "-p", str(pf)]
        subprocess.Popen(args).wait()  # init may reap it first: wait() then returns 0
        time.sleep(1.5)
        run = daemons(exe)
        held = pf.read_text().strip() if pf.exists() else "-"
        good = len(run) == 1 and held == str(run[0])
        ok += good
        rows.append((i, run, held, good))
        subprocess.Popen([str(a.busybox), "start-stop-daemon", "-K", "-p", str(pf), "-x", str(exe)],
                         stderr=subprocess.DEVNULL).wait()
        pf.unlink(missing_ok=True)
        for p in daemons(exe):
            os.kill(p, signal.SIGKILL)
        time.sleep(0.3)
    for i, run, held, good in rows:
        if not good or a.verbose:
            print(f"run {i:3d}: running {run or 'none'}, pidfile {held}{'' if good else '  <- FAIL'}")
    mode = "-b" if a.no_m else "-b -m"
    print(f"start-stop-daemon -S {mode}: {ok}/{a.runs} starts left one daemon owning the pidfile, "
          f"{a.runs - ok} failed")
    shutil.rmtree(tmp, ignore_errors=True)
    return 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("tree")
    ap.add_argument("--runs", type=int, default=50)
    ap.add_argument("--no-m", action="store_true", help="start without -m, as timps and S97onvif_notify do")
    ap.add_argument("--busybox", default=str(BUSYBOX))
    ap.add_argument("--boot", action="store_true", help="reap at once, as init does while rcS runs at boot")
    ap.add_argument("-v", "--verbose", action="store_true")
    ap.add_argument("--inner", action="store_true", help=argparse.SUPPRESS)
    a = ap.parse_args()
    if a.inner:
        return inner(a)
    cmd = ["unshare", "-rnpfm", "--mount-proc", sys.executable, "-I", os.path.abspath(__file__), "--inner"] + sys.argv[1:]
    return subprocess.call(cmd)


if __name__ == "__main__":
    sys.exit(main())
