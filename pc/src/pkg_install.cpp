#include "pkg_install.hpp"

#include "pkg_server.hpp"
#include "ps5_appinst.hpp"

#include "panplay/app_paths.hpp"
#include "panplay/download.hpp"
#include "panplay/json.hpp"
#include "panplay/library.hpp"
#include "panplay/trace.hpp"

#if defined(PANPLAY_PS5)
#include "ps5_nsfs.hpp"
#include "ps5_titles.hpp"
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>
#include <tuple>

namespace fs = std::filesystem;

namespace {

constexpr char kInterrupted[] = "interrupted";
constexpr unsigned kBaseMissing = 0x80A20004u;
// 安装进度和读包都这么久没动静，算卡住了。
constexpr auto kStallLimit = std::chrono::minutes(20);
// 安装接口收下包以后，状态一直是 none 这么多秒，算没开始装。
constexpr int kNoneLimitSeconds = 120;
// 压缩包里的 PKG 先原样解到存放位置下的这个目录（ADR 0014）。以 .panplay 开头，游戏库不当它是游戏。
constexpr char kAreaDir[] = ".panplay-pkg";

std::string lower(std::string text) {
  for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return text;
}

std::int64_t bytes_of(const panplay::ArchiveSet& set) {
  std::int64_t bytes = 0;
  for (const auto& part : set.parts) bytes += part.size;
  return bytes;
}

bool archive_format(const std::string& format) { return format == "zip" || format == "rar" || format == "7z"; }

bool looks_like_dlc(const std::string& name) {
  const std::string text = lower(name);
  for (const char* word : {"dlc", "addon", "add-on", "unlock", "追加", "解锁"}) {
    if (text.find(word) != std::string::npos) return true;
  }
  return false;
}

int role_rank(const std::string& role) { return role == "main" ? 0 : role == "backport" ? 2 : 1; }

std::string megabytes(std::int64_t bytes) { return std::to_string((bytes + (1 << 20) - 1) >> 20) + " MB"; }

double steady_seconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

#if defined(PANPLAY_PS5)
bool console_has_app(const std::string& title_id) { return console_app_installed(title_id); }

std::string console_install(const std::string& uri, const std::string& name, std::string* content_id) {
  std::string error = load_app_inst_util();
  if (error.empty()) error = with_shellcore_auth([&] { return install_package(uri, name, content_id); });
  return error;
}

std::string console_progress(const std::string& content_id, PackageProgress* progress) {
  return with_shellcore_auth([&] { return package_install_progress(content_id, progress); });
}

std::string console_error_text(int code) { return installer_error_text(code); }

std::string console_uninstall(const std::string& title_id) {
  if (!console_app_installed(title_id)) return "";
  if (running_app_title_id() == title_id) return kTitleBusyError;
  std::string error = load_app_inst_util();
  if (error.empty()) error = with_privileged_auth([&] { return uninstall_app(title_id); });
  return error;
}

// 游戏正开着、backport 的散文件正重定向在游戏里（ADR 0015）时，backport 目录不能删、不能换。
bool backport_busy(const fs::path& dir) { return backport_in_use(dir.u8string()); }
#else
constexpr char kConsoleOnly[] = "这是 fPKG 安装包，要交给主机的安装接口装：用主机上运行的盘游装";

bool console_has_app(const std::string&) { return false; }
std::string console_install(const std::string&, const std::string&, std::string*) { return kConsoleOnly; }
std::string console_progress(const std::string&, PackageProgress*) { return kConsoleOnly; }
std::string console_error_text(int code) { return "安装接口返回 " + std::to_string(code); }
std::string console_uninstall(const std::string&) { return ""; }
bool backport_busy(const fs::path&) { return false; }
constexpr const char* kTitleBusyError = "游戏正在运行，先关掉游戏再试";
#endif

struct Outcome {
  std::string error;
  bool auto_resume = false;
  bool retryable = true;
};

Outcome from_install(const panplay::InstallResult& result) {
  if (result.status == "interrupted") return {kInterrupted};
  return {result.message.empty() ? "解压失败" : result.message, result.auto_resume, result.retryable};
}

bool wait_or_cancel(const panplay::CancelToken* cancel, int milliseconds) {
  for (int waited = 0; waited < milliseconds; waited += 100) {
    if (cancel != nullptr && cancel->cancelled()) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  return cancel == nullptr || !cancel->cancelled();
}

struct Waited {
  std::string error;
  bool auto_resume = false;
  // 主机上还没有这款游戏（补丁比本体先装了）。
  bool base_missing = false;
};

using Tick = std::function<void(const PackageProgress& progress, const PackageServing& served)>;

// 把本机服务上的一个包交给安装接口，每秒查一次进度，等到装好。title_id 用来在查不到进度时看游戏是不是已经在主机上。
Waited install_and_wait(const std::string& url, const std::string& name, std::int64_t size, const std::string& title_id,
                        const panplay::CancelToken* cancel, const Tick& tick, std::string* content_id) {
  Waited waited;
  std::string id;
  waited.error = console_install(url, name, &id);
  if (!waited.error.empty()) {
    waited.base_missing = waited.error == console_error_text(static_cast<int>(kBaseMissing));
    return waited;
  }
  *content_id = id;
  auto last_change = std::chrono::steady_clock::now();
  std::tuple<std::uint64_t, std::uint32_t, std::int64_t, std::string> last;
  int none_seconds = 0;
  int query_failures = 0;
  for (;;) {
    if (!wait_or_cancel(cancel, 1000)) {
      waited.error = kInterrupted;
      return waited;
    }
    const PackageServing served = package_serving(url);
    PackageProgress progress;
    const std::string query = id.empty() ? "安装接口没给内容 ID" : console_progress(id, &progress);
    if (query.empty()) {
      query_failures = 0;
      if (progress.status == "playable") return waited;
      if (progress.status == "error") {
        if (!served.error.empty()) {
          waited.error = "从网盘读安装包出错：" + served.error;
          waited.auto_resume = true;
          return waited;
        }
        waited.error = progress.error_code != 0 ? console_error_text(progress.error_code) : "主机没有装上";
        waited.base_missing = static_cast<unsigned>(progress.error_code) == kBaseMissing;
        return waited;
      }
      if (progress.status.empty() || progress.status == "none") {
        if (++none_seconds > kNoneLimitSeconds) {
          // 装过的包再交一次，接口照样收下，可能就查不到进度。
          if (served.sent == 0 && console_has_app(title_id)) {
            panplay::log_info(name + " 交给主机后一直查不到进度，游戏已经在主机上，当作已经装过");
            return waited;
          }
          waited.error = "主机的安装服务一直没开始装（状态 " + (progress.status.empty() ? std::string("空") : progress.status) + "）";
          waited.auto_resume = true;
          return waited;
        }
      } else {
        none_seconds = 0;
      }
    } else if (id.empty()) {
      // 查不了进度：包整个读完、安静一分钟就当装好了。
      if (size > 0 && served.furthest >= size && served.connections == 0 && steady_seconds() - served.active_at > 60) {
        panplay::log_warn(name + " 查不了安装进度，主机已经读完整个包，当作装好了");
        return waited;
      }
    } else if (++query_failures >= 60) {
      waited.error = "一分钟查不到安装进度：" + query;
      waited.auto_resume = true;
      return waited;
    }
    tick(progress, served);
    const auto key = std::make_tuple(progress.downloaded, progress.promote, served.sent, progress.status);
    const auto now = std::chrono::steady_clock::now();
    if (key != last) {
      last = key;
      last_change = now;
    } else if (now - last_change > kStallLimit) {
      waited.error = "20 分钟没有进展";
      waited.auto_resume = true;
      return waited;
    }
  }
}

// 交给主机安装时界面上的一句话。含「在主机上安装」，界面按主机安装阶段画。
std::string console_text(const std::string& name, const PackageProgress& progress) {
  const std::string head = "在主机上安装 " + name;
  if (progress.status == "promoting") {
    return head + "：装进系统" + (progress.promote > 0 && progress.promote <= 100 ? " " + std::to_string(progress.promote) + "%" : "…");
  }
  if (progress.status == "transferring" && progress.total > 0 && progress.downloaded > 0) {
    return head + "：读包 " + std::to_string(std::min<std::uint64_t>(100, progress.downloaded * 100 / progress.total)) + "%";
  }
  return head + "…";
}

struct LocalFile {
  fs::path path;
  // 相对目录的路径，用 / 分隔。
  std::string rel;
  std::int64_t size = 0;
};

// 目录下的文件，跳过盘游自己的 .panplay 开头的文件。
std::vector<LocalFile> files_under(const fs::path& root) {
  std::vector<LocalFile> files;
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::error_code item_ec;
    if (!it->is_regular_file(item_ec)) continue;
    const std::string name = it->path().filename().u8string();
    if (name.rfind(".panplay", 0) == 0) continue;
    const auto size = static_cast<std::int64_t>(it->file_size(item_ec));
    if (item_ec) continue;
    files.push_back({it->path(), it->path().lexically_relative(root).generic_u8string(), size});
  }
  std::sort(files.begin(), files.end(), [](const LocalFile& left, const LocalFile& right) {
    return panplay::natural_compare(left.rel, right.rel) < 0;
  });
  return files;
}

std::string read_header(const fs::path& path, std::vector<std::uint8_t>* bytes) {
  std::ifstream in(path, std::ios::binary);
  bytes->assign(16, 0);
  in.read(reinterpret_cast<char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
  bytes->resize(static_cast<std::size_t>(in.gcount()));
  return in || in.eof() ? "" : "读不了";
}

// 挪到 backports 里：同一个盘上直接改名，跨盘时复制后删掉原来的。
std::string move_file(const fs::path& from, const fs::path& to) {
  std::error_code ec;
  fs::create_directories(to.parent_path(), ec);
  ec.clear();
  fs::rename(from, to, ec);
  if (!ec) return "";
  ec.clear();
  fs::copy_file(from, to, fs::copy_options::overwrite_existing, ec);
  if (ec) return "放不进 " + to.u8string() + "：" + ec.message();
  fs::remove(from, ec);
  return "";
}

std::mutex handoff_mu;

fs::path handoff_file() { return panplay::app_data_dir() / "console-handoffs.json"; }

std::set<std::string> read_handoffs() {
  std::set<std::string> folders;
  std::ifstream in(handoff_file(), std::ios::binary);
  std::stringstream text;
  text << in.rdbuf();
  const panplay::Json json = panplay::Json::parse(text.str(), nullptr);
  if (const panplay::Json* list = json.get("folders")) {
    for (const auto& item : list->array) {
      if (!item.text.empty()) folders.insert(item.text);
    }
  }
  return folders;
}

void write_handoffs(const std::set<std::string>& folders) {
  std::string json = "{\"folders\":[";
  for (const auto& folder : folders) json += std::string(json.back() == '[' ? "" : ",") + "\"" + panplay::json_escape(folder) + "\"";
  std::ofstream out(handoff_file(), std::ios::binary | std::ios::trunc);
  out << json << "]}";
  if (!out.flush()) panplay::log_warn("记不下正在交给主机安装的游戏，中断后可能要先在主机上删掉它才能重装");
}

}  // namespace

void remember_console_handoff(const std::string& folder) {
  if (folder.empty()) return;
  std::lock_guard<std::mutex> lock(handoff_mu);
  auto folders = read_handoffs();
  if (folders.insert(folder).second) write_handoffs(folders);
}

bool has_console_handoff(const std::string& folder) {
  std::lock_guard<std::mutex> lock(handoff_mu);
  return !folder.empty() && read_handoffs().count(folder) != 0;
}

void forget_console_handoff(const std::string& folder) {
  std::lock_guard<std::mutex> lock(handoff_mu);
  auto folders = read_handoffs();
  if (folders.erase(folder) != 0) write_handoffs(folders);
}

std::string check_package_header(const std::uint8_t* bytes, std::size_t size) {
  if (size < 4) return "文件太短，不是安装包";
  const std::string magic(reinterpret_cast<const char*>(bytes), 4);
  if (magic == "\x7F" "FIH" || magic == "\x7F" "LIH" || magic == "\x7F" "CNT") return "";
  return "不是 PS5/PS4 的安装包（文件头不对）";
}

std::string backport_root(const std::vector<std::string>& paths) {
  std::string root;
  if (paths.empty()) return root;
  for (;;) {
    std::string top;
    for (const auto& path : paths) {
      const auto slash = path.find('/', root.size());
      if (slash == std::string::npos) return root;
      const std::string head = path.substr(root.size(), slash - root.size());
      if (top.empty()) top = head;
      else if (head != top) return root;
    }
    const std::string name = lower(top);
    if (name == "fakelib" || name == "sce_module" || name == "sce_sys" || name == "decrypted") return root;
    root += top + "/";
  }
}

std::vector<PkgStep> guess_pkg_steps(const std::vector<panplay::ArchiveSet>& sets) {
  std::vector<PkgStep> steps;
  const panplay::ArchiveSet* main = nullptr;
  const auto usable = [](const panplay::ArchiveSet& set) {
    return !set.parts.empty() && (set.format == "pkg" || archive_format(set.format));
  };
  for (const auto& set : sets) {
    if (usable(set) && (main == nullptr || bytes_of(set) > bytes_of(*main))) main = &set;
  }
  if (main == nullptr) return steps;
  steps.push_back({"main", *main});
  std::vector<PkgStep> others;
  for (const auto& set : sets) {
    if (&set != main && usable(set)) others.push_back({looks_like_dlc(set.parts.front().name) ? "dlc" : "patch", set});
  }
  std::stable_sort(others.begin(), others.end(), [](const PkgStep& left, const PkgStep& right) {
    if (left.role != right.role) return left.role == "patch";
    return panplay::natural_compare(left.set.parts.front().path, right.set.parts.front().path) < 0;
  });
  steps.insert(steps.end(), others.begin(), others.end());
  return steps;
}

std::vector<PkgStep> plan_pkg_steps(const ShelfPlan& plan, const std::vector<panplay::ArchiveSet>& layers) {
  std::vector<PkgStep> steps;
  const std::size_t count = std::min(plan.layers.size(), layers.size());
  for (std::size_t i = 0; i < count; ++i) {
    const std::string& role = plan.layers[i].role;
    steps.push_back({i == 0 ? "main" : role.empty() || role == "main" ? "patch" : role, layers[i]});
  }
  std::stable_sort(steps.begin(), steps.end(),
                   [](const PkgStep& left, const PkgStep& right) { return role_rank(left.role) < role_rank(right.role); });
  return steps;
}

panplay::InstallResult install_pkg_game(std::shared_ptr<panplay::DrivePlugin> drive, panplay::InstallSink& sink,
                                        const PkgInstallRequest& request) {
  panplay::InstallResult result;
  const auto fail = [&](const Outcome& outcome) {
    const bool interrupted = outcome.error == kInterrupted;
    result.status = interrupted ? "interrupted" : "error";
    result.message = interrupted ? "已中断，再次执行安装会继续" : outcome.error;
    result.retryable = interrupted || outcome.retryable;
    result.auto_resume = !interrupted && outcome.auto_resume;
    return result;
  };
#if !defined(PANPLAY_PS5)
  return fail({kConsoleOnly, false, false});
#endif
  const std::string folder = panplay::install_folder_name(request.source_dir);
  const std::string title_id = panplay::find_title_id(folder);
  if (folder.empty()) return fail({"游戏目录名不能作为存放目录", false, false});
  if (request.local_root.empty()) return fail({"装 fPKG 要把存放位置设成主机上的文件夹", false, false});
  if (request.steps.empty() || request.steps.front().role != "main") return fail({"这个 fPKG 资源里找不到游戏本体", false, false});

  // 存放位置里只放完成标记：别的格式装好的、别的工具放进来的同名文件夹不能当成 fPKG 版接着用。
  const std::string game_root = panplay::join_storage_path(request.prefix, folder);
  std::string size_error;
  const bool has_marker = sink.file_size(panplay::join_storage_path(game_root, ".panplay-done.json"), &size_error) >= 0;
  if (has_marker) {
    const auto old_variant = panplay::installed_variant(sink, request.prefix, request.source_dir);
    if ((old_variant && *old_variant != panplay::variant_format(request.source_dir)) ||
        panplay::installed_kind(sink, request.prefix, request.source_dir) != "pkg") {
      return fail({"这款游戏已经装了别的格式，要换成 fPKG 版得先删除已装的", false, false});
    }
  } else {
    std::string list_error;
    const auto children = sink.list_children(request.prefix, &list_error);
    if (std::find(children.begin(), children.end(), folder) != children.end()) {
      return fail({"存放位置里已经有 " + folder + " 文件夹（不是盘游按 fPKG 装的），先删掉再装 fPKG 版", false, false});
    }
  }
  // 以前按压缩包解到一半留下的暂存区用不上了，留着游戏会一直算没装完。
  panplay::discard_install(sink, request.prefix, request.source_dir);

  // 已经装好、主机上也还在的步骤不重装；游戏在主机上被删掉了就全部重装。backport 有一层要放就全部重放。
  const bool app_present = !title_id.empty() && console_has_app(title_id);
  const std::vector<std::string> done_ids =
      has_marker && app_present ? panplay::installed_sets(sink, request.prefix, request.source_dir) : std::vector<std::string>{};
  std::vector<std::string> content_ids = has_marker && app_present
                                             ? panplay::installed_content_ids(sink, request.prefix, request.source_dir)
                                             : std::vector<std::string>{};
  std::vector<const PkgStep*> wanted;
  for (const auto& step : request.steps) {
    if (step.role != "main" && request.skip_sets.count(panplay::archive_set_id(step.set)) != 0) continue;
    wanted.push_back(&step);
  }
  std::vector<bool> finished(wanted.size());
  bool backport_todo = false;
  for (std::size_t i = 0; i < wanted.size(); ++i) {
    finished[i] = std::find(done_ids.begin(), done_ids.end(), panplay::archive_set_id(wanted[i]->set)) != done_ids.end();
    if (!finished[i] && wanted[i]->role == "backport") backport_todo = true;
  }
  for (std::size_t i = 0; i < wanted.size(); ++i) {
    if (backport_todo && wanted[i]->role == "backport") finished[i] = false;
  }
  if (backport_todo && title_id.empty()) return fail({"目录名里没有 Title ID，不知道 backport 该放进哪个文件夹", false, false});
  std::int64_t total = 0;
  int todo = 0;
  for (std::size_t i = 0; i < wanted.size(); ++i) {
    if (finished[i]) continue;
    total += bytes_of(wanted[i]->set);
    ++todo;
  }
  const auto write_marker = [&]() {
    std::vector<panplay::ArchiveSet> sets;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
      if (finished[i]) sets.push_back(wanted[i]->set);
    }
    return panplay::write_package_marker(sink, request.prefix, request.source_dir, drive->id(), sets, content_ids);
  };
  if (todo == 0) {
    if (const std::string error = write_marker(); !error.empty()) return fail({"写完成标记失败：" + error, true});
    result.status = "already";
    result.message = "已安装 " + folder;
    return result;
  }

