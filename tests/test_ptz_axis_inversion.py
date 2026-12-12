"""PTZ axis inversion: motors.invert_x/invert_y belong to the motor daemon.

motors-daemon applies motors.invert_x/invert_y from /etc/thingino.json to
every request in its logical frame (relative and absolute moves, and the
position it reports). The ONVIF layer must pass its coordinates through
unmirrored, or an inverted axis is inverted twice. onvif.json's
pan_inverted/tilt_inverted stay an ONVIF-only mirror, on every verb.

Each case runs the built onvif_simple_server as a CGI in a private mount
namespace, where overlays give it a /bin/motors that logs its arguments and
reports a fixed position, and an /etc/thingino.json with the motors block.
Skipped where an unprivileged user and mount namespace is not available.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_conformance_cgi import PASS, ROOT, SERVER, USER, envelope, wsse  # noqa: E402

POSITION = "2000,400"  # what the fake daemon reports: x 2000 of 7850, y 400 of 1800
GENERIC = "http://www.onvif.org/ver10/tptz/PanTiltSpaces"

FAKE_MOTORS = """#!/bin/sh
echo "$*" >> "{log}"
case "$1" in
	-p) echo "{pos}" ;;
	-j) echo '{{"status":"0","xpos":"{x}","ypos":"{y}"}}' ;;
	-b) echo 0 ;;
esac
exit 0
"""

# Runs in a child: enter a user and mount namespace, overlay /etc and the
# directory /bin/motors resolves to, then run the server once per request.
CHILD = r"""
import json, os, subprocess, sys
from pathlib import Path
work, server, conf, requests = Path(sys.argv[1]), sys.argv[2], sys.argv[3], json.loads(sys.argv[4])
uid, gid = os.geteuid(), os.getegid()
try:
    os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNS)
    Path("/proc/self/setgroups").write_text("deny")
    Path("/proc/self/uid_map").write_text(f"0 {uid} 1")
    Path("/proc/self/gid_map").write_text(f"0 {gid} 1")
    for name, lower in (("etc", "/etc"), ("bin", os.path.realpath("/bin"))):
        up, wk = work / f"{name}-up", work / f"{name}-wk"
        up.mkdir(); wk.mkdir()
        subprocess.run(["mount", "-t", "overlay", "overlay", "-o",
                        f"lowerdir={lower},upperdir={up},workdir={wk}", lower],
                       check=True, capture_output=True)
except (OSError, subprocess.CalledProcessError) as e:
    print(json.dumps({"skip": f"no private mount namespace with overlays ({e})"}))
    sys.exit(0)
Path("/etc/thingino.json").write_text((work / "thingino.json").read_text())
motors = Path("/bin/motors")
motors.write_text((work / "motors").read_text())
motors.chmod(0o755)
out = []
for service, body in requests:
    log = work / "motors.log"
    log.write_text("")
    env = {"PATH": "/usr/bin:/bin", "REQUEST_METHOD": "POST", "CONTENT_LENGTH": str(len(body)),
           "CONTENT_TYPE": "application/soap+xml", "SCRIPT_NAME": f"/onvif/{service}",
           "REQUEST_URI": f"/onvif/{service}"}
    r = subprocess.run([server, "-c", conf, service], input=body.encode(), env=env,
                       cwd=str(work / "res"), capture_output=True, timeout=20)
    out.append({"body": r.stdout.decode(errors="replace"), "motors": log.read_text().splitlines()})
print(json.dumps({"results": out}))
"""


def move(op, inner):
    return ("ptz_service", envelope("ptz_service", op, "<ProfileToken>Profile_0</ProfileToken>" + inner, wsse()))


def pantilt(tag, x, y, space):
    return f'<{tag}><tt:PanTilt x="{x}" y="{y}" space="{GENERIC}/{space}"/></{tag}>'


REQUESTS = [
    ("ptz_service", envelope("ptz_service", "GetStatus", "<ProfileToken>Profile_0</ProfileToken>", wsse())),
    move("AbsoluteMove", pantilt("Position", 0.5, 0.5, "PositionGenericSpace")),
    move("ContinuousMove", pantilt("Velocity", 0, 0.5, "VelocityGenericSpace")),
    move("RelativeMove", pantilt("Translation", 0, 0.1, "TranslationGenericSpace")),
]


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
@unittest.skipUnless(hasattr(os, "unshare"), "os.unshare needs Python 3.12")
class PtzAxisInversionTest(unittest.TestCase):
    def run_case(self, motors_block, onvif_ptz=None):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            (work / "res").symlink_to(ROOT / "res")
            x, y = POSITION.split(",")
            (work / "motors").write_text(FAKE_MOTORS.format(log=work / "motors.log", pos=POSITION, x=x, y=y))
            (work / "thingino.json").write_text(json.dumps({"motors": motors_block}))
            conf = json.loads((ROOT / "res" / "onvif.json").read_text())
            conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
            conf.setdefault("ptz", {}).update(onvif_ptz or {})
            (work / "onvif.json").write_text(json.dumps(conf))
            r = subprocess.run([sys.executable, "-c", CHILD, str(work), str(SERVER), str(work / "onvif.json"),
                                json.dumps(REQUESTS)], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, r.stderr)
            data = json.loads(r.stdout.strip().splitlines()[-1])
            if "skip" in data:
                self.skipTest(data["skip"])
            return data["results"]

    @staticmethod
    def tilt_status(result):
        m = re.search(r'<tt:PanTilt[^>]*\by="([-0-9.]+)"', result["body"])
        return float(m.group(1)) if m else None

    @staticmethod
    def motors_y(result, flag):
        for line in result["motors"]:
            if line.startswith(flag):
                m = re.search(r"-y (-?[0-9.]+)", line)
                if m:
                    return float(m.group(1))
        return None

    def check(self, results, mirrored):
        status, absolute, continuous, relative = results
        # The fake daemon is below the middle of the tilt travel (400 of 1800).
        tilt = self.tilt_status(status)
        self.assertIsNotNone(tilt, status["body"][:400])
        self.assertEqual(tilt > 0, mirrored, f"GetStatus tilt {tilt}")
        # Tilt +0.5 is three quarters of the travel, 1350, or its mirror.
        self.assertAlmostEqual(self.motors_y(absolute, "-d h"), 450 if mirrored else 1350, delta=1,
                               msg=absolute["motors"])
        # Upward velocity runs to the top end, 1800, or its mirror.
        self.assertAlmostEqual(self.motors_y(continuous, "-d h"), 0 if mirrored else 1800, delta=1,
                               msg=continuous["motors"])
        # An upward translation is a positive logical delta, or its mirror.
        dy = self.motors_y(relative, "-d g")
        self.assertIsNotNone(dy, relative["motors"])
        self.assertEqual(dy < 0, mirrored, f"RelativeMove dy {dy}")

    def test_profile_inversion_is_left_to_the_daemon(self):
        motors = {"steps_pan": 7850, "steps_tilt": 1800, "invert_x": False, "invert_y": True}
        self.check(self.run_case(motors), mirrored=False)

    def test_no_inversion_maps_straight(self):
        motors = {"steps_pan": 7850, "steps_tilt": 1800, "invert_x": False, "invert_y": False}
        self.check(self.run_case(motors), mirrored=False)

    def test_onvif_override_mirrors_every_verb(self):
        motors = {"steps_pan": 7850, "steps_tilt": 1800}
        self.check(self.run_case(motors, {"tilt_inverted": True}), mirrored=True)


if __name__ == "__main__":
    unittest.main()
