#include "actions/actions.hpp"

#include <cstdlib>
#include <string>

#include "common/log.hpp"

namespace xiaoai_plus::actions {

namespace {

const auto kLog = xiaoai_plus::GetLogger("actions");

}  // namespace

Actions::Actions(config::Actions cfg) : cfg_(std::move(cfg)) {}

int Actions::Ubus(const std::string& service, const std::string& method,
                  const std::string& payload, int timeout_sec) {
  std::string cmd = "ubus -t " + std::to_string(timeout_sec) + " call " + service + " " + method;
  if (!payload.empty()) {
    cmd += " '" + payload + "'";
  }
  cmd += " >/dev/null 2>&1";
  const int rc = std::system(cmd.c_str());
  if (rc != 0) {
    kLog->warn("ubus {} {} failed: rc={}", service, method, rc);
  }
  return rc;
}

void Actions::OnListen() {
  if (cfg_.enable_led) {
    Ubus("led", "show", "{\"L\":" + std::to_string(cfg_.led_listen) + "}");
  }
  if (cfg_.enable_oem_avoid) {
    Ubus("pnshelper", "event_notify", "{\"src\":3,\"event\":7}");
  }
}

void Actions::OnSpeak() {
  if (cfg_.enable_led) {
    Ubus("led", "show", "{\"L\":" + std::to_string(cfg_.led_speak) + "}");
  }
}

void Actions::OnIdle() {
  if (cfg_.enable_led) {
    Ubus("led", "shut", "{\"L\":" + std::to_string(cfg_.led_listen) + "}");
    Ubus("led", "shut", "{\"L\":" + std::to_string(cfg_.led_speak) + "}");
    Ubus("led", "shut", "{\"L\":2}");
  }
  if (cfg_.enable_oem_avoid) {
    Ubus("pnshelper", "event_notify", "{\"src\":3,\"event\":8}");
  }
}

bool Actions::DispatchMiot(const std::string& payload_json) {
  if (!cfg_.enable_miot) {
    return false;
  }
  return Ubus(cfg_.miot_service, cfg_.miot_method, payload_json, 3) == 0;
}

bool Actions::TryVoiceDispatch(const std::string& text) {
  if (text.empty() || cfg_.miot_map.empty() || !cfg_.enable_miot) {
    return false;
  }
  for (const auto& item : cfg_.miot_map) {
    if (text.find(item.first) != std::string::npos) {
      kLog->info("miot dispatch by '{}'", item.first);
      return DispatchMiot(item.second);
    }
  }
  return false;
}

}  // namespace xiaoai_plus::actions