  std::int64_t base = 0;
  const auto report = [&](const panplay::InstallResult& snapshot) {
    result.bytes_done = snapshot.bytes_done;
    result.bytes_total = snapshot.bytes_total;
    if (request.on_progress) request.on_progress(snapshot);
  };
  const auto send = [&](const std::string& message, std::int64_t done) {
    panplay::InstallResult snapshot;
    snapshot.message = message;
    snapshot.bytes_done = std::min(done, total);
    snapshot.bytes_total = total;
    report(snapshot);
  };
  send("正在读取压缩包…", 0);

  const std::string area_prefix = panplay::join_storage_path(request.prefix, kAreaDir);
  const std::string area_dir = panplay::join_storage_path(area_prefix, folder);
  const fs::path area_path = fs::u8path(request.local_root) / fs::u8path(area_dir.substr(area_dir.find_first_not_of('/')));
  const auto clean_area = [&]() {
    sink.remove_tree(area_dir);
    sink.remove_tree(panplay::join_storage_path(area_prefix, ".panplay-staging/" + folder));
    sink.remove_dir(panplay::join_storage_path(area_prefix, ".panplay-staging"));
    sink.remove_dir(area_prefix);
  };

  // 压缩包原样解到 .panplay-pkg/<文件夹>，上次解好的同一组直接用；中断了下次接着解。
  const auto extract_raw = [&](const PkgStep& step) -> Outcome {
    const std::int64_t step_bytes = bytes_of(step.set);
    if (!panplay::install_current(sink, area_prefix, request.source_dir, {step.set})) sink.remove_tree(area_dir);
    panplay::InstallRequest extract;
    extract.source_dir = request.source_dir;
    extract.plan = panplay::InstallPlan{{step.set}, {}, {}};
    extract.dest_prefix = area_prefix;
    extract.raw = true;
    extract.cancel = request.cancel;
    extract.download = request.download;
    extract.max_dictionary = request.max_dictionary;
    extract.on_progress = [&](const panplay::InstallResult& snapshot) {
      panplay::InstallResult out = snapshot;
      out.bytes_total = total;
      out.bytes_done = base + std::min(snapshot.bytes_done, step_bytes);
      report(out);
    };
    const panplay::InstallResult extracted = panplay::install_game(*drive, sink, extract);
    if (extracted.status != "installed" && extracted.status != "already") return from_install(extracted);
    return {};
  };

