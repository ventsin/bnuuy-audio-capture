#pragma once

#include "engine.h"

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace bnuuy_audio {

// Windows WASAPI engine. Mirrors the PipeWire backend's contract but via WASAPI
// *process loopback* (ActivateAudioInterfaceAsync + VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK),
// one INCLUDE stream per selected PID, mixed together in JS. Enumeration lists active
// audio sessions (IAudioSessionManager2), deduped by PID; `id == pid`.
//
// Threading: one MTA enumeration thread refreshes the source snapshot; one MTA capture
// thread per selected PID runs the activation + buffer-drain loop. listSources() returns
// a mutex-guarded snapshot copy; setSelected() reconciles captures and joins removed
// capture threads. stop() joins every thread before clearing the callbacks, so no
// callback fires after stop() returns.
class WasapiEngine : public AudioEngine {
 public:
  WasapiEngine();
  ~WasapiEngine() override;

  bool start(DataCb on_data, SourcesCb on_sources, ErrorCb on_error) override;
  void stop() override;
  std::vector<AudioSourceInfo> listSources() override;
  void setSelected(const std::vector<uint32_t>& ids) override;

  // Per-PID capture state. Public so the anonymous-namespace ActivationHandler (in the
  // .cpp) can name the type; the full definition lives in the .cpp. Owned by `captures_`.
  struct CaptureSession;

 private:
  void EnumThreadMain();
  void CaptureThreadMain(std::shared_ptr<CaptureSession> session);
  void DrainPackets(CaptureSession& s);
  void ReportError(const std::string& msg);
  static std::string ExeNameFromPid(uint32_t pid);

  std::mutex mutex_;  // guards snapshot_ + captures_ + the callback std::functions
  DataCb data_cb_;
  SourcesCb sources_cb_;
  ErrorCb error_cb_;
  std::vector<AudioSourceInfo> snapshot_;
  std::map<uint32_t, std::shared_ptr<CaptureSession>> captures_;

  std::atomic<bool> running_{false};
  std::thread enum_thread_;
};

}  // namespace bnuuy_audio
