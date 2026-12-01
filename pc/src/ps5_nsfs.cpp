#if defined(PANPLAY_PS5)

#include "ps5_nsfs.hpp"

#include "panplay/game_launch.hpp"
#include "panplay/trace.hpp"
#include "ps5_appinst.hpp"

#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

constexpr const char* kSandboxRoot = "/mnt/sandbox";
constexpr const char* kControl = "/dev/nsfsctl";
// 以下取值和结构照 ShadowMountPlus 的 sm_pkg_backport.c。
constexpr unsigned long kCreateRedirect = 0xC0406E00UL;
constexpr unsigned long kDeleteRedirect = 0xC0406E01UL;
constexpr std::uint32_t kRedirectOverlay = 1;
constexpr std::uint32_t kRedirectPlain = 2;
constexpr std::uint32_t kScopeUnconditional = 0;
constexpr std::int32_t kBudgetBigApp = 0;

struct CreateDesc {
  const char* source;
  const char* destination;
  std::uint64_t aux0;
  std::uint32_t type;
  std::uint32_t scope;
  std::int32_t budget_id;
  std::uint32_t reserved0;
  std::uint8_t opaque[0x18];
};

struct DeleteDesc {
  std::uint64_t reserved0;
  const char* destination;
  std::uint8_t zero[0x30];
};

static_assert(sizeof(CreateDesc) == 0x40, "NSFS 建重定向的参数应是 0x40 字节");
static_assert(sizeof(DeleteDesc) == 0x40, "NSFS 删重定向的参数应是 0x40 字节");

struct Namespace {
  dev_t device = 0;
  fsid_t fsid{};
};

bool same_fsid(const fsid_t& a, const fsid_t& b) { return std::memcmp(&a, &b, sizeof(a)) == 0; }

struct Session {
  std::string sandbox;
  std::string title_id;
  std::string backport;
  std::string app0;
  Namespace ns;
  std::vector<std::string> destinations;  // 建好的，按建的顺序
};

std::mutex sessions_mu;
std::vector<Session> sessions;

std::string errno_text(int code) { return std::strerror(code); }

bool gone_errno(int code) { return code == ENOENT || code == ENOTDIR; }

// path 本身是一个 nsfs 挂载点时写下它的命名空间返回 0；不是、或者不在返回 1；读不了返回 -1（errno 是原因）。
int nsfs_at(const std::string& path, Namespace* ns) {
  struct stat st {};
  if (stat(path.c_str(), &st) != 0) return gone_errno(errno) ? 1 : -1;
  if (!S_ISDIR(st.st_mode)) return 1;
  struct statfs info {};
  if (statfs(path.c_str(), &info) != 0) return gone_errno(errno) ? 1 : -1;
  if (std::strcmp(info.f_fstypename, "nsfs") != 0 || path != info.f_mntonname) return 1;
  ns->device = st.st_dev;
  ns->fsid = info.f_fsid;
  return 0;
}

// 挂载表里还有这个 fsid 的 nsfs。读不了挂载表时返回 -1，有 1，没有 0。
int nsfs_mounted(const fsid_t& fsid) {
  const int count = getfsstat(nullptr, 0, MNT_NOWAIT);
  if (count < 0) return -1;
  std::vector<struct statfs> mounts(static_cast<std::size_t>(count) + 16);
  for (int attempt = 0; attempt < 3; ++attempt) {
    const int got = getfsstat(mounts.data(), static_cast<long>(mounts.size() * sizeof(struct statfs)), MNT_NOWAIT);
    if (got < 0) return -1;
    if (static_cast<std::size_t>(got) < mounts.size()) {
      for (int i = 0; i < got; ++i) {
        if (std::strcmp(mounts[i].f_fstypename, "nsfs") == 0 && same_fsid(mounts[i].f_fsid, fsid)) return 1;
      }
      return 0;
    }
    mounts.resize(mounts.size() * 2);
  }
  errno = EOVERFLOW;
  return -1;
}

// 记下的命名空间：还在 /app0 上返回 0；确认没了返回 1；确认不了（读不了、还挂在别处被盖住了）返回 -1，errno 是原因。
// 没确认的命名空间里绝不按路径删重定向（同 ShadowMountPlus）。
int namespace_status(const Session& session) {
  Namespace now;
  const int at = nsfs_at(session.app0, &now);
  if (at == 0 && now.device == session.ns.device && same_fsid(now.fsid, session.ns.fsid)) return 0;
  if (at < 0) return -1;
  const int mounted = nsfs_mounted(session.ns.fsid);
  if (mounted < 0) return -1;
  if (mounted > 0) {
    errno = EBUSY;
    return -1;
  }
  return 1;
}

