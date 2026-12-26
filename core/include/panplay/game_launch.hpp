#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

// 主机上游戏启动的经过和 backport 的 fakelib（见 docs/adr/0008）、已安装游戏的 backport（见 docs/adr/0015）、
// 移植和自制游戏要用的 /data（见 docs/adr/0017）。
// 这里只放不依赖主机的部分，调系统的部分在 pc/src/ps5_game_watch.cpp、pc/src/ps5_nsfs.cpp。

namespace panplay {

// 游戏目录里要叠到沙盒系统库上的目录名：fakelib2 优先，其次 fakelib（同 ShadowMountPlus），都没有时为空。
std::string pick_fakelib(const std::filesystem::path& game_dir);

// 已安装游戏的 backport 目录：<root>/<ID>；没有时取 root 里名字以 <ID> 开头的目录中名字最小的（同 ShadowMountPlus）。
// 都没有时为空。
std::filesystem::path find_backport_dir(const std::filesystem::path& root, const std::string& title_id);

// param.json 是不是移植、自制游戏的：sdkVersion 和 requiredSystemSoftwareVersion 都写了，而且都是 0。
// 索尼工具打的正式游戏至少有一个不是 0（降级过的也是）。读不懂、缺一个都不算。
bool homebrew_param(const std::string& param_json);

// backport 散文件重定向进已安装游戏沙盒 /app0 的一条。
struct BackportRedirect {
  std::string from;
  std::string to;
  bool whole_dir = false;  // app0 里没有的目录整个叠进去（NSFS 的 overlay），否则是一个文件（plain）
};

constexpr std::size_t kMaxBackportRedirects = 256;

// 照 ShadowMountPlus 1.7 的 sm_pkg_backport.c 排出重定向：backport 里的文件一个一条；app0 里没有的目录整个一条；
// app0 里也有的目录往里走；根上的 fakelib、fakelib2 不算（它们叠到系统库上），符号链接跳过。
// 超过 kMaxBackportRedirects 条、超过 64 层、app0 里同名的不是目录、读不了时返回原因，计划作废；成功为空。
std::string plan_backport_redirects(const std::filesystem::path& backport, const std::filesystem::path& app0,
                                    std::vector<BackportRedirect>* out);

// 这个游戏沙盒里的系统库目录 <sandbox_root>/<ID>_NNN/<随机目录>/common/lib。
// 只认有 app0 的沙盒，不止一个时取编号最大的（同 BackPork）。找不到时返回空并写原因。
std::string sandbox_lib_dir(const std::filesystem::path& sandbox_root, const std::string& title_id, std::string* error);

// 一次启动的经过。时间都是 Unix 毫秒。
struct LaunchReport {
  std::string title_id;
  std::int64_t at = 0;            // 看到进程执行的时间
  std::int64_t pid = 0;           // 游戏进程
  std::string fakelib;            // 叠上去的目录名（fakelib、fakelib2），没有 backport 库时为空
  std::string fakelib_by;         // 谁挂的：panplay、ShadowMountPlus、Kraken Mount、BackPork
  std::string fakelib_error;      // 盘游挂的时候出的错
  std::int64_t mount_ms = -1;     // 从看到进程执行到叠好用了多久；进程执行前就叠好了为 0
  std::int64_t redirects = -1;    // 已安装游戏的 backport 散文件重定向了几条，不用重定向时为 -1
  std::string redirect_error;     // 重定向出的错
  std::string data_error;         // 没能把 /data 挂进沙盒的原因，挂上了、不用挂时为空
  std::int64_t exited_at = 0;     // 进程退出的时间，还在运行时为 0
};

// 盘游管的游戏（盘游注册的、带 backport 的已安装游戏、要挂 /data 的）每次启动的经过，只留每个游戏最近一次，存在内存里。线程安全。
class LaunchTracker {
 public:
  // 同一游戏退出后这么久之内又执行，算同一次启动（游戏自己换执行文件）。
  static constexpr std::int64_t kRestartMs = 5000;

  void exec(const std::string& title_id, std::int64_t pid, std::int64_t now_ms);
  void fakelib(std::int64_t pid, const std::string& dir, const std::string& by, const std::string& error,
               std::int64_t mount_ms);
  void redirected(std::int64_t pid, std::int64_t count, const std::string& error);
  void data_failed(std::int64_t pid, const std::string& error);
  void exited(std::int64_t pid, std::int64_t now_ms);
  std::optional<LaunchReport> last(const std::string& title_id) const;

 private:
  LaunchReport* by_pid(std::int64_t pid);

  mutable std::mutex mu_;
  std::map<std::string, LaunchReport> reports_;
};

LaunchTracker& game_launches();

std::string launch_report_json(const LaunchReport& report);

int run_game_launch_self_test();

}  // namespace panplay
