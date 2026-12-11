# onvifcheck

An ONVIF conformance and client-compatibility checker for IP cameras. It finds out what a
camera offers, runs the matching tests (about 150, over the device, discovery, media and
Media2, RTSP, PTZ, imaging, events, DeviceIO and the Profile G recording, search and replay
services) and reports PASS, WARN or FAIL for each. Every answer is validated against the
ONVIF schemas of release 26.06 and parsed the way the clients parse it: onvif-zeep-async 4.0.4,
the version Frigate 0.17 ships, plus replays of what Frigate, Home Assistant, go2rtc and
Synology Surveillance Station ask for.

It was written while bringing ONVIF up on [Thingino](https://github.com/themactep/thingino-firmware)
cameras, and works against any ONVIF camera. It is not an ONVIF conformance certificate: the
official Device Test Tool is for ONVIF members only.

## Install

Python 3.12 or newer (3.11 runs the checks; the host harness below sets its host name with 3.12's `os.unshare`):

```sh
python3 -m venv .venv
. .venv/bin/activate          # Windows: .venv\Scripts\activate
pip install -r requirements.txt
```

`requirements.txt` pins onvif-zeep-async 4.0.4, inside Frigate 0.17's `4.0.*`, so the zeep
view is Frigate's parse. It installs Pillow too, for the snapshot luminance check of
`X-IMG-EFFECT`; without Pillow that one check is skipped. The ONVIF schemas download from [onvif/specs](https://github.com/onvif/specs)
on the first run that validates, into `~/.cache/onvifcheck` (`$XDG_CACHE_HOME` when set,
`%LOCALAPPDATA%\onvifcheck` on Windows); `--fetch-schemas` downloads them again.

## Run

```sh
export ONVIF_USER=<user> ONVIF_PASS=<password>
python onvifcheck.py --list                         # the tests; no camera needed
python onvifcheck.py <camera-ip>                    # every read-only test
python onvifcheck.py <camera-ip> --client frigate   # what Frigate relies on
python onvifcheck.py <camera-ip> --suite ptz --allow-move --mac <last-two-octets>
python onvifcheck.py <camera-ip> -o results/        # write the run to a folder
python onvifcheck.py --discover                     # WS-Discovery probe
```

- **Credentials:** `-u` and `-p`, or `ONVIF_USER` and `ONVIF_PASS`; none is built in. Prefer
  the variables, since a shell keeps its history; the results record the command line with
  the password masked. `--auth wsse|digest|both` picks WS-Security, HTTP Digest or both.
- **Safe by default:** only queries and temporary event subscriptions run. Opt in to more:
  - `--allow-move`: PTZ and focus moves, each matched or returned (GotoHome and GotoPreset
    leave the head there);
  - `--allow-config`: `Set*` calls (imaging, relays), each restored after;
  - `--allow-preset-write`: SetPreset and RemovePreset (a head may keep positions in slots it
    does not list);
  - `--allow-robust`: malformed security headers and malformed XML (`X-AUTH-4`, `X-PARSE-1`),
    which a fragile server may not survive; a crash shows as no answer or as the web server's
    502 for a CGI that died.
- **The MAC gate:** opt-in tests run only when the camera's MAC, read over ONVIF, matches
  `--mac` (the whole MAC, or its last octets, at least two: `--mac 53:01`) or the fleet
  entry below, so a wrong address cannot move the wrong head.
- **Selecting tests:** `--suite` takes services
  (`device,discovery,media,media2,rtsp,ptz,imaging,events,deviceio,recording,search,replay,receiver,clients`),
  `--only` and `--skip` take test-ID globs, and `--client frigate|ha|go2rtc|synology` runs
  the tests that client depends on. The `rtsp` suite takes about 100 s, 75 s of it one
  test's hold on the first Digest nonce.
- **Schema checks:** an XSD error warns by default; `--strict-schema` makes it fail, and
  `--no-schema` skips validation and the zeep view.
- **Camera names**, optional:
  - `--fleet FILE` or `ONVIFCHECK_FLEET`, JSON as
    `{"units": {"<name>": {"mac": "<mac>", "last_ip": "<ip>"}}}`: the target can then be a
    camera's name or the tail of its MAC.
  - A resolver command named by `ONVIFCHECK_CAM`, that finds a camera's current address by
    name (its protocol is in `onvifcheck/camfleet.py`); `--no-cam` skips it.
- **Exit code:** 1 when any test fails or errors.

### Status meanings

| Status | Meaning |
|---|---|
| PASS | Met the spec and the clients' needs |
| WARN | Works, but off-spec in a way a client may trip on (schema error, zeep skip, missing optional data) |
| FAIL | A requirement is broken |
| ERROR | The test itself crashed (a tool bug, or a reply it could not parse) |
| N/A | The camera does not offer the feature |
| SKIP | Not allowed this run (needs `--allow-*`, or the MAC did not match) |

## What it checks on every answer

- **The spec view:** XSD validation against the 26.06 schemas. libxml2 rejects a few ONVIF
  types as non-deterministic, so their `##any` and `##targetNamespace` wildcards are narrowed to `##other` in a
  patched copy; a rejection that narrowing alone causes (an element the namespace declares
  nowhere, as in a newer release's extension) is not reported (`schema.py`).
- **The client view:** the same XML parsed by zeep, as onvif-zeep-async parses it in Frigate
  and Home Assistant. That parse is lenient: an element out of schema order is parked and the
  field reads `None`, with everything after it in that sequence. Each parked element is
  reported as a "zeep skip", the class of bug that cost Frigate its PTZ arrows on cameras that
  sent the default PTZ spaces out of order.
- **Real effect:** `GetStreamUri` is followed by RTSP (DESCRIBE, then a whole session over TCP
  and UDP, the RTP that arrives, keepalives, the Authorization forms clients send);
  `GetSnapshotUri` must return a JPEG; `X-IMG-EFFECT` checks that an accepted imaging setting
  changes the picture.

## Results

`-o DIR` writes `results.json`, `results.csv`, `summary.md` and `trace/`, one XML file per
SOAP exchange with its request and reply. Keep them private: they hold the camera's MAC and
address, the user name and WS-Security digests (the password element is blanked), and the
replies as received, which can include a snapshot URI that carries an API key.

## Test IDs

Test IDs follow the ONVIF device test specifications
([onvif/testspecs](https://github.com/onvif/testspecs)) where one applies, for example
`PTZ-1-1-1` or `EVENT-3-1-15`. The `X-*` tests are the tool's own: client behaviour Frigate,
Home Assistant, go2rtc and Synology rely on, checks that a setting the camera accepts
actually takes effect, and robustness checks: `X-EVENT-CB-1` to `-3` subscribe with callback
addresses an event server cannot or should not use (https without a TLS client, loopback,
multicast and broadcast hosts, user information, a line break) and end any subscription the
camera accepts at once; `X-AUTH-4` and `X-PARSE-1` (`--allow-robust`) send malformed tokens
and bodies and check that the server answers them and keeps answering.

`tools/testspec_map.py` maps the official test cases and the Profile S, T and G features onto
the tool's tests. It reads a clone of onvif/testspecs (`--testspecs` or `ONVIF_TESTSPECS`) and
writes the two lists as CSV; they are not shipped here, since the test specifications carry no
license to redistribute them.

## Without a camera: thingino-onvif on the host

```sh
tools/build-thingino-onvif.sh https://github.com/themactep/thingino-onvif@master build/
python3 onvifcheck.py --fetch-schemas      # first: the namespace below has no network
export ONVIF_USER=hosttest ONVIF_PASS=$(openssl rand -hex 8)
unshare -rmnu python3 tools/onvif_host.py --tree build/ --ns --ptz --port 8080 \
    --run python3 onvifcheck.py 192.0.2.1 --port 8080 --no-cam --mac 00:00:5e:00:53:01 \
    --allow-move --allow-config --allow-preset-write -o results/host
```

- `build-thingino-onvif.sh SRC OUT` builds thingino-onvif (a checkout's HEAD, a folder, or
  `URL@REF`) for the host, with the libraries it links (jct 1.2.1, mxml 4.0.4, mbedtls 3.6.7,
  each download checked against its SHA-256) built once into `~/.cache/onvifcheck/deps`.
- `onvif_host.py` serves that build as a CGI over HTTP, the way uhttpd runs it on a camera.
  With `--ns`, inside `unshare -rmnu` (an unprivileged user, mount, network and UTS namespace), it
  gets the servers' fixed paths on private tmpfs, a dummy interface `onvif0` at `192.0.2.1`
  with a documentation MAC, a camera's host name and `/etc/os-release`, the event server and
  the WS-Discovery daemon. Every shell backend the config names becomes an `echo` into a log.
  RTSP and snapshots are not there, so those tests fail on the host.
- Where unprivileged user namespaces are restricted (Ubuntu 24.04's AppArmor default,
  including GitHub's runners), allow them first:
  `sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0`.

## Other tools

| File | What it is |
|---|---|
| `crosscheck/` | onvifcheck against two independent clients: `run.sh url URL\|host TREE OUT ONVIFCHECK_OUT` runs `agsh-check.js` ([agsh/onvif](https://github.com/agsh/onvif) 1.1.1: about 35 reads, with WS-Security and then HTTP Digest alone, one pull point) and [onvif-go](https://github.com/0x524a/onvif-go)'s `onvif-diagnostics` (1.3.0) against one server, then `compare.py` lines their answers up with onvifcheck's own calls, operation by operation. A disagreement is a bug in one of the three |
| `tools/compare-runs.py` | Compares two runs' `results.json` test by test, worse and better, as text and Markdown: a test's status, and at the same status its schema errors and zeep skips (a new one is worse), so a regression inside a test that already warns is still seen; exits 1 when a test got worse. For CI: hold a change to "no test worse than its base" while the base itself still fails tests |
| `tools/relaylog.py` | A logging TCP relay for RTSP and ONVIF (HTTP): point a client (an NVR, a VMS) at it, and each message both ways is written to a log; Basic credentials are redacted to the user name. Standard library only |
| `tools/wsd-pidfile-race.py` | Reproduces thingino-onvif's discovery daemon pid-file race under BusyBox `start-stop-daemon -b -m` on the host |

## Adding a test

Tests are functions in `onvifcheck/t_<service>.py`, registered with
`@test(id, title, service, cat=..., needs=(features...), clients=(...), profiles=(...), ref=...)`.
`clients` names the client profiles that depend on the test; `--client` selects on it. The
`Run` object a test gets has:

- `call` / `ok(service, op, inner_xml)`: SOAP, with the schema checks attached;
- `check(cond, msg, else_warn=False)`, `warn`, `info`, `fail`, `na`;
- `expect_fault(reply, *subcodes)`;
- `r.d`: what discovery found (profiles, PTZ nodes and configurations, tokens);
- `r.f`: feature flags (`ptz.rel.pt.fov`, `ptz.cap.MoveStatus`, `imaging.focus.continuous`, ...).

`needs` turns a test into N/A when a flag is missing. A test that moves, writes config or
writes presets takes the matching `cat`, so the MAC gate and the `--allow-*` flags apply to it.

## License

MIT, see [LICENSE](LICENSE).
