#pragma once

#include <string>

// 已安装游戏（主机装好的 PKG）启动时，把 backport 的散文件用 NSFS 重定向进游戏沙盒的 /app0（见 docs/adr/0015）。
// 照 ShadowMountPlus 1.7 的 src/sm_pkg_backport.c（Kraken Mount 的 src/launch/nsfs.rs 是同一套的移植）：
// 打开 /dev/nsfsctl，按 panplay::plan_backport_redirects 排好的计划逐条建；记下 /app0 当时的命名空间
// （st_dev 和 statfs 的 fsid），只在同一个命名空间里删，命名空间没了重定向随它一起没了。

enum class RedirectState {
  not_nsfs,   // 沙盒的 /app0 不是 nsfs：还没挂好，或者不是已安装的游戏
  not_ready,  // /app0 还不是最终那个：里面还没有 eboot.bin、同时有两个、正被系统替换，过一会儿再试
  done,       // 建好了，或者出错了（error 不为空）
};

struct RedirectOutcome {
  RedirectState state = RedirectState::not_nsfs;
  int count = 0;
  std::string error;
};

// 已安装游戏沙盒的 /app0 挂好最终那个没有：done 是好了（error 不为空时是读不了），not_ready 稍等，not_nsfs 不是。
RedirectOutcome installed_app0_state(const std::string& title_id, const std::string& sandbox);

// 沙盒 /mnt/sandbox/<sandbox>/app0 是 nsfs 时把 backport 重定向进去。同一个命名空间里再调，返回上次建的条数。
// 建到一半失败时把已建的撤掉。
RedirectOutcome redirect_backport(const std::string& title_id, const std::string& sandbox, const std::string& backport);

// 撤掉这个沙盒里的重定向：命名空间还在时新的先删，已经没了算撤掉。返回 true 表示撤完了（或者本来就没有）；
// 删不掉时 busy 为 true 是要稍后再试，为 false 是别的错，已记日志，留着等命名空间没了。
bool release_backport(const std::string& sandbox, bool* busy);

// 有重定向正从这个目录（或者它里面、它外面）读：删掉或者换掉 backport 之前要等游戏退出。
bool backport_in_use(const std::string& dir);
