#include "wasapi_engine.h"

// Windows headers. SDK 10.0.19041 supplies everything needed: ActivateAudioInterfaceAsync
// + IActivateAudioInterface{CompletionHandler,AsyncOperation} (mmdeviceapi.h), the process-
// loopback activation params (audioclientactivationparams.h), and WASAPI capture
// (audioclient.h -> AudioSessionTypes.h for the stream flags / share mode).
// (NOMINMAX is provided via the CMake target definitions.)
#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclientactivationparams.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmreg.h>
#include <propidl.h>

#include <wrl/client.h>
#include <wrl/implements.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <set>
#include <string>

#include "engine.h"

namespace bnuuy_audio {

// --- CaptureSession (defined first so ActivationHandler can reference it) ----
struct WasapiEngine::CaptureSession {
  uint32_t pid = 0;
  WasapiEngine* engine = nullptr;
  std::atomic<bool> running{true};

  Microsoft::WRL::ComPtr<IAudioClient> client;
  Microsoft::WRL::ComPtr<IAudioCaptureClient> capture;
  WAVEFORMATEX* mix = nullptr;  // GetMixFormat output; CoTaskMemFree'd at teardown
  HANDLE ready_event = nullptr;   // signaled by the activation handler on completion
  HANDLE buffer_event = nullptr;  // WASAPI packet-ready event

  std::atomic<bool> activated{false};
  std::atomic<bool> failed{false};
  std::thread thread;
};

namespace {

// Diagnostic logging — off by default (writes to stderr, corrupts the blessed TUI).
// Enable with: BNUUY_AUDIO_DEBUG=1 npm start
inline bool debug_enabled() {
  static const bool v = std::getenv("BNUUY_AUDIO_DEBUG") != nullptr;
  return v;
}
#define RLOG(...)                                                       \
  do {                                                                  \
    if (debug_enabled()) fprintf(stderr, "[bnuuy-audio:wasapi] " __VA_ARGS__); \
  } while (0)

inline std::string HresultHex(HRESULT hr) {
  char buf[16];
  std::snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
  return buf;
}

// KSDATAFORMAT_SUBTYPE_* GUIDs (defined inline so we don't need ksmedia.h / ks.lib).
// {00000003-...-IEEE_FLOAT} / {00000001-...-PCM}.
const GUID kSubFormatIeeeFloat = {
    0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
const GUID kSubFormatPcm = {
    0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

std::string WideToUtf8(const wchar_t* w) {
  if (!w) return {};
  int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  if (len <= 0) return {};
  std::string out(static_cast<size_t>(len - 1), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), len, nullptr, nullptr);
  return out;
}

// Convert one WASAPI capture packet to interleaved Float32. The capture buffer is always
// interleaved (channel samples alternate per frame); we keep it that way — the downstream
// FloatFrame contract is interleaved and the recorder sums across sources.
void ConvertToFloat(const BYTE* data, UINT32 frames, const WAVEFORMATEX* fmt,
                    std::vector<float>& out) {
  const UINT ch = fmt->nChannels ? fmt->nChannels : 2;
  const UINT bits = fmt->wBitsPerSample;
  const UINT bytes = bits / 8;
  out.resize(static_cast<size_t>(frames) * ch);

  bool isFloat = false;
  bool isPcm = true;
  if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
    isFloat = true;
  } else if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(fmt);
    if (ext->SubFormat == kSubFormatIeeeFloat) {
      isFloat = true;
    } else if (ext->SubFormat == kSubFormatPcm) {
      isPcm = true;
    } else {
      return;  // unknown subformat -> leave zeros
    }
  }

  if (isFloat && bits == 32) {
    std::memcpy(out.data(), data, static_cast<size_t>(frames) * ch * sizeof(float));
    return;
  }
  if (!isPcm) return;

