#include "install_clock.hpp"

#include "big_memory.hpp"
#include "panplay/install.hpp"
#include "panplay/trace.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <functional>
#include <mutex>
#include <thread>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/resource.h>
#include <sys/time.h>
#endif

namespace panplay {
namespace {

thread_local InstallClock* bound = nullptr;

constexpr const char* kPhaseNames[] = {"其他", "等下载", "解压", "写入", "开关文件"};
constexpr InstallPhase kReportOrder[] = {InstallPhase::download, InstallPhase::decode, InstallPhase::write,
                                         InstallPhase::files, InstallPhase::other};

std::string seconds_text(double ms) {
  const double seconds = ms / 1000;
  const long long whole = static_cast<long long>(seconds);
  char text[48];
  if (seconds < 60) {
    std::snprintf(text, sizeof(text), "%.1f 秒", seconds);
  } else if (seconds < 3600) {
    std::snprintf(text, sizeof(text), "%lld 分 %lld 秒", whole / 60, whole % 60);
  } else {
    std::snprintf(text, sizeof(text), "%lld 小时 %lld 分", whole / 3600, whole % 3600 / 60);
  }
  return text;
}

std::string bytes_text(std::int64_t bytes) {
  char text[32];
  if (bytes >= (1ll << 30)) {
    std::snprintf(text, sizeof(text), "%.1f GB", static_cast<double>(bytes) / (1ll << 30));
  } else if (bytes >= (1 << 20)) {
    std::snprintf(text, sizeof(text), "%lld MB", static_cast<long long>(bytes >> 20));
  } else {
    std::snprintf(text, sizeof(text), "%lld KB", static_cast<long long>((bytes + 1023) >> 10));
  }
  return text;
}

// 整个进程（连同下载线程、解压线程）用掉的 CPU 时间。
double process_cpu_seconds() {
#if defined(_WIN32)
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return -1;
  const auto ticks = [](const FILETIME& time) {
    return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
  };
  return static_cast<double>(ticks(kernel) + ticks(user)) / 1e7;
#else
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) return -1;
  const auto seconds = [](const timeval& time) { return static_cast<double>(time.tv_sec) + time.tv_usec / 1e6; };
  return seconds(usage.ru_utime) + seconds(usage.ru_stime);
#endif
}

// 当前线程用掉的 CPU 时间。安装线程上跑的是解压（UnRAR 另有解码线程）、写盘。
double thread_cpu_seconds() {
#if defined(_WIN32)
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return -1;
  const auto ticks = [](const FILETIME& time) {
    return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
  };
  return static_cast<double>(ticks(kernel) + ticks(user)) / 1e7;
#else
  timespec now{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now) != 0) return -1;
  return static_cast<double>(now.tv_sec) + now.tv_nsec / 1e9;
#endif
}

std::mutex game_probe_mu;
std::function<std::string()> game_probe;

std::string running_game() {
  std::function<std::string()> probe;
  {
    std::lock_guard<std::mutex> lock(game_probe_mu);
    probe = game_probe;
  }
  return probe ? probe() : std::string();
}

int online_cpus() {
  const unsigned count = std::thread::hardware_concurrency();
  return static_cast<int>(count);
}

std::string rate_text(std::int64_t bytes, double ms) {
  const double rate = static_cast<double>(bytes) / (1 << 20) / (ms / 1000);
  char text[32];
  std::snprintf(text, sizeof(text), rate < 10 ? "%.1f MB/s" : "%.0f MB/s", rate);
  return text;
}

}  // namespace

void set_running_game_probe(std::function<std::string()> probe) {
  std::lock_guard<std::mutex> lock(game_probe_mu);
  game_probe = std::move(probe);
}

InstallClock::InstallClock() : outer_(bound), since_(Clock::now()), window_at_(since_) {
  start_usage_ = window_usage_ = usage_now();
  start_discarded_ = big_memory_discarded();
  bound = this;
}

