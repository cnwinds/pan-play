# 0015 盘游自己把 backport 挂进主机装好的游戏

状态：已接受（2026-12-01）

## 背景

fPKG 装好后（[0014](0014-fpkg-install.md)），backport 文件放在 `/data/homebrew/backports/<Title ID>`。原来盘游只把文件放好，生效要靠 ShadowMountPlus 1.7beta2+ 或 Kraken Mount；两个都没开时，降级过的 `eboot.bin`、`sce_module` 和 `fakelib` 都用不上，要求新固件的游戏照样起不来。盘游自己的 fakelib（[0008](0008-fakelib.md)）只管它注册的文件夹版、镜像版游戏，而且是游戏进程执行后才叠。

主机装好的游戏，`/app0` 是系统用 nsfs 挂的，不能像文件夹版那样直接把文件写进游戏目录。两个工具的做法一样：

- ShadowMountPlus 1.7（`src/sm_pkg_backport.c`、`src/sm_fakelib.c`）：打开 `/dev/nsfsctl`，用 create ioctl（`0xC0406E00`）把 backport 里的每个文件重定向到沙盒 `/app0` 里同一路径，`/app0` 里没有的目录整个重定向；游戏退出用 delete ioctl（`0xC0406E01`）撤掉。时机靠注入 ShellCore。
- Kraken Mount（`src/launch/nsfs.rs`、`src/launch.rs`）：同样的 ioctl，不注入 ShellCore，改成 kqueue 监视 `/mnt/sandbox`，沙盒一出现就每毫秒看一次，赶在游戏进程执行之前做完。

## 决定

### 时机：沙盒一出现就做

监视线程（0008）除了 `SceSysCore.elf` 的子进程，还用 kqueue 监视 `/mnt/sandbox` 目录（`NOTE_WRITE | NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE`），监视不了时每 250 毫秒列一次。出现新的 `<ID>_NNN` 沙盒（系统应用 `NPXS` 不算）就决定这次要做什么，然后：

1. 每毫秒看一次，最多 3 秒：系统库目录 `common/lib` 已经是挂载点了就叠 fakelib（在 ShellCore 挂好之前叠会被盖住）；`/app0` 挂好最终那个了就放 backport。
2. 3 秒还没做完，每 10 毫秒看一次，直到游戏进程执行。
3. 游戏进程执行时是最后一次机会：系统库目录在就叠（不管是不是挂载点，同 0008 原来的做法），`/app0` 还没好就不放了，记日志。
4. 沙盒出现 11 秒还没有游戏进程就不等了，做好的留到沙盒没了再撤（同 Kraken Mount）。

`/app0` 好了的标准照 ShadowMountPlus：这个沙盒的 `/app0` 是 nsfs 挂载点，是这个游戏唯一一个 nsfs 的 `/app0`，里面有 `eboot.bin`（系统先挂一个 nsfs 的 `/app0`，几毫秒后换成最终那个）。

这同样用于盘游注册的游戏的 fakelib：以前进程执行后才叠，现在沙盒出现就叠，游戏加载系统库之前就叠好了。

### backport 的散文件：NSFS 重定向

只管主机装好的游戏（不是盘游注册的，`/app0` 是 nsfs）。backport 目录是 `/data/homebrew/backports/<ID>`，没有时用名字以 `<ID>` 开头的目录里按名字排第一个（同 ShadowMountPlus）。

- 规划（`core/` 的 `plan_backport_redirects`，有自检）：按名字顺序走 backport 目录。文件重定向到 `/app0` 里同一路径（类型 PLAIN）；`/app0` 里没有的目录整个重定向（类型 OVERLAY），有的目录往里走。根目录下的 `fakelib`、`fakelib2` 不放（它们叠到系统库上）。文件和目录对不上（backport 里是文件、游戏里是目录或者反过来）算错；超过 256 条、目录超过 64 层算错，一条也不建。
- 建：先用进程原来的身份打开 `/dev/nsfsctl`，被拒绝时换特权身份。打开以后再确认一次 `/app0` 还是刚才那个（设备号和 `statfs` 的 `f_fsid`），然后一条条建；有一条失败就把建好的撤掉，详情页说「backport 文件没放进游戏：…」，弹通知。
- 撤：游戏进程退出、沙盒没了时撤，新的先撤。只在 `/app0` 还是建的时候那个命名空间时才按路径撤；命名空间确认没了的，重定向随它一起没了，不用撤；确认不了的不撤（免得撤到别的游戏头上）。忙（`EBUSY`）时隔半秒重试，30 秒后放弃，留着等沙盒没了一起没。
- 游戏开着、重定向还在时，backport 目录不能删、不能换：放 backport、删游戏都提示「游戏正在运行，先关掉游戏再试」。

