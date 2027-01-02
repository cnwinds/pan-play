#pragma once

#include "shelf_library.hpp"

#include "panplay/drive.hpp"
#include "panplay/install.hpp"
#include "panplay/sink.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <vector>

// fPKG 资源交给主机的安装接口装（ADR 0014）。每一步是一组：
// - format 为 pkg：网盘里的 PKG，每个分卷是一个单独的包，经本机 HTTP 边下边交给安装接口；
// - zip / rar / 7z：装着 PKG 的压缩包，先原样解到存放位置的 .panplay-pkg 下，再把里面的 PKG 交给安装接口；
// - role 为 backport：不交给安装接口，压缩包解开后、或者散文件（files）直接放进 backports/<Title ID>。
struct PkgStep {
  // main、patch、dlc、backport。
  std::string role;
  panplay::ArchiveSet set;
};

struct PkgInstallRequest {
  std::string source_dir;
  std::vector<PkgStep> steps;
  // 存放位置的本机文件夹，和 sink 的根目录是同一个；prefix 是游戏在 sink 里的上级目录（完成标记写在下面）。
  std::string local_root;
  std::string prefix = "/";
  std::function<void(const panplay::InstallResult&)> on_progress;
  const panplay::CancelToken* cancel = nullptr;
  panplay::DownloadOptions download;
  std::uint64_t max_dictionary = 0;
  // 用户选了不装的组（archive_set_id），主游戏那组不算。
  std::set<std::string> skip_sets;
  std::string backports_root = "/data/homebrew/backports";
};

// 没有编排时按网盘里的各组猜：最大的是本体，名字像 DLC 的算 DLC，其余算补丁；本体、补丁、DLC 依次装。
std::vector<PkgStep> guess_pkg_steps(const std::vector<panplay::ArchiveSet>& sets);
// 照 fPKG 编排装：layers 是 resolve_plan 对到网盘里的各层，和 plan.layers 一一对应。
// 本体先装，补丁、DLC 按编排的顺序，backport 最后放。
std::vector<PkgStep> plan_pkg_steps(const ShelfPlan& plan, const std::vector<panplay::ArchiveSet>& layers);

// 按顺序装完各步，每装好一步就写一次完成标记（kind 为 pkg）。已经装好、主机上也还在的步骤不重装。
// 只有主机上的盘游能装，电脑上直接返回不能重试的错误。
panplay::InstallResult install_pkg_game(std::shared_ptr<panplay::DrivePlugin> drive, panplay::InstallSink& sink,
                                        const PkgInstallRequest& request);

// 本体开始交给主机、完成标记还没写好的这段时间，主机上可能已经有这个编号的程序。记下是哪个存放目录
//（install_folder_name）交的，续装时才认得出是自己装的。存在数据目录 console-handoffs.json，写好标记或卸载后清掉。
void remember_console_handoff(const std::string& folder);
bool has_console_handoff(const std::string& folder);
void forget_console_handoff(const std::string& folder);

// 从主机上卸载 fPKG 装的游戏（连同补丁），再删掉放进 backports 的文件。返回错误，成功为空。
std::string uninstall_pkg_title(const std::string& title_id, const std::string& backports_root = "/data/homebrew/backports");

// 安装包文件头：PS5 的 \x7FFIH、补丁包 \x7FLIH、PS4 的 \x7FCNT 都交给安装接口，别的不是安装包。返回错误，认得为空。
std::string check_package_header(const std::uint8_t* bytes, std::size_t size);

// backport 文件放进 backports/<ID> 时去掉的外包目录：所有文件共同的上级目录，fakelib、sce_module、sce_sys 这些
// 游戏目录里本来就有的不算外包。返回带结尾斜杠的前缀，没有外包时为空。
std::string backport_root(const std::vector<std::string>& paths);

int run_pkg_install_self_test();
