#pragma once

#include <chrono>
#include <memory>
#include <mutex>
#include <vector>

#include "wakeup/gate.hpp"
#include "wakeup/kws_engine.hpp"
#include "wakeup/trigger.hpp"

namespace xiaoai_plus::wakeup {

class LocalListener {
 public:
  struct Config {
    Gate* gate{nullptr};
    Trigger* trigger{nullptr};
    std::shared_ptr<IKwsEngine> kws_engine;
    int sample_rate{24000};
    int channels{1};
    int bit_depth{16};
    int min_trigger_interval_ms{1500};
  };

  explicit LocalListener(Config cfg);
  void AcceptPcm(const std::vector<uint8_t>& chunk);
  // Drop any buffered decoder state. Called when a session ends so the tail of
  // the previous turn cannot poison the next wake, and whenever audio was
  // skipped while the gate was busy (the waveform had a hole).
  void ResetEngine();
  void Close();

 private:
  void DropDiag(const char* reason);

 private:
  Config cfg_;
  std::mutex mu_;
  // 保护 kws_engine：AcceptPcm 在采集线程跑，Reset 可能来自收尾线程，
  // 两边同时碰同一个 OnlineStream 会直接段错误（实测 dmesg 有 user-space 异常）。
  std::mutex engine_mu_;
  std::chrono::steady_clock::time_point last_trigger_{};
  std::chrono::steady_clock::time_point last_drop_log_{};
  bool closed_{false};
  bool need_reset_{false};
};

}  // namespace xiaoai_plus::wakeup
