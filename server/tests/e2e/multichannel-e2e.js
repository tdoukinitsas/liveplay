// Every output of a multichannel interface plays on its own channel, and on no
// other (#107).
//
// The report: a 16-channel BlackHole, a sound sent to channel 1, and the same
// sound, quieter, on 3, 5 and 7; channels 3 to 16 silent whatever was sent to
// them. The server's meters looked right throughout, because the fault was
// after them, so this records what the device itself is playing.
//
// Each channel gets its own tone, all at once, and one second of recording says
// where every tone went. The claims:
//   1. Every channel carries its own tone, at the level it was sent.
//   2. No channel carries any other.
//   3. A lone stereo output is heard on its own two channels only.
//   4. Outputs may sit on any channels: a swapped pair and a one-channel output,
//      which carries both sides of what is sent to it, for a bus and for the
//      headphones. (It used to carry the right side only.)
//   5. Opening a device through the API with "channels": 2 changes none of it.
//   6. An output on a channel the device lacks is silent and says so in the log.
//
// On Windows the recording is WASAPI loopback, by liveplay-loopback-levels,
// built with -DLIVEPLAY_BUILD_TESTS=ON. The device must be set to its full
// channel count in Windows' sound settings. Nothing else may be playing on it.
// VB-Audio's free Virtual Cable has a 16-channel device made for this.
//
// On Linux it plays to an eight-channel PulseAudio sink of its own (pulse.js).
// That is worth running separately: PulseAudio routes by speaker label rather
// than by channel number, so the same mistake sounds different there.
//
// Starts its own server, with its own data folder.
//
// usage: node multichannel-e2e.js <port> [device name] [serverExe]
const fs   = require('fs');
const os   = require('os');
const path = require('path');
const { spawn, execFile } = require('child_process');
const pulse = require('./pulse');

const PORT     = process.argv[2];
const RELEASE  = path.resolve(__dirname, '../../build/Release');
const PULSE    = process.platform === 'linux';
const DEVICE   = process.argv[3] || (PULSE ? 'LivePlay test 8ch' : 'CABLE In 16ch (VB-Audio Virtual Cable)');
const EXE      = path.resolve(process.argv[4] || path.join(RELEASE, 'liveplay-server.exe'));
const RECORDER = path.join(RELEASE, 'liveplay-loopback-levels.exe');
if (!PORT || PORT === '4480') { console.error('usage: node multichannel-e2e.js <port other than 4480> [device] [serverExe]'); process.exit(2); }
const BASE = `http://127.0.0.1:${PORT}`;

let failures = 0;
const ok = (name, pass, detail = '') => {
  console.log(`${pass ? 'PASS' : 'FAIL'}  ${name}   ${detail}`);
  if (!pass) failures++;
};
const sleep = ms => new Promise(r => setTimeout(r, ms));
async function rest(p, opts = {}) {
  const r = await fetch(BASE + p, { headers: { 'content-type': 'application/json' }, ...opts });
  const text = await r.text();
  let body; try { body = JSON.parse(text); } catch { body = text; }
  return { status: r.status, body };
}
const put  = (p, body)      => rest(p, { method: 'PUT',  body: JSON.stringify(body) });
const post = (p, body = {}) => rest(p, { method: 'POST', body: JSON.stringify(body) });

const LEVEL  = -20;   // dBFS peak of every tone
const SILENT = -80;   // anything a tone reads below this is not there
// Whole Hz, so each fits the one-second recording exactly, and 137 apart, so
// none is a harmonic of a neighbour.
const toneOf = channel => 400 + 137 * channel;

function writeTones(file, left, right, seconds = 10) {
  const rate = 48000, n = rate * seconds, amp = 10 ** (LEVEL / 20) * 32767;
  const data = Buffer.alloc(n * 4);
  for (let i = 0; i < n; i++) {
    data.writeInt16LE(Math.round(Math.sin(2 * Math.PI * left  * i / rate) * amp), i * 4);
    data.writeInt16LE(Math.round(Math.sin(2 * Math.PI * right * i / rate) * amp), i * 4 + 2);
  }
  const h = Buffer.alloc(44);
  h.write('RIFF', 0); h.writeUInt32LE(36 + data.length, 4); h.write('WAVE', 8);
  h.write('fmt ', 12); h.writeUInt32LE(16, 16); h.writeUInt16LE(1, 20); h.writeUInt16LE(2, 22);
  h.writeUInt32LE(rate, 24); h.writeUInt32LE(rate * 4, 28); h.writeUInt16LE(4, 32);
  h.writeUInt16LE(16, 34); h.write('data', 36); h.writeUInt32LE(data.length, 40);
  fs.writeFileSync(file, Buffer.concat([h, data]));
}

