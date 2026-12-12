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
  std::chrono::steady_clock::time_point last_trigger_{};
  std::chrono::steady_clock::time_point last_drop_log_{};
  bool closed_{false};
  bool need_reset_{false};
};

}  // namespace xiaoai_plus::wakeup
