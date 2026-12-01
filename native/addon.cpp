#include <napi.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#include "wasapi_engine.h"
using PlatformEngine = bnuuy_audio::WasapiEngine;
#else
#include "pipewire_engine.h"
using PlatformEngine = bnuuy_audio::PipewireEngine;
#endif

namespace {

// --- TSFN payloads (heap-allocated, freed in the JS callback) ----------------
struct DataPayload {
  std::string sourceId;
  std::vector<float> samples;
  uint32_t channels;
  uint32_t sampleRate;
};
struct SourcesPayload {
  std::vector<bnuuy_audio::AudioSourceInfo> sources;
};
struct ErrorPayload {
  std::string message;
};

// --- JS-call dispatchers (run on the JS thread) ------------------------------
void CallJsData(Napi::Env env, Napi::Function cb, std::nullptr_t* /*context*/, DataPayload* p) {
  if (!env || !cb || !p) {
    delete p;
    return;
  }
  auto buf = Napi::Float32Array::New(env, p->samples.size());
  if (!p->samples.empty()) {
    std::memcpy(buf.Data(), p->samples.data(), p->samples.size() * sizeof(float));
  }
  cb.Call({Napi::String::New(env, p->sourceId), buf,
           Napi::Number::New(env, p->channels), Napi::Number::New(env, p->sampleRate)});
  delete p;
}

void CallJsSources(Napi::Env env, Napi::Function cb, std::nullptr_t* /*context*/,
                   SourcesPayload* p) {
  if (!env || !cb || !p) {
    delete p;
    return;
  }
  auto arr = Napi::Array::New(env, p->sources.size());
  for (size_t i = 0; i < p->sources.size(); i++) {
    auto o = Napi::Object::New(env);
    o.Set("id", std::to_string(p->sources[i].id));
    o.Set("name", p->sources[i].name);
    o.Set("pid", static_cast<double>(p->sources[i].pid));
    o.Set("kind", "application");
    arr.Set(i, o);
  }
  cb.Call({arr});
  delete p;
}

void CallJsError(Napi::Env env, Napi::Function cb, std::nullptr_t* /*context*/, ErrorPayload* p) {
  if (!env || !cb || !p) {
    delete p;
    return;
  }
  cb.Call({Napi::String::New(env, p->message)});
  delete p;
}

}  // namespace

// --- JS-facing AudioEngine (wraps the PipeWire engine) ----------------------
class AudioEngineWrap : public Napi::ObjectWrap<AudioEngineWrap> {
 public:
  static Napi::Object Init(Napi::Env env, Napi::Object exports) {
    Napi::Function func = DefineClass(
        env, "AudioEngine",
        {InstanceMethod("start", &AudioEngineWrap::Start),
         InstanceMethod("stop", &AudioEngineWrap::Stop),
         InstanceMethod("listSources", &AudioEngineWrap::ListSources),
         InstanceMethod("setSelected", &AudioEngineWrap::SetSelected)});
    exports.Set("AudioEngine", func);
    return exports;
  }

  explicit AudioEngineWrap(const Napi::CallbackInfo& info)
      : Napi::ObjectWrap<AudioEngineWrap>(info),
        engine_(std::make_unique<PlatformEngine>()) {}

  ~AudioEngineWrap() override {
    if (engine_) engine_->stop();
  }

 private:
  using TsfnData = Napi::TypedThreadSafeFunction<std::nullptr_t, DataPayload, CallJsData>;
  using TsfnSources = Napi::TypedThreadSafeFunction<std::nullptr_t, SourcesPayload, CallJsSources>;
  using TsfnError = Napi::TypedThreadSafeFunction<std::nullptr_t, ErrorPayload, CallJsError>;

  Napi::Value Start(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (info.Length() < 3 || !info[0].IsFunction() || !info[1].IsFunction() ||
        !info[2].IsFunction()) {
      Napi::TypeError::New(env, "start(onData, onSources, onError) expected")
          .ThrowAsJavaScriptException();
      return env.Null();
    }
    if (started_) return Napi::Boolean::New(env, true);

    tsfnData_ = TsfnData::New(env, info[0].As<Napi::Function>(), "bnuuy-audio:data", 0, 1);
    tsfnSources_ = TsfnSources::New(env, info[1].As<Napi::Function>(), "bnuuy-audio:sources", 0, 1);
    tsfnError_ = TsfnError::New(env, info[2].As<Napi::Function>(), "bnuuy-audio:error", 0, 1);

    const bool ok = engine_->start(
        [this](const bnuuy_audio::FloatFrame& f) {
          auto* p = new DataPayload{f.sourceId, f.samples, f.channels, f.sampleRate};
          tsfnData_.NonBlockingCall(p);
        },
        [this](const std::vector<bnuuy_audio::AudioSourceInfo>& srcs) {
          auto* p = new SourcesPayload{srcs};
          tsfnSources_.NonBlockingCall(p);
        },
        [this](const std::string& msg) {
          auto* p = new ErrorPayload{msg};
          tsfnError_.NonBlockingCall(p);
        });
    started_ = ok;
    return Napi::Boolean::New(env, ok);
  }

  Napi::Value Stop(const Napi::CallbackInfo& info) {
    if (engine_) engine_->stop();
    if (started_) {
      tsfnData_.Release();
      tsfnSources_.Release();
      tsfnError_.Release();
      started_ = false;
    }
    return info.Env().Undefined();
  }

  Napi::Value ListSources(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    auto srcs = engine_ ? engine_->listSources() : std::vector<bnuuy_audio::AudioSourceInfo>{};
    auto arr = Napi::Array::New(env, srcs.size());
    for (size_t i = 0; i < srcs.size(); i++) {
      auto o = Napi::Object::New(env);
      o.Set("id", std::to_string(srcs[i].id));
      o.Set("name", srcs[i].name);
      o.Set("pid", static_cast<double>(srcs[i].pid));
      o.Set("kind", "application");
      arr.Set(i, o);
    }
    return arr;
  }

  Napi::Value SetSelected(const Napi::CallbackInfo& info) {
    Napi::Env env = info.Env();
    if (!info[0].IsArray()) {
      Napi::TypeError::New(env, "setSelected(string[]) expected").ThrowAsJavaScriptException();
      return env.Null();
    }
    auto arr = info[0].As<Napi::Array>();
    std::vector<uint32_t> ids;
    ids.reserve(arr.Length());
    for (uint32_t i = 0; i < arr.Length(); i++) {
      Napi::Value v = arr.Get(i);
      std::string s = v.IsString() ? v.As<Napi::String>().Utf8Value() : std::string();
      ids.push_back(static_cast<uint32_t>(strtoul(s.c_str(), nullptr, 10)));
    }
    if (engine_) engine_->setSelected(ids);
    return env.Undefined();
  }

  std::unique_ptr<bnuuy_audio::AudioEngine> engine_;
  TsfnData tsfnData_;
  TsfnSources tsfnSources_;
  TsfnError tsfnError_;
  bool started_ = false;
};

Napi::Object InitAll(Napi::Env env, Napi::Object exports) {
  return AudioEngineWrap::Init(env, exports);
}

NODE_API_MODULE(bnuuy_audio, InitAll)