InstallClock::Usage InstallClock::usage_now() {
  Usage usage;
  usage.process_cpu = process_cpu_seconds();
  usage.thread_cpu = thread_cpu_seconds();
#if !defined(_WIN32)
  rusage self{};
  if (getrusage(RUSAGE_SELF, &self) == 0) {
    usage.faults = static_cast<long long>(self.ru_minflt) + self.ru_majflt;
    usage.hard_faults = self.ru_majflt;
  }
#if defined(RUSAGE_THREAD)
  rusage mine{};
  if (getrusage(RUSAGE_THREAD, &mine) == 0) {
    usage.preempted = mine.ru_nivcsw;
    usage.yielded = mine.ru_nvcsw;
  }
#endif
#endif
  return usage;
}

InstallClock::~InstallClock() { bound = outer_; }

void InstallClock::note_written(std::size_t bytes) {
  if (bound == nullptr) return;
  bound->total_.written += static_cast<std::int64_t>(bytes);
  bound->window_.written += static_cast<std::int64_t>(bytes);
}

void InstallClock::note_opened() {
  if (bound == nullptr) return;
  ++bound->total_.opened;
  ++bound->window_.opened;
}

void InstallClock::note_read(std::size_t bytes) {
  if (bound == nullptr) return;
  bound->total_.read += static_cast<std::int64_t>(bytes);
  bound->window_.read += static_cast<std::int64_t>(bytes);
}

void InstallClock::note_write_time(double ms) {
  if (bound == nullptr) return;
  bound->total_.longest_write_ms = std::max(bound->total_.longest_write_ms, ms);
  bound->window_.longest_write_ms = std::max(bound->window_.longest_write_ms, ms);
}

void InstallClock::note_dictionary(std::uint64_t bytes) {
  if (bound == nullptr) return;
  bound->dictionary_.store(bytes, std::memory_order_relaxed);
  bound->largest_dictionary_ = std::max(bound->largest_dictionary_, bytes);
}

void InstallClock::charge(Clock::time_point now) {
  const double ms = std::chrono::duration<double, std::milli>(now - since_).count();
  total_.ms[static_cast<int>(current_)] += ms;
  window_.ms[static_cast<int>(current_)] += ms;
  since_ = now;
}

namespace {

// 各项的占比，durations 时再带上各项用了多久。写入带上写了多少、写入时多快，开关文件带上新建了几个文件。
// disk_ms 不小于 0 表示写盘在另一个线程：写入只是排队，不算写入速度、每个文件多久，有 disk_ms 时改说写盘线程忙了多久。
template <class Tally>
std::string describe(const Tally& tally, double all_ms, bool durations, double disk_ms) {
  const bool behind = disk_ms >= 0;
  std::string text;
  for (const InstallPhase phase : kReportOrder) {
    const int index = static_cast<int>(phase);
    const double ms = tally.ms[index];
    const long percent = all_ms > 0 ? std::lround(ms * 100 / all_ms) : 0;
    if (phase == InstallPhase::other && percent < 1) continue;
    std::string extra = durations ? seconds_text(ms) : "";
    const auto add = [&](const std::string& part) { extra += (extra.empty() ? "" : "，") + part; };
    if (phase == InstallPhase::decode && durations && tally.paging_ms >= 1000) {
      add("其中等内存换页 " + seconds_text(tally.paging_ms));
    }
    if (phase == InstallPhase::write && tally.written > 0) {
      add("写了 " + bytes_text(tally.written));
      if (!behind && ms >= 50) add("写入时 " + rate_text(tally.written, ms));
      if (behind && disk_ms >= 50) add("写盘线程忙了 " + seconds_text(disk_ms) + "，平均 " + rate_text(tally.written, disk_ms));
    }
    if (phase == InstallPhase::files && tally.opened > 0) {
      add("新建 " + std::to_string(tally.opened) + " 个文件");
      if (durations && !behind) add("平均每个 " + std::to_string(std::lround(ms / tally.opened)) + " ms");
    }
    text += (text.empty() ? "" : "，") + std::string(kPhaseNames[index]) + " " + std::to_string(percent) + "%" +
            (extra.empty() ? "" : "（" + extra + "）");
  }
  return text;
}

template <class Tally>
double sum_ms(const Tally& tally) {
  double all = 0;
  for (const double ms : tally.ms) all += ms;
  return all;
}

}  // namespace

