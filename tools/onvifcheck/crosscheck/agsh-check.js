#!/usr/bin/env node
// agsh-check.js: an independent second client for onvifcheck's verdicts.
// Reads a device through agsh/onvif (npm `onvif` 1.1.1, its own SOAP parser,
// not zeep) once with WS-Security and once with HTTP Digest only, and writes
// one JSON line per operation: {auth, op, ok, value | error}. Read-only, plus
// one pull-point subscription that it unsubscribes.
//
//   node agsh-check.js URL OUT.jsonl        (ONVIF_USER / ONVIF_PASS in the environment)
//
'use strict';
const path = require('path');
const fs = require('fs');
// The onvif npm package (agsh/onvif, tested with 1.1.1): installed beside this script, on NODE_PATH, or named by AGSH_ONVIF.
const { Onvif, Subscription } = require(process.env.AGSH_ONVIF || 'onvif');

const [url, outFile] = process.argv.slice(2);
if (!url || !outFile) {
  console.error('usage: agsh-check.js URL OUT.jsonl');
  process.exit(2);
}
const user = process.env.ONVIF_USER || '';
const pass = process.env.ONVIF_PASS || '';
const out = fs.createWriteStream(outFile);

// a short, comparable value per op: counts and the fields onvifcheck also reports
const summarise = (op, v) => {
  if (v == null) return v;
  const s = JSON.stringify(v);
  const n = (re) => (s.match(re) || []).length;
  switch (op) {
    case 'device.getDeviceInformation':
      return { manufacturer: v.manufacturer, model: v.model, firmwareVersion: v.firmwareVersion };
    case 'device.getServices':
      return { services: (v.services || v.service || v).length ?? n(/"namespace"/g) };
    case 'device.getScopes':
      return { scopes: Array.isArray(v) ? v.length : n(/scopeItem/g) };
    case 'media.getProfiles':
    case 'media2.getProfiles':
      return { profiles: Array.isArray(v) ? v.map((p) => p.token || p.$?.token) : s.slice(0, 200) };
    case 'media.getStreamUri':
    case 'media2.getStreamUri':
    case 'media.getSnapshotUri':
      return { uri: (v.uri || v).toString().replace(/\/\/[^/@]*@/, '//') };
    case 'ptz.getStatus':
      return { position: v.position, moveStatus: v.moveStatus };
    case 'ptz.getPresets':
      return { presets: Array.isArray(v) ? v.length : Object.keys(v || {}).length };
    case 'events.getEventProperties':
      return { motionAlarm: /motionalarm/i.test(s), cellMotion: /cellmotiondetector/i.test(s) };
    default:
      return s.length > 300 ? `${s.slice(0, 300)}...` : v;
  }
};

async function run(auth) {
  const onvif = new Onvif({ url, username: user, password: pass, useWSSecurity: auth === 'wsse', timeout: 10000 });
  const rec = (op, ok, x) => out.write(`${JSON.stringify({ auth, op, ok, ...(ok ? { value: summarise(op, x) } : { error: String(x?.message || x).slice(0, 300) }) })}\n`);
  try {
    await onvif.connect();
    rec('connect', true, { services: Object.keys(onvif.uri || {}) });
  } catch (e) {
    rec('connect', false, e);
    return;
  }
  const vs = onvif.activeSource?.sourceToken || onvif.activeSource?.token;
  const prof = onvif.activeSource?.profileToken;
  const has = (svc) => Boolean(onvif.uri && onvif.uri[svc]);
  const ops = [
    ['device.getSystemDateAndTime', () => onvif.device.getSystemDateAndTime()],
    ['device.getDeviceInformation', () => onvif.device.getDeviceInformation()],
    ['device.getServices', () => onvif.device.getServices({ includeCapability: true })],
    ['device.getCapabilities', () => onvif.device.getCapabilities()],
    ['device.getScopes', () => onvif.device.getScopes()],
    ['device.getHostname', () => onvif.device.getHostname()],
    ['device.getNetworkInterfaces', () => onvif.device.getNetworkInterfaces()],
    ['device.getNTP', () => onvif.device.getNTP()],
    ['device.getDNS', () => onvif.device.getDNS()],
    ['device.getDiscoveryMode', () => onvif.device.getDiscoveryMode()],
    ['device.getUsers', () => onvif.device.getUsers()],
    ['device.getRelayOutputs', () => onvif.device.getRelayOutputs()],
  ];
  if (has('media')) {
    ops.push(
      ['media.getServiceCapabilities', () => onvif.media.getServiceCapabilities()],
      ['media.getProfiles', () => onvif.media.getProfiles()],
      ['media.getVideoSources', () => onvif.media.getVideoSources()],
      ['media.getVideoEncoderConfigurations', () => onvif.media.getVideoEncoderConfigurations()],
      ['media.getStreamUri', () => onvif.media.getStreamUri({ protocol: 'RTSP' })],
      ['media.getSnapshotUri', () => onvif.media.getSnapshotUri({ profileToken: prof })],
    );
  }
  if (has('media2')) {
    ops.push(
      ['media2.getServiceCapabilities', () => onvif.media2.getServiceCapabilities()],
      ['media2.getProfiles', () => onvif.media2.getProfiles()],
      ['media2.getStreamUri', () => onvif.media2.getStreamUri({ protocol: 'RtspUnicast', profileToken: prof })],
    );
  }
  if (has('ptz')) {
    ops.push(
      ['ptz.getServiceCapabilities', () => onvif.ptz.getServiceCapabilities()],
      ['ptz.getNodes', () => onvif.ptz.getNodes()],
      ['ptz.getConfigurations', () => onvif.ptz.getConfigurations()],
      ['ptz.getStatus', () => onvif.ptz.getStatus({ profileToken: prof })],
      ['ptz.getPresets', () => onvif.ptz.getPresets({ profileToken: prof })],
    );
  }
  if (has('imaging')) {
    ops.push(
      ['imaging.getImagingSettings', () => onvif.imaging.getImagingSettings({ videoSourceToken: vs })],
      ['imaging.getOptions', () => onvif.imaging.getOptions({ videoSourceToken: vs })],
      ['imaging.getMoveOptions', () => onvif.imaging.getMoveOptions({ videoSourceToken: vs })],
    );
  }
  if (has('events')) ops.push(['events.getEventProperties', () => onvif.events.getEventProperties()]);
  if (has('recording')) ops.push(['recording.getRecordings', () => onvif.recording.getRecordings()]);
  if (has('search')) ops.push(['search.getRecordingSummary', () => onvif.search.getRecordingSummary()]);
  if (has('replay')) ops.push(['replay.getServiceCapabilities', () => onvif.replay.getServiceCapabilities()]);
  for (const [op, f] of ops) {
    try {
      rec(op, true, await f());
    } catch (e) {
      rec(op, false, e);
    }
  }
  if (has('events')) {
    const sub = new Subscription(onvif, {});
    const got = [];
    sub.on('data', (m) => got.push(m.topic?._ || ''));
    sub.on('error', () => {});
    try {
      await sub.subscribe();
      await new Promise((r) => setTimeout(r, 3000));
      rec('events.pullpoint', true, { messages: got.length, topics: [...new Set(got)].slice(0, 6) });
    } catch (e) {
      rec('events.pullpoint', false, e);
    } finally {
      try {
        await sub.unsubscribe();
      } catch (e) {
        rec('events.unsubscribe', false, e);
      }
    }
  }
  await onvif.close();
}

(async () => {
  for (const auth of ['wsse', 'digest']) await run(auth);
  out.end();
})();
