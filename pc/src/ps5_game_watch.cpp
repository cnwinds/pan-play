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
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <map>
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
// 进程刚执行时 AppInfo 里可能还没有 Title ID（同 ShadowMountPlus），隔一会儿再查。
constexpr auto kAppInfoRetry = std::chrono::milliseconds(20);
constexpr auto kAppInfoGiveUp = std::chrono::seconds(3);
constexpr auto kUnmountRetry = std::chrono::milliseconds(500);
constexpr auto kUnmountGiveUp = std::chrono::seconds(30);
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

  bool settled() const { return fakelib_settled && redirect_settled; }
  // 启动经过要记下来的：盘游注册的、带 backport 的、叠了游戏自带 fakelib 的。
  bool tracked() const { return managed || !backport.empty() || !fakelib_kind.empty(); }
};

struct PendingUnmount {
  std::string title_id;
  std::string lib_dir;
  Clock::time_point give_up;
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
    if (it->path().filename() == "app0") continue;
    const fs::path lib = it->path() / "common" / "lib";
    std::error_code entry_ec;
    if (!fs::is_directory(lib, entry_ec)) continue;
    const std::string text = lib.string();
    if (!mounted) return text;
    struct statfs st {};
    if (statfs(text.c_str(), &st) == 0 && text == st.f_mntonname) return text;
  }
  return "";
}

// 主机把这个游戏当明文 fPKG 读（/mnt/sandbox/pfsmnt/<ID>-app0 是 ppr_pfs）。
bool plaintext_package(const std::string& title_id) {
  const std::string path = std::string(kSandboxRoot) + "/pfsmnt/" + title_id + "-app0";
  struct statfs st {};
  return statfs(path.c_str(), &st) == 0 && path == st.f_mntonname && std::strcmp(st.f_fstypename, "ppr_pfs") == 0;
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
  int failure = 0;
  const auto attempt = [&]() -> std::string {
    if (nmount_unionfs(from, to, true) == 0) return "";
    const int with_options = errno;
    if (nmount_unionfs(from, to, false) == 0) {
      PANPLAY_DEBUG("unionfs 不接受 ShadowMountPlus 的参数（" + std::string(std::strerror(with_options)) + "），已不带参数挂上");
      return "";
    }
    failure = errno;
    return "把 " + from + " 叠到 " + to + " 失败：" + std::strerror(failure);
  };
  std::string error = attempt();
  if (!error.empty() && (failure == EPERM || failure == EACCES)) {
    panplay::log_info(error + "，换特权身份再试");
    error = with_privileged_auth(attempt);
  }
  return error;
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
    if (box.backport.empty()) return std::nullopt;
  }
  box.app0_wait = !box.settled();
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

