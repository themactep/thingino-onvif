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
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_search_cgi import PASS, SERVER, USER, fmp4, ts, wsse  # noqa: F401  (the same login and fMP4 header)

NOTIFY = Path(os.environ.get("ONVIF_NOTIFY_SERVER", Path(__file__).resolve().parents[1] / "onvif_notify_server"))


def namespace_available() -> bool:
    if not shutil.which("unshare"):
        return False
    r = subprocess.run(["unshare", "-rmn", "sh", "-c", "mount -t tmpfs none /run && mount -t tmpfs none /var"], capture_output=True)
    return r.returncode == 0


# Run inside a user and mount namespace (tmpfs over /run, /var, /dev/shm):
# the job list written with -r, the notify server started on it, a pull point
# on tns1:RecordingConfig/JobState, a job created and deleted; prints the
# JobState messages of each pull as JSON.
JOB_EVENTS_DRIVER = r"""
import json, os, re, subprocess, sys, time
from pathlib import Path
tests, root, server, notify, work = map(Path, sys.argv[1:6])
sys.path.insert(0, str(tests))
from test_search_cgi import USER, PASS, wsse
conf = json.loads((root / "res" / "onvif.json").read_text())
conf.setdefault("server", {}).update({"username": USER, "password": PASS, "log_level": "FATAL"})
state, control = work / "state", work / "control.sh"
state.write_text("enabled=false\nstreams=main,sub:s1\nrunning=0\n")
control.write_text("#!/bin/sh\n[ \"$1\" = streams ] && sed -i \"s/^streams=.*/streams=$2/\" " + str(state) + "\n")
control.chmod(0o755)
conf["recording"] = {"enable": True, "state": "cat " + str(state), "control": str(control)}
cf = work / "onvif.json"
cf.write_text(json.dumps(conf))
Path("/var/www/onvif").mkdir(parents=True)
os.symlink(root / "res" / "notify_files", "/var/www/onvif/notify_files")
subprocess.run([str(server), "-c", str(cf), "-r"], cwd=root / "res", check=True)
job_list = Path("/run/motion/recording_jobs").read_text().split()
n = subprocess.Popen([str(notify), "-c", str(cf), "-p", str(work / "notify.pid")])
for _ in range(100):
    if (work / "notify.pid").exists() and (work / "notify.pid").read_text().strip():
        break
    time.sleep(0.1)
time.sleep(1)

def call(service, op, inner, ns, sub=None):
    body = ('<?xml version="1.0" encoding="UTF-8"?><s:Envelope xmlns:s="http://www.w3.org/2003/05/soap-envelope" '
            'xmlns:tt="http://www.onvif.org/ver10/schema" xmlns:wsnt="http://docs.oasis-open.org/wsn/b-2">'
            f'<s:Header>{wsse()}</s:Header><s:Body><{op} xmlns="{ns}">{inner}</{op}></s:Body></s:Envelope>').encode()
    uri = f"/onvif/{service}" + (f"?sub={sub}" if sub else "")
    env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "REQUEST_METHOD": "POST", "TZ": "UTC",
           "CONTENT_LENGTH": str(len(body)), "CONTENT_TYPE": "application/soap+xml",
           "SCRIPT_NAME": f"/onvif/{service}", "REQUEST_URI": uri, "QUERY_STRING": f"sub={sub}" if sub else ""}
    for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
        if k in os.environ:
            env[k] = os.environ[k]
    r = subprocess.run([str(server), "-c", str(cf), service], input=body, env=env, cwd=root / "res", capture_output=True, timeout=20)
    sys.stderr.write(r.stderr.decode(errors="replace"))
    return r.stdout.decode(errors="replace")

EV, REC = "http://www.onvif.org/ver10/events/wsdl", "http://www.onvif.org/ver10/recording/wsdl"
def subscribe():
    out = call("events_service", "CreatePullPointSubscription",
               '<Filter><wsnt:TopicExpression Dialect="http://www.onvif.org/ver10/tev/topicExpression/ConcreteSet" '
               'xmlns:tns1="http://www.onvif.org/ver10/topics">tns1:RecordingConfig/JobState</wsnt:TopicExpression></Filter>', EV)
    return re.search(r"\?sub=(\d+)", out).group(1)

sub = subscribe()

def pull():
    time.sleep(0.5)
    t0 = time.monotonic()
    body = call("events_service", "PullMessages", "<Timeout>PT1S</Timeout><MessageLimit>10</MessageLimit>", EV, sub)
    took.append(time.monotonic() - t0)
    return re.findall(r'PropertyOperation="(\w+)".*?Name="RecordingJobToken" Value="([^"]+)".*?Name="State" Value="([^"]+)"', body)

JOB = ("<JobConfiguration><tt:RecordingToken>Recording_sub</tt:RecordingToken><tt:Mode>Idle</tt:Mode><tt:Priority>1</tt:Priority>"
       '<tt:Source><tt:SourceToken Type="http://www.onvif.org/ver10/schema/Profile"><tt:Token>Profile_1</tt:Token></tt:SourceToken>'
       "</tt:Source></JobConfiguration>")
took = []
steps = {"list": job_list, "start": sorted(pull())}
# nothing pending (the jobs that may be created have no value yet): the pull
# waits for its timeout
steps["idle"] = [pull(), took[-1] >= 0.8]
# the sub stream recorded under its own tag: deleted, it is offered again as
# Recording_sub, whose job the notify server has from -r's list
call("recording_service", "DeleteRecordingJob", "<JobToken>RecordingJob_s1</JobToken>", REC)
steps["deleted_s1"] = pull()
call("recording_service", "CreateRecordingJob", JOB, REC)
steps["created"] = pull()
call("recording_service", "DeleteRecordingJob", "<JobToken>RecordingJob_sub</JobToken>", REC)
steps["deleted"] = pull()
# a reading call does not bring a deleted job's file back
call("recording_service", "GetRecordingJobs", "", REC)
steps["files"] = sorted(p.name for p in Path("/run/motion").glob("recording_job_*"))
# a Deleted not pulled stays with its subscription: a new one in the freed
# slot gets the jobs as they are
call("recording_service", "CreateRecordingJob", JOB, REC)
time.sleep(0.5)
call("recording_service", "DeleteRecordingJob", "<JobToken>RecordingJob_sub</JobToken>", REC)
time.sleep(0.5)
call("events_service", "Unsubscribe", "", "http://docs.oasis-open.org/wsn/b-2", sub)
sub2 = subscribe()
steps["slot"] = [sub2 == sub]
sub = sub2
steps["reused"] = pull()
n.terminate(); n.wait()
print(json.dumps(steps))
"""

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
        # a recorded stream: its own profile, no spare job
        _, body = self.call(conf, "recording_service", "GetRecordingOptions", "<RecordingToken>Recording</RecordingToken>")
        self.assertIn('<trc:Job Spare="0" CompatibleSources="Profile_0"/>', body)

    # ---------------------------------------------------------------- creating and deleting jobs
    def recorder(self, streams, enabled=False):
        """A stand-in recorder: recording.state reads a state file, and
        recording.control logs its arguments and changes the file as the
        firmware's control changes the recorder"""
        tmp = Path(tempfile.mkdtemp(dir=self.tmp.name))
        statefile, log = tmp / "state", tmp / "control.log"
        statefile.write_text(f"enabled={'true' if enabled else 'false'}\nstreams={streams}\n"
                             f"running={1 if enabled else 0}\n{'armed=true' if enabled else ''}\n")
        control = tmp / "control.sh"
        control.write_text(f"""#!/bin/sh
echo "$*" >>{log}
case "$1" in
streams) sed -i "s/^streams=.*/streams=$2/" {statefile} ;;
mode)
	case "$2" in
	Active) sed -i -e 's/^enabled=.*/enabled=true/' -e 's/^running=.*/running=1/' {statefile}; echo armed=true >>{statefile} ;;
	Idle) sed -i -e 's/^enabled=.*/enabled=false/' -e 's/^running=.*/running=0/' -e '/^armed=/d' {statefile} ;;
	*) exit 2 ;;
	esac ;;
*) exit 2 ;;
esac
""")
        control.chmod(0o755)
        conf = self.conf("x=1", control=str(control))
        c = json.loads(conf.read_text())
        c["recording"]["state"] = f"cat {statefile}"
        conf.write_text(json.dumps(c))
        return conf, log

    def jobs(self, conf):
        _, body = self.call(conf, "recording_service", "GetRecordingJobs")
        return re.findall(r"<tt:JobToken>([^<]+)</tt:JobToken>.*?<tt:Mode>(\w+)<.*?<tt:Token>([^<]+)<", body)

    def test_an_empty_recording_for_each_profile_not_recorded(self):
        conf, _ = self.recorder("main")
        _, body = self.call(conf, "recording_service", "GetRecordings")
        self.assertEqual(re.findall(r"<trc:RecordingItem><tt:RecordingToken>([^<]+)<", body), ["Recording", "Recording_s1", "Recording_sub"])
        # Recording Search lists the same set; the new one holds nothing
        _, body = self.call(conf, "search_service", "GetRecordingSummary")
        self.assertIn("<tt:NumberRecordings>3</tt:NumberRecordings>", body)
        _, body = self.call(conf, "recording_service", "GetRecordingOptions", "<RecordingToken>Recording_sub</RecordingToken>")
        self.assertIn('<trc:Job Spare="1" CompatibleSources="Profile_1"/>', body)
        # on the card, not recorded: no job (its JobState event is not one the
        # notify server has)
        _, body = self.call(conf, "recording_service", "GetRecordingOptions", "<RecordingToken>Recording_s1</RecordingToken>")
        self.assertIn('<trc:Job Spare="0" CompatibleSources=""/>', body)
        # without a control, nothing can be created
        conf2 = self.conf("enabled=false\nstreams=main\nrunning=0")
        _, body = self.call(conf2, "recording_service", "GetRecordingOptions", "<RecordingToken>Recording_sub</RecordingToken>")
        self.assertIn('<trc:Job Spare="0" CompatibleSources="Profile_1"/>', body)

    def test_create_and_delete_a_job(self):
        conf, log = self.recorder("main")
        self.assertEqual(self.jobs(conf), [("RecordingJob", "Idle", "Profile_0")])
        job = ("<JobConfiguration><tt:RecordingToken>Recording_sub</tt:RecordingToken><tt:Mode>Active</tt:Mode><tt:Priority>1</tt:Priority>"
               '<tt:Source><tt:SourceToken Type="http://www.onvif.org/ver10/schema/Profile"><tt:Token>Profile_1</tt:Token></tt:SourceToken>'
               "</tt:Source></JobConfiguration>")
        st, body = self.call(conf, "recording_service", "CreateRecordingJob", job)
        self.assertEqual(st, 200, body)
        self.assertIn("<trc:JobToken>RecordingJob_sub</trc:JobToken>", body)
        self.assertRegex(body, r"<trc:JobConfiguration><tt:RecordingToken>Recording_sub</tt:RecordingToken><tt:Mode>Active</tt:Mode>"
                               r"<tt:Priority>1</tt:Priority><tt:Source><tt:SourceToken Type=\"[^\"]+/Profile\"><tt:Token>Profile_1<")
        # the stream added to the recorder's, then recording switched on
        self.assertEqual(log.read_text(), "streams main,sub:sub\nmode Active\n")
        self.assertEqual(self.jobs(conf), [("RecordingJob", "Active", "Profile_0"), ("RecordingJob_sub", "Active", "Profile_1")])
        _, body = self.call(conf, "recording_service", "GetRecordingJobState", "<JobToken>RecordingJob_sub</JobToken>")
        self.assertIn("<tt:RecordingToken>Recording_sub</tt:RecordingToken><tt:State>Active</tt:State>", body)
        st, body = self.call(conf, "recording_service", "DeleteRecordingJob", "<JobToken>RecordingJob_sub</JobToken>")
        self.assertEqual(st, 200, body)
        self.assertIn("DeleteRecordingJobResponse", body)
        self.assertEqual(log.read_text(), "streams main,sub:sub\nmode Active\nstreams main\n")
        self.assertEqual(self.jobs(conf), [("RecordingJob", "Active", "Profile_0")])
        # an Idle job on an idle recorder leaves the switch alone
        st, body = self.call(conf, "recording_service", "SetRecordingJobMode", "<JobToken>RecordingJob</JobToken><Mode>Idle</Mode>")
        st, body = self.call(conf, "recording_service", "CreateRecordingJob", job.replace(">Active<", ">Idle<"))
        self.assertEqual(st, 200, body)
        self.assertEqual(log.read_text().splitlines()[-1], "streams main,sub:sub")

    def test_create_and_delete_faults(self):
        conf, log = self.recorder("main,s1_main:s2")

        def create(recording, profile="Profile_1", mode="Active", kind="Profile"):
            return self.call(conf, "recording_service", "CreateRecordingJob",
                             f"<JobConfiguration><tt:RecordingToken>{recording}</tt:RecordingToken><tt:Mode>{mode}</tt:Mode>"
                             f'<tt:Priority>1</tt:Priority><tt:Source><tt:SourceToken Type="http://www.onvif.org/ver10/schema/{kind}">'
                             f"<tt:Token>{profile}</tt:Token></tt:SourceToken></tt:Source></JobConfiguration>")

        for args, code, sub in ((("Nothing",), "Sender", "ter:NoRecording"),
                                (("Recording",), "Receiver", "ter:MaxRecordingJobs"),       # it has a job
                                (("Recording_s1",), "Receiver", "ter:MaxRecordingJobs"),    # the card's, no spare job
                                (("Recording_sub", "Profile_0"), "Sender", "ter:BadConfiguration"),  # not its profile
                                (("Recording_sub", "Profile_9"), "Sender", "ter:BadConfiguration"),
                                (("Recording_sub", "Profile_1", "Paused"), "Sender", "ter:BadConfiguration"),
                                (("Recording_sub", "Profile_1", "Active", "Receiver"), "Sender", "ter:BadConfiguration")):
            with self.subTest(args=args):
                st, body = create(*args)
                self.assertNotEqual(st, 200)
                self.assertIn(code, body)
                self.assertIn(sub, body)
        # the first stream's job is not deleted; an unknown one faults
        st, body = self.call(conf, "recording_service", "DeleteRecordingJob", "<JobToken>RecordingJob</JobToken>")
        self.assertIn("ter:CannotDelete", body)
        st, body = self.call(conf, "recording_service", "DeleteRecordingJob", "<JobToken>RecordingJob_sub</JobToken>")
        self.assertIn("ter:NoRecordingJob", body)
        self.assertFalse(log.exists())
        # three streams: no room for another
        st, body = create("Recording_sub")
        self.assertEqual(st, 200, body)
        st, body = create("Recording_s1")
        self.assertIn("ter:MaxRecordingJobs", body)
        # switching recording on fails: the streams are put back
        conf3, log3 = self.recorder("main")
        c = json.loads(conf3.read_text())
        control = Path(c["recording"]["control"])
        control.write_text(control.read_text().replace("mode)", "mode) exit 1 ;;\nnomode)"))
        st, body = self.call(conf3, "recording_service", "CreateRecordingJob",
                             "<JobConfiguration><tt:RecordingToken>Recording_sub</tt:RecordingToken><tt:Mode>Active</tt:Mode><tt:Priority>1</tt:Priority>"
                             '<tt:Source><tt:SourceToken Type="http://www.onvif.org/ver10/schema/Profile"><tt:Token>Profile_1</tt:Token>'
                             "</tt:SourceToken></tt:Source></JobConfiguration>")
        self.assertIn("ter:ActionFailed", body)
        self.assertEqual(log3.read_text(), "streams main,sub:sub\nmode Active\nstreams main\n")
        self.assertEqual(self.jobs(conf3), [("RecordingJob", "Idle", "Profile_0")])
        # a control that fails
        conf2, _ = self.recorder("main")
        c = json.loads(conf2.read_text())
        c["recording"]["control"] = "false"
        conf2.write_text(json.dumps(c))
        st, body = self.call(conf2, "recording_service", "CreateRecordingJob",
                             "<JobConfiguration><tt:RecordingToken>Recording_sub</tt:RecordingToken><tt:Mode>Idle</tt:Mode><tt:Priority>1</tt:Priority>"
                             '<tt:Source><tt:SourceToken Type="http://www.onvif.org/ver10/schema/Profile"><tt:Token>Profile_1</tt:Token>'
                             "</tt:SourceToken></tt:Source></JobConfiguration>")
        self.assertIn("ter:ActionFailed", body)

    @unittest.skipUnless(NOTIFY.exists(), f"build the notify server first ({NOTIFY} not found)")
    @unittest.skipUnless(namespace_available(), "unshare cannot make a user and mount namespace here")
    def test_job_events_follow_create_and_delete(self):
        # a job's JobState property: Initialized when it is created, Deleted
        # when it is deleted; the notify server knows the jobs that may be
        # created from the list -r writes
        work = Path(tempfile.mkdtemp(dir=self.tmp.name))
        script = (f'mount -t tmpfs none /run && mount -t tmpfs none /var && mount -t tmpfs none /dev/shm || exit 77\n'
                  f'mkdir -p /run/motion\nexec "{sys.executable}" - "{Path(__file__).parent}" "{ROOT}" "{SERVER}" "{NOTIFY}" "{work}"\n')
        (work / "run.sh").write_text(script)
        env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin")}
        for k in ("ASAN_OPTIONS", "UBSAN_OPTIONS"):
            if k in os.environ:
                env[k] = os.environ[k]
        r = subprocess.run(["unshare", "-rmn", "sh", str(work / "run.sh")], input=JOB_EVENTS_DRIVER.encode(), env=env,
                           capture_output=True, timeout=60)
        err = r.stderr.decode(errors="replace")
        if r.returncode == 77:
            self.skipTest("the namespace's tmpfs mounts failed")
        self.assertEqual(r.returncode, 0, err[-1500:])
        for report in ("runtime error:", "ERROR: AddressSanitizer"):
            self.assertNotIn(report, err, err[-1500:])
        steps = json.loads(r.stdout.decode().strip().splitlines()[-1])
        # the recorded streams' jobs and one per profile's stream, under the
        # tag rmr would give it
        self.assertEqual(steps["list"], ["RecordingJob", "RecordingJob_s1", "RecordingJob_main", "RecordingJob_sub"])
        self.assertEqual(steps["start"], [["Initialized", "RecordingJob", "Idle"], ["Initialized", "RecordingJob_s1", "Idle"]])
        self.assertEqual(steps["idle"], [[], True])
        self.assertEqual(steps["deleted_s1"], [["Deleted", "RecordingJob_s1", "Idle"]])
        self.assertEqual(steps["created"], [["Initialized", "RecordingJob_sub", "Idle"]])
        self.assertEqual(steps["deleted"], [["Deleted", "RecordingJob_sub", "Idle"]])
        self.assertEqual(steps["files"], ["recording_job_RecordingJob"])
        self.assertEqual(steps["reused"], [["Initialized", "RecordingJob", "Idle"]])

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
