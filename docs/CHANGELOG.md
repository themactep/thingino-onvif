# Changelog

## Unreleased
- Completed the stock config's bare `onvif://www.onvif.org/name` and `onvif://www.onvif.org/hardware` scopes with the host name and the `IMAGE_ID` of `/etc/os-release`, in `GetScopes` and WS-Discovery alike; the discovery daemon follows a host name change.
- Removed the bare `tns1:Device/HardwareFailure` placeholder from the default config and container templates; it had no producer.
- Added `tests/container_test_events.sh`, wired into `container_test.sh`, with PullPoint and conditional `StorageFailure`/`TemperatureCritical` failure coverage.
- Events: `HardwareFailure` sub-topics carry `Failed` (`Critical` for `TemperatureCritical`) in PullMessages, Notify and GetEventProperties; events without sources no longer emit an empty `tt:Source`. `StorageFailure` is in the default config.
- Fixed the Imaging `GetImagingSettings` and `GetOptions` builders to use the ONVIF 20 element names and extension nesting, including the `NoiseReduction`/`NoiseReductionOptions` `Level` children.
- Synced the stock config templates with the `light ir` / `ircut` / Profile T fixes and set the default IR-cut state to `On`.
- WS-Discovery aligned with ONVIF Core 26.06 and WS-Discovery 2005/04:
  - Hello/ProbeMatches/ResolveMatches advertise `tds:Device` and `tdn:NetworkVideoTransmitter`
  - Probe type and scope matching, Resolve/ResolveMatches, duplicate suppression
  - Stable serial/persistent-MAC endpoint UUID, boot-time AppSequence instance IDs
  - Configurable scopes, single-datagram size guard, IPv4+IPv6 dual-stack
  - `SetDiscoveryMode` with live `SIGHUP` transition, truthful discovery capabilities
  - `GetEndpointReference` now returns the ONVIF GUID element
  - `GetNetworkInterfaces` reports IPv6 addresses
- Reorganized source tree: all C/H sources moved to `src/`
- XML templates relocated under `xml/` in the source tree; installed paths under `/var/www/onvif/*` unchanged
- Introduced `docs/` with comprehensive documentation:
  - README, CONFIGURATION, API, DEPLOYMENT, TROUBLESHOOTING, CHANGELOG
- Modular configuration system finalized:
  - Main: `/etc/onvif.json`
  - Modules: `/etc/onvif.d/{profiles,ptz,relays,events}.json`
- Syslog-based logging with proper levels (FATAL..TRACE); foreground respects CLI `-d`
- Removed legacy artifacts:
  - Monolithic `onvif_simple_server.json.example`
  - `extras/` directory contents not used by Thingino build (patch/build helpers)
- Cleaned up old references to `/etc/onvif_simple_server.json`; defaults now `/etc/onvif.json` and `/etc/onvif.d`
- Implemented ONVIF Imaging service (ver20) with IrCutFilter support, JSON configuration (`imaging` block), new CGI handlers, and `tools/onvif/test_imaging.sh` for validation.

## Migration Notes (Monolithic -> Modular)
- Config is no longer a single monolithic JSON file
- Split configuration as follows:
  - Device info, logging, global options: `/etc/onvif.json`
  - Media profiles (URLs, types, audio): `/etc/onvif.d/profiles.json`
  - PTZ: `/etc/onvif.d/ptz.json`
  - Relay outputs: `/etc/onvif.d/relays.json`
  - Events: `/etc/onvif.d/events.json`
- Init scripts (`S96onvif_discovery`, `S97onvif_notify`) updated to write modular files via `jct`
- No backward-compatibility layer is provided; images fully replace prior installations

