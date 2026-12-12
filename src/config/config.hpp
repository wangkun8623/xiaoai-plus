#pragma once

#include <string>
#include <utility>
#include <vector>

namespace xiaoai_plus::config {

struct RealtimePreset {
  std::string ws_url{"wss://openspeech.bytedance.com/api/v3/realtime/dialogue"};
  std::string resource_id{"volc.speech.dialog"};
  std::string model{"1.2.1.0"};
  std::string bot_name{"豆包"};
  std::string system_role{"你是豆包同学，是小爱音箱上的语音助手。"};
  std::string speaking_style{"语气自然、友好、简洁。"};
  bool enable_music{true};
};

struct Realtime {
  std::string app_id;
  std::string access_token;
  std::string secret_key;
  RealtimePreset preset;
};

// 火山方舟 Realtime 直连（API Key 鉴权，纯 JSON 事件）
struct Ark {
  std::string api_key;
  // 端到端实时语音（Seeduplex）只在豆包语音侧；方舟没有 Realtime 语音端点
  std::string ws_url{"wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue"};
  std::string auth_mode{"x_api_key"};      // x_api_key | bearer
  bool model_in_query{false};
  std::string model{"1.2.6.1"};            // 实时语音模型版本，session.create 下发
  std::string voice{"zh_female_vv_jupiter_bigtts"};
  std::string system_role{"你是豆包同学，是小爱音箱上的语音助手。"};
  std::string speaking_style{"语气自然、友好、简洁。"};
  std::string instructions;
  int output_sample_rate{24000};
  bool enable_input_transcription{true};
};

// 本地动作：灯控 / 原厂避让 / 米家下发
struct Actions {
  int led_listen{41};
  int led_speak{3};
  bool enable_led{true};
  bool enable_oem_avoid{true};
  bool enable_miot{true};
  std::string miot_service{"miio"};
  std::string miot_method{"miot_rpc"};
  // 语音触发词 -> miot_rpc 原始 JSON，按出现顺序匹配
  std::vector<std::pair<std::string, std::string>> miot_map;
};

struct AudioPreset {
  std::string input_device{"noop"};
  std::string output_device{"default"};
  int sample_rate{16000};
  int channels{1};
  int bits_per_sample{16};
  int buffer_size{1440};
  int period_size{360};
  float playback_gain{1.0f};
  bool enable_aec{true};
  bool kws_agc{true};
  // 静音门控默认关闭：阈值必须高于房间底噪才生效，而底噪又随环境变化，
  // 设高了会把小声呼叫的唤醒词一起丢掉，风险大于收益。需要时可在配置里开。
  bool kws_silence_gate{false};
};
using Audio = AudioPreset;

struct Wakeup {
  std::string say_hello{"在"};
  std::string keywords_file{"assets/keywords.txt"};
  std::string tokens_path{"assets/tokens.txt"};
  std::string encoder_path{"assets/encoder.onnx"};
  std::string decoder_path{"assets/decoder.onnx"};
  std::string joiner_path{"assets/joiner.onnx"};
};

struct BudgetPreset {
  int audio_chunk_ms{20};
  int input_queue_frames{64};
  int output_queue_frames{128};
  int reconnect_backoff_min_ms{300};
  int reconnect_backoff_max_ms{4000};
};

struct Config {
  std::string backend{"openspeech"};  // openspeech | ark
  Realtime realtime;
  Ark ark;
  Actions actions;
  AudioPreset audio;
  Wakeup wakeup;
  BudgetPreset budget;

  void normalize();
  void validate() const;
};

Config load(const std::string& path);

}  // namespace xiaoai_plus::config