  int packages_done = 0;
  const auto remember_id = [&](const std::string& id) {
    if (!id.empty() && std::find(content_ids.begin(), content_ids.end(), id) == content_ids.end()) content_ids.push_back(id);
  };

  // 网盘里的 PKG 一个个经本机服务交给安装接口，边下边装。
  const auto install_drive_set = [&](const PkgStep& step) -> Outcome {
    std::int64_t offset = 0;
    for (std::size_t k = 0; k < step.set.parts.size(); ++k) {
      const panplay::DriveEntry& part = step.set.parts[k];
      const std::string count =
          step.set.parts.size() > 1 ? "（" + std::to_string(k + 1) + "/" + std::to_string(step.set.parts.size()) + "）" : "";
      const panplay::ReadResult head = drive->read_at(part.file_id, 0, 16);
      if (!head.error.empty()) return {"从网盘读 " + part.name + " 失败：" + head.error, true};
      if (auto error = check_package_header(head.bytes.data(), head.bytes.size()); !error.empty()) {
        return {part.name + error, false, false};
      }
      std::string serve_error;
      const std::string url =
          serve_package(drive_package_source(drive, part, request.cancel, request.download), part.name, &serve_error);
      if (url.empty()) return {serve_error, true};
      if (step.role == "main") remember_console_handoff(folder);
      panplay::log_info("把网盘里的 " + part.name + "（" + megabytes(part.size) + "）交给主机安装");
      std::string id;
      const Waited waited = install_and_wait(
          url, part.name, part.size, title_id, request.cancel,
          [&](const PackageProgress& progress, const PackageServing& served) {
            const std::int64_t got =
                std::min(part.size, std::max(served.sent, static_cast<std::int64_t>(progress.downloaded)));
            if (got < part.size && progress.status != "promoting") send("正在安装", base + offset + got);
            else send(console_text(part.name + count, progress), base + offset + part.size);
          },
          &id);
      stop_serving(url);
      if (waited.error == kInterrupted) return {kInterrupted};
      if (!waited.error.empty()) return {part.name + "：" + waited.error, waited.auto_resume};
      remember_id(id);
      ++packages_done;
      offset += part.size;
      panplay::log_info("主机装好了 " + part.name + (id.empty() ? "" : "（" + id + "）"));
    }
    return {};
  };