InstallPhase InstallClock::switch_to(InstallPhase phase) {
  const auto now = Clock::now();
  charge(now);
  const InstallPhase previous = current_;
  current_ = phase;
  if (phase == InstallPhase::decode) extracted_ = true;
  if (now - window_at_ >= std::chrono::seconds(10)) {
    const bool paging = close_window(now);
    if (extracted_) slow_.store(window_slow(paging), std::memory_order_relaxed);
    if (extracted_ && log_enabled(LogLevel::debug)) {
      const double all = sum_ms(window_);
      log_line(LogLevel::debug,
               "安装耗时（最近 " + seconds_text(all) + "）：" + describe(window_, all, false, write_behind_ ? 0 : -1) + window_details(now));
    }
    window_ = {};
    window_at_ = now;
    window_usage_ = usage_now();
  }
  return previous;
}

// 解压慢时分清是在算（安装线程 CPU 接近 1 核）、在等内存（缺页多）、还是被系统抢走了 CPU（被抢走次数多）。
std::string InstallClock::window_details(Clock::time_point now) const {
  const double wall_ms = std::chrono::duration<double, std::milli>(now - window_at_).count();
  if (wall_ms <= 0) return "";
  std::string text = "；读入压缩数据 " + rate_text(window_.read, wall_ms) + "，解出 " + rate_text(window_.written, wall_ms);
  char part[160];
  if (window_.longest_write_ms > 0) {
    std::snprintf(part, sizeof(part), "，单次写最长 %.0f ms", window_.longest_write_ms);
    text += part;
  }
  const Usage now_usage = usage_now();
  if (window_usage_.process_cpu >= 0 && now_usage.process_cpu >= 0) {
    std::snprintf(part, sizeof(part), "；整个盘游占 %.2f 核", (now_usage.process_cpu - window_usage_.process_cpu) * 1000 / wall_ms);
    text += part;
    if (window_usage_.thread_cpu >= 0 && now_usage.thread_cpu >= 0) {
      std::snprintf(part, sizeof(part), "，安装线程占 %.2f 核", (now_usage.thread_cpu - window_usage_.thread_cpu) * 1000 / wall_ms);
      text += part;
    }
  }
  if (window_usage_.faults >= 0 && now_usage.faults >= 0) {
    text += "；缺页 " + std::to_string(now_usage.faults - window_usage_.faults) + " 次（要读盘 " +
            std::to_string(now_usage.hard_faults - window_usage_.hard_faults) + " 次）";
  }
  if (window_usage_.preempted >= 0 && now_usage.preempted >= 0) {
    text += "，安装线程被抢走 CPU " + std::to_string(now_usage.preempted - window_usage_.preempted) + " 次、自己等待 " +
            std::to_string(now_usage.yielded - window_usage_.yielded) + " 次";
  }
  if (const std::string memory = memory_summary(); !memory.empty()) text += "；" + memory;
  return text;
}

namespace {
constexpr const char* kSlowNames[] = {"", "download", "decode", "memory", "write"};
// 大字典被系统换出到硬盘后，解出每一页都要先读回来：PS5 上换页时每秒 1000 多次，平时接近 0。
constexpr double kSwappingFaultsPerSecond = 100;
}  // namespace

