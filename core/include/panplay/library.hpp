#pragma once

#include "panplay/drive.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace panplay {

struct ArchiveSet {
  std::string format;
  std::vector<DriveEntry> parts;
};

struct GameFolder {
  std::string name;
  std::string path;
  std::string title_id;
  std::int64_t archive_bytes = 0;
  std::vector<ArchiveSet> sets;
};

// 同一款游戏的几种格式（文件夹、ZSTD、exFAT 镜像……）在游戏目录下各占一个 @格式 子目录（@folder、@zstd、@exfat、@other），
// 每个子目录就是一个变体，安装、评价都按变体目录走。见 docs/adr/0007。
struct GameVariant {
  std::string format;  // 子目录名去掉 @；游戏目录里直接放着压缩包时为空
  std::string path;
};

std::string join_storage_path(std::string prefix, const std::string& relative);
// 游戏库和安装目录用的标识。同编号的独立副本保留 -pp-<条目编号>，其余与 find_title_id 一致。
std::string game_key(const std::string& name);
// 包内和主机使用的真实编号，始终不带副本后缀。
std::string find_title_id(const std::string& name);
// 名字正好是盘游给这个编号用的安装目录（编号本身或独立副本标识，不分大小写）。
// 别的工具放的「PPSA00520-app」、备份目录只是名字里带编号，不算。
bool is_title_folder(const std::string& name, const std::string& serial);
bool is_variant_dir(const std::string& name);
// 变体目录的格式（"@exfat" → "exfat"），不是变体目录时为空。
std::string variant_format(const std::string& path);
// 几种格式里优先哪种，小的在前：文件夹版解压快得多排第一，其次 fPKG（交给主机安装，见 docs/adr/0014），再其次 ZSTD
// （同样是游戏目录），再其次 exFAT 镜像，再其次别的，没分格式的最后。
int variant_rank(const std::string& format);
// 变体目录所在的游戏目录；本身就是游戏目录时原样返回。
std::string game_dir_of(const std::string& path);
bool is_package_name(const std::string& name);
// packages 时 .pkg 也各算一组（format 是 "pkg"），fPKG 变体用。
std::vector<ArchiveSet> group_archives(const std::vector<DriveEntry>& files, bool packages = false);
// 游戏目录和下一层子目录里的压缩包；@格式 子目录是别的变体，不算。fPKG 变体（@pkg）连 .pkg 一起收。
std::vector<DriveEntry> collect_archives(DrivePlugin& drive, const std::string& dir, std::string* error);
// 一个格式目录里要装的各组：压缩包照 group_archives 分组；一个压缩包也没有、但目录里（或它下面唯一的子目录里）有
// sce_sys/param.json 时，是原样的程序文件夹（ADR 0016），整个当成一组 format 为 "files" 的 ArchiveSet，
// parts 是含 sce_sys 那层下的全部文件，name 是相对那层的路径（按这个路径装），按自然顺序排。fPKG 变体不当文件夹。
std::vector<ArchiveSet> collect_sets(DrivePlugin& drive, const std::string& dir, std::string* error);
// 游戏目录下的各个变体，按 variant_rank（folder、pkg、zstd、exfat、其他）的顺序。没分格式时为空；分了格式、游戏目录里又直接放着压缩包时，
// 游戏目录本身也算一个（format 为空），排在最后。
std::vector<GameVariant> list_variants(DrivePlugin& drive, const std::string& game_dir, std::string* error);

struct VariantSize {
  std::string format;
  std::string path;
  std::int64_t bytes = 0;
};
// 游戏目录里压缩包（原样程序文件夹是里面全部文件）一共多大，只列目录、不读文件。没分格式时只有游戏目录本身一项；分了格式时按 list_variants 的
// 顺序每个变体一项。
std::vector<VariantSize> measure_game(DrivePlugin& drive, const std::string& game_dir, std::string* error);
std::vector<GameFolder> scan_library(DrivePlugin& drive, const std::string& root, std::string* error);

// 一组压缩包的身份：各分卷的文件名和大小。安装记录、补丁选择都按它认。
std::string archive_set_id(const ArchiveSet& set);
// 多组压缩包合起来的身份，和每组的先后无关。
std::string archive_sets_signature(const std::vector<ArchiveSet>& sets);
// 一组压缩包的内容指纹：只看各分卷的内容校验值，不看文件名和目录。改名、挪目录、删了再转存回来都不变，
// 不同来源、不同打包的不一样。评价按它认。网盘没给校验值的分卷按大小算，开头写 s 表示没那么可靠，否则开头是 m。
std::string content_fingerprint(const ArchiveSet& set);
// 压缩包在游戏目录下的哪个子目录里，直接放在游戏目录里时为空。
std::string archive_folder(std::string game_dir, const std::string& archive_path);
// 不分大小写，连续数字按数值比，所以 "补丁2" 排在 "补丁10" 前面。返回负数、0、正数。
int natural_compare(const std::string& left, const std::string& right);

}  // namespace panplay
