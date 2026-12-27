// An output that goes away and comes back, in the middle of a show.
//
// A USB interface that dropped out used to stay silent until the server was
// restarted, plugged back in or not. If it was the house it took every other
// output with it, because the house is what production is timed by.
//
//   1. The house goes: the other output carries on, and the cues keep moving.
//   2. It returns: it plays again on its own channels, with nothing re-picked.
//   3. The other one goes and returns: the house never notices.
//   4. Both go: the server stays up, and both are back when they return.
//   5. The server still shuts down promptly with an output missing.
//
// Linux only, on two PulseAudio sinks of its own (see pulse.js), since nothing
// else can be unplugged from a script. Starts its own server, with its own data
// folder.
//
// usage: node device-return-e2e.js <port> [serverExe]
const fs   = require('fs');
const os   = require('os');
const path = require('path');
const { spawn } = require('child_process');
const pulse = require('./pulse');

const PORT = process.argv[2];
const EXE  = path.resolve(process.argv[3] || path.join(__dirname, '../../build/liveplay-server'));
if (!PORT || PORT === '4480') { console.error('usage: node device-return-e2e.js <port other than 4480> [serverExe]'); process.exit(2); }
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

const LEVEL = -20, SILENT = -80;
const TONES = [440, 660, 880, 1100];   // house left, right; side left, right

