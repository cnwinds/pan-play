#include "shelf_library.hpp"

#include "panplay/app_paths.hpp"
#include "panplay/json.hpp"
#include "panplay/trace.hpp"

#include <chrono>
#include <condition_variable>
#include <ctime>
#include <fstream>
#include <mutex>
#include <map>
#include <sstream>
#include <unordered_set>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;

// 盘架按这个位置写，改了要两边一起改。
const std::string kLibraryDir = "/盘游";
const std::string kLibraryName = "资源库.json";
constexpr auto kRefreshEvery = std::chrono::minutes(30);
constexpr auto kStaleAfter = std::chrono::minutes(5);
constexpr std::int64_t kMaxFileBytes = 32 << 20;

std::mutex mu;
std::condition_variable wake;
bool started = false;
bool refresh_wanted = true;
Clock::time_point refreshed_at;
std::shared_ptr<const ShelfLibrary> current;
// 网盘上的文件上次读到的 fs_id；盘架覆盖写一次 fs_id 就变，没变的不重读。
std::string seen_file_id;
std::int64_t fetched_at = 0;
std::string last_error;

bool valid_hex_id(const std::string& id) {
  return id.size() == 32 && id.find_first_not_of("0123456789abcdef") == std::string::npos;
}

bool valid_serial(const std::string& value) {
  return value.size() == 9 && value != "PANP00001" &&
         value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 4 &&
         value.find_first_not_of("0123456789", 4) == std::string::npos;
}

void read_directory_shares(const panplay::Json& doc, ShelfLibrary& library) {
  const auto* shares = doc.get("directory_shares");
  if (!shares) return;
  std::unordered_set<std::string> seen, accepted;
  for (const auto& entry : shares->array) {
    const auto* items = entry.get("items");
    DirectoryShare share{entry.str("source_id"), entry.str("surl"), entry.str("pwd"), {}};
    if (!items || share.surl.size() < 3 || share.surl.size() > 101 ||
        (share.surl.front() != '1' && share.surl.front() != '5') ||
        share.surl.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != std::string::npos ||
        (!share.pwd.empty() && (share.pwd.size() != 4 ||
          share.pwd.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string::npos))) continue;
    bool enabled = false;
    for (const auto& source : library.sources) {
      if (source.id == share.source_id && source.kind == "baidu_share") enabled = true;
    }
    if (!enabled || !accepted.insert(share.source_id).second) continue;
    for (const auto& row : items->array) {
      DirectoryItem item;
      item.source_id = share.source_id;
      item.id = row.str("id");
      item.group = row.str("group");
      item.file_id = row.str("file_id");
      item.filename = row.str("filename");
      item.name = row.str("name");
      item.format = row.str("format");
      item.variant = row.str("variant");
      item.archived = row.boolean_or("archived", false);
      item.md5 = row.str("md5");
      item.hint_serial = row.str("hint_serial");
      const auto bytes = row.num("size");
      if (!valid_hex_id(item.id) || !valid_hex_id(item.group) ||
          item.file_id.empty() || item.file_id.size() > 20 || item.file_id.front() == '0' ||
          item.file_id.find_first_not_of("0123456789") != std::string::npos ||
          item.filename.empty() || item.filename == "." || item.filename == ".." ||
          item.filename.find_first_of("/\\\r\n") != std::string::npos || item.filename.find('\0') != std::string::npos ||
          item.name.empty() || (item.format != "pkg" && item.format != "folder") ||
          !(bytes > 0 && bytes <= 9007199254740991.0) || static_cast<std::int64_t>(bytes) != bytes ||
          (!item.hint_serial.empty() && !valid_serial(item.hint_serial)) ||
          (!item.md5.empty() && !valid_hex_id(item.md5)) || !seen.insert(item.id).second) continue;
      item.size = static_cast<std::int64_t>(bytes);
      const auto serial = row.str("serial");
      const auto* game = library.find(serial);
      const auto* variant = library.variant(serial, item.format);
      if (valid_serial(serial) && game && game->homebrew() && variant && variant->source_id == item.source_id) {
        item.serial = serial;
      }
      share.items.push_back(std::move(item));
    }
    if (!share.items.empty()) library.directory_shares.push_back(std::move(share));
  }
}

// 本机核实的编号只关联同一转存目录和同一文件修订。盘架发布的正式条目优先。
struct DirectoryCopy {
  std::string serial;
  bool isolated = false;
};
using CopyIds = std::map<std::string, DirectoryCopy>;