  for (UINT i = 0; i < frames * ch; ++i) {
    const BYTE* p = data + static_cast<size_t>(i) * bytes;
    if (bits == 16) {
      int16_t v = static_cast<int16_t>(static_cast<uint16_t>(p[0]) |
                                       (static_cast<uint16_t>(p[1]) << 8));
      out[i] = v / 32768.0f;
    } else if (bits == 32) {
      int32_t v = static_cast<int32_t>(static_cast<uint32_t>(p[0]) |
                                       (static_cast<uint32_t>(p[1]) << 8) |
                                       (static_cast<uint32_t>(p[2]) << 16) |
                                       (static_cast<uint32_t>(p[3]) << 24));
      out[i] = v / 2147483648.0f;
    } else if (bits == 24) {
      int32_t v = static_cast<int32_t>(static_cast<uint32_t>(p[0]) |
                                       (static_cast<uint32_t>(p[1]) << 8) |
                                       (static_cast<uint32_t>(p[2]) << 16));
      if (v & 0x800000) v |= static_cast<int32_t>(0xFF000000);  // sign-extend
      out[i] = v / 8388608.0f;
    } else {
      out[i] = 0.0f;
    }
  }
}

// IActivateAudioInterfaceCompletionHandler: receives the process-loopback IAudioClient.
// All WASAPI setup happens here (GetMixFormat -> Initialize -> SetEventHandle ->
// GetService) — Initialize runs inside the handler while the activation context holds a
// reference to it (the "SO bug fix": keep the handler alive through Initialize; bail on a
// failed GetActivateResult). Runs on a system-provided MTA thread.
// The process-loopback IAudioClient returns E_NOTIMPL for GetMixFormat on some builds, but
// loopback captures at the default render endpoint's shared (mix) format — so fetch it there.
// The returned WAVEFORMATEX* is caller-owned (free with CoTaskMemAlloc's inverse,
// CoTaskMemFree — GetMixFormat allocates and hands ownership to the caller).
WAVEFORMATEX* GetRenderMixFormat() {
  using Microsoft::WRL::ComPtr;
  ComPtr<IMMDeviceEnumerator> devEnum;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                              __uuidof(IMMDeviceEnumerator),
                              reinterpret_cast<void**>(devEnum.GetAddressOf()))))
    return nullptr;
  ComPtr<IMMDevice> device;
  if (FAILED(devEnum->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())))
    return nullptr;
  ComPtr<IAudioClient> renderClient;
  if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(renderClient.GetAddressOf()))))
    return nullptr;
  WAVEFORMATEX* mix = nullptr;
  if (FAILED(renderClient->GetMixFormat(&mix)) || !mix) return nullptr;
  return mix;
}

// Agile (FTM-aggregated) completion handler. ActivateAudioInterfaceAsync REQUIRES the
// handler to implement IAgileObject / aggregate the free-threaded marshaler — otherwise it
// returns E_ILLEGAL_METHOD_CALL ("A method was called at an unexpected time"). RuntimeClass
// + FtmBase provide IUnknown and the FTM aggregation; RuntimeClass also requires Make<>().
class ActivationHandler final
    : public Microsoft::WRL::RuntimeClass<
          Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::RuntimeClassType::ClassicCom>,
          Microsoft::WRL::FtmBase, IActivateAudioInterfaceCompletionHandler> {
 public:
  explicit ActivationHandler(WasapiEngine::CaptureSession* s) : session_(s) {}

  HRESULT STDMETHODCALLTYPE
  ActivateCompleted(IActivateAudioInterfaceAsyncOperation* operation) override {
    HRESULT hrActivate = E_FAIL;
    Microsoft::WRL::ComPtr<IUnknown> activated;
    HRESULT hr = operation->GetActivateResult(&hrActivate, activated.GetAddressOf());
    if (FAILED(hr) || FAILED(hrActivate) || !activated) {
      RLOG("pid %lu GetActivateResult failed getHr=%s actHr=%s hasActivated=%d\n",
           session_->pid, HresultHex(hr).c_str(), HresultHex(hrActivate).c_str(),
           (bool)activated);
      session_->failed = true;
      SetEvent(session_->ready_event);
      return S_OK;
    }
    Microsoft::WRL::ComPtr<IAudioClient> client;
    if (FAILED(activated.As(&client)) || !client) {
      RLOG("pid %lu As(IAudioClient) failed\n", session_->pid);
      session_->failed = true;
      SetEvent(session_->ready_event);
      return S_OK;
    }
    // Hand the activated client to the capture thread (a confirmed MTA thread). All WASAPI
    // setup (GetMixFormat / Initialize / SetEventHandle / GetService / Start) runs there, not
    // on this completion thread — calling them here returned E_NOTIMPL in the node host.
    session_->client = client;
    session_->activated = true;
    SetEvent(session_->ready_event);
    return S_OK;
  }

 private:
  WasapiEngine::CaptureSession* session_;
};

}  // namespace

