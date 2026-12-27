#pragma once

#include "panplay/sink.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace panplay {

// 安装线程的时间花在哪。开关文件包括建目录、新建和关闭文件、记进度、搬文件这些文件操作；
// 列网盘目录、算叠放顺序之类的记作其他。
enum class InstallPhase { other, download, decode, write, files };

// 同一时刻只记一项：进入新的一项时上一项暂停，离开时接着记，各项加起来就是安装用的总时间。
// 构造时绑定到当前线程，别的线程（预读的下载线程等）进出 PhaseScope 不记。
// 打开详细日志时每 10 秒记一行这段时间的占比，连同读入解出速度、CPU、缺页、内存，见 ADR 0001「诊断日志」。
class InstallClock {
 public:
  InstallClock();
  ~InstallClock();
  InstallClock(const InstallClock&) = delete;
  InstallClock& operator=(const InstallClock&) = delete;

  // 安装结束时的一行总账。一直没开始解压（比如已经装好、读目录就失败）时为空。
  std::string summary(const std::string& name, const std::string& outcome);
  // 写盘交给另一个线程时调用：安装线程上的「写入」「开关文件」只剩排队和等队列腾地方的时间，
  // 总账改用 busy_ms（写盘线程实际忙了多少毫秒）说写盘多快，不再按排队时间算写入速度、每个文件多久。
  void watch_write_behind(std::function<double()> busy_ms) { write_behind_ = std::move(busy_ms); }

  // 当前线程正在计时的安装写出了多少字节、新建了一个文件。没有在计时时什么也不做。
  static void note_written(std::size_t bytes);
  static void note_opened();
  // 解压器从预读（或直接从网盘）读到了多少字节压缩数据。
  static void note_read(std::size_t bytes);
  // 一次写调用用了多久，记下每 10 秒里最长的一次：系统回写跟不上时个别写调用会卡很久。
  static void note_write_time(double ms);
  // 正在解压的这层压缩包要多大的字典（字节），ZIP 这类不用大字典的记 0。
  static void note_dictionary(std::uint64_t bytes);

  // 给界面看，可以从别的线程调用。slow 是最近 10 秒安装主要卡在哪：download 等下载、decode 解压、
  // memory 解压在等内存换页（字典比系统给的内存大）、write 写盘，分不出或还没满 10 秒时为空。
  std::string slow() const;
  std::uint64_t dictionary() const { return dictionary_.load(std::memory_order_relaxed); }

 private:
  friend class PhaseScope;
  using Clock = std::chrono::steady_clock;
  static constexpr int kPhases = 5;
  struct Tally {
    double ms[kPhases] = {};
    // 解压里有多少是在等内存换页（那 10 秒每秒要读盘的缺页过百），只记在总账上。
    double paging_ms = 0;
    std::int64_t written = 0;
    int opened = 0;
    std::int64_t read = 0;
    double longest_write_ms = 0;
  };
  // 取不到的项为 -1。
  struct Usage {
    double process_cpu = -1;
    double thread_cpu = -1;
    long long faults = -1;
    long long hard_faults = -1;
    long long preempted = -1;
    long long yielded = -1;
  };

  static Usage usage_now();
  InstallPhase switch_to(InstallPhase phase);
  void charge(Clock::time_point now);
  std::string window_details(Clock::time_point now) const;
  int window_slow(bool paging) const;
  bool close_window(Clock::time_point now);

  InstallClock* outer_;
  InstallPhase current_ = InstallPhase::other;
  Clock::time_point since_;
  Clock::time_point window_at_;
  Usage start_usage_;
  Usage window_usage_;
  Tally total_;
  Tally window_;
  bool extracted_ = false;
  // 装的时候主机上在运行游戏的时间（按 10 秒一段取样）和是哪几个游戏。
  double game_ms_ = 0;
  std::vector<std::string> games_;
  std::uint64_t largest_dictionary_ = 0;
  // 开始时已经丢掉过多少字典旧内容，总账里只算这次安装的。
  std::uint64_t start_discarded_ = 0;
  std::function<double()> write_behind_;
  std::atomic<std::uint64_t> dictionary_{0};
  std::atomic<int> slow_{0};
};

// 在这个作用域里的时间记到 phase 上，离开时换回原来那项。
class PhaseScope {
 public:
  explicit PhaseScope(InstallPhase phase);
  ~PhaseScope();
  PhaseScope(const PhaseScope&) = delete;
  PhaseScope& operator=(const PhaseScope&) = delete;

 private:
  InstallClock* clock_;
  InstallPhase previous_ = InstallPhase::other;
};

// 主机上正在运行的游戏的 Title ID（问 set_running_game_probe 设的函数），没有或没设时为空。
std::string running_game();

// 包一层 sink：写数据记作写入，其余操作（连同新建、关闭文件）记作开关文件。
std::unique_ptr<InstallSink> timed_sink(InstallSink& inner);

}  // namespace panplay