std::filesystem::path copies_path() { return panplay::app_data_dir() / "directory-copies.json"; }

CopyIds read_copies(const std::string& root) {
  CopyIds ids;
  std::ifstream file(copies_path(), std::ios::binary);
  if (!file) return ids;
  std::stringstream text;
  text << file.rdbuf();
  const auto doc = panplay::Json::parse(text.str(), nullptr);
  const auto* rows = doc.get("copies");
  if (doc.str("root") == root && rows) {
    for (const auto& row : rows->array) {
      if (valid_hex_id(row.str("id")) && valid_serial(row.str("serial"))) {
        ids[row.str("id")] = {row.str("serial"), row.boolean_or("isolated", false)};
      }
    }
  }
  return ids;
}

void apply_copies(ShelfLibrary& library, const CopyIds& ids) {
  for (auto& share : library.directory_shares) {
    for (auto& item : share.items) {
      const auto it = ids.find(item.id);
      if (!item.serial.empty() || it == ids.end()) continue;
      const auto& copy = it->second;
      if (!copy.isolated && library.find(copy.serial)) continue;
      item.serial = copy.serial;
      item.isolated = copy.isolated;
      ShelfGame game;
      game.title_id = item.copy_key();
      game.kind = "homebrew";
      game.name = item.name;
      game.info.name_origin = "directory";
      game.info.variant_label = item.variant;
      for (const auto& source : library.sources) {
        if (source.id == item.source_id) game.info.source_name = source.name;
      }
      ShelfVariant variant;
      variant.format = item.format;
      variant.size = item.size;
      variant.source_id = item.source_id;
      game.variants.push_back(std::move(variant));
      library.games.push_back(std::move(game));
    }
  }
}

std::filesystem::path cache_file() { return panplay::app_data_dir() / "shelf-library.json"; }

std::string read_cache() {
  std::ifstream in(cache_file(), std::ios::binary);
  std::stringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

void write_cache(const std::string& text) {
  const auto path = cache_file();
  auto temp = path;
  temp += ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    out << text;
    if (!out) return;
  }
  std::error_code ec;
  std::filesystem::rename(temp, path, ec);
}

// 返回出错原因；网盘上还没有这个文件（盘架没开或还没发布过）不算错。
std::string pull(panplay::DrivePlugin& drive, const std::function<void()>& on_change) {
  std::string error;
  const auto entries = drive.list(kLibraryDir, &error);
  if (!error.empty()) return error.find("errno=-9") == std::string::npos ? error : "";
  for (const auto& entry : entries) {
    if (entry.is_dir || entry.name != kLibraryName) continue;
    {
      std::lock_guard<std::mutex> lock(mu);
      if (entry.file_id == seen_file_id) return "";
    }
    if (entry.size <= 0 || entry.size > kMaxFileBytes) return "资源库文件大小不对：" + std::to_string(entry.size);
    const panplay::ReadResult read = drive.read_at(entry.file_id, 0, static_cast<std::size_t>(entry.size));
    if (!read.error.empty()) return "读资源库失败：" + read.error;
    const std::string text(read.bytes.begin(), read.bytes.end());
    std::string parse_error;
    auto library = parse_shelf_library(text, &parse_error);
    if (!library) return "资源库读不懂：" + parse_error;
    write_cache(text);
    const std::size_t count = library->game_count();
    {
      std::lock_guard<std::mutex> lock(mu);
      apply_copies(*library, read_copies(library->library_dir));
      current = std::move(library);
      seen_file_id = entry.file_id;
      fetched_at = static_cast<std::int64_t>(std::time(nullptr));
    }
    panplay::log_info("读到盘架的资源库：" + std::to_string(count) + " 款游戏");
    on_change();
    return "";
  }
  return "";
}

void sync_loop(const std::function<std::shared_ptr<panplay::DrivePlugin>()>& open_drive,
               const std::function<void()>& on_change) {
  bool failing = false;
  std::this_thread::sleep_for(std::chrono::seconds(3));
  while (true) {
    {
      std::unique_lock<std::mutex> lock(mu);
      while (!refresh_wanted && Clock::now() < refreshed_at + kRefreshEvery) {
        wake.wait_until(lock, refreshed_at + kRefreshEvery);
      }
      refresh_wanted = false;
      refreshed_at = Clock::now();
    }
    const auto drive = open_drive();
    if (!drive || !drive->session_valid()) continue;
    const std::string error = pull(*drive, on_change);
    {
      std::lock_guard<std::mutex> lock(mu);
      last_error = error;
    }
    // 断网时每 30 分钟都会失败，只在第一次记警告，恢复时再记一行。
    if (!error.empty() && !failing) panplay::log_warn("没能读到盘架的资源库：" + error + "（恢复之前不再重复记）");
    else if (error.empty() && failing) panplay::log_info("又能读到盘架的资源库了");
    failing = !error.empty();
  }
}

}  // namespace

