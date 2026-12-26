#if defined(PANPLAY_PS5)

#include "ps5_game_watch.hpp"

#include "panplay/game_launch.hpp"
#include "panplay/trace.hpp"
#include "ps5_appinst.hpp"
#include "ps5_notify.hpp"
#include "ps5_nsfs.hpp"
#include "ps5_titles.hpp"

#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

constexpr const char* kSandboxRoot = "/mnt/sandbox";
constexpr const char* kBackportsRoot = "/data/homebrew/backports";
constexpr const char* kAppMetaRoot = "/user/appmeta";
// 挂进移植、自制游戏沙盒的目录（见 docs/adr/0017）。
constexpr const char* kDataDir = "/data";
// 进程刚执行时 AppInfo 里可能还没有 Title ID（同 ShadowMountPlus），隔一会儿再查。
constexpr auto kAppInfoRetry = std::chrono::milliseconds(20);
constexpr auto kAppInfoGiveUp = std::chrono::seconds(3);
constexpr auto kUnmountRetry = std::chrono::milliseconds(500);
constexpr auto kUnmountGiveUp = std::chrono::seconds(30);
// 游戏退出后沙盒里还挂着 /data，系统清理沙盒会卡住（Kraken Mount 记的后果是主机断电）：卸得勤一些，
// 过了 kUnmountGiveUp 也不放弃，改成隔 kStuckRetry 再试。
constexpr auto kDataUnmountRetry = std::chrono::milliseconds(50);
constexpr auto kStuckRetry = std::chrono::seconds(5);
// 挂着 /data 的游戏隔这么久看一眼进程还在不在，免得漏了退出事件没人卸。
constexpr auto kAliveCheck = std::chrono::seconds(2);
// 沙盒一出现就每毫秒看一次系统库目录、/app0 挂好没有，最多这么久；之后每 10 毫秒看一次，直到游戏进程执行，
// 沙盒出现 11 秒还没有进程就不等了（同 Kraken Mount）。
constexpr auto kReadyPoll = std::chrono::milliseconds(1);
constexpr auto kReadyWait = std::chrono::seconds(3);
constexpr auto kSettlePoll = std::chrono::milliseconds(10);
constexpr auto kNoExecGiveUp = std::chrono::seconds(11);
// 监视不了沙盒目录时隔这么久列一次。
constexpr auto kSandboxPoll = std::chrono::milliseconds(250);

struct AppInfo {
  std::uint32_t app_id;
  std::uint64_t unknown1;
  char title_id[14];
  char unknown2[0x3c];
};
using GetAppInfo = int (*)(int, AppInfo*);
GetAppInfo get_app_info = nullptr;

struct PendingExec {
  Clock::time_point seen;
};

// 一个游戏沙盒（/mnt/sandbox/<ID>_NNN）里盘游要做、做了的事。
struct Sandbox {
  std::string name;
  std::string title_id;
  Clock::time_point seen;
  Clock::time_point exec_seen;
  int pid = 0;  // 游戏进程，还没执行时为 0
  std::vector<int> earlier;  // 游戏换新进程之前的进程，可能还在运行
  bool abandoned = false;    // 出现 11 秒还没有游戏进程，不等了
  bool managed = false;
  // 不是盘游注册的游戏：等 /app0 挂好最终那个，才知道叠哪个 fakelib、是不是明文 fPKG。
  bool app0_wait = false;
  bool app0_ready = false;
  std::string backport;  // /data/homebrew/backports 里这个游戏的目录，没有时为空

  std::string fakelib_by;
  std::string fakelib_kind;
  std::string fakelib_from;
  bool fakelib_settled = false;  // 叠好了、叠失败了、确定不用叠、交给了别人
  std::string lib_dir;           // 叠在哪里，没叠上时为空
  std::string fakelib_error;
  long long mount_ms = -1;

  std::string redirect_by;
  bool redirect_settled = true;
  bool redirected = false;  // 调过 redirect_backport，退出时要撤
  int redirects = -1;
  std::string redirect_error;

  bool data_wanted = false;  // 移植、自制游戏，由盘游把 /data 挂进沙盒
  bool data_settled = true;  // 挂好了、挂失败了、系统已经挂了、不用挂
  std::string data_dir;      // 挂在哪里，没挂上、不归盘游卸时为空
  std::string data_from;     // 挂上后系统记的来源，卸之前核对，不是它的不碰
  bool data_made = false;    // 挂载点目录是盘游建的，卸掉后删
  std::string data_error;

  bool settled() const { return fakelib_settled && redirect_settled && data_settled; }
  // 启动经过要记下来的：盘游注册的、带 backport 的、叠了游戏自带 fakelib 的、要挂 /data 的。
  bool tracked() const { return managed || !backport.empty() || !fakelib_kind.empty() || data_wanted; }
};

enum class MountKind { fakelib, data };

struct PendingUnmount {
  MountKind kind;
  std::string title_id;
  std::string dir;
  std::string from;  // 只有 /data 的核对来源
  bool made_dir;     // 卸掉后把挂载点目录也删掉
  Clock::time_point give_up;
  bool stuck = false;  // 过了 give_up 还卸不掉（只有 /data 会留到这时）
};

struct PendingRelease {
  std::string title_id;
  std::string sandbox;
  Clock::time_point give_up;
};

std::map<int, PendingExec> pending_execs;
// 已经处理过的盘游游戏进程，进程号到 Title ID。
std::map<int, std::string> games;
std::map<std::string, Sandbox> sandboxes;
std::vector<PendingUnmount> pending_unmounts;
std::vector<PendingRelease> pending_releases;