// 这个游戏唯一一个是 nsfs 的沙盒 /app0（同 ShadowMountPlus 的 resolve_pkg_app0_path）。
// 返回 0 找到了；ENOENT 一个也没有；EBUSY 有两个；其他是读不了的原因。
int resolve_app0(const std::string& title_id, std::string* app0, Namespace* ns) {
  const std::string prefix = title_id + "_";
  std::error_code ec;
  int found = 0;
  for (fs::directory_iterator it(kSandboxRoot, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string name = it->path().filename().string();
    if (name.compare(0, prefix.size(), prefix) != 0 || name.size() == prefix.size()) continue;
    bool digits = true;
    for (std::size_t i = prefix.size(); i < name.size(); ++i) digits = digits && name[i] >= '0' && name[i] <= '9';
    if (!digits) continue;
    const std::string candidate = std::string(kSandboxRoot) + "/" + name + "/app0";
    Namespace candidate_ns;
    const int at = nsfs_at(candidate, &candidate_ns);
    if (at < 0) return errno != 0 ? errno : EIO;
    if (at > 0) continue;
    if (++found > 1) return EBUSY;
    *app0 = candidate;
    *ns = candidate_ns;
  }
  if (ec) return ec.value() != 0 ? ec.value() : EIO;
  return found == 1 ? 0 : ENOENT;
}

bool create_redirect(int fd, const panplay::BackportRedirect& redirect) {
  CreateDesc desc{};
  desc.source = redirect.from.c_str();
  desc.destination = redirect.to.c_str();
  desc.type = redirect.whole_dir ? kRedirectOverlay : kRedirectPlain;
  desc.scope = kScopeUnconditional;
  desc.budget_id = kBudgetBigApp;
  if (ioctl(fd, kCreateRedirect, &desc) == 0) return true;
  if (errno == 0) errno = EIO;
  return false;
}

// 删一条。ENOENT、EINVAL 算删掉了。返回 0 或者删不掉的原因。
int delete_redirect(int fd, const std::string& destination) {
  DeleteDesc desc{};
  desc.destination = destination.c_str();
  if (ioctl(fd, kDeleteRedirect, &desc) == 0) return 0;
  const int failure = errno != 0 ? errno : EIO;
  return failure == ENOENT || failure == EINVAL ? 0 : failure;
}

// 新的先删，删不掉的留在 session 里。返回第一个错误；先碰上 EBUSY、后面又有别的错时返回别的错，这样整个会话直接留着，
// 不再白等（同 ShadowMountPlus 的 cleanup_session_locked）。
int delete_all(Session& session, int fd) {
  int first = 0;
  std::vector<std::string> kept;
  while (!session.destinations.empty()) {
    const std::string destination = session.destinations.back();
    session.destinations.pop_back();
    const int failure = delete_redirect(fd, destination);
    if (failure == 0) continue;
    panplay::log_warn(session.title_id + " 的 backport 重定向删不掉（" + errno_text(failure) + "）：" + destination);
    if (first == 0 || first == EBUSY) first = failure;
    kept.insert(kept.begin(), destination);
  }
  session.destinations = kept;
  return first;
}

// 打开 /dev/nsfsctl：先用进程原来的身份，被拒绝时换特权身份（打开以后就用这个描述符）。返回 -1 时 errno 是原因。
int open_control() {
  int fd = open(kControl, O_RDWR);
  if (fd >= 0 || (errno != EPERM && errno != EACCES)) return fd;
  int failure = errno;
  with_privileged_auth([&]() -> std::string {
    fd = open(kControl, O_RDWR);
    failure = errno;
    return "";
  });
  if (fd < 0) errno = failure;
  return fd;
}

std::string own_app0(const std::string& sandbox) { return std::string(kSandboxRoot) + "/" + sandbox + "/app0"; }

// 这个沙盒的 /app0 是这个游戏唯一一个 nsfs 的 /app0，而且里面有 eboot.bin 了（系统先挂一个 nsfs 的 /app0，
// 几毫秒后换成最终那个；头一个可能是空的）。done 时写下 /app0 和它的命名空间。
RedirectOutcome check_app0(const std::string& title_id, const std::string& sandbox, std::string* app0, Namespace* ns) {
  const std::string own = own_app0(sandbox);
  Namespace own_ns;
  const int at = nsfs_at(own, &own_ns);
  if (at > 0) return {RedirectState::not_nsfs, 0, ""};
  if (at < 0) return {RedirectState::done, 0, "读不了 " + own + "：" + errno_text(errno)};
  const int resolved = resolve_app0(title_id, app0, ns);
  if (resolved == ENOENT) return {RedirectState::not_nsfs, 0, ""};
  if (resolved == EBUSY) return {RedirectState::not_ready, 0, ""};
  if (resolved != 0) return {RedirectState::done, 0, "找不到 " + title_id + " 的沙盒 /app0：" + errno_text(resolved)};
  std::error_code ec;
  if (*app0 != own || !fs::exists(*app0 + "/eboot.bin", ec)) return {RedirectState::not_ready, 0, ""};
  return {RedirectState::done, 0, ""};
}

}  // namespace

RedirectOutcome installed_app0_state(const std::string& title_id, const std::string& sandbox) {
  std::string app0;
  Namespace ns;
  return check_app0(title_id, sandbox, &app0, &ns);
}

