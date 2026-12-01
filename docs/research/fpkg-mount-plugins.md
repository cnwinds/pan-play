# Kraken Mount 和 ShadowMountPlus 能不能「直接挂载 fpkg」

调研日期：2026-11-30。各仓库的状态以当天 GitHub 上看到的为准。

## 一句话结论

部分属实，而且只对 Kraken Mount 成立。Kraken Mount 从第一个公开版本 v0.0.1-beta（2026-11-13）起，就能不安装、直接运行 **fPKG 安装包**（`.pkg`，文件头 `\x7FFIH`），但只限「明文 debug fPKG」。它也不是把 PKG 里的 PFS 当文件系统挂上：游戏启动时，替换进去的 `libSceAmpr.sprx`（ampr-emu-ng）在游戏进程里直接从 `.pkg` 读数据。ShadowMountPlus 截至 1.7beta12（2026-11-08），以及各分支的最新提交，都不能直接挂载 fPKG。它从 1.7beta8 起能把 PKG 交给系统安装器安装，能挂载的仍然只有 `.ffpkg`（UFS 镜像）、`.exfat`、`.ffpfs`、`.ffpfsc` 这几种镜像。

可信度：两条结论都有源码、官方发布说明和 issue 里作者本人的回复支撑，可信度高。Kraken Mount 具体能跑哪些游戏，作者自己也标着「实验性」，要逐个实机看。

## 概念区分

