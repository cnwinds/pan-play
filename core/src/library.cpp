#include "panplay/library.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <map>
#include <set>

namespace panplay {
namespace {

std::string lower_copy(std::string value) {
  for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return value;
}

bool ends_with(const std::string& value, const std::string& suffix) {
  return value.size() >= suffix.size() && value.compare(value.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool parse_z_volume(const std::string& lower, std::string* stem, int* order) {
  if (lower.size() < 5) return false;
  const auto dot = lower.rfind('.');
  if (dot == std::string::npos || lower.size() - dot != 4) return false;
  if (lower[dot + 1] != 'z' || !std::isdigit(static_cast<unsigned char>(lower[dot + 2])) ||
      !std::isdigit(static_cast<unsigned char>(lower[dot + 3]))) {
    return false;
  }
  *stem = lower.substr(0, dot);
  *order = (lower[dot + 2] - '0') * 10 + (lower[dot + 3] - '0');
  return true;
}

// 直接切开的分卷：name.zip.001、name.7z.001 这样，marker 是 ".zip." 或 ".7z."。
bool parse_numbered_parts(const std::string& lower, const std::string& marker_text, std::string* stem, int* order) {
  const auto marker = lower.rfind(marker_text);
  if (marker == std::string::npos) return false;
  const std::string number = lower.substr(marker + marker_text.size());
  if (number.empty() || number.size() > 6) return false;
  for (char ch : number) {
    if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
  }
  *stem = lower.substr(0, marker);
  *order = std::stoi(number);
  return true;
}

bool parse_zip_parts(const std::string& lower, std::string* stem, int* order) {
  return parse_numbered_parts(lower, ".zip.", stem, order);
}

bool parse_7z_parts(const std::string& lower, std::string* stem, int* order) {
  return parse_numbered_parts(lower, ".7z.", stem, order);
}

bool parse_part_rar(const std::string& lower, std::string* stem, int* order) {
  if (!ends_with(lower, ".rar")) return false;
  const auto pos = lower.rfind(".part");
  if (pos == std::string::npos || pos + 5 >= lower.size() - 4) return false;
  const std::string digits = lower.substr(pos + 5, lower.size() - 4 - (pos + 5));
  if (digits.empty()) return false;
  for (char ch : digits) {
    if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
  }
  *stem = lower.substr(0, pos);
  *order = std::stoi(digits);
  return true;
}

bool parse_old_rar_volume(const std::string& lower, std::string* stem, int* order) {
  if (lower.size() < 5 || lower[lower.size() - 4] != '.' || lower[lower.size() - 3] != 'r') return false;
  if (!std::isdigit(static_cast<unsigned char>(lower[lower.size() - 2])) ||
      !std::isdigit(static_cast<unsigned char>(lower[lower.size() - 1]))) {
    return false;
  }
  *stem = lower.substr(0, lower.size() - 4);
  *order = (lower[lower.size() - 2] - '0') * 10 + (lower[lower.size() - 1] - '0') + 2;
  return true;
}

bool is_archive_name(const std::string& name) {
  const std::string lower = lower_copy(name);
  std::string stem;
  int order = 0;
  if (parse_z_volume(lower, &stem, &order) || parse_zip_parts(lower, &stem, &order)) return true;
  if (parse_part_rar(lower, &stem, &order) || parse_old_rar_volume(lower, &stem, &order)) return true;
  if (ends_with(lower, ".zip") || ends_with(lower, ".7z") || ends_with(lower, ".rar")) return true;
  return parse_7z_parts(lower, &stem, &order);
}

std::string archive_format(const std::string& name) {
  const std::string lower = lower_copy(name);
  std::string stem;
  int order = 0;
  if (parse_zip_parts(lower, &stem, &order) || parse_z_volume(lower, &stem, &order) || ends_with(lower, ".zip")) {
    return "zip";
  }
  if (ends_with(lower, ".7z") || parse_7z_parts(lower, &stem, &order)) return "7z";
  return "rar";
}

}  // namespace

std::string join_storage_path(std::string prefix, const std::string& relative) {
  while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
  std::string rest = relative;
  while (!rest.empty() && rest.front() == '/') rest.erase(rest.begin());
  if (prefix.empty()) return "/" + rest;
  if (rest.empty()) return prefix;
  return prefix + "/" + rest;
}

std::string game_key(const std::string& name) {
  // 只认盘游生成的完整目录名，普通目录仍沿用原来的编号识别规则。
  if (name.size() == 9 + 4 + 32 && name.compare(9, 4, "-pp-") == 0 && name.compare(0, 9, "PANP00001") != 0 &&
      name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ") == 4 && name.find_first_not_of("0123456789", 4) == 9 &&
      name.find_first_not_of("0123456789abcdef", 13) == std::string::npos) {
    return name;
  }
  const std::string upper = [&] {
    std::string value = name;
    for (char& ch : value) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return value;
  }();
  for (std::size_t i = 0; i + 9 <= upper.size(); ++i) {
    const bool prefix = upper.compare(i, 4, "CUSA") == 0 || upper.compare(i, 4, "PPSA") == 0;
    if (!prefix) continue;
    bool digits = true;
    for (int k = 0; k < 5; ++k) {
      if (!std::isdigit(static_cast<unsigned char>(upper[i + 4 + k]))) digits = false;
    }
    if (digits) return upper.substr(i, 9);
  }
  // 自制程序的编号不限前缀，只认整个名字，免得文件名里碰巧像编号的字符串被认错。
  const auto in_range = [&](std::size_t from, std::size_t to, char low, char high) {
    for (std::size_t i = from; i < to; ++i) {
      if (upper[i] < low || upper[i] > high) return false;
    }
    return true;
  };
  if (upper.size() == 9 && in_range(0, 4, 'A', 'Z') && in_range(4, 9, '0', '9')) return upper;
  return "";
}

std::string find_title_id(const std::string& name) { return game_key(name).substr(0, 9); }

bool is_title_folder(const std::string& name, const std::string& serial) {
  const std::string key = game_key(name);
  return !key.empty() && key.size() == name.size() && key.substr(0, 9) == serial;
}

bool is_variant_dir(const std::string& name) {
  if (name.size() < 2 || name[0] != '@') return false;
  return std::all_of(name.begin() + 1, name.end(), [](char ch) {
    return std::islower(static_cast<unsigned char>(ch)) || std::isdigit(static_cast<unsigned char>(ch));
  });
}

std::string variant_format(const std::string& path) {
  std::string trimmed = path;
  while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
  const auto slash = trimmed.rfind('/');
  const std::string name = slash == std::string::npos ? trimmed : trimmed.substr(slash + 1);
  return is_variant_dir(name) ? name.substr(1) : "";
}

int variant_rank(const std::string& format) {
  if (format == "folder") return 0;
  if (format == "pkg") return 1;
  if (format == "zstd") return 2;
  if (format == "exfat") return 3;
  return format.empty() ? 5 : 4;
}

bool is_package_name(const std::string& name) { return ends_with(lower_copy(name), ".pkg"); }

std::string game_dir_of(const std::string& path) {
  if (variant_format(path).empty()) return path;
  std::string trimmed = path;
  while (trimmed.size() > 1 && trimmed.back() == '/') trimmed.pop_back();
  const auto slash = trimmed.rfind('/');
  if (slash == std::string::npos) return path;
  return slash == 0 ? "/" : trimmed.substr(0, slash);
}

std::vector<ArchiveSet> group_archives(const std::vector<DriveEntry>& files, bool packages) {
  std::set<std::string> z_stems;
  std::set<std::string> old_rar_stems;
  for (const auto& file : files) {
    std::string stem;
    int order = 0;
    const std::string lower = lower_copy(file.name);
    if (parse_z_volume(lower, &stem, &order)) z_stems.insert(stem);
    if (parse_old_rar_volume(lower, &stem, &order)) old_rar_stems.insert(stem);
  }

  struct Item {
    DriveEntry entry;
    std::string key;
    int order = 0;
    std::string format;
  };
  std::vector<Item> items;
  int single = 0;
  for (const auto& file : files) {
    if (packages && is_package_name(file.name)) {
      items.push_back(Item{file, "single:" + std::to_string(single++), 0, "pkg"});
      continue;
    }
    if (!is_archive_name(file.name)) continue;
    Item item;
    item.entry = file;
    item.format = archive_format(file.name);
    const std::string lower = lower_copy(file.name);
    std::string stem;
    int order = 0;
    if (parse_zip_parts(lower, &stem, &order)) {
      item.key = "zipnum:" + stem;
      item.order = order;
    } else if (parse_z_volume(lower, &stem, &order)) {
      item.key = "zvol:" + stem;
      item.order = order;
    } else if (ends_with(lower, ".zip")) {
      stem = lower.substr(0, lower.size() - 4);
      if (z_stems.count(stem) != 0) {
        item.key = "zvol:" + stem;
        item.order = 100000;
      } else {
        item.key = "single:" + std::to_string(single++);
        item.order = 0;
      }
    } else if (parse_part_rar(lower, &stem, &order)) {
      item.key = "rarpart:" + stem;
      item.order = order;
    } else if (parse_old_rar_volume(lower, &stem, &order)) {
      item.key = "rarold:" + stem;
      item.order = order;
    } else if (ends_with(lower, ".rar")) {
      stem = lower.substr(0, lower.size() - 4);
      if (old_rar_stems.count(stem) != 0) {
        item.key = "rarold:" + stem;
        item.order = 1;
      } else {
        item.key = "single:" + std::to_string(single++);
        item.order = 0;
      }
    } else if (parse_7z_parts(lower, &stem, &order)) {
      item.key = "7znum:" + stem;
      item.order = order;
    } else {
      item.key = "single:" + std::to_string(single++);
      item.order = 0;
    }
    items.push_back(std::move(item));
  }

  std::map<std::string, std::vector<Item>> groups;
  for (auto& item : items) groups[item.key].push_back(std::move(item));
  std::vector<ArchiveSet> sets;
  for (auto& [key, group] : groups) {
    (void)key;
    std::sort(group.begin(), group.end(), [](const Item& left, const Item& right) {
      if (left.order != right.order) return left.order < right.order;
      return left.entry.name < right.entry.name;
    });
    ArchiveSet set;
    set.format = group.front().format;
    for (const auto& item : group) set.parts.push_back(item.entry);
    sets.push_back(std::move(set));
  }
  return sets;
}

namespace {

// entries 是已经列出的 dir 下的子项，只再列各个子目录。fPKG 变体连 .pkg 一起收。
std::vector<DriveEntry> archives_in(DrivePlugin& drive, const std::string& dir, const std::vector<DriveEntry>& entries,
                                    std::string* error) {
  const bool packages = variant_format(dir) == "pkg";
  const auto wanted = [&](const std::string& name) { return is_archive_name(name) || (packages && is_package_name(name)); };
  std::vector<DriveEntry> files;
  for (const auto& entry : entries) {
    const std::string path = entry.path.empty() ? join_storage_path(dir, entry.name) : entry.path;
    if (entry.is_dir) {
      if (is_variant_dir(entry.name)) continue;
      const auto nested = drive.list(path, error);
      if (error && !error->empty()) return {};
      for (auto nested_entry : nested) {
        if (nested_entry.is_dir || !wanted(nested_entry.name)) continue;
        if (nested_entry.path.empty()) nested_entry.path = join_storage_path(path, nested_entry.name);
        files.push_back(std::move(nested_entry));
      }
    } else if (wanted(entry.name)) {
      DriveEntry copy = entry;
      if (copy.path.empty()) copy.path = path;
      files.push_back(std::move(copy));
    }
  }
  return files;
}

std::vector<GameVariant> variants_in(const std::string& game_dir, const std::vector<DriveEntry>& entries) {
  std::vector<GameVariant> variants;
  bool loose = false;
  for (const auto& entry : entries) {
    if (!entry.is_dir) {
      loose = loose || is_archive_name(entry.name);
      continue;
    }
    if (!is_variant_dir(entry.name)) continue;
    variants.push_back({entry.name.substr(1), entry.path.empty() ? join_storage_path(game_dir, entry.name) : entry.path});
  }
  std::sort(variants.begin(), variants.end(), [&](const GameVariant& left, const GameVariant& right) {
    if (variant_rank(left.format) != variant_rank(right.format)) return variant_rank(left.format) < variant_rank(right.format);
    return left.format < right.format;
  });
  if (!variants.empty() && loose) variants.push_back({"", game_dir});
  return variants;
}

std::string entry_path(const std::string& dir, const DriveEntry& entry) {
  return entry.path.empty() ? join_storage_path(dir, entry.name) : entry.path;
}

// entries 是 dir 下一层，里面有 sce_sys/param.json 就是程序文件夹的根。
bool has_param_json(DrivePlugin& drive, const std::string& dir, const std::vector<DriveEntry>& entries, std::string* error) {
  for (const auto& entry : entries) {
    if (!entry.is_dir || lower_copy(entry.name) != "sce_sys") continue;
    const auto inner = drive.list(entry_path(dir, entry), error);
    if (!error->empty()) return false;
    for (const auto& file : inner) {
      if (!file.is_dir && lower_copy(file.name) == "param.json") return true;
    }
  }
  return false;
}

constexpr int kMaxFolderDepth = 32;

void walk_folder(DrivePlugin& drive, const std::string& dir, const std::string& rel, const std::vector<DriveEntry>& entries,
                 int depth, std::vector<DriveEntry>* files, std::string* error) {
  for (const auto& entry : entries) {
    const std::string path = entry_path(dir, entry);
    const std::string name = rel.empty() ? entry.name : rel + "/" + entry.name;
    if (!entry.is_dir) {
      DriveEntry file = entry;
      file.path = path;
      file.name = name;
      files->push_back(std::move(file));
      continue;
    }
    if (depth >= kMaxFolderDepth) {
      *error = "文件夹套得太深：" + path;
      return;
    }
    const auto inner = drive.list(path, error);
    if (!error->empty()) return;
    walk_folder(drive, path, name, inner, depth + 1, files, error);
    if (!error->empty()) return;
  }
}

// dir 里没有压缩包时，看它是不是原样的程序文件夹：dir 自己或它下面唯一的子目录里有 sce_sys/param.json。
// 是就返回含 sce_sys 那层下的全部文件，name 是相对那层的路径（装的时候照这个路径放）；不是返回空。
std::vector<DriveEntry> folder_files(DrivePlugin& drive, const std::string& dir, std::string* error) {
  std::string local;
  if (error == nullptr) error = &local;
  const auto entries = drive.list(dir, error);
  if (!error->empty()) return {};
  std::string root = dir;
  std::vector<DriveEntry> root_entries = entries;
  if (!has_param_json(drive, dir, entries, error)) {
    if (!error->empty()) return {};
    const DriveEntry* only = nullptr;
    int dirs = 0;
    for (const auto& entry : entries) {
      if (!entry.is_dir || is_variant_dir(entry.name)) continue;
      only = &entry;
      ++dirs;
    }
    if (dirs != 1) return {};
    root = entry_path(dir, *only);
    root_entries = drive.list(root, error);
    if (!error->empty() || !has_param_json(drive, root, root_entries, error)) return {};
  }
  std::vector<DriveEntry> files;
  walk_folder(drive, root, "", root_entries, 0, &files, error);
  if (!error->empty()) return {};
  std::sort(files.begin(), files.end(), [](const DriveEntry& left, const DriveEntry& right) {
    return natural_compare(left.name, right.name) < 0;
  });
  return files;
}

}  // namespace

std::vector<DriveEntry> collect_archives(DrivePlugin& drive, const std::string& dir, std::string* error) {
  const auto entries = drive.list(dir, error);
  if (error && !error->empty()) return {};
  return archives_in(drive, dir, entries, error);
}

std::vector<ArchiveSet> collect_sets(DrivePlugin& drive, const std::string& dir, std::string* error) {
  const bool packages = variant_format(dir) == "pkg";
  auto sets = group_archives(collect_archives(drive, dir, error), packages);
  if (error && !error->empty()) return {};
  if (!sets.empty() || packages) return sets;
  auto files = folder_files(drive, dir, error);
  if (error && !error->empty()) return {};
  if (!files.empty()) sets.push_back(ArchiveSet{"files", std::move(files)});
  return sets;
}

std::vector<GameVariant> list_variants(DrivePlugin& drive, const std::string& game_dir, std::string* error) {
  const auto entries = drive.list(game_dir, error);
  if (error && !error->empty()) return {};
  return variants_in(game_dir, entries);
}

std::vector<VariantSize> measure_game(DrivePlugin& drive, const std::string& game_dir, std::string* error) {
  const auto entries = drive.list(game_dir, error);
  if (error && !error->empty()) return {};
  auto variants = variants_in(game_dir, entries);
  if (variants.empty()) variants.push_back({"", game_dir});
  std::vector<VariantSize> sizes;
  for (const auto& variant : variants) {
    auto files = variant.path == game_dir ? archives_in(drive, game_dir, entries, error)
                                          : collect_archives(drive, variant.path, error);
    if (error && !error->empty()) return {};
    if (files.empty() && variant.format != "pkg") {
      files = folder_files(drive, variant.path, error);
      if (error && !error->empty()) return {};
    }
    VariantSize size{variant.format, variant.path};
    for (const auto& file : files) size.bytes += file.size;
    sizes.push_back(std::move(size));
  }
  return sizes;
}

std::string archive_sets_signature(const std::vector<ArchiveSet>& sets) {
  std::vector<std::string> parts;
  for (const auto& set : sets) {
    for (const auto& part : set.parts) parts.push_back(part.name + ":" + std::to_string(part.size));
  }
  std::sort(parts.begin(), parts.end());
  std::string signature;
  for (const auto& part : parts) {
    if (!signature.empty()) signature += "|";
    signature += part;
  }
  return signature;
}

std::string archive_set_id(const ArchiveSet& set) { return archive_sets_signature({set}); }

std::string content_fingerprint(const ArchiveSet& set) {
  std::vector<std::string> parts;
  bool all_hashed = !set.parts.empty();
  for (const auto& part : set.parts) {
    if (part.content_hash.empty()) all_hashed = false;
    parts.push_back(part.content_hash.empty() ? "size:" + std::to_string(part.size) : part.content_hash);
  }
  std::sort(parts.begin(), parts.end());
  // FNV-1a 64 位，算两遍（第二遍换初值）拼成 32 个十六进制字符，本机记评价用，撞车可以不管。
  const auto fnv = [&](std::uint64_t hash) {
    for (const auto& part : parts) {
      for (const unsigned char c : part + "\n") {
        hash ^= c;
        hash *= 1099511628211ull;
      }
    }
    return hash;
  };
  char text[40];
  std::snprintf(text, sizeof(text), "%c%016llx%016llx", all_hashed ? 'm' : 's',
                static_cast<unsigned long long>(fnv(14695981039346656037ull)),
                static_cast<unsigned long long>(fnv(0x84222325cbf29ce4ull)));
  return text;
}

std::string archive_folder(std::string game_dir, const std::string& archive_path) {
  while (game_dir.size() > 1 && game_dir.back() == '/') game_dir.pop_back();
  const auto slash = archive_path.rfind('/');
  if (slash == std::string::npos) return "";
  const std::string parent = archive_path.substr(0, slash);
  if (parent == game_dir || parent.rfind(game_dir + "/", 0) != 0) return "";
  return parent.substr(game_dir.size() + 1);
}

int natural_compare(const std::string& left, const std::string& right) {
  const auto digit = [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0; };
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < left.size() && j < right.size()) {
    if (digit(left[i]) && digit(right[j])) {
      while (i < left.size() && left[i] == '0') ++i;
      while (j < right.size() && right[j] == '0') ++j;
      std::size_t end_i = i;
      std::size_t end_j = j;
      while (end_i < left.size() && digit(left[end_i])) ++end_i;
      while (end_j < right.size() && digit(right[end_j])) ++end_j;
      if (end_i - i != end_j - j) return end_i - i < end_j - j ? -1 : 1;
      if (const int order = left.compare(i, end_i - i, right, j, end_j - j); order != 0) return order < 0 ? -1 : 1;
      i = end_i;
      j = end_j;
      continue;
    }
    const int a = std::tolower(static_cast<unsigned char>(left[i]));
    const int b = std::tolower(static_cast<unsigned char>(right[j]));
    if (a != b) return a < b ? -1 : 1;
    ++i;
    ++j;
  }
  if (i < left.size()) return 1;
  if (j < right.size()) return -1;
  return 0;
}

std::vector<GameFolder> scan_library(DrivePlugin& drive, const std::string& root, std::string* error) {
  std::vector<GameFolder> games;
  const auto children = drive.list(root, error);
  if (error && !error->empty()) return {};
  for (const auto& child : children) {
    if (!child.is_dir) continue;
    GameFolder game;
    game.name = child.name;
    game.path = child.path.empty() ? join_storage_path(root, child.name) : child.path;
    game.title_id = find_title_id(child.name);
    std::string list_error;
    const auto files = collect_archives(drive, game.path, &list_error);
    if (!list_error.empty()) {
      if (error) *error = list_error;
      return {};
    }
    game.sets = group_archives(files);
    for (const auto& set : game.sets) {
      for (const auto& part : set.parts) game.archive_bytes += part.size;
    }
    games.push_back(std::move(game));
  }
  return games;
}

}  // namespace panplay
