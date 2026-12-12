#include "app/app.hpp"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <thread>

#include "common/log.hpp"

#include "audio/kws_preprocess.hpp"
#include "wakeup/kws_zipformer.hpp"

namespace xiaoai_plus::app {

namespace {

const auto kLog = xiaoai_plus::GetLogger("app");

constexpr int kWakeupTimeoutSec = 20;
constexpr int kWelcomeResponseTimeoutSec = 20;
// 用户已开口但一直拿不到 ASR 结果/回答时的兜底超时（秒）
constexpr int kNoResponseTimeoutSec = 12;
// 已拿到 ASR 文本但模型一直没开口时的兜底超时（秒）
constexpr int kNoAnswerTimeoutSec = 15;
// 回答播完后等一小段再收会话，避免尾音被截断
constexpr int kTurnCloseDelayMs = 700;
constexpr float kKwsThreshold = 0.05f;
constexpr int kMinTriggerIntervalMs = 800;
// KWS 静音门控：单块 90 ms，连续 8 块（约 0.72 s）峰值低于阈值就停推理。
constexpr int kKwsSilencePeak = 8000;  // 实测环境底噪峰值约 5k~6k，取 8k 才真正能门住
constexpr int kKwsSilenceChunks = 10;

bool IsFarewellText(const std::string& text) {
  // 纯净版：关闭「说再见自动挂断」逻辑。
  // 原实现在 player 回调线程里调用 client_->FinishSession()，与网络线程
  // 并发关闭连接，实机在 OH2P 上稳定触发 SIGSEGV（进程直接消失、灯长亮）。
  // 保留函数签名，行为恒为 false，避免改动上层调用点。
  (void)text;
  return false;
}

struct EchoStats {
  double mic_rms{0.0};
  double ref_rms{0.0};
  double corr{0.0};
  double ratio{0.0};
  bool valid_ref{false};
};

EchoStats AnalyzeEcho(const std::vector<uint8_t>& mic_mono,
                      const std::vector<uint8_t>& reverse_ref) {
  EchoStats stats;
  if (mic_mono.empty() || reverse_ref.empty()) {
    return stats;
  }
  const size_t n = std::min(mic_mono.size(), reverse_ref.size()) / sizeof(int16_t);
  if (n == 0) {
    return stats;
  }

  const auto* mic = reinterpret_cast<const int16_t*>(mic_mono.data());
  const auto* ref = reinterpret_cast<const int16_t*>(reverse_ref.data());

  double mic_energy = 0.0;
  double ref_energy = 0.0;
  double cross = 0.0;
  for (size_t i = 0; i < n; ++i) {
    const double m = static_cast<double>(mic[i]);
    const double r = static_cast<double>(ref[i]);
    mic_energy += m * m;
    ref_energy += r * r;
    cross += m * r;
  }
  stats.mic_rms = std::sqrt(mic_energy / static_cast<double>(n));
  stats.ref_rms = std::sqrt(ref_energy / static_cast<double>(n));

  // Reference too weak, skip suppression.
  if (ref_energy < 1e7) {
    return stats;
  }
  stats.valid_ref = true;

  stats.corr = std::abs(cross) / std::sqrt((mic_energy + 1.0) * (ref_energy + 1.0));
  stats.ratio = std::sqrt((mic_energy + 1.0) / (ref_energy + 1.0));
  return stats;
}

void ScalePcmS16InPlace(std::vector<uint8_t>* pcm, float gain) {
  if (!pcm || pcm->empty() || pcm->size() % sizeof(int16_t) != 0) {
    return;
  }
  const float safe_gain = std::max(0.0f, gain);
  if (safe_gain >= 0.999f && safe_gain <= 1.001f) {
    return;
  }
  auto* samples = reinterpret_cast<int16_t*>(pcm->data());
  const size_t n = pcm->size() / sizeof(int16_t);
  for (size_t i = 0; i < n; ++i) {
    const float scaled = static_cast<float>(samples[i]) * safe_gain;
    const int32_t v = static_cast<int32_t>(std::round(scaled));
    samples[i] = static_cast<int16_t>(std::max(-32768, std::min(32767, v)));
  }
}

float ComputeUplinkGainWhileAiSpeaking(const EchoStats& stats) {
  // Keep full-duplex: never hard-mute uplink while AI is speaking.
  if (!stats.valid_ref) {
    return 0.30f;
  }

  // Echo-dominant: reference is strong, mic/reference ratio is low, and correlation is non-trivial.
  const bool echo_dominant =
      (stats.ref_rms > 1200.0 && stats.ratio < 0.55 && stats.corr > 0.06);

  // Far-field speech can be low-RMS; avoid near-field-only thresholds.
  // Treat low correlation or higher mic/reference ratio as near-end double-talk evidence.
  const bool has_near_end_speech = (stats.corr < 0.04 || stats.ratio > 0.70);

  if (echo_dominant) {
    // Echo-only: strong suppression; double-talk: allow more uplink for user speech.
    return has_near_end_speech ? 0.34f : 0.006f;
  }

  return has_near_end_speech ? 0.55f : 0.18f;
}

std::string TrimSpace(std::string s) {
  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

std::vector<std::string> LoadWakeupKeywords(const std::string& keywords_file) {
  std::ifstream in(keywords_file);
  if (!in.is_open()) {
    throw std::runtime_error("failed to open wakeup.keywords_file: " + keywords_file);
  }

  std::vector<std::string> keywords;
  std::string line;
  int lineno = 0;
  while (std::getline(in, line)) {
    ++lineno;
    line = TrimSpace(std::move(line));
    if (line.empty() || line.front() == '#' || line.front() == ';') {
      continue;
    }

    const auto at = line.rfind('@');
    if (at == std::string::npos) {
      throw std::runtime_error("invalid wakeup.keywords_file line " + std::to_string(lineno) +
                               ": missing '@' label");
    }
    auto keyword = TrimSpace(line.substr(at + 1));
    if (keyword.empty()) {
      throw std::runtime_error("invalid wakeup.keywords_file line " + std::to_string(lineno) +
                               ": empty keyword label");
    }
    keywords.push_back(std::move(keyword));
  }

  std::sort(keywords.begin(), keywords.end());
  keywords.erase(std::unique(keywords.begin(), keywords.end()), keywords.end());
  if (keywords.empty()) {
    throw std::runtime_error("wakeup.keywords_file has no valid keyword label: " +
                             keywords_file);
  }

  return keywords;
}

}  // namespace

App::App(config::Config cfg) : cfg_(std::move(cfg)) {
  // Keep runtime behavior aligned with open-xiaoai defaults.
  cfg_.audio.input_device = "noop";
  cfg_.audio.output_device = "notify";
  cfg_.audio.sample_rate = 16000;
  cfg_.audio.channels = 4;
  cfg_.audio.bits_per_sample = 32;  // Record S32_LE; PDM data is in lower 24 bits
  cfg_.audio.buffer_size = 1440;
  cfg_.audio.period_size = 360;

  recorder_ = std::make_unique<audio::ArecordRecorder>(cfg_.audio);

  // Player always outputs mono S16; recording uses 4-ch S32 for better KWS sensitivity.
  config::Audio player_audio = cfg_.audio;
  player_audio.channels = 1;
  player_audio.bits_per_sample = 16;
  player_ = std::make_unique<audio::AplayPlayer>(player_audio, cfg_.budget.output_queue_frames);

  // NS/AGC/AEC run on mono audio for uplink audio processing.
  if (cfg_.audio.enable_aec) {
    aec_ = std::make_unique<dsp::AecWebrtc>(cfg_.audio.sample_rate, 1);
  } else {
    kLog->warn("AEC disabled by config (debug only)");
  }

  wakeup::Hooks hooks;
  // 门控回 idle 的统一收尾：除 FinishSessionAndDisarm 主动调用外，
  // 门控自身超时（gate timeout -> idle）也会走到这里，此时必须关灯 + 关会话，
  // 否则会出现「灯保持 41 常亮、再喊也没反应」的假死观感。
  hooks.after_disarm = [this](const std::string& reason) {
    CancelWelcomeTimer();
    if (finishing_.exchange(false)) {
      return;  // 已有收尾流程在跑
    }
    kLog->info("post-disarm cleanup: {}", reason);
    if (kws_listener_) kws_listener_->ResetEngine();
    if (actions_) actions_->OnIdle();
    if (client_) {
      std::thread([this]() { client_->FinishSession(std::chrono::seconds(2)); }).detach();
    }
  };
  hooks.on_arm = [this](const std::string& reason) { OnArm(reason); };

  gate_ = std::make_unique<wakeup::Gate>(std::chrono::seconds(kWakeupTimeoutSec), hooks);

  auto wakeup_keywords = LoadWakeupKeywords(cfg_.wakeup.keywords_file);
  kLog->info("loaded {} wakeup keyword labels from '{}'", wakeup_keywords.size(),
             cfg_.wakeup.keywords_file);
  trigger_ = std::make_unique<wakeup::Trigger>(
      std::move(wakeup_keywords),
      [this](const std::string& keyword) {
        return gate_->TryWakeup(keyword);
      });

  auto kws_engine = std::make_shared<wakeup::ZipformerKwsEngine>(cfg_.wakeup);
  wakeup::LocalListener::Config kws_cfg;
  kws_cfg.gate = gate_.get();
  kws_cfg.trigger = trigger_.get();
  kws_cfg.kws_engine = std::move(kws_engine);
  kws_cfg.sample_rate = cfg_.audio.sample_rate;
  kws_cfg.channels = 1;  // KWS receives mono (downmixed from 4ch in OnInputAudio)
  kws_cfg.bit_depth = 16;  // KWS receives S16 after ConvertS32ToS16
  kws_cfg.min_trigger_interval_ms = kMinTriggerIntervalMs;
  kws_listener_ = std::make_unique<wakeup::LocalListener>(kws_cfg);

  realtime::Client::Callbacks callbacks;
  callbacks.on_audio = [this](const std::vector<uint8_t>& chunk) { OnAudio(chunk); };
  callbacks.on_set_ai_speaking = [this](bool speaking) { OnSetAiSpeaking(speaking); };
  callbacks.on_asr_final = [this](const std::string& text) { OnAsrFinal(text); };
  callbacks.on_user_activity = [this]() { OnUserActivity(); };
  callbacks.on_session_closed = [this](const std::string& reason) { OnSessionClosed(reason); };
  callbacks.on_chat_ended = [this]() { OnChatEnded(); };
  actions_ = std::make_unique<actions::Actions>(cfg_.actions);
  if (cfg_.backend == "ark") {
    kLog->info("realtime backend: ark ({} / {})", cfg_.ark.ws_url, cfg_.ark.model);
    client_ = std::make_unique<realtime::ArkClient>(cfg_, callbacks);
  } else {
    kLog->info("realtime backend: openspeech");
    client_ = std::make_unique<realtime::Client>(cfg_, callbacks);
  }

  player_->SetOnChunkPlayed([this](const std::vector<uint8_t>&) {
    OnPlaybackChunkPlayed();
  });
}

App::~App() { Stop(); }

bool App::Run() {
  // 启动即回到待机：灭灯 + 恢复原厂监听，避免上次异常退出留下静音状态
  if (actions_) actions_->OnIdle();
  kLog->info(
      cfg_.audio.input_device, cfg_.audio.sample_rate, cfg_.audio.channels,
      cfg_.audio.bits_per_sample, cfg_.audio.buffer_size, cfg_.audio.period_size,
      kKwsThreshold);

  {
    std::lock_guard<std::mutex> lock(state_mu_);
    lifecycle_ = Lifecycle::kRunning;
  }

  running_.store(true);

  if (!player_->Start()) {
    kLog->error("app start failed: player start");
    running_.store(false);
    return false;
  }
  if (!recorder_->Start([this](const std::vector<uint8_t>& chunk) { OnInputAudio(chunk); })) {
    kLog->error("app start failed: recorder start");
    running_.store(false);
    player_->Close();
    return false;
  }
  if (!client_->Start()) {
    kLog->error("app start failed: realtime client start");
    running_.store(false);
    recorder_->Stop();
    player_->Close();
    return false;
  }
  kLog->info("app components started");

  std::thread([]() {
    const int rc =
        std::system("/usr/sbin/tts_play.sh '程序已启动' >/dev/null 2>&1");
    if (rc != 0) {
      kLog->warn("startup tts command failed: rc={}", rc);
    }
  }).detach();

  {
    std::unique_lock<std::mutex> lock(run_mu_);
    run_cv_.wait(lock, [this]() { return !running_.load(); });
  }

  {
    std::lock_guard<std::mutex> lock(state_mu_);
    lifecycle_ = Lifecycle::kStopped;
  }
  return true;
}

void App::Stop() {
  if (stopping_.exchange(true)) {
    return;
  }
  kLog->info("app stopping");
  running_.store(false);
  run_cv_.notify_all();

  {
    std::lock_guard<std::mutex> lock(state_mu_);
    lifecycle_ = Lifecycle::kStopping;
  }

  CancelWelcomeTimer();
  if (gate_) gate_->Close();
  if (kws_listener_) kws_listener_->Close();
  if (client_) client_->Stop();
  if (recorder_) recorder_->Stop();
  if (player_) player_->Close();

  {
    std::lock_guard<std::mutex> lock(state_mu_);
    lifecycle_ = Lifecycle::kStopped;
  }
  kLog->info("app stopped");
}

Lifecycle App::State() const {
  std::lock_guard<std::mutex> lock(state_mu_);
  return lifecycle_;
}

void App::ConvertS32ToS16(const std::vector<uint8_t>& chunk, std::vector<uint8_t>* out) {
  if (!out) {
    return;
  }
  if (chunk.size() % sizeof(int32_t) != 0) {
    out->assign(chunk.begin(), chunk.end());
    return;
  }
  const size_t n = chunk.size() / sizeof(int32_t);
  const auto* in = reinterpret_cast<const int32_t*>(chunk.data());
  out->resize(n * sizeof(int16_t));
  auto* dst = reinterpret_cast<int16_t*>(out->data());
  for (size_t i = 0; i < n; ++i) {
    // A113 PDM outputs 24-bit data in the lower 24 bits of S32_LE.
    // Shift right by 8 to map correctly to S16 range.
    int32_t s = in[i] >> 8;
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    dst[i] = static_cast<int16_t>(s);
  }
}


void App::DownmixToMono(const std::vector<uint8_t>& chunk, int channels,
                        std::vector<uint8_t>* out) {
  if (!out) {
    return;
  }
  if (channels <= 1 || chunk.empty()) {
    out->assign(chunk.begin(), chunk.end());
    return;
  }
  const size_t stride = static_cast<size_t>(channels);
  if (chunk.size() % (sizeof(int16_t) * stride) != 0) {
    out->assign(chunk.begin(), chunk.end());
    return;
  }
  const auto* in = reinterpret_cast<const int16_t*>(chunk.data());
  const size_t n_frames = chunk.size() / (sizeof(int16_t) * stride);

  // Ch0-Ch2 are mics; Ch3 is playback reference on 4-ch capture.
  const int mic_channels = (channels == 4) ? 3 : std::max(1, channels);

  out->resize(n_frames * sizeof(int16_t));
  auto* dst = reinterpret_cast<int16_t*>(out->data());

  if (mic_channels < 2) {
    for (size_t i = 0; i < n_frames; ++i) {
      dst[i] = in[i * stride];
    }
    return;
  }

  // Delay-and-sum beamforming for 小爱音箱Pro 6-mic circular array.
  // Diameter 7.4cm → max inter-mic distance 7.4cm → max delay ≈ 3 samples at 16kHz.
  // Estimate per-channel delay relative to ch0 via cross-correlation, then align before summing.
  static constexpr int kMaxLag = 3;

  auto xcorr_lag = [&](int ch_a, int ch_b) -> int {
    int best_lag = 0;
    int64_t best = INT64_MIN;
    for (int lag = -kMaxLag; lag <= kMaxLag; ++lag) {
      const size_t t0 = static_cast<size_t>(std::max(0, -lag));
      const size_t t1 = n_frames - static_cast<size_t>(std::max(0, lag));
      int64_t s = 0;
      for (size_t t = t0; t < t1; ++t) {
        s += static_cast<int64_t>(in[t * stride + ch_a]) *
             static_cast<int64_t>(in[(static_cast<int>(t) + lag) * stride + ch_b]);
      }
      if (s > best) {
        best = s;
        best_lag = lag;
      }
    }
    return best_lag;
  };

  // lag_k: ch_k[t + lag_k] aligns with ch0[t].
  const int lag1 = xcorr_lag(0, 1);
  const int lag2 = (mic_channels >= 3) ? xcorr_lag(0, 2) : 0;

  const int n = static_cast<int>(n_frames);
  for (int t = 0; t < n; ++t) {
    int32_t sum = static_cast<int32_t>(in[t * stride]);
    const int t1 = std::max(0, std::min(n - 1, t + lag1));
    sum += static_cast<int32_t>(in[static_cast<size_t>(t1) * stride + 1]);
    if (mic_channels >= 3) {
      const int t2 = std::max(0, std::min(n - 1, t + lag2));
      sum += static_cast<int32_t>(in[static_cast<size_t>(t2) * stride + 2]);
    }
    dst[t] = static_cast<int16_t>(sum / mic_channels);
  }

}

void App::ExtractChannelS16(const std::vector<uint8_t>& chunk, int channels, int channel,
                            std::vector<uint8_t>* out) {
  if (!out) {
    return;
  }
  if (channels <= 1 || channel < 0 || channel >= channels) {
    out->clear();
    return;
  }
  const size_t stride = static_cast<size_t>(channels);
  if (chunk.size() % (sizeof(int16_t) * stride) != 0) {
    out->clear();
    return;
  }
  const auto* in = reinterpret_cast<const int16_t*>(chunk.data());
  const size_t n_frames = chunk.size() / (sizeof(int16_t) * stride);

  out->resize(n_frames * sizeof(int16_t));
  auto* dst = reinterpret_cast<int16_t*>(out->data());
  for (size_t i = 0; i < n_frames; ++i) {
    dst[i] = in[i * stride + static_cast<size_t>(channel)];
  }
}

void App::OnInputAudio(const std::vector<uint8_t>& chunk) {
  ConvertS32ToS16(chunk, &s16_buf_);
  // AEC uses one stable mic channel for better linear echo model fitting.
  if (cfg_.audio.channels >= 2) {
    ExtractChannelS16(s16_buf_, cfg_.audio.channels, 0, &capture_mono_buf_);
  } else {
    capture_mono_buf_.clear();
  }
  if (capture_mono_buf_.empty()) {
    DownmixToMono(s16_buf_, cfg_.audio.channels, &capture_mono_buf_);
  }
  DownmixToMono(s16_buf_, cfg_.audio.channels, &kws_mono_buf_);
  if (cfg_.audio.channels >= 4) {
    ExtractChannelS16(s16_buf_, cfg_.audio.channels, 3, &reverse_ref_buf_);
  } else {
    reverse_ref_buf_.clear();
  }
  EchoStats echo_stats;
  if (!reverse_ref_buf_.empty()) {
    echo_stats = AnalyzeEcho(capture_mono_buf_, reverse_ref_buf_);
  }
  if (aec_ && !reverse_ref_buf_.empty()) {
    aec_->AnalyzeReverseStream(reverse_ref_buf_.data(), reverse_ref_buf_.size());
  }
  // 静音门控：sherpa 流式推理在 4xA7 上很吃 CPU（load 长期 7~10），
  // 房间静音时仍逐帧解码会拖慢真实人声的响应、造成漏唤醒。
  // 这里用 AGC 之前的原始能量判断，连续约 0.7 s 无人声就跳过错帧推理；
  // 一旦重新出现能量，先 Reset 解码流再恢复，避免把静音段和话音拼在一起。
  int16_t kws_peak = 0;
  {
    const auto* p = reinterpret_cast<const int16_t*>(kws_mono_buf_.data());
    const size_t n_samples = kws_mono_buf_.size() / sizeof(int16_t);
    for (size_t i = 0; i < n_samples; ++i) {
      const auto v = static_cast<int16_t>(std::abs(p[i]) > 32767 ? 32767 : std::abs(p[i]));
      if (v > kws_peak) kws_peak = v;
    }
  }
  const bool silence_gate_on = cfg_.audio.kws_silence_gate;
  if (!silence_gate_on) {
    kws_was_silent_ = false;
    kws_silent_chunks_ = 0;
  }
  if (silence_gate_on && kws_peak < kKwsSilencePeak) {
    if (kws_silent_chunks_ < kKwsSilenceChunks) ++kws_silent_chunks_;
  } else {
    if (kws_was_silent_ && kws_listener_) {
      kws_listener_->ResetEngine();
      kLog->info("kws resume after silence ({} chunks skipped)", kws_silent_chunks_);
    }
    kws_silent_chunks_ = 0;
  }
  kws_was_silent_ = (kws_silent_chunks_ >= kKwsSilenceChunks);
  if (!kws_was_silent_) {
    if (cfg_.audio.kws_agc) {
      auto* kws_pcm = reinterpret_cast<int16_t*>(kws_mono_buf_.data());
      kws_agc_.Process(kws_pcm, kws_mono_buf_.size() / sizeof(int16_t));
    }
    if (kws_listener_) {
      kws_listener_->AcceptPcm(kws_mono_buf_);
    }
  }

  // 诊断心跳：每 5 秒记录一次采集是否在流动、单声道电平，用于判断卡死时采集链路是否中断
  {
    const auto now = std::chrono::steady_clock::now();
    if (last_audio_diag_.time_since_epoch().count() == 0 ||
        std::chrono::duration_cast<std::chrono::seconds>(now - last_audio_diag_).count() >= 5) {
      last_audio_diag_ = now;
      const size_t mono_samples = kws_mono_buf_.size() / sizeof(int16_t);
      double peak = 0.0;
      for (size_t i = 0; i < mono_samples; ++i) {
        const auto v = std::abs(reinterpret_cast<const int16_t*>(kws_mono_buf_.data())[i]);
        if (v > peak) peak = static_cast<double>(v);
      }
      kLog->info("audio heartbeat: chunk_bytes={} mono_samples={} peak={:.0f} mic_rms={:.0f}",
                 chunk.size(), mono_samples, peak, echo_stats.mic_rms);
    }
  }
  if (!gate_ || gate_->step() != wakeup::Step::kActive) {
    return;
  }
  if (client_) {
    bool ai_speaking = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      ai_speaking = is_ai_speaking_;
    }

    const std::vector<uint8_t>* api_audio = &capture_mono_buf_;
    std::vector<uint8_t> owned_audio;
    if (aec_) {
      auto processed = aec_->ProcessCaptureStream(capture_mono_buf_.data(), capture_mono_buf_.size());
      if (!processed.empty()) {
        owned_audio = std::move(processed);
        api_audio = &owned_audio;
      }
    }

    // Keep full-duplex uplink while suppressing self-playback leakage.
    if (ai_speaking) {
      const float gain = ComputeUplinkGainWhileAiSpeaking(echo_stats);
      if (gain < 0.999f) {
        if (api_audio == &capture_mono_buf_) {
          owned_audio = capture_mono_buf_;
          api_audio = &owned_audio;
        }
        ScalePcmS16InPlace(&owned_audio, gain);
      }
    }

    if (api_audio == &owned_audio) {
      client_->EnqueueAudio(std::move(owned_audio));
    } else {
      client_->EnqueueAudio(*api_audio);
    }
  }
}

void App::OnAudio(const std::vector<uint8_t>& chunk) {
  if (!player_) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    ++pending_playback_chunks_;
  }