std::string shelf_root(std::string path) {
  while (path.size() > 1 && path.back() == '/') path.pop_back();
  return path;
}

std::size_t ShelfLibrary::game_count() const {
  std::unordered_set<std::string> groups, copies;
  for (const auto& share : directory_shares) {
    for (const auto& item : share.items) {
      groups.insert(item.group);
      if (!item.serial.empty()) copies.insert(item.copy_key());
    }
  }
  return games.size() - copies.size() + groups.size();
}

const DirectoryItem* ShelfLibrary::directory_item(const std::string& path, const DirectoryShare** owner) const {
  if (path.rfind(kDirectoryPrefix, 0) != 0) return nullptr;
  const auto id = path.substr(sizeof(kDirectoryPrefix) - 1);
  if (!valid_hex_id(id)) return nullptr;
  for (const auto& share : directory_shares) {
    for (const auto& item : share.items) {
      if (item.id != id) continue;
      if (owner) *owner = &share;
      return &item;
    }
  }
  return nullptr;
}

void remember_directory_copy(const DirectoryItem& item, const std::string& serial, const std::string& root,
                             bool isolated) {
  if (!valid_serial(serial) || !valid_hex_id(item.id)) return;
  std::lock_guard<std::mutex> lock(mu);
  auto ids = read_copies(root);
  // 裸编号目录只能关联一份，带版本标识的同号副本互不替换。
  if (!isolated) {
    for (auto it = ids.begin(); it != ids.end();) {
      if (!it->second.isolated && it->second.serial == serial) it = ids.erase(it);
      else ++it;
    }
  }
  ids[item.id] = {serial, isolated};
  if (current && current->library_dir == root) {
    auto next = std::make_shared<ShelfLibrary>(*current);
    apply_copies(*next, ids);
    current = std::move(next);
  }
  std::error_code ec;
  const auto dest = copies_path();
  std::filesystem::create_directories(dest.parent_path(), ec);
  auto tmp = dest;
  tmp += ".tmp";
  std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
  out << "{\"root\":\"" << panplay::json_escape(root) << "\",\"copies\":[";
  bool first = true;
  for (const auto& [id, copy] : ids) {
    out << (first ? "" : ",") << "{\"id\":\"" << id << "\",\"serial\":\"" << copy.serial << "\"";
    if (copy.isolated) out << ",\"isolated\":true";
    out << "}";
    first = false;
  }
  out << "]}";
  out.close();
  if (out) std::filesystem::rename(tmp, dest, ec);
  if (!out || ec) panplay::log_warn("无法保存网盘目录副本编号，重启后可能需要重新核对");
}

std::vector<std::string> ShelfGame::formats_from(const std::string& source_id) const {
  std::vector<std::string> formats;
  for (const auto& variant : variants) {
    if (variant.source_id == source_id) formats.push_back(shelf_variant_dir(variant.format).substr(1));
  }
  return formats;
}

const ShelfGame* ShelfLibrary::find(const std::string& title_id) const {
  if (title_id.empty()) return nullptr;
  for (const auto& game : games) {
    if (game.title_id == title_id) return &game;
  }
  return nullptr;
}

const ShelfVariant* ShelfLibrary::variant(const std::string& title_id, const std::string& variant_format) const {
  const ShelfGame* game = find(title_id);
  if (game == nullptr || variant_format.empty()) return nullptr;
  const std::string format = shelf_format_of(variant_format);
  for (const auto& item : game->variants) {
    if (item.format == format) return &item;
  }
  return nullptr;
}

