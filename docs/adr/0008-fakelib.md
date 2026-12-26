# 0008 游戏启动时挂上 backport 的 fakelib

状态：已接受（2026-10-31）

## 背景

游戏要求的固件比主机新时，backport 里常带一个 `fakelib`（或 `fakelib2`），放的是这台主机能用的系统库。系统库从游戏沙盒的 `common/lib` 加载，光放在游戏目录里不起作用，要在启动时叠上去。游戏从主机桌面启动，盘游也要能看到启动成没成功。

## 决定

### 叠 fakelib

盘游常驻一个线程监视游戏沙盒，沙盒一出现就叠，赶在游戏进程执行之前。时机和主机装好的游戏怎么取 fakelib，见 [0015](0015-installed-game-backport.md)。

1. 盘游注册的游戏按 `mount.lnk` 找到真实游戏目录，依次找 `fakelib2`、`fakelib`，取第一个。
2. 用 unionfs 叠到沙盒的 `common/lib` 上，同名库用 fakelib 的。参数照 ShadowMountPlus（`copymode=transparent`、`notime`、`fnodup`），不接受时退回不带参数。
3. `libkernel.sprx` 改名为 `libkernel.sprx.panplay-skip`，不叠内核库，也不删用户的文件。
4. 用进程原来的身份挂，被拒绝时才换特权身份，免得和正在进行的注册抢锁而挂晚了。
5. 游戏进程退出就卸，忙时隔半秒重试，30 秒后放弃。
6. ShadowMountPlus、Kraken Mount 或 BackPork 在运行时交给它们，详情页说明由谁挂。

实测：沙盒出现后约 80～200 毫秒叠上，都赶在进程执行之前。

### 启动经过

每次启动记下进程号、挂了哪个 fakelib、挂载错误、多久后退出，日志里一行。退出后 5 秒内又执行的算同一次（游戏自己换执行文件）。只有出了问题时详情页才说一句，比如「启动后 4 秒就退出了，多半是崩溃」。

选目录、找沙盒、记录规则放在 `core/` 的 `game_launch`，有自检；`pc/src/ps5_game_watch.cpp` 只剩调系统的部分。

## 不做

- 注入 ShellCore：要按固件维护偏移表，监视沙盒目录已经赶得上。
- ShadowMountPlus 的全局 fakelib、补系统库（emulators）。
- 读内核日志分析崩溃原因。
- 在盘游里启动游戏：要先关掉正在运行的游戏和主机浏览器，不值得。
