#include "unpack_threads.hpp"

#include "install_clock.hpp"
#include "panplay/trace.hpp"

#include <algorithm>
#include <mutex>
#include <string>

namespace panplay {
namespace {

using Clock = std::chrono::steady_clock;

constexpr unsigned kThreadsWithGame = 2;
constexpr std::chrono::milliseconds kProbeInterval{2000};

std::mutex mu;
std::chrono::milliseconds interval = kProbeInterval;
bool probed = false;
Clock::time_point probed_at;
std::string game;
unsigned last_threads = 0;

}  // namespace

unsigned unpack_threads(unsigned most) {
  if (most <= kThreadsWithGame) return most;
  std::lock_guard<std::mutex> lock(mu);
  const auto now = Clock::now();
  if (!probed || now - probed_at >= interval) {
    game = running_game();
    probed = true;
    probed_at = now;
  }
  const unsigned threads = game.empty() ? most : std::min(most, kThreadsWithGame);
  if (threads != last_threads) {
    last_threads = threads;
    log_info("解压用 " + std::to_string(threads) + " 个线程" +
             (game.empty() ? std::string() : "：主机上开着 " + game + "，把 CPU 让给游戏"));
  }
  return threads;
}

void set_unpack_threads_probe_interval_for_test(std::chrono::milliseconds value) {
  std::lock_guard<std::mutex> lock(mu);
  interval = value.count() < 0 ? kProbeInterval : value;
  probed = false;
}

}  // namespace panplay

extern "C" unsigned panplay_unpack_threads(unsigned most) { return panplay::unpack_threads(most); }
