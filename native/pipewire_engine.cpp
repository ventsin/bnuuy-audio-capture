#include "pipewire_engine.h"

#include <spa/utils/string.h>
#include <spa/utils/defs.h>
#include <spa/pod/builder.h>
#include <spa/param/audio/format.h>
#include <spa/param/audio/raw.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <set>

namespace bnuuy_audio {

// Diagnostic logging — off by default (it writes to stderr, which would corrupt the
// blessed TUI). Enable with: BNUUY_AUDIO_DEBUG=1 npm start
namespace {
inline bool debug_enabled() {
  static const bool v = std::getenv("BNUUY_AUDIO_DEBUG") != nullptr;
  return v;
}
}  // namespace
#define RLOG(...)                       \
  do {                                  \
    if (debug_enabled()) fprintf(stderr, __VA_ARGS__); \
  } while (0)

// --- per-source capture state -------------------------------------------------
struct PipewireEngine::Capture {
  uint32_t nodeId = 0;  // the tapped app node's global id
  struct pw_stream* stream = nullptr;
  struct spa_hook listener{};
  uint32_t channels = 2;
  PipewireEngine* self = nullptr;
};

// --- bound-node identity watcher ----------------------------------------------
// The registry `global` event delivers a node's props as they were at
// REGISTRATION — but pipewire-pulse clients attach their identifying
// proplist (application.process.id/binary, …) moments AFTER registering the
// node. A snapshot taken at registry time therefore reports pid=0 for most
// PulseAudio-originated streams, which made the "all but Bnuuy" capture
// unable to recognize the host app's own playback (it saw an unmatchable,
// identity-less source and tapped it, echoing the room back). Binding the
// node and reading `info` events gets the settled props: the event fires
// immediately on bind with the node's current state and again on updates.
struct PipewireEngine::NodeWatch {
  uint32_t nodeId = 0;
  PipewireEngine* self = nullptr;
  struct pw_proxy* proxy = nullptr;
  struct spa_hook listener{};
};

// --- PipeWire event tables (file-static) -------------------------------------
static const struct pw_registry_events kRegistryEvents = {
    PW_VERSION_REGISTRY_EVENTS,
    .global = PipewireEngine::OnRegistryGlobal,
    .global_remove = PipewireEngine::OnRegistryGlobalRemove,
};

static const struct pw_node_events kNodeEvents = {
    PW_VERSION_NODE_EVENTS,
    .info = PipewireEngine::OnNodeInfo,
};

static const struct pw_core_events kCoreEvents = {
    PW_VERSION_CORE_EVENTS,
    .done = PipewireEngine::OnCoreDone,
    .error = PipewireEngine::OnCoreError,
};

static const struct pw_stream_events kStreamEvents = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = PipewireEngine::OnStreamStateChanged,
    .param_changed = PipewireEngine::OnStreamParamChanged,
    .process = PipewireEngine::OnStreamProcess,
};

// --- lifecycle ---------------------------------------------------------------
PipewireEngine::PipewireEngine() = default;

PipewireEngine::~PipewireEngine() { stop(); }

bool PipewireEngine::start(DataCb on_data, SourcesCb on_sources, ErrorCb on_error) {
  data_cb_ = std::move(on_data);
  sources_cb_ = std::move(on_sources);
  error_cb_ = std::move(on_error);

  pw_init(nullptr, nullptr);

  loop_ = pw_thread_loop_new("bnuuy-audio", nullptr);
  if (!loop_) return false;
  ctx_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
  if (!ctx_) return false;

  pw_thread_loop_lock(loop_);
  if (pw_thread_loop_start(loop_) < 0) {
    pw_thread_loop_unlock(loop_);
    return false;
  }

  core_ = pw_context_connect(ctx_, nullptr, 0);
  if (!core_) {
    pw_thread_loop_unlock(loop_);
    return false;
  }
  pw_core_add_listener(core_, &core_listener_, &kCoreEvents, this);

  registry_ = pw_core_get_registry(core_, PW_VERSION_REGISTRY, 0);
  if (!registry_) {
    pw_thread_loop_unlock(loop_);
    return false;
  }
  pw_registry_add_listener(registry_, &registry_listener_, &kRegistryEvents, this);

  // Round-trip so the registry flushes the initial node enumeration promptly.
  sync_seq_ = pw_core_sync(core_, PW_ID_CORE, sync_seq_);
  pw_thread_loop_unlock(loop_);
  return true;
}

