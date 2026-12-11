"""Profile G: Recording Control, Recording Search, Replay Control and Receiver.

Written from the official device test specifications (Recording Control,
Recording Search, Replay Control and Receiver DTS 21.12, and the Profile G
section of the Profiles Conformance DTS) so that a camera's Profile G work, a
search and replay service over its SD-card recordings, can be measured as it
is built. A device without these services gets N/A on every test.

Every test here is read-only or a search session the device ends itself
(EndSearch), but RECORDING-5-1-19, which switches a job's mode and back
(--allow-config); none creates or deletes a recording, a job or a receiver
(the dynamic-recording cases of Recording Control are not here)."""
from __future__ import annotations

import datetime as dt
import re
import struct
import time

from . import rtsp
from .core import CONFIG, SESSION, test
from .soap import NS, local, xp, xt

G_SCOPE = "onvif://www.onvif.org/Profile/G"
REPLAY_EXT = 0xABAC         # ONVIF Streaming 6.3: the replay RTP header extension
CAPS = {  # service -> (prefix, the Capabilities element it answers with)
    "recording": ("trc", "trc:Capabilities"), "search": ("tse", "tse:Capabilities"),
    "replay": ("trp", "trp:Capabilities"), "receiver": ("trv", "trv:Capabilities"),
}


def _iso(s):
    try:
        return dt.datetime.fromisoformat((s or "").replace("Z", "+00:00"))
    except ValueError:
        return None


@test("X-G-PRESENT", "Profile G services are present when Profile G is claimed, and the reverse",
      "recording", profiles=("G",), ref="Profiles Conformance DTS, Profile G Support Check")
def t_present(r):
    have = {k: bool(r.f.get(f"svc.{k}")) for k in ("recording", "search", "replay")}
    claimed = bool(r.f.get("claims.G"))
    if not claimed and not any(have.values()):
        r.na("Profile G not claimed and no recording, search or replay service")
    missing = [k for k, v in have.items() if not v]
    if claimed:
        r.check(not missing, f"Profile G claimed ({G_SCOPE}) but no {', '.join(missing)} service")
    else:
        r.warn(f"{', '.join(k for k, v in have.items() if v)} offered but the {G_SCOPE} scope is not set")
    caps = r.d.get("events_caps") or {}
    r.check(r.f.get("events.pullpoint"), "Profile G requires PullPoint event subscriptions")
    mp = int(caps.get("MaxPullPoints", "0") or 0)
    r.check(mp >= 2, f"Events MaxPullPoints is {mp or 'absent'}; Profile G requires at least 2")


def _caps_test(svc):
    pfx, el = CAPS[svc]

    def fn(r):
        rep = r.ok(svc, "GetServiceCapabilities")
        cap = rep.x(el)
        if not r.check(cap, f"no {el} in the answer"):
            return
        r.info(" ".join(f"{k}={v}" for k, v in cap[0].attrib.items()) or "no attributes")
        r.d[f"{svc}_caps"] = dict(cap[0].attrib)
        if svc == "replay":
            r.info(f"ReversePlayback={cap[0].get('ReversePlayback', 'false')} (Profile G requires reverse replay)")
            r.check(cap[0].get("ReversePlayback") in ("true", "1"),
                    "ReversePlayback is not true (Profile G mandatory: Reverse Replay)", else_warn=True)
    return fn


def _consistency_test(svc):
    pfx, el = CAPS[svc]

    def fn(r):
        ns = NS[pfx]
        entry = (r.d.get("services") or {}).get(ns)
        if not r.check(entry, f"GetServices does not list {ns}"):
            return
        caps = entry.get("caps")
        inner = xp(caps, el) if caps is not None else []
        if not r.check(inner, f"GetServices (IncludeCapability=true) gives no {el} for {svc}"):
            return
        rep = r.ok(svc, "GetServiceCapabilities")
        direct = rep.x(el)
        if not r.check(direct, f"GetServiceCapabilities gives no {el}"):
            return
        a, b = dict(inner[0].attrib), dict(direct[0].attrib)
        diff = {k: (a.get(k), b.get(k)) for k in set(a) | set(b) if a.get(k) != b.get(k)}
        r.check(not diff, f"GetServices and GetServiceCapabilities disagree: {diff}")
    return fn


for _svc, (_cap_id, _cons_id, _title) in {
        "recording": ("RECORDING-1-1-1", "RECORDING-1-1-3", "Recording Control"),
        "search": ("SEARCH-1-1-1", "SEARCH-1-1-2", "Recording Search"),
        "replay": ("REPLAY-1-1-1", "REPLAY-1-1-2", "Replay"),
        "receiver": ("RECEIVER-1-1-1", "RECEIVER-1-1-2", "Receiver")}.items():
    test(_cap_id, f"{_title} GetServiceCapabilities", _svc, needs=(f"svc.{_svc}",), profiles=("G",),
         ref=f"{_title} DTS {_cap_id}")(_caps_test(_svc))
    test(_cons_id, f"GetServices and {_title} GetServiceCapabilities agree", _svc, needs=(f"svc.{_svc}",),
         profiles=("G",), ref=f"{_title} DTS {_cons_id}")(_consistency_test(_svc))


