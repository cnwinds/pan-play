# 0014 fPKG 资源交给主机的安装接口装

状态：已接受（2026-12-01）

## 背景

资源站上标「fpkg」的是自制签名的 PS5 安装包（`.pkg`，文件头 `\x7FFIH`），不是 ShadowMountPlus 的 `.ffpkg` 镜像（[0007](0007-game-format-variants.md)）。原来盘架不收这种链接，盘游遇到压缩包里只有大 `.pkg` 的直接拒绝（「是 PKG 安装包，盘游装不了」）。

现在主机这边的破解环境能装 fPKG 了（kstuff 加上 fpkg-enable、ppr-patch；ShadowMountPlus 1.7beta8、Kraken Mount v0.4.0 都已经在用同样的做法装 PKG）：本机起一个 HTTP 服务把 `.pkg` 发给系统，调 `sceAppInstUtilInstallByPackage`，轮询 `sceAppInstUtilGetInstallStatus` 到 `playable`。调研见 `docs/research/fpkg-mount-plugins.md`。

fPKG 资源的形式比文件夹版还杂：有的直接分享 `.pkg`（本体、补丁、DLC 各一个），有的把几个 `.pkg` 打进一个压缩包，有的另附 backport 文件、只给某些固件或 PS5 Pro 用的补丁，说明写在帖子或说明文件里。

## 决定

### 盘架：收 fPKG，大模型排安装顺序

- 链接格式多一种 `pkg`，网盘目录 `@pkg`，界面显示「fPKG」。默认顺序：文件夹 > fPKG > ZSTD > exFAT > 其他。以前标着「自动跳过：PKG 格式，不收录」的链接，盘架启动时按现在的规则重新挑一遍（挑中的恢复成可转存，不自动转存）。
- 「每种格式只收录一个版本」关掉时全部收录。
- `pkg` 格式（或者分享里没有压缩包、只有大于 32 MB 的 `.pkg`，或者盘游反馈「是 PKG 安装包」）用另一份提示词分析，编排写 `"kind":"pkg"`：

```json
{"rev":3,"kind":"pkg","layers":[
  {"role":"main","name":"本体","files":[{"path":"Game.pkg","size":…,"md5":"…"}]},
  {"role":"patch","name":"v1.05 补丁","files":[…]},
  {"role":"dlc","name":"季票","files":[…]},
  {"role":"backport","name":"4.xx backport","firmware":{"max":4},"files":[…]},
  {"role":"patch","name":"Pro 增强补丁","console":"pro","files":[…]}],
 "copies":[],"packages":[…],"notes":[…]}
```

- 一层是几个 `.pkg`（每个单独装），或者一组压缩包（里面是 `.pkg`）；`backport` 层还可以是不压缩的散文件，不能是 `.pkg`。压缩包和 `.pkg` 不能混在一层。`console` 是 `standard` 或 `pro`，只给这种机型装；看不出来不写。`packages`（32 MB 以内的激活包）照 [0012](0012-install-plan.md)；`copies` 为空。
- 资源库摘要里带上 `kind`。

### 盘游：认 fPKG 变体

- `@pkg` 变体里 `.pkg` 也算要装的文件：没有编排时每个 `.pkg` 自成一组（`format` 为 `pkg`），压缩包照旧分组；有编排时按编排分层，几个 `.pkg` 的一层合成一组 `pkg`（每个分卷是一个包），散文件的 backport 层是一组 `files`。完成标记、有没有更新、补丁选择、评价指纹都和压缩包游戏一样按这些组算。
- 编排先按主机固件去掉 `firmware` 不合的层（0012），再按设置「存放位置 › 这台主机是 PS5 Pro」去掉 `console` 是另一种机型的层。主机机型查不准，所以让用户勾，默认普通版。
- 什么时候按 fPKG 装：变体是 `@pkg`；或者编排的 `kind` 是 `pkg`；或者这款游戏以前按 fPKG 装过；或者主机上解压时发现压缩包里是 PKG 安装包（格式标错了）——这时先清掉解到一半的文件、反馈给盘架重新分析，这次改按 fPKG 装。

### 安装顺序和每一步

有编排时本体先装，补丁、DLC 按编排的顺序，backport 最后放。没有编排时最大的一组是本体，名字像 DLC 的（dlc、addon、unlock、追加、解锁）算 DLC，其余算补丁；本体、补丁（按名字自然排序）、DLC 依次装。

