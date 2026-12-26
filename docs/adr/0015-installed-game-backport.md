# 0015 盘游自己把 backport 挂进主机装好的游戏

状态：已接受（2026-12-01）

## 背景

主机装好的游戏（[0014](0014-fpkg-install.md)），`/app0` 由系统用 nsfs 挂，不能像文件夹版那样直接把 backport 写进游戏目录。ShadowMountPlus 和 Kraken Mount 的做法都是用 `/dev/nsfsctl` 把文件重定向进去，盘游照做，不用另开它们。

## 决定

### 时机：沙盒一出现就做

用 kqueue 同时监视 `/mnt/sandbox` 目录和 `SceSysCore.elf` 的子进程。出现新的 `<ID>_NNN` 沙盒（`NPXS` 开头的系统应用不算）后：

1. 每毫秒看一次，最多 3 秒，之后每 10 毫秒看一次。系统库目录 `common/lib` 成了挂载点就叠 fakelib（早了会被 ShellCore 盖住），`/app0` 挂好最终那个就放 backport。
2. 游戏进程执行时是最后一次机会：系统库目录在就叠；`/app0` 还没好就不放了，记日志。
3. 11 秒还没有游戏进程就不等了。

`/app0` 好了的标准：是 nsfs 挂载点、是这个游戏唯一一个，里面有 `eboot.bin`。系统会先挂一个临时的，几毫秒后换掉。

### 散文件：NSFS 重定向

backport 目录是 `/data/homebrew/backports/<ID>`，没有时用名字以 `<ID>` 开头的第一个。只管主机装好的游戏；盘游注册的可以直接写游戏目录。

- **规划**（`core/` 的 `plan_backport_redirects`，有自检）：文件重定向到 `/app0` 里同一路径，`/app0` 里没有的目录整个重定向。`fakelib`、`fakelib2` 不放。文件和目录对不上、超过 256 条、超过 64 层都算错，一条也不建。
- **建**：create ioctl `0xC0406E00`。有一条失败就全部撤掉，详情页说「backport 文件没放进游戏：…」并弹通知。
- **撤**：delete ioctl `0xC0406E01`，游戏退出后撤，新的先撤。只在 `/app0` 还是建的时候那个时才撤，免得撤到别的游戏头上。忙时隔半秒重试，30 秒后放弃。
- 重定向还在时，这个 backport 目录不能换也不能删，提示先关游戏。

### fakelib

依次取 backport 的 `fakelib2`、`fakelib`，没有时取游戏自己 `/app0` 里的。叠法见 [0008](0008-fakelib.md)。

主机把游戏当明文 fPKG 读时（`/mnt/sandbox/pfsmnt/<ID>-app0` 是 `ppr_pfs`），backport `fakelib` 里的 `libSceAmpr.sprx`、`libScePlayGo.sprx` 不叠，改名加 `.panplay-skip`。

### 让给别的工具

| 在运行 | 散文件 | fakelib | 注册、挂镜像 | `/data`（[0017](0017-data-in-sandbox.md)） |
|---|---|---|---|---|
| ShadowMountPlus | 让 | 让 | 让 | 让 |
| Kraken Mount | 让 | 让 | 让 | 让 |
| BackPork | 盘游做 | 让 | 盘游做 | 盘游做 |

都按线程名认：`shadowmountplus.elf`、`shadowmount.elf`、`kraken-mount.elf`、`backpork.elf`。Kraken Mount 还看本机 10101 端口回的版本里有没有 `kraken_mount_version`。

## 不做

- 注入 ShellCore。

## 还没验证

散文件的 NSFS 重定向：在看过的 PS5 日志里还没有成功的记录。fakelib 已经实机可用（0008）。