RedirectOutcome redirect_backport(const std::string& title_id, const std::string& sandbox, const std::string& backport) {
  const std::string own = own_app0(sandbox);
  Namespace own_ns;
  const int at = nsfs_at(own, &own_ns);
  if (at > 0) return {RedirectState::not_nsfs, 0, ""};
  if (at < 0) return {RedirectState::done, 0, "读不了 " + own + "：" + errno_text(errno)};

  std::lock_guard<std::mutex> lock(sessions_mu);
  // 同一个沙盒以前建过：还是那个命名空间就不重建。新命名空间不能证明旧的没了，只丢掉确认没了的。
  for (auto it = sessions.begin(); it != sessions.end();) {
    if (it->sandbox != sandbox) {
      ++it;
      continue;
    }
    const int status = namespace_status(*it);
    if (status == 0) return {RedirectState::done, static_cast<int>(it->destinations.size()), ""};
    it = status > 0 ? sessions.erase(it) : std::next(it);
  }

  Session session;
  session.sandbox = sandbox;
  session.title_id = title_id;
  session.backport = backport;
  if (RedirectOutcome ready = check_app0(title_id, sandbox, &session.app0, &session.ns);
      ready.state != RedirectState::done || !ready.error.empty()) {
    return ready;
  }

  std::vector<panplay::BackportRedirect> plan;
  if (auto error = panplay::plan_backport_redirects(fs::u8path(backport), fs::u8path(session.app0), &plan);
      !error.empty()) {
    return {RedirectState::done, 0, error};
  }
  if (plan.empty()) return {RedirectState::done, 0, ""};

  const int fd = open_control();
  if (fd < 0) return {RedirectState::done, 0, std::string("打不开 ") + kControl + "：" + errno_text(errno)};
  // 命名空间是打开 nsfsctl 之前查的，这期间被换掉了就不往里建。
  const int status = namespace_status(session);
  if (status != 0) {
    const int failure = errno;
    close(fd);
    if (status > 0) return {RedirectState::not_nsfs, 0, ""};
    if (failure == EBUSY) return {RedirectState::not_ready, 0, ""};
    return {RedirectState::done, 0, "确认不了 " + session.app0 + " 的挂载：" + errno_text(failure)};
  }
  for (const auto& redirect : plan) {
    if (create_redirect(fd, redirect)) {
      session.destinations.push_back(redirect.to);
      continue;
    }
    const int failure = errno;
    const std::string error = "把 " + redirect.from + " 放进 " + redirect.to + " 失败：" + errno_text(failure);
    if (namespace_status(session) == 0) delete_all(session, fd);
    if (!session.destinations.empty()) sessions.push_back(session);
    close(fd);
    return {RedirectState::done, 0, error};
  }
  close(fd);
  const int count = static_cast<int>(session.destinations.size());
  sessions.push_back(std::move(session));
  return {RedirectState::done, count, ""};
}

bool release_backport(const std::string& sandbox, bool* busy) {
  *busy = false;
  std::lock_guard<std::mutex> lock(sessions_mu);
  bool released = true;
  for (auto it = sessions.begin(); it != sessions.end();) {
    if (it->sandbox != sandbox) {
      ++it;
      continue;
    }
    const std::size_t count = it->destinations.size();
    const int status = namespace_status(*it);
    if (status > 0) {
      PANPLAY_DEBUG(it->title_id + " 的 " + std::to_string(count) + " 条 backport 重定向随沙盒一起没了");
      it = sessions.erase(it);
      continue;
    }
    int failure = status < 0 ? (errno != 0 ? errno : EIO) : 0;
    if (status == 0) {
      const int fd = open_control();
      failure = fd < 0 ? errno : delete_all(*it, fd);
      if (fd >= 0) close(fd);
    }
    if (failure == 0) {
      PANPLAY_DEBUG("已撤掉 " + it->title_id + " 的 " + std::to_string(count) + " 条 backport 重定向");
      it = sessions.erase(it);
      continue;
    }
    released = false;
    if (failure == EBUSY) *busy = true;
    else panplay::log_warn(it->title_id + " 的 backport 重定向先留着（" + errno_text(failure) + "），沙盒没了会一起没");
    ++it;
  }
  return released;
}

bool backport_in_use(const std::string& dir) {
  const fs::path wanted = fs::u8path(dir).lexically_normal();
  const auto overlaps = [&](const std::string& root) {
    const fs::path held = fs::u8path(root).lexically_normal();
    const auto inside = [](const fs::path& outer, const fs::path& inner) {
      const auto rel = inner.lexically_relative(outer);
      return !rel.empty() && *rel.begin() != "..";
    };
    return inside(held, wanted) || inside(wanted, held);
  };
  std::lock_guard<std::mutex> lock(sessions_mu);
  for (auto it = sessions.begin(); it != sessions.end();) {
    if (!overlaps(it->backport)) {
      ++it;
      continue;
    }
    // 命名空间确认没了的记录顺手丢掉，免得一次没删成的记录永远挡着删除。
    if (namespace_status(*it) > 0) {
      it = sessions.erase(it);
      continue;
    }
    return true;
  }
  return false;
}

#endif