  // 压缩包里的 PKG：解出来后大的先装（多半是本体），补丁比本体先交上去被拒的，等这一轮装完再装一次。
  const auto install_archived_set = [&](const PkgStep& step) -> Outcome {
    const std::int64_t step_bytes = bytes_of(step.set);
    if (Outcome extracted = extract_raw(step); !extracted.error.empty()) return extracted;
    std::vector<LocalFile> waiting;
    for (auto& file : files_under(area_path)) {
      if (panplay::is_package_name(file.rel) && file.size > 0) waiting.push_back(std::move(file));
    }
    std::stable_sort(waiting.begin(), waiting.end(), [](const LocalFile& left, const LocalFile& right) { return left.size > right.size; });
    const std::size_t found = waiting.size();
    int installed = 0;
    for (int pass = 0; pass < 2 && !waiting.empty(); ++pass) {
      std::vector<LocalFile> deferred;
      for (const auto& file : waiting) {
        const std::string name = file.path.filename().u8string();
        std::vector<std::uint8_t> head;
        read_header(file.path, &head);
        if (auto error = check_package_header(head.data(), head.size()); !error.empty()) {
          panplay::log_warn("压缩包里的 " + file.rel + " " + error + "，跳过");
          continue;
        }
        std::string serve_error;
        const std::string url = serve_package(local_package_source(file.path.u8string(), file.size), name, &serve_error);
        if (url.empty()) return {serve_error, true};
        const std::string count = found > 1 ? "（" + std::to_string(installed + 1) + "/" + std::to_string(found) + "）" : "";
        if (step.role == "main") remember_console_handoff(folder);
        panplay::log_info("把压缩包里的 " + file.rel + "（" + megabytes(file.size) + "）交给主机安装");
        std::string id;
        const Waited waited = install_and_wait(
            url, name, file.size, title_id, request.cancel,
            [&](const PackageProgress& progress, const PackageServing&) {
              send(console_text(name + count, progress), base + step_bytes);
            },
            &id);
        stop_serving(url);
        if (waited.error == kInterrupted) return {kInterrupted};
        if (!waited.error.empty()) {
          if (waited.base_missing && pass == 0) {
            deferred.push_back(file);
            continue;
          }
          return {name + "：" + waited.error, waited.auto_resume};
        }
        remember_id(id);
        ++installed;
        ++packages_done;
        panplay::log_info("主机装好了 " + file.rel + (id.empty() ? "" : "（" + id + "）"));
      }
      waiting = std::move(deferred);
    }
    if (installed == 0) {
      if (step.role == "main") return {"压缩包里没有能装的 PKG 安装包", false, false};
      panplay::log_warn(step.set.parts.front().name + " 里没有能装的 PKG，跳过");
    }
    sink.remove_tree(area_dir);
    return {};
  };