// 盘游挂着、还没卸掉的 /data，挂载点到 Title ID。退出盘游前要看，别的线程也会读。
std::mutex data_mounts_mu;
std::map<std::string, std::string> data_mounts;

std::int64_t unix_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
      .count();
}

long long ms_between(Clock::time_point from, Clock::time_point to) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(to - from).count();
}

std::string errno_text() { return std::strerror(errno); }

bool process_alive(int pid) { return kill(pid, 0) == 0 || errno != ESRCH; }

// 进程的 Title ID；AppInfo 还没准备好时为空。
std::string title_of(int pid) {
  AppInfo info{};
  if (get_app_info(pid, &info) != 0) return "";
  return std::string(info.title_id, strnlen(info.title_id, sizeof(info.title_id)));
}

// 游戏的 Title ID（四个大写字母加五位数字），系统应用 NPXS 不算（同 ShadowMountPlus）。
bool game_title(const std::string& id) {
  if (id.size() != 9 || id.compare(0, 4, "NPXS") == 0) return false;
  for (std::size_t i = 0; i < 9; ++i) {
    const auto ch = static_cast<unsigned char>(id[i]);
    if (i < 4 ? !std::isupper(ch) : !std::isdigit(ch)) return false;
  }
  return true;
}

// 沙盒目录名 <ID>_NNN 里的 Title ID，不是游戏沙盒时为空。
std::string sandbox_title(const std::string& name) {
  if (name.size() < 11 || name.size() > 16 || name[9] != '_') return "";
  for (std::size_t i = 10; i < name.size(); ++i) {
    if (!std::isdigit(static_cast<unsigned char>(name[i]))) return "";
  }
  const std::string id = name.substr(0, 9);
  return game_title(id) ? id : "";
}

// path 上最上面那层挂载的类型和来源，path 不是挂载点时都为空。
struct MountTop {
  std::string type;
  std::string from;
};

MountTop mount_top(const std::string& path) {
  struct statfs st {};
  if (statfs(path.c_str(), &st) != 0 || path != st.f_mntonname) return {};
  return {st.f_fstypename, st.f_mntfromname};
}

