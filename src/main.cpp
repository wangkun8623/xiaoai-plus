#include <algorithm>
#include <csignal>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include <atomic>
#include <chrono>
#include <exception>
#include <iostream>
#include <string>
#include <thread>

#include "common/log.hpp"

#include "app/app.hpp"
#include "audio/kws_preprocess.hpp"
#include "config/config.hpp"
#include "wakeup/kws_zipformer.hpp"

namespace {

// ---- 离线唤醒自测：把一段 16 kHz 单声道 WAV 直接灌进 AGC + KWS，不需要喇叭和麦克风。
// 用途：远端（不在音箱旁边）验证唤醒引擎是否真的能识别唤醒词，并给出实时因子 RTF。
std::vector<int16_t> LoadWavPcm16(const std::string& path, int* sample_rate) {
  std::ifstream f(path, std::ios::binary);
  if (!f) throw std::runtime_error("selftest: cannot open " + path);
  std::vector<char> buf((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  if (buf.size() < 44 || std::string(buf.data(), 4) != "RIFF") {
    throw std::runtime_error("selftest: not a RIFF wav");
  }
  size_t pos = 12;
  int rate = 0;
  int channels = 0;
  int bits = 0;
  const char* data_ptr = nullptr;
  size_t data_len = 0;
  while (pos + 8 <= buf.size()) {
    std::string id(buf.data() + pos, 4);
    uint32_t sz = 0;
    std::memcpy(&sz, buf.data() + pos + 4, 4);
    const size_t body = pos + 8;
    if (id == "fmt " && body + 16 <= buf.size()) {
      // fmt 块体：0:audio_format 2:channels 4:sample_rate 8:byte_rate 12:block_align 14:bits
      uint16_t ch16 = 0, bits16 = 0;
      std::memcpy(&rate, buf.data() + body + 4, 4);
      std::memcpy(&ch16, buf.data() + body + 2, 2);
      std::memcpy(&bits16, buf.data() + body + 14, 2);
      channels = ch16;
      bits = bits16;
    } else if (id == "data") {
      data_ptr = buf.data() + body;
      data_len = std::min<size_t>(sz, buf.size() - body);
      break;
    }
    pos = body + sz + (sz & 1);
  }
  if (!data_ptr || channels != 1 || bits != 16) {
    throw std::runtime_error("selftest: need mono 16-bit wav");
  }
  if (sample_rate) *sample_rate = rate;
  std::vector<int16_t> out(data_len / 2);
  std::memcpy(out.data(), data_ptr, out.size() * 2);
  return out;
}

int RunKwsSelfTest(const xiaoai_plus::config::Config& cfg, const std::string& wav) {
  std::cerr << "selftest: begin wav=" << wav << std::endl;
  int rate = 0;
  auto pcm = LoadWavPcm16(wav, &rate);
  std::cerr << "selftest: loaded samples=" << pcm.size() << " rate=" << rate << std::endl;
  // 设备上的录音素材多为 48 kHz，这里做整数倍抽取（箱式滤波）降到 16 kHz，
  // 免去在音箱上装 ffmpeg。抽取后 0~8 kHz 保留，足够 KWS 使用。
  const int want = cfg.audio.sample_rate;
  if (rate != want) {
    if (rate % want != 0 || rate <= 0) {
      std::cerr << "selftest: unsupported wav rate " << rate << std::endl;
      return 2;
    }
    const int factor = rate / want;
    std::vector<int16_t> down(pcm.size() / factor);
    for (size_t i = 0; i + factor <= pcm.size(); i += factor) {
      int32_t acc = 0;
      for (int k = 0; k < factor; ++k) acc += pcm[i + k];
      down[i / factor] = static_cast<int16_t>(acc / factor);
    }
    std::cerr << "selftest: resampled " << rate << " -> " << want << " Hz (x1/" << factor << ")"
              << std::endl;
    pcm.swap(down);
    rate = want;
  }
  xiaoai_plus::audio::KwsAgc agc;
  std::cerr << "selftest: creating engine" << std::endl;
  xiaoai_plus::wakeup::ZipformerKwsEngine engine(cfg.wakeup);
  std::cerr << "selftest: engine ready" << std::endl;
  const size_t total = pcm.size();
  const int16_t* p = pcm.data();
  const auto t0 = std::chrono::steady_clock::now();
  const size_t chunk = 1440;  // 90 ms
  int hits = 0;
  for (size_t off = 0; off < total; off += chunk) {
    const size_t n = std::min(chunk, total - off);
    std::vector<int16_t> frame(p + off, p + off + n);
    if (cfg.audio.kws_agc) agc.Process(frame.data(), frame.size());
    auto hit = engine.AcceptPcm16(reinterpret_cast<const uint8_t*>(frame.data()),
                                  frame.size() * sizeof(int16_t), rate, 1, 16);
    if (hit.has_value()) {
      ++hits;
      std::cerr << "selftest: HIT '" << hit->keyword << "' at " << (off * 1000 / rate) << " ms"
                << std::endl;
      break;
    }
  }
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
  const long audio_ms = static_cast<long>(total * 1000 / rate);
  std::cerr << "selftest: audio_ms=" << audio_ms << " decode_ms=" << ms
            << " rtf=" << (audio_ms > 0 ? static_cast<double>(ms) / audio_ms : 0.0)
            << " hits=" << hits << std::endl;
  return hits > 0 ? 0 : 3;
}

volatile std::sig_atomic_t g_stop_requested = 0;

void SignalHandler(int) {
  g_stop_requested = 1;
}
}  // namespace

int main(int argc, char** argv) {
  std::string config_path;
  std::string selftest_wav;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "-c" && i + 1 < argc) {
      config_path = argv[++i];
    } else if (arg == "--kws-selftest" && i + 1 < argc) {
      selftest_wav = argv[++i];
    }
  }

  try {
    auto cfg = xiaoai_plus::config::load(config_path);
    if (!selftest_wav.empty()) {
      return RunKwsSelfTest(cfg, selftest_wav);
    }
    xiaoai_plus::app::App app(cfg);
    g_stop_requested = 0;
    std::atomic<bool> watcher_done{false};

    std::signal(SIGINT, SignalHandler);
    std::signal(SIGTERM, SignalHandler);

    std::thread signal_watcher([&app, &watcher_done]() {
      while (!watcher_done.load()) {
        if (g_stop_requested) {
          app.Stop();
          return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
    });

    bool run_ok = false;
    try {
      run_ok = app.Run();
    } catch (...) {
      app.Stop();
      watcher_done.store(true);
      if (signal_watcher.joinable()) {
        signal_watcher.join();
      }
      throw;
    }

    watcher_done.store(true);
    if (signal_watcher.joinable()) {
      signal_watcher.join();
    }
    if (!run_ok) {
      std::cerr << "app stopped with error" << std::endl;
      return 1;
    }
    return 0;
  } catch (const std::exception& e) {
    std::cerr << "startup failed: " << e.what() << std::endl;
    return 1;
  }
}
