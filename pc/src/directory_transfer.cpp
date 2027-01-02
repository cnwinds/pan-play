#include "directory_transfer.hpp"

#include "directory_metadata.hpp"
#include "shelf_library.hpp"

#include "panplay/library.hpp"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <random>
#include <thread>
#include <utility>

namespace {

using panplay::CancelToken;
using panplay::DriveEntry;
using panplay::DrivePlugin;
using panplay::join_storage_path;

std::string lower(std::string text) {
  for (auto& c : text) {
    if ('A' <= c && c <= 'Z') c += 'a' - 'A';
  }
  return text;
}

bool safe_name(const std::string& name) {
  return !name.empty() && name != "." && name != ".." && name.find_first_of("/\\\r\n") == std::string::npos &&
         name.find('\0') == std::string::npos;
}

bool matches(const DriveEntry& item, const std::string& path) {
  return item.name == path.substr(path.rfind('/') + 1) && (item.path.empty() || item.path == path);
}

std::string temp_path() {
  std::random_device random;
  // 用普通目录名，避免网盘拒绝以点号开头的路径。
  std::string path = "/盘游/pick-";
  for (int i = 0; i < 4; ++i) {
    const auto bits = random();
    for (int shift = 0; shift < 32; shift += 4) path += "0123456789abcdef"[(bits >> shift) & 15];
  }
  return path;
}

DriveEntry find_dir(DrivePlugin& drive, const std::string& parent, const std::string& path, std::string& error) {
  error.clear();
  const auto entries = drive.list(parent, &error);
  if (error.empty()) {
    for (const auto& child : entries) {
      if (child.is_dir && matches(child, path)) return child;
    }
  }
  return {};
}

// 临时目录必须仍是本次新建的那个。不能因网络超时或取消删除最终目录或同路径的新文件。
struct Staging {
  DrivePlugin& drive;
  std::string& cleanup;
  const std::string path = temp_path();
  std::string id = {};