// 移植、自制游戏：显示用的 param.json 里两个版本都是 0。主机装好的、盘游注册的游戏那里都有一份。
bool homebrew_title(const std::string& title_id) {
  std::ifstream in(std::string(kAppMetaRoot) + "/" + title_id + "/param.json", std::ios::binary);
  if (!in) return false;
  return panplay::homebrew_param(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
}

std::string data_mount_point(const std::string& sandbox) { return std::string(kSandboxRoot) + "/" + sandbox + "/data"; }

std::set<std::string> list_sandboxes() {
  std::set<std::string> names;
  std::error_code ec;
  for (fs::directory_iterator it(kSandboxRoot, ec), end; !ec && it != end; it.increment(ec)) {
    names.insert(it->path().filename().string());
  }
  return names;
}

// 这个游戏有 app0 的沙盒里编号最大的那个（同 BackPork）。监视不了沙盒目录、游戏进程执行时才知道时用。
std::string latest_sandbox(const std::string& title_id) {
  std::string best;
  long best_number = -1;
  for (const std::string& name : list_sandboxes()) {
    if (sandbox_title(name) != title_id) continue;
    std::error_code ec;
    if (!fs::is_directory(fs::path(kSandboxRoot) / name / "app0", ec)) continue;
    const long number = std::strtol(name.c_str() + 10, nullptr, 10);
    if (number > best_number) {
      best_number = number;
      best = name;
    }
  }
  return best;
}

// 沙盒里的系统库目录 <沙盒>/<随机目录>/common/lib。mounted 时只认已经是挂载点的（ShellCore 挂好了），
// 在它挂好之前叠上去会被盖住。
std::string sandbox_lib(const std::string& name, bool mounted) {
  std::error_code ec;
  for (fs::directory_iterator it(fs::path(kSandboxRoot) / name, ec), end; !ec && it != end; it.increment(ec)) {
    if (it->path().filename() == "app0" || it->path().filename() == "data") continue;
    const fs::path lib = it->path() / "common" / "lib";
    std::error_code entry_ec;
    if (!fs::is_directory(lib, entry_ec)) continue;
    const std::string text = lib.string();
    if (!mounted || !mount_top(text).type.empty()) return text;
  }
  return "";
}

// 主机把这个游戏当明文 fPKG 读（/mnt/sandbox/pfsmnt/<ID>-app0 是 ppr_pfs）。
bool plaintext_package(const std::string& title_id) {
  return mount_top(std::string(kSandboxRoot) + "/pfsmnt/" + title_id + "-app0").type == "ppr_pfs";
}

// 先用进程原来的身份做（见 docs/adr/0008），被拒绝时换特权身份再试一次。attempt 失败时返回原因、把 errno 记进 *failure。
std::string with_auth_fallback(const std::function<std::string(int*)>& attempt) {
  int failure = 0;
  std::string error = attempt(&failure);
  if (!error.empty() && (failure == EPERM || failure == EACCES)) {
    panplay::log_info(error + "，换特权身份再试");
    error = with_privileged_auth([&] { return attempt(&failure); });
  }
  return error;
}

// 不强卸。返回 errno，成功为 0。
int unmount_dir(const std::string& dir) {
  int failure = 0;
  with_auth_fallback([&](int* code) -> std::string {
    failure = unmount(dir.c_str(), 0) == 0 ? 0 : errno;
    *code = failure;
    return failure == 0 ? "" : "卸 " + dir + " 失败：" + std::strerror(failure);
  });
  return failure;
}

// unionfs 的参数照 ShadowMountPlus，不接受时退回不带参数（同 BackPork）。
int nmount_unionfs(const std::string& from, const std::string& to, bool options) {
  const auto entry = [](const char* text) { return iovec{const_cast<char*>(text), std::strlen(text) + 1}; };
  std::vector<iovec> items = {entry("fstype"), entry("unionfs"), entry("from"), entry(from.c_str()),
                              entry("fspath"), entry(to.c_str())};
  if (options) {
    items.insert(items.end(), {entry("copymode"), entry("transparent"), entry("notime"), iovec{nullptr, 0},
                               entry("fnodup"), iovec{nullptr, 0}});
  }
  return nmount(items.data(), static_cast<unsigned>(items.size()), 0);
}

std::string mount_overlay(const std::string& from, const std::string& to) {
  return with_auth_fallback([&](int* failure) -> std::string {
    if (nmount_unionfs(from, to, true) == 0) return "";
    const int with_options = errno;
    if (nmount_unionfs(from, to, false) == 0) {
      PANPLAY_DEBUG("unionfs 不接受 ShadowMountPlus 的参数（" + std::string(std::strerror(with_options)) + "），已不带参数挂上");
      return "";
    }
    *failure = errno;
    return "把 " + from + " 叠到 " + to + " 失败：" + std::strerror(*failure);
  });
}

// 可读写地挂（同 ShadowMountPlus、Kraken Mount）。
std::string mount_nullfs(const std::string& from, const std::string& to) {
  return with_auth_fallback([&](int* failure) -> std::string {
    const auto entry = [](const char* text) { return iovec{const_cast<char*>(text), std::strlen(text) + 1}; };
    iovec items[] = {entry("fstype"), entry("nullfs"), entry("from"), entry(from.c_str()), entry("fspath"), entry(to.c_str())};
    if (nmount(items, sizeof(items) / sizeof(items[0]), 0) == 0) return "";
    *failure = errno;
    return "把 " + from + " 挂到 " + to + " 失败：" + std::strerror(*failure);
  });
}

// fakelib 里不能叠的库改名留着（加 .panplay-skip），不删用户的文件。改不了名（只读）时照样叠上去。
void skip_libraries(const fs::path& fakelib, std::initializer_list<const char*> names, const std::string& why) {
  for (const char* name : names) {
    std::error_code ec;
    const fs::path lib = fakelib / name;
    if (!fs::exists(lib, ec)) continue;
    fs::rename(lib, fakelib / (std::string(name) + ".panplay-skip"), ec);
    if (ec) panplay::log_warn("没能把 " + lib.u8string() + " 改名，照样叠上去：" + ec.message());
    else panplay::log_info(why + "，已改名为 " + name + ".panplay-skip：" + fakelib.u8string());
  }
}

void watch_exit(int kq, int pid) {
  struct kevent change;
  EV_SET(&change, static_cast<uintptr_t>(pid), EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR, NOTE_EXIT | NOTE_EXEC, 0,
         nullptr);
  if (kevent(kq, &change, 1, nullptr, 0, nullptr) != 0 && errno != ESRCH) {
    panplay::log_warn("监视进程 " + std::to_string(pid) + " 的退出失败：" + errno_text());
  }
}

// 新出现的沙盒里要做什么。什么都不用做、也不用记启动经过时为空。
std::optional<Sandbox> new_sandbox(const std::string& name, const std::string& title_id, Clock::time_point seen) {
  Sandbox box;
  box.name = name;
  box.title_id = title_id;
  box.seen = seen;
  // ShadowMountPlus、Kraken Mount 自己会挂 /data；BackPork 不挂。
  box.data_wanted = homebrew_title(title_id) && backport_redirector() == "panplay";
  box.data_settled = !box.data_wanted;
  box.fakelib_by = fakelib_mounter();
  const std::string source = managed_game_source(title_id);
  if (!source.empty()) {
    box.managed = true;
    box.fakelib_kind = panplay::pick_fakelib(fs::u8path(source));
    if (!box.fakelib_kind.empty()) box.fakelib_from = (fs::u8path(source) / box.fakelib_kind).u8string();
    box.fakelib_settled = box.fakelib_kind.empty() || box.fakelib_by != "panplay";
    return box;
  }
  box.backport = panplay::find_backport_dir(kBackportsRoot, title_id).u8string();
  if (!box.backport.empty()) {
    box.redirect_by = backport_redirector();
    box.redirect_settled = box.redirect_by != "panplay";
    box.fakelib_kind = panplay::pick_fakelib(fs::u8path(box.backport));
  }
  if (box.fakelib_by != "panplay") {
    box.fakelib_settled = true;
    if (box.backport.empty() && !box.data_wanted) return std::nullopt;
  }
  box.app0_wait = !box.fakelib_settled || !box.redirect_settled;
  return box;
}

void apply_redirects(Sandbox& box, bool at_exec) {
  const RedirectOutcome outcome = redirect_backport(box.title_id, box.name, box.backport);
  if (outcome.state != RedirectState::done) {
    if (!at_exec) return;
    box.redirect_settled = true;
    panplay::log_info(box.title_id + " 的游戏进程执行时沙盒 /app0 " +
                      (outcome.state == RedirectState::not_ready ? "还没挂好" : "不是主机安装的游戏的挂法") +
                      "，backport 的散文件不放了：" + box.backport);
    return;
  }
  box.redirect_settled = true;
  box.redirected = true;
  box.redirects = outcome.error.empty() ? outcome.count : -1;
  box.redirect_error = outcome.error;
  if (!outcome.error.empty()) {
    panplay::log_warn("没能把 " + box.backport + " 放进 " + box.title_id + "：" + outcome.error);
    notify("盘游没能把 backport 放进 " + box.title_id + "：" + outcome.error);
    return;
  }
  if (outcome.count == 0) return;
  panplay::log_info("已把 " + box.backport + " 的 " + std::to_string(outcome.count) + " 处重定向进 " + box.title_id +
                    " 的 /app0，沙盒出现后 " + std::to_string(ms_between(box.seen, Clock::now())) + " 毫秒" +
                    (at_exec ? "，游戏进程已经执行（eboot.bin、模块赶不上）" : "，在游戏进程执行之前"));
}

// 不是盘游注册的游戏叠哪个 fakelib（同 ShadowMountPlus）：backport 的 fakelib2、fakelib，其次游戏自带的。
void choose_fakelib(Sandbox& box) {
  if (!box.fakelib_kind.empty()) {
    const fs::path from = fs::u8path(box.backport) / box.fakelib_kind;
    if (box.fakelib_kind == "fakelib" && box.app0_ready && plaintext_package(box.title_id)) {
      skip_libraries(from, {"libSceAmpr.sprx", "libScePlayGo.sprx"},
                     box.title_id + " 是明文 fPKG，backport 带的 AMPR、PlayGo 库不叠，用系统自己的（同 ShadowMountPlus）");
    }
    box.fakelib_from = from.u8string();
    return;
  }
  const fs::path app0 = fs::path(kSandboxRoot) / box.name / "app0";
  box.fakelib_kind = panplay::pick_fakelib(app0);
  if (box.fakelib_kind.empty()) {
    box.fakelib_settled = true;
    return;
  }
  box.fakelib_from = (app0 / box.fakelib_kind).string();
}

void mount_fakelib(Sandbox& box, bool at_exec) {
  const std::string lib = sandbox_lib(box.name, !at_exec);
  if (lib.empty()) {
    if (!at_exec) return;
    box.fakelib_settled = true;
    box.fakelib_error = box.name + " 里找不到系统库目录 common/lib";
  } else {
    skip_libraries(fs::u8path(box.fakelib_from), {"libkernel.sprx"}, "fakelib 里的 libkernel.sprx 不叠（同 ShadowMountPlus）");
    box.fakelib_settled = true;
    box.fakelib_error = mount_overlay(box.fakelib_from, lib);
  }
  if (!box.fakelib_error.empty()) {
    panplay::log_warn("没能给 " + box.title_id + " 挂上 " + box.fakelib_kind + "：" + box.fakelib_error);
    notify("盘游没能挂上 " + box.title_id + " 的 backport 库：" + box.fakelib_error);
    return;
  }
  box.lib_dir = lib;
  const auto now = Clock::now();
  box.mount_ms = at_exec ? ms_between(box.exec_seen, now) : 0;
  panplay::log_info("已把 " + box.fakelib_from + " 叠到 " + lib + "，" +
                    (at_exec ? "从进程执行算起用时 " + std::to_string(box.mount_ms) + " 毫秒"
                             : "沙盒出现后 " + std::to_string(ms_between(box.seen, now)) + " 毫秒，在游戏进程执行之前"));
}

// 这个 /data 归盘游卸了。
void hold_data(Sandbox& box, const std::string& dir, const std::string& from) {
  box.data_dir = dir;
  box.data_from = from;
  std::lock_guard<std::mutex> lock(data_mounts_mu);
  data_mounts[dir] = box.title_id;
}

void forget_data(const std::string& dir) {
  std::lock_guard<std::mutex> lock(data_mounts_mu);
  data_mounts.erase(dir);
}

// 建好挂载点、挂上、核对。成功时 *from 是系统记的来源；失败时返回原因，什么都不留下。
std::string attach_data(const std::string& target, std::string* from, bool* made) {
  std::string error = with_auth_fallback([&](int* failure) -> std::string {
    if (mkdir(target.c_str(), 0777) == 0) {
      *made = true;
      return "";
    }
    *failure = errno;
    return *failure == EEXIST ? "" : "建不了 " + target + "：" + std::strerror(*failure);
  });
  if (error.empty()) error = mount_nullfs(kDataDir, target);
  if (error.empty()) {
    const MountTop top = mount_top(target);
    if (top.type == "nullfs") {
      *from = top.from;
      return "";
    }
    // 认不出自己挂的，退出时就没法放心卸：游戏还没用上，现在就卸掉。
    unmount_dir(target);
    error = "挂上后在 " + target + " 看不到它";
  }
  if (*made) rmdir(target.c_str());
  *made = false;
  return error;
}

// 把 /data 挂进沙盒：移植游戏的配置、缓存、存档写死在 /data 下面，沙盒里没有它就启动不了（见 docs/adr/0017）。
void mount_data(Sandbox& box, bool at_exec) {
  // 系统库目录挂好了，说明 ShellCore 已经在布置沙盒；它自己要挂 /data 的话，不和它抢。
  if (!at_exec && sandbox_lib(box.name, true).empty()) return;
  box.data_settled = true;
  const std::string target = data_mount_point(box.name);
  if (const MountTop top = mount_top(target); !top.type.empty()) {
    // 来源正好是 /data 的是上次留下没人卸的，接着用、归盘游卸；别的（有的固件上 ShellCore 会挂 /user/data）不碰。
    if (top.type == "nullfs" && top.from == kDataDir) hold_data(box, target, top.from);
    panplay::log_info(box.title_id + " 的沙盒里已经有 /data（" + top.type + "，来自 " + top.from + "），不再挂");
    return;
  }
  std::string from;
  box.data_error = attach_data(target, &from, &box.data_made);
  if (!box.data_error.empty()) {
    panplay::log_warn("没能把 /data 挂进 " + box.title_id + " 的沙盒：" + box.data_error);
    notify("盘游没能把 /data 挂进 " + box.title_id + "，它可能启动不了：" + box.data_error);
    return;
  }
  hold_data(box, target, from);
  panplay::log_info("已把 /data 挂到 " + target + "，沙盒出现后 " + std::to_string(ms_between(box.seen, Clock::now())) +
                    " 毫秒，" + (at_exec ? "游戏进程已经执行" : "在游戏进程执行之前"));
}

// 看一眼沙盒，能做的就做。at_exec 是游戏进程已经执行：最后一次机会，做不了的就不做了。
void step(Sandbox& box, bool at_exec) {
  if (!box.data_settled) mount_data(box, at_exec);
  if (box.app0_wait && !box.app0_ready) {
    const RedirectOutcome app0 = installed_app0_state(box.title_id, box.name);
    box.app0_ready = app0.state == RedirectState::done && app0.error.empty();
  }
  if (box.app0_wait && !box.app0_ready && !at_exec) return;
  if (!box.redirect_settled) apply_redirects(box, at_exec);
  if (box.fakelib_settled) return;
  if (box.fakelib_from.empty()) choose_fakelib(box);
  if (!box.fakelib_settled) mount_fakelib(box, at_exec);
}

void report(const Sandbox& box, int pid) {
  auto& launches = panplay::game_launches();
  if (!box.data_error.empty()) launches.data_failed(pid, box.data_error);
  if (!box.fakelib_kind.empty()) {
    if (box.fakelib_by == "panplay") {
      launches.fakelib(pid, box.fakelib_kind, box.fakelib_by, box.fakelib_error, box.mount_ms);
    } else {
      launches.fakelib(pid, box.fakelib_kind, box.fakelib_by, "", -1);
      panplay::log_info(box.title_id + " 的 " + box.fakelib_kind + " 交给 " + box.fakelib_by + " 挂");
    }
  }
  if (box.backport.empty()) return;
  if (box.redirect_by == "panplay") launches.redirected(pid, box.redirects, box.redirect_error);
  else panplay::log_info(box.title_id + " 的 backport 散文件交给 " + box.redirect_by + " 放");
}

void retry_unmounts() {
  const auto now = Clock::now();
  for (auto it = pending_unmounts.begin(); it != pending_unmounts.end();) {
    const bool data = it->kind == MountKind::data;
    const std::string what = it->title_id + (data ? " 沙盒里的 /data" : " 的 fakelib");
    const MountTop top = mount_top(it->dir);
    const bool ours = data ? top.type == "nullfs" && top.from == it->from : top.type == "unionfs";
    const int failure = ours ? unmount_dir(it->dir) : 0;
    if (failure == 0 || failure == ENOENT || failure == EINVAL) {
      // 只删空目录；上面要是还挂着别的，rmdir 会失败，留着。
      if (it->made_dir) rmdir(it->dir.c_str());
      if (data) {
        forget_data(it->dir);
        panplay::log_info((ours ? "已卸掉 " : "不用再卸 ") + what + "：" + it->dir);
      } else {
        PANPLAY_DEBUG("已卸掉 " + what + "：" + it->dir);
      }
      it = pending_unmounts.erase(it);
    } else if (failure == EBUSY && now < it->give_up) {
      ++it;
    } else if (data) {
      if (!it->stuck) panplay::log_warn("一直卸不掉 " + what + "（" + it->dir + "）：" + std::strerror(failure) + "，接着隔几秒试一次");
      it->stuck = true;
      // 不为它拦着退出盘游：下次启动会接着卸。
      forget_data(it->dir);
      ++it;
    } else {
      panplay::log_warn("卸不掉 " + what + "（" + it->dir + "）：" + std::strerror(failure));
      it = pending_unmounts.erase(it);
    }
  }
}

void retry_releases() {
  const auto now = Clock::now();
  for (auto it = pending_releases.begin(); it != pending_releases.end();) {
    bool busy = false;
    if (release_backport(it->sandbox, &busy) || !busy) {
      it = pending_releases.erase(it);
    } else if (now < it->give_up) {
      ++it;
    } else {
      panplay::log_warn(it->title_id + " 的 backport 重定向一直撤不掉，留着等沙盒没了一起没：" + it->sandbox);
      it = pending_releases.erase(it);
    }
  }
}

// 把挂着的 /data 交给 retry_unmounts 去卸。
void release_data(Sandbox& box) {
  if (box.data_dir.empty()) return;
  pending_unmounts.push_back(
      {MountKind::data, box.title_id, box.data_dir, box.data_from, box.data_made, Clock::now() + kUnmountGiveUp});
  box.data_dir.clear();
  box.data_made = false;
}

// 游戏退出、沙盒没了：卸掉 /data 和叠上的 fakelib，撤掉重定向。
void clean_up(Sandbox& box) {
  const auto give_up = Clock::now() + kUnmountGiveUp;
  release_data(box);
  if (!box.lib_dir.empty()) pending_unmounts.push_back({MountKind::fakelib, box.title_id, box.lib_dir, "", false, give_up});
  if (box.redirected) pending_releases.push_back({box.title_id, box.name, give_up});
  retry_unmounts();
  retry_releases();
}

// 沙盒刚出现：每毫秒看一次，赶在游戏进程执行之前叠好、放好（同 Kraken Mount）。最多等 kReadyWait。
// 等的时候，上一个游戏留下没卸掉的照样接着卸。
void fast_path(Sandbox& box) {
  const fs::path root = fs::path(kSandboxRoot) / box.name;
  auto next_unmount = Clock::now() + kDataUnmountRetry;
  while (!box.settled()) {
    step(box, false);
    std::error_code ec;
    if (box.settled() || Clock::now() - box.seen >= kReadyWait || !fs::is_directory(root, ec)) break;
    if (!pending_unmounts.empty() && Clock::now() >= next_unmount) {
      retry_unmounts();
      next_unmount = Clock::now() + kDataUnmountRetry;
    }
    std::this_thread::sleep_for(kReadyPoll);
  }
}

void on_sandbox_change(std::set<std::string>& known) {
  std::set<std::string> now = list_sandboxes();
  for (const std::string& name : known) {
    if (now.count(name) != 0) continue;
    const auto it = sandboxes.find(name);
    if (it == sandboxes.end() || (it->second.pid != 0 && process_alive(it->second.pid))) continue;
    PANPLAY_DEBUG(it->second.title_id + " 的沙盒没了：" + name);
    clean_up(it->second);
    sandboxes.erase(it);
  }
  for (const std::string& name : now) {
    if (known.count(name) != 0 || sandboxes.count(name) != 0) continue;
    const std::string title_id = sandbox_title(name);
    if (title_id.empty()) continue;
    auto box = new_sandbox(name, title_id, Clock::now());
    if (!box) continue;
    fast_path(*box);
    sandboxes[name] = std::move(*box);
  }
  known = std::move(now);
}

// 沙盒出现后还没做完的接着看；11 秒还没有游戏进程就不等了，做好的留到沙盒没了再撤。/data 不能留：它挂着沙盒就清不掉。
void poll_sandboxes() {
  const auto now = Clock::now();
  for (auto& [name, box] : sandboxes) {
    if (box.pid != 0 || box.abandoned) continue;
    if (now - box.seen < kNoExecGiveUp) {
      if (!box.settled()) step(box, false);
      continue;
    }
    if (!box.settled()) {
      panplay::log_info(box.title_id + " 的沙盒出现 11 秒了还没有游戏进程，不再等系统库目录、/app0：" + name);
    }
    box.abandoned = true;
    box.fakelib_settled = true;
    box.redirect_settled = true;
    box.data_settled = true;
    release_data(box);
  }
}

// 游戏退出后马上在同一个沙盒里又起一个进程：上一个进程留下、还在等着卸的接着用，不然会把新叠的卸掉。
void adopt_pending(Sandbox& box) {
  const std::string inside = std::string(kSandboxRoot) + "/" + box.name + "/";
  for (auto it = pending_unmounts.begin(); it != pending_unmounts.end();) {
    const bool data = it->kind == MountKind::data;
    if ((data ? box.data_settled : box.fakelib_settled) || it->dir.compare(0, inside.size(), inside) != 0) {
      ++it;
      continue;
    }
    if (data) {
      hold_data(box, it->dir, it->from);
      box.data_made = it->made_dir;
      box.data_settled = true;
      panplay::log_info(box.title_id + " 又起了新进程，接着用还没卸掉的 /data");
      it = pending_unmounts.erase(it);
      continue;
    }
    if (box.fakelib_kind.empty()) box.fakelib_kind = panplay::pick_fakelib(fs::path(kSandboxRoot) / box.name / "app0");
    box.lib_dir = it->dir;
    box.fakelib_settled = true;
    box.mount_ms = 0;
    panplay::log_info(box.title_id + " 又起了新进程，接着用还没卸掉的 " + box.fakelib_kind);
    it = pending_unmounts.erase(it);
  }
  for (auto it = pending_releases.begin(); it != pending_releases.end();) {
    if (it->sandbox != box.name) {
      ++it;
      continue;
    }
    box.redirected = true;
    it = pending_releases.erase(it);
  }
}

// 这次执行属于哪个沙盒：还没有进程的里面最新的，其次已经有进程的（游戏自己换执行文件）。
Sandbox* sandbox_for_exec(const std::string& title_id) {
  Sandbox* found = nullptr;
  for (auto& [name, box] : sandboxes) {
    if (box.title_id != title_id) continue;
    const bool better = found == nullptr || (box.pid == 0 && found->pid != 0) ||
                        ((box.pid == 0) == (found->pid == 0) && box.seen > found->seen);
    if (better) found = &box;
  }
  return found;
}

// 游戏进程起来了：记下它，等它退出。
void attach(int kq, Sandbox& box, int pid) {
  box.pid = pid;
  games[pid] = box.title_id;
  watch_exit(kq, pid);
}

// 返回 false 表示 AppInfo 还没准备好，要再查。
bool handle_exec(int kq, int pid, Clock::time_point seen) {
  if (games.count(pid) != 0) return true;
  const std::string title_id = title_of(pid);
  if (title_id.empty()) return false;
  Sandbox* box = sandbox_for_exec(title_id);
  if (box == nullptr) {
    const std::string name = game_title(title_id) ? latest_sandbox(title_id) : "";
    if (name.empty()) return true;
    auto made = new_sandbox(name, title_id, seen);
    if (!made) return true;
    box = &(sandboxes[name] = std::move(*made));
    adopt_pending(*box);
  }
  const bool replacing = box->pid != 0;
  if (!replacing) {
    box->exec_seen = seen;
    // 等了 11 秒当它不来了、/data 已经卸掉的，这时再挂上。
    if (box->abandoned && box->data_wanted && box->data_dir.empty()) {
      box->data_settled = false;
      adopt_pending(*box);
    }
    step(*box, true);
  } else {
    box->earlier.push_back(box->pid);
  }
  if (!box->tracked()) {
    const std::string name = box->name;
    sandboxes.erase(name);
    return true;
  }
  panplay::log_info("主机上启动了 " + title_id + "，进程 " + std::to_string(pid) +
                    (replacing ? "（游戏换了新进程，沙盒里做好的接着用）" : ""));
  panplay::game_launches().exec(title_id, pid, unix_ms());
  attach(kq, *box, pid);
  report(*box, pid);
  return true;
}

void handle_exit(int pid) {
  pending_execs.erase(pid);
  if (games.erase(pid) == 0) return;
  panplay::game_launches().exited(pid, unix_ms());
  // 退出了还没被父进程收走的，kill 仍说它在，所以这里就划掉。
  for (auto& [name, box] : sandboxes) {
    box.earlier.erase(std::remove(box.earlier.begin(), box.earlier.end(), pid), box.earlier.end());
  }
  for (auto it = sandboxes.begin(); it != sandboxes.end(); ++it) {
    Sandbox& box = it->second;
    if (box.pid != pid) continue;
    // 后起的只是个小程序、原来的游戏进程还在：沙盒还在用，等它也退出。
    const auto running = std::find_if(box.earlier.rbegin(), box.earlier.rend(), process_alive);
    if (running != box.earlier.rend()) {
      box.pid = *running;
      box.earlier.erase(std::next(running).base());
      panplay::log_info(box.title_id + " 的进程 " + std::to_string(pid) + " 退出了，之前的进程 " + std::to_string(box.pid) +
                        " 还在，沙盒里做好的留着");
      return;
    }
    if (!box.lib_dir.empty() || box.redirected || !box.data_dir.empty()) {
      panplay::log_info(box.title_id + " 的进程 " + std::to_string(pid) + " 退出了，卸掉挂进沙盒的东西、撤掉 backport 重定向");
    }
    clean_up(box);
    sandboxes.erase(it);
    return;
  }
}

// 挂着 /data 的游戏进程没了却没收到退出事件的，照退出处理。
void check_data_games() {
  std::vector<int> gone;
  for (const auto& [name, box] : sandboxes) {
    if (box.pid != 0 && !box.data_dir.empty() && !process_alive(box.pid)) gone.push_back(box.pid);
  }
  for (const int pid : gone) handle_exit(pid);
}

// 上一个盘游没等游戏退出就没了，/data 还挂在沙盒里：接过来，不然游戏退出时没人卸。
void adopt_leftovers(int kq, const std::set<std::string>& names) {
  if (backport_redirector() != "panplay") return;
  for (const std::string& name : names) {
    const std::string title_id = sandbox_title(name);
    if (title_id.empty()) continue;
    const std::string dir = data_mount_point(name);
    const MountTop top = mount_top(dir);
    if (top.type != "nullfs" || top.from != kDataDir) continue;
    Sandbox box;
    box.name = name;
    box.title_id = title_id;
    box.seen = Clock::now();
    box.fakelib_settled = true;
    box.data_wanted = true;
    // 盘游管沙盒时，这里的 /data 只会是上次建的目录；rmdir 只删得掉空的。
    box.data_made = true;
    hold_data(box, dir, top.from);
    const int pid = find_process_if([&](int candidate) { return title_of(candidate) == title_id; });
    if (pid <= 0) {
      panplay::log_info(title_id + " 已经退出，沙盒里还挂着上次的 /data，卸掉");
      clean_up(box);
      continue;
    }
    panplay::log_info(title_id + " 正在运行（进程 " + std::to_string(pid) + "），沙盒里的 /data 是上次挂的，接着管");
    attach(kq, box, pid);
    sandboxes[name] = std::move(box);
  }
}

void retry_execs(int kq) {
  const auto now = Clock::now();
  for (auto it = pending_execs.begin(); it != pending_execs.end();) {
    if (handle_exec(kq, it->first, it->second.seen) || now - it->second.seen > kAppInfoGiveUp ||
        !process_alive(it->first)) {
      it = pending_execs.erase(it);
    } else {
      ++it;
    }
  }
}

void watch_loop(int kq, int syscore, bool sandbox_watched) {
  std::set<std::string> known = list_sandboxes();
  adopt_leftovers(kq, known);
  for (;;) {
    std::optional<Clock::duration> wait;
    const auto consider = [&](Clock::duration interval) {
      if (!wait || interval < *wait) wait = interval;
    };
    if (!sandbox_watched) consider(kSandboxPoll);
    if (!pending_execs.empty()) consider(kAppInfoRetry);
    for (const auto& [name, box] : sandboxes) {
      if (box.pid == 0 && !box.settled()) consider(kSettlePoll);
      if (!box.data_dir.empty()) consider(kAliveCheck);
    }
    for (const PendingUnmount& pending : pending_unmounts) {
      consider(pending.stuck ? Clock::duration(kStuckRetry)
                             : Clock::duration(pending.kind == MountKind::data ? kDataUnmountRetry : kUnmountRetry));
    }
    if (!pending_releases.empty()) consider(kUnmountRetry);
    timespec timeout{};
    if (wait) {
      const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(*wait).count();
      timeout.tv_sec = static_cast<time_t>(ns / 1000000000);
      timeout.tv_nsec = static_cast<long>(ns % 1000000000);
    }
    struct kevent events[16];
    const int count = kevent(kq, nullptr, 0, events, 16, wait ? &timeout : nullptr);
    if (count < 0 && errno != EINTR) {
      panplay::log_error("监视游戏启动出错，停止监视：" + errno_text());
      return;
    }
    const auto seen = Clock::now();
    // 已经在管的游戏先收拾：看新沙盒最多要等 kReadyWait，不能让挂着的 /data 等那么久。
    for (int i = 0; i < count; ++i) {
      if (events[i].filter == EVFILT_PROC && (events[i].fflags & NOTE_EXIT) != 0 &&
          games.count(static_cast<int>(events[i].ident)) != 0) {
        handle_exit(static_cast<int>(events[i].ident));
      }
    }
    // 沙盒出现在前、进程执行在后，同一批里先看沙盒。
    bool sandbox_changed = !sandbox_watched;
    for (int i = 0; i < count; ++i) sandbox_changed = sandbox_changed || events[i].filter == EVFILT_VNODE;
    if (sandbox_changed) on_sandbox_change(known);
    for (int i = 0; i < count; ++i) {
      if (events[i].filter != EVFILT_PROC) continue;
      const int pid = static_cast<int>(events[i].ident);
      if ((events[i].fflags & NOTE_TRACKERR) != 0) panplay::log_warn("没能跟踪 SceSysCore 新开的进程");
      if (pid == syscore) continue;
      if ((events[i].fflags & NOTE_EXEC) != 0 && !handle_exec(kq, pid, seen) && process_alive(pid)) {
        pending_execs.emplace(pid, PendingExec{seen});
      }
      if ((events[i].fflags & NOTE_EXIT) != 0) handle_exit(pid);
    }
    if (!pending_execs.empty()) retry_execs(kq);
    check_data_games();
    poll_sandboxes();
    if (!pending_unmounts.empty()) retry_unmounts();
    if (!pending_releases.empty()) retry_releases();
  }
}

}  // namespace

