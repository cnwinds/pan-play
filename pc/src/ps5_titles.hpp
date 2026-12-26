#pragma once

#include <functional>
#include <initializer_list>
#include <string>

// 把装好的游戏文件夹注册到主机桌面，和 ShadowMountPlus 对文件夹游戏的做法一致，两边可以互相接管：
//   sce_sys 复制到 /user/app/<ID>、显示用的文件复制到 /user/appmeta/<ID>、奖杯资料复制到 /system_data/priv/appmeta/<ID>，
//   游戏目录用 nullfs 挂到 /system_ex/app/<ID>（主机启动游戏时读这里），/user/app/<ID>/mount.lnk 记下源目录，再调注册接口。
// nullfs 挂载重启就没了，盘游每次启动时按 mount.lnk 恢复。只认 PS5 游戏（sce_sys/param.json）。

struct ConsoleTitle {
  std::string title_id;     // 从游戏的 sce_sys/param.json 读，读不到时为空
  bool registered = false;  // 主机上有这个应用，且 mount.lnk 指向这个游戏目录
  bool mounted = false;     // 游戏目录正挂在 /system_ex/app/<ID>
  bool files_ok = true;     // eboot.bin 别的用户能读、能执行；旧版盘游装的游戏缺执行位，主机会提示无法开始
  std::string problem;      // 不能注册的原因，能注册时为空
  std::string fakelib;      // backport 带的系统库目录（fakelib2、fakelib），游戏启动时要叠到沙盒上；没有时为空
  std::string fakelib_by;   // 谁来叠：panplay、ShadowMountPlus、Kraken Mount、BackPork
};

ConsoleTitle inspect_console_title(const std::string& game_dir);

// 注册（已注册时重做一遍，用来修复、刷新版本信息）。主机上装着同一游戏的正式版时拒绝。返回错误，成功为空。
std::string register_console_title(const std::string& game_dir);

// 删除游戏前注销：先把 nullfs 一层层卸干净（游戏在运行就报错，不强卸），再注销，最后清掉盘游放在 /user/app、/user/appmeta 的东西。
// 确认注册过的注销失败时报错，调用方据此不删文件，挂载保持卸下、mount.lnk 留着以便恢复。
// 没注册到这个目录、主机上是正式版、ShadowMountPlus 或 Kraken Mount 在运行时不动主机那边。返回错误，成功为空。
std::string unregister_console_title(const std::string& game_dir);

// 游戏正在运行、卸不掉挂载时 unregister_console_title 返回的就是这句。
extern const char* const kTitleBusyError;

// 这个目录里的游戏正在主机上运行。读不到 Title ID、主机上运行的是同一游戏的正式版、固件上查不了时都算没在运行。
// 不能在 with_privileged_auth 里调用。
bool console_title_running(const std::string& game_dir);

// 盘游启动时按 /user/app/*/mount.lnk 把还没挂上的游戏目录挂回去。在主机桌面上删掉、又被系统注册回去的游戏顺带注销掉。
void restore_console_mounts();

// 在主机桌面上删掉的游戏：卸掉 /system_ex/app/<ID> 上还挂着的游戏目录，不然下一次整体重新扫描系统会把它当系统应用注册回来；
// 已经注册回来的注销掉。调注册接口之前都要做。在 with_privileged_auth 里、load_app_inst_util 之后调用。
void clear_stray_titles();

// ShadowMountPlus 在运行：线程名是 shadowmountplus.elf 或 shadowmount.elf。
bool shadowmount_running();

// 主机上装着这款游戏的安装包版（PKG 装好的，user/app/<ID>/app.pkg 在）。
bool console_app_installed(const std::string& title_id);

// 按线程名找进程，返回第一个对上的进程号，找不到时为 -1。
int find_process(std::initializer_list<const char*> thread_names);

// 逐个看主机上的进程，返回第一个 match(进程号) 为真的进程号，没有时为 -1。
int find_process_if(const std::function<bool(int)>& match);

// Kraken Mount 在运行：线程名对得上，或者本机 10101 端口回的版本里带 kraken_mount_version。结果记 5 秒。
bool kraken_running();

// 文件夹版、镜像版游戏的注册和挂载谁来做：ShadowMountPlus 或 Kraken Mount 在运行时交给它们，盘游不动手，
// 免得两边抢同一个游戏（两个工具都扫 /data/homebrew）；否则是 panplay。
std::string title_mounter();

// 游戏启动时谁把 fakelib 叠到沙盒上：ShadowMountPlus、Kraken Mount 或 BackPork 在运行时交给它们，否则是 panplay。
std::string fakelib_mounter();

// 已安装游戏启动时谁把 backport 的散文件放进沙盒 /app0（见 docs/adr/0015）：ShadowMountPlus 或 Kraken Mount
// 在运行时交给它们，否则是 panplay。BackPork 不做这件事。
std::string backport_redirector();

// 盘游注册的游戏（mount.lnk 在、不是正式版）的游戏目录，别的为空。
std::string managed_game_source(const std::string& title_id);