  {
    const auto now = std::chrono::steady_clock::now();
    if (playback_bytes_logged_ == 0 ||
        std::chrono::duration_cast<std::chrono::milliseconds>(now - playback_log_ts_).count() > 500) {
      playback_log_ts_ = now;
      playback_bytes_logged_ += chunk.size();
      kLog->info("playback chunk: got {} bytes (session total {})", chunk.size(), playback_bytes_logged_);
    }
  }

  const float gain = cfg_.audio.playback_gain;
  const bool need_gain = !(gain >= 0.999f && gain <= 1.001f);

  bool played;
  if (need_gain) {
    std::vector<uint8_t> amplified = chunk;
    ScalePcmS16InPlace(&amplified, gain);
    played = player_->Play(amplified);
  } else {
    played = player_->Play(chunk);
  }

  if (!played) {
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (pending_playback_chunks_ > 0) {
        --pending_playback_chunks_;
      }
    }
    kLog->warn("player queue full, drop tts chunk: bytes={}", chunk.size());
    TryFinalizeFarewell();
  }
}

void App::OnPlaybackChunkPlayed() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (pending_playback_chunks_ > 0) {
      --pending_playback_chunks_;
    }
  }
  TryFinalizeFarewell();
  TryFinalizeTurn();
}

void App::OnSetAiSpeaking(bool is_speaking) {
  if (is_speaking) {
    // 模型已开口说话：欢迎超时不再生效，避免回答被 8s 计时中断
    CancelWelcomeTimer();
  }
  if (actions_) {
    if (is_speaking) {
      actions_->OnSpeak();
    } else {
      actions_->OnListen();
    }
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    is_ai_speaking_ = is_speaking;
    if (is_speaking && farewell_pending_) {
      farewell_tts_started_ = true;
    }
  }
  if (gate_) {
    gate_->SetAiSpeaking(is_speaking);
  }
  if (!is_speaking) {
    TryFinalizeFarewell();
    TryFinalizeTurn();
  }
}