// levels[channel][tone], dBFS.
async function record(channels) {
  const tones = Array.from({ length: channels }, (_, c) => toneOf(c));
  const { channels: n, levels } = PULSE ? await pulse.record(DEVICE, tones) : JSON.parse(
    await new Promise((res, rej) => execFile(RECORDER, [DEVICE, tones.join(',')],
      (err, stdout, stderr) => (err ? rej(new Error(`recorder: ${stderr.trim() || err.message}`)) : res(stdout)))));
  if (n !== channels) throw new Error(`the device plays ${n} channels but the server lists ${channels}`);
  return levels;
}
// `expected[channel]` is the tone index that belongs there; anything else is a
// stray. Returns what is wrong, empty when nothing is.
function faults(levels, expected) {
  const missing = [], strays = [];
  levels.forEach((row, c) => row.forEach((db, t) => {
    if (expected[c] === t) { if (Math.abs(db - LEVEL) > 0.5) missing.push(`ch${c + 1} plays its tone at ${db} dB`); }
    else if (db > SILENT) strays.push(`tone ${t + 1} on ch${c + 1} at ${db} dB`);
  }));
  return { missing, strays };
}
const brief = list => (list.length ? `${list.slice(0, 6).join('; ')}${list.length > 6 ? `; and ${list.length - 6} more` : ''}` : '');

