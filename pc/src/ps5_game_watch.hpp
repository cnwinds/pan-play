#pragma once

// 监视主机上游戏的启动和退出（见 docs/adr/0008、0015）：游戏沙盒一出现，就赶在游戏进程执行之前把 fakelib 用 unionfs
// 叠到沙盒的系统库目录上；主机装好的游戏还把 /data/homebrew/backports/<ID> 的散文件重定向进 /app0。进程退出就卸掉、撤掉；
// 每次启动的经过记到 panplay::game_launches()。
// 盘游启动服务前、恢复挂载之后调用一次。找不到 SceSysCore 等情况下记一行警告，不监视。
void start_game_watch();