// 哪一项占了这段时间一半以上就算卡在哪。解压时缺页要读盘的次数多，是在等内存换页而不是算不过来。
int InstallClock::window_slow(bool paging) const {
  const double all = sum_ms(window_);
  if (all <= 0) return 0;
  const auto share = [&](InstallPhase phase) { return window_.ms[static_cast<int>(phase)] / all; };
  if (share(InstallPhase::download) >= 0.5) return 1;
  if (share(InstallPhase::decode) >= 0.5) return paging ? 3 : 2;
  if (share(InstallPhase::write) + share(InstallPhase::files) >= 0.5) return 4;
  return 0;
}

// 一段（约 10 秒）结束：这段每秒要读盘的缺页过百时，解压的时间记作等内存换页；主机上在运行游戏时记下整段时间。
// 返回这段是不是在换页。
bool InstallClock::close_window(Clock::time_point now) {
  const double seconds = std::chrono::duration<double>(now - window_at_).count();
  if (seconds <= 0) return false;
  const long long hard = usage_now().hard_faults;
  const bool paging = window_usage_.hard_faults >= 0 && hard >= 0 &&
                      static_cast<double>(hard - window_usage_.hard_faults) / seconds >= kSwappingFaultsPerSecond;
  if (paging) total_.paging_ms += window_.ms[static_cast<int>(InstallPhase::decode)];
  if (const std::string game = running_game(); !game.empty()) {
    game_ms_ += seconds * 1000;
    if (std::find(games_.begin(), games_.end(), game) == games_.end()) games_.push_back(game);
  }
  return paging;
}

std::string InstallClock::slow() const { return kSlowNames[slow_.load(std::memory_order_relaxed)]; }

std::string InstallClock::summary(const std::string& name, const std::string& outcome) {
  const auto now = Clock::now();
  charge(now);
  if (!extracted_) return "";
  close_window(now);
  const double all = sum_ms(total_);
  InstallPhase most = InstallPhase::download;
  for (const InstallPhase phase : kReportOrder) {
    if (total_.ms[static_cast<int>(phase)] > total_.ms[static_cast<int>(most)]) most = phase;
  }
  // 解压的时间大半在等换页时，慢的不是 CPU，是字典放不下、被系统换到了硬盘。
  const bool paging = most == InstallPhase::decode && total_.paging_ms * 2 > total_.ms[static_cast<int>(InstallPhase::decode)];
  std::string context;
  if (largest_dictionary_ > 0) {
    context += "；字典 " + bytes_text(static_cast<std::int64_t>(largest_dictionary_));
    if (const std::uint64_t dropped = big_memory_discarded() - start_discarded_; dropped > 0) {
      context += "（用不到的旧内容覆盖前丢掉 " + bytes_text(static_cast<std::int64_t>(dropped)) + "）";
    }
  }
  if (game_ms_ > 0 && all > 0) {
    std::string titles;
    for (const std::string& game : games_) titles += (titles.empty() ? "" : "、") + game;
    context += "；装的时候主机上在运行 " + titles + "，占 " + std::to_string(std::lround(std::min(100.0, game_ms_ * 100 / all))) +
               "% 的时间";
  }
  // 安装线程的 CPU 时间远少于解压加写入的时间，说明线程在等（等 UnRAR 的解码线程、等主机分 CPU、等换页），不是算不过来。
  std::string cpu;
  const Usage usage = usage_now();
  if (const double used = usage.process_cpu - start_usage_.process_cpu;
      start_usage_.process_cpu >= 0 && usage.process_cpu >= 0 && all > 0 && used >= 0) {
    char text[160];
    std::snprintf(text, sizeof(text), "；整个盘游平均占 %.2f 个 CPU 核（共 %d 核）", used * 1000 / all, online_cpus());
    cpu = text;
    if (const double mine = usage.thread_cpu - start_usage_.thread_cpu;
        start_usage_.thread_cpu >= 0 && usage.thread_cpu >= 0 && mine >= 0) {
      const double busy_ms = total_.ms[static_cast<int>(InstallPhase::decode)] + total_.ms[static_cast<int>(InstallPhase::write)];
      std::snprintf(text, sizeof(text), "，安装线程用了 CPU %s（解压加写入共 %s）", seconds_text(mine * 1000).c_str(),
                    seconds_text(busy_ms).c_str());
      cpu += text;
    }
    if (start_usage_.faults >= 0 && usage.faults >= 0) {
      cpu += "，缺页 " + std::to_string(usage.faults - start_usage_.faults) + " 次";
      if (start_usage_.hard_faults >= 0 && usage.hard_faults >= 0) {
        cpu += "（要读盘 " + std::to_string(usage.hard_faults - start_usage_.hard_faults) + " 次）";
      }
    }
  }
  return "安装耗时 " + name + "（" + outcome + "）：共 " + seconds_text(all) + "，" + describe(total_, all, true, write_behind_ ? write_behind_() : -1) +
         "；时间大多花在" + (paging ? std::string("等内存换页") : kPhaseNames[static_cast<int>(most)]) + context + cpu;
}

