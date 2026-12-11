# Configuration Guide

The ONVIF Simple Server reads a single JSON config file: `/etc/onvif.json`.
The only other file it touches is `/etc/onvif.d/preset_tours.json`, which holds
PTZ preset tours created at runtime.

## /etc/onvif.json (main)
```
{
  "server": {
    "ifs": "wlan0",
    "log_directory": "/var/www/onvif/raw",
    "log_level": "INFO",            // FATAL..TRACE or 0-5 for backward compatibility
    "log_on_error_only": false,
    "port": 80,
    "username": "",
    "password": ""
  },
  "scopes": [
    "onvif://www.onvif.org/Profile/Streaming",
    "onvif://www.onvif.org/Profile/T",
    "onvif://www.onvif.org/hardware",
    "onvif://www.onvif.org/name"
  ],
  "profiles": { ... },   // media profiles and stream URLs
  "ptz": { ... },        // PTZ control and command hooks
  "relays": [ ... ],     // relay outputs behavior and shell commands
  "imaging": [ ... ],    // imaging/IR-cut configuration
  "events": [ ... ],     // events support and file-driven inputs
  "search": { ... },     // Recording Search over the recorder's files
  "recording": { ... }   // Recording Control over the recorder's configuration
}
```

Notes:
- Camera identity (manufacturer, model, firmware_ver, hardware_id, serial_num)
  is read from the system itself - /etc/os-release (NAME, IMAGE_ID, BUILD_ID),
  `soc -m` and `soc -s` - so it never goes stale. An optional `camera`
  section in this file overrides fields the system cannot provide.
- `server.ifs` is normally ignored: the primary interface is taken from the
  routing table (default route) at config load. This key is only a fallback
  when no default route exists.