void App::OnAsrFinal(const std::string& text) {
  kLog->info("asr final: {}", text);
  StartWelcomeTimer(kNoAnswerTimeoutSec, "no_answer_timeout");
  if (gate_ && gate_->step() == wakeup::Step::kActive) {
    gate_->RefreshTimeout();
  }
  if (IsFarewellText(text)) {
    std::lock_guard<std::mutex> lock(mu_);
    BeginFarewellStateLocked();
  }
  if (actions_) actions_->TryVoiceDispatch(text);
}

void App::OnUserActivity() {
  kLog->info("server speech_started");
  bool speaking = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    speaking = is_ai_speaking_;
  }
  if (!speaking && gate_ && gate_->step() == wakeup::Step::kActive) {
    StartWelcomeTimer(kNoResponseTimeoutSec, "no_response_timeout");
  }
  if (gate_ && gate_->step() == wakeup::Step::kActive) {
    gate_->RefreshTimeout();
  }

  bool should_interrupt = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    should_interrupt = is_ai_speaking_ || pending_playback_chunks_ > 0;
    if (should_interrupt) {
      is_ai_speaking_ = false;
      // User barge-in cancels pending auto-close on prior farewell turn.
      ResetFarewellStateLocked();
    }
  }
  if (!should_interrupt) {
    return;
  }

  kLog->info("barge-in detected: interrupt current playback");
  if (gate_) {
    gate_->SetAiSpeaking(false);
  }
  InterruptPlayback();
}