// --- lifecycle ---------------------------------------------------------------
WasapiEngine::WasapiEngine() = default;

WasapiEngine::~WasapiEngine() { stop(); }

bool WasapiEngine::start(DataCb on_data, SourcesCb on_sources, ErrorCb on_error) {
  {
    std::lock_guard<std::mutex> lk(mutex_);
    data_cb_ = std::move(on_data);
    sources_cb_ = std::move(on_sources);
    error_cb_ = std::move(on_error);
  }

  // start() runs on node's main thread. Initialize it as MTA so any COM usage on that thread
  // (e.g. listSources following up) is valid; harmless if already initialized.
  HRESULT mainCoInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  RLOG("main-thread CoInitializeEx hr=%s\n", HresultHex(mainCoInit).c_str());

  if (running_.exchange(true)) return true;  // already started
  enum_thread_ = std::thread([this] { EnumThreadMain(); });
  return true;
}

void WasapiEngine::stop() {
  if (!running_.exchange(false)) return;  // already stopped

  if (enum_thread_.joinable()) enum_thread_.join();

  // Stop every capture (COM teardown happens on the MTA capture threads, joined here).
  std::vector<std::shared_ptr<CaptureSession>> toJoin;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    for (auto& kv : captures_) {
      kv.second->running = false;
      if (kv.second->buffer_event) SetEvent(kv.second->buffer_event);
      toJoin.push_back(kv.second);
    }
    captures_.clear();
  }
  for (auto& s : toJoin) {
    if (s->thread.joinable()) s->thread.join();
  }

  std::lock_guard<std::mutex> lk(mutex_);
  data_cb_ = {};
  sources_cb_ = {};
  error_cb_ = {};
}

std::vector<AudioSourceInfo> WasapiEngine::listSources() {
  std::lock_guard<std::mutex> lk(mutex_);
  return snapshot_;
}

void WasapiEngine::setSelected(const std::vector<uint32_t>& ids) {
  const std::set<uint32_t> want(ids.begin(), ids.end());
  std::vector<std::shared_ptr<CaptureSession>> toJoin;

  {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!running_) return;

    // Tear down captures no longer wanted.
    for (auto it = captures_.begin(); it != captures_.end();) {
      if (!want.count(it->first)) {
        it->second->running = false;
        if (it->second->buffer_event) SetEvent(it->second->buffer_event);
        toJoin.push_back(it->second);
        it = captures_.erase(it);
      } else {
        ++it;
      }
    }

    // Start captures for newly selected PIDs.
    for (uint32_t pid : want) {
      if (captures_.count(pid)) continue;
      auto s = std::make_shared<CaptureSession>();
      s->pid = pid;
      s->engine = this;
      s->ready_event =
          CreateEventExW(nullptr, nullptr, CREATE_EVENT_MANUAL_RESET, EVENT_ALL_ACCESS);
      if (!s->ready_event) {
        ReportError("CreateEvent failed for pid " + std::to_string(pid));
        continue;
      }
      captures_[pid] = s;
      std::shared_ptr<CaptureSession> sess = s;  // captured into the thread
      s->thread = std::thread([this, sess] { CaptureThreadMain(sess); });
      RLOG("starting capture for pid %lu\n", pid);
    }
  }

  for (auto& s : toJoin) {
    if (s->thread.joinable()) s->thread.join();
  }
}