// 看一眼沙盒，能做的就做。at_exec 是游戏进程已经执行：最后一次机会，做不了的就不做了。
void step(Sandbox& box, bool at_exec) {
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

// 沙盒刚出现：每毫秒看一次，赶在游戏进程执行之前叠好、放好（同 Kraken Mount）。最多等 kReadyWait。
void fast_path(Sandbox& box) {
  const fs::path root = fs::path(kSandboxRoot) / box.name;
  while (!box.settled()) {
    step(box, false);
    std::error_code ec;
    if (box.settled() || Clock::now() - box.seen >= kReadyWait || !fs::is_directory(root, ec)) break;
    std::this_thread::sleep_for(kReadyPoll);
  }
}

void report(const Sandbox& box, int pid) {
  auto& launches = panplay::game_launches();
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
    struct statfs st {};
    const bool ours = statfs(it->lib_dir.c_str(), &st) == 0 && it->lib_dir == st.f_mntonname &&
                      std::strcmp(st.f_fstypename, "unionfs") == 0;
    if (!ours || unmount(it->lib_dir.c_str(), 0) == 0 || errno == ENOENT || errno == EINVAL) {
      PANPLAY_DEBUG("已卸掉 " + it->title_id + " 的 fakelib：" + it->lib_dir);
      it = pending_unmounts.erase(it);
    } else if (errno == EBUSY && now < it->give_up) {
      ++it;
    } else {
      panplay::log_warn("卸不掉 " + it->title_id + " 的 fakelib（" + it->lib_dir + "）：" + errno_text());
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

// 游戏退出、沙盒没了：卸掉叠上的 fakelib，撤掉重定向。
void clean_up(const Sandbox& box) {
  const auto give_up = Clock::now() + kUnmountGiveUp;
  if (!box.lib_dir.empty()) pending_unmounts.push_back({box.title_id, box.lib_dir, give_up});
  if (box.redirected) pending_releases.push_back({box.title_id, box.name, give_up});
  retry_unmounts();
  retry_releases();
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

// 沙盒出现后还没做完的接着看；11 秒还没有游戏进程就不等了，做好的留到沙盒没了再撤。
void poll_sandboxes() {
  const auto now = Clock::now();
  for (auto& [name, box] : sandboxes) {
    if (box.pid != 0 || box.settled()) continue;
    if (now - box.seen < kNoExecGiveUp) {
      step(box, false);
      continue;
    }
    panplay::log_info(box.title_id + " 的沙盒出现 11 秒了还没有游戏进程，不再等系统库目录、/app0：" + name);
    box.fakelib_settled = true;
    box.redirect_settled = true;
  }
}

// 游戏退出后马上在同一个沙盒里又起一个进程：上一个进程留下、还在等着卸的接着用，不然会把新叠的卸掉。
void adopt_pending(Sandbox& box) {
  const std::string inside = std::string(kSandboxRoot) + "/" + box.name + "/";
  for (auto it = pending_unmounts.begin(); it != pending_unmounts.end();) {
    if (box.fakelib_settled || it->lib_dir.compare(0, inside.size(), inside) != 0) {
      ++it;
      continue;
    }
    if (box.fakelib_kind.empty()) box.fakelib_kind = panplay::pick_fakelib(fs::path(kSandboxRoot) / box.name / "app0");
    box.lib_dir = it->lib_dir;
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
    step(*box, true);
  }
  if (!box->tracked()) {
    const std::string name = box->name;
    sandboxes.erase(name);
    return true;
  }
  box->pid = pid;
  games[pid] = title_id;
  panplay::log_info("主机上启动了 " + title_id + "，进程 " + std::to_string(pid) +
                    (replacing ? "（游戏换了新进程，沙盒里做好的接着用）" : ""));
  panplay::game_launches().exec(title_id, pid, unix_ms());
  watch_exit(kq, pid);
  report(*box, pid);
  return true;
}

void handle_exit(int pid) {
  pending_execs.erase(pid);
  if (games.erase(pid) == 0) return;
  panplay::game_launches().exited(pid, unix_ms());
  for (auto it = sandboxes.begin(); it != sandboxes.end(); ++it) {
    if (it->second.pid != pid) continue;
    if (!it->second.lib_dir.empty() || it->second.redirected) {
      panplay::log_info(it->second.title_id + " 的进程 " + std::to_string(pid) + " 退出了，卸掉 fakelib、撤掉 backport 重定向");
    }
    clean_up(it->second);
    sandboxes.erase(it);
    return;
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
  for (;;) {
    std::optional<Clock::duration> wait;
    const auto consider = [&](Clock::duration interval) {
      if (!wait || interval < *wait) wait = interval;
    };
    if (!sandbox_watched) consider(kSandboxPoll);
    if (!pending_execs.empty()) consider(kAppInfoRetry);
    for (const auto& [name, box] : sandboxes) {
      if (box.pid == 0 && !box.settled()) consider(kSettlePoll);
    }
    if (!pending_unmounts.empty() || !pending_releases.empty()) consider(kUnmountRetry);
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
    poll_sandboxes();
    if (!pending_unmounts.empty()) retry_unmounts();
    if (!pending_releases.empty()) retry_releases();
  }
}

}  // namespace

void start_game_watch() {
  for (const char* lib : {"libkernel_sys.sprx", "libkernel.sprx"}) {
    void* handle = dlopen(lib, RTLD_LAZY);
    if (handle == nullptr) continue;
    get_app_info = reinterpret_cast<GetAppInfo>(dlsym(handle, "sceKernelGetAppInfo"));
    if (get_app_info != nullptr) break;
  }
  if (get_app_info == nullptr) {
    panplay::log_warn("找不到 sceKernelGetAppInfo，不监视游戏启动，backport 挂不上");
    return;
  }
  const int syscore = find_process({"SceSysCore.elf"});
  if (syscore <= 0) {
    panplay::log_warn("找不到 SceSysCore.elf，不监视游戏启动，backport 挂不上");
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
