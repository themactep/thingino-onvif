#!/usr/bin/env python3
"""CGI-level regression tests for authentication, user handling, relay answers,
PTZ token and position checks, unknown operations and topic filters.

Each case runs the built onvif_simple_server once, as uhttpd runs it (a CGI:
the request body on stdin, the HTTP headers in the environment), with
res/onvif.json and a login made for the run. Build the server first (make);
set ONVIF_SERVER to its path when it is not at the top of the tree. PTZ cases
need the server to see /bin/motors; they are skipped when it does not exist.
"""

from __future__ import annotations

import base64
import datetime
import hashlib
import json
import os
import re
import secrets
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
USER, PASS = "tester", secrets.token_hex(8)
NS = {
    "device_service": "http://www.onvif.org/ver10/device/wsdl",
    "deviceio_service": "http://www.onvif.org/ver10/deviceIO/wsdl",
    "events_service": "http://www.onvif.org/ver10/events/wsdl",
    "ptz_service": "http://www.onvif.org/ver20/ptz/wsdl",
}


def wsse(password=PASS):
    nonce = secrets.token_bytes(16)
    created = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    digest = base64.b64encode(hashlib.sha1(nonce + created.encode() + password.encode()).digest()).decode()
    return ('<wsse:Security xmlns:wsse="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-secext-1.0.xsd" '
            'xmlns:wsu="http://docs.oasis-open.org/wss/2004/01/oasis-200401-wss-wssecurity-utility-1.0.xsd"><wsse:UsernameToken>'
            f'<wsse:Username>{USER}</wsse:Username><wsse:Password Type="http://docs.oasis-open.org/wss/2004/01/'
            f'oasis-200401-wss-username-token-profile-1.0#PasswordDigest">{digest}</wsse:Password>'
            f'<wsse:Nonce>{base64.b64encode(nonce).decode()}</wsse:Nonce><wsu:Created>{created}</wsu:Created>'
            '</wsse:UsernameToken></wsse:Security>')


def envelope(service, op, inner="", header=""):
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            f'xmlns:tt="http://www.onvif.org/ver10/schema"><s:Header>{header}</s:Header><s:Body>'
            f'<{op} xmlns="{NS[service]}">{inner}</{op}></s:Body></s:Envelope>')