namespace {

ShelfPlanFile parse_plan_file(const panplay::Json& json) {
  return {json.str("path"), static_cast<std::int64_t>(json.num("size")), json.str("md5")};
}

// 编排里缺东西（没有主游戏、文件没路径）时整个不用，照旧按规则装。
// 资源库第 2 版起只放摘要（layers 是名字、copies 是个数），这时只留版本号和提醒，layers 为空。
std::optional<ShelfPlan> parse_plan(const panplay::Json* json) {
  if (json == nullptr || json->type != panplay::Json::Type::object) return std::nullopt;
  ShelfPlan plan;
  plan.rev = static_cast<int>(json->num("rev"));
  plan.kind = json->str("kind");
  const panplay::Json* layer_list = json->get("layers");
  const bool summary = layer_list == nullptr || layer_list->array.empty() ||
                       layer_list->array.front().type != panplay::Json::Type::object;
  if (summary) {
    plan.package_count = static_cast<int>(json->num("packages"));
    if (const panplay::Json* notes = json->get("notes")) {
      for (const auto& note : notes->array) {
        if (note.type == panplay::Json::Type::string && !note.text.empty()) plan.notes.push_back(note.text);
      }
    }
    if (plan.rev <= 0) return std::nullopt;
    return plan;
  }
  if (const panplay::Json* layers = layer_list) {
    for (const auto& item : layers->array) {
      ShelfPlanLayer layer{item.str("role"), item.str("name"), {}};
      if (const panplay::Json* files = item.get("files")) {
        for (const auto& file : files->array) layer.files.push_back(parse_plan_file(file));
      }
      if (const panplay::Json* firmware = item.get("firmware"); firmware && firmware->type == panplay::Json::Type::object) {
        layer.firmware_min = static_cast<int>(firmware->num("min"));
        layer.firmware_max = static_cast<int>(firmware->num("max"));
      }
      layer.console = item.str("console");
      if (layer.files.empty()) return std::nullopt;
      plan.layers.push_back(std::move(layer));
    }
  }
  if (const panplay::Json* copies = json->get("copies")) {
    for (const auto& item : copies->array) {
      const panplay::Json* from = item.get("from");
      if (from == nullptr || item.str("to").empty()) return std::nullopt;
      plan.copies.push_back({parse_plan_file(*from), item.str("to")});
    }
  }
  if (const panplay::Json* packages = json->get("packages"); packages && packages->type == panplay::Json::Type::array) {
    for (const auto& item : packages->array) {
      ShelfPlanFile file = parse_plan_file(item);
      if (file.path.empty()) return std::nullopt;
      plan.packages.push_back(std::move(file));
    }
  }
  plan.package_count = static_cast<int>(plan.packages.size());
  if (const panplay::Json* notes = json->get("notes")) {
    for (const auto& note : notes->array) {
      if (note.type == panplay::Json::Type::string && !note.text.empty()) plan.notes.push_back(note.text);
    }
  }
  if (plan.layers.empty()) return std::nullopt;
  for (const auto& layer : plan.layers) {
    for (const auto& file : layer.files) {
      if (file.path.empty()) return std::nullopt;
    }
  }
  return plan;
}

}  // namespace