void App::OnSessionClosed(const std::string& reason) {
  if (stopping_.load()) {
    return;
  }
  kLog->info("session closed: {}", reason);
  CancelWelcomeTimer();
  {
    std::lock_guard<std::mutex> lock(mu_);
    ResetFarewellStateLocked();
  }
  if (gate_) {
    gate_->Disarm(reason);
  }
  if (actions_) actions_->OnIdle();
}

void App::OnChatEnded() {
  if (stopping_.load()) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (farewell_pending_) {
      farewell_chat_ended_ = true;
    } else {
      // 单轮模式：这一轮回答已结束，等音频播完就关会话回待机
      turn_done_pending_ = true;
    }
  }
  TryFinalizeFarewell();
  TryFinalizeTurn();
}

void App::TryFinalizeTurn() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (!turn_done_pending_) {
      return;
    }
    if (is_ai_speaking_ || pending_playback_chunks_ > 0) {
      return;
    }
    turn_done_pending_ = false;
  }
  kLog->info("turn done: closing session");
  // 稍等一会儿再收，避免最后一个音频块被截断
  std::thread([this]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(kTurnCloseDelayMs));
    FinishSessionAndDisarm("turn_done");
  }).detach();
}

void App::OnArm(const std::string& reason) {
  kLog->info("gate armed: {}", reason);
  if (actions_) actions_->OnListen();
  InterruptPlayback();

  {
    std::lock_guard<std::mutex> lock(mu_);
    ResetFarewellStateLocked();
    turn_done_pending_ = false;
  }

  if (!client_ || !gate_) {
    kLog->error("on_arm skipped: client/gate missing");
    return;
  }
  if (!client_->StartSession(std::chrono::seconds(12))) {
    kLog->error("start session failed");
    gate_->Disarm("session_start_failed");
    return;
  }
  if (!client_->SendSayHello()) {
    kLog->error("send say_hello failed");
    client_->FinishSession(std::chrono::seconds(2));
    gate_->Disarm("say_hello_failed");
    return;
  }
  StartWelcomeTimer(kWelcomeResponseTimeoutSec, "welcome_timeout");
}

