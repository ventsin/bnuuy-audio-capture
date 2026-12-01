/**
 * Headless verification. Lists active audio sessions, taps the first one,
 * records ~4s to a float WAV, and prints header + peak diagnostics. Non-invasive:
 * the tapped app keeps playing to the speakers.
 *
 *   npm run example            (BNUUY_AUDIO_DEBUG=1 enables native stderr traces)
 *
 * Requires an app to be actively producing audio so a source appears.
 */
import { existsSync, readFileSync, statSync } from "node:fs";

import { AudioCapture } from "../src/index.js";
import { Recorder } from "./recorder.js";

const cap = new AudioCapture();
const recorder = new Recorder(2, 48000);

const stats = { frames: 0, peak: 0, channels: 0, sampleRate: 0 };
let recording = false;
let captured = false;

cap.on("data", (f) => {
  stats.frames++;
  stats.channels = f.channels;
  stats.sampleRate = f.sampleRate;
  let peak = 0;
  for (let i = 0; i < f.samples.length; i++) peak = Math.max(peak, Math.abs(f.samples[i]));
  stats.peak = Math.max(stats.peak, peak);
  if (recording) {
    recorder.append(f.sourceId, f.samples, f.channels, f.sampleRate);
    captured = true;
  }
});

cap.on("sources", (srcs) => {
  console.log(
    `[sources ${srcs.length}] ` +
      srcs.map((s) => `${s.name}#${s.pid}`).join(", "),
  );
});
cap.on("error", (e) => console.error("[error]", e.message));

if (!cap.start()) {
  console.error("start() failed");
  process.exit(1);
}
console.log("started — play audio in an app to populate sources…");

// After the first poll cycle (~1.5s), pick the first source, tap it, then record.
setTimeout(() => {
  const srcs = cap.listSources();
  if (srcs.length === 0) {
    console.log("no active audio sources appeared — nothing to tap.");
    finish();
    return;
  }
  const target = srcs[0];
  console.log(`tapping ${target.name} (pid ${target.pid})…`);
  cap.setSelected([target.id]);

  setTimeout(() => {
    console.log(
      `pre-record: ${stats.frames} Float32 frames, peak |sample| ${stats.peak.toFixed(4)} ` +
        `(${stats.channels}ch @ ${stats.sampleRate}Hz)`,
    );
    if (stats.frames === 0) {
      console.log("no frames yet — is the app actually playing sound right now?");
    }
    recorder.start();
    recording = true;
    console.log("recording 4s…");
    setTimeout(() => {
      recording = false;
      const out = "test-loopback.wav";
      recorder.stopAndWrite(out);
      cap.setSelected([]);
      validate(out);
      setTimeout(finish, 1000);
    }, 4000);
  }, 1500);
}, 2500);

function validate(path: string): void {
  if (!existsSync(path)) {
    console.log(`WAV NOT written: ${path}`);
    return;
  }
  const buf = readFileSync(path);
  const size = statSync(path).size;
  console.log(
    `WAV ${path}: ${size}B  RIFF=${buf.toString("ascii", 0, 4)} WAVE=${buf.toString("ascii", 8, 12)} ` +
      `fmtTag=${buf.readUInt16LE(20)} (3=IEEE_FLOAT) ch=${buf.readUInt16LE(22)} ` +
      `rate=${buf.readUInt32LE(24)} bits=${buf.readUInt16LE(34)}`,
  );
  const floats = new Float32Array(buf.buffer, buf.byteOffset + 44, Math.floor((size - 44) / 4));
  let peak = 0;
  for (let i = 0; i < floats.length; i++) peak = Math.max(peak, Math.abs(floats[i]));
  console.log(
    `  samples=${floats.length} peak=${peak.toFixed(4)} captured=${captured} ` +
      `(non-zero peak = real audio)`,
  );
}

function finish(): void {
  console.log(
    `done: total frames=${stats.frames} peak=${stats.peak.toFixed(4)} ` +
      `ch=${stats.channels} sr=${stats.sampleRate}`,
  );
  cap.stop();
  process.exit(0);
}

setTimeout(() => {
  console.log("hard timeout (25s) — finishing");
  finish();
}, 25000);