std::string game_using_data() {
  std::lock_guard<std::mutex> lock(data_mounts_mu);
  return data_mounts.empty() ? "" : data_mounts.begin()->second;
}

void start_game_watch() {
  for (const char* lib : {"libkernel_sys.sprx", "libkernel.sprx"}) {
    void* handle = dlopen(lib, RTLD_LAZY);
    if (handle == nullptr) continue;
    get_app_info = reinterpret_cast<GetAppInfo>(dlsym(handle, "sceKernelGetAppInfo"));
    if (get_app_info != nullptr) break;
  }
  if (get_app_info == nullptr) {
    panplay::log_warn("找不到 sceKernelGetAppInfo，不监视游戏启动，backport、/data 挂不上");
    return;
  }
  const int syscore = find_process({"SceSysCore.elf"});
  if (syscore <= 0) {
    panplay::log_warn("找不到 SceSysCore.elf，不监视游戏启动，backport、/data 挂不上");
    return;
  }
  const int kq = kqueue();
  if (kq < 0) {
    panplay::log_warn("kqueue 失败，不监视游戏启动：" + errno_text());
    return;
  }
  struct kevent change;
  EV_SET(&change, static_cast<uintptr_t>(syscore), EVFILT_PROC, EV_ADD | EV_ENABLE | EV_CLEAR,
         NOTE_FORK | NOTE_EXEC | NOTE_TRACK, 0, nullptr);
  if (kevent(kq, &change, 1, nullptr, 0, nullptr) != 0) {
    panplay::log_warn("监视 SceSysCore.elf 失败，不监视游戏启动：" + errno_text());
    close(kq);
    return;
  }
  // 沙盒目录一有变化就醒（同 Kraken Mount）；监视不了时定时列。
  const int sandbox_fd = open(kSandboxRoot, O_RDONLY);
  bool sandbox_watched = false;
  if (sandbox_fd >= 0) {
    EV_SET(&change, static_cast<uintptr_t>(sandbox_fd), EVFILT_VNODE, EV_ADD | EV_ENABLE | EV_CLEAR,
           NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE, 0, nullptr);
    sandbox_watched = kevent(kq, &change, 1, nullptr, 0, nullptr) == 0;
  }
  if (!sandbox_watched) {
    panplay::log_warn("监视不了 " + std::string(kSandboxRoot) + "（" + errno_text() + "），改成每 250 毫秒看一次");
    if (sandbox_fd >= 0) close(sandbox_fd);
  }
  std::thread([kq, syscore, sandbox_watched] { watch_loop(kq, syscore, sandbox_watched); }).detach();
  panplay::log_info("开始监视游戏启动（SceSysCore.elf 进程 " + std::to_string(syscore) + "、" + kSandboxRoot + "）");
}

#endif
