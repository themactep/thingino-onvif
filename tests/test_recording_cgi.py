#!/usr/bin/env python3
"""CGI-level tests of the Recording Control service's read operations
(recording_service.c), over a record tree and a stand-in for the recorder's
state command (recording.state), as tests/test_search_cgi.py does for search.
Build the server first (make); set ONVIF_SERVER to its path when it is not at
the top of the tree.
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
from test_search_cgi import PASS, SERVER, USER, fmp4, ts, wsse  # noqa: F401  (the same login and fMP4 header)

ROOT = Path(__file__).resolve().parents[1]
NS = {
    "device_service": "http://www.onvif.org/ver10/device/wsdl",
    "search_service": "http://www.onvif.org/ver10/search/wsdl",
    "recording_service": "http://www.onvif.org/ver10/recording/wsdl",
}


def envelope(service, op, inner="", auth=True):
    return ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            f'xmlns:tt="http://www.onvif.org/ver10/schema"><s:Header>{wsse() if auth else ""}</s:Header><s:Body>'
            f'<{op} xmlns="{NS[service]}">{inner}</{op}></s:Body></s:Envelope>')


@unittest.skipUnless(SERVER.exists(), f"build the server first ({SERVER} not found)")
class RecordingCgiTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        tmp = Path(cls.tmp.name)
        cls.rec = tmp / "raptor"
        for path, start in (("2026-12-10/12-00-00.mp4", "2026-12-10 12:00:00"), ("2026-12-10/12-00-00_s1.mp4", "2026-12-10 12:00:00")):
            p = cls.rec / path
            p.parent.mkdir(parents=True, exist_ok=True)
            p.write_bytes(fmp4())
            os.utime(p, (ts(start) + 300, ts(start) + 300))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def conf(self, state, recording=True, search=True, exit_code=0, control=None):
        """A config whose recording.state prints STATE (key=value lines) and
        exits with EXIT_CODE, and whose recording.control is CONTROL"""
        tmp = Path(self.tmp.name)
        n = len(list(tmp.glob("state-*.sh")))
        script = tmp / f"state-{n}.sh"
        script.write_text("#!/bin/sh\ncat <<'EOF'\n" + state + f"\nEOF\nexit {exit_code}\n")
        script.chmod(0o755)
        conf = json.loads((ROOT / "res" / "onvif.json").read_text())
        conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
        conf["search"] = {"enable": search,
                          "list": f"find {self.rec} -name '*.mp4' -type f -exec stat -c '%Y %s %n' {{}} + 2>/dev/null"}
        conf["recording"] = {"enable": recording, "state": str(script)}
        if control:
            conf["recording"]["control"] = control
        path = tmp / f"onvif-{n}.json"
        path.write_text(json.dumps(conf))
        return path

    def call(self, conf, service, op, inner="", auth=True):
        body = envelope(service, op, inner, auth)
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST", "TZ": "UTC",
               "ONVIF_SEARCH_DIR": str(Path(self.tmp.name) / "searches"),
               "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
               "SCRIPT_NAME": f"/onvif/{service}", "REQUEST_URI": f"/onvif/{service}"}
        r = subprocess.run([str(SERVER), "-c", str(conf), service], input=body.encode(), env=env, cwd=ROOT / "res",
                           capture_output=True, timeout=20)
        head, _, rest = r.stdout.decode(errors="replace").partition("\r\n\r\n")
        status = int(re.search(r"^Status: (\d+)", head, re.M).group(1)) if "Status:" in head else 200
        return status, rest

    RUNNING = "enabled=true\naudio=true\nstreams=main,sub:s1\nrunning=1\narmed=true"

    # ---------------------------------------------------------------- advertisement
    def test_advertised_only_when_enabled(self):
        _, body = self.call(self.conf(self.RUNNING), "device_service", "GetServices", "<IncludeCapability>true</IncludeCapability>", auth=False)
        self.assertIn("http://www.onvif.org/ver10/recording/wsdl", body)
        self.assertLess(body.index("recording_service"), body.index("search_service"))
        _, body = self.call(self.conf(self.RUNNING, recording=False), "device_service", "GetServices", auth=False)
        self.assertNotIn("recording_service", body)
        _, body = self.call(self.conf(self.RUNNING), "device_service", "GetCapabilities", "<Category>All</Category>", auth=False)
        self.assertRegex(body, r"<tt:Recording><tt:XAddr>[^<]+/onvif/recording_service</tt:XAddr>.*</tt:Recording>\s*<tt:Search>")

    def test_service_capabilities_need_no_credentials_the_rest_do(self):
        conf = self.conf(self.RUNNING)
        st, body = self.call(conf, "recording_service", "GetServiceCapabilities", auth=False)
        self.assertEqual(st, 200)
        self.assertIn('DynamicRecordings="false"', body)
        st, _ = self.call(conf, "recording_service", "GetRecordings", auth=False)
        self.assertEqual(st, 401)

    # ---------------------------------------------------------------- recordings and jobs
    def test_recordings_jobs_and_sources(self):
        conf = self.conf(self.RUNNING)
        _, body = self.call(conf, "recording_service", "GetRecordings")
        self.assertEqual(re.findall(r"<trc:RecordingItem><tt:RecordingToken>([^<]+)<", body), ["Recording", "Recording_s1"])
        _, body = self.call(conf, "recording_service", "GetRecordingJobs")
        jobs = re.findall(r"<tt:JobToken>([^<]+)</tt:JobToken>.*?<tt:RecordingToken>([^<]+)<.*?<tt:Mode>(\w+)<.*?<tt:Token>([^<]+)<", body)
        self.assertEqual(jobs, [("RecordingJob", "Recording", "Active", "Profile_0"), ("RecordingJob_s1", "Recording_s1", "Active", "Profile_1")])
        _, body = self.call(conf, "recording_service", "GetRecordingJobState", "<JobToken>RecordingJob_s1</JobToken>")
        self.assertIn("<tt:RecordingToken>Recording_s1</tt:RecordingToken><tt:State>Active</tt:State>", body)

    def test_job_states_follow_the_recorder(self):
        for state, mode, want in (("enabled=false\nrunning=0", "Idle", "Idle"),
                                  ("enabled=true\nrunning=0", "Active", "Error"),
                                  ("enabled=true\nrunning=1\narmed=false", "Active", "Error"),
                                  ("enabled=true\nrunning=1\narmed=true", "Active", "Active"),
                                  # switched on at run time, the configuration still off
                                  ("enabled=false\nrunning=1\narmed=true", "Idle", "Active"),
                                  # running for something else (timelapse), not recording
                                  ("enabled=false\nrunning=1\narmed=false", "Idle", "Idle")):
            with self.subTest(state=state):
                conf = self.conf(state)
                _, body = self.call(conf, "recording_service", "GetRecordingJobConfiguration", "<JobToken>RecordingJob</JobToken>")
                self.assertIn(f"<tt:Mode>{mode}</tt:Mode>", body)
                _, body = self.call(conf, "recording_service", "GetRecordingJobState", "<JobToken>RecordingJob</JobToken>")
                self.assertIn(f"<tt:State>{want}</tt:State>", body)
                self.assertEqual("<tt:Error>" in body, want == "Error")

    def test_a_configured_stream_without_files_is_a_recording(self):
        # a third stream, s2, has nothing on the card yet: both services list
        # it, Initiated, with no span and no track data in search
        conf = self.conf("enabled=true\naudio=false\nstreams=main,sub:s1,s2_main\nrunning=1\narmed=true")
        _, body = self.call(conf, "recording_service", "GetRecordings")
        self.assertEqual(re.findall(r"<trc:RecordingItem><tt:RecordingToken>([^<]+)<", body), ["Recording", "Recording_s1", "Recording_s2"])
        item = body[body.index("<tt:RecordingToken>Recording_s2<"):]
        self.assertEqual(re.findall(r"<tt:TrackType>(\w+)<", item.split("</trc:RecordingItem>")[0]), ["Video"])
        _, body = self.call(conf, "search_service", "GetRecordingInformation", "<RecordingToken>Recording_s2</RecordingToken>")
        self.assertIn("<tt:RecordingStatus>Initiated</tt:RecordingStatus>", body)
        self.assertNotIn("EarliestRecording", body)
        self.assertNotIn("<tt:Track>", body)
        _, body = self.call(conf, "recording_service", "GetRecordingJobs")
        self.assertIn("<tt:JobToken>RecordingJob_s2</tt:JobToken>", body)
        self.assertNotIn("<tt:SourceToken", body.split("RecordingJob_s2")[1])  # s2_main is not a media profile

    def test_recording_without_search(self):
        # no listing at all: the configured streams are the recordings
        conf = self.conf(self.RUNNING, search=False)
        _, body = self.call(conf, "recording_service", "GetRecordings")
        self.assertEqual(re.findall(r"<trc:RecordingItem><tt:RecordingToken>([^<]+)<", body), ["Recording", "Recording_s1"])
        _, body = self.call(conf, "recording_service", "GetRecordingJobState", "<JobToken>RecordingJob</JobToken>")
        self.assertIn("<tt:State>Active</tt:State>", body)

    def test_recording_off_or_no_state_leaves_search_as_it_was(self):
        # the card holds Recording and Recording_s1; the recorder is set to a third stream
        def summary(conf):
            _, body = self.call(conf, "search_service", "GetRecordingSummary")
            return int(re.search(r"<tt:NumberRecordings>(\d+)<", body).group(1))

        def jobs(conf):
            _, body = self.call(conf, "recording_service", "GetRecordingJobs")
            return re.findall(r"<tt:JobToken>([^<]+)<", body)

        s2 = "enabled=true\nstreams=main,sub:s1,s2_main\nrunning=1\narmed=true"
        self.assertEqual(summary(self.conf(s2)), 3)
        self.assertEqual(summary(self.conf(s2, recording=False)), 2)
        for conf in (self.conf("", exit_code=0), self.conf("not a state line"), self.conf(s2, exit_code=1)):
            self.assertEqual(summary(conf), 2)
            self.assertEqual(jobs(conf), [])

    def test_the_legacy_stream_index_and_tags(self):
        # stream=1 (sub) alone; a ring given twice and a tag taken are dropped, as rmr drops them
        conf = self.conf("enabled=true\nstream=1\nrunning=1\narmed=true")
        _, body = self.call(conf, "recording_service", "GetRecordingJobs")
        self.assertIn("<tt:Token>Profile_1</tt:Token>", body)
        conf = self.conf("enabled=true\nstreams=main, main ,sub:s1,s1_sub\nrunning=1\narmed=true")
        _, body = self.call(conf, "recording_service", "GetRecordingJobs")
        self.assertEqual(re.findall(r"<tt:JobToken>([^<]+)<", body), ["RecordingJob", "RecordingJob_s1", "RecordingJob_s1_sub"])

    def test_tracks_and_options(self):
        conf = self.conf(self.RUNNING)
        _, body = self.call(conf, "recording_service", "GetTrackConfiguration",
                            "<RecordingToken>Recording</RecordingToken><TrackToken>AUDIO001</TrackToken>")
        self.assertIn("<tt:TrackType>Audio</tt:TrackType>", body)
        _, body = self.call(conf, "recording_service", "GetRecordingOptions", "<RecordingToken>Recording</RecordingToken>")
        self.assertIn('<trc:Job Spare="0" CompatibleSources="Profile_0 Profile_1"/>', body)

    # ---------------------------------------------------------------- faults
    def test_set_recording_job_mode_switches_the_recorder(self):
        tmp = Path(tempfile.mkdtemp(dir=self.tmp.name))
        statefile, log = tmp / "state", tmp / "control.log"
        idle = "enabled=false\nstreams=main,sub:s1\nrunning=0\n"
        statefile.write_text(idle)
        control = tmp / "control.sh"
        control.write_text(f"""#!/bin/sh
