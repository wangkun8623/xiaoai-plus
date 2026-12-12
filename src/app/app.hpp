#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/player.hpp"
#include "audio/recorder.hpp"
#include "config/config.hpp"
#include "audio/aec_webrtc.hpp"
#include "audio/kws_preprocess.hpp"
#include "realtime/client.hpp"
#include "realtime/client_ark.hpp"
#include "actions/actions.hpp"
#include "wakeup/gate.hpp"
#include "wakeup/local_listener.hpp"
#include "wakeup/trigger.hpp"

namespace xiaoai_plus::app {

enum class Lifecycle {
  kInit,
  kRunning,
  kStopping,
  kStopped,
};

class App {
 public:
  explicit App(config::Config cfg);
  ~App();

  bool Run();
  void Stop();

  Lifecycle State() const;

 private:
  static void ConvertS32ToS16(const std::vector<uint8_t>& chunk, std::vector<uint8_t>* out);
  static void DownmixToMono(const std::vector<uint8_t>& chunk, int channels,
                            std::vector<uint8_t>* out);
  static void ExtractChannelS16(const std::vector<uint8_t>& chunk, int channels, int channel,
                                std::vector<uint8_t>* out);

  void OnInputAudio(const std::vector<uint8_t>& chunk);
  void OnAudio(const std::vector<uint8_t>& chunk);
  void OnPlaybackChunkPlayed();
  void OnSetAiSpeaking(bool is_speaking);
  void OnAsrFinal(const std::string& text);
  void OnUserActivity();
  void OnSessionClosed(const std::string& reason);
  void OnChatEnded();
  void TryFinalizeFarewell();
  void TryFinalizeTurn();
  void ResetFarewellStateLocked();
  void BeginFarewellStateLocked();

  void OnArm(const std::string& reason);

  void StartWelcomeTimer(int seconds, const char* reason);
  void CancelWelcomeTimer();
  void FinishSessionAndDisarm(const std::string& reason);
  void InterruptPlayback();

  config::Config cfg_;

  mutable std::mutex state_mu_;
  Lifecycle lifecycle_{Lifecycle::kInit};

  std::unique_ptr<audio::ArecordRecorder> recorder_;
  std::unique_ptr<audio::AplayPlayer> player_;
  std::unique_ptr<realtime::IRealtimeClient> client_;
  std::unique_ptr<actions::Actions> actions_;
  std::unique_ptr<dsp::AecWebrtc> aec_;

  std::unique_ptr<wakeup::Gate> gate_;
  std::unique_ptr<wakeup::Trigger> trigger_;
  std::unique_ptr<wakeup::LocalListener> kws_listener_;

  std::mutex mu_;
  bool is_ai_speaking_{false};
  bool farewell_pending_{false};
  // 单轮模式：回答播完后自动收会话，避免孩子聊天时一直插话
  bool turn_done_pending_{false};
  bool farewell_chat_ended_{false};
  bool farewell_tts_started_{false};
  size_t pending_playback_chunks_{0};
  size_t playback_bytes_logged_{0};
  std::chrono::steady_clock::time_point playback_log_ts_{};

  // Reused capture-thread buffers to reduce per-frame allocations.
  std::vector<uint8_t> s16_buf_;
  std::vector<uint8_t> capture_mono_buf_;
  std::vector<uint8_t> kws_mono_buf_;
  audio::KwsAgc kws_agc_;
  int kws_silent_chunks_{0};
  bool kws_was_silent_{false};
  std::vector<uint8_t> reverse_ref_buf_;

  std::atomic<bool> running_{false};
  std::atomic<bool> stopping_{false};
  // 标记已进入收尾流程，避免 Disarm 的 after_disarm 钩子重复收尾
  std::atomic<bool> finishing_{false};
  // 诊断心跳：记录最近一次采集心跳日志时间，避免每帧刷屏
  std::chrono::steady_clock::time_point last_audio_diag_{};
  std::mutex run_mu_;
  std::condition_variable run_cv_;
  std::thread welcome_thread_;
  std::mutex welcome_thread_mu_;
  std::atomic<uint64_t> welcome_epoch_{0};
  std::mutex welcome_mu_;
  std::condition_variable welcome_cv_;
  bool welcome_cancelled_{false};
};

}  // namespace xiaoai_plus::app
