#pragma once

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "engine.h"  // AudioSourceInfo, FloatFrame, AudioEngine base

namespace bnuuy_audio {

// Pure-C++ PipeWire engine. The N-API layer (addon.cpp) wires these callbacks to a
// ThreadSafeFunction so PCM crosses onto the JS thread safely. All PipeWire state runs
// on a dedicated pw_thread_loop; listSources()/setSelected() lock that loop.
class PipewireEngine : public AudioEngine {
 public:
  PipewireEngine();
  ~PipewireEngine();

  PipewireEngine(const PipewireEngine&) = delete;
  PipewireEngine& operator=(const PipewireEngine&) = delete;

  // Spins up the PipeWire thread loop, connects the core/registry, and begins emitting
  // sources-changed as application nodes appear/disappear. Returns false on failure.
  bool start(DataCb on_data, SourcesCb on_sources, ErrorCb on_error) override;

  // Tears everything down. Safe to call once; idempotent.
  void stop() override;

  // Snapshot of currently-tappable application sources (call from any thread).
  std::vector<AudioSourceInfo> listSources() override;

  // Reconcile the active per-source capture streams to match `node_ids`. Sources not in
  // the set are unlinked; new ones get a passive tap stream (non-invasive).
  void setSelected(const std::vector<uint32_t>& node_ids) override;

 private:
  struct Capture;  // per-source pw_stream + negotiated format
  struct NodeWatch;  // bound node proxy re-reading props via info events

  // PipeWire handles (all owned, cleaned up in stop()).
  struct pw_thread_loop* loop_ = nullptr;
  struct pw_context* ctx_ = nullptr;
  struct pw_core* core_ = nullptr;
  struct pw_registry* registry_ = nullptr;
  struct spa_hook registry_listener_{};
  struct spa_hook core_listener_{};
  int sync_seq_ = 0;

  std::vector<AudioSourceInfo> sources_;       // Stream/Output/Audio nodes
  std::vector<std::unique_ptr<Capture>> captures_;  // active taps, one per selected node
  // Bound proxies for every watched output stream, by node id — see
  // OnRegistryGlobal for why the registry snapshot alone is not enough.
  std::unordered_map<uint32_t, std::unique_ptr<NodeWatch>> nodeWatches_;

  DataCb data_cb_;
  SourcesCb sources_cb_;
  ErrorCb error_cb_;

  // Negotiated output format (we ask for interleaved F32 / 48k / stereo; PipeWire
  // converts each tapped source to match).
  uint32_t sample_rate_ = 48000;
  uint32_t channels_ = 2;

 public:
  // PipeWire event callbacks — public so the file-scope event tables (which live
  // outside the class) can reference them. They run on the pw thread.
  static void OnRegistryGlobal(void* data, uint32_t id, uint32_t perms, const char* type,
                               uint32_t version, const struct spa_dict* props);
  static void OnRegistryGlobalRemove(void* data, uint32_t id);
  static void OnNodeInfo(void* data, const struct pw_node_info* info);
  static void OnCoreDone(void* data, uint32_t id, int seq);
  static void OnCoreError(void* data, uint32_t id, int seq, int res, const char* msg);
  static void OnStreamProcess(void* data);
  static void OnStreamParamChanged(void* data, uint32_t id, const struct spa_pod* param);
  static void OnStreamStateChanged(void* data, enum pw_stream_state old, enum pw_stream_state state,
                                   const char* error);

 private:
  void EmitSourcesLocked();
  Capture* FindCaptureLocked(uint32_t node_id);
  void EnsureCaptureLocked(const AudioSourceInfo& src);
};

}  // namespace bnuuy_audio