echo "$*" >>{log}
[ "$1" = mode ] || exit 2
case "$2" in
Active) printf 'enabled=true\\nstreams=main,sub:s1\\nrunning=1\\narmed=true\\n' >{statefile} ;;
Idle) printf '{idle.replace(chr(10), chr(92) + "n")}' >{statefile} ;;
*) exit 2 ;;
esac
""")
        control.chmod(0o755)
        conf = self.conf(f"$(cat {statefile})", control=str(control))
        conf.write_text(conf.read_text().replace(json.dumps(json.loads(conf.read_text())["recording"]["state"]),
                                                 json.dumps(f"cat {statefile}")))

        def jobs():
            _, body = self.call(conf, "recording_service", "GetRecordingJobs")
            return re.findall(r"<tt:JobToken>([^<]+)</tt:JobToken>.*?<tt:Mode>(\w+)<", body)

        self.assertEqual(jobs(), [("RecordingJob", "Idle"), ("RecordingJob_s1", "Idle")])
        st, body = self.call(conf, "recording_service", "SetRecordingJobMode", "<JobToken>RecordingJob_s1</JobToken><Mode>Active</Mode>")
        self.assertEqual(st, 200, body)
        self.assertIn("SetRecordingJobModeResponse", body)
        self.assertEqual(log.read_text(), "mode Active\n")
        # one switch for every stream: both jobs follow
        self.assertEqual(jobs(), [("RecordingJob", "Active"), ("RecordingJob_s1", "Active")])
        _, body = self.call(conf, "recording_service", "GetRecordingJobState", "<JobToken>RecordingJob</JobToken>")
        self.assertIn("<tt:State>Active</tt:State>", body)
        # already in that mode: the recorder is left alone
        st, _ = self.call(conf, "recording_service", "SetRecordingJobMode", "<JobToken>RecordingJob</JobToken><Mode>Active</Mode>")
        self.assertEqual(st, 200)
        self.assertEqual(log.read_text(), "mode Active\n")
        st, _ = self.call(conf, "recording_service", "SetRecordingJobMode", "<JobToken>RecordingJob</JobToken><Mode>Idle</Mode>")
        self.assertEqual(st, 200)
        self.assertEqual(log.read_text(), "mode Active\nmode Idle\n")
        self.assertEqual(jobs(), [("RecordingJob", "Idle"), ("RecordingJob_s1", "Idle")])
        for inner, code in (("<JobToken>nope</JobToken><Mode>Active</Mode>", "ter:NoRecordingJob"),
                            ("<JobToken>RecordingJob</JobToken><Mode>Paused</Mode>", "ter:BadMode"),
                            ("<JobToken>RecordingJob</JobToken>", "ter:BadMode")):
            with self.subTest(inner=inner):
                st, body = self.call(conf, "recording_service", "SetRecordingJobMode", inner)
                self.assertEqual(st, 500)
                self.assertIn(code, body)
        self.assertEqual(log.read_text(), "mode Active\nmode Idle\n")
        # Active but not recording (the recorder down): the control runs again
        statefile.write_text("enabled=true\nstreams=main,sub:s1\nrunning=0\n")
        st, _ = self.call(conf, "recording_service", "SetRecordingJobMode", "<JobToken>RecordingJob</JobToken><Mode>Active</Mode>")
        self.assertEqual(st, 200)
        self.assertEqual(log.read_text(), "mode Active\nmode Idle\nmode Active\n")
        statefile.write_text(idle)
        # a control command that fails: a Receiver fault, the mode unchanged
        control.write_text("#!/bin/sh\nexit 1\n")
        st, body = self.call(conf, "recording_service", "SetRecordingJobMode", "<JobToken>RecordingJob</JobToken><Mode>Active</Mode>")
        self.assertEqual(st, 500)
        self.assertIn("ter:ActionFailed", body)
        self.assertIn("Receiver", body)
        self.assertEqual(jobs(), [("RecordingJob", "Idle"), ("RecordingJob_s1", "Idle")])

    def test_unknown_tokens_and_unsupported_operations_fault(self):
        conf = self.conf(self.RUNNING)
        for op, inner, code in (("GetRecordingConfiguration", "<RecordingToken>nope</RecordingToken>", "ter:NoRecording"),
                                ("GetTrackConfiguration", "<RecordingToken>Recording</RecordingToken><TrackToken>nope</TrackToken>", "ter:NoTrack"),
                                ("GetRecordingJobConfiguration", "<JobToken>nope</JobToken>", "ter:NoRecordingJob"),
                                ("GetRecordingJobState", "<JobToken>nope</JobToken>", "ter:NoRecordingJob"),
                                ("GetRecordingOptions", "<RecordingToken>nope</RecordingToken>", "ter:NoRecording"),
                                ("CreateRecording", "", "ActionNotSupported"),
                                ("SetRecordingJobMode", "<JobToken>RecordingJob</JobToken><Mode>Idle</Mode>", "ActionNotSupported")):
            with self.subTest(op=op):
                st, body = self.call(conf, "recording_service", op, inner)
                self.assertIn(st, (400, 500))
                self.assertIn(code, body)


if __name__ == "__main__":
    unittest.main()