  ~Staging() {
    if (id.empty()) return;
    std::string why;
    const auto dir = find_dir(drive, "/盘游", path, why);
    if (why.empty() && dir.file_id == id) {
      std::string trash;
      why = drive.remove_path(path, &trash);
      if (!trash.empty()) cleanup += "。临时目录已移至 " + trash;
    }
    if (!why.empty()) cleanup += "。未能确认临时目录已清理，请检查 " + path;
  }
};

// 目录来源记录的是所有文件的字节总和，含说明和图标，不能用安装器的压缩包大小代替。
std::string check_tree(DrivePlugin& drive, const std::string& dir, std::int64_t& left, CancelToken& cancel, int depth = 0) {
  if (depth > 32) return "转存的文件夹层级过深";
  if (cancel.cancelled()) return "已暂停";
  std::string error;
  const auto entries = drive.list(dir, &error);
  if (!error.empty()) return error;
  bool archive = false, eboot = false, sce = false;
  for (const auto& child : entries) {
    if (cancel.cancelled()) return "已暂停";
    const auto path = join_storage_path(dir, child.name);
    if (!safe_name(child.name) || !matches(child, path)) return "转存的子目录路径异常";
    auto name = lower(child.name);
    if (child.is_dir) {
      if (name == "sce_sys") sce = true;
      error = check_tree(drive, path, left, cancel, depth + 1);
      if (!error.empty()) return error;
    } else {
      if (child.size < 0 || child.size > left || panplay::is_package_name(name)) return "文件夹内容已变化，请同步资源库";
      left -= child.size;
      if (depth != 0 || child.size == 0) continue;
      if (name == "eboot.bin") eboot = true;
      const auto ends = [&](const std::string& ext) {
        return name.size() > ext.size() && name.compare(name.size() - ext.size(), ext.size(), ext) == 0;
      };
      if (ends(".001")) name.resize(name.size() - 4);
      if (ends(".rar") || ends(".zip") || ends(".7z")) archive = true;
    }
  }
  if (depth == 0 && !archive && !(eboot && sce)) return "文件夹缺少可安装的压缩包或程序";
  return "";
}

std::string check_package(const DriveEntry& file, const DirectoryItem& item) {
  if (file.is_dir || file.size != item.size || !panplay::is_package_name(file.name)) return "转存的 PKG 格式或大小不符";
  if (!item.md5.empty() && !file.content_hash.empty() && lower(file.content_hash) != lower(item.md5)) {
    return "转存的 PKG 内容已变化，请同步资源库";
  }
  return "";
}

std::string install_copy(DrivePlugin& drive, const std::string& root, const std::string& surl, const std::string& pwd,
                         const DirectoryItem& item, CancelToken& cancel,
                         const DirectoryCheck& check, std::string& key, std::string& cleanup) {
  const bool pkg = item.format == "pkg";
  if (cancel.cancelled()) return "已暂停";
  if (root.empty() || root.front() != '/' || (root + "/").find("/../") != std::string::npos ||
      item.size <= 0 || !safe_name(item.filename) || surl.empty() || item.file_id.size() > 20 ||
      item.file_id.empty() || item.file_id.front() == '0' || item.file_id.find_first_not_of("0123456789") != std::string::npos ||
      (!pkg && item.format != "folder") || (pkg && !panplay::is_package_name(item.filename))) {
    return "目录条目无效，请重新同步资源库";
  }
  std::string error;
  const auto folder = pkg ? "@pkg" : "@folder";
  Staging stage{drive, cleanup};
  const auto dest = pkg ? stage.path + "/" + folder : stage.path;
  const auto transfer = drive.transfer_share_item(surl, pwd, item.file_id, dest);
  stage.id = transfer.created_dir_id;
  if (!transfer.error.empty()) return transfer.error;

  const auto top = find_dir(drive, "/盘游", stage.path, error);
  if (!error.empty()) return error;
  if (stage.id.empty() || top.file_id != stage.id) return "无法确认转存的临时目录";
  if (cancel.cancelled()) return "已暂停";
  const auto entries = drive.list(dest, &error);
  if (!error.empty()) return error;
  const auto path = join_storage_path(dest, item.filename);
  if (entries.size() != 1 || !matches(entries.front(), path) || entries.front().is_dir == pkg) {
    return "网盘副本与选中的文件或目录不一致，请同步资源库";
  }
  auto copy = entries.front();
  copy.path = path;
  if (pkg) {
    error = check_package(copy, item);
  } else {
    auto left = item.size;
    error = check_tree(drive, path, left, cancel);
    if (error.empty() && left != 0) error = "转存的目录大小已变化，请同步资源库";
  }
  if (!error.empty()) return error;
  if (cancel.cancelled()) return "已暂停";
  const auto serial = directory_title_id(drive, copy, item.format, &error);
  if (!error.empty()) return error;
  // 从文件名推断的 hint_serial 仅供展示。按包内真实编号查冲突，已核实过的编号不能变化。
  if (serial.empty() || (!item.serial.empty() && item.serial != serial)) return "实际游戏编号与目录来源不一致，请同步资源库";
  if (cancel.cancelled()) return "已暂停";
  if (!pkg && item.filename != folder) {
    error = drive.move_path(path, join_storage_path(stage.path, folder));
    if (!error.empty()) return "整理文件夹失败：" + error;
  }
  const auto children = drive.list(stage.path, &error);
  if (!error.empty()) return error;
  if (children.size() != 1 || !children.front().is_dir || !matches(children.front(), join_storage_path(stage.path, folder))) {
    return "临时目录内容已变化，请重新选择";
  }
  auto existing = drive.list(root, &error);
  if (error.size() >= 8 && error.compare(error.size() - 8, 8, "errno=-9") == 0) {
    error = drive.ensure_directory(root);
    if (error.empty()) existing = drive.list(root, &error);
  }
  if (!error.empty()) return "无法核对游戏库目录：" + error;
  if (cancel.cancelled()) return "已暂停";
  bool isolated = false;
  if (check) {
    error = check(serial, isolated);
    if (!error.empty()) return error;
  }
  // 每个目录版本只能有自己的副本。别的游戏只占用相同编号时，保留它并另选目录。
  const auto dedicated = serial + "-pp-" + item.id;
  const auto known = item.copy_key();
  const auto dedicated_lower = lower(dedicated);
  for (const auto& entry : existing) {
    const auto other = panplay::game_key(entry.name);
    if ((!known.empty() && other == known) || lower(entry.name) == dedicated_lower) {
      return "网盘已有这个版本，请刷新列表后从详情安装";
    }
    if (known.empty() && panplay::find_title_id(entry.name) == serial) isolated = true;
  }
  if (isolated && panplay::game_key(dedicated) != dedicated) return "无法区分同编号的网盘副本，请同步资源库";
  key = isolated ? dedicated : serial;
  if (cancel.cancelled()) return "已暂停";
  const auto before = find_dir(drive, "/盘游", stage.path, error);
  if (!error.empty()) return error;
  if (before.file_id != stage.id) return "临时目录已变化，已停止加入";
  if (cancel.cancelled()) return "已暂停";
  const auto target = join_storage_path(root, key);
  const auto move_error = drive.move_path(stage.path, target);
  // 移动响应可能超时，列表也可能暂未刷新。只重查，不再发起移动；一旦提交，即使暂停也要确认结果。
  for (const int delay_ms : {0, 200, 500, 1000}) {
    if (delay_ms) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    const auto after = find_dir(drive, root, target, error);
    if (after.file_id == stage.id) {
      stage.id.clear();
      return "";
    }
    if (!after.file_id.empty()) return "目标目录已被其他内容占用，请先检查 " + target;
  }
  const auto detail = move_error.empty() ? error : move_error;
  return "未能确认游戏目录已移至 " + target + "，请先检查网盘" + (detail.empty() ? "" : "（" + detail + "）");
}

}  // namespace