void WasapiEngine::ReportError(const std::string& msg) {
  ErrorCb cb;
  {
    std::lock_guard<std::mutex> lk(mutex_);
    cb = error_cb_;
  }
  if (cb) cb(msg);
  RLOG("error: %s\n", msg.c_str());
}

// --- enumeration (MTA thread) ------------------------------------------------
void WasapiEngine::EnumThreadMain() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);

  Microsoft::WRL::ComPtr<IMMDeviceEnumerator> devEnum;
  CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                   __uuidof(IMMDeviceEnumerator),
                   reinterpret_cast<void**>(devEnum.GetAddressOf()));

  // Poll the active-session list ~every 1.5s; emit sources only when it changes.
  // (IAudioSessionNotification could lower latency later; polling is enough for the POC.)
  auto loop = [&]() {
    while (running_.load()) {
      std::vector<AudioSourceInfo> next;
      if (devEnum) {
        Microsoft::WRL::ComPtr<IMMDevice> device;
        if (SUCCEEDED(devEnum->GetDefaultAudioEndpoint(eRender, eConsole, device.GetAddressOf())) && device) {
          Microsoft::WRL::ComPtr<IAudioSessionManager2> mgr;
          if (SUCCEEDED(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                                         reinterpret_cast<void**>(mgr.GetAddressOf()))) &&
              mgr) {
            Microsoft::WRL::ComPtr<IAudioSessionEnumerator> sessions;
            if (SUCCEEDED(mgr->GetSessionEnumerator(sessions.GetAddressOf())) && sessions) {
              int count = 0;
              sessions->GetCount(&count);
              std::set<uint32_t> seen;
              for (int i = 0; i < count; ++i) {
                Microsoft::WRL::ComPtr<IAudioSessionControl> control;
                if (FAILED(sessions->GetSession(i, control.GetAddressOf())) || !control) continue;
                Microsoft::WRL::ComPtr<IAudioSessionControl2> control2;
                if (FAILED(control.As(&control2)) || !control2) continue;

                DWORD pid = 0;
                if (FAILED(control2->GetProcessId(&pid)) || pid == 0) continue;

                AudioSessionState state = AudioSessionStateInactive;
                if (FAILED(control2->GetState(&state))) continue;
                RLOG("  session[%d] pid=%lu state=%d (0=inactive 1=active 2=expired)\n", i,
                     pid, (int)state);
                if (state != AudioSessionStateActive)
                  continue;  // only apps actually producing sound right now

                if (!seen.insert(pid).second) continue;  // dedupe by pid

                AudioSourceInfo src;
                src.id = pid;
                src.pid = pid;
                src.name = ExeNameFromPid(pid);
                next.push_back(src);
              }
            }
          }
        }
      }

      bool changed = false;
      {
        std::lock_guard<std::mutex> lk(mutex_);
        if (next.size() != snapshot_.size()) {
          changed = true;
        } else {
          for (size_t i = 0; i < next.size(); ++i) {
            if (next[i].id != snapshot_[i].id) {
              changed = true;
              break;
            }
          }
        }
        snapshot_ = next;
      }

      if (changed) {
        SourcesCb cb;
        {
          std::lock_guard<std::mutex> lk(mutex_);
          cb = sources_cb_;
        }
        if (cb) cb(next);
      }

      for (int k = 0; k < 15 && running_.load(); ++k) Sleep(100);  // ~1.5s
    }
  };
  loop();

  CoUninitialize();
}