void PipewireEngine::stop() {
  if (!loop_) return;

  pw_thread_loop_lock(loop_);
  for (auto& c : captures_) {
    spa_hook_remove(&c->listener);
    if (pw_stream_get_state(c->stream, nullptr) != PW_STREAM_STATE_UNCONNECTED) {
      pw_stream_disconnect(c->stream);
    }
    pw_stream_destroy(c->stream);
  }
  captures_.clear();
  for (auto& [id, watch] : nodeWatches_) {
    spa_hook_remove(&watch->listener);
    pw_proxy_destroy(watch->proxy);
  }
  nodeWatches_.clear();
  if (registry_) {
    spa_hook_remove(&registry_listener_);
    pw_proxy_destroy(reinterpret_cast<struct pw_proxy*>(registry_));
    registry_ = nullptr;
  }
  pw_thread_loop_unlock(loop_);

  pw_thread_loop_stop(loop_);

  if (core_) {
    spa_hook_remove(&core_listener_);
    pw_core_disconnect(core_);
    core_ = nullptr;
  }
  if (ctx_) {
    pw_context_destroy(ctx_);
    ctx_ = nullptr;
  }
  pw_thread_loop_destroy(loop_);
  loop_ = nullptr;

  pw_deinit();
}

// --- queries / control (JS thread → lock) -----------------------------------
std::vector<AudioSourceInfo> PipewireEngine::listSources() {
  std::vector<AudioSourceInfo> out;
  if (!loop_) return out;
  pw_thread_loop_lock(loop_);
  out = sources_;
  pw_thread_loop_unlock(loop_);
  return out;
}

PipewireEngine::Capture* PipewireEngine::FindCaptureLocked(uint32_t node_id) {
  for (auto& c : captures_) {
    if (c->nodeId == node_id) return c.get();
  }
  return nullptr;
}

void PipewireEngine::setSelected(const std::vector<uint32_t>& node_ids) {
  if (!loop_) return;
  pw_thread_loop_lock(loop_);
  const std::set<uint32_t> want(node_ids.begin(), node_ids.end());

  // Tear down taps no longer wanted (or whose source vanished).
  for (auto it = captures_.begin(); it != captures_.end();) {
    const uint32_t id = (*it)->nodeId;
    const bool stillExists =
        std::any_of(sources_.begin(), sources_.end(), [id](const AudioSourceInfo& s) { return s.id == id; });
    if (!want.count(id) || !stillExists) {
      spa_hook_remove(&(*it)->listener);
      if (pw_stream_get_state((*it)->stream, nullptr) != PW_STREAM_STATE_UNCONNECTED) {
        pw_stream_disconnect((*it)->stream);
      }
      pw_stream_destroy((*it)->stream);
      it = captures_.erase(it);
    } else {
      ++it;
    }
  }

  // Create taps for newly selected sources.
  for (const uint32_t id : want) {
    if (FindCaptureLocked(id)) continue;
    const auto srcIt = std::find_if(sources_.begin(), sources_.end(),
                                    [id](const AudioSourceInfo& s) { return s.id == id; });
    if (srcIt != sources_.end()) EnsureCaptureLocked(*srcIt);
  }
  pw_thread_loop_unlock(loop_);
}

