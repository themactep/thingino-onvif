#!/usr/bin/env python3
"""Requests that leave out a token get the method's fault, not a crash.

Each case runs the built onvif_simple_server once as a CGI (the request body on
stdin, the HTTP headers in the environment) with res/onvif.json and a login
made for the run, and checks that the process exits normally with the expected
SOAP fault; a NULL dereference shows as a signal and no response. Build the
server first (make, or make debug for AddressSanitizer); set ONVIF_SERVER to
its path when it is not at the top of the tree. PTZ cases need the server to
see /bin/motors: they are skipped when it does not exist, unless ONVIF_PTZ=1
says the caller arranged it (an LD_PRELOAD shim, for one, which is passed on
with ASAN_OPTIONS and UBSAN_OPTIONS). The host must have no streamer config
(/run/prudynt.json, /etc/prudynt.json, /etc/streamer.d/rtsp.json,
/etc/timps.conf, /etc/raptor.conf), whose login would take the place of the
one set here; the cases are skipped when it does.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import json
import os
import secrets
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
PTZ = os.path.exists("/bin/motors") or os.environ.get("ONVIF_PTZ") == "1"
STREAMER_CONFIGS = ["/run/prudynt.json", "/etc/prudynt.json", "/etc/streamer.d/rtsp.json", "/etc/timps.conf", "/etc/raptor.conf"]
USER, PASS = "tester", secrets.token_hex(8)
NS = {
    "media_service": "http://www.onvif.org/ver10/media/wsdl",
    "media2_service": "http://www.onvif.org/ver20/media/wsdl",
    "ptz_service": "http://www.onvif.org/ver20/ptz/wsdl",
    "deviceio_service": "http://www.onvif.org/ver10/deviceIO/wsdl",
}


def wsse():
    nonce = secrets.token_bytes(16)
    created = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + PASS.encode()).digest()).decode()
    return ('<wsse:Security xmlns:wsse="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd" '
            'xmlns:wsu="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd"><wsse:UsernameToken>'
            f'<wsse:Username>{USER}</wsse:Username><wsse:Password Type="http://docs.oasis-open.org/wss/2004/01/'
            f'oasis-200401-wss-username-token-profile-1.0#PasswordDigest">{digest}</wsse:Password>'
            f'<wsse:Nonce>{base64.b64encode(nonce).decode()}</wsse:Nonce><wsu:Created>{created}</wsu:Created>'
            '</wsse:UsernameToken></wsse:Security>')


def envelope(service, op, inner=""):
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            f'xmlns:tt="http://www.onvif.org/ver10/schema"><s:Header>{wsse()}</s:Header><s:Body>'
            f'<{op} xmlns="{NS[service]}">{inner}</{op}></s:Body></s:Envelope>')


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
@unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
class MissingTokenTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
        conf["adv_enable_media2"] = True
        for relay in conf.get("relays", []):
            relay.update({"open": "true", "close": "true"})
        for key in [k for k, v in conf.get("ptz", {}).items() if isinstance(v, str) and v.startswith("/")]:
            conf["ptz"][key] = "true"
        cls.conf = Path(cls.tmp.name) / "onvif.json"
        cls.conf.write_text(json.dumps(conf))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cgi(self, service, op, inner=""):
        body = envelope(service, op, inner).encode()
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST",
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": f"/onvif/{service}", "REQUEST_URI": f"/onvif/{service}"}
        for k in ("LD_PRELOAD", "ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        r = subprocess.run([str(SERVER), "-c", str(self.conf), service], input=body, env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        out, err = r.stdout.decode(errors="replace"), r.stderr.decode(errors="replace")
        self.assertGreaterEqual(r.returncode, 0, f"{op} died on signal {-r.returncode}: {err[-800:]}")
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])
        return out

    def assertFault(self, out, subcode):
        self.assertIn("Fault", out, out[-400:])
        self.assertIn(subcode, out, out[-400:])

    def test_guaranteed_encoder_instances_without_configuration_token(self):
        self.assertFault(self.run_cgi("media_service", "GetGuaranteedNumberOfVideoEncoderInstances"), "ter:NoConfig")
        out = self.run_cgi("media_service", "GetGuaranteedNumberOfVideoEncoderInstances",
                           "<ConfigurationToken>VideoSourceConfigToken</ConfigurationToken>")
        self.assertIn("GetGuaranteedNumberOfVideoEncoderInstancesResponse", out)

    def test_video_source_modes_without_video_source_token(self):
        self.assertFault(self.run_cgi("media2_service", "GetVideoSourceModes"), "ter:NoVideoSource")
        out = self.run_cgi("media2_service", "GetVideoSourceModes", "<VideoSourceToken>VideoSourceToken</VideoSourceToken>")
        self.assertIn("GetVideoSourceModesResponse", out)

    def test_relay_output_state_without_logical_state(self):
        token = "<RelayOutputToken>IRCutFilter</RelayOutputToken>"
        self.assertFault(self.run_cgi("deviceio_service", "SetRelayOutputState", token), "ter:InvalidArgVal")
        out = self.run_cgi("deviceio_service", "SetRelayOutputState", token + "<LogicalState>inactive</LogicalState>")
        self.assertIn("SetRelayOutputStateResponse", out)

    def test_relay_output_settings_answers(self):
        # The uninitialised search start this request read does not show in an
        # ordinary build; the case checks that the request is still answered.
        out = self.run_cgi("deviceio_service", "SetRelayOutputSettings",
                           '<RelayOutput token="NoSuchRelay"><tt:Properties><tt:Mode>Bistable</tt:Mode>'
                           '<tt:DelayTime>PT1S</tt:DelayTime><tt:IdleState>closed</tt:IdleState></tt:Properties></RelayOutput>')
        self.assertFault(out, "ter:RelayToken")

    @unittest.skipUnless(PTZ, "PTZ needs /bin/motors (or ONVIF_PTZ=1)")
    def test_ptz_get_node_without_node_token(self):
        self.assertFault(self.run_cgi("ptz_service", "GetNode"), "ter:NoEntity")

    @unittest.skipUnless(PTZ, "PTZ needs /bin/motors (or ONVIF_PTZ=1)")
    def test_ptz_presets_without_preset_token(self):
        for op in ("GotoPreset", "RemovePreset"):
            with self.subTest(op=op):
                self.assertFault(self.run_cgi("ptz_service", op, "<ProfileToken>Profile_0</ProfileToken>"), "ter:NoToken")


if __name__ == "__main__":
    unittest.main()