- **fPKG（fake PKG）**：自制签名的 PS5 PKG 安装包。Kraken Mount 的读取器把它拆成三层：文件头（`\x7FFIH`，第 5 字节为 0 表示 debug 包，非 0 是零售包）；外层 PFS，里面是 `uroot/pfs_image.dat`（游戏本体的内层 PFS 镜像，按 Kraken 压缩块存放）和 `uroot/naps_pkg_layout.dat`（压缩块布局）；还有一个 CNT 容器，存图标、`param.json`、加密的 `npbind.dat` 等（[pkg.rs 第 92–107 行、第 237–241 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/pkg.rs#L92-L107)，[lib.rs 的 `CNT_FALLBACKS`](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/lib.rs#L106-L123)）。源码确认。
- **明文和加密 fPKG**：外层 PFS 超级块 0x370 处是 `PPRPLAIN-NOAUTH!` 的是明文包，否则是 AES-XTS 加密包。Kraken Mount 只读明文包（[outer.rs 第 54–68 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/outer.rs#L54-L68)）。drakmor 的 kstuff 在 2026-09 有一个提交叫「Enable plaintext PPR interception through firmware 13.60」（[etawen.dev 上的提交](https://git.etawen.dev/drakmor/kstuff-lite/commit/12839cfac419e29597c747fe4d6f6824bf2095da)），ShadowMountPlus 1.7beta2 也提到「Plaintext PPR package games」（[发布说明](https://github.com/drakmor/ShadowMountPlus/releases/tag/1.7beta2)），说明明文 PPR 包是社区现在通行的一种 fPKG。
- **`.ffpkg`**：ShadowMountPlus 用的 UFS2 磁盘镜像，名字像 fpkg，其实不是安装包（[ShadowMountPlus README「Supported game formats」](https://github.com/drakmor/ShadowMountPlus/blob/1.7/README.md)）。盘游 ADR 0007 第 45–49 行记的就是它的挂载参数。官方说明确认。
- **传言里的 fpkg 指哪种**：Kraken Mount 说的「debug FPKG (`.pkg`)」是安装包，不是 `.ffpkg`（[README](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）。所以「不安装、直接玩 fPKG」对 Kraken Mount 是真的新能力；ShadowMountPlus 挂 `.ffpkg` 是老功能，和 fPKG 无关。

## Kraken Mount

### 基本信息

- 作者 quer3q，仓库 [quer3q/kraken-mount](https://github.com/quer3q/kraken-mount)。Rust 写的 PS5 ELF payload，GPL-3.0，独立仓库（不是 fork），2026-11-13 建库（[仓库 API](https://api.github.com/repos/quer3q/kraken-mount)）。
- 最新版本 v0.4.3，2026-11-29 发布，提交 `d031133`（[Release](https://github.com/quer3q/kraken-mount/releases/tag/v0.4.3)）。
- 它依赖同一作者的 [ampr-emu-ng](https://github.com/quer3q/ampr-emu-ng)。ampr-emu-ng 是 drakmor/ampr_emu 的硬分叉，从 v0.4.0（2026-11-13）起有 pkg 模式（[v0.4.0 Release](https://github.com/quer3q/ampr-emu-ng/releases/tag/v0.4.0)），最新正式版 v0.5.1（2026-11-23）。Kraken Mount 内置它的发布文件，启动时装到 `/data/krakenmount/ampr/`（[DESIGN.md 开头](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
- 功能（[README](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）：扫描内置盘、M.2、U 盘上的游戏，每个游戏注册一个桌面图标、不用安装；支持 debug fPKG、普通或 zstd/LZ4 打包的游戏文件夹，以及 `.exfat`、`.ffpkg`、`.ffpfs`、`.ffpfsc` 镜像（只读挂载）；另有系统安装器安装 fPKG/补丁/DLC、backport、内置 DLC 和 PlayGo 模拟库、风扇控制、兼容 ShadowMountPlus 的 API。

和 fPKG 有关的版本节点（全部来自 [Releases](https://github.com/quer3q/kraken-mount/releases)）：

| 版本 | 日期 | 变化 |
|---|---|---|
| v0.0.1-beta | 2026-11-13 | 首个公开版，不安装直接运行 debug fPKG，内置 ampr-emu-ng v0.4.0 |
| v0.2.0 | 2026-11-15 | 「All FPKG files are now supported, even sparse ones」；等 ShadowMountPlus 停掉才动手；只跑 elfldr 时也能注册 |
| v0.2.1 | 2026-11-16 | 只在外层容器里的存档图标、奖杯文件等放进缓存；自动补读权限 |
| v0.3.0 | 2026-11-18 | pkg 游戏一律用 ampr-emu-ng；内置 dlc_emu 0.3、pgo_stub 0.6 |
| v0.4.0 | 2026-11-25 | 能把 fPKG、补丁、DLC 交给系统安装器安装 |
| v0.4.2 | 2026-11-27 | 加上 `.exfat`、`.ffpkg`、`.ffpfs`、`.ffpfsc` 镜像 |
| v0.4.3 | 2026-11-29 | 当前最新 |

### 能不能直接挂 fPKG：能，限明文 debug fPKG

能，而且从 v0.0.1-beta 就能。发布说明原话是「It registers games from debug FPKG `.pkg` files … without installing them, and runs them through ampr-emu-ng」（[v0.0.1-beta](https://github.com/quer3q/kraken-mount/releases/tag/v0.0.1-beta)）。ampr-emu-ng v0.4.0 的说明是「The runtime reads the game's data straight from the `.pkg`, so you don't have to unpack it or install on the internal drive」，并要求「Make a plaintext debug FPKG `.pkg`」（[ampr-emu-ng v0.4.0](https://github.com/quer3q/ampr-emu-ng/releases/tag/v0.4.0)）。官方说明和源码都确认。

读取器拒收的包（源码确认）：

- 零售包：文件头第 5 字节不是 0（[pkg.rs 第 102–107 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/pkg.rs#L102-L107)）。
- AES-XTS 加密的包：外层超级块没有 `PPRPLAIN-NOAUTH!`（[outer.rs 第 54–68 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/outer.rs#L54-L68)）。
- LIH 补丁包（`\x7FLIH`）和 PS4 包（`\x7FCNT`）（[pkg.rs 第 92–100 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/pkg.rs#L92-L100)）。
- 用已经 ampr 打包过的文件夹做成的 PKG（里面有 `ampr_assets.index` 或 `ampr_zstd.index`）（[cache.rs 第 1284–1289 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/cache.rs#L1284-L1289)）。
- 读取器的说明是「plaintext, Kraken layout at any level (stored or Kraken-compressed blocks, sparse holes read as zeros, no byte shuffles), no LIH patch」（[lib.rs 第 1–6 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/lib.rs#L1-L6)）。

### 实现原理

它**不**用 LVD 或 MD 把 PKG 里的 PFS 挂成块设备，也没有 `pfs` 或 `ppr_pfs` 的 `nmount`。整个过程是用户态的，分五步（源码确认）：

1. **读包**：`crates/kraken-mount-pkg` 是从 ps5-dump-forge 移植的 `no_std` 读取器。它按文件头找外层 PFS，找到 `uroot/pfs_image.dat` 和 `uroot/naps_pkg_layout.dat`，按布局把内层每个文件映射成一串 Kraken 块，压缩块用自带的 Kraken 解码器解（[pkg.rs 第 237–241 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/pkg.rs#L237-L241)，[lib.rs](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/lib.rs)）。PFS 不解密，因为只收明文包；只有 CNT 容器里少数受保护条目（`nptitle.dat`、两个 `npbind.dat`）用全零的 debug passcode 解密后放进内存（[protected.rs](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/protected.rs)）。
2. **建缓存**：在内置盘 `/data/krakenmount/caches/<TITLE_ID>/` 建缓存，这个目录就是游戏的 `/app0`。`sce_sys/**`、`eboot.bin`、所有 `*.prx`/`*.sprx`、`decrypted/` 以外的 `*.elf` 解出来放成散文件（[cache.rs 第 86–95 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/cache.rs#L86-L95)）。其余文件留在 `.pkg` 里，只写两份 AMPR 索引（`ampr_emu.index` 是 AMPRIDX3 格式，`ampr_assets.index` 是 AMPRPAK4 格式），让 ampr-emu-ng 把 `.pkg` 当作一个由 RAW 块和 KRAKEN 块组成的包来读（[ampr_index.rs 第 1–3 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/ampr_index.rs#L1-L3)）。最后写一个 `kraken.image`，内容是 `kraken/<pkg 文件名>`（[cache.rs 第 1356–1361 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/cache.rs#L1356-L1361)）。索引描述不了的文件（稀疏空洞不在 256 KiB 块边界上、几个小文件共用一个压缩块）整个解出来；例子是 Astro Bot，156246 个文件里有 4668 个、19 MB 要解出来（[cache.rs 第 1295–1299 行的注释](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/cache.rs#L1295-L1299)）。
3. **注册到桌面**：照 ShadowMountPlus 的做法，把 `sce_sys` 复制到 `/user/app/<ID>/sce_sys`，复制 appmeta 和奖杯资料，用 `nullfs` 把缓存目录挂到 `/system_ex/app/<ID>`，再调 `sceAppInstUtilAppInstallTitleDir`；固件 12 起改成每轮扫描结束调一次 `sceAppInstUtilAppInstallAll`（[register.rs 第 1–3 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/register.rs#L1-L3)、[第 214–218 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/register.rs#L214-L218)，[DESIGN.md「Register」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。这和盘游 ADR 0003 的做法一样，只是 `app0` 换成了缓存目录。
4. **启动时挂进沙盒**：游戏沙盒一出现就等它的 `common/lib`，用 `unionfs` 把缓存里的 `fakelib/`（里面一定有 ampr-emu-ng 的 `libSceAmpr.sprx`）叠上去；把 `/data` 和各个 U 盘、扩展盘 `nullfs` 进沙盒。等系统把沙盒的 `/app0` 挂好，如果它是只读的，再用读写 `nullfs` 把 `/system_ex/app/<ID>` 盖上去；最后用**只读** `nullfs` 把 `.pkg` 所在的目录挂到 `/app0/kraken`。注释说明了为什么挂目录：「A single-file nullfs of the .pkg fails here with ENOTDIR」（[launch.rs 第 482–494 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/launch.rs#L482-L494)）。这些挂载游戏退出就卸，不卸会卡住系统清理沙盒，导致关机断电（[DESIGN.md「Launch」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
5. **游戏运行时**：ampr-emu-ng 在 `module_start` 时看到 `/app0/kraken.image`，并且它指向的文件大小和索引对得上，就进入 pkg 模式（[ampr-emu-ng AGENTS.md 第 11–21 行](https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/AGENTS.md#L11-L21)）。它挂钩 libkernel/libc 的文件接口，游戏对打包文件的 `read`、`pread`、`readv` 和内核 AIO 都由它接管，交给它自己的解码线程和读盘线程池，按索引从 `.pkg` 读块、在游戏进程里解 Kraken（[AGENTS.md 第 110–129 行](https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/AGENTS.md#L110-L129)，[rt/pack/pkg.rs](https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/crates/ampr-sys/src/rt/pack/pkg.rs)）。打不开 `.pkg` 时会退回 LZ4 模式，游戏就起不来（[issue #56 作者回复](https://github.com/quer3q/kraken-mount/issues/56)）。

### 要求

- 用 elfldr（端口 9021）或 payload-manager 加载。kstuff 不是启动 Kraken Mount 的前提，但自制签名的游戏要 kstuff 才能起来；ShadowMountPlus 在运行时 Kraken Mount 会一直等它停（[README「Download and run」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）。官方说明确认。
- 不需要 etaHEN。v0.2.0 起只有 elfldr 时它会自己把 `/system_ex` 重新挂成可写（[v0.2.0](https://github.com/quer3q/kraken-mount/releases/tag/v0.2.0)，[DESIGN.md「Register」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
- 交给系统安装器安装时，除了 kstuff，还要加载 fpkg-enable 和 ppr-patch（[README「Installing to the console」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）。
- README 没写支持哪些固件。issue 里的实机报告有 12.00、13.00、13.40、13.60（[#30](https://github.com/quer3q/kraken-mount/issues/30)、[#5](https://github.com/quer3q/kraken-mount/issues/5)、[#4](https://github.com/quer3q/kraken-mount/issues/4)、[#13](https://github.com/quer3q/kraken-mount/issues/13)）。
- 不能和 ShadowMountPlus 同时运行（README 原话「ShadowMount+ must not be running」）。作者在 [ShadowMountPlus #221](https://github.com/drakmor/ShadowMountPlus/issues/221#issuecomment-6896133205) 里也说明两边会注册同样的游戏、往同样的沙盒里挂。

### 限制

- **补丁包**：LIH 补丁包不能直接挂。补丁 `.pkg` 只能交给系统安装器装，而且要先装好本体（「A patch needs its game installed」，[README](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）。所以一个没安装、直接跑的 fPKG 游戏打不上补丁，只能换成已经合好新版本的完整 fPKG，或者用 `backports/<TITLE_ID>` 目录。源码和官方说明确认。
- **DLC**：游戏根目录有 `dlc_emu.ini` 时，自动把 drakmor 的 dlc_emu 加进 fakelib（[README「DLC and PlayGo emulators」和「Thanks」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）。DLC `.pkg` 可以交给系统安装器装，但直接跑的 fPKG 能不能用上装好的 DLC，没找到一手说明。
- **压缩**：Kraken 压缩块支持，「stored」块也支持；索引描述不了的文件解到内置盘（见上面实现原理第 2 步）。
- **稀疏 PKG**：v0.0.1-beta 不支持，非 ps5-dump-forge 做的包大量报「sparse extent」（[#4](https://github.com/quer3q/kraken-mount/issues/4)、[#5](https://github.com/quer3q/kraken-mount/issues/5)），v0.2.0 修好。
- **多文件 PKG**：读取器只打开一个文件，外层镜像超出文件末尾就报「truncated?」（[pkg.rs 第 115–119 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/pkg.rs#L115-L119)），所以拆成几个文件的 PKG 读不了。这是从源码推断的，文档里没直说。
- **空间**：`.pkg` 放在哪个盘都行，原地读取；缓存固定在内置盘，大小是解出来的散文件加上索引描述不了的文件（[DESIGN.md「Cache」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。内置盘剩余低于 20 GB（`low_space_gb`）时提示。交给安装器装时要求 `/user` 剩余至少是包大小加 10%（[DESIGN.md「Install」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
- **性能和兼容性**：作者一直标着实验性，「a pkg game can run worse than the same game in zstd packs」（[ampr-emu-ng v0.5.1](https://github.com/quer3q/ampr-emu-ng/releases/tag/v0.5.1)）；README 现在建议大型游戏还是装到内置盘（[README「Features」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)）。issue 里有单个游戏崩溃、关机的报告（[#30](https://github.com/quer3q/kraken-mount/issues/30)、[#35](https://github.com/quer3q/kraken-mount/issues/35)）。

## ShadowMountPlus

### 正式仓库和分叉

- 正式仓库是 [drakmor/ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus)，C 语言，GPL-3.0，默认分支 `1.7`，1583 星。GitHub 上它挂在 [RDX-Sci01/ShadowMount1.3GBT](https://github.com/RDX-Sci01/ShadowMount1.3GBT) 名下算 fork，但发布、issue 和开发都在 drakmor 这边（[仓库 API](https://api.github.com/repos/drakmor/ShadowMountPlus)）。
- 要区分的分叉：[quer3q/ShadowMountPlus](https://github.com/quer3q/ShadowMountPlus) 是 Kraken Mount 作者提 PR #200 用的分叉；MNeroba/ShadowKraken 是第三方把 Kraken Mount 的 fPKG 后端塞进 ShadowMountPlus 的实验分叉，2026-11-21 起转为私有（[作者评论](https://github.com/drakmor/ShadowMountPlus/issues/221#issuecomment-7065630161)），现在 API 返回 404。

### 最新版本

- 最新发布是 1.7beta12，2026-11-08（没有标成预发布）。内容是配置格式 v2、挂载和启动恢复、扫描容错等，没有 PKG 相关的条目（[1.7beta12](https://github.com/drakmor/ShadowMountPlus/releases/tag/1.7beta12)）。
- 各分支头：`1.7` 是 `0b56a1c`（2026-11-14，翻译修正）；`1.8` 是 `77c88f1`（2026-11-02，内容是金手指、PS4 配置、HFR、XML 补丁）；`main` 停在 2026-08-28，`dev` 停在 2026-06-03（[1.7 提交](https://github.com/drakmor/ShadowMountPlus/commits/1.7)，[1.8 提交](https://github.com/drakmor/ShadowMountPlus/commits/1.8)）。哪个分支都没有直接挂载 fPKG 的提交。

### changelog 和 README 里和 pkg 有关的内容

全部是「已安装的 PKG」和「安装 PKG」，没有挂载 PKG（[Releases](https://github.com/drakmor/ShadowMountPlus/releases)）：

| 版本 | 日期 | 内容 |
|---|---|---|
| 1.7beta2 | 2026-09-21 | 已安装的 PS5 PKG 游戏也能用 backport（NSFS 重定向）；明文 PPR 包游戏进休眠前先停掉 |
| 1.7beta4 | 2026-10-03（预发布） | API 和网页里列出已安装的 PKG |
| 1.7beta8 | 2026-10-26（预发布） | 从主机或外接存储安装 PKG，从 PC 浏览器流式安装 |
| 1.7beta10 | 2026-10-28 | 进休眠时不再强关 FPKG 游戏 |
| 1.7beta11 | 2026-10-29 | PC、本地、SMB 三种来源合成一个 PKG 安装队列 |

1.7 分支的 README 也是一样：「Install PKG files: install base games, game updates (patches), or DLC packages」，能挂载的格式表里只有 `.ffpkg`、`.exfat`、`.ffpfs`、`.ffpfsc` 和游戏文件夹（[README](https://github.com/drakmor/ShadowMountPlus/blob/1.7/README.md)）。官方说明确认。

### 能不能直接挂 fPKG：不能

- 镜像按扩展名识别，只认 `.ffpkg`（UFS）、`.exfat`、`.ffpfs`（PFS）、`.ffpfsc`（PFS 容器），别的都是 `IMAGE_FS_UNKNOWN`（[src/sm_image.c 第 339–355 行](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/src/sm_image.c#L339-L355)）。源码确认。
- `sm_pkg*` 一组文件只做 PKG 解析和安装：`sm_pkg.h` 是解析出 Title ID、类型（本体、补丁、DLC）、图标；`sm_pkg_native.h` 声明的是 `sceAppInstUtilInstallByPackage`、安装进度、DLC 状态这些系统安装接口（[include/sm_pkg.h](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_pkg.h)，[include/sm_pkg_native.h 第 59–60 行](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_pkg_native.h#L59-L60)）。源码确认。
- 直接挂 fPKG 在 ShadowMountPlus 这边只是一个还开着的功能请求：[#221「Direct PS5 debug FPKG mounting via Kraken Mount backend」](https://github.com/drakmor/ShadowMountPlus/issues/221)，2026-11-14 开，30 条评论，drakmor 本人一条都没回。Kraken Mount 作者在里面说，fPKG 挂载离不开 ampr-emu-ng，ShadowMountPlus 得先支持 ampr-emu-ng，也就是他的 PR #200（[评论](https://github.com/drakmor/ShadowMountPlus/issues/221#issuecomment-6896133205)）。[PR #200](https://github.com/drakmor/ShadowMountPlus/pull/200) 在 2026-11-29 被关闭，没有合并。
- ShadowKraken 分叉的测试者在 2026-11-25 放弃测试，分叉作者也表示不再继续（[评论](https://github.com/drakmor/ShadowMountPlus/issues/221#issuecomment-7160055400)）。

### 传言可能来自哪里

以下是推断，没找到传言的原帖：

1. Kraken Mount 本身：它确实能直接跑 fPKG，而且 v0.4.1 起在 `127.0.0.1:10101` 上回答 ShadowMountPlus 的 API，Playden、RecompStore 这些按 ShadowMountPlus 写的启动器会把它当成 ShadowMountPlus（[v0.4.1](https://github.com/quer3q/kraken-mount/releases/tag/v0.4.1)）。
2. ShadowMountPlus 的 #221 标题和 ShadowKraken 分叉，把「ShadowMount」和「Kraken」「直接挂 FPKG」放在了一起。
3. 「装好就能玩」被说成了「直接挂」：ShadowMountPlus 1.7beta8 起能装 PKG；2026-11 下旬 drakmor 的 kstuff 1.15-dr-test 系列放出了到固件 13.60 的 fPKG 支持（二手报道：[emu-radar](https://emu-radar.customfw.xyz/news/ps5-kstuff-1-15-dr-test3-fpkg-13-60/)、[StretchEcho 的推文镜像](https://nitter.rdrama.net/StretchEcho/status/2125706122330005831)）。中文站 PS5 小白盒的说法是「加载 kstuff-1.15-dr-test4 和 ShadowMountPlus 1.7beta12，装好 fpkg 即可直接玩」（[ps5box](https://www.ps5box.com/ps5dl/3589.html)），这是安装以后玩，不是直接挂载。
4. 名字相近：`.ffpkg` 和 fpkg 只差一个字母，Kraken Mount v0.4.2 又刚加上 `.ffpkg` 镜像支持。

## 对 pan-play 的意义

### 现状

盘游只装解压好的游戏文件夹和 `.exfat`/`.ffpkg` 镜像，只有 `.pkg` 的压缩包直接拒绝（`docs/game-folder-guide.md` 第 47、179 行）。镜像版用 LVD 挂成 `/dev/lvdN`，再按 exFAT 或 UFS 读写挂载，参数照 ShadowMountPlus（`pc/src/ps5_titles.cpp` 第 238–241 行的说明、第 375–385 行的参数）。注册、开机恢复、fakelib 分别见 ADR 0003、0007、0008。

Kraken Mount 的 fPKG 方案和盘游现在的镜像方案是两回事：它不用 LVD，不挂 PFS，靠的是游戏进程里的 ampr-emu-ng。所以「照着 Kraken Mount 做」不是给 `mount_image` 多加一个扩展名，而是要把它整条链路搬过来。

### 路线一：交给 Kraken Mount（改动最小）

盘游只负责把 `.pkg` 下载、解压到主机，挂载和注册交给 Kraken Mount。

需要的步骤：

1. 允许只有 `.pkg` 的资源安装，解压出来的 `.pkg` 原样放进 `<存放位置>/<Title ID>/`。Kraken Mount 会扫描扫描根目录下一层子目录里的文件，`/data/homebrew/<Title ID>/x.pkg` 能被找到（[DESIGN.md「Drives and scan roots」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。它自己会跳过 10 秒内还在变的文件（`stability_wait_seconds`）。
2. 装完可以调它兼容 ShadowMountPlus 的接口 `POST /api/v1/scan` 让它马上扫描。PS5 上走 `127.0.0.1:10101`，PC 上走主机的 8097 端口；`POST /api/v1/version` 回 `kraken_mount_version` 就说明在跑的是 Kraken Mount（[DESIGN.md「Web API」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
3. 装完后按文件头第 5 字节和外层超级块 0x370 处的 `PPRPLAIN-NOAUTH!` 判断是不是明文 debug 包（[pkg.rs 第 102–130 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/pkg.rs#L102-L130)，[outer.rs 第 61 行](https://github.com/quer3q/kraken-mount/blob/v0.4.3/crates/kraken-mount-pkg/src/outer.rs#L61)），不是的就提示只能安装。
4. 删除时可以调它的 `POST /api/delete/<TITLE_ID>`（8097 端口，先卸载、再删来源、再下架图标）；或者直接删掉 `.pkg`，Kraken Mount 在来源消失 300 秒后自己下架图标（`auto_remove_missing`、`auto_remove_delay_seconds`）（[DESIGN.md「Settings」「Web API」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。兼容接口里的 `games/uninstall` 会把路径加进排除列表、保留来源，不适合删除。

主要风险：

- Kraken Mount 也扫 `/data/homebrew`，会把盘游装的文件夹版、镜像版一起注册。两边同时动手会抢挂载，和 ADR 0003 里 ShadowMountPlus 的情况一样。所以检测到 Kraken Mount 在跑时，盘游要整体让出注册、挂载、fakelib（ADR 0003、0008 的检测要加上它），反过来它跑着的时候盘游自己的注册失效。它的进程名没有查到一手说明，按上面的 API 检测更可靠。
- 它挂镜像是只读的（[README](https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md)），backport 按 `backports/<TITLE_ID>` 目录找，和盘游「把 backport 写进镜像」「补丁放在游戏文件夹里」的约定不同。盘游让给它以后，已有游戏的 backport 是否都还生效，要实机看。
- 下载和续装上，`.pkg` 和镜像一样是一个几十 GB 的整文件，中途断了要从头解这个文件（同 ADR 0007 的已知限制）。

### 路线二：盘游自己照 Kraken Mount 做

需要的步骤：

1. 实现 fPKG 读取：文件头、CNT、外层 PFS、`pfs_image.dat` 和 `naps_pkg_layout.dat` 的布局、内层 PFS 目录树、Kraken 解码器、受保护条目的 SHA3 + AES-128-CBC 解密。Kraken Mount 这一块是一个独立的 Rust `no_std` crate，解码器部分 `decoder/` 约 50 KB 源码（[源码树](https://github.com/quer3q/kraken-mount/tree/v0.4.3/crates/kraken-mount-pkg/src)）。
2. 建缓存：解出 `sce_sys`、`eboot.bin`、模块和索引描述不了的文件，按 ampr-emu-ng 当前版本的 AMPRIDX3、AMPRPAK4 格式写索引，写 `kraken.image` 和全零卷 `kraken_zero.dat`。
3. 随包带 ampr-emu-ng 的 `libSceAmpr.sprx`，按需要再带 dlc_emu、pgo_stub，组进 fakelib。
4. 注册：ADR 0003 那套基本不用改，`app0` 换成缓存目录。
5. 启动时：在 ADR 0008 的 fakelib 叠加之外，再做 0008 里列在「不做」的事：往沙盒里 `nullfs` `/data` 和 U 盘，必要时盖一层读写 `/app0`，只读 `nullfs` `.pkg` 所在目录到 `/app0/kraken`，退出时按顺序卸干净。

主要风险：

- **时序**：ampr-emu-ng 只在 `module_start` 时选一次模式，那时 `/app0/kraken` 下的 `.pkg` 必须能打开，fakelib 也必须已经叠上，否则游戏读不到任何打包文件（[AGENTS.md 第 11–21 行](https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/AGENTS.md#L11-L21)，[#56](https://github.com/quer3q/kraken-mount/issues/56)）。盘游现在是在收到 exec 事件后才叠 fakelib，ADR 0008 自己也写了「可能在叠上之前就加载了系统库」。对 fPKG 来说输掉这一拍就是起不来，要求比文件夹版的 backport 严得多。Kraken Mount 是沙盒一出现就开始等 `common/lib` 和系统的 `/app0`，等到就挂，exec 之后约 10 毫秒还会补挂一次（[DESIGN.md「Launch」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
- **格式跟着上游变**：索引格式、`kraken.image` 的约定、全零卷都是 ampr-emu-ng 定的，同一个作者两个仓库一起改，ampr-emu-ng 在 2026-11-04 到 11-23 之间出了十个正式版。盘游自己写索引，ampr-emu-ng 一升级就可能对不上。
- **许可**：Kraken Mount、ampr-emu-ng、dlc_emu、pgo_stub 都是 GPL-3.0（或以后版本）。盘游仓库里没有许可证文件，要移植它们的代码，得先定盘游的许可。
- **工作量和效果**：要多维护一套 Rust 代码或者重写成 C++，性能还不如 zstd 打包和原生安装（作者自己的说法），游戏兼容性要逐个实机测。
- 和 Kraken Mount、ShadowMountPlus 互斥的问题和路线一相同。

### 路线三：用内核挂 PKG 里的 PFS（只是设想，没有一手来源证实）

盘游的 LVD 参数结构里本来就有层的偏移和大小（`pc/src/ps5_titles.cpp` 第 251–261 行），理论上可以把 `.pkg` 里外层 PFS 那一段直接挂成 `/dev/lvdN`。ShadowMountPlus 的注释说内核有 `ppr_pfs` 这条读路径，「interprets the PPR block metadata and can dispatch Kraken」，而它自己挂 PFS 用的是经典 `pfs`、只解 zlib（[sm_mount_defs.h 第 129–137 行](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_mount_defs.h#L129-L137)、[第 289–290 行](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_mount_defs.h#L289-L290)）。前面提到的 kstuff 提交改的也是内核 `ppr_pfs` 取 XTS、CMAC 密钥和验证镜像的位置，说明装好的明文 fPKG 是由内核的 `ppr_pfs` 读的。可是没有任何一个项目公开演示过不经安装、用内核把一个 `.pkg` 挂起来，Kraken Mount 的作者也选了用户态那条路。这条路线只能当研究方向，不能当方案。

### 另一条已经被验证的路：交给系统安装器

如果目标只是「资源站的 PKG 能用」，而不是「不安装」，Kraken Mount（v0.4.0 起）和 ShadowMountPlus（1.7beta8 起）都已经做了：在本机起一个 HTTP 服务把 `.pkg` 发给系统，调 `sceAppInstUtilInstallByPackage`，再轮询安装进度（[DESIGN.md「Install」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)，[sm_pkg_native.h](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_pkg_native.h)）。这条路加密包、补丁包、DLC 包都能装，但要 kstuff、fpkg-enable、ppr-patch，还要内置盘有包大小 1.1 倍的空间。这不在本次问题的范围里，记在这里供以后取舍。

### 顺带发现：ShadowMountPlus 1.7 的镜像参数变了

盘游现在的参数（exFAT 用 `image_type` 0；UFS 用 `image_type` 7、`secondary_unit` 4096）对应的是 ShadowMountPlus 1.6 的旧配置。1.7 对放在 `/data` 或 `/user` 下的镜像改用 `image_type` 5，`secondary_unit` 一律 64 KiB，只有别处的镜像才用旧配置（[sm_mount_defs.h 第 40–53 行](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_mount_defs.h#L40-L53)，[sm_image.c 第 250–268 行](https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/src/sm_image.c#L250-L268)）。它的注释还说明 UFS 的 `0x10000000` 只是 `MNT_NOATIME`，不是什么下载数据模式。这和 fPKG 无关，要不要跟进要另外实机验证。

### 评估结论

- 盘游自己实现 fPKG 直接运行（路线二）可以做，但等于在盘游里再造一个 Kraken Mount 的核心，还要追着 ampr-emu-ng 的格式改，而且启动时序比现在的 fakelib 严，风险和维护成本都高。
- 更现实的是路线一：盘游只负责把明文 fPKG 放到主机上，Kraken Mount 在跑时整体让给它，就像现在对 ShadowMountPlus 那样。
- 如果更在意兼容性和性能，交给系统安装器比直接运行 fPKG 稳。

## 把 fPKG 解成游戏文件夹的工具

有，而且有好几个。它们都只解 debug fPKG（明文，或者用已知 passcode、默认全零加密的），零售包都拒收，LIH 补丁包也不在支持范围里。解出来是普通的游戏文件夹（`eboot.bin`、`sce_sys` 等），盘游现在的文件夹注册流程（ADR 0003）就能用。

| 工具 | 运行在 | 最新版本 | 说明 |
|---|---|---|---|
| [PS5 Dump Forge](https://github.com/quer3q/ps5-dump-forge)（quer3q，Kraken Mount 的作者） | PS5 载荷，Windows、macOS、Linux 的程序和命令行 | v0.6.1，2026-11-29 | 文件夹、`.exfat`、`.ffpkg`、`.ffpfs`、`.ffpfsc`、`.pkg` 之间互转，也能直接读装着一款游戏的 zip、7z、rar。读 `.pkg` 的代码是 `crates/ps5-dump-forge-fpkg`，Kraken 解码器是开源的 `kraken_image`，不依赖 Oodle（[README](https://github.com/quer3q/ps5-dump-forge/blob/main/README.md)、[AGENTS.md](https://github.com/quer3q/ps5-dump-forge/blob/main/AGENTS.md)、[Releases](https://github.com/quer3q/ps5-dump-forge/releases)）。GPL-3.0。 |
| [PS5 PKG Tool](https://github.com/pearlxcore/PS5PkgTool)（pearlxcore） | Windows 图形界面 | v1.3.0，2026-10-11 | 读、校验、解出 debug fPKG，能转成 exFAT、FFPKG、FFPFSC。1.3.0 起能读明文外层 PFS 和稀疏的 NAPS 布局（[v1.3.0](https://github.com/pearlxcore/PS5PkgTool/releases/tag/v1.3.0)）。Kraken 解码靠 Oodle 的 `oo2core_9_win64.dll`，只有 Windows 版。 |
| [PS5 FPKG Converter](https://github.com/sub0x00001/ps5-fpkg-converter)（sub0x00001） | Windows 命令行和图形界面 | 未核对 | `.pkg` 转文件夹、`.ffpfs`、`.ffpfsc`，引擎是 ps5-ultrapack。说明里写解出的文件夹可以直接放进 `/data/homebrew`，临时目录要留出包大小 1.5 倍的空间。仓库名和简介在 GitHub 上核对过，详细说明只在镜像站看到。 |
| [Packwright](https://github.com/itsmemac/Packwright)（itsmemac） | Windows、Linux、macOS | 未核对 | `packwright extract game.pkg -o 文件夹`，自己写的包读取引擎。作者说明只在电脑上核对过文件一致，没在主机上测过。 |

另有两个面向模拟器、重链接的解包工具（PS5PCEM 的 `pkgextractor`、awake-devel/pkg-to-anyps5），不是给主机用的，不列。

要注意的地方：

- **空间**：包里的游戏数据是 Kraken 压缩的，解成文件夹会变大。Dump Forge 的分支说明里写 fPKG 比原游戏小 30% 到 60%，反过来文件夹就要大这么多。解的过程中包和文件夹同时在盘上。
- **能不能玩**：fPKG 里的 `eboot.bin` 和模块本来就是自制签名的，解出来跟普通的文件夹版一样，要 kstuff 才能启动。各工具都没有给出逐个游戏的实机结果，盘游这边也还没试。
- **当前的 fPKG 是明文包**：Dump Forge 的格式说明写着，主机现在只认外层 PFS 带 `PPRPLAIN-NOAUTH!` 的 fPKG，原生 AES-XTS 加密的过不了主机的验证（[AGENTS.md](https://github.com/quer3q/ps5-dump-forge/blob/main/AGENTS.md)）。所以现在能在主机上装的 fPKG 大概率都是明文的，这几个工具都能解；更早用 passcode 加密的包，要用 PS5 PKG Tool 或者 LibProsperoPKG 输入 passcode。

### fPKG 能不能顺序读一遍就解成文件夹

不能。fPKG 从里到外都是「数据在前、目录在后」，顺序读的时候，前面流过的几乎全是还不知道属于哪个文件的压缩块：

- 内层 `pfs_image.dat` 是各文件内容按顺序拼起来的，内层的超级块和 inode（文件名、每个文件的位置和大小）在最后一个文件后面（[pkg-to-anyps5「What it reads」](https://github.com/awake-devel/pkg-to-anyps5#what-it-reads)；LibProsperoPKG 叫它 data-first image，见 [implementation-status](https://github.com/SvenGDK/LibProsperoPKG/blob/main/docs/implementation-status.md)）。
- 外层 PFS 也是数据在前，超级块不在开头（「plaintext superblock at a non-zero image block」），位置要按文件头里记的块号去找（同上；Kraken Mount 的 `Header` 里有 `sb_index`）。
- 放 `param.json`、图标的 CNT 在整个外层 PFS 之后：CNT 的偏移等于 PFS 偏移加 PFS 大小（LibProsperoPKG 同一文档的 split package 一节）。
- 每个 256 KiB 块压没压缩、压成多大，记在 `naps_pkg_layout.dat` 里，不读它没法可靠地切开 Kraken 块。

所以所有解包工具都要求 `.pkg` 是能随机读的本地文件（Dump Forge：「A `.pkg` or an archive source has to be on this device」）。

参考数字：pkg-to-anyps5 实测 93 GB 的包解出 134 GiB、2.4 GB 的 Unity 包解出 7.7 GiB；Dump Forge 在 PS5 上 4 线程解 Kraken 约 49 MB/s（[AGENTS.md](https://github.com/quer3q/ps5-dump-forge/blob/main/AGENTS.md)，`crates/ps5-dump-forge-ps5` 一条）。

### 自己写一个在游戏里直接读 fPKG 的插件要做什么

这样的插件就是 ampr-emu-ng（v0.5.1，`no_std` Rust，GitHub 统计 Rust 源码约 2.4 MB），Kraken Mount 只是在它外面做注册和启动时的挂载（[ampr-emu-ng AGENTS.md](https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/AGENTS.md)）：

- 它替换游戏的 `libSceAmpr.sprx`，导出 137 个符号，其中 118 个是 `sceAmpr*`，用软件模拟系统的 AMPR/APR 文件接口；`module_start` 时只选一次模式，pkg 模式要求那一刻 `/app0/kraken.image` 指的 `.pkg` 已经能打开。
- 还要挂钩 libkernel/libc 的文件接口、游戏自己的内核 AIO（`sceKernelAioSubmitReadCommands*` 等）、线程创建（游戏建线程报 EAGAIN 时让出自己的线程）和存档图标接口。
- 在游戏进程里自己开解码线程和读盘线程池（4 个解码、8 个读盘，跑在 CPU 0–5），用软件解 Kraken，和游戏抢 CPU、内存。
- `eboot.bin`、模块、`sce_sys` 仍要解成真文件，由 Kraken Mount 放在缓存目录里。

Dump Forge 能复用的只是读包和解 Kraken 这一层（Kraken Mount 的 `kraken-mount-pkg` 就是从它移植的），运行时这一层它没有。

对比：主机正常安装的游戏在 `/user/app/<ID>/app.pkg` 里仍然是整个包（盘游 ADR 0003 按它认正式版；Dump Forge v0.6.1 能把已安装 fPKG 的 `app.pkg` 当源打开，[Release](https://github.com/quer3q/ps5-dump-forge/releases/tag/v0.6.1)），由系统自己的读取路径读，不用解成文件夹，也不用在游戏进程里软件解压。

## 未能证实的点

- 资源站上的 fPKG 是不是都是明文包：没有一手来源。只知道 Kraken Mount 的 issue 里，「不是 ps5-dump-forge 做的」包走到了稀疏区段那一步才被拒（[#4](https://github.com/quer3q/kraken-mount/issues/4)），说明至少有一部分外来包是明文的；没看到有人报加密包被拒。
- Kraken Mount 支持的固件范围：README 不写，只有 issue 里 12.00 到 13.60 的实机报告。
- 直接运行的 fPKG 游戏能不能用上系统里装好的 DLC：没有说明。设计文档只写了另一种情况：已经装到主机、又改由 ampr-emu-ng 运行的 debug fPKG 不读系统装的补丁 `/user/patch/<ID>`（[DESIGN.md「Flow」](https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md)）。
- 一般游戏的缓存要占多少内置盘空间：没有一手统计，只有 Astro Bot 额外解出 19 MB 这一个例子。
- 拆成多个文件的 PKG：从源码推断读不了，文档没有明说。
- kstuff 1.15-dr-test 系列的 fPKG 支持：只在 Discord 和 MediaFire 发，GitHub 上的 [drakmor/kstuff-lite](https://github.com/drakmor/kstuff-lite) 最后一次推送是 2026-09-21；版本号、发布日期、适用固件只有二手报道。2026-11-30 补查 [EchoStretch/kstuff-lite](https://github.com/EchoStretch/kstuff-lite)：
  - GitHub 上最新发布仍是 [v1.11](https://github.com/EchoStretch/kstuff-lite/releases/tag/v1.11)（2026-09-20），「Supports Firmware 1.00-13.60」说的是 kstuff 本身，fPKG 只写到「Added Fpkg Upto 11.40」「Fixed Fpkg For 11.60」。最后一次推送是 2026-10-20。
  - 源码确认 main 上 13.60 的 fPKG 是关着的：[a7ca1c3](https://github.com/EchoStretch/kstuff-lite/commit/a7ca1c3)（2026-09-19）「Enable plaintext PPR interception through firmware 13.60」，第二天 [bd8928c](https://github.com/EchoStretch/kstuff-lite/commit/bd8928c)「Limit plaintext PPR mounts to firmware 11.60」在 `ps5-kstuff/uelf/fpkg.c` 的 `get_ppr_profile` 里加了 `if(FWVER > 0x1160) return NULL;`，现在的 main 还是这样。11.60 以上装好的 fPKG 启动时挂载会失败。
  - 到 13.60 的 fPKG 在 `kstuff-1.15-dr-test3-stable`：EchoStretch 本人 2026-11-25 发推「Stable FPKG support up to firmware 13.60」，下载在 MediaFire（[推文镜像](https://nitter.gq/StretchEcho/status/2125706122330005831)）。drakmor 2026-11-29 又出了实验版 `1.15-dr-test5`，主要修 12.xx，13.xx 仍建议用 test3-stable（二手：[BiteYourConsole](https://www.biteyourconsole.net/2026/11/29/nuovo-kstuff-ps5-v1-15-dr-test5-supporto-firmware-13-60-e-fix-per-i-firmware-12-xx/)）。这是走系统安装器装好再玩，读取由系统做、用硬件解压，不是不安装直接读 `.pkg`。源码没有公开（[issue #111](https://github.com/EchoStretch/kstuff-lite/issues/111) 有人催发布）。
- drakmor 对 #221、PR #200 的态度：他没有公开回复，PR #200 关闭的原因不明。ShadowKraken 已转私有，源码看不到。
- 路线三（内核挂 PKG 里的 PFS）：没有任何一手来源证实可行。
- Kraken Mount 在主机上的进程名或线程名：没查到，盘游检测它只能先按 API 来。
- 传言的原始出处：没找到原帖，「传言可能来自哪里」一节是推断。

## 来源

一手来源，Kraken Mount（标签 v0.4.3，提交 `d031133`）：

- 仓库和 README：https://github.com/quer3q/kraken-mount ，https://github.com/quer3q/kraken-mount/blob/v0.4.3/README.md
- 设计文档：https://github.com/quer3q/kraken-mount/blob/v0.4.3/DESIGN.md
- 发布列表：https://github.com/quer3q/kraken-mount/releases
- PKG 读取器：https://github.com/quer3q/kraken-mount/tree/v0.4.3/crates/kraken-mount-pkg/src （`lib.rs`、`pkg.rs`、`outer.rs`、`protected.rs`）
- 缓存、索引、注册、启动：https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/cache.rs ，https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/ampr_index.rs ，https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/register.rs ，https://github.com/quer3q/kraken-mount/blob/v0.4.3/src/launch.rs
- issue：[#4](https://github.com/quer3q/kraken-mount/issues/4)、[#5](https://github.com/quer3q/kraken-mount/issues/5)、[#8](https://github.com/quer3q/kraken-mount/issues/8)、[#9](https://github.com/quer3q/kraken-mount/issues/9)、[#13](https://github.com/quer3q/kraken-mount/issues/13)、[#30](https://github.com/quer3q/kraken-mount/issues/30)、[#35](https://github.com/quer3q/kraken-mount/issues/35)、[#52](https://github.com/quer3q/kraken-mount/issues/52)、[#56](https://github.com/quer3q/kraken-mount/issues/56)

一手来源，ampr-emu-ng（main，提交 `b2be90d`）：

- 仓库和 README：https://github.com/quer3q/ampr-emu-ng
- AGENTS.md：https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/AGENTS.md
- pkg 模式运行时：https://github.com/quer3q/ampr-emu-ng/blob/b2be90d70e0fc266345321d6edbaf4914d1c699b/crates/ampr-sys/src/rt/pack/pkg.rs
- 发布：https://github.com/quer3q/ampr-emu-ng/releases/tag/v0.4.0 ，https://github.com/quer3q/ampr-emu-ng/releases/tag/v0.5.1

一手来源，ShadowMountPlus（分支 1.7，提交 `0b56a1c`）：

- 仓库：https://github.com/drakmor/ShadowMountPlus
- README：https://github.com/drakmor/ShadowMountPlus/blob/1.7/README.md
- 发布列表：https://github.com/drakmor/ShadowMountPlus/releases （重点看 1.7beta2、1.7beta8、1.7beta12）
- 镜像识别和参数：https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/src/sm_image.c ，https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_mount_defs.h
- PKG 安装：https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_pkg.h ，https://github.com/drakmor/ShadowMountPlus/blob/0b56a1c25e8f07584135fd537ce49736562d6b07/include/sm_pkg_native.h
- 分支提交：https://github.com/drakmor/ShadowMountPlus/commits/1.7 ，https://github.com/drakmor/ShadowMountPlus/commits/1.8
- 功能请求和 PR：https://github.com/drakmor/ShadowMountPlus/issues/221 ，https://github.com/drakmor/ShadowMountPlus/pull/200

一手来源，kstuff：

- https://github.com/drakmor/kstuff-lite （GitHub 上最后推送 2026-09-21）
- 作者提交的镜像站：https://git.etawen.dev/drakmor/kstuff-lite/commit/12839cfac419e29597c747fe4d6f6824bf2095da

一手来源，把 fPKG 解成文件夹的工具：

- PS5 Dump Forge：https://github.com/quer3q/ps5-dump-forge （README、AGENTS.md、Releases；分支说明 https://github.com/itanivalkyrie/ps5-dump-forge ）
- PS5 PKG Tool：https://github.com/pearlxcore/PS5PkgTool/releases
- PS5 FPKG Converter：https://github.com/sub0x00001/ps5-fpkg-converter
- Packwright：https://github.com/itsmemac/Packwright
- LibProsperoPKG：https://github.com/SvenGDK/LibProsperoPKG/blob/main/docs/implementation-status.md

二手来源（只当线索）：

- https://emu-radar.customfw.xyz/news/ps5-kstuff-1-15-dr-test3-fpkg-13-60/
- https://nitter.rdrama.net/StretchEcho/status/2125706122330005831
- https://www.ps5box.com/ps5dl/3589.html