void App::StartWelcomeTimer(int seconds, const char* reason) {
  CancelWelcomeTimer();
  const auto epoch = ++welcome_epoch_;
  const std::string why = reason ? reason : "welcome_timeout";
  {
    std::lock_guard<std::mutex> lock(welcome_mu_);
    welcome_cancelled_ = false;
  }

  std::thread timer([this, epoch, seconds, why]() {
    std::unique_lock<std::mutex> lock(welcome_mu_);
    const auto timeout = std::chrono::seconds(seconds);
    const bool cancelled = welcome_cv_.wait_for(lock, timeout, [this, epoch]() {
      return welcome_cancelled_ || !running_.load() || welcome_epoch_.load() != epoch;
    });
    if (cancelled) {
      return;
    }
    lock.unlock();
    FinishSessionAndDisarm(why);
  });
  std::lock_guard<std::mutex> lock(welcome_thread_mu_);
  welcome_thread_ = std::move(timer);
}

void App::CancelWelcomeTimer() {
  ++welcome_epoch_;
  {
    std::lock_guard<std::mutex> lock(welcome_mu_);
    welcome_cancelled_ = true;
  }
  welcome_cv_.notify_all();
  std::thread timer_to_join;
  {
    std::lock_guard<std::mutex> lock(welcome_thread_mu_);
    if (welcome_thread_.joinable() &&
        welcome_thread_.get_id() != std::this_thread::get_id()) {
      timer_to_join = std::move(welcome_thread_);
    }
  }
  if (timer_to_join.joinable()) {
    timer_to_join.join();
  }
}