std::shared_ptr<ShelfLibrary> parse_shelf_library(const std::string& text, std::string* error) {
  std::string parse_error;
  const panplay::Json json = panplay::Json::parse(text, &parse_error);
  const panplay::Json* games = json.get("games");
  if (!parse_error.empty() || games == nullptr || games->type != panplay::Json::Type::array) {
    if (error) *error = parse_error.empty() ? "没有 games" : parse_error;
    return nullptr;
  }
  auto library = std::make_shared<ShelfLibrary>();
  library->generated_at = static_cast<std::int64_t>(json.num("generated_at"));
  library->library_dir = shelf_root(json.str("library_dir"));
  // 选项取整份资源库，空来源也保留。冒号开头的 ID 留给本地分类。
  std::unordered_set<std::string> ids;
  if (const auto* sources = json.get("sources")) {
    for (const auto& entry : sources->array) {
      ShelfSource source{entry.str("id"), entry.str("name"), entry.str("kind")};
      if (source.id.empty() || source.id.front() == ':' || source.name.empty() || !ids.insert(source.id).second) continue;
      library->sources.push_back(std::move(source));
    }
  }
  for (const auto& item : games->array) {
    ShelfGame game;
    game.title_id = item.str("title_id");
    if (item.str("kind") == "homebrew") game.kind = "homebrew";
    game.concept_id = static_cast<std::int64_t>(item.num("concept_id"));
    game.store_concept_id = static_cast<std::int64_t>(item.num("store_concept_id"));
    game.name = item.str("name");
    game.added_at = static_cast<std::int64_t>(item.num("added_at"));
    if (const panplay::Json* info = item.get("info"); info && info->type == panplay::Json::Type::object) {
      game.info = {info->str("cover"), info->str("description"), info->str("publisher"), info->str("release_date")};
      if (game.info.cover.rfind("https://", 0) != 0 && game.info.cover.rfind("http://", 0) != 0) game.info.cover.clear();
      game.info.cover_file = info->str("cover_file");
      game.info.version = info->str("version");
      game.info.source_name = info->str("source_name");
      game.info.name_origin = info->str("name_origin");
      if (game.homebrew()) game.info.variant_label = info->str("variant_label");
      // 自制程序的图标只在网盘里，没有帖子封面的原地址。
      if ((game.info.cover.empty() && !game.homebrew()) || game.info.cover_file.rfind(kLibraryDir + "/封面/", 0) != 0 ||
          game.info.cover_file.find("..") != std::string::npos) {
        game.info.cover_file.clear();
      }
    }
    if (const panplay::Json* variants = item.get("variants")) {
      for (const auto& entry : variants->array) {
        ShelfVariant variant;
        variant.format = entry.str("format");
        variant.source_id = entry.str("source_id");
        variant.size = static_cast<std::int64_t>(entry.num("size"));
        // 自制程序已经在网盘里。即使有多余的分享字段，也不允许按普通游戏转存或清理。
        if (game.homebrew()) {
          if (!variant.format.empty()) game.variants.push_back(std::move(variant));
          continue;
        }
        variant.surl = entry.str("surl");
        variant.pwd = entry.str("pwd");
        variant.version = entry.str("version");
        variant.firmware = entry.str("firmware");
        if (const panplay::Json* alive = entry.get("alive"); alive && alive->type == panplay::Json::Type::boolean) {
          variant.alive = alive->boolean ? 1 : 0;
        }
        variant.checked_at = static_cast<std::int64_t>(entry.num("checked_at"));
        if (const panplay::Json* review = entry.get("review"); review && review->type == panplay::Json::Type::object) {
          variant.reviewed = true;
          variant.playable = review->boolean_or("playable", true);
          variant.review_note = review->str("note");
        }
        variant.plan = parse_plan(entry.get("plan"));
        if (variant.format.empty() || variant.surl.empty()) continue;
        game.variants.push_back(std::move(variant));
      }
    }
    if (game.title_id.empty() || game.variants.empty()) continue;
    for (auto& variant : game.variants) {
      if (!variant.source_id.empty() && variant.source_id.front() != ':' && ids.count(variant.source_id)) continue;
      // 旧版只有一段来源文字，可能包含顿号，不拆成多个来源，也不猜测格式归属。
      ShelfSource fallback;
      if (!game.info.source_name.empty()) {
        fallback = {":legacy:" + game.info.source_name, game.info.source_name, "legacy"};
      } else if (game.homebrew()) {
        fallback = {":manual", "手动添加的自制程序", "manual"};
      } else {
        fallback = {":unknown", "未标注来源", "unknown"};
      }
      variant.source_id = fallback.id;
      if (ids.insert(fallback.id).second) library->sources.push_back(std::move(fallback));
    }
    library->games.push_back(std::move(game));
  }
  read_directory_shares(json, *library);
  return library;
}

std::vector<std::string> drop_layers_for_firmware(ShelfPlan& plan, unsigned firmware_major) {
  std::vector<std::string> dropped;
  if (firmware_major == 0 || plan.layers.size() < 2) return dropped;
  const int major = static_cast<int>(firmware_major);
  const auto fits = [&](const ShelfPlanLayer& layer) {
    return (layer.firmware_min <= 0 || major >= layer.firmware_min) && (layer.firmware_max <= 0 || major <= layer.firmware_max);
  };
  auto kept = plan.layers.begin() + 1;
  for (auto it = plan.layers.begin() + 1; it != plan.layers.end(); ++it) {
    if (fits(*it)) {
      if (kept != it) *kept = std::move(*it);
      ++kept;
    } else {
      dropped.push_back(it->name);
    }
  }
  plan.layers.erase(kept, plan.layers.end());
  return dropped;
}

std::vector<std::string> drop_layers_for_console(ShelfPlan& plan, bool pro) {
  std::vector<std::string> dropped;
  if (plan.layers.size() < 2) return dropped;
  const std::string other = pro ? "standard" : "pro";
  auto kept = plan.layers.begin() + 1;
  for (auto it = plan.layers.begin() + 1; it != plan.layers.end(); ++it) {
    if (it->console != other) {
      if (kept != it) *kept = std::move(*it);
      ++kept;
    } else {
      dropped.push_back(it->name);
    }
  }
  plan.layers.erase(kept, plan.layers.end());
  return dropped;
}

