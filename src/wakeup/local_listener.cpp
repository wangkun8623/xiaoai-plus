#include "wakeup/local_listener.hpp"

#include "common/log.hpp"

namespace xiaoai_plus::wakeup {

namespace {
const auto kLog = xiaoai_plus::GetLogger("kws");
}  // namespace

LocalListener::LocalListener(Config cfg) : cfg_(std::move(cfg)) {}

void LocalListener::AcceptPcm(const std::vector<uint8_t>& chunk) {
  if (chunk.empty() || !cfg_.gate || !cfg_.trigger || !cfg_.kws_engine) {
    DropDiag("missing deps");
    return;
  }

  if (cfg_.gate->step() != Step::kIdle) {
    DropDiag("gate busy");
    // The audio stream now has a hole in it; the decoder must not splice the
    // two sides together on the next wake attempt.
    need_reset_ = true;
    return;
  }

  if (need_reset_) {
    need_reset_ = false;
    std::lock_guard<std::mutex> engine_lock(engine_mu_);
    cfg_.kws_engine->Reset();
    kLog->info("kws stream reset after gap");
  }

  std::optional<KwsHit> hit;
  {
    std::lock_guard<std::mutex> engine_lock(engine_mu_);
    hit = cfg_.kws_engine->AcceptPcm16(chunk.data(), chunk.size(), cfg_.sample_rate,
                                       cfg_.channels, cfg_.bit_depth);
  }
  if (!hit.has_value()) {
    return;
  }
  kLog->info("kws hit: keyword='{}'", hit->keyword);

  const auto now = std::chrono::steady_clock::now();
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (closed_) {
      return;
    }
    if (last_trigger_.time_since_epoch().count() > 0) {
      auto delta =
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_trigger_).count();
      if (delta < cfg_.min_trigger_interval_ms) {
        kLog->info("kws skip by interval: delta={}ms min={}ms", delta,
                     cfg_.min_trigger_interval_ms);
        return;
      }
    }
  }

  if (cfg_.trigger->FireFromText(hit->keyword)) {
    kLog->info("kws trigger accepted: keyword='{}'", hit->keyword);
    std::lock_guard<std::mutex> lock(mu_);
    last_trigger_ = now;
  } else {
    kLog->info("kws trigger rejected: keyword='{}'", hit->keyword);
  }
}

void LocalListener::ResetEngine() {
  std::lock_guard<std::mutex> engine_lock(engine_mu_);
  {
    std::lock_guard<std::mutex> lock(mu_);
    need_reset_ = false;
  }
  if (cfg_.kws_engine) {
    cfg_.kws_engine->Reset();
  }
}

void LocalListener::Close() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    closed_ = true;
  }
  std::lock_guard<std::mutex> engine_lock(engine_mu_);
  if (cfg_.kws_engine) {
    cfg_.kws_engine->Reset();
  }
}

void LocalListener::DropDiag(const char* reason) {
  const auto now = std::chrono::steady_clock::now();
  if (last_drop_log_.time_since_epoch().count() == 0 ||
      std::chrono::duration_cast<std::chrono::seconds>(now - last_drop_log_).count() >= 5) {
    last_drop_log_ = now;
    kLog->info("listener drop: {}", reason);
  }
}

}  // namespace xiaoai_plus::wakeup
