#include "directory_metadata.hpp"

#include "panplay/json.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <string>

namespace {

using panplay::DriveEntry;
using panplay::DrivePlugin;
constexpr std::size_t kMaxParam = 1u << 20;

std::string fail(std::string& error, const std::string& message) {
  error = message;
  return {};
}

// 先核对偏移和长度再开流。即使服务器忽略 Range 也只取指定字节。
std::string part(DrivePlugin& drive, const DriveEntry& file, std::uint64_t offset, std::size_t size, std::string& error) {
  if (file.file_id.empty() || file.size <= 0 || size == 0 || size > kMaxParam ||
      offset >= static_cast<std::uint64_t>(file.size) || size > static_cast<std::uint64_t>(file.size) - offset) {
    return fail(error, "游戏资料超出文件范围或过大");
  }
  auto stream = drive.open_range(file.file_id, static_cast<std::int64_t>(offset), size, &error);
  if (!error.empty()) return {};
  if (!stream) return fail(error, "无法读取游戏资料");
  std::string bytes(size, '\0');
  for (std::size_t pos = 0; pos < size;) {
    const auto got = stream->read(reinterpret_cast<std::uint8_t*>(bytes.data()) + pos, size - pos, &error);
    if (!error.empty()) return {};
    if (got == 0 || got > size - pos) return fail(error, "游戏资料不完整");
    pos += got;
  }
  return bytes;
}

std::string upper(std::string s) {
  for (char& c : s) {
    if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
  }
  return s;
}

bool letters(const std::string& s) { return s.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == std::string::npos; }
bool digits(const std::string& s) { return s.find_first_not_of("0123456789") == std::string::npos; }

std::string param_id(std::string data, std::string& error) {
  if (!error.empty()) return {};
  if (data.compare(0, 3, "\xEF\xBB\xBF") == 0) data.erase(0, 3);
  // 网盘中的 JSON 来自作者。解析器采用递归，先限制嵌套层数并拒绝一个文件中的多份资料。
  int depth = 0;
  bool quoted = false;
  for (std::size_t i = 0; i < data.size(); ++i) {
    const char c = data[i];
    if (quoted && c == '\\') {
      ++i;
    } else if (c == '"') {
      quoted = !quoted;
    } else if (!quoted && (c == '{' || c == '[')) {
      if (++depth > 64) return fail(error, "param.json 嵌套过深");
    } else if (!quoted && (c == '}' || c == ']') && --depth == 0) {
      if (data.find_first_not_of(" \t\r\n", i + 1) != std::string::npos) return fail(error, "param.json 末尾有多余内容");
      break;
    }
  }
  const auto param = panplay::Json::parse(data, &error);
  if (!error.empty() || param.type != panplay::Json::Type::object) return fail(error, "无法解析 param.json");
  std::string id = upper(param.str("titleId"));
  const auto first = id.find_first_not_of(" \t\r\n");
  if (first != std::string::npos) id = id.substr(first, id.find_last_not_of(" \t\r\n") - first + 1);
  if (id.size() != 9 || !letters(id.substr(0, 4)) || !digits(id.substr(4))) return fail(error, "param.json 的 titleId 无效");
  if (id == "PANP00001") return fail(error, "不能使用盘游桌面图标占用的编号");
  return id;
}

std::uint32_t be32(const std::string& bytes, std::size_t off) {
  std::uint32_t value = 0;
  for (int i = 0; i < 4; ++i) value = (value << 8) | static_cast<unsigned char>(bytes[off + i]);
  return value;
}

// 与盘架 server/pkg-metadata.mjs 一致，FIH 中 CNT 的位置为小端 64 位。
// 表项为大端，偏移相对 CNT。只读明文 param.json，不请求图标或游戏内容。
std::string package_id(DrivePlugin& drive, const DriveEntry& file, std::string& error) {
  const auto head = part(drive, file, 0, 0x60, error);
  if (!error.empty()) return {};
  if (head.compare(0, 4, "\x7f" "FIH") != 0) return fail(error, "仅支持独立的 PS5 本体 PKG");
  std::uint64_t base = 0;
  for (int i = 7; i >= 0; --i) base = (base << 8) | static_cast<unsigned char>(head[0x58 + i]);
  const auto cnt = part(drive, file, base, 0x80, error);
  if (!error.empty()) return {};
  if (cnt.compare(0, 4, "\x7f" "CNT") != 0) return fail(error, "找不到 PKG 的 CNT 元数据头");
  const auto count = be32(cnt, 0x10);
  const auto start = be32(cnt, 0x18);
  if (!count || count > 2048 || start < cnt.size()) return fail(error, "PKG 元数据表无效");
  const auto table = part(drive, file, base + start, count * 32, error);
  if (!error.empty()) return {};
  bool has_param = false, has_icon = false;
  std::uint32_t offset = 0, size = 0;
  for (std::size_t pos = 0; pos < table.size(); pos += 32) {
    const auto id = be32(table, pos);
    if (id == 0x0407 || id == 0x0408 || id == 0x1008) return fail(error, "不能将更新包作为独立游戏安装");
    if (id == 0x1200) {
      if (has_icon) return fail(error, "PKG 图标表项重复");
      has_icon = true;
    }
    if (id != 0x2000) continue;
    if (has_param) return fail(error, "PKG 中有多个 param.json");
    has_param = true;
    offset = be32(table, pos + 16);
    size = be32(table, pos + 20);
  }
  if (!has_param || !size || size > kMaxParam) return fail(error, "PKG 缺少有效的 param.json");
  const auto id = param_id(part(drive, file, base + offset, size, error), error);
  if (!error.empty()) return {};
  const auto content = upper(cnt.substr(0x40, 17));
  if (!letters(content.substr(0, 2)) || !digits(content.substr(2, 4)) || content[6] != '-' ||
      content.substr(7, 9) != id || content[16] != '_') return fail(error, "PKG 包头的游戏编号缺失或与 param.json 不符");
  return id;
}

std::string folder_id(DrivePlugin& drive, const DriveEntry& dir, std::string& error) {
  const auto root = drive.list(dir.path, &error);
  if (!error.empty()) return {};
  const auto is_param = [](const auto& e) { return !e.is_dir && upper(e.name) == "PARAM.JSON"; };
  // 原样安装用 sce_sys/param.json，根目录里可能另有同名说明文件。
  const auto sce = std::find_if(root.begin(), root.end(), [](const auto& e) { return e.is_dir && upper(e.name) == "SCE_SYS"; });
  if (sce != root.end()) {
    const auto files = drive.list(dir.path + "/" + sce->name, &error);
    if (!error.empty()) return {};
    const auto p = std::find_if(files.begin(), files.end(), is_param);
    if (p != files.end()) return param_id(part(drive, *p, 0, p->size, error), error);
  }
  const auto p = std::find_if(root.begin(), root.end(), is_param);
  if (p == root.end()) return fail(error, "游戏目录中未找到 param.json");
  return param_id(part(drive, *p, 0, p->size, error), error);
}

}  // namespace

