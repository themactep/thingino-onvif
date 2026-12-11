#!/usr/bin/env python3
"""A pull-point subscription slot that is freed (Unsubscribe, or expiry in
onvif_notify_server) must not hand its unpulled event messages to the next
subscription that takes the slot.

Each case runs onvif_notify_server and the events_service CGI against each
other through their shared memory, with the stock res/onvif.json. Both use
fixed names (/dev/shm, /run/motion, /var/www/onvif), so each case runs in a
forked child that moves into a mount namespace of its own (in a user
namespace when not root) with tmpfs over /dev/shm, /run and /var: the test
process itself, and a server running on the host, are not touched. Where the
namespace cannot be made, the case is skipped.

Build the servers first (make, or make debug for AddressSanitizer); set
ONVIF_SERVER and ONVIF_NOTIFY_SERVER to their paths when they are not at the
top of the tree. ASAN_OPTIONS and UBSAN_OPTIONS are passed on (with
detect_leaks=0 unless they say otherwise), and a sanitizer report from either
server fails the case. The host must have no
streamer config (/run/prudynt.json, /etc/prudynt.json,
/etc/streamer.d/rtsp.json, /etc/timps.conf, /etc/raptor.conf), whose login
would take the place of the config's; the cases are skipped when it does.
"""

from __future__ import annotations

import json
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time
import traceback
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SERVER = Path(os.environ.get("ONVIF_SERVER", ROOT / "onvif_simple_server"))
NOTIFY = Path(os.environ.get("ONVIF_NOTIFY_SERVER", ROOT / "onvif_notify_server"))
STREAMER_CONFIGS = ["/run/prudynt.json", "/etc/prudynt.json", "/etc/streamer.d/rtsp.json", "/etc/timps.conf", "/etc/raptor.conf"]
SANITIZER_REPORTS = ("runtime error:", "ERROR: AddressSanitizer")

RELAY = "tns1:Device/Trigger/Relay"
MOTION = "tns1:VideoSource/MotionAlarm"
SKIP = 77


def private_namespace():
    """Move this (forked) process into a mount namespace of its own, with
    tmpfs over the servers' fixed paths. Returns None, or why it cannot."""
    if not hasattr(os, "unshare"):
        return "os.unshare needs Python 3.12"
    uid, gid = os.geteuid(), os.getegid()
    try:
        if uid == 0:
            os.unshare(os.CLONE_NEWNS)
            subprocess.run(["mount", "--make-rprivate", "/"], check=True, capture_output=True)
        else:
            os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNS)
            Path("/proc/self/setgroups").write_text("deny")
            Path("/proc/self/uid_map").write_text(f"0 {uid} 1")
            Path("/proc/self/gid_map").write_text(f"0 {gid} 1")
        for d in ("/dev/shm", "/run", "/var"):
            subprocess.run(["mount", "-t", "tmpfs", "onvif_test", d], check=True, capture_output=True)
    except (OSError, subprocess.CalledProcessError) as e:
        return f"no private mount namespace ({e})"
    return None