  // backport 放进 backports/<Title ID>：压缩包解开后挪过去，散文件直接下载过去。第一次放之前清掉旧的。
  const fs::path backport_dir = fs::u8path(request.backports_root) / fs::u8path(title_id);
  bool backports_cleared = false;
  const auto place_backport = [&](const PkgStep& step) -> Outcome {
    const std::int64_t step_bytes = bytes_of(step.set);
    std::error_code ec;
    if (!backports_cleared) {
      if (backport_busy(backport_dir)) return {std::string(kTitleBusyError) + "：backport 正用在游戏里"};
      fs::remove_all(backport_dir, ec);
      backports_cleared = true;
    }
    if (step.set.format == "files") {
      const std::string source = request.source_dir + "/";
      std::vector<std::string> rels;
      for (const auto& part : step.set.parts) {
        rels.push_back(part.path.rfind(source, 0) == 0 ? part.path.substr(source.size()) : part.name);
      }
      const std::string root = backport_root(rels);
      std::int64_t offset = 0;
      std::vector<std::uint8_t> buffer(1u << 20);
      for (std::size_t k = 0; k < step.set.parts.size(); ++k) {
        const panplay::DriveEntry& part = step.set.parts[k];
        const fs::path target = backport_dir / fs::u8path(rels[k].substr(root.size()));
        fs::create_directories(target.parent_path(), ec);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) return {"写不进 " + target.u8string()};
        panplay::DownloadSession session(*drive, {{part.file_id, 0, part.size, part.size}}, request.cancel, request.download);
        for (std::int64_t got = 0; got < part.size;) {
          std::string error;
          const std::size_t n = session.read(buffer.data(), static_cast<std::size_t>(std::min<std::int64_t>(
                                                                 static_cast<std::int64_t>(buffer.size()), part.size - got)),
                                             &error);
          if (n == 0) {
            if (request.cancel != nullptr && request.cancel->cancelled()) return {kInterrupted};
            return {"从网盘下载 " + part.name + " 失败：" + (error.empty() ? "数据提前结束" : error), true};
          }
          out.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(n));
          if (!out) return {"写不进 " + target.u8string()};
          got += static_cast<std::int64_t>(n);
          send("正在安装", base + offset + got);
        }
        offset += part.size;
      }
    } else if (archive_format(step.set.format)) {
      if (Outcome extracted = extract_raw(step); !extracted.error.empty()) return extracted;
      send("正在把 backport 放进 " + backport_dir.generic_u8string() + "…", base + step_bytes);
      const auto files = files_under(area_path);
      std::vector<std::string> rels;
      for (const auto& file : files) rels.push_back(file.rel);
      const std::string root = backport_root(rels);
      for (const auto& file : files) {
        if (auto error = move_file(file.path, backport_dir / fs::u8path(file.rel.substr(root.size()))); !error.empty()) {
          return {error};
        }
      }
      sink.remove_tree(area_dir);
    } else {
      return {"backport 层里是 PKG 安装包，不知道该怎么放", false, false};
    }
    panplay::log_info("backport 放进了 " + backport_dir.generic_u8string());
    return {};
  };

  bool placed_backport = false;
  for (std::size_t i = 0; i < wanted.size(); ++i) {
    if (finished[i]) continue;
    const PkgStep& step = *wanted[i];
    Outcome outcome;
    if (step.role == "backport") {
      outcome = place_backport(step);
      placed_backport = outcome.error.empty();
    } else if (step.set.format == "pkg") {
      outcome = install_drive_set(step);
    } else if (archive_format(step.set.format)) {
      outcome = install_archived_set(step);
    } else {
      outcome = {"认不出 " + step.set.parts.front().name + " 这一组是什么，装不了", false, false};
    }
    if (!outcome.error.empty()) {
      if (outcome.error != kInterrupted) panplay::log_warn("fPKG 安装停在 " + step.set.parts.front().name + "：" + outcome.error);
      return fail(outcome);
    }
    base += bytes_of(step.set);
    finished[i] = true;
    if (const std::string error = write_marker(); !error.empty()) return fail({"写完成标记失败：" + error, true});
    // 有完成标记就认得出是自己装的了。
    if (step.role == "main") forget_console_handoff(folder);
  }
  clean_area();
  result.status = "installed";
  result.bytes_done = total;
  result.bytes_total = total;
  result.message = "已安装 " + folder + "，主机装好 " + std::to_string(packages_done) + " 个包" +
                   (placed_backport ? "，backport 已放好" : "");
  return result;
}