std::string transfer_directory_item(DrivePlugin& drive, const std::string& root, const std::string& surl,
                                    const std::string& pwd, const DirectoryItem& item, CancelToken& cancel,
                                    const DirectoryCheck& check, std::string* error) {
  std::string key, cleanup;
  const auto reason = install_copy(drive, root, surl, pwd, item, cancel, check, key, cleanup);
  if (error) *error = reason + cleanup;
  return reason.empty() ? key : "";
}

int run_directory_transfer_self_test() {
  struct TestDrive final : DrivePlugin {
    std::map<std::string, DriveEntry> files;
    std::string param = R"({"titleId":"DEMO00520"})";
    std::string package = std::string(1024, '\0');
    std::string temp;
    int requests = 0;
    int removed = 0;
    bool replace_temp = false;
    bool missing_id = false;
    bool race = false;
    int moves = 0, checks = 0, hidden = 0;
    bool move_timeout = false;
    CancelToken* stop = nullptr;

    TestDrive() {
      package.replace(0, 4, "\x7f" "FIH");
      package[0x59] = 1;
      package.replace(0x100, 4, "\x7f" "CNT");
      package[0x113] = 1;
      package[0x11a] = 1;
      package.replace(0x140, 17, "AA0001-DEMO00520_");
      package[0x202] = 0x20;
      package[0x212] = 2;
      package[0x217] = static_cast<char>(param.size());
      package.replace(0x300, param.size(), param);
    }
    std::string id() const override { return "test"; }
    std::string display_name() const override { return id(); }
    panplay::LoginChallenge start_login() override { return {}; }
    panplay::LoginPoll poll_login(const panplay::LoginChallenge&) override { return {}; }
    bool session_valid() override { return true; }
    void logout() override {}
    void put(const std::string& path, const std::string& id, std::int64_t size = -1) {
      files[path] = {id, path.substr(path.rfind('/') + 1), path, size < 0, std::max<std::int64_t>(size, 0), "aa"};
    }
    std::vector<DriveEntry> list(const std::string& path, std::string* error) override {
      std::vector<DriveEntry> rows;
      if (path == "/lib" && moves && ++checks <= hidden) {
        if (checks == 1) *error = "查询超时";
        return {};
      }
      if (!files.count(path)) *error = "未找到 errno=-9";
      for (const auto& [key, file] : files) {
        if (key.substr(0, key.rfind('/')) == path) rows.push_back(file);
      }
      return rows;
    }
    std::string ensure_directory(const std::string& path) override {
      put(path, "root");
      return "";
    }
    panplay::ReadResult read_at(const std::string& id, std::int64_t offset, std::size_t length) override {
      const auto& data = id == "pkg" ? package : param;
      const auto bytes = data.substr(static_cast<std::size_t>(offset), length);
      return {{bytes.begin(), bytes.end()}, 206, ""};
    }
    panplay::ShareTransfer transfer_share_item(const std::string&, const std::string&, const std::string& id,
                                               const std::string& dest) override {
      ++requests;
      const bool file = panplay::variant_format(dest) == "pkg";
      temp = file ? panplay::game_dir_of(dest) : dest;
      if (id != "9007199254740993" || temp.rfind("/盘游/pick-", 0) != 0) {
        return {{}, "选错文件或临时目录", true, false, {}};
      }
      put("/盘游", "parent");
      put(temp, replace_temp ? "other" : "mine");
      if (file) {
        put(dest, "variant");
        put(dest + "/demo.pkg", "pkg", package.size());
      } else {
        put(dest + "/demo", "dir");
        put(dest + "/demo/sce_sys", "sce");
        put(dest + "/demo/sce_sys/param.json", "meta", param.size());
        put(dest + "/demo/eboot.bin", "eboot", 7);
      }
      if (stop) stop->cancel();
      return {{}, "", false, false, missing_id ? "" : "mine"};
    }
    std::string move_path(const std::string& from, const std::string& to) override {
      if (from == temp) ++moves;
      if (race && from == temp) put(to, "external");
      if (!files.count(from) || files.count(to)) return "目标已存在";
      const auto snapshot = files;
      for (const auto& [key, file] : snapshot) {
        if (key == from || key.rfind(from + "/", 0) == 0) {
          files.erase(key);
          put(to + key.substr(from.size()), file.file_id, file.is_dir ? -1 : file.size);
        }
      }
      return from == temp && move_timeout ? "响应超时" : "";
    }
    std::string remove_path(const std::string& path, std::string*) override {
      ++removed;
      if (path != temp || !files.count(path) || files[path].file_id != "mine") return "异常清理";
      for (auto i = files.begin(); i != files.end();) {
        if (i->first == path || i->first.rfind(path + "/", 0) == 0) i = files.erase(i);
        else ++i;
      }
      return "";
    }
  };
  const auto bad = [](const char* message) {
    std::cerr << "目录单项转存自测失败：" << message << "\n";
    return 1;
  };
  DirectoryItem item;
  item.file_id = "9007199254740993";
  item.filename = "demo.pkg";
  item.format = "pkg";
  item.md5 = "AA";
  item.hint_serial = "DEMO00520";
  item.size = 1024;
  std::string error;
  const auto run = [&](TestDrive& drive, const std::string& conflict = "", bool listed = false) {
    CancelToken cancel;
    return transfer_directory_item(drive, "/lib", "5sample", "", item, cancel,
                                   [&](const auto& id, bool& isolated) {
                                     isolated = listed;
                                     return id == "DEMO00520" ? conflict : "编号错误";
                                   }, &error);
  };
  TestDrive pkg;
  if (run(pkg) != "DEMO00520" || !pkg.files.count("/lib/DEMO00520/@pkg/demo.pkg") || pkg.requests != 1 ||
      !error.empty() || pkg.removed != 0) return bad("单文件 PKG 和新建游戏库目录");
  if (!run(pkg).empty() || error.empty() || pkg.removed != 1 || !pkg.files.count("/lib/DEMO00520/@pkg/demo.pkg")) {
    return bad("同编号的现有副本应保留");
  }
  item.id = std::string(32, 'a');
  const auto dedicated = "DEMO00520-pp-" + item.id;
  const auto target = "/lib/" + dedicated;
  TestDrive listed;
  if (run(listed, "", true) != dedicated || !listed.files.count(target + "/@pkg/demo.pkg") ||
      listed.files.count("/lib/DEMO00520") || listed.removed) return bad("资源库同号、网盘未转存时使用独立目录");
  TestDrive shared;
  shared.put("/lib", "root");
  shared.put("/lib/DEMO00520", "original");
  shared.put("/lib/DEMO00520/@pkg", "original-pkg");
  if (run(shared) != dedicated || !shared.files.count(target + "/@pkg/demo.pkg") ||
      shared.files.at("/lib/DEMO00520/@pkg").file_id != "original-pkg" || shared.removed) {
    return bad("保留网盘同编号原副本并另存");
  }
  if (!run(shared).empty() || error.empty() || shared.moves != 1 || shared.removed != 1 ||
      shared.files.at(target).file_id != "mine" || shared.files.at("/lib/DEMO00520").file_id != "original") {
    return bad("同一版本不能重复转存");
  }
  item.serial = "DEMO00520";
  if (!run(pkg).empty() || error.empty() || pkg.moves != 1 || pkg.removed != 2 ||
      !pkg.files.count("/lib/DEMO00520/@pkg/demo.pkg")) return bad("已知副本不能重复转存到独立目录");
  item.serial.clear();
  TestDrive occupied;
  occupied.race = true;
  if (!run(occupied, "", true).empty() || error.empty() || occupied.removed != 1 ||
      occupied.files[target].file_id != "external") return bad("独立目录移动时已被其他副本占用");
  TestDrive delayed;
  delayed.move_timeout = true;
  delayed.hidden = 2;
  if (run(delayed) != "DEMO00520" || !error.empty() || delayed.moves != 1 || delayed.checks != 3 ||
      delayed.removed != 0) return bad("移动超时且目录延迟可见时按文件编号复核");
  TestDrive invisible;
  invisible.hidden = 10;
  if (!run(invisible).empty() || error.empty() || invisible.moves != 1 || invisible.checks != 4 ||
      invisible.removed != 0 || !invisible.files.count("/lib/DEMO00520")) return bad("无法确认时有限次重查，保留已移动的副本");
  TestDrive rejected;
  if (!run(rejected, "编号被占用", true).empty() || error != "编号被占用" || rejected.removed != 1 ||
      rejected.files.count(rejected.temp)) return bad("编号占用时只清理本次临时目录");
  TestDrive paused;
  CancelToken cancel;
  paused.stop = &cancel;
  if (!transfer_directory_item(paused, "/lib", "5sample", "", item, cancel, {}, &error).empty() ||
      error != "已暂停" || paused.removed != 1) return bad("转存过程中取消");
  TestDrive changed;
  changed.replace_temp = true;
  if (!run(changed).empty() || error.empty() || changed.removed != 0) return bad("不能清理已被替换的临时目录");
  TestDrive unconfirmed;
  unconfirmed.missing_id = true;
  if (!run(unconfirmed).empty() || error.empty() || unconfirmed.removed || unconfirmed.moves) {
    return bad("不能仅根据路径接管编号未确认的临时目录");
  }
  TestDrive race;
  race.race = true;
  if (!run(race).empty() || error.empty() || race.removed != 1 || race.files["/lib/DEMO00520"].file_id != "external") {
    return bad("移动时已有同名目录");
  }
  TestDrive mismatch;
  item.md5 = "bb";
  if (!run(mismatch).empty() || error.empty() || mismatch.removed != 1) return bad("PKG 校验值不符");
  item.md5.clear();
  item.hint_serial = "DEMO00521";
  if (run(mismatch) != "DEMO00520" || !error.empty() || !mismatch.files.count("/lib/DEMO00520/@pkg/demo.pkg")) {
    return bad("文件名提示不符时依据包内实际编号查冲突和落盘");
  }
  TestDrive changed_id;
  item.serial = "DEMO00521";
  if (!run(changed_id).empty() || error.empty() || changed_id.removed != 1 || changed_id.moves) {
    return bad("已核实编号与包内编号不符");
  }
  item.serial.clear();
  TestDrive folder;
  item.format = "folder";
  item.filename = "demo";
  item.hint_serial.clear();
  item.size = folder.param.size() + 7;
  if (run(folder) != "DEMO00520" || !folder.files.count("/lib/DEMO00520/@folder/sce_sys/param.json") ||
      !error.empty()) return bad("目录大小和改名");
  TestDrive listed_folder;
  if (run(listed_folder, "", true) != dedicated || !listed_folder.files.count(target + "/@folder/sce_sys/param.json") ||
      listed_folder.removed) return bad("相同编号的目录版另存后仍保留 @folder");
  TestDrive wrong_size;
  ++item.size;
  if (!run(wrong_size).empty() || error.empty() || wrong_size.removed != 1) return bad("目录大小不符");
  return 0;
}
