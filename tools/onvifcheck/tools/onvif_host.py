#!/usr/bin/env python3
"""onvif_host: run a host build of thingino-onvif (onvif_simple_server and its
res/ templates) behind a small HTTP server, as uhttpd runs it on a camera, so
that onvifcheck can test the server's SOAP answers, write tests included,
without a camera.

    ONVIF_USER=<user> ONVIF_PASS=<pass> python3 onvif_host.py --tree BUILT_TREE [--port 8080] [--ptz]
    ONVIF_USER=... ONVIF_PASS=... unshare -rmn python3 onvif_host.py --tree T --ns --ptz \
        --run <venv>/bin/python onvifcheck.py 192.0.2.1 --port 8080 --no-cam --mac 00:00:5e:00:53:01 ...

BUILT_TREE is a source tree built for the host (onvif_simple_server and
onvif_notify_server at its top, res/ beside them). A run config is written
into a temporary folder from res/onvif.json (or --conf): the login from the
environment, the port, the loopback interface, and every shell backend (PTZ,
imaging, relays, aux) replaced by an `echo` into a log, so nothing on the host
is run but echo. --ptz answers access("/bin/motors") with yes through an
LD_PRELOAD shim (the server enables PTZ only when that file exists), and sets
the PTZ query backends to fixed answers. The event server is started on the
same config, with its input files in the temporary folder: write `1` or `0`
into <tmp>/motion_alarm to raise or clear motion.

What this cannot show: real streams and snapshots (RTSP and the JPEG URIs
point at nothing), the camera's own config writers (S96onvif_discovery,
S33lensd) and its credentials source (raptorctl). Those stay camera tests.

The CGI gets the environment uhttpd gives it, HTTP_AUTHORIZATION included
(uhttpd's proc.c passes the Authorization header), so HTTP digest can be
tested here.
"""
from __future__ import annotations

import argparse
import http.server
import json
import os
import pathlib
import shutil
import signal
import socket
import subprocess
import sys
import tempfile

NS_ADDR, NS_MAC = "192.0.2.1", "00:00:5e:00:53:01"   # the --ns interface (a dummy; the default route)
# what --ns gives the servers as /etc/os-release and the host name
NS_HOSTNAME = "onvif-host"
NS_OS_RELEASE = 'NAME="Thingino"\nIMAGE_ID=onvif_host_test\nIMAGE_NAME="onvif_host.py"\nBUILD_ID="host"\nSOC_MODEL=host\n'
SHIM_C = r"""
#define _GNU_SOURCE
#include <dlfcn.h>
#include <string.h>
#include <unistd.h>
int access(const char *p, int m) {
    static int (*real)(const char *, int);
    if (!real) real = dlsym(RTLD_NEXT, "access");
    if (p && !strcmp(p, "/bin/motors")) return 0;
    return real(p, m);
}
"""


def run_config(base: dict, tmp: pathlib.Path, port: int, ptz: bool) -> dict:
    c = json.loads(json.dumps(base))
    s = c.setdefault("server", {})
    s.update({"username": os.environ.get("ONVIF_USER", ""), "password": os.environ.get("ONVIF_PASS", ""),
              "port": port, "ifs": "lo", "log_directory": "", "log_level": "ERROR"})
    if not s["username"]:
        s.pop("username")
        s.pop("password")
    log = tmp / "commands.log"

    def echo(name):
        return f"echo {name} %s >>{log}"
    p = c.setdefault("ptz", {})
    for k in list(p):
        if isinstance(p[k], str) and k.startswith(("move_", "jump_", "goto_", "set_", "remove_")):
            p[k] = echo(k).replace("%s", "%f %f" if "both" in k or k.startswith("jump") else "%s")
    if ptz:
        p.update({"get_position": "echo 0.0,0.0,0.0", "is_moving": "echo 0", "get_presets": "echo",
                  "enable": 1})
    for im in c.get("imaging", []):
        for k in list(im):
            if k.startswith("cmd_"):
                im[k] = echo(k)
    for r in c.get("relays", []):
        for k in ("open", "close"):
            if k in r:
                r[k] = f"echo relay-{r.get('token')}-{k} >>{log}"
    for a in c.get("aux", []):
        a["exec"] = echo("aux-" + a.get("name", "").replace(" ", "_"))
    for ev in c.get("events", []):
        if ev.get("input_file"):
            ev["input_file"] = str(tmp / pathlib.Path(ev["input_file"]).name)
    return c