void PipewireEngine::EnsureCaptureLocked(const AudioSourceInfo& src) {
  RLOG("[bnuuy-audio] tapping node id=%u serial=%llu name=%s\n", src.id,
       static_cast<unsigned long long>(src.serial), src.name.c_str());

  struct pw_properties* props = pw_properties_new(
      PW_KEY_MEDIA_NAME, "Bnuuy Audio Tap", PW_KEY_MEDIA_TYPE, "Audio",
      PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Production",
      PW_KEY_NODE_NAME, "bnuuy-audio-tap",
      PW_KEY_NODE_PASSIVE, "true",   // non-invasive: don't keep the graph alive
      PW_KEY_NODE_WANT_DRIVER, "true",  // ensure the graph runs so we actually get buffers
      nullptr);
  if (!props) return;

  struct pw_stream* stream = pw_stream_new(core_, "Bnuuy Audio Tap", props);
  if (!stream) return;

  auto cap = std::make_unique<Capture>();
  cap->nodeId = src.id;
  cap->stream = stream;
  cap->channels = channels_;
  cap->self = this;
  pw_stream_add_listener(stream, &cap->listener, &kStreamEvents, cap.get());

  // Point the tap at the app node (by object serial) and let WirePlumber link it.
  struct pw_properties* upd = pw_properties_new(nullptr, nullptr);
  pw_properties_setf(upd, PW_KEY_TARGET_OBJECT, "%llu", static_cast<unsigned long long>(src.serial));
  pw_stream_update_properties(stream, &upd->dict);
  pw_properties_free(upd);

  // Request planar Float32 / 48k / stereo; PipeWire converts each tapped source to match.
  uint8_t buffer[1024];
  struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
  struct spa_audio_info_raw info = {};
  info.format = SPA_AUDIO_FORMAT_F32P;
  info.rate = sample_rate_;
  info.channels = static_cast<uint32_t>(channels_);
  info.position[0] = SPA_AUDIO_CHANNEL_FL;
  info.position[1] = SPA_AUDIO_CHANNEL_FR;
  const struct spa_pod* params[1] = {spa_format_audio_raw_build(&b, SPA_PARAM_EnumFormat, &info)};

  pw_stream_connect(stream, PW_DIRECTION_INPUT, src.id,
                    static_cast<enum pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                                     PW_STREAM_FLAG_MAP_BUFFERS |
                                                     PW_STREAM_FLAG_DONT_RECONNECT),
                    params, 1);

  captures_.push_back(std::move(cap));
}

// --- PipeWire callbacks (pw thread; loop lock held) -------------------------
void PipewireEngine::EmitSourcesLocked() {
  if (sources_cb_) sources_cb_(sources_);
}

void PipewireEngine::OnRegistryGlobal(void* data, uint32_t id, uint32_t /*perms*/,
                                      const char* type, uint32_t /*version*/,
                                      const struct spa_dict* props) {
  auto* self = static_cast<PipewireEngine*>(data);
  if (!props || !spa_streq(type, PW_TYPE_INTERFACE_Node)) return;

  const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
  if (!media_class || !spa_streq(media_class, "Stream/Output/Audio")) return;

  // Don't trust the registration-time props (see NodeWatch above): bind the
  // node and let the info event deliver the settled identity, which is when
  // the source becomes listable. Re-binds are skipped if one is already live.
  if (self->nodeWatches_.count(id)) return;
  struct pw_proxy* proxy = static_cast<struct pw_proxy*>(
      pw_registry_bind(self->registry_, id, PW_TYPE_INTERFACE_Node, PW_VERSION_NODE, 0));
  if (!proxy) return;

  auto watch = std::make_unique<NodeWatch>();
  watch->nodeId = id;
  watch->self = self;
  watch->proxy = proxy;
  pw_proxy_add_object_listener(proxy, &watch->listener, &kNodeEvents, watch.get());
  self->nodeWatches_[id] = std::move(watch);
}

void PipewireEngine::OnNodeInfo(void* data, const struct pw_node_info* info) {
  auto* watch = static_cast<NodeWatch*>(data);
  auto* self = watch->self;
  const struct spa_dict* props = info->props;
  if (!props) return;

  // The class can differ from the registry-time view (e.g. a node switching
  // roles); only ever list audio output streams.
  const char* media_class = spa_dict_lookup(props, PW_KEY_MEDIA_CLASS);
  if (!media_class || !spa_streq(media_class, "Stream/Output/Audio")) return;

  AudioSourceInfo s;
  s.id = watch->nodeId;
  if (const char* ser = spa_dict_lookup(props, PW_KEY_OBJECT_SERIAL)) {
    s.serial = strtoull(ser, nullptr, 10);
  }
  const char* name = spa_dict_lookup(props, PW_KEY_APP_NAME);
  if (!name || !*name) name = spa_dict_lookup(props, PW_KEY_NODE_NAME);
  s.name = (name && *name) ? name : "unknown";
  if (const char* pid = spa_dict_lookup(props, PW_KEY_APP_PROCESS_ID)) {
    s.pid = static_cast<uint32_t>(strtoul(pid, nullptr, 10));
  }

  // Upsert; emit only when the identity actually changed so param updates
  // (latency, format, …) don't spam sources events.
  for (auto& existing : self->sources_) {
    if (existing.id == s.id) {
      if (existing.name == s.name && existing.pid == s.pid && existing.serial == s.serial) {
        return;
      }
      existing = s;
      self->EmitSourcesLocked();
      return;
    }
  }
  self->sources_.push_back(s);
  self->EmitSourcesLocked();
}

