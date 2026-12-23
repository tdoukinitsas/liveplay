// Virtual sound cards for the output suites on Linux: PulseAudio null sinks,
// which can be created with any channels, unplugged, plugged back in, and
// recorded. Needs `pactl` and `parec` (pulseaudio-utils) and a running daemon.
const { execFileSync, spawn } = require('child_process');

const pactl = (...args) => execFileSync('pactl', args, { encoding: 'utf8' });

function available() {
  if (process.platform !== 'linux') return false;
  try { pactl('info'); return true; } catch { return false; }
}

// ALSA's speaker order, which is how PulseAudio labels a real card.
const SPEAKERS = 'front-left,front-right,rear-left,rear-right,front-center,lfe,side-left,side-right'.split(',');

// Returns the module id; hand it to unplug().
function plug(name, description, channels) {
  return pactl('load-module', 'module-null-sink', `sink_name=${name}`, 'rate=48000', `channels=${channels}`,
               `channel_map=${SPEAKERS.slice(0, channels).join(',')}`,
               `sink_properties='device.description="${description}"'`).trim();
}
const unplug = module => pactl('unload-module', module);

const sinks = () => JSON.parse(pactl('-f', 'json', 'list', 'sinks')).map(s => ({
  name: s.name, description: s.description, channels: s.channel_map.split(',').length, map: s.channel_map,
}));

// One second of what the sink is playing. levels[channel][tone], dBFS peak.
//
// `windows` splits the second up and averages, for an output that follows
// another one's clock: its tones move by a fraction of a hertz while it settles,
// which one long measurement reads as a drop in level.
async function record(description, tones, windows = 1) {
  const sink = sinks().find(s => s.description === description);
  if (!sink) throw new Error(`no sink called '${description}'`);
  const rate = 48000, frame = 4 * sink.channels;
  const skip = rate / 4 * frame, want = skip + rate * frame;     // the start of a recording can be patchy
  const rec = spawn('parec', [`--device=${sink.name}.monitor`, '--format=float32le', `--rate=${rate}`,
                              `--channels=${sink.channels}`, `--channel-map=${sink.map}`, '--latency-msec=50'],
                    { stdio: ['ignore', 'pipe', 'inherit'] });
  const chunks = [];
  let have = 0;
  await new Promise((res, rej) => {
    const late = setTimeout(() => { rec.kill(); rej(new Error(`nothing to record from '${description}'`)); }, 8000);
    rec.stdout.on('data', d => { chunks.push(d); have += d.length; if (have >= want) { clearTimeout(late); rec.kill(); res(); } });
    rec.on('error', rej);
  });
  const raw = Buffer.concat(chunks).subarray(skip, want);
  const all = new Float32Array(raw.buffer.slice(raw.byteOffset, raw.byteOffset + raw.length));
  const levels = Array.from({ length: sink.channels }, (_, c) => tones.map((hz) => {
    const k = 2 * Math.cos(2 * Math.PI * hz / rate), frames = rate / windows;
    let mean = 0;
    for (let w = 0; w < windows; w++) {
      let a = 0, b = 0;
      for (let f = w * frames; f < (w + 1) * frames; f++) { const s = all[f * sink.channels + c] + k * a - b; b = a; a = s; }
      mean += Math.max(a * a + b * b - k * a * b, 0) / windows;
    }
    return Math.round(200 * Math.log10(Math.max(2 * Math.sqrt(mean) / frames, 1e-6))) / 10;
  }));
  return { channels: sink.channels, levels };
}

module.exports = { available, plug, unplug, sinks, record };