std::string directory_title_id(DrivePlugin& drive, const DriveEntry& entry, const std::string& format, std::string* error) {
  std::string local;
  std::string& reason = error ? *error : local;
  reason.clear();
  if (format == "pkg" && !entry.is_dir) return package_id(drive, entry, reason);
  if (format == "folder" && entry.is_dir && !entry.path.empty()) return folder_id(drive, entry, reason);
  return fail(reason, "网盘副本类型与目录来源的格式不符");
}

int run_directory_metadata_self_test() {
  const auto bad = [](const char* message) {
    std::cerr << "目录游戏编号自测失败：" << message << "\n";
    return 1;
  };
  // 对大文件只提供四段字节，任何超读或多读都会报错。
  struct SparseDrive final : DrivePlugin {
    std::map<std::string, std::vector<DriveEntry>> dirs;
    std::map<std::int64_t, std::string> parts;
    int reads = 0;
    bool whole = false;
    std::string id() const override { return "sparse"; }
    std::string display_name() const override { return id(); }
    panplay::LoginChallenge start_login() override { return {}; }
    panplay::LoginPoll poll_login(const panplay::LoginChallenge&) override { return {}; }
    bool session_valid() override { return false; }
    void logout() override {}
    std::vector<DriveEntry> list(const std::string& path, std::string*) override { return dirs[path]; }
    panplay::ShareTransfer transfer_share(const std::string&, const std::string&, const std::string&) override {
      whole = true;
      return {};
    }
    panplay::ReadResult read_at(const std::string& id, std::int64_t off, std::size_t size) override {
      ++reads;
      const auto it = parts.find(off);
      if (id != "123" || it == parts.end() || it->second.size() != size) return {{}, 0, "读取范围不匹配"};
      return {{it->second.begin(), it->second.end()}, 206, ""};
    }
  } drive;
  if (drive.transfer_share_item("5demo", "", "9007199254740993", "/test").error.empty() || drive.whole) {
    return bad("不支持单项的插件不能转存整份分享");
  }
  constexpr std::int64_t base = 0x100010000LL;
  const std::string json = R"({"titleId":"demo00001"})";
  auto& head = drive.parts[0];
  head.resize(0x60);
  head.replace(0, 4, "\x7f" "FIH");
  head[0x5a] = head[0x5c] = 1;
  auto& cnt = drive.parts[base];
  cnt.resize(0x80);
  cnt.replace(0, 4, "\x7f" "CNT");
  cnt.replace(0x40, 17, "AA0001-DEMO00001_");
  cnt[0x13] = 2;
  cnt[0x1a] = 6;
  auto& table = drive.parts[base + 0x600];
  table.resize(64);
  table[2] = 0x20;
  table[18] = 8;
  table[23] = static_cast<char>(json.size());
  table[34] = 0x12;
  drive.parts[base + 0x800] = json;
  const DriveEntry pkg{"123", "OTHER.pkg", "/test/OTHER.pkg", false, base + 0x1000, ""};
  std::string error;
  const auto read_pkg = [&] { return directory_title_id(drive, pkg, "pkg", &error); };
  if (read_pkg() != "DEMO00001" || !error.empty() || drive.reads != 4) return bad("64 位偏移或按需读取");
  cnt[0x4f] = '2';
  if (!read_pkg().empty() || error.empty()) return bad("包头编号不一致");
  cnt[0x4f] = '1';
  table[34] = 0x20;
  if (!read_pkg().empty() || error.empty()) return bad("重复的 param.json");
  table[34] = 0x04;
  table[35] = 7;
  if (!read_pkg().empty() || error.empty()) return bad("把更新包当作本体");
  head[0x5f] = static_cast<char>(0xff);
  drive.reads = 0;
  if (!read_pkg().empty() || error.empty() || drive.reads != 1) return bad("越界的 CNT 偏移");
  const DriveEntry dir{"1", "PPSA00002", "/test/PPSA00002", true, 0, ""};
  const DriveEntry param{"123", "param.json", "", false, static_cast<std::int64_t>(json.size()), ""};
  drive.dirs[dir.path] = {{"1", "sce_sys", "", true, 0, ""}, {"2", "param.json", "", false, 1, ""}};
  drive.dirs[dir.path + "/sce_sys"] = {param};
  drive.parts[0] = json;
  const auto read_dir = [&] { return directory_title_id(drive, dir, "folder", &error); };
  if (read_dir() != "DEMO00001" || !error.empty()) return bad("sce_sys 应优先于根目录和文件名");
  drive.dirs[dir.path] = {param};
  if (read_dir() != "DEMO00001" || !error.empty()) return bad("根目录 param.json");
  drive.parts[0] = R"({"titleId":"PANP00001"})";
  if (!read_dir().empty() || error.empty()) return bad("保留编号");
  for (const auto& invalid : {json + json, std::string(1000, '[') + std::string(1000, ']')}) {
    drive.parts[0] = invalid;
    drive.dirs[dir.path][0].size = static_cast<std::int64_t>(invalid.size());
    if (!read_dir().empty() || error.empty()) return bad("多份或过深的 JSON");
  }
  drive.dirs[dir.path].clear();
  if (!read_dir().empty() || error.empty()) return bad("没有 param.json 时按目录名猜编号");
  return 0;
}