def sanitizer_env():
    env = {k: os.environ[k] for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS") if k in os.environ}
    # LeakSanitizer reports the config parser's allocations as the CGI exits, before
    # its output is flushed; those are not what these cases test
    if "detect_leaks" not in env.get("ASAN_OPTIONS", ""):
        env["ASAN_OPTIONS"] = ":".join(filter(None, (env.get("ASAN_OPTIONS"), "detect_leaks=0")))
    return env


def envelope(op, inner=""):
    return ('<?xml version="1.0" encoding="UTF-8"?>'
            '<s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            'xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2" '
            'xmlns:tns1="http://www.onvif.org/ver10/topics"><s:Header/><s:Body>'
            f'<{op} xmlns="http://www.onvif.org/ver10/events/wsdl">{inner}</{op}></s:Body></s:Envelope>')


def topic_filter(topic):
    return ('<Filter><wsnt:TopicExpression Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet">'
            f'{topic}</wsnt:TopicExpression></Filter>')


@unittest.skipUnless(SERVER.exists() and NOTIFY.exists(), f"build the servers first ({SERVER}, {NOTIFY})")
@unittest.skipIf(any(os.path.exists(p) for p in STREAMER_CONFIGS), "a streamer config on this host sets the login")
class EventSlotReuseTest(unittest.TestCase):
    def in_namespace(self, case):
        """Run CASE in a forked child, in a namespace of its own with the
        notify server running; report its failure or skip here."""
        rfd, wfd = os.pipe()
        pid = os.fork()
        if pid == 0:
            os.close(rfd)
            code, msg = 0, ""
            try:
                why = private_namespace()
                if why:
                    code, msg = SKIP, why
                else:
                    self.start_notify()
                    try:
                        case()
                    finally:
                        self.stop_notify()
            except AssertionError:
                code, msg = 1, traceback.format_exc()
            except BaseException:
                code, msg = 2, traceback.format_exc()
            os.write(wfd, msg.encode(errors="replace"))
            os._exit(code)
        os.close(wfd)
        with os.fdopen(rfd, "rb") as f:
            msg = f.read().decode(errors="replace")
        code = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1])
        if code == SKIP:
            self.skipTest(msg)
        self.assertEqual(code, 0, msg)

    # ---------------------------------------------------------------- in the child
    def start_notify(self):
        self.tmp = Path(tempfile.mkdtemp())
        Path("/run/motion").mkdir(exist_ok=True)
        shutil.copytree(ROOT / "res", "/var/www/onvif", dirs_exist_ok=True)
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        # the stock events (the motion topics, and a Relay event for each relay output), no login
        conf["server"] = {"port": 8080, "ifs": "lo", "log_directory": "", "log_level": "FATAL"}
        conf["events_enable"] = 1
        self.conf = self.tmp / "onvif.json"
        self.conf.write_text(json.dumps(conf))
        self.notify_err = self.tmp / "notify.err"
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), **sanitizer_env()}
        with open(self.notify_err, "w") as err:
            self.notify = subprocess.Popen([str(NOTIFY), "-c", str(self.conf), "-p", str(self.tmp / "notify.pid")],
                                           cwd=ROOT / "res", env=env, stdout=subprocess.DEVNULL, stderr=err)
        for _ in range(50):
            if Path("/dev/shm/onvif_subscription").exists():
                return
            time.sleep(0.1)
        self.notify.kill()
        shutil.rmtree(self.tmp, ignore_errors=True)
        self.fail("onvif_notify_server did not create its shared memory")

    def stop_notify(self):
        self.notify.terminate()
        self.notify.wait(timeout=5)
        err = self.notify_err.read_text(errors="replace")
        shutil.rmtree(self.tmp, ignore_errors=True)
        for report in SANITIZER_REPORTS:
            self.assertNotIn(report, err, err[-1500:])

    def call(self, op, inner="", sub=None):
        body = envelope(op, inner)
        query = f"sub={sub}" if sub is not None else ""
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST",
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": "/onvif/events_service", "QUERY_STRING": query,
               "REQUEST_URI": "/onvif/events_service" + (f"?{query}" if query else ""), **sanitizer_env()}
        r = subprocess.run([str(SERVER), "-c", str(self.conf), "events_service"], input=body.encode(), env=env,
                           cwd=ROOT / "res", capture_output=True, timeout=20)
        err = r.stderr.decode(errors="replace")
        for report in SANITIZER_REPORTS:
            self.assertNotIn(report, err, err[-1500:])
        return r.stdout.decode(errors="replace")

    def subscribe(self, inner=""):
        body = self.call("CreatePullPointSubscription", inner)
        m = re.search(r"events_service\?sub=(\d+)", body)
        self.assertIsNotNone(m, body)
        return int(m.group(1))

    def pulled_topics(self, sub, limit=10):
        body = self.call("PullMessages", f"<Timeout>PT1S</Timeout><MessageLimit>{limit}</MessageLimit>", sub)
        self.assertIn("PullMessagesResponse", body)
        return re.findall(r"<wsnt:Topic[^>]*>([^<]+)</wsnt:Topic>", body)

    def slots(self):
        """{slot: id} of the slots in use, from the notify server's own
        listing (SIGUSR1, print_subscriptions())"""
        before = self.notify_err.stat().st_size
        self.notify.send_signal(signal.SIGUSR1)
        for _ in range(50):
            time.sleep(0.1)
            text = self.notify_err.read_text(errors="replace")[before:]
            if "Events" in text:
                break
        text = text.split("Subscriptions\n")[-1]
        return {int(n): int(i) for n, i in re.findall(r"Subscription (\d+)\n\t\tid:\s+(\d+)", text) if int(i)}

    def reuse(self, end_first):
        """An unfiltered subscription ended by END_FIRST(id), then one filtered on
        MotionAlarm, which must take the same slot and pull only its topic."""
        first = self.subscribe("<InitialTerminationTime>PT1S</InitialTerminationTime>")
        self.assertEqual(self.slots(), {0: first})
        end_first(first)
        second = self.subscribe(topic_filter(MOTION))
        self.assertEqual(self.slots(), {0: second}, "the second subscription did not take the freed slot")
        self.assertEqual(self.pulled_topics(second), [MOTION])

    # ---------------------------------------------------------------- the cases
    def test_unsubscribe_leaves_no_messages_in_the_slot(self):
        def end(sub):  # every topic's Initialized message is still queued
            self.assertIn("UnsubscribeResponse", self.call("Unsubscribe", sub=sub))
        self.in_namespace(lambda: self.reuse(end))

    def test_a_partly_pulled_slot_is_left_clean(self):
        def end(sub):
            self.assertEqual(len(self.pulled_topics(sub, limit=1)), 1)  # the rest stays queued
            self.assertIn("UnsubscribeResponse", self.call("Unsubscribe", sub=sub))
        self.in_namespace(lambda: self.reuse(end))

    def test_expiry_leaves_no_messages_in_the_slot(self):
        def end(sub):  # past its termination time (PT1S, up to 2 s) and the server's 0.5 s clean-up pass
            time.sleep(3.5)
        self.in_namespace(lambda: self.reuse(end))

    def test_a_filtered_subscription_gets_only_its_topic(self):
        def case():
            topics = self.pulled_topics(self.subscribe(topic_filter(RELAY)))
            self.assertTrue(topics)
            self.assertEqual(set(topics), {RELAY})
        self.in_namespace(case)


if __name__ == "__main__":
    unittest.main()
