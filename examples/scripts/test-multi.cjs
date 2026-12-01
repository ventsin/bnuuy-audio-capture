// Taps ALL detected sources at once (two players, run externally) to prove multi-source
// loopback activation + mixing, then writes a float WAV. node scripts/test-multi.cjs
const { AudioCapture } = require('../dist/index.js');
const { Recorder } = require('../dist/recorder.js');
const { readFileSync, statSync } = require('fs');

const cap = new AudioCapture();
const rec = new Recorder(2, 48000);
let frames = 0, peak = 0, ch = 0, sr = 0, recording = false;
cap.on('data', (f) => {
  frames++;
  ch = f.channels;
  sr = f.sampleRate;
  for (let i = 0; i < f.samples.length; i++) peak = Math.max(peak, Math.abs(f.samples[i]));
  if (recording) rec.append(f.sourceId, f.samples, f.channels, f.sampleRate);
});
cap.on('sources', (s) =>
  console.log(`[sources ${s.length}] ${s.map((x) => `${x.name}#${x.pid}`).join(', ')}`),
);
cap.on('error', (e) => console.error('[error]', e.message));

cap.start();
console.log('started (start the players externally before this)…');

setTimeout(() => {
  const srcs = cap.listSources();
  console.log(`tapping ALL ${srcs.length} source(s): ${srcs.map((s) => s.name + '#' + s.pid).join(', ')}`);
  cap.setSelected(srcs.map((s) => s.id));
  setTimeout(() => {
    console.log(`pre-record: ${frames} frames peak=${peak.toFixed(4)} ${ch}ch@${sr}Hz`);
    rec.start();
    recording = true;
    console.log('recording 4s…');
    setTimeout(() => {
      recording = false;
      rec.stopAndWrite('test-multi.wav');
      cap.setSelected([]);
      const b = readFileSync('test-multi.wav');
      const sz = statSync('test-multi.wav').size;
      const fl = new Float32Array(b.buffer, b.byteOffset + 44, Math.floor((sz - 44) / 4));
      let p = 0;
      for (let i = 0; i < fl.length; i++) p = Math.max(p, Math.abs(fl[i]));
      console.log(
        `WAV ${sz}B fmtTag=${b.readUInt16LE(20)} ch=${b.readUInt16LE(22)} rate=${b.readUInt32LE(24)} ` +
          `samples=${fl.length} peak=${p.toFixed(4)} (total frames ${frames})`,
      );
      setTimeout(() => { cap.stop(); process.exit(0); }, 1500);
    }, 4000);
  }, 1500);
}, 3000);

setTimeout(() => { console.log('timeout'); cap.stop(); process.exit(0); }, 25000);
