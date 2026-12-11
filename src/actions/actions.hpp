#pragma once

#include <string>

#include "config/config.hpp"

namespace xiaoai_plus::actions {

// 纯净版只保留的本地动作：灯控、原厂小爱避让、米家下发。
class Actions {
 public:
  explicit Actions(config::Actions cfg);

  // 进入收听：亮收听灯 + 静音原厂语音（避免双响）
  void OnListen();
  // 开始播报：切播报灯
  void OnSpeak();
  // 回到待机：灭灯 + 恢复原厂监听
  void OnIdle();

  // 米家下发：payload 为 miio/miot_rpc 的原始 JSON
  bool DispatchMiot(const std::string& payload_json);

  // 语音文本里命中触发词就下发对应的米家指令
  bool TryVoiceDispatch(const std::string& text);

 private:
  int Ubus(const std::string& service, const std::string& method, const std::string& payload,
           int timeout_sec = 1);

  config::Actions cfg_;
};

}  // namespace xiaoai_plus::actions