void PipewireEngine::OnRegistryGlobalRemove(void* data, uint32_t id) {
  auto* self = static_cast<PipewireEngine*>(data);

  if (auto watch = self->nodeWatches_.find(id); watch != self->nodeWatches_.end()) {
    spa_hook_remove(&watch->second->listener);
    pw_proxy_destroy(watch->second->proxy);
    self->nodeWatches_.erase(watch);
  }

  auto it = std::remove_if(self->sources_.begin(), self->sources_.end(),
                           [id](const AudioSourceInfo& s) { return s.id == id; });
  if (it != self->sources_.end()) {
    self->sources_.erase(it, self->sources_.end());
    self->EmitSourcesLocked();
  }
  // If a tapped source disappears, the next setSelected() reconciles; the stream will
  // also error out on its own. Nothing else to do here.
}

void PipewireEngine::OnCoreDone(void* /*data*/, uint32_t /*id*/, int /*seq*/) {
  // No-op: we don't currently block on sync round-trips.
}

void PipewireEngine::OnCoreError(void* data, uint32_t /*id*/, int /*seq*/, int res,
                                 const char* msg) {
  auto* self = static_cast<PipewireEngine*>(data);
  if (self->error_cb_) {
    self->error_cb_("PipeWire core error " + std::to_string(res) + ": " + (msg ? msg : ""));
  }
}

void PipewireEngine::OnStreamParamChanged(void* data, uint32_t id, const struct spa_pod* param) {
  auto* cap = static_cast<Capture*>(data);
  if (!param || id != SPA_PARAM_Format) return;
  struct spa_audio_info_raw info = {};
  if (spa_format_audio_raw_parse(param, &info) >= 0 && info.channels > 0) {
    cap->channels = info.channels;
    RLOG("[bnuuy-audio] node %u negotiated %u ch @ %u Hz\n", cap->nodeId, info.channels, info.rate);
  }
}

void PipewireEngine::OnStreamStateChanged(void* data, enum pw_stream_state /*old*/,
                                          enum pw_stream_state state, const char* error) {
  auto* cap = static_cast<Capture*>(data);
  RLOG("[bnuuy-audio] node %u stream state: %s (error: %s)\n", cap->nodeId,
       pw_stream_state_as_string(state), error ? error : "none");
}

void PipewireEngine::OnStreamProcess(void* data) {
  auto* cap = static_cast<Capture*>(data);
  auto* self = cap->self;

  struct pw_buffer* b = pw_stream_dequeue_buffer(cap->stream);
  if (!b) return;
  struct spa_buffer* buf = b->buffer;

  const uint32_t n_datas = buf->n_datas;
  if (n_datas == 0 || buf->datas[0].chunk->stride == 0 ||
      buf->datas[0].type != SPA_DATA_MemPtr) {
    pw_stream_queue_buffer(cap->stream, b);
    return;
  }

  const uint32_t stride = buf->datas[0].chunk->stride;   // bytes per sample (planar) or frame (interleaved)
  const uint32_t size = buf->datas[0].chunk->size;       // bytes in datas[0]
  const uint32_t channels = n_datas > 1 ? n_datas : cap->channels;
  const float* planes[SPA_AUDIO_MAX_CHANNELS];
  for (uint32_t i = 0; i < n_datas && i < SPA_AUDIO_MAX_CHANNELS; i++) {
    planes[i] = static_cast<const float*>(buf->datas[i].data);
  }

  FloatFrame frame;
  frame.sourceId = std::to_string(cap->nodeId);
  frame.channels = channels;
  frame.sampleRate = self->sample_rate_;

  if (n_datas > 1) {
    // Planar: deinterleave planes into interleaved Float32.
    const uint32_t frames = size / stride;
    frame.samples.resize(static_cast<size_t>(frames) * channels);
    for (uint32_t c = 0; c < channels && c < n_datas; c++) {
      for (uint32_t f = 0; f < frames; f++) {
        frame.samples[static_cast<size_t>(f) * channels + c] = planes[c][f];
      }
    }
  } else {
    // Interleaved: copy verbatim.
    const uint32_t nfloats = size / sizeof(float);
    frame.samples.assign(planes[0], planes[0] + nfloats);
  }

  if (self->data_cb_) self->data_cb_(frame);
  pw_stream_queue_buffer(cap->stream, b);
}

}  // namespace bnuuy_audio