class Handler(http.server.BaseHTTPRequestHandler):
    server_version = "onvif_host"
    tree: pathlib.Path
    conf: pathlib.Path
    env: dict

    def do_POST(self):  # noqa: N802
        svc = self.path.rstrip("/").rsplit("/", 1)[-1].split("?")[0]
        n = int(self.headers.get("Content-Length", 0) or 0)
        body = self.rfile.read(n)
        env = dict(self.env, REQUEST_METHOD="POST", CONTENT_LENGTH=str(len(body)),
                   CONTENT_TYPE=self.headers.get("Content-Type", ""), SCRIPT_NAME=f"/onvif/{svc}",
                   REQUEST_URI=self.path, QUERY_STRING=self.path.partition("?")[2],
                   REMOTE_ADDR=self.client_address[0], SERVER_NAME=self.headers.get("Host", "").split(":")[0],
                   SERVER_PORT=str(self.server.server_address[1]), SERVER_PROTOCOL="HTTP/1.1",
                   GATEWAY_INTERFACE="CGI/1.1")
        for h in ("Authorization", "Host", "User-Agent"):
            if self.headers.get(h):
                env["HTTP_" + h.upper().replace("-", "_")] = self.headers[h]
        r = subprocess.run([str(self.tree / "onvif_simple_server"), "-c", str(self.conf), svc], input=body,
                           capture_output=True, env=env, cwd=self.tree / "res", timeout=30)
        head, sep, rest = r.stdout.partition(b"\r\n\r\n")
        if not sep:
            head, sep, rest = r.stdout.partition(b"\n\n")
        status, hdrs = 200, []
        for line in head.decode("latin-1").splitlines():
            k, _, v = line.partition(":")
            if k.lower() == "status":
                status = int(v.strip().split()[0])
            elif k.lower() != "content-length" and k:
                hdrs.append((k, v.strip()))
        if not sep:
            status, rest = 502, r.stdout + r.stderr
        self.send_response(status)
        for k, v in hdrs:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(rest)))
        self.end_headers()
        self.wfile.write(rest)

    def log_message(self, *a):
        pass


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--tree", required=True, type=pathlib.Path)
    ap.add_argument("--conf", type=pathlib.Path, help="base onvif.json (default: TREE/res/onvif.json)")
    ap.add_argument("--port", type=int, default=8080)
    ap.add_argument("--bind", default="127.0.0.1")
    ap.add_argument("--ptz", action="store_true", help="enable PTZ through the /bin/motors shim")
    ap.add_argument("--keep", action="store_true",
                    help="keep the temporary folder (with --ns, under ~/.cache/onvif_host)")
    ap.add_argument("--set", action="append", default=[], metavar="KEY=JSON",
                    help="set a top-level config key in the run config, e.g. adv_fault_if_unknown=true")
    ap.add_argument("--ns", action="store_true",
                    help="run under `unshare -rmn`: put tmpfs over /var and /run for the event daemon's fixed "
                         "paths, and add a dummy interface onvif0 (192.0.2.1, MAC 00:00:5e:00:53:01) with the "
                         "default route, which the server takes as its interface")
    ap.add_argument("--run", nargs=argparse.REMAINDER,
                    help="run this command (onvifcheck) against the server, then stop; its exit code is ours")
    a = ap.parse_args(argv)
    tree = a.tree.resolve()
    ns = os.geteuid() == 0 and a.ns
    if a.ns and not ns:
        ap.error("--ns needs a private namespace: run it under `unshare -rmn` (or -rmnu)")
    if ns:
        try:
            uid_map = open("/proc/self/uid_map").read().split()
        except OSError:
            uid_map = []
        if uid_map[:3] == ["0", "0", "4294967295"]:
            ap.error("--ns as the real root would remount this host's /var, /run and /tmp: "
                     "run it under `unshare -rmn` as an ordinary user")
    if ns:
        # inside `unshare -rmn`: the servers' fixed paths on private tmpfs. /dev/shm
        # holds the notify server's subscriptions, /tmp the discovery mode
        # (onvif_discovery_mode): runs side by side, or a run that left
        # NonDiscoverable, would otherwise share them with each other and the host
        for d in ("/var", "/run", "/dev/shm"):
            subprocess.run(["mount", "-t", "tmpfs", "onvif_host", d], check=True)
        # a private /tmp with the host's /tmp folders bound back in (scratch
        # folders, a caller's paths); only its top-level files stay out of view
        os.makedirs("/run/onvif_host_hosttmp")
        subprocess.run(["mount", "--bind", "/tmp", "/run/onvif_host_hosttmp"], check=True)
        subprocess.run(["mount", "-t", "tmpfs", "onvif_host", "/tmp"], check=True)
        os.chmod("/tmp", 0o1777)
        for e in os.scandir("/run/onvif_host_hosttmp"):
            if e.is_dir(follow_symlinks=False):
                os.makedirs(f"/tmp/{e.name}")
                subprocess.run(["mount", "--bind", e.path, f"/tmp/{e.name}"], check=False)
    # a kept run folder must outlive the private /tmp
    keep_dir = pathlib.Path.home() / ".cache" / "onvif_host" if (ns and a.keep) else None
    if keep_dir:
        keep_dir.mkdir(parents=True, exist_ok=True)
    tmp = pathlib.Path(tempfile.mkdtemp(prefix="onvif_host.", dir=keep_dir))
    conf = tmp / "onvif.json"
    base = json.load(open(a.conf or tree / "res" / "onvif.json"))
    rc_conf = run_config(base, tmp, a.port, a.ptz)
    for kv in a.set:
        k, _, v = kv.partition("=")
        rc_conf[k] = json.loads(v)
    json.dump(rc_conf, open(conf, "w"), indent=1)
    env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "LANG": "C"}
    if a.ptz:
        src = tmp / "shim.c"
        src.write_text(SHIM_C)
        subprocess.run(["gcc", "-shared", "-fPIC", "-o", str(tmp / "shim.so"), str(src), "-ldl"], check=True)
        env["LD_PRELOAD"] = str(tmp / "shim.so")
    if ns:
        shutil.copytree(tree / "res", "/var/www/onvif")
        os.makedirs("/run/motion", exist_ok=True)
        for cmd in ("link set lo up", "link add onvif0 type dummy", f"link set onvif0 address {NS_MAC}",
                    f"addr add {NS_ADDR}/24 dev onvif0", "link set onvif0 multicast on", "link set onvif0 up",
                    "route add default via 192.0.2.254 dev onvif0"):
            subprocess.run(["ip"] + cmd.split(), check=True)
        # a camera's identity, not the host's: the servers read /etc/os-release
        # (Model, the hardware scope) and the host name (the name scope)
        osr = tmp / "os-release"
        osr.write_text(NS_OS_RELEASE)
        subprocess.run(["mount", "--bind", str(osr), "/etc/os-release"], check=True)
        try:
            os.unshare(os.CLONE_NEWUTS)
            socket.sethostname(NS_HOSTNAME)
        except (AttributeError, OSError) as e:
            print(f"onvif_host: host name not set ({e})", file=sys.stderr)
    notify = None
    if (tree / "onvif_notify_server").exists():
        notify = subprocess.Popen([str(tree / "onvif_notify_server"), "-c", str(conf), "-p", str(tmp / "notify.pid")], cwd=tree / "res",
                                  env=env, stdout=subprocess.DEVNULL, stderr=open(tmp / "notify.log", "w"))
    wsd = None
    if ns and (tree / "wsd_simple_server").exists():
        # the discovery daemon as the firmware starts it (S96onvif_discovery), on onvif0
        wsd = subprocess.Popen([str(tree / "wsd_simple_server"), "-i", "onvif0", "-x",
                                f"http://%s:{a.port}/onvif/device_service", "-n", "thingino", "-c", str(conf),
                                "-p", str(tmp / "wsd.pid"), "-t", "/var/www/onvif/wsd_files", "-f"],
                               env=env, stdout=subprocess.DEVNULL, stderr=open(tmp / "wsd.log", "w"))
    Handler.tree, Handler.conf, Handler.env = tree, conf, env
    srv = http.server.ThreadingHTTPServer((NS_ADDR if a.ns else a.bind, a.port), Handler)
    print(f"serving {tree} on http://{NS_ADDR if a.ns else a.bind}:{a.port}/onvif/  (run folder {tmp})", flush=True)

    def stop(*_):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, stop)
    rc = 0
    try:
        if a.run:
            import threading
            threading.Thread(target=srv.serve_forever, daemon=True).start()
            cmd = a.run[1:] if a.run[0] == "--" else a.run
            rc = subprocess.run(cmd).returncode
        else:
            srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.server_close()
        if notify:
            notify.terminate()
        if wsd:
            wsd.terminate()
        if not a.keep:
            shutil.rmtree(tmp, ignore_errors=True)
    return rc


if __name__ == "__main__":
    sys.exit(main())
