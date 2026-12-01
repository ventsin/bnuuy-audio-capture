/**
 * @ventsin/audio-capture — selective application-audio capture (native addon wrapper).
 *
 * Taps specific applications' audio non-invasively (PipeWire on Linux, WASAPI
 * process loopback on Windows) and exposes it as interleaved Float32 PCM. The
 * native addon (loaded by ./loader) is N-API, so a single prebuilt per platform
 * serves every Node/Electron version.
 */
import { loadNative } from "./loader.js";

/** A capturable application audio source. */
export interface AudioSource {
  /** Platform source id as a string (PipeWire node global id, or the Windows PID). */
  id: string;
  /** Application name. */
  name: string;
  /** Owning process id, or 0 if unknown. */
  pid: number;
  kind: "application";
}

/** One chunk of interleaved Float32 PCM (L,R,L,R,…) from a tapped source. */
export interface AudioFrame {
  sourceId: string;
  samples: Float32Array;
  channels: number;
  sampleRate: number;
}

interface NativeEngine {
  start(
    onData: (sourceId: string, samples: Float32Array, channels: number, sampleRate: number) => void,
    onSources: (sources: AudioSource[]) => void,
    onError: (msg: string) => void,
  ): boolean;
  stop(): void;
  listSources(): AudioSource[];
  setSelected(ids: string[]): void;
}
interface NativeBinding {
  AudioEngine: new () => NativeEngine;
}

const native = loadNative() as NativeBinding;

export type CaptureEvent = "data" | "sources" | "error";

/**
 * One capture session. Call {@link start}, then {@link setSelected} to tap
 * specific sources (non-invasive — tapped apps keep playing to the speakers).
 */
export class AudioCapture {
  private readonly engine: NativeEngine;
  private readonly dataHandlers = new Set<(f: AudioFrame) => void>();
  private readonly sourceHandlers = new Set<(s: AudioSource[]) => void>();
  private readonly errorHandlers = new Set<(e: Error) => void>();
  private sources: AudioSource[] = [];
  private running = false;

  constructor() {
    this.engine = new native.AudioEngine();
  }

  /** Connect to the audio system and begin emitting "sources" as app audio appears/leaves. */
  start(): boolean {
    if (this.running) return true;
    const ok = this.engine.start(
      (sourceId, samples, channels, sampleRate) => {
        const frame: AudioFrame = { sourceId, samples, channels, sampleRate };
        for (const h of this.dataHandlers) {
          try {
            h(frame);
          } catch (e) {
            console.error("[audio] data handler threw:", e);
          }
        }
      },
      (sources) => {
        this.sources = sources;
        for (const h of this.sourceHandlers) {
          try {
            h(sources);
          } catch (e) {
            console.error("[audio] sources handler threw:", e);
          }
        }
      },
      (msg) => {
        const err = new Error(msg);
        for (const h of this.errorHandlers) {
          try {
            h(err);
          } catch {
            /* swallow */
          }
        }
      },
    );
    this.running = ok;
    return ok;
  }

  stop(): void {
    if (!this.running) return;
    this.engine.stop();
    this.running = false;
  }

  listSources(): AudioSource[] {
    // Prefer the live snapshot maintained from events.
    const live = this.sources;
    return live.length > 0 ? live : this.engine.listSources();
  }

  /** Tap exactly these sources. Pass [] to un-tap everything. */
  setSelected(ids: string[]): void {
    this.engine.setSelected(ids);
  }

  on(event: "data", cb: (f: AudioFrame) => void): () => void;
  on(event: "sources", cb: (s: AudioSource[]) => void): () => void;
  on(event: "error", cb: (e: Error) => void): () => void;
  on(event: CaptureEvent, cb: unknown): () => void {
    const set =
      event === "data"
        ? this.dataHandlers
        : event === "sources"
          ? this.sourceHandlers
          : this.errorHandlers;
    set.add(cb as never);
    return () => {
      set.delete(cb as never);
    };
  }
}