std::optional<ShelfPlan> load_shelf_plan(panplay::DrivePlugin& drive, const std::string& title_id,
                                         const ShelfVariant& variant, std::string* error) {
  if (!variant.plan) return std::nullopt;
  if (variant.plan->complete()) return variant.plan;
  const int rev = variant.plan->rev;
  const auto parse = [&](const std::string& text) -> std::optional<ShelfPlan> {
    const panplay::Json json = panplay::Json::parse(text, nullptr);
    auto plan = parse_plan(&json);
    if (!plan || !plan->complete() || plan->rev != rev) return std::nullopt;
    return plan;
  };
  const auto cache = panplay::app_data_dir() / "shelf-plans" / (variant.surl + ".json");
  {
    std::ifstream in(cache, std::ios::binary);
    std::stringstream buffer;
    buffer << in.rdbuf();
    if (auto plan = parse(buffer.str())) return plan;
  }
  std::string list_error;
  const auto entries = drive.list(kLibraryDir + "/编排/" + title_id, &list_error);
  if (!list_error.empty()) {
    if (error) *error = "取编排失败：" + list_error;
    return std::nullopt;
  }
  for (const auto& entry : entries) {
    if (entry.is_dir || entry.name != variant.surl + ".json") continue;
    if (entry.size <= 0 || entry.size > kMaxFileBytes) break;
    const panplay::ReadResult read = drive.read_at(entry.file_id, 0, static_cast<std::size_t>(entry.size));
    if (!read.error.empty()) {
      if (error) *error = "读编排失败：" + read.error;
      return std::nullopt;
    }
    const std::string text(read.bytes.begin(), read.bytes.end());
    auto plan = parse(text);
    if (!plan) {
      if (error) *error = "网盘上的编排和资源库的版本对不上";
      return std::nullopt;
    }
    std::error_code ec;
    std::filesystem::create_directories(cache.parent_path(), ec);
    std::ofstream(cache, std::ios::binary | std::ios::trunc) << text;
    return plan;
  }
  if (error) *error = "网盘上没有这份编排";
  return std::nullopt;
}

std::string shelf_variant_dir(const std::string& format) { return format == "unknown" ? "@other" : "@" + format; }

std::string shelf_format_of(const std::string& variant_format) {
  return variant_format == "other" ? "unknown" : variant_format;
}

void start_shelf_library_sync(std::function<std::shared_ptr<panplay::DrivePlugin>()> open_drive,
                              std::function<void()> on_change) {
  {
    std::lock_guard<std::mutex> lock(mu);
    if (started) return;
    started = true;
    refreshed_at = Clock::now();
    if (auto cached = parse_shelf_library(read_cache(), nullptr)) {
      apply_copies(*cached, read_copies(cached->library_dir));
      current = std::move(cached);
    }
  }
  std::thread([open_drive = std::move(open_drive), on_change = std::move(on_change)] {
    sync_loop(open_drive, on_change);
  }).detach();
}

void refresh_shelf_library_if_stale(bool manual) {
  {
    std::lock_guard<std::mutex> lock(mu);
    if (refresh_wanted || (!manual && Clock::now() - refreshed_at < kStaleAfter)) return;
    refresh_wanted = true;
  }
  wake.notify_all();
}

std::shared_ptr<const ShelfLibrary> shelf_library() {
  std::lock_guard<std::mutex> lock(mu);
  return current;
}

void use_shelf_library(std::shared_ptr<const ShelfLibrary> library) {
  std::lock_guard<std::mutex> lock(mu);
  current = std::move(library);
}

std::string shelf_library_status_json(const std::string& library_path) {
  std::lock_guard<std::mutex> lock(mu);
  const bool mismatch = current && !current->library_dir.empty() && current->library_dir != shelf_root(library_path);
  return "{\"loaded\":" + std::string(current ? "true" : "false") +
         ",\"count\":" + std::to_string(current ? current->game_count() : 0) +
         ",\"generated_at\":" + std::to_string(current ? current->generated_at : 0) +
         ",\"fetched_at\":" + std::to_string(fetched_at) + ",\"library_dir\":\"" +
         panplay::json_escape(current ? current->library_dir : "") + "\",\"mismatch\":" + (mismatch ? "true" : "false") +
         ",\"error\":\"" + panplay::json_escape(last_error) + "\"}";
}