std::string WasapiEngine::ExeNameFromPid(uint32_t pid) {
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return "pid:" + std::to_string(pid);
  wchar_t path[MAX_PATH] = {};
  DWORD size = MAX_PATH;
  std::string name = "pid:" + std::to_string(pid);
  if (QueryFullProcessImageNameW(h, 0, path, &size)) {
    std::wstring w(path, size);
    size_t slash = w.find_last_of(L"\\/");
    name = WideToUtf8(slash == std::wstring::npos ? w.c_str() : w.c_str() + slash + 1);
  }
  CloseHandle(h);
  return name;
}

// --- capture (MTA thread, one per selected PID) ------------------------------
void WasapiEngine::CaptureThreadMain(std::shared_ptr<CaptureSession> s) {
  HRESULT coInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  RLOG("capture thread pid %lu CoInitializeEx hr=%s (S_OK/S_FALSE ok)\n", s->pid,
       HresultHex(coInit).c_str());
  {
    APTTYPE apt = static_cast<APTTYPE>(-1);
    APTTYPEQUALIFIER qual = static_cast<APTTYPEQUALIFIER>(-1);
    if (SUCCEEDED(CoGetApartmentType(&apt, &qual))) {
      RLOG("capture thread pid %lu apartment apt=%d qual=%d (APTTYPE_MTA=1)\n", s->pid, apt, qual);
    }
  }

  auto run = [&]() {
    AUDIOCLIENT_ACTIVATION_PARAMS params{};
    params.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    // The union is anonymous under MSVC (DUMMYUNIONNAME expands to nothing); access the
    // member directly, as the MS ApplicationLoopback sample does.
    params.ProcessLoopbackParams.TargetProcessId = s->pid;
    params.ProcessLoopbackParams.ProcessLoopbackMode =
        PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE;

    PROPVARIANT prop{};
    prop.vt = VT_BLOB;
    prop.blob.cbSize = sizeof(params);
    prop.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    Microsoft::WRL::ComPtr<ActivationHandler> handler =
        Microsoft::WRL::Make<ActivationHandler>(s.get());
    Microsoft::WRL::ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    RLOG("activate pid %lu: device='%ls' sizeof(params)=%zu ActivationType=%d mode=%d TargetPid=%lu cbSize=%lu\n",
         s->pid, VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, sizeof(params),
         (int)params.ActivationType, (int)params.ProcessLoopbackParams.ProcessLoopbackMode,
         params.ProcessLoopbackParams.TargetProcessId, (unsigned long)prop.blob.cbSize);
    HRESULT hr = ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK,
                                             __uuidof(IAudioClient), &prop, handler.Get(),
                                             operation.GetAddressOf());
    // handler + operation keep the completion object alive across the activation wait below.
    if (FAILED(hr)) {
      ReportError("ActivateAudioInterfaceAsync failed for pid " + std::to_string(s->pid) +
                  " (" + HresultHex(hr) + ")");
      return;
    }

    // Wait for activation (or shutdown) — poll so a stop() is noticed within ~100ms.
    for (int i = 0; i < 50 && s->running.load() && !s->activated.load() && !s->failed.load();
         ++i) {
      WaitForSingleObject(s->ready_event, 100);
    }
    if (!s->running.load()) return;  // stopped mid-activation
    if (!s->activated.load() || s->failed.load() || !s->client) {
      ReportError("WASAPI activation failed for pid " + std::to_string(s->pid));
      return;
    }

    // WASAPI setup on this confirmed-MTA capture thread (not the completion thread).
    WAVEFORMATEX* mix = nullptr;
    HRESULT hrMix = s->client->GetMixFormat(&mix);
    if (FAILED(hrMix) || !mix) {
      RLOG("pid %lu loopback GetMixFormat %s -> render-endpoint fallback\n", s->pid,
           HresultHex(hrMix).c_str());
      mix = GetRenderMixFormat();  // process-loopback client doesn't implement GetMixFormat
      if (!mix) {
        ReportError("GetMixFormat failed for pid " + std::to_string(s->pid));
        return;
      }
    }
    s->mix = mix;  // CaptureThreadMain teardown CoTaskMemFree's it
    HRESULT hrInit = s->client->Initialize(
        AUDCLNT_SHAREMODE_SHARED,
        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, mix, nullptr);
    if (FAILED(hrInit)) {
      RLOG("pid %lu Initialize failed %s\n", s->pid, HresultHex(hrInit).c_str());
      ReportError("Initialize failed for pid " + std::to_string(s->pid));
      return;
    }
    HANDLE bufferEvent = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!bufferEvent) {
      ReportError("CreateEvent failed for pid " + std::to_string(s->pid));
      return;
    }
    s->buffer_event = bufferEvent;  // teardown closes it
    HRESULT hrSetEv = s->client->SetEventHandle(bufferEvent);
    if (FAILED(hrSetEv)) {
      RLOG("pid %lu SetEventHandle failed %s\n", s->pid, HresultHex(hrSetEv).c_str());
      ReportError("SetEventHandle failed for pid " + std::to_string(s->pid));
      return;
    }
    Microsoft::WRL::ComPtr<IAudioCaptureClient> capture;
    HRESULT hrSvc = s->client->GetService(__uuidof(IAudioCaptureClient),
                                          reinterpret_cast<void**>(capture.GetAddressOf()));
    if (FAILED(hrSvc)) {
      RLOG("pid %lu GetService failed %s\n", s->pid, HresultHex(hrSvc).c_str());
      ReportError("GetService(IAudioCaptureClient) failed for pid " + std::to_string(s->pid));
      return;
    }
    s->capture = capture;

    HRESULT hrStart = s->client->Start();
    if (FAILED(hrStart)) {
      ReportError("IAudioClient::Start failed for pid " + std::to_string(s->pid));
      return;
    }

    RLOG("pid %lu activated: %u ch @ %lu Hz, %u-bit; capture loop running\n", s->pid,
         mix->nChannels, mix->nSamplesPerSec, mix->wBitsPerSample);
    while (s->running.load()) {
      WaitForSingleObject(s->buffer_event, 100);
      if (!s->running.load()) break;
      DrainPackets(*s);
    }
    s->client->Stop();
  };
  run();

  // Teardown happens here, on this MTA thread (COM objects released in-apartment).
  s->capture.Reset();
  s->client.Reset();
  if (s->mix) {
    CoTaskMemFree(s->mix);
    s->mix = nullptr;
  }
  if (s->buffer_event) {
    CloseHandle(s->buffer_event);
    s->buffer_event = nullptr;
  }
  if (s->ready_event) {
    CloseHandle(s->ready_event);
    s->ready_event = nullptr;
  }

  CoUninitialize();
}

void WasapiEngine::DrainPackets(CaptureSession& s) {
  UINT32 packetLen = 0;
  while (s.running.load()) {
    HRESULT hr = s.capture->GetNextPacketSize(&packetLen);
    if (FAILED(hr) || packetLen == 0) break;

    BYTE* data = nullptr;
    UINT32 frames = 0;
    DWORD flags = 0;
    hr = s.capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
    if (FAILED(hr)) break;

    if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && frames > 0 && data && s.mix) {
      std::vector<float> out;
      ConvertToFloat(data, frames, s.mix, out);
      if (!out.empty()) {
        DataCb cb;
        {
          std::lock_guard<std::mutex> lk(mutex_);
          cb = data_cb_;
        }
        if (cb) {
          FloatFrame frame;
          frame.sourceId = std::to_string(s.pid);
          frame.samples = std::move(out);
          frame.channels = s.mix->nChannels;
          frame.sampleRate = s.mix->nSamplesPerSec;
          cb(frame);
        }
      }
    }
    s.capture->ReleaseBuffer(frames);
  }
}

}  // namespace bnuuy_audio
