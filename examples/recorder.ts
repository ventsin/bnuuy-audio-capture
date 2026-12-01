import { writeFileSync } from "node:fs";

/**
 * Mixes per-source Float32 chunks into one interleaved stream and writes a
 * 32-bit float WAV (WAVE_FORMAT_IEEE_FLOAT, 0x0003). Sources are summed
 * sample-by-sample; shorter sources are zero-padded so the mix never clips
 * alignment. Good enough for a POC (no limiter).
 */
export class Recorder {
  private channels: number;
  private sampleRate: number;
  private readonly buffers = new Map<string, Float32Array[]>();
  private recording = false;

  constructor(channels = 2, sampleRate = 48000) {
    this.channels = channels;
    this.sampleRate = sampleRate;
  }

  start(): void {
    this.buffers.clear();
    this.recording = true;
  }

  /** Append a chunk from one tapped source. The first chunk fixes the WAV's channel
   *  count and sample rate (overriding the constructor defaults) so a non-48 kHz
   *  device still produces a correctly pitched file. */
  append(sourceId: string, samples: Float32Array, channels: number, sampleRate: number): void {
    if (!this.recording || samples.length === 0) return;
    if (channels > 0) this.channels = channels;
    if (sampleRate > 0) this.sampleRate = sampleRate;
    let list = this.buffers.get(sourceId);
    if (!list) {
      list = [];
      this.buffers.set(sourceId, list);
    }
    // Copy — the native buffer is reused next frame.
    list.push(Float32Array.from(samples));
  }

  stopAndWrite(path: string): void {
    this.recording = false;

    // Concatenate each source's chunks, then find the longest total sample count.
    const perSource: Float32Array[] = [];
    let maxLen = 0;
    for (const chunks of this.buffers.values()) {
      const total = chunks.reduce((n, c) => n + c.length, 0);
      if (total > maxLen) maxLen = total;
      const merged = new Float32Array(total);
      let off = 0;
      for (const c of chunks) {
        merged.set(c, off);
        off += c.length;
      }
      perSource.push(merged);
    }

    // Sum across sources into one interleaved buffer.
    const mix = new Float32Array(maxLen);
    for (const src of perSource) {
      for (let i = 0; i < src.length; i++) mix[i] += src[i];
    }

    writeFileSync(path, this.wavFloat(mix));
    this.buffers.clear();
  }

  /** Build a 44-byte-header float WAV from interleaved Float32 samples. */
  private wavFloat(samples: Float32Array): Buffer {
    const dataSize = samples.length * 4;
    const buffer = Buffer.alloc(44 + dataSize);
    buffer.write("RIFF", 0, "ascii");
    buffer.writeUInt32LE(36 + dataSize, 4);
    buffer.write("WAVE", 8, "ascii");
    buffer.write("fmt ", 12, "ascii");
    buffer.writeUInt32LE(16, 16); // PCM fmt chunk size
    buffer.writeUInt16LE(3, 20); // WAVE_FORMAT_IEEE_FLOAT
    buffer.writeUInt16LE(this.channels, 22);
    buffer.writeUInt32LE(this.sampleRate, 24);
    buffer.writeUInt32LE(this.sampleRate * this.channels * 4, 28); // byte rate
    buffer.writeUInt16LE(this.channels * 4, 32); // block align
    buffer.writeUInt16LE(32, 34); // bits per sample
    buffer.write("data", 36, "ascii");
    buffer.writeUInt32LE(dataSize, 40);
    new Float32Array(buffer.buffer, buffer.byteOffset + 44, samples.length).set(samples);
    return buffer;
  }
}