function writeTones(file, left, right) {
  const rate = 48000, n = rate * 10, amp = 10 ** (LEVEL / 20) * 32767;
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

// Does `device` play tones `l` and `r` on its first two channels, and nothing
// anywhere else?
async function plays(device, l, r) {
  let levels;
  try { ({ levels } = await pulse.record(device, TONES, 10)); } catch (e) { return { ok: false, detail: e.message }; }
  const want = [l, r];
  const wrong = [];
  levels.forEach((row, c) => row.forEach((db, t) => {
    if (want[c] === t) { if (Math.abs(db - LEVEL) > 1) wrong.push(`ch${c + 1} plays its tone at ${db} dB`); }
    else if (db > (want[c] === undefined ? SILENT : -60)) wrong.push(`tone ${t + 1} on ch${c + 1} at ${db} dB`);
  }));
  return { ok: !wrong.length, detail: wrong.slice(0, 4).join('; ') };
}
async function eventually(device, l, r, ms) {
  const end = Date.now() + ms;
  let last;
  do { last = await plays(device, l, r); if (last.ok) return last; await sleep(300); } while (Date.now() < end);
  return last;
}
const playheads = async () => (await rest('/api/cues')).body.map(c => c.playhead_sec ?? c.playhead_seconds);

(async () => {
  if (!pulse.available()) { console.log('SKIP  no PulseAudio daemon to talk to'); return; }
  const HOUSE = 'LivePlay test house', SIDE = 'LivePlay test side';
  const plugHouse = () => pulse.plug('liveplay_test_house', HOUSE, 6);
  const plugSide  = () => pulse.plug('liveplay_test_side', SIDE, 2);
  let house = plugHouse(), side = plugSide();

  const work = fs.mkdtempSync(path.join(os.tmpdir(), 'lp-device-return-'));
  fs.mkdirSync(path.join(work, 'data'));
  const logFile = path.join(work, 'server.log');
  const log = fs.openSync(logFile, 'w');
  const server = spawn(EXE, ['--port', PORT, '--bind', '127.0.0.1', '--data-dir', path.join(work, 'data')],
                       { stdio: ['ignore', log, log] });
  const gone = new Promise(r => server.once('exit', r));
  try {
    let up = false;
    for (let i = 0; i < 100 && !up; i++) { try { up = (await fetch(`${BASE}/api/health`)).ok; } catch { await sleep(100); } }
    if (!up) throw new Error(`${EXE} did not start`);

    const pair = device => [0, 1].map(hwChannel => ({ device, hwChannel }));
    await put('/api/outputs', { version: 1, outputs: [{ name: 'Main Out', channels: pair(HOUSE) }, { name: 'Side', channels: pair(SIDE) }] });
    writeTones(path.join(work, 'house.wav'), TONES[0], TONES[1]);
    writeTones(path.join(work, 'side.wav'),  TONES[2], TONES[3]);
    const cue = (uuid, busId) => ({
      uuid, type: 'audio', displayName: uuid, volume: 1, busId, mediaServerPath: path.join(work, `${uuid}.wav`),
      endBehavior: { action: 'loop' }, duckingBehavior: { mode: 'no-ducking' }, playFade: 0, stopFade: 0, manualStopFade: 0,
    });
    await put('/api/project/document', {
      name: 'device-return-e2e', version: '2.6.1', busSchema: 2, folderPath: work,
      items: [cue('house', 'master'), cue('side', 'side')],
      buses: [
        { id: 'master', name: 'Master', width: 2, gainDb: 0, master: true, output: { type: 'output', target: 'Main Out' } },
        { id: 'side', name: 'Side', width: 2, gainDb: 0, output: { type: 'output', target: 'Side' } },
        { id: 'preview', name: 'Preview', width: 2, gainDb: 0, preview: true, output: { type: 'output', target: 'Preview Out' } },
      ],
    });
    for (let i = 0; i < 100 && (await rest('/api/project/progress')).body?.loading !== false; i++) await sleep(100);
    await post('/api/project/items/house/play');
    await post('/api/project/items/side/play');
    await sleep(500);

    let h = await eventually(HOUSE, 0, 1, 3000), s = await eventually(SIDE, 2, 3, 3000);
    ok('both outputs play, each on its own channels', h.ok && s.ok, `${h.detail} ${s.detail}`);

    // ---- 1 ---------------------------------------------------------------
    pulse.unplug(house);
    s = await eventually(SIDE, 2, 3, 6000);
    ok('the house goes: the other output carries on', s.ok, s.detail);
    const before = await playheads(); await sleep(700); const after = await playheads();
    ok('...and the cues keep moving', before.length === 2 && before.every((p, i) => p !== after[i]), `${before} -> ${after}`);

    // ---- 2 ---------------------------------------------------------------
    await sleep(3000);
    house = plugHouse();
    h = await eventually(HOUSE, 0, 1, 8000);
    ok('it returns: it plays again, on its own channels', h.ok, h.detail);
    s = await eventually(SIDE, 2, 3, 3000);
    ok('...and the other one still does', s.ok, s.detail);

    // ---- 3 ---------------------------------------------------------------
    pulse.unplug(side);
    await sleep(3000);
    h = await plays(HOUSE, 0, 1);
    ok('the other one goes: the house never notices', h.ok, h.detail);
    side = plugSide();
    s = await eventually(SIDE, 2, 3, 8000);
    ok('it returns: it plays again', s.ok, s.detail);

    // ---- 4 ---------------------------------------------------------------
    pulse.unplug(house); pulse.unplug(side);
    await sleep(4000);
    ok('both go: the server stays up', (await rest('/api/health')).status === 200);
    house = plugHouse(); side = plugSide();
    h = await eventually(HOUSE, 0, 1, 8000); s = await eventually(SIDE, 2, 3, 8000);
    ok('...and both are back when they return', h.ok && s.ok, `${h.detail} ${s.detail}`);

    // ---- 5 ---------------------------------------------------------------
    pulse.unplug(house); house = null;
    await sleep(3000);
    const t0 = Date.now();
    server.kill('SIGTERM');
    const code = await Promise.race([gone, sleep(10000).then(() => 'still running')]);
    ok('it shuts down with an output missing', code === 0, `exit ${code} after ${Date.now() - t0} ms`);
  } catch (e) {
    console.log(fs.readFileSync(logFile, 'utf8').split('\n').slice(-25).join('\n'));
    throw e;
  } finally {
    if (server.exitCode === null) { server.kill('SIGKILL'); await gone; }
    for (const m of [house, side]) if (m) { try { pulse.unplug(m); } catch { /* already gone */ } }
    fs.closeSync(log);
    if (failures) console.log(fs.readFileSync(logFile, 'utf8').split('\n').filter(l => /device|clock/i.test(l)).slice(-25).join('\n'));
    fs.rmSync(work, { recursive: true, force: true });
  }
})().catch(e => { console.error('FAIL ', e.message); failures++; })
    .finally(() => { console.log(failures ? `${failures} failed` : 'done'); process.exitCode = failures ? 1 : 0; });