void App::FinishSessionAndDisarm(const std::string& reason) {
  kLog->info("finish session and disarm: {}", reason);
  CancelWelcomeTimer();
  InterruptPlayback();
  {
    std::lock_guard<std::mutex> lock(mu_);
    ResetFarewellStateLocked();
    turn_done_pending_ = false;
  }
  // 顺序很重要：先把门控放回 idle、把灯关掉，再做可能阻塞的会话关闭。
  // 原实现先 FinishSession(2s) 再 Disarm，实测在 OH2P 上门控会一直卡在 active
  // 直到 60s 超时、灯也一直亮着（用户观感就是「灯长亮、再喊没反应」）。
  finishing_.store(true);
  if (gate_) {
    gate_->Disarm(reason);
  }
  if (actions_) {
    actions_->OnIdle();
  }
  if (client_) {
    // 会话关闭放到后台线程，避免网络回调与计时线程互等造成僵死。
    std::thread([this]() { client_->FinishSession(std::chrono::seconds(2)); }).detach();
  }
}

void App::TryFinalizeFarewell() {
  bool should_close = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (farewell_pending_ && farewell_tts_started_ &&
        !is_ai_speaking_ &&
        pending_playback_chunks_ == 0) {
      should_close = true;
      ResetFarewellStateLocked();
    }
  }

  if (!should_close) {
    return;
  }

  kLog->info("farewell close: playback drained, closing session");
  CancelWelcomeTimer();
  if (client_) client_->FinishSession(std::chrono::seconds(4));
  if (gate_) gate_->Disarm("bye");
}

void App::ResetFarewellStateLocked() {
  farewell_pending_ = false;
  farewell_chat_ended_ = false;
  farewell_tts_started_ = false;
}

void App::BeginFarewellStateLocked() {
  farewell_pending_ = true;
  farewell_chat_ended_ = false;
  farewell_tts_started_ = false;
}

void App::InterruptPlayback() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    pending_playback_chunks_ = 0;
  }
  if (player_) {
    player_->Interrupt();
  }
  // 纯净版不再调用 mphelper pause：ubus/mphelper 在 OH2P 上偶发无响应，
  // std::system 会阻塞网络回调线程，导致整条会话收尾卡死（灯长亮、再喊无响应）。
  if (actions_) actions_->OnListen();
}

}  // namespace xiaoai_plus::app
