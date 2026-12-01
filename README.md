# @bnuuy/audio-capture

Selective **application-audio capture** — tap a specific app's audio
non-invasively ("share this window's sound", "all sound except the app you're
sharing to"). Native C++ **N-API** addon: **PipeWire** (Linux) and **WASAPI
process loopback** (Windows).

Built for [Bnuuy](https://github.com/ventsin/bnuuy-audio-capture)'s
screen-share audio, usable anywhere you need per-app PCM in Node or Electron.

## Install

```bash
npm install @bnuuy/audio-capture
```

Prebuilt binaries ship for `linux-x64` and `win32-x64`. The addon is
**N-API 8 (ABI-stable)**, so one binary per `(platform, arch)` works across
every Node ≥ 18 and Electron version — no toolchain needed at install time.

| Platform | Backend | Prebuilt |
|---|---|---|
| linux-x64 | PipeWire (tap stream per node) | ✅ committed |
| win32-x64 | WASAPI process loopback | ✅ committed |
| other | — | source build (see below) |

## API

```ts
import { AudioCapture } from "@bnuuy/audio-capture";

const cap = new AudioCapture();
cap.on("sources", (srcs) => console.log(srcs));   // app audio appears/leaves
cap.on("data", (f) => /* f.samples: Float32Array, interleaved */);  // f.channels, f.sampleRate
cap.on("error", (e) => console.error(e));
cap.start();
cap.setSelected([src.id]);   // tap source(s) by id (node-id on Linux, PID on Windows)
// …
cap.setSelected([]);         // un-tap
cap.stop();
```

- `AudioSource`: `{ id, name, pid, kind: "application" }`. `id` is a string —
  the PipeWire node global id on Linux, the Windows PID on Windows.
- `AudioFrame`: `{ sourceId, samples, channels, sampleRate }` — `samples` is
  interleaved Float32 PCM (L,R,L,R,…) at native rate (typically 48 kHz).
- Capture is **non-invasive**: tapped apps keep playing to the speakers.
- Set `BNUUY_AUDIO_DEBUG=1` in the environment for native stderr traces.

## Building from source

Needed only for platforms without a prebuilt, or when hacking on the addon:

**Linux (requires cmake, a C++17 compiler, `libpipewire-0.3-dev`, `libspa-0.2-dev`):**
```bash
npm install && npm run build      # native (cmake-js) + TypeScript
```

**Windows (requires cmake + Visual Studio C++ tools; WASAPI can't be cross-built from Linux):**
```powershell
npm install ; npm run build
```

## Prebuilds

`npm run make-prebuild` builds the addon and copies it to
`prebuilds/<platform>-<arch>/bnuuy_audio.node`; the runtime loader
(`src/loader.ts`) prefers the committed prebuilt and falls back to a cmake-js
source build at `build/Release/bnuuy_audio.node` when none is present.

Windows prebuilds are produced on a Windows box (or grabbed from CI artifacts)
and committed — the repo keeps one binary per platform in-tree.

## Examples

- `examples/headless.ts` — taps the first source, records ~4 s to a float WAV:
  `npm run example`
- `examples/tui.ts` — interactive blessed source picker: `npm run tui`

## Layout

- `native/` — `engine.h` (platform-neutral base), `pipewire_engine.*`,
  `wasapi_engine.*`, `addon.cpp` (N-API, `#ifdef _WIN32` selects the backend).
- `src/` — `index.ts` (typed `AudioCapture` wrapper), `loader.ts`
  (prebuilt/source-build resolver).
- `prebuilds/` — committed per-platform binaries.

## License

[MIT](LICENSE)
