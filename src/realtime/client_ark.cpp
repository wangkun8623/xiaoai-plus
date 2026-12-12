#include "realtime/client_ark.hpp"

#include <cstdio>
#include <cstring>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <system_error>
#include <thread>

#include <nlohmann/json.hpp>

#include "common/log.hpp"

namespace xiaoai_plus::realtime {

namespace {

const auto kLog = xiaoai_plus::GetLogger("ark");

const char kB64Chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const std::vector<uint8_t>& in) {
  std::string out;
  out.reserve(((in.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 2 < in.size()) {
    const uint32_t v = (static_cast<uint32_t>(in[i]) << 16) |
                       (static_cast<uint32_t>(in[i + 1]) << 8) | in[i + 2];
    out.push_back(kB64Chars[(v >> 18) & 0x3F]);
    out.push_back(kB64Chars[(v >> 12) & 0x3F]);
    out.push_back(kB64Chars[(v >> 6) & 0x3F]);
    out.push_back(kB64Chars[v & 0x3F]);
    i += 3;
  }
  const size_t rest = in.size() - i;
  if (rest == 1) {
    const uint32_t v = static_cast<uint32_t>(in[i]) << 16;
    out.push_back(kB64Chars[(v >> 18) & 0x3F]);
    out.push_back(kB64Chars[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rest == 2) {
    const uint32_t v = (static_cast<uint32_t>(in[i]) << 16) |
                       (static_cast<uint32_t>(in[i + 1]) << 8);
    out.push_back(kB64Chars[(v >> 18) & 0x3F]);
    out.push_back(kB64Chars[(v >> 12) & 0x3F]);
    out.push_back(kB64Chars[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

int B64Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

std::vector<uint8_t> Base64Decode(const std::string& in) {
  std::vector<uint8_t> out;
  out.reserve(in.size() * 3 / 4);
  uint32_t acc = 0;
  int bits = 0;
  for (char c : in) {
    const int v = B64Value(c);
    if (v < 0) continue;
    acc = (acc << 6) | static_cast<uint32_t>(v);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
    }
  }
  return out;
}

// PCM16 单声道线性重采样：服务端 24k 输出 → 本地播放 16k。
std::vector<uint8_t> ResamplePcm16(const std::vector<uint8_t>& in, int from_rate, int to_rate) {
  if (in.size() < 4 || from_rate == to_rate || from_rate <= 0 || to_rate <= 0) {
    return in;
  }
  const size_t in_frames = in.size() / 2;
  if (in_frames < 2) {
    return in;
  }
  const size_t out_frames = static_cast<size_t>(std::llround(
      static_cast<double>(in_frames) * static_cast<double>(to_rate) / from_rate));
  std::vector<uint8_t> out(out_frames * 2);
  const int16_t* src = reinterpret_cast<const int16_t*>(in.data());
  int16_t* dst = reinterpret_cast<int16_t*>(out.data());
  const double step = static_cast<double>(from_rate) / static_cast<double>(to_rate);
  for (size_t i = 0; i < out_frames; ++i) {
    const double pos = static_cast<double>(i) * step;
    const size_t idx = static_cast<size_t>(pos);
    const double frac = pos - static_cast<double>(idx);
    const int16_t a = src[std::min(idx, in_frames - 1)];
    const int16_t b = src[std::min(idx + 1, in_frames - 1)];
    dst[i] = static_cast<int16_t>(std::lround(a + (b - a) * frac));
  }
  return out;
}


// ---------------------------------------------------------------------------
// Opus/Ogg 下行解码
// 实测：duplex 端点的 TTS 一律返回 Ogg Opus（24kHz），无论 output_audio_format
// 传 pcm16 / pcm / s16le 都一样。直接把这坨字节当 PCM 喂 aplay = 无声/杂音，
// 这就是“灯亮但不出声”的根因。设备自带 libopus.so.0，用 dlopen 动态调用即可，
// 不必引入编译期依赖。
// ---------------------------------------------------------------------------
namespace {

extern "C" {
struct OpusDecoder;
OpusDecoder* opus_decoder_create(int32_t fs, int channels, int* error);
int opus_decode(OpusDecoder* st, const unsigned char* data, int32_t len, int16_t* pcm,
                int frame_size, int decode_fec);
void opus_decoder_destroy(OpusDecoder* st);
}

class OggOpusDecoder {
 public:
  ~OggOpusDecoder() { Reset(); }

  void Reset() {
    if (dec_) opus_decoder_destroy(dec_);
    dec_ = nullptr;
    channels_ = 0;
    buf_.clear();
    packet_.clear();
  }

  // 喂入任意切分的 Ogg 字节流，返回本次解出的 48k 单声道 PCM16
  std::vector<uint8_t> Feed(const std::vector<uint8_t>& data) {
    {
      // 调试用：把下行 Ogg 原始流落盘，便于离线核对解码丢失
      static std::FILE* dump = nullptr;
      static size_t dumped = 0;
      if (!dump) dump = std::fopen("/tmp/down.ogg", "wb");
      if (dump && dumped < (4u << 20)) {
        std::fwrite(data.data(), 1, data.size(), dump);
        std::fflush(dump);
        dumped += data.size();
      }
    }
    buf_.insert(buf_.end(), data.begin(), data.end());
    pcm48_.clear();
    size_t guard = 0;
    while (guard++ < 512) {
      if (buf_.size() < 27) break;
      if (!(buf_[0] == 'O' && buf_[1] == 'g' && buf_[2] == 'g' && buf_[3] == 'S')) {
        const auto pos = FindMagic();
        if (pos == std::string::npos) {
          buf_.clear();
          break;
        }
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(pos));
        continue;
      }
      const int nsegs = buf_[26];
      if (buf_.size() < static_cast<size_t>(27 + nsegs)) break;
      size_t payload = 0;
      for (int i = 0; i < nsegs; ++i) payload += buf_[27 + i];
      const size_t total = 27 + nsegs + payload;
      if (buf_.size() < total) break;
      const uint8_t* seg = buf_.data() + 27;
      const uint8_t* body = buf_.data() + 27 + nsegs;
      size_t off = 0;
      for (int i = 0; i < nsegs; ++i) {
        const int len = seg[i];
        packet_.insert(packet_.end(), body + off, body + off + len);
        off += len;
        if (len < 255) {
          HandlePacket();
          packet_.clear();
        }
      }
      buf_.erase(buf_.begin(), buf_.begin() + static_cast<long>(total));
    }
    return pcm48_;
  }

 private:
  size_t FindMagic() const {
    if (buf_.size() < 4) return std::string::npos;
    for (size_t i = 1; i + 3 < buf_.size(); ++i) {
      if (buf_[i] == 'O' && buf_[i + 1] == 'g' && buf_[i + 2] == 'g' && buf_[i + 3] == 'S') return i;
    }
    return std::string::npos;
  }

  void HandlePacket() {
    if (packet_.size() >= 8 && std::memcmp(packet_.data(), "OpusHead", 8) == 0) {
      channels_ = packet_.size() >= 10 ? packet_[9] : 1;
      if (channels_ < 1) channels_ = 1;
      int err = 0;
      if (dec_) opus_decoder_destroy(dec_);
      dec_ = opus_decoder_create(48000, channels_, &err);
      kLog->info("opus decoder ready: channels={} err={}", channels_, err);
      return;
    }
    if (packet_.size() >= 8 && std::memcmp(packet_.data(), "OpusTags", 8) == 0) {
      return;
    }
    if (!dec_ || packet_.empty()) {
      ++packets_skipped_;
      return;
    }
    int16_t frame[5760 * 2];
    ++packets_;
    const int n = opus_decode(dec_, packet_.data(), static_cast<int32_t>(packet_.size()), frame,
                              5760, 0);
    if (n <= 0) {
      ++packets_failed_;
      return;
    }
    decoded_samples_ += n;
    const size_t bytes = static_cast<size_t>(n) * channels_ * sizeof(int16_t);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(frame);
    if (channels_ == 1) {
      pcm48_.insert(pcm48_.end(), p, p + bytes);
    } else {
      // 双声道折叠成单声道
      for (int i = 0; i < n; ++i) {
        int32_t mix = 0;
        for (int c = 0; c < channels_; ++c) mix += frame[i * channels_ + c];
        const int16_t v = static_cast<int16_t>(mix / channels_);
        const uint8_t* vp = reinterpret_cast<const uint8_t*>(&v);
        pcm48_.insert(pcm48_.end(), vp, vp + sizeof(v));
      }
    }
  }

  OpusDecoder* dec_ = nullptr;
  long long packets_{0};
  long long packets_failed_{0};
  long long packets_skipped_{0};
  int channels_ = 0;
  std::vector<uint8_t> buf_;
  std::vector<uint8_t> packet_;
  std::vector<uint8_t> pcm48_;

 public:
  bool Initialized() const { return dec_ != nullptr; }

  std::string Stats() const {
    return "packets=" + std::to_string(packets_) + " failed=" + std::to_string(packets_failed_) +
           " skipped=" + std::to_string(packets_skipped_) +
           " samples48k=" + std::to_string(decoded_samples_);
  }

  void ResetStats() { packets_ = packets_failed_ = packets_skipped_ = 0; decoded_samples_ = 0; }

  long long decoded_samples_ = 0;
};

OggOpusDecoder g_opus_decoder;

}  // namespace

bool AsBool(const nlohmann::json& v) { return v.is_boolean() && v.get<bool>(); }

std::string AsString(const nlohmann::json& v) { return v.is_string() ? v.get<std::string>() : ""; }

}  // namespace

ArkClient::ArkClient(config::Config cfg, Callbacks callbacks)
    : cfg_(std::move(cfg)), callbacks_(std::move(callbacks)) {}

ArkClient::~ArkClient() { Stop(); }

std::string ArkClient::NextEventId() {
  return "evt-" + std::to_string(++event_seq_);
}

std::string ArkClient::EndpointUrl() const {
  std::string url = cfg_.ark.ws_url;
  if (url.empty()) {
    url = "wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue";
  }
  if (cfg_.ark.model_in_query && !cfg_.ark.model.empty() &&
      url.find("model=") == std::string::npos) {
    url += (url.find('?') == std::string::npos ? "?" : "&");
    url += "model=" + cfg_.ark.model;
  }
  return url;
}

bool ArkClient::Start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true)) {
    return true;
  }

  sender_thread_ = std::thread([this]() {
    while (running_.load()) {
      std::vector<uint8_t> chunk;
      {
        std::unique_lock<std::mutex> lock(audio_mu_);
        audio_cv_.wait(lock, [this]() { return !running_.load() || !audio_queue_.empty(); });
        if (!running_.load()) {
          break;
        }
        chunk = std::move(audio_queue_.front());
        audio_queue_.pop_front();
      }
      {
        std::lock_guard<std::mutex> lock(conn_mu_);
        if (!ws_open_ || !session_ready_) {
          continue;
        }
      }
      nlohmann::json ev = {
          {"event_id", NextEventId()},
          {"type", "input_audio_buffer.append"},
          {"audio", Base64Encode(chunk)},
      };
      if (!Send(ev)) {
        kLog->warn("append audio failed, chunk dropped");
      }
    }
  });

  return true;
}

void ArkClient::Stop() {
  if (!running_.exchange(false)) {
    return;
  }
  audio_cv_.notify_all();
  conn_cv_.notify_all();
  CloseConnection();
  if (sender_thread_.joinable()) {
    sender_thread_.join();
  }
}

bool ArkClient::Send(const nlohmann::json& event) {
  std::lock_guard<std::mutex> lock(write_mu_);
  ix::WebSocket* ws = nullptr;
  {
    std::lock_guard<std::mutex> conn_lock(conn_mu_);
    if (!ws_) {
      return false;
    }
    ws = ws_.get();
  }
  try {
    const std::string text = event.dump();
    return ws->send(text).success;
  } catch (const std::exception& e) {
    kLog->warn("send failed: {}", e.what());
    return false;
  }
}

bool ArkClient::EnsureConnection(std::chrono::milliseconds timeout) {
  {
    std::lock_guard<std::mutex> lock(conn_mu_);
    if (ws_ && ws_open_) {
      return true;
    }
  }
  CloseConnection();
  return OpenConnection(timeout);
}

bool ArkClient::OpenConnection(std::chrono::milliseconds timeout) {
  const std::string url = EndpointUrl();
  kLog->info("connecting to {}", url);

  auto ws = std::make_unique<ix::WebSocket>();
  ws->setUrl(url);
  if (cfg_.ark.auth_mode == "bearer") {
    ws->setExtraHeaders({{"Authorization", "Bearer " + cfg_.ark.api_key},
                         {"Content-Type", "application/json"}});
  } else {
    // 豆包语音新版控制台用 X-Api-Key
    ws->setExtraHeaders({{"X-Api-Key", cfg_.ark.api_key},
                         {"Content-Type", "application/json"}});
  }

  ix::SocketTLSOptions tls;
  tls.caFile = "NONE";
  ws->setTLSOptions(tls);

  ws->setOnMessageCallback([this](const ix::WebSocketMessagePtr& msg) {
    if (msg->type == ix::WebSocketMessageType::Open) {
      {
        std::lock_guard<std::mutex> lock(conn_mu_);
        ws_open_ = true;
      }
      conn_cv_.notify_all();
      kLog->info("websocket open");
      return;
    }

    if (msg->type == ix::WebSocketMessageType::Close ||
        msg->type == ix::WebSocketMessageType::Error) {
      if (msg->type == ix::WebSocketMessageType::Error) {
        kLog->warn("ws error: {} (http={})", msg->errorInfo.reason, msg->errorInfo.http_status);
      }
      bool had_session = false;
      {
        std::lock_guard<std::mutex> lock(conn_mu_);
        ws_open_ = false;
        had_session = session_ready_;
        session_ready_ = false;
      }
      conn_cv_.notify_all();
      if (had_session && callbacks_.on_session_closed) {
        callbacks_.on_session_closed("connection_lost");
      }
      return;
    }

    if (msg->type == ix::WebSocketMessageType::Message) {
      if (msg->binary) {
        kLog->warn("unexpected binary frame ({} bytes), ignored", msg->str.size());
        return;
      }
      OnTextMessage(msg->str);
    }
  });

  {
    std::lock_guard<std::mutex> lock(conn_mu_);
    ws_open_ = false;
    ws_ = std::move(ws);
  }

  {
    std::lock_guard<std::mutex> lock(write_mu_);
    // 保证 ws_ 已就位，避免发送线程空指针
  }

  ix::WebSocket* raw = nullptr;
  {
    std::lock_guard<std::mutex> lock(conn_mu_);
    raw = ws_.get();
  }
  raw->start();

  std::unique_lock<std::mutex> lock(conn_mu_);
  const auto wait_timeout = std::min(timeout, std::chrono::milliseconds(8000));
  if (!conn_cv_.wait_for(lock, wait_timeout, [this] { return ws_open_; })) {
    lock.unlock();
    kLog->error("websocket open timeout");
    CloseConnection();
    return false;
  }
  return true;
}

void ArkClient::CloseConnection() {
  std::unique_ptr<ix::WebSocket> ws;
  {
    std::lock_guard<std::mutex> lock(conn_mu_);
    ws_open_ = false;
    session_ready_ = false;
    session_id_.clear();
    ws = std::move(ws_);
  }
  if (ws) {
    try {
      ws->stop();
    } catch (...) {
      kLog->warn("ws stop failed");
    }
  }
}

bool ArkClient::StartSession(std::chrono::milliseconds timeout) {
  {
    std::lock_guard<std::mutex> lock(conn_mu_);
    if (session_ready_) {
      return true;
    }
  }

  if (!running_.load()) {
    return false;
  }

  const auto deadline = std::chrono::steady_clock::now() + timeout;
  auto remaining = [&deadline]() {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) return std::chrono::milliseconds{0};
    return std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
  };

  for (int attempt = 0; attempt < 2 && running_.load(); ++attempt) {
    const auto connect_timeout = remaining();
    if (connect_timeout.count() <= 0) {
      return false;
    }
    if (!EnsureConnection(connect_timeout)) {
      kLog->error("start session failed: connection not ready");
      return false;
    }

    // 实测：服务端只认扁平格式字段；嵌套 audio.input/output 会被忽略，
    // 表现为 response.done 但既无文本也无音频（“灯亮不出声”）。
    nlohmann::json session = {
        {"model", cfg_.ark.model},
        {"modalities", {"text", "audio"}},
        {"input_audio_format", "pcm16"},
        {"output_audio_format", "pcm16"},
        {"turn_detection",
         {{"type", "server_vad"}, {"silence_duration_ms", 800}}},
    };
    if (!cfg_.ark.voice.empty()) {
      session["voice"] = cfg_.ark.voice;
    }
    if (cfg_.ark.enable_input_transcription) {
      session["transcription"] = {{"enabled", true}};
    }
    std::string instructions = cfg_.ark.instructions;
    if (instructions.empty()) {
      instructions = cfg_.ark.system_role;
      if (!cfg_.ark.speaking_style.empty()) {
        instructions += "\n" + cfg_.ark.speaking_style;
      }
    }
    if (!instructions.empty()) {
      session["instructions"] = instructions;
    }

    const nlohmann::json create_event = {
        {"event_id", NextEventId()},
        {"type", "session.create"},
        {"session", session},
    };
    if (!Send(create_event)) {
      kLog->error("start session failed: send session.create failed");
      CloseConnection();
      continue;
    }

    std::unique_lock<std::mutex> lock(conn_mu_);
    const auto wait_timeout = remaining();
    if (wait_timeout.count() <= 0) {
      return false;
    }
    const bool ok = conn_cv_.wait_for(lock, wait_timeout, [this] { return session_ready_ || !ws_open_; });
    if (!ok || !session_ready_) {
      lock.unlock();
      kLog->error("start session failed: no session.created before timeout");
      CloseConnection();
      continue;
    }
    kLog->info("session ready: sid={}", session_id_);
    return true;
  }
  return false;
}

bool ArkClient::FinishSession(std::chrono::milliseconds timeout) {
  bool had = false;
  {
    std::lock_guard<std::mutex> lock(conn_mu_);
    had = session_ready_;
  }
  if (!had) {
    CloseConnection();
    return true;
  }

  Send(nlohmann::json{{"event_id", NextEventId()}, {"type", "session.close"}});

  {
    std::unique_lock<std::mutex> lock(conn_mu_);
    conn_cv_.wait_for(lock, std::min(timeout, std::chrono::milliseconds(1500)),
                      [this] { return session_ready_ == false; });
  }
  CloseConnection();
  if (callbacks_.on_session_closed) {
    callbacks_.on_session_closed("session_finished");
  }
  return true;
}

bool ArkClient::EnqueueAudio(const std::vector<uint8_t>& chunk) {
  if (chunk.empty()) return true;
  std::lock_guard<std::mutex> lock(audio_mu_);
  if (static_cast<int>(audio_queue_.size()) >= cfg_.budget.input_queue_frames) {
    return false;
  }
  audio_queue_.emplace_back(chunk);
  audio_cv_.notify_one();
  return true;
}

bool ArkClient::EnqueueAudio(std::vector<uint8_t>&& chunk) {
  if (chunk.empty()) return true;
  std::lock_guard<std::mutex> lock(audio_mu_);
  if (static_cast<int>(audio_queue_.size()) >= cfg_.budget.input_queue_frames) {
    return false;
  }
  audio_queue_.push_back(std::move(chunk));
  audio_cv_.notify_one();
  return true;
}

bool ArkClient::SendSayHello() {
  if (cfg_.wakeup.say_hello.empty()) {
    return true;
  }
  // Seeduplex（duplex）不接受 response.create；主动开口走 conversation.item.create(input_text)，
  // 服务端会自行生成语音回复。
  nlohmann::json ev = {
      {"event_id", NextEventId()},
      {"type", "conversation.item.create"},
      {"item", {{"type", "input_text"}, {"text", "在吗"}}},
  };
  if (!Send(ev)) {
    kLog->warn("say hello failed");
    return false;
  }
  return true;
}

void ArkClient::OnTextMessage(const std::string& text) {
  nlohmann::json ev;
  try {
    ev = nlohmann::json::parse(text);
  } catch (const std::exception& e) {
    kLog->warn("bad json frame: {}", e.what());
    return;
  }
  HandleEvent(ev);
}

void ArkClient::HandleEvent(const nlohmann::json& ev) {
  const std::string type = AsString(ev.value("type", nlohmann::json()));
  if (type.empty()) {
    return;
  }

  if (type == "session.created" || type == "session.updated") {
    {
      std::lock_guard<std::mutex> lock(conn_mu_);
      session_ready_ = true;
      if (ev.contains("session") && ev["session"].contains("id")) {
        session_id_ = AsString(ev["session"]["id"]);
      }
    }
    conn_cv_.notify_all();
    kLog->info("{} ok", type);
    return;
  }

  if (type == "response.created") {
    kLog->info("ark event: response.created");
  }
  if (type == "response.output_audio.started") {
    kLog->info("ark event: response.output_audio.started");
  }
  if (type == "response.output_text.delta") {
    // 文本增量很密集，只统计不逐条打印
  }
  if (type == "response.created" || type == "response.output_audio.started") {
    if (callbacks_.on_set_ai_speaking) callbacks_.on_set_ai_speaking(true);
    return;
  }

  if (type == "response.output_audio.delta") {
    const std::string b64 = AsString(ev.value("delta", nlohmann::json()));
    output_audio_bytes_ += b64.size();
    output_audio_chunks_ += 1;
    OnOutputAudio(b64);
    return;
  }

  if (type == "response.output_audio.done" || type == "response.audio.done") {
    kLog->info("ark audio done: chunks={} b64_bytes={} {}", output_audio_chunks_, output_audio_bytes_,
               g_opus_decoder.Stats());
    g_opus_decoder.ResetStats();
    output_audio_chunks_ = 0;
    output_audio_bytes_ = 0;
    if (callbacks_.on_set_ai_speaking) callbacks_.on_set_ai_speaking(false);
    return;
  }

  if (type == "response.done") {
    kLog->info("ark event: response.done (audio chunks={} b64_bytes={})", output_audio_chunks_, output_audio_bytes_);
    if (callbacks_.on_set_ai_speaking) callbacks_.on_set_ai_speaking(false);
    if (callbacks_.on_chat_ended) callbacks_.on_chat_ended();
    return;
  }

  if (type == "conversation.item.input_audio_transcription.completed") {
    std::string transcript = AsString(ev.value("text", nlohmann::json()));
    if (transcript.empty()) {
      transcript = AsString(ev.value("transcript", nlohmann::json()));
    }
    if (!transcript.empty() && callbacks_.on_asr_final) {
      callbacks_.on_asr_final(transcript);
    }
    return;
  }

  if (type == "input_audio_buffer.speech_started") {
    if (callbacks_.on_user_activity) callbacks_.on_user_activity();
    return;
  }

  if (type == "error") {
    std::string message = "unknown";
    if (ev.contains("error")) {
      message = ev["error"].dump();
    }
    kLog->warn("server error: {}", message);
    return;
  }

  // 其余事件（transcription delta、speech_stopped 等）不参与控制逻辑
}

void ArkClient::OnOutputAudio(const std::string& base64_pcm) {
  if (base64_pcm.empty()) {
    return;
  }
  auto raw = Base64Decode(base64_pcm);
  if (raw.empty()) {
    return;
  }
  // duplex 的 TTS 固定返回 Ogg Opus，先解码成 48k PCM16 再降采样到本地播放率。
  bool is_ogg = raw.size() >= 4 && raw[0] == 'O' && raw[1] == 'g' && raw[2] == 'g' && raw[3] == 'S';
  std::vector<uint8_t> pcm;
  if (is_ogg || !g_opus_decoder.Initialized()) {
    pcm = g_opus_decoder.Feed(raw);
    if (pcm.empty()) {
      return;
    }
    pcm = ResamplePcm16(pcm, 48000, cfg_.audio.sample_rate);
  } else {
    pcm = raw;
    if (cfg_.ark.output_sample_rate > 0 &&
        cfg_.ark.output_sample_rate != cfg_.audio.sample_rate) {
      pcm = ResamplePcm16(pcm, cfg_.ark.output_sample_rate, cfg_.audio.sample_rate);
    }
  }
  if (!pcm.empty() && callbacks_.on_audio) {
    callbacks_.on_audio(pcm);
  }
}

}  // namespace xiaoai_plus::realtime