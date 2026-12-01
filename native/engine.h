#pragma once

// Platform-neutral audio-engine interface shared by the PipeWire (Linux) and
// WASAPI (Windows) backends. The native N-API layer (addon.cpp) holds a
// unique_ptr<AudioEngine> and dispatches to whichever backend the platform
// selects. The three std::function callbacks are invoked from the backend's
// own worker threads and marshalled onto the JS thread by ThreadSafeFunctions.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace bnuuy_audio {

// A capturable application playback stream.
//   id     — platform source id (PipeWire node global id, or the Windows PID)
//   serial — PipeWire PW_KEY_OBJECT_SERIAL (0 on Windows; unused there)
struct AudioSourceInfo {
  uint32_t id = 0;
  uint64_t serial = 0;
  std::string name;
  uint32_t pid = 0;
};

// One chunk of interleaved Float32 PCM produced by a tapped source.
struct FloatFrame {
  std::string sourceId;        // platform id (string) this chunk came from
  std::vector<float> samples;  // interleaved Float32 (L,R,L,R,...)
  uint32_t channels = 0;
  uint32_t sampleRate = 0;
};

class AudioEngine {
 public:
  using DataCb = std::function<void(const FloatFrame&)>;
  using SourcesCb = std::function<void(const std::vector<AudioSourceInfo>&)>;
  using ErrorCb = std::function<void(const std::string&)>;

  // Spin up the backend; begin emitting sources-changed as app audio appears.
  // Returns false on a hard failure to start. Idempotent: a second call is a no-op.
  virtual bool start(DataCb on_data, SourcesCb on_sources, ErrorCb on_error) = 0;

  // Tear everything down. Safe to call once; idempotent. Joins all worker threads
  // before returning, so callbacks are guaranteed not to fire after stop() returns.
  virtual void stop() = 0;

  // Snapshot of currently-tappable application sources (safe to call from any thread).
  virtual std::vector<AudioSourceInfo> listSources() = 0;

  // Reconcile active per-source captures to match `ids`. Sources not in the set are
  // torn down; new ones are activated. `ids` are PIDs on Windows, node ids on Linux.
  virtual void setSelected(const std::vector<uint32_t>& ids) = 0;

  virtual ~AudioEngine() = default;
};

}  // namespace bnuuy_audio