def digest_header(challenge, uri, password=PASS, algorithm="MD5", qop=True, nonce=None):
    nonce = nonce or re.search(r'nonce="([^"]+)"', challenge).group(1)
    h = (lambda s: hashlib.md5(s.encode()).hexdigest()) if algorithm == "MD5" else \
        (lambda s: hashlib.sha256(s.encode()).hexdigest())
    ha1, ha2 = h(f"{USER}:ONVIF:{password}"), h(f"POST:{uri}")
    if qop:
        nc, cnonce = "00000001", secrets.token_hex(8)
        resp = h(f"{ha1}:{nonce}:{nc}:{cnonce}:auth:{ha2}")
        extra = f', qop=auth, nc={nc}, cnonce="{cnonce}"'
    else:
        resp, extra = h(f"{ha1}:{nonce}:{ha2}"), ""
    return (f'Digest username="{USER}", realm="ONVIF", nonce="{nonce}", uri="{uri}", response="{resp}", '
            f'algorithm={algorithm}{extra}')


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
class ConformanceCgiTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
        for relay in conf.get("relays", []):
            relay.update({"open": "true", "close": "true"})
        cls.conf = Path(cls.tmp.name) / "onvif.json"
        cls.conf.write_text(json.dumps(conf))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cgi(self, service, body, authorization=None, request_uri=None):
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST",
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": f"/onvif/{service}", "REQUEST_URI": request_uri or f"/onvif/{service}"}
        if authorization:
            env["HTTP_AUTHORIZATION"] = authorization
        r = subprocess.run([str(SERVER), "-c", str(self.conf), service], input=body.encode(), env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        head, _, rest = r.stdout.decode(errors="replace").partition("\r\n\r\n")
        status = int(re.search(r"^Status: (\d+)", head, re.M).group(1)) if "Status:" in head else 200
        return status, head, rest

    def challenge(self):
        status, head, _ = self.run_cgi("device_service", envelope("device_service", "GetDeviceInformation"))
        self.assertEqual(status, 401)
        m = re.search(r"^WWW-Authenticate: (Digest .*)$", head, re.M)
        self.assertIsNotNone(m, "a 401 must carry a Digest challenge")
        return m.group(1)

    # ---------------------------------------------------------------- auth
    def test_401_carries_an_md5_digest_challenge(self):
        c = self.challenge()
        self.assertIn('realm="ONVIF"', c)
        self.assertIn("algorithm=MD5", c)
        self.assertIn('qop="auth"', c)

    def test_http_digest_is_accepted(self):
        uri = "/onvif/device_service"
        for algorithm in ("MD5", "SHA-256"):
            for qop in (True, False):
                with self.subTest(algorithm=algorithm, qop=qop):
                    auth = digest_header(self.challenge(), uri, algorithm=algorithm, qop=qop)
                    status, _, body = self.run_cgi("device_service", envelope("device_service", "GetDeviceInformation"), auth)
                    self.assertEqual(status, 200, body[-300:])
                    self.assertIn("GetDeviceInformationResponse", body)

    def test_http_digest_wrong_password_or_forged_nonce_is_refused(self):
        uri = "/onvif/device_service"
        bad = [digest_header(self.challenge(), uri, password=PASS + "x"),
               digest_header(self.challenge(), uri, nonce="0" * 40)]
        for auth in bad:
            with self.subTest(auth=auth[:40]):
                status, _, _ = self.run_cgi("device_service", envelope("device_service", "GetDeviceInformation"), auth)
                self.assertEqual(status, 401)

    def test_http_digest_answer_is_bound_to_its_uri(self):
        auth = digest_header(self.challenge(), "/onvif/device_service")
        status, _, _ = self.run_cgi("ptz_service", envelope("ptz_service", "GetConfigurations"), auth)
        self.assertEqual(status, 401)
        auth = digest_header(self.challenge(), "http://camera.invalid/onvif/device_service")
        status, _, _ = self.run_cgi("device_service", envelope("device_service", "GetDeviceInformation"), auth)
        self.assertEqual(status, 200)

    def test_digest_and_ws_security_both_checked(self):
        uri = "/onvif/device_service"
        good = digest_header(self.challenge(), uri)
        status, _, _ = self.run_cgi("device_service", envelope("device_service", "GetDeviceInformation",
                                                               header=wsse(PASS + "x")), good)
        self.assertEqual(status, 401, "a wrong WS-Security token beside a good digest")
        bad = digest_header(self.challenge(), uri, password=PASS + "x")
        status, _, _ = self.run_cgi("device_service", envelope("device_service", "GetDeviceInformation",
                                                               header=wsse()), bad)
        self.assertEqual(status, 401, "a wrong digest beside a good WS-Security token")

    def test_capabilities_advertise_digest(self):
        _, _, body = self.run_cgi("device_service", envelope("device_service", "GetServiceCapabilities"))
        self.assertIn('HttpDigest="true"', body)
        _, _, body = self.run_cgi("device_service", envelope("device_service", "GetServices",
                                                             "<IncludeCapability>true</IncludeCapability>"))
        self.assertIn('HttpDigest="true"', body)
        self.assertNotIn('UsernameToken="false"', body)

    def test_event_subscription_needs_credentials_when_a_user_is_set(self):
        body = envelope("events_service", "CreatePullPointSubscription",
                        "<InitialTerminationTime>PT60S</InitialTerminationTime>")
        status, _, _ = self.run_cgi("events_service", body)
        self.assertEqual(status, 401)
        for op in ("GetServiceCapabilities", "GetEventProperties"):  # Synology asks before it signs in
            with self.subTest(op=op):
                status, _, _ = self.run_cgi("events_service", envelope("events_service", op))
                self.assertEqual(status, 200)

    # ---------------------------------------------------------------- users
    def test_get_users_lists_the_account_without_its_password(self):
        _, _, body = self.run_cgi("device_service", envelope("device_service", "GetUsers", header=wsse()))
        self.assertIn(f"<tt:Username>{USER}</tt:Username>", body)
        self.assertNotIn(PASS, body)

    def test_delete_and_set_user_of_an_unknown_name_fault(self):
        cases = [("DeleteUsers", "<Username>nobody</Username>"),
                 ("DeleteUsers", f"<Username>{USER}</Username><Username>nobody</Username>"),
                 ("SetUser", "<User><tt:Username>nobody</tt:Username><tt:Password>x</tt:Password>"
                             "<tt:UserLevel>User</tt:UserLevel></User>")]
        for op, inner in cases:
            with self.subTest(op=op):
                _, _, body = self.run_cgi("device_service", envelope("device_service", op, inner, wsse()))
                self.assertIn("UsernameMissing", body)

    # ---------------------------------------------------------------- relays
    def test_relay_answers_use_the_device_service_elements(self):
        for service in ("device_service", "deviceio_service"):
            with self.subTest(service=service):
                _, _, body = self.run_cgi(service, envelope(service, "GetRelayOutputs", header=wsse()))
                self.assertIn("tds:GetRelayOutputsResponse", body)
                self.assertNotIn("tmd:RelayOutputs", body)
                self.assertNotRegex(body, r"<tt:IdleState>close</tt:IdleState>")

    # ---------------------------------------------------------------- unknown operation
    def test_unknown_operation_with_the_switch_on_is_action_not_supported(self):
        conf = json.loads(self.conf.read_text())
        conf["adv_fault_if_unknown"] = True
        path = Path(self.tmp.name) / "fault.json"
        path.write_text(json.dumps(conf))
        saved, type(self).conf = self.conf, path
        try:
            _, _, body = self.run_cgi("device_service", envelope("device_service", "GetFooBar", header=wsse()))
        finally:
            type(self).conf = saved
        self.assertIn("ActionNotSupported", body)

    # ---------------------------------------------------------------- ptz
    @unittest.skipUnless(os.path.exists("/bin/motors"), "the server enables PTZ only when /bin/motors exists")
    def test_ptz_unknown_profile_and_out_of_range_position_fault(self):
        _, _, body = self.run_cgi("ptz_service", envelope("ptz_service", "GetStatus",
                                                          "<ProfileToken>no_such_profile</ProfileToken>", wsse()))
        self.assertIn("NoProfile", body)
        _, _, body = self.run_cgi("ptz_service", envelope(
            "ptz_service", "AbsoluteMove", '<ProfileToken>Profile_0</ProfileToken><Position><tt:PanTilt x="5" y="5" '
            'space="http://www.onvif.org/ver10/tptz/PanTiltSpaces/PositionGenericSpace"/></Position>', wsse()))
        self.assertIn("InvalidPosition", body)


if __name__ == "__main__":
    unittest.main()
