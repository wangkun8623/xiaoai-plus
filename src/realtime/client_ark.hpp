#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <ixwebsocket/IXWebSocket.h>
#include <nlohmann/json.hpp>

#include "config/config.hpp"
#include "realtime/iclient.hpp"

namespace xiaoai_plus::realtime {

// 方舟 Realtime 直连：纯 JSON 文本帧 + Base64 音频（OpenAI Realtime 事件语义）。
class ArkClient : public IRealtimeClient {
 public:
  ArkClient(config::Config cfg, Callbacks callbacks);
  ~ArkClient() override;

  bool Start() override;
  void Stop() override;

  bool StartSession(std::chrono::milliseconds timeout) override;
  bool FinishSession(std::chrono::milliseconds timeout) override;

  bool EnqueueAudio(const std::vector<uint8_t>& chunk) override;
  bool EnqueueAudio(std::vector<uint8_t>&& chunk) override;

  bool SendSayHello() override;

 private:
  size_t output_audio_chunks_{0};
  size_t output_audio_bytes_{0};
  std::string EndpointUrl() const;
  bool EnsureConnection(std::chrono::milliseconds timeout);
  bool OpenConnection(std::chrono::milliseconds timeout);
  void CloseConnection();
  bool Send(const nlohmann::json& event);
  void OnTextMessage(const std::string& text);
  void HandleEvent(const nlohmann::json& ev);
  void OnOutputAudio(const std::string& base64_pcm);
  std::string NextEventId();

  config::Config cfg_;
  Callbacks callbacks_;
  std::atomic<bool> running_{false};
  std::atomic<uint64_t> event_seq_{0};

  mutable std::mutex conn_mu_;
  std::condition_variable conn_cv_;
  std::unique_ptr<ix::WebSocket> ws_;
  bool ws_open_{false};
  bool session_ready_{false};
  std::string session_id_;

  mutable std::mutex write_mu_;

  mutable std::mutex audio_mu_;
  std::condition_variable audio_cv_;
  std::deque<std::vector<uint8_t>> audio_queue_;
  std::thread sender_thread_;
};

}  // namespace xiaoai_plus::realtime