PhaseScope::PhaseScope(InstallPhase phase) : clock_(bound) {
  if (clock_ != nullptr) previous_ = clock_->switch_to(phase);
}

PhaseScope::~PhaseScope() {
  if (clock_ != nullptr) clock_->switch_to(previous_);
}

namespace {

class TimedWriter final : public FileWriter {
 public:
  explicit TimedWriter(std::unique_ptr<FileWriter> inner) : inner_(std::move(inner)) {}
  ~TimedWriter() override {
    PhaseScope scope(InstallPhase::files);
    inner_.reset();
  }

  std::string write(const std::uint8_t* data, std::size_t size) override {
    PhaseScope scope(InstallPhase::write);
    const auto started = std::chrono::steady_clock::now();
    std::string error = inner_->write(data, size);
    InstallClock::note_write_time(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
    if (error.empty()) InstallClock::note_written(size);
    return error;
  }

  std::string finish() override {
    PhaseScope scope(InstallPhase::files);
    return inner_->finish();
  }

 private:
  std::unique_ptr<FileWriter> inner_;
};

class TimedSink final : public InstallSink {
 public:
  explicit TimedSink(InstallSink& inner) : inner_(inner) {}

  std::unique_ptr<FileWriter> open_writer(const std::string& path, std::int64_t size, std::string* error) override {
    PhaseScope scope(InstallPhase::files);
    auto writer = inner_.open_writer(path, size, error);
    if (!writer) return writer;
    InstallClock::note_opened();
    return std::make_unique<TimedWriter>(std::move(writer));
  }
  std::string ensure_dir(const std::string& path) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.ensure_dir(path);
  }
  std::int64_t file_size(const std::string& path, std::string* error) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.file_size(path, error);
  }
  std::string store(const std::string& path, const std::uint8_t* data, std::size_t size) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.store(path, data, size);
  }
  std::string append(const std::string& path, const std::uint8_t* data, std::size_t size) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.append(path, data, size);
  }
  std::string rename_path(const std::string& from, const std::string& to) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.rename_path(from, to);
  }
  std::string read_file(const std::string& path, std::vector<std::uint8_t>* out, std::size_t max_bytes) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.read_file(path, out, max_bytes);
  }
  std::vector<std::string> list_children(const std::string& path, std::string* error) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.list_children(path, error);
  }
  std::string remove_file(const std::string& path) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.remove_file(path);
  }
  std::string remove_dir(const std::string& path) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.remove_dir(path);
  }
  std::string remove_tree(const std::string& path) override {
    PhaseScope scope(InstallPhase::files);
    return inner_.remove_tree(path);
  }

 private:
  InstallSink& inner_;
};

}  // namespace

std::unique_ptr<InstallSink> timed_sink(InstallSink& inner) { return std::make_unique<TimedSink>(inner); }

}  // namespace panplay
