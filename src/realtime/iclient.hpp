#pragma once

#include <chrono>
#include <functional>
#include <string>
#include <vector>

namespace xiaoai_plus::realtime {

// 上层（app）只依赖这个回调集合，具体后端（豆包 openspeech / 方舟 Realtime）各自实现。
struct Callbacks {
  std::function<void(const std::vector<uint8_t>&)> on_audio;
  std::function<void(bool)> on_set_ai_speaking;
  std::function<void(const std::string&)> on_asr_final;
  std::function<void()> on_user_activity;
  std::function<void(const std::string&)> on_session_closed;
  std::function<void()> on_chat_ended;
};

class IRealtimeClient {
 public:
  virtual ~IRealtimeClient() = default;

  virtual bool Start() = 0;
  virtual void Stop() = 0;

  virtual bool StartSession(std::chrono::milliseconds timeout = std::chrono::seconds(10)) = 0;
  virtual bool FinishSession(std::chrono::milliseconds timeout = std::chrono::seconds(2)) = 0;

  virtual bool EnqueueAudio(const std::vector<uint8_t>& chunk) = 0;
  virtual bool EnqueueAudio(std::vector<uint8_t>&& chunk) = 0;

  virtual bool SendSayHello() = 0;
};

}  // namespace xiaoai_plus::realtime