- **网盘里的 `.pkg`**：读文件头核对，再挂到本机 HTTP 服务（只听 `127.0.0.1`，端口系统挑，地址 `http://127.0.0.1:<端口>/<随机串>.pkg`，支持 `HEAD` 和 `Range`），把地址交给安装接口，安装服务读到哪就从网盘下到哪：4 MB 以内的读直接向网盘要一次，大段共用一条下载会话（[0009](0009-download-session.md)）顺序往下拉。13.40 的安装服务按顺序每次要 18 MB，两条连接交替、前一段没发完就要下一段，后一段的请求先把前一段还没发走的数据拉进来留着（最多 64 MB）；离这条流太远的读（往回读、往前跳得远）单开会话。原来每个请求各开一个会话，会话各自往后预读、大半白下，2026-12-06 装 PPSA38500 时网盘下得动 80 MB/s，装进去只有 23 MB/s。不落地，不占存放位置的空间；主机内置盘要放得下装好的游戏。
- **装着 `.pkg` 的压缩包**：原样解压（不找游戏根目录、不拒绝 PKG）到存放位置下的 `.panplay-pkg/<文件夹>`，中断了下次接着解；解完把里面的 `.pkg` 大的先挂到本机服务交给安装接口（也走 HTTP，避开文件名里的 `[ ]` 和 `/data` 路径的问题）。补丁比本体先交上去、系统回「主机上没有这款游戏」的，等这一轮装完再交一次。装完删掉解出来的文件。解压期间存放位置要多放下整组 `.pkg`。
- **backport**：放进 `/data/homebrew/backports/<Title ID>`（ShadowMountPlus 1.7beta2 起、Kraken Mount 对装好的 PKG 游戏按这个目录做 backport 重定向；2026-12-01 起盘游自己也做，见 [0015](0015-installed-game-backport.md)）。游戏正开着、这个目录正重定向在游戏里时不放，提示先关掉游戏。压缩包解到 `.panplay-pkg` 后挪过去，散文件直接下载过去；所有文件共同的外包目录去掉，`fakelib`、`sce_module`、`sce_sys` 这种游戏目录里本来就有的名字不算外包。有一层要放就先清空这个目录、全部重放。
- **调用参数**：`sceAppInstUtilInstallByPackage` 的三个结构和安装进度的大小照 ShadowMountPlus 的 `sm_pkg_native.h`（MetaInfo 0x70、PlayGo 0x2708、进度 0x2c8，编译时核对）。MetaInfo 在 `icon_url` 后面还有 8 个保留字段，系统会读，不清零时整包会被当成补丁拒收，返回 `0x80b2116f`（2026-12-05 在 13.40 上装 PPSA27752 时遇到）。
- **等装好**：每秒查一次进度。`playable` 算装好；`error` 按错误码给原因（本机服务读网盘出错的算网络问题，等一会儿自动接着装）；交上去两分钟还是 `none` 的，游戏已经在主机上就当装过，否则失败；20 分钟进度和读包都不动算卡住，等一会儿自动重来这一步。安装接口没给内容 ID 时查不了进度，主机读完整个包、安静一分钟就当装好。暂停或取消时停掉本机服务。
- **进度**：总量是这次要装的各组大小之和。从网盘边下边装、解压时显示「正在安装」和字节进度（速度、剩余时间照常算）；交给主机后显示「在主机上安装 <包名>：读包 N% / 装进系统 N%」，主按钮按主机安装阶段画，文字是冒号后面那段。

### 记录、更新、删除

- 存放位置的 `<文件夹>/.panplay-done.json` 照旧是完成标记，多 `"kind":"pkg"` 和 `content_ids`，`entries` 为空；游戏本身在主机的安装目录里，存放位置只有这个文件。每装好一步写一次：装完本体就算装好（之后显示有更新，继续装会接着装补丁）。
- 再装时，标记里装过的组、而且主机上还装着这款游戏（`user/app/<ID>/app.pkg`）的不重装。游戏在主机上被删掉了：详情页显示要安装，装的话全部重装。
- 装好后不用注册到桌面，也不另弹通知：系统自己放上桌面、自己弹装好的通知，盘游再发就会弹两次（2026-12-06 改）。激活包照 0012 装。详情页的主机状态只看游戏还在不在主机上。
- 删除：确认游戏没在运行，在特权身份下调 `sceAppInstUtilAppUnInstall` 从主机卸载（连同补丁），删掉 `backports/<ID>`，再删存放位置里的文件夹。
- 存放位置里同名文件夹已经是别的格式装的、或者不是盘游装的，不按 fPKG 装，提示先删掉。
- 电脑上的盘游装不了 fPKG，提示到主机上的盘游里装（不能重试）。存放位置要是主机上的本机文件夹。

## 不做

- 不安装、直接运行 fPKG（Kraken Mount 那样）：要搬整套 ampr-emu-ng，见调研文档的路线二。
- 安装前看主机空间够不够：系统装不下时会回「主机存储空间不够」。
- 解析 PKG 里的包配置（类型、内容 ID、版本）：只看文件头；内容 ID 用安装接口回的。
- ~~backport 的挂载和重定向：交给 ShadowMountPlus / Kraken Mount，盘游只把文件放好。盘游自己的 fakelib（[0008](0008-fakelib.md)）只管它注册的文件夹版、镜像版游戏。~~ → 2026-12-01 起盘游自己做（NSFS 重定向加 fakelib），ShadowMountPlus、Kraken Mount 开着时交给它们，见 0015。

## 影响

- 盘游新增 `pc/src/pkg_server.cpp`（本机 HTTP 服务）、`pc/src/pkg_install.cpp`（安装流程），`InstallRequest` 加 `raw`，完成标记读写加 `installed_kind`、`installed_content_ids`、`write_package_marker`。自测：`安装包服务自测`、`fPKG 安装自测`。
- 交给系统安装时同一款游戏的 PKG 要先占内置盘空间；从压缩包里装的还要在存放位置多占一份解出来的 `.pkg`。
- ~~主机上没有运行 ShadowMountPlus 1.7beta2+ 或 Kraken Mount 时，放进 `backports/<ID>` 的文件不生效。~~ → 2026-12-01 起盘游自己挂（0015）。
- 实机待验证：`promote_progress` 的单位、`.pkg` 再交一次时安装接口的返回、Pro 机型补丁、LIH 补丁包和 PS4 包能不能经同一个接口装。