(async () => {
  if (PULSE && !pulse.available()) { console.log('SKIP  no PulseAudio daemon to talk to'); return; }
  if (!PULSE && !fs.existsSync(RECORDER)) {
    console.log(`SKIP  ${path.basename(RECORDER)} is not built (Windows, -DLIVEPLAY_BUILD_TESTS=ON)`);
    return;
  }
  const sink = PULSE && !process.argv[3] ? pulse.plug('liveplay_test_8ch', DEVICE, 8) : null;
  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'lp-multichannel-'));
  const dataDir = path.join(work, 'data');
  fs.mkdirSync(dataDir);
  const log = fs.openSync(path.join(work, 'server.log'), 'w');
  const server = spawn(EXE, ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', dataDir],
                       { stdio: ['ignore', log, log], windowsHide: true });
  try {
    let up = false;
    for (let i = 0; i < 300 && !up; i++) {      // a first launch can sit in a virus scan
      try { up = (await fetch(`${BASE}/api/health`)).ok; } catch { await sleep(100); }
    }
    if (!up) throw new Error(`${EXE} did not start`);
    const device = (await rest('/api/devices')).body.find(d => d.display_name === DEVICE);
    if (!device) { console.log(`SKIP  no playback device '${DEVICE}'`); return; }
    const channels = device.channel_count;
    if (channels < 4) {
      console.log(`SKIP  '${DEVICE}' is set to ${channels} channels; raise it in Windows' sound settings`);
      return;
    }
    const pairs = Math.floor(channels / 2);
    console.log(`      ${DEVICE}: ${channels} channels, ${pairs} stereo outputs`);

    const hw = (...list) => list.map(hwChannel => ({ device: DEVICE, hwChannel }));
    // The first pair is the Master bus on Main Out, which is how the report's
    // channel 1 was reached; the rest are ordinary buses.
    const outputs = Array.from({ length: pairs }, (_, p) => ({ name: p ? `Pair ${p + 1}` : 'Main Out', channels: hw(2 * p, 2 * p + 1) }));
    await put('/api/outputs', { version: 1, outputs });

    const bus = p => (p ? `bus${p}` : 'master');
    for (let p = 0; p < pairs; p++) writeTones(path.join(work, `pair${p}.wav`), toneOf(2 * p), toneOf(2 * p + 1));
    await put('/api/project/document', {
      name: 'multichannel-e2e', version: '2.6.0', busSchema: 2, folderPath: work,
      items: outputs.map((_, p) => ({
        uuid: `cue${p}`, type: 'audio', displayName: `Pair ${p + 1}`, volume: 1, busId: bus(p),
        mediaServerPath: path.join(work, `pair${p}.wav`), endBehavior: { action: 'loop' },
        duckingBehavior: { mode: 'no-ducking' }, playFade: 0, stopFade: 0, manualStopFade: 0,
      })),
      buses: [
        ...outputs.map((o, p) => ({ id: bus(p), name: o.name, width: 2, gainDb: 0, ...(p ? {} : { master: true }),
                                    output: { type: 'output', target: o.name } })),
        { id: 'preview', name: 'Preview', width: 2, gainDb: 0, preview: true, output: { type: 'output', target: 'Preview Out' } },
      ],
    });
    for (let i = 0; i < 100; i++) {
      if ((await rest('/api/project/progress')).body?.loading === false) break;
      await sleep(100);
    }
    const play = async (...cues) => { for (const p of cues) await post(`/api/project/items/cue${p}/play`); await sleep(500); };
    // Stop All fades. The next check starts from silence, or the last one's
    // tail reads as a stray.
    const panic = async () => {
      await post('/api/transport/panic');
      for (let i = 0; i < 8; i++) if ((await record(channels)).every(row => Math.max(...row) < SILENT)) return;
      throw new Error('the device never went quiet: is something else playing on it?');
    };
    const all = Array.from({ length: pairs }, (_, p) => p);
    const own = Array.from({ length: channels }, (_, c) => (c < 2 * pairs ? c : -1));

    // ---- 1, 2: everything at once -----------------------------------------
    await play(...all);
    let f = faults(await record(channels), own);
    ok('every channel carries its own tone at the level it was sent', !f.missing.length, brief(f.missing));
    ok('no channel carries any other', !f.strays.length, brief(f.strays));
    await panic();

    // ---- 3: the report, a sound on one output with the rest idle ----------
    for (const p of [0, pairs - 1]) {
      await play(p);
      f = faults(await record(channels), own.map(t => (t >> 1 === p ? t : -1)));
      ok(`a cue on channels ${2 * p + 1}-${2 * p + 2} alone is heard there and nowhere else`,
         !f.missing.length && !f.strays.length, brief([...f.missing, ...f.strays]));
      await panic();
    }

    // ---- 5: an API caller asking for stereo -------------------------------
    // Before the odd mappings, so the levels it is compared with are plain.
    const a = await post('/api/devices/open', { name: DEVICE });
    const b = await post('/api/devices/open', { name: DEVICE, channels: 2 });
    ok('the API opens one handle whatever width is asked for',
       a.status === 200 && !!a.body.device_id && a.body.device_id === b.body.device_id,
       `${a.body.device_id} / ${b.body.device_id}`);
    await play(...all);
    f = faults(await record(channels), own);
    ok('...and routing is unchanged by it', !f.missing.length && !f.strays.length, brief([...f.missing, ...f.strays]));
    await panic();

    // ---- 4: a swapped pair ------------------------------------------------
    await put('/api/outputs', { version: 1, outputs: outputs.map((o, p) => (p === 1 ? { ...o, channels: hw(3, 2) } : o)) });
    await sleep(500);
    await play(1);
    f = faults(await record(channels), own.map((_, c) => (c === 2 ? 3 : c === 3 ? 2 : -1)));
    ok('a pair mapped right-to-left plays right-to-left', !f.missing.length && !f.strays.length,
       brief([...f.missing, ...f.strays]));
    await panic();

    // ---- 4: a one-channel output ------------------------------------------
    await put('/api/outputs', { version: 1, outputs: outputs.map((o, p) => (p === 1 ? { ...o, channels: hw(channels - 1) } : o)) });
    await sleep(500);
    await play(1);
    const heardOn = levels => levels.map((row, c) => (Math.max(...row) > SILENT ? c + 1 : 0)).filter(Boolean).join(', ');
    // Cue 1 is tones 2 (left) and 3 (right). The fold puts each in 3 dB down.
    const folded = row => Math.abs(row[2] - (LEVEL - 3)) < 0.5 && Math.abs(row[3] - (LEVEL - 3)) < 0.5;
    const sides  = row => `left ${row[2]} dB, right ${row[3]} dB`;
    let levels = await record(channels);
    ok('a one-channel output is heard on that channel only', heardOn(levels) === String(channels), `heard on ${heardOn(levels) || 'none'}`);
    ok('...with both sides of the cue in it', folded(levels[channels - 1]), sides(levels[channels - 1]));

    // The headphones on one channel, listening to that bus.
    await put('/api/outputs', { version: 1, outputs: [
      ...outputs.map((o, p) => (p === 1 ? { ...o, channels: hw(channels - 1) } : o)),
      { name: 'Preview Out', channels: hw(channels - 2) } ] });
    await post(`/api/buses/${bus(1)}/pfl`, { pfl: true });
    await sleep(500);
    levels = await record(channels);
    ok('one-channel headphones get both sides too', folded(levels[channels - 2]), sides(levels[channels - 2]));
    await post('/api/buses/pfl/clear');
    await panic();

    // ---- 6: a channel the device does not have ----------------------------
    await put('/api/outputs', { version: 1, outputs: outputs.map((o, p) => (p === 1 ? { ...o, channels: hw(channels, channels + 1) } : o)) });
    await sleep(500);
    await play(0, 1);
    f = faults(await record(channels), own.map(t => (t >> 1 === 0 ? t : -1)));
    ok('an output past the last channel is silent, and the others carry on', !f.missing.length && !f.strays.length,
       brief([...f.missing, ...f.strays]));
    const said = fs.readFileSync(path.join(work, 'server.log'), 'utf8').split('\n').filter(l => l.includes('does not exist on device'));
    ok('...and the log says why', said.length >= 1, said[0]?.trim() || 'no warning logged');
  } finally {
    const gone = new Promise(r => server.once('exit', r));
    server.kill();
    await gone;
    if (sink) pulse.unplug(sink);
    fs.closeSync(log);
    fs.rmSync(work, { recursive: true, force: true });
  }
})().catch(e => { console.error('FAIL ', e.message); failures++; })
    .finally(() => { console.log(failures ? `${failures} failed` : 'done'); process.exitCode = failures ? 1 : 0; });