std::string uninstall_pkg_title(const std::string& title_id, const std::string& backports_root) {
  if (title_id.empty()) return "";
  const fs::path backport = fs::u8path(backports_root) / fs::u8path(title_id);
  if (backport_busy(backport)) return kTitleBusyError;
  if (const std::string error = console_uninstall(title_id); !error.empty()) return error;
  std::error_code ec;
  fs::remove_all(backport, ec);
  return "";
}

int run_pkg_install_self_test() {
  const auto fail = [](const std::string& what) {
    std::cerr << "fPKG 安装自测失败：" << what << "\n";
    return 1;
  };
  const std::uint8_t fih[] = {0x7F, 'F', 'I', 'H', 0, 0};
  const std::uint8_t lih[] = {0x7F, 'L', 'I', 'H'};
  const std::uint8_t zip[] = {'P', 'K', 3, 4};
  if (!check_package_header(fih, sizeof(fih)).empty() || !check_package_header(lih, sizeof(lih)).empty()) {
    return fail("认不出 PS5 安装包的文件头");
  }
  if (check_package_header(zip, sizeof(zip)).empty() || check_package_header(fih, 2).empty()) return fail("不是安装包的也认成了");

  if (backport_root({"PPSA01234-bp/fakelib/libc.prx", "PPSA01234-bp/eboot.bin"}) != "PPSA01234-bp/") return fail("没去掉外包目录");
  if (backport_root({"fakelib/a.sprx", "fakelib/b.sprx"}) != "") return fail("fakelib 不该当外包目录");
  if (backport_root({"x/y/sce_module/libc.prx"}) != "x/y/") return fail("多层外包目录没去干净");
  if (backport_root({"a/eboot.bin", "b/eboot.bin"}) != "") return fail("不同目录不该有外包");
  if (backport_root({"eboot.bin"}) != "") return fail("单个文件不该有外包");

  const auto entry = [](const std::string& path, std::int64_t size) {
    panplay::DriveEntry item;
    item.path = path;
    item.name = path.substr(path.find_last_of('/') + 1);
    item.size = size;
    return item;
  };
  const panplay::ArchiveSet base{"pkg", {entry("/g/@pkg/Game.pkg", 9000)}};
  const panplay::ArchiveSet patch2{"pkg", {entry("/g/@pkg/Update-v1.10.pkg", 3000)}};
  const panplay::ArchiveSet patch1{"pkg", {entry("/g/@pkg/Update-v1.02.pkg", 2000)}};
  const panplay::ArchiveSet dlc{"pkg", {entry("/g/@pkg/DLC-Pack.pkg", 100)}};
  const panplay::ArchiveSet loose{"files", {entry("/g/@pkg/bp/fakelib/libc.prx", 10)}};
  const auto guessed = guess_pkg_steps({dlc, patch2, base, patch1, loose});
  if (guessed.size() != 4 || guessed[0].set.parts.front().name != "Game.pkg" || guessed[1].role != "patch" ||
      guessed[1].set.parts.front().name != "Update-v1.02.pkg" || guessed[2].set.parts.front().name != "Update-v1.10.pkg" ||
      guessed[3].role != "dlc") {
    return fail("没有编排时猜的顺序不对");
  }

  ShelfPlan plan;
  plan.kind = "pkg";
  for (const char* role : {"main", "backport", "dlc", "patch"}) {
    ShelfPlanLayer layer;
    layer.role = role;
    plan.layers.push_back(layer);
  }
  const auto planned = plan_pkg_steps(plan, {base, loose, dlc, patch1});
  if (planned.size() != 4 || planned[0].role != "main" || planned[1].role != "dlc" || planned[2].role != "patch" ||
      planned[3].role != "backport" || planned[3].set.format != "files") {
    return fail("照编排排的顺序不对");
  }

  const std::string copy = "DEMO00520-pp-" + std::string(32, 'a');
  forget_console_handoff(copy);
  forget_console_handoff("DEMO00520");
  if (has_console_handoff(copy) || has_console_handoff("")) return fail("没交给主机的也算交过");
  remember_console_handoff(copy);
  remember_console_handoff(copy);
  remember_console_handoff("");
  if (!has_console_handoff(copy) || has_console_handoff("DEMO00520")) return fail("交给主机的记录没按副本分开");
  remember_console_handoff("DEMO00520");
  forget_console_handoff(copy);
  if (has_console_handoff(copy) || !has_console_handoff("DEMO00520")) return fail("清交接记录时影响了别的副本");
  forget_console_handoff("DEMO00520");
  if (has_console_handoff("DEMO00520")) return fail("交接记录没清掉");
  std::cout << "fPKG 安装自测通过\n";
  return 0;
}