- `scopes` is the fixed scope list returned by `GetScopes` and advertised in
  WS-Discovery Hello/ProbeMatches/ResolveMatches. It should contain at least
  one Profile, hardware and name scope. A bare `onvif://www.onvif.org/name`
  or `onvif://www.onvif.org/hardware` (the stock config's) is completed with
  the host name or the `IMAGE_ID` of `/etc/os-release`; an entry with a value
  is used as it is.
- WS-Discovery mode is changed at runtime with `SetDiscoveryMode`; the state
  is kept in `/tmp/onvif_discovery_mode` and defaults to `Discoverable`.
- `server.username`/`server.password` are only a fallback: by default the
  credentials are read from the installed streamer's own config
  (/etc/prudynt.json, /etc/streamer.d/rtsp.json, /etc/timps.conf or
  /etc/raptor.conf), so ONVIF auth always matches RTSP auth. When the streamer
  has no RTSP user configured, ONVIF stays open.
- `server.port` selects the ONVIF listen port (usually 80, behind the web server).
- `server.log_directory` enables raw SOAP request/response XML logging; empty
  disables it.

Events are file-driven: the notify daemon watches `input_file` and emits a
notification when it appears/disappears (Recording Control's job state events
carry the file's content instead). Each event carries one or more Source
items (the ONVIF catalog defines up to three, e.g. CellMotionDetector:
`VideoSourceConfigurationToken`, `VideoAnalyticsConfigurationToken`, `Rule`)
plus a Data item. The legacy single-item keys `source_name`/`source_type`/
`source_value` are still accepted.
```
"events": [
  {
    "input_file": "/run/motion/motion_alarm",
    "sources": [
      {
        "name": "VideoSourceConfigurationToken",
        "type": "tt:ReferenceToken",
        "value": "VideoSourceConfigToken"
      }
    ],
    "topic": "tns1:VideoSource/MotionAlarm"
  }
]
```

The topic selects the ONVIF data item. MotionAlarm carries `State`,
CellMotionDetector/Motion carries `IsMotion`, relay events carry `LogicalState`,
and the HardwareFailure sub-topics carry `Failed` (`Critical` for
TemperatureCritical). The default config includes StorageFailure (below); the
bare `tns1:Device/HardwareFailure` placeholder is gone. TemperatureCritical is
not in the default config, since only SoCs with a thermal zone (T32 and newer)
can raise it. Its entry has no `sources` (ONVIF Core 8.9.10): just `topic` and
`"input_file": "/run/motion/temperature_critical"`.

```json
{
  "input_file": "/run/motion/storage_failure",
  "sources": [
    { "name": "Token", "type": "tt:ReferenceToken", "value": "StorageToken_0" }
  ],
  "topic": "tns1:Device/HardwareFailure/StorageFailure"
}
```

Recording Search (the ONVIF Recording Search service, `/onvif/search_service`)
lists the recordings a recorder leaves on the camera's storage, in the layout
raptor's `rmr` writes: `<root>/YYYY-MM-DD/[HH/]HH-MM-SS[_<tag>].mp4` for the
continuous segments (local time; one ONVIF recording per tag, the untagged
files being `Recording`), `clips/` and `locked/` beside them with the same
layout. `timelapse/` is not listed.
```
"search": {
  "enable": true,
  "gap_seconds": 30,           // files further apart are separate recorded runs
  "max_segment_seconds": 3600, // a longer span between name and mtime is a clock step
  "list": "find /mnt/mmcblk0p1/raptor -name '*.mp4' -type f -exec stat -c '%Y %s %n' {} + 2>/dev/null"
}
```

`list` is a shell command printing one `<mtime> <size> <path>` line per file;
the service is advertised only when `enable` is set and `list` is not empty.
A file runs from the time in its name to its modification time; the edges of
the recorded runs are the `tns1:RecordingHistory/Recording/State` and
`.../Track/State` changes `FindEvents` reports, and a motion clip's start is a
`tns1:VideoSource/MotionAlarm` event. Searches are stateless (the SearchToken
encodes the query); a few bytes per live search under `/tmp/onvif_search`
count the results handed out and expire with the search's KeepAliveTime.

Recording Control (`/onvif/recording_service`) describes the
recorder as ONVIF recordings and jobs: the streams it is set to record (one
recording each, as Recording Search names them, with the recordings on the
storage), one job per configured stream, whose source is the media profile of
its stream (`main` the first profile, `sub` the second). A media profile whose
stream is not recorded has an empty recording too (`Recording_sub` for the
second), tagged as rmr would tag it, on which a job can be created.
```
"recording": {
  "enable": true,
  "state": "/usr/sbin/onvif-recording-state",
  "control": "/usr/sbin/onvif-recording-control"
}
```

`state` is a shell command printing `key=value` lines: `enabled`, `audio`,
`stream` and `streams` (the recorder's configuration, raptor rmr's
`[recording]` keys, `streams` read as rmr reads it) and `running` and `armed`
(the running recorder). A command that prints no such line, or exits non-zero,
gives no state and no configured stream. A job is `Active` when recording is
enabled, else `Idle`; its state is `Active` while the recorder runs armed (also
when it was switched on at run time with recording off in its configuration),
`Error` when it is enabled but not running or not armed.

`control` is a shell command, run with `mode Active` or `mode Idle` by
`SetRecordingJobMode` (it switches recording on or off) and with `streams
<list>` by `CreateRecordingJob` and `DeleteRecordingJob` (it sets the
recorder's `[recording] streams` to the list, `ring[:tag]` items as rmr reads
them, and applies it); it exits 0 when done. The recorder has one switch for
all its streams, so every job takes the mode set on one, and a job created
`Active` switches recording on (when that fails, the streams are put back). A
job is created on a profile's empty recording, from that profile, while the
recorder has room for another stream (three) and the job is one the notify
daemon has events for (below); the first stream's job, which rmr records
untagged, is not deleted (`ter:CannotDelete`; `SetRecordingJobMode Idle` stops
it). Creating and deleting take a lock (`/run/motion/recording_jobs.lock`), one
at a time. Without `control`, these operations fault `ter:ActionNotSupported`;
recordings and tracks cannot be created, changed or deleted, nor a job's
configuration changed (those operations fault `ter:ActionNotSupported` too).
The service is advertised only when `enable` is set and `state` is not empty.

Each job's state is a `tns1:RecordingConfig/JobState` property event (Source
`RecordingJobToken`, Data `State`, a string): the service writes it to
`/run/motion/recording_job_<job>` when it reads or changes the state (a reading
call only updates a file that is there; creating a job makes it), and removes
the file when the job is deleted; the notify daemon sends `Initialized` when
the file appears, `Changed` when its content changes and `Deleted` when it is
removed. The jobs it makes events for are listed in
`/run/motion/recording_jobs`, written by `onvif_simple_server -c CONF -r`
before the daemon starts (Thingino's `S97onvif_notify` runs it): the recorded
streams' jobs and one for each media profile's stream under the tag rmr would
give it (`RecordingJob_main`, `RecordingJob_sub`), which may be created later;
with recording off, `-r` removes the list. Restart the notify daemon after the
recorder's streams change outside Recording Control. A change of the recorder
that no Recording Control call sees (the recorder stopping, recording switched
elsewhere) is sent at the next call that reads the state.

## /etc/onvif.d/preset_tours.json
Created and updated by the PTZ service at runtime (`ptz_service.c`). Holds the
preset tour definitions for `PresetTour` operations.

## Using jct (JSON Config Tool)
The Thingino init scripts use `jct` to create/update JSON entries.
```
jct /etc/onvif.json create
jct /etc/onvif.json set scopes '["onvif://www.onvif.org/Profile/Streaming"]'
```