def _recordings(r):
    if "recordings" in r.d:
        return r.d["recordings"]
    rep = r.ok("recording", "GetRecordings")
    out = []
    for it in rep.x("trc:RecordingItem"):
        out.append({
            "token": xt(it, "tt:RecordingToken", ""),
            "source": xt(it, "tt:Configuration/tt:Source/tt:SourceId", ""),
            "content": xt(it, "tt:Configuration/tt:Content", ""),
            "retention": xt(it, "tt:Configuration/tt:MaximumRetentionTime", ""),
            "tracks": [(xt(t, "tt:TrackToken", ""), xt(t, "tt:Configuration/tt:TrackType", ""))
                       for t in xp(it, "tt:Tracks/tt:Track")],
        })
    r.d["recordings"] = out
    return out


@test("RECORDING-4-1-1", "GetRecordings: every recording has a token, a source and its tracks", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-1")
def t_get_recordings(r):
    recs = _recordings(r)
    r.check(recs, "no recordings (a Profile G device records at least its own video source)", else_warn=True)
    for rec in recs:
        r.check(rec["token"], "a RecordingItem without a RecordingToken")
        kinds = sorted({k for _, k in rec["tracks"]})
        r.info(f"{rec['token']}: source {rec['source'] or '?'}, tracks {kinds}, retention {rec['retention'] or '-'}")
        r.check(rec["tracks"], f"{rec['token']}: no tracks")
        r.check("Video" in kinds, f"{rec['token']}: no Video track", else_warn=True)
        toks = [t for t, _ in rec["tracks"]]
        r.check(len(toks) == len(set(toks)), f"{rec['token']}: duplicate track tokens {toks}")


@test("RECORDING-4-1-4", "GetRecordingJobs: every job points at a recording", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-4")
def t_get_jobs(r):
    recs = {x["token"] for x in _recordings(r)}
    rep = r.ok("recording", "GetRecordingJobs")
    jobs = rep.x("trc:JobItem")
    for j in jobs:
        tok, rec = xt(j, "tt:JobToken", ""), xt(j, "tt:JobConfiguration/tt:RecordingToken", "")
        mode = xt(j, "tt:JobConfiguration/tt:Mode", "")
        r.info(f"job {tok}: recording {rec}, mode {mode}")
        r.check(rec in recs, f"job {tok} names recording {rec!r}, which GetRecordings does not list")
        r.check(mode in ("Idle", "Active"), f"job {tok}: Mode {mode!r} is neither Idle nor Active")
    r.check(jobs, "no recording jobs (nothing is recording)", else_warn=True)
    r.d["jobs"] = {xt(j, "tt:JobToken", ""): j for j in jobs}


def _jobs(r):
    if "jobs" not in r.d:
        rep = r.ok("recording", "GetRecordingJobs")
        r.d["jobs"] = {xt(j, "tt:JobToken", ""): j for j in rep.x("trc:JobItem")}
    return r.d["jobs"]


def _same(a, b):
    """Two elements alike: the same text and attributes, recursively, in order."""
    from lxml import etree
    norm = lambda e: etree.tostring(e, method="c14n", with_comments=False)  # noqa: E731
    return norm(a) == norm(b) if a is not None and b is not None else a is b


def _items(r):
    rep = r.ok("recording", "GetRecordings")
    return {xt(i, "tt:RecordingToken", ""): i for i in rep.x("trc:RecordingItem")}


@test("RECORDING-4-1-2", "GetRecordingConfiguration of each recording is the one GetRecordings gives", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-2")
def t_get_recording_configuration(r):
    items = _items(r)
    if not items:
        r.na("no recordings")
    for tok, it in items.items():
        rep = r.call("recording", "GetRecordingConfiguration", f"<RecordingToken>{tok}</RecordingToken>")
        if not r.check(rep.ok, f"GetRecordingConfiguration {tok}: {rep.why()}"):
            continue
        a = rep.x("trc:RecordingConfiguration")
        b = xp(it, "tt:Configuration")
        r.check(a and b and [local(x.tag) for x in a[0]] == [local(x.tag) for x in b[0]]
                and all(_same(x, y) for x, y in zip(a[0], b[0])),
                f"{tok}: GetRecordingConfiguration differs from GetRecordings' Configuration")


@test("RECORDING-4-1-3", "GetRecordingConfiguration with an invalid RecordingToken faults", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-3")
def t_get_recording_configuration_bad(r):
    rep = r.call("recording", "GetRecordingConfiguration", "<RecordingToken>onvifcheck-no-such-recording</RecordingToken>")
    r.expect_fault(rep, "InvalidArgVal", "NoRecording")


@test("RECORDING-4-1-5", "GetRecordingJobConfiguration of each job is the one GetRecordingJobs gives", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-5")
def t_get_job_configuration(r):
    jobs = _jobs(r)
    if not jobs:
        r.na("no recording jobs")
    for tok, j in jobs.items():
        rep = r.call("recording", "GetRecordingJobConfiguration", f"<JobToken>{tok}</JobToken>")
        if not r.check(rep.ok, f"GetRecordingJobConfiguration {tok}: {rep.why()}"):
            continue
        a, b = rep.x("trc:JobConfiguration"), xp(j, "tt:JobConfiguration")
        r.check(a and b and [local(x.tag) for x in a[0]] == [local(x.tag) for x in b[0]]
                and all(_same(x, y) for x, y in zip(a[0], b[0])),
                f"{tok}: GetRecordingJobConfiguration differs from GetRecordingJobs' JobConfiguration")


@test("RECORDING-4-1-7", "GetRecordingJobState of each job: its recording, a state, its sources", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-7")
def t_get_job_state(r):
    jobs = _jobs(r)
    recs = set(_items(r))
    if not jobs:
        r.na("no recording jobs")
    for tok, j in jobs.items():
        rep = r.call("recording", "GetRecordingJobState", f"<JobToken>{tok}</JobToken>")
        if not r.check(rep.ok, f"GetRecordingJobState {tok}: {rep.why()}"):
            continue
        st = rep.x("trc:State")
        if not r.check(st, f"{tok}: no State"):
            continue
        rec, state = xt(st[0], "tt:RecordingToken", ""), xt(st[0], "tt:State", "")
        r.info(f"{tok}: {rec} {state}" + "".join(f", {xt(s, 'tt:SourceToken/tt:Token')} {xt(s, 'tt:State')}"
                                                for s in xp(st[0], "tt:Sources")))
        r.check(rec == xt(j, "tt:JobConfiguration/tt:RecordingToken", ""), f"{tok}: State names recording {rec!r}, the job another")
        r.check(rec in recs, f"{tok}: State names recording {rec!r}, which GetRecordings does not list")
        r.check(state in ("Idle", "Active", "PartiallyActive", "Error"), f"{tok}: State {state!r}", else_warn=True)
        want = {xt(s, "tt:SourceToken/tt:Token", "") for s in xp(j, "tt:JobConfiguration/tt:Source")}
        got = {xt(s, "tt:SourceToken/tt:Token", "") for s in xp(st[0], "tt:Sources")}
        r.check(got <= want, f"{tok}: state sources {sorted(got)}, the job's {sorted(want)}")


@test("RECORDING-4-1-9", "GetTrackConfiguration of each track is the one GetRecordings gives", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-9")
def t_get_track_configuration(r):
    items = _items(r)
    if not items:
        r.na("no recordings")
    for tok, it in items.items():
        for t in xp(it, "tt:Tracks/tt:Track"):
            tt = xt(t, "tt:TrackToken", "")
            rep = r.call("recording", "GetTrackConfiguration", f"<RecordingToken>{tok}</RecordingToken><TrackToken>{tt}</TrackToken>")
            if not r.check(rep.ok, f"GetTrackConfiguration {tok}/{tt}: {rep.why()}"):
                continue
            a, b = rep.x("trc:TrackConfiguration"), xp(t, "tt:Configuration")
            r.check(a and b and all(_same(x, y) for x, y in zip(a[0], b[0])),
                    f"{tok}/{tt}: GetTrackConfiguration differs from GetRecordings' track")


@test("RECORDING-4-1-10", "GetTrackConfiguration with an invalid TrackToken faults", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-10")
def t_get_track_configuration_bad(r):
    items = _items(r)
    if not items:
        r.na("no recordings")
    tok = next(iter(items))
    rep = r.call("recording", "GetTrackConfiguration", f"<RecordingToken>{tok}</RecordingToken>"
                 "<TrackToken>onvifcheck-no-such-track</TrackToken>")
    r.expect_fault(rep, "InvalidArgVal", "NoTrack")


@test("RECORDING-4-1-13", "GetRecordingJobConfiguration with an invalid JobToken faults", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-13")
def t_get_job_configuration_bad(r):
    rep = r.call("recording", "GetRecordingJobConfiguration", "<JobToken>onvifcheck-no-such-job</JobToken>")
    r.expect_fault(rep, "InvalidArgVal", "NoRecordingJob")


@test("RECORDING-4-1-14", "GetRecordingJobState with an invalid JobToken faults", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Recording Control DTS RECORDING-4-1-14")
def t_get_job_state_bad(r):
    rep = r.call("recording", "GetRecordingJobState", "<JobToken>onvifcheck-no-such-job</JobToken>")
    r.expect_fault(rep, "InvalidArgVal", "NoRecordingJob")


@test("X-RECORDING-OPTIONS", "GetRecordingOptions of each recording; its spare jobs and tracks", "recording",
      needs=("svc.recording",), profiles=("G",), ref="Profile G mandatory: GetRecordingOptions")
def t_get_recording_options(r):
    items = _items(r)
    if not items:
        r.na("no recordings")
    for tok in items:
        rep = r.call("recording", "GetRecordingOptions", f"<RecordingToken>{tok}</RecordingToken>")
        if not r.check(rep.ok, f"GetRecordingOptions {tok}: {rep.why()}"):
            continue
        job, track = rep.x("trc:Options/trc:Job"), rep.x("trc:Options/trc:Track")
        r.check(job and track, f"{tok}: Options without Job or Track")
        if job and track:
            r.info(f"{tok}: Job Spare={job[0].get('Spare')} CompatibleSources={job[0].get('CompatibleSources')!r}, "
                   f"Track SpareTotal={track[0].get('SpareTotal')}")


XSD = "http://www.w3.org/2001/XMLSchema"


def _qname(el, value):
    """A QName attribute value as {namespace}local, by the element's prefixes."""
    pre, _, loc = (value or "").rpartition(":")
    return "{%s}%s" % (el.nsmap.get(pre or None, ""), loc)


def _jobstate_messages(r, addr, want, timeout_s=20, op=None):
    """JobState messages pulled until each job in WANT has one (with property
    operation OP when given), or TIMEOUT_S passes: {job: (op, state, topic)}. A message
    of another topic fails the test as one that passed the JobState filter."""
    from .t_events import _pull
    got, stray, end = {}, set(), time.monotonic() + timeout_s
    while time.monotonic() < end and not set(want) <= set(got):
        rep = _pull(r, addr, "PT2S", 10)
        if not rep.ok:
            r.fail(f"PullMessages: {rep.why()}")
        for m in rep.x("wsnt:NotificationMessage"):
            topic = xt(m, "wsnt:Topic", "")
            if not topic.endswith("RecordingConfig/JobState"):
                stray.add(topic)
                continue
            job = xt(m, ".//tt:Source/tt:SimpleItem[@Name='RecordingJobToken']/@Value", "")
            o = xt(m, ".//tt:Message/@PropertyOperation", "")
            if op and o != op:
                continue
            got[job] = (o, xt(m, ".//tt:Data/tt:SimpleItem[@Name='State']/@Value", ""), topic)
    r.check(not stray, f"messages of other topics passed the JobState topic filter: {sorted(stray)}")
    return got


def _job_state(r, job):
    return r.ok("recording", "GetRecordingJobState", f"<JobToken>{job}</JobToken>").t("trc:State/tt:State")


@test("RECORDING-5-1-18", "JobState events: the property, and an Initialized state for every job", "recording",
      cat=SESSION, needs=("svc.recording", "svc.events"), profiles=("G",),
      ref="Recording Control DTS RECORDING-5-1-18")
def t_jobstate_initialized(r):
    from .t_events import _create, _filter, _sub_call
    jobs = list(_jobs(r))
    if not jobs:
        r.na("no recording jobs")
    props = r.ok("events", "GetEventProperties")
    js = props.x(".//*[local-name()='RecordingConfig']/*[local-name()='JobState']")
    if not r.check(js, "GetEventProperties has no tns1:RecordingConfig/JobState"):
        return
    md = xp(js[0], "tt:MessageDescription")
    if not r.check(md, "JobState has no MessageDescription"):
        return
    md = md[0]
    r.check(md.get("IsProperty") == "true", "JobState is not a property event (IsProperty)")
    src = {i.get("Name"): i for i in xp(md, "tt:Source/tt:SimpleItemDescription")}
    data = {i.get("Name"): i for i in xp(md, "tt:Data/tt:SimpleItemDescription")}
    r.check("RecordingJobToken" in src and local(_qname(src["RecordingJobToken"], src["RecordingJobToken"].get("Type")))
            == "RecordingJobReference", f"JobState Source: {sorted(src)} (RecordingJobToken, tt:RecordingJobReference)")
    r.check("State" in data and _qname(data["State"], data["State"].get("Type")) == "{%s}string" % XSD,
            f"JobState Data: {[(k, v.get('Type')) for k, v in data.items()]} (State, xs:string)")
    addr, _ = _create(r, _filter("tns1:RecordingConfig/JobState"))
    try:
        got = _jobstate_messages(r, addr, jobs)
    finally:
        _sub_call(r, addr, "wsnt", "Unsubscribe")
    r.info("; ".join(f"{j}: {o} {s}" for j, (o, s, _) in sorted(got.items())))
    for j in jobs:
        if not r.check(j in got, f"no JobState message for job {j}"):
            continue
        o, state, topic = got[j]
        r.check(topic.endswith("RecordingConfig/JobState"), f"{j}: topic {topic}")
        r.check(o == "Initialized", f"{j}: PropertyOperation {o!r}, not Initialized")
        r.check(state == _job_state(r, j), f"{j}: event State {state!r}, GetRecordingJobState {_job_state(r, j)!r}")
    other = sorted(set(got) - set(jobs))
    r.check(not other, f"JobState messages for jobs GetRecordingJobs does not list: {other}")


@test("RECORDING-5-1-19", "SetRecordingJobMode: a Changed JobState event with the new state", "recording",
      cat=CONFIG, needs=("svc.recording", "svc.events"), profiles=("G",),
      ref="Recording Control DTS RECORDING-5-1-19, RECORDING-2-1-29")
def t_jobstate_changed(r):
    from .t_events import _create, _filter, _sub_call
    jobs = _jobs(r)
    if not jobs:
        r.na("no recording jobs")
    job = next(iter(jobs))
    was = xt(jobs[job], "tt:JobConfiguration/tt:Mode", "")
    other = "Idle" if was == "Active" else "Active"
    addr, _ = _create(r, _filter("tns1:RecordingConfig/JobState"))
    try:
        _jobstate_messages(r, addr, [job], timeout_s=6)  # the initial states
        rep = r.call("recording", "SetRecordingJobMode", f"<JobToken>{job}</JobToken><Mode>{other}</Mode>")
        if not r.check(rep.ok, f"SetRecordingJobMode {job} {other}: {rep.why()}"):
            return
        try:
            got = _jobstate_messages(r, addr, [job], op="Changed")
            now = _job_state(r, job)
            mode = xt(r.ok("recording", "GetRecordingJobConfiguration", f"<JobToken>{job}</JobToken>").x(
                "trc:JobConfiguration")[0], "tt:Mode", "")
            r.info(f"{job}: {was} -> {other}; state now {now}; event {got.get(job)}")
            r.check(mode == other, f"{job}: Mode {mode!r} after SetRecordingJobMode {other}")
            if other == "Idle":
                r.check(now == "Idle", f"{job}: state {now!r} after SetRecordingJobMode Idle")
            if r.check(job in got, f"no Changed JobState message for {job} after SetRecordingJobMode {other}"):
                r.check(got[job][1] == now, f"{job}: event State {got[job][1]!r}, GetRecordingJobState {now!r}")
        finally:
            back = r.call("recording", "SetRecordingJobMode", f"<JobToken>{job}</JobToken><Mode>{was}</Mode>")
            r.check(back.ok, f"restoring {job} to {was}: {back.why()}")
    finally:
        _sub_call(r, addr, "wsnt", "Unsubscribe")


PROFILE_SOURCE = "http://www.onvif.org/ver10/schema/Profile"


def _spare_recording(r):
    """The first recording whose GetRecordingOptions signals a spare job and
    compatible media profiles, as the device test specification selects one
    (without deleting a job when none does): (token, profiles) or None"""
    for tok in _items(r):
        rep = r.call("recording", "GetRecordingOptions", f"<RecordingToken>{tok}</RecordingToken>")
        job = rep.x("trc:Options/trc:Job") if rep.ok else []
        if not job:
            continue
        try:
            spare = int(job[0].get("Spare") or 0)
        except ValueError:
            spare = 0
        sources = (job[0].get("CompatibleSources") or "").split()
        if spare > 0 and sources:
            return tok, sources
    return None


def _job_modes(r):
    rep = r.ok("recording", "GetRecordingJobs")
    return {xt(j, "tt:JobToken", ""): xt(j, "tt:JobConfiguration/tt:Mode", "") for j in rep.x("trc:JobItem")}


def _create_job(r, recording, profile, mode="Active"):
    return r.call("recording", "CreateRecordingJob",
                  f"<JobConfiguration><tt:RecordingToken>{recording}</tt:RecordingToken><tt:Mode>{mode}</tt:Mode>"
                  f'<tt:Priority>1</tt:Priority><tt:Source><tt:SourceToken Type="{PROFILE_SOURCE}">'
                  f"<tt:Token>{profile}</tt:Token></tt:SourceToken></tt:Source></JobConfiguration>")


def _job_on_profile(r, delete_check):
    """RECORDING-2-1-28 and -2-1-30: a job created Active on a recording with a
    spare job, its JobState event and state; then deleted, and with
    DELETE_CHECK gone from GetRecordingJobs. The jobs there before are put back
    in their modes."""
    from .t_events import _create, _filter, _sub_call
    pick = _spare_recording(r)
    if not pick:
        r.na("no recording signals a spare job with compatible media profiles")
    rec, sources = pick
    before = _job_modes(r)
    addr, _ = _create(r, _filter("tns1:RecordingConfig/JobState"))
    job = None
    try:
        rep = _create_job(r, rec, sources[0])
        if not r.check(rep.ok, f"CreateRecordingJob on {rec} from {sources[0]}: {rep.why()}"):
            return
        job = rep.t("trc:JobToken", "")
        conf = rep.x("trc:JobConfiguration")
        if not r.check(job and conf, "CreateRecordingJobResponse without JobToken or JobConfiguration"):
            return
        conf = conf[0]
        for name, want in (("RecordingToken", rec), ("Mode", "Active"), ("Priority", "1"),
                           ("Source/tt:SourceToken/tt:Token", sources[0])):
            got = xt(conf, f"tt:{name}", "")
            r.check(got == want, f"JobConfiguration {name.split('/')[0]}: {got!r}, sent {want!r}")
        msgs = _jobstate_messages(r, addr, [job], op="Initialized")
        state = r.ok("recording", "GetRecordingJobState", f"<JobToken>{job}</JobToken>")
        st, src_st = state.t("trc:State/tt:State", ""), state.t("trc:State/tt:Sources/tt:State", "")
        r.info(f"{job} on {rec} from {sources[0]}: event {msgs.get(job)}, state {st}, source {src_st}")
        r.check(st in ("Active", "PartiallyActive"), f"{job}: State {st!r}, not Active")
        r.check(src_st == "Active", f"{job}: Sources State {src_st!r}, not Active")
        r.check(state.t("trc:State/tt:RecordingToken", "") == rec, f"{job}: RecordingToken not {rec}")
        if r.check(job in msgs, f"no Initialized JobState message for {job}"):
            r.check(msgs[job][1] == st, f"{job}: event State {msgs[job][1]!r}, GetRecordingJobState {st!r}")
    finally:
        if job:
            gone = r.call("recording", "DeleteRecordingJob", f"<JobToken>{job}</JobToken>")
            r.check(gone.ok, f"DeleteRecordingJob {job}: {gone.why()}")
            now = _job_modes(r)
            if delete_check:
                r.check(job not in now, f"{job} still in GetRecordingJobs after DeleteRecordingJob")
            for tok, mode in before.items():
                if tok in now and now[tok] != mode:
                    back = r.call("recording", "SetRecordingJobMode", f"<JobToken>{tok}</JobToken><Mode>{mode}</Mode>")
                    r.check(back.ok, f"restoring {tok} to {mode}: {back.why()}")
        _sub_call(r, addr, "wsnt", "Unsubscribe")


@test("RECORDING-2-1-28", "CreateRecordingJob on a media profile: the job as sent, an Active JobState event and state",
      "recording", cat=CONFIG, needs=("svc.recording", "svc.events"), profiles=("G",),
      ref="Recording Control DTS RECORDING-2-1-28")
def t_create_job(r):
    _job_on_profile(r, delete_check=False)


@test("RECORDING-2-1-30", "DeleteRecordingJob: a job created on a media profile is gone from GetRecordingJobs",
      "recording", cat=CONFIG, needs=("svc.recording", "svc.events"), profiles=("G",),
      ref="Recording Control DTS RECORDING-2-1-30")
def t_delete_job(r):
    _job_on_profile(r, delete_check=True)


@test("SEARCH-4-1-1", "GetRecordingSummary: a time span and the recording count", "search",
      needs=("svc.search",), profiles=("G",), ref="Recording Search DTS SEARCH-4-1-1")
def t_summary(r):
    rep = r.ok("search", "GetRecordingSummary")
    s = rep.x("tse:Summary")
    if not r.check(s, "no Summary"):
        return
    a, b = _iso(xt(s[0], "tt:DataFrom")), _iso(xt(s[0], "tt:DataUntil"))
    n = xt(s[0], "tt:NumberRecordings")
    r.info(f"DataFrom {a}, DataUntil {b}, NumberRecordings {n}")
    r.check(a and b, "DataFrom or DataUntil missing or not xs:dateTime")
    if a and b:
        r.check(a <= b, "DataFrom is after DataUntil")
        r.d["search_span"] = (a, b)
    if r.f.get("svc.recording"):
        recs = _recordings(r)
        r.check(str(len(recs)) == (n or ""), f"NumberRecordings {n} but GetRecordings lists {len(recs)}")


def _search(r, find_op, results_op, find_inner, result_xpath, max_wait=20.0):
    """Run one search to completion; returns (results, final state). Always
    ends the search (EndSearch) unless the device reported Completed."""
    rep = r.ok("search", find_op, find_inner)
    tok = rep.t("tse:SearchToken")
    if not r.check(tok, f"{find_op}: no SearchToken"):
        return [], ""
    out, state, t0 = [], "", time.monotonic()
    try:
        while time.monotonic() - t0 < max_wait:
            rs = r.call("search", results_op, f"<SearchToken>{tok}</SearchToken><MaxResults>100</MaxResults>"
                        "<WaitTime>PT2S</WaitTime>")
            if not r.check(rs.ok, f"{results_op}: {rs.why()}"):
                break
            out += rs.x(result_xpath)
            state = rs.t("tse:ResultList/tt:SearchState", "")
            if state == "Completed":
                break
        r.check(state == "Completed", f"{find_op}: SearchState {state or 'absent'} after {max_wait:.0f} s",
                else_warn=True)
        return out, state
    finally:
        if state != "Completed":
            e = r.call("search", "EndSearch", f"<SearchToken>{tok}</SearchToken>")
            r.check(e.ok, f"EndSearch: {e.why()}", else_warn=True)


@test("SEARCH-2-1-17", "FindRecordings finds the recordings GetRecordings lists", "search", cat=SESSION,
      needs=("svc.search",), profiles=("G",), ref="Recording Search DTS SEARCH-2-1-17")
def t_find_recordings(r):
    res, _ = _search(r, "FindRecordings", "GetRecordingSearchResults",
                     "<Scope/><KeepAliveTime>PT10S</KeepAliveTime>", "tse:ResultList/tt:RecordingInformation")
    found = {xt(i, "tt:RecordingToken", "") for i in res}
    r.info(f"{len(found)} recordings found: {', '.join(sorted(found))}")
    r.d["recording_info"] = {xt(i, "tt:RecordingToken", ""): i for i in res}
    if r.f.get("svc.recording"):
        listed = {x["token"] for x in _recordings(r)}
        r.check(found == listed, f"search found {sorted(found)}, GetRecordings lists {sorted(listed)}")


@test("SEARCH-2-1-18", "GetRecordingInformation agrees with the search results; earliest before latest",
      "search", cat=SESSION, needs=("svc.search",), profiles=("G",), ref="Recording Search DTS SEARCH-2-1-18")
def t_recording_information(r):
    info = r.d.get("recording_info")
    if info is None:
        t_find_recordings(r)
        info = r.d.get("recording_info") or {}
    if not info:
        r.na("the search found no recordings")
    for tok, found in info.items():
        rep = r.call("search", "GetRecordingInformation", f"<RecordingToken>{tok}</RecordingToken>")
        if not r.check(rep.ok, f"GetRecordingInformation {tok}: {rep.why()}"):
            continue
        ri = rep.x("tse:RecordingInformation")
        if not r.check(ri, f"{tok}: no RecordingInformation"):
            continue
        e, l_ = _iso(xt(ri[0], "tt:EarliestRecording")), _iso(xt(ri[0], "tt:LatestRecording"))
        status = xt(ri[0], "tt:RecordingStatus", "")
        r.info(f"{tok}: {e} .. {l_}, status {status}, {len(xp(ri[0], 'tt:Track'))} tracks")
        if e and l_:
            r.check(e <= l_, f"{tok}: EarliestRecording after LatestRecording")
            r.d.setdefault("recording_span", {})[tok] = (e, l_)
        r.check(status in ("Initiated", "Recording", "Stopped", "Removing", "Removed", "Unknown"),
                f"{tok}: RecordingStatus {status!r}")
        a = sorted(xt(t, "tt:TrackToken", "") for t in xp(found, "tt:Track"))
        b = sorted(xt(t, "tt:TrackToken", "") for t in xp(ri[0], "tt:Track"))
        r.check(a == b, f"{tok}: tracks differ between the search ({a}) and GetRecordingInformation ({b})")


@test("SEARCH-2-1-11", "EndSearch with an invalid SearchToken faults", "search", needs=("svc.search",),
      profiles=("G",), ref="Recording Search DTS SEARCH-2-1-11")
def t_end_bad(r):
    rep = r.call("search", "EndSearch", "<SearchToken>onvifcheck-no-such-search</SearchToken>")
    r.expect_fault(rep, "InvalidArgVal", "InvalidToken")


@test("SEARCH-3-1-5", "FindEvents (MaxMatches = 1) over the recordings", "search", cat=SESSION,
      needs=("svc.search",), profiles=("G",), ref="Recording Search DTS SEARCH-3-1-5")
def t_find_events(r):
    span = r.d.get("search_span")
    if span is None:
        rep = r.call("search", "GetRecordingSummary")
        a = _iso(rep.t("tse:Summary/tt:DataFrom")) if rep.ok else None
        span = (a, None) if a else None
    start = (span[0] if span else dt.datetime.now(dt.timezone.utc) - dt.timedelta(days=1))
    res, _ = _search(r, "FindEvents", "GetEventSearchResults",
                     f"<StartPoint>{start.strftime('%Y-%m-%dT%H:%M:%SZ')}</StartPoint><Scope/>"
                     "<SearchFilter/><IncludeStartState>true</IncludeStartState><MaxMatches>1</MaxMatches>"
                     "<KeepAliveTime>PT10S</KeepAliveTime>", "tse:ResultList/tt:Result")
    r.info(f"{len(res)} events: " + "; ".join(
        f"{xt(e, 'tt:RecordingToken')} {xt(e, 'tt:Time')} {xt(e, 'tt:Event/wsnt:Topic', '')}" for e in res[:4]))
    r.check(len(res) <= 1, f"MaxMatches 1 but {len(res)} results")
    r.check(res, "no event found (each recording has at least its RecordingHistory states)", else_warn=True)


@test("X-SEARCH-MEDIAATTR", "GetMediaAttributes for each recording at a time inside it", "search",
      cat=SESSION, needs=("svc.search",), profiles=("G",), ref="Profile G mandatory: GetMediaAttributes")
def t_media_attributes(r):
    """Asked at EarliestRecording, where a recording has data by definition
    (the official SEARCH test asks at a time a search returned, for the same
    reason), then at the middle of its span, which may fall in a gap: a
    device answers no MediaAttributes for a time it holds no data at."""
    spans = r.d.get("recording_span")
    if spans is None:
        t_recording_information(r)
        spans = r.d.get("recording_span") or {}
    if not spans:
        r.na("no recording with a time span")
    for tok, (e, l_) in spans.items():
        for at, must in ((e, True), (e + (l_ - e) / 2, False)):
            rep = r.call("search", "GetMediaAttributes", f"<RecordingTokens>{tok}</RecordingTokens>"
                         f"<Time>{at.strftime('%Y-%m-%dT%H:%M:%SZ')}</Time>")
            if not r.check(rep.ok, f"GetMediaAttributes {tok}: {rep.why()}"):
                continue
            ma = rep.x("tse:MediaAttributes")
            if not ma and not must:
                r.info(f"{tok} at {at:%Y-%m-%d %H:%M:%S}: no MediaAttributes (no data there)")
                continue
            if not r.check(ma and xt(ma[0], "tt:RecordingToken") == tok,
                           f"{tok}: MediaAttributes missing at EarliestRecording, or for another recording"):
                continue
            a, b = _iso(xt(ma[0], "tt:From")), _iso(xt(ma[0], "tt:Until"))
            r.check(a and b and a <= at.replace(microsecond=0) <= b,
                    f"{tok}: the attributes hold From {a} Until {b}, which does not include {at}")
            v = xp(ma[0], "tt:TrackAttributes/tt:VideoAttributes")
            r.info(f"{tok} at {at:%Y-%m-%d %H:%M:%S}: {len(xp(ma[0], 'tt:TrackAttributes'))} tracks"
                   + (f", video {xt(v[0], 'tt:Encoding')} {xt(v[0], 'tt:Width')}x{xt(v[0], 'tt:Height')}"
                      f" {xt(v[0], 'tt:Framerate')} fps" if v else ""))


@test("REPLAY-1-2-1", "GetReplayUri with an invalid RecordingToken faults", "replay", needs=("svc.replay",),
      profiles=("G",), ref="Replay Control DTS REPLAY-1-2-1")
def t_replay_bad(r):
    rep = r.call("replay", "GetReplayUri", "<StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport>"
                 "<tt:Protocol>RTSP</tt:Protocol></tt:Transport></StreamSetup>"
                 "<RecordingToken>onvifcheck-no-such-recording</RecordingToken>")
    r.expect_fault(rep, "InvalidArgVal", "NoRecording")


@test("X-REPLAY-CONFIG", "GetReplayConfiguration: a session timeout", "replay", needs=("svc.replay",),
      profiles=("G",), ref="Profile G mandatory: GetReplayConfiguration, SetReplayConfiguration")
def t_replay_config(r):
    rep = r.ok("replay", "GetReplayConfiguration")
    to = rep.t("trp:Configuration/tt:SessionTimeout")
    r.check(to, "no SessionTimeout")
    r.info(f"SessionTimeout {to}")


def _ext(pkt: bytes):
    """(profile, words) of an RTP header extension, or None."""
    if len(pkt) < 12 or not pkt[0] & 0x10:
        return None
    cc = pkt[0] & 0x0F
    off = 12 + 4 * cc
    if len(pkt) < off + 4:
        return None
    prof, n = struct.unpack("!HH", pkt[off:off + 4])
    return prof, pkt[off + 4:off + 4 + 4 * n]


@test("REPLAY-3-1-4", "Replay over RTP/RTSP/TCP: DESCRIBE and PLAY with Require: onvif-replay, RTP with "
      "the replay header extension", "replay", needs=("svc.replay",), profiles=("G",),
      ref="Replay Control DTS REPLAY-3-1-4; ONVIF Streaming spec 6 (replay)")
def t_replay_play(r):
    spans = r.d.get("recording_span") or {}
    recs = list(spans) or [x["token"] for x in (_recordings(r) if r.f.get("svc.recording") else [])]
    if not recs:
        r.na("no recording to replay")
    tok = recs[0]
    rep = r.ok("replay", "GetReplayUri", "<StreamSetup><tt:Stream>RTP-Unicast</tt:Stream><tt:Transport>"
               "<tt:Protocol>RTSP</tt:Protocol></tt:Transport></StreamSetup>"
               f"<RecordingToken>{tok}</RecordingToken>")
    uri = rep.t("trp:Uri", "")
    if not r.check(uri.startswith("rtsp://"), f"GetReplayUri: {uri!r} is not an rtsp:// URI"):
        return
    url, u, p, host, port = rtsp.clean_url(uri)
    c = rtsp.Conn(host, port, user=u or r.ctx.user, pw=p or r.ctx.password)
    err = c.open()
    if err:
        r.fail(err)
    try:
        req = [("Require", "onvif-replay")]
        d = c.request("DESCRIBE", url, [("Accept", "application/sdp")] + req)
        if not r.check(d.status == 200, f"DESCRIBE with Require: onvif-replay -> {d}"):
            return
        base = rtsp.content_base(d, url)
        trs = rtsp.tracks(d.body, base)
        r.check(re.search(r"^a=range:clock=", d.body, re.M), "the SDP has no a=range:clock= (the recording's span)",
                else_warn=True)
        if not r.check(trs, "the SDP has no media"):
            return
        for i, t in enumerate(trs):
            s = c.request("SETUP", t.url, [("Transport", f"RTP/AVP/TCP;unicast;interleaved={2 * i}-{2 * i + 1}")]
                          + req)
            if not r.check(s.status == 200, f"SETUP {t.kind} -> {s}"):
                return
        start = spans.get(tok, (None, None))[0]
        rng = f"clock={start.strftime('%Y%m%dT%H%M%SZ')}-" if start else "npt=0-"
        pl = c.request("PLAY", base, [("Range", rng), ("Rate-Control", "no")] + req)
        if not r.check(pl.status == 200, f"PLAY Range {rng} -> {pl}"):
            return
        c.read_frames(4.0)
        vid = [pkt for ch, _, pkt in c.frames if ch == 0]
        ext = [_ext(p) for p in vid]
        good = [e for e in ext if e and e[0] == REPLAY_EXT and len(e[1]) >= 12]
        r.info(f"{len(vid)} video packets, {len(good)} with the 0xABAC replay extension")
        r.check(vid, "no RTP after PLAY")
        r.check(vid and len(good) == len(vid),
                "RTP packets without the replay header extension (profile 0xABAC, NTP time, C/E/D bits)")
        c.request("TEARDOWN", base)
    finally:
        c.close()