### backport 的 fakelib

主机装好的游戏，fakelib 依次取 backport 的 `fakelib2`、`fakelib`，没有时取游戏自己 `/app0` 里的 `fakelib2`、`fakelib`（同 ShadowMountPlus）。叠法照 0008（unionfs、`libkernel.sprx` 不叠）。

主机把这个游戏当明文 fPKG 读时（`/mnt/sandbox/pfsmnt/<ID>-app0` 是 `ppr_pfs`），backport 的 `fakelib`（不是 `fakelib2`）里的 `libSceAmpr.sprx`、`libScePlayGo.sprx` 不叠，用系统自己的：ShadowMountPlus 是删掉，盘游改名加 `.panplay-skip`，不删用户的文件。

### 让给别的工具

- 散文件：ShadowMountPlus 或 Kraken Mount 在运行时交给它们。
- 文件夹版、镜像版的注册、挂镜像、开机恢复挂载、注销（[0003](0003-register-games-on-console.md)）：原来只让给 ShadowMountPlus，现在 Kraken Mount 在运行时也让给它。它也扫 `/data/homebrew`、注册它找到的游戏，同时动手会抢同一个游戏。
- fakelib：ShadowMountPlus、Kraken Mount 或 BackPork 在运行时交给它们。BackPork 不放散文件，这时散文件盘游照放。
- ShadowMountPlus 按线程名（`shadowmountplus.elf`、`shadowmount.elf`）认。Kraken Mount 按线程名 `kraken-mount.elf`，或者本机 `127.0.0.1:10101` 回 `POST /api/v1/version` 的内容里带 `kraken_mount_version`（它兼容 ShadowMountPlus 的接口），结果记 5 秒。

### 启动经过

启动经过（0008）多记散文件放了几条、出了什么错（`redirects`、`redirect_error`）。带 backport 的已安装游戏、叠了自带 fakelib 的游戏也记。fakelib 在进程执行之前叠好的，用时记 0。

## 不做

- 注入 ShellCore（仍然不做，同 0008）。监视沙盒目录加上每毫秒看一次，Kraken Mount 实际能赶上。
- 往盘游注册的游戏的 `/app0` 里重定向：它们的游戏目录可以直接写，backport 照 0007、0012 叠进游戏目录。
- ShadowMountPlus 的全局 fakelib、~~往沙盒里挂 `/data` 和 U 盘~~、补系统库（emulators）。→ 2026-12-26 起给移植和自制游戏挂 `/data`，U 盘仍然不挂，见 [0017](0017-data-in-sandbox.md)。

## 影响

- 主机上只开盘游时，fPKG 装好的游戏的 backport 也生效了。
- Kraken Mount 开着时，盘游不再注册、挂载文件夹版和镜像版游戏，详情页提示先停掉它，和 ShadowMountPlus 开着时一样。
- 不是盘游注册的游戏，`/app0` 里自带 `fakelib` 的，盘游也会叠上（ShadowMountPlus 也这样）。
- 每次有游戏沙盒出现，盘游最多每毫秒看一次、持续 3 秒，之后每 10 毫秒看一次直到游戏进程执行。
- 新增 `pc/src/ps5_nsfs.cpp`；`pc/src/ps5_game_watch.cpp` 改成以沙盒为单位；`core/` 的 `game_launch` 多了 `find_backport_dir`、`plan_backport_redirects` 和自检。
- 实机待验证：`/dev/nsfsctl` 要不要特权身份、沙盒出现后能不能赶在游戏进程执行之前做完、明文 fPKG 的判断、Kraken Mount 的探测。
