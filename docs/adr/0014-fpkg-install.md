# 0014 fPKG 交给主机的安装接口装

状态：已接受（2026-12-01）

## 背景

资源站上标「fpkg」的是自制签名的 PS5 安装包（`.pkg`，文件头 `\x7FFIH`），不是 ShadowMountPlus 的 `.ffpkg` 镜像。破解环境（kstuff 加 fpkg-enable、ppr-patch）能装它：本机起一个 HTTP 服务把 `.pkg` 发给系统，调 `sceAppInstUtilInstallByPackage`。

## 决定

### 编排

fPKG 的编排带 `"kind":"pkg"`（其余见 [0012](0012-install-plan.md)），资源库摘要里也带 `kind`：

```json
{"rev":3,"kind":"pkg","layers":[
  {"role":"main","name":"本体","files":[{"path":"Game.pkg","size":…,"md5":"…"}]},
  {"role":"patch","name":"v1.05 补丁","files":[…]},
  {"role":"dlc","name":"季票","files":[…]},
  {"role":"backport","name":"4.xx backport","firmware":{"max":4},"files":[…]},
  {"role":"patch","name":"Pro 增强补丁","console":"pro","files":[…]}],
 "copies":[],"packages":[…],"notes":[…]}
```

- 一层是几个 `.pkg`，或者一组装着 `.pkg` 的压缩包，不能混。`backport` 层还可以是散文件。
- `console` 是 `standard` 或 `pro`，只给这种机型装。机型查不准，由用户在设置「存放位置 › 这台主机是 PS5 Pro」里勾。
- 没有编排时：最大的是本体，名字像 DLC 的（dlc、addon、unlock、追加、解锁）算 DLC，其余按名字顺序当补丁。

### 什么时候按 fPKG 装

变体是 `@pkg`；编排的 `kind` 是 `pkg`；以前按 fPKG 装过；或者解压时发现压缩包里是 PKG（格式标错了，清掉解到一半的文件，反馈盘架，改按 fPKG 装）。

### 每一步怎么装

顺序是本体、补丁、DLC、backport。

- **网盘里的 `.pkg`**：边下边交给主机，不占存放位置。本机服务只听 `127.0.0.1`，地址带随机串，支持 `Range`。安装服务两条连接交替、每次要 18 MB，所以大段共用一条下载会话，提前要的数据留着（最多 64 MB）；4 MB 以内的小读和离得远的读单独去取。每个请求各开会话时大半白下，装进去只有 23 MB/s，而网盘能给 80 MB/s。
- **压缩包里的 `.pkg`**：先解到存放位置的 `.panplay-pkg/<文件夹>`，再走同一个本机服务，装完删掉。解压期间要多占一份空间。
- **backport**：放进 `/data/homebrew/backports/<Title ID>`，有新的就先清空重放。游戏开着时不放。怎么生效见 [0015](0015-installed-game-backport.md)。
- **调用参数**：结构和大小照 ShadowMountPlus 的 `sm_pkg_native.h`。MetaInfo 在 `icon_url` 后面还有 8 个保留字段，不清零会被当成补丁拒收，回 `0x80b2116f`。
- **等装好**：每秒查进度，`playable` 算装好。两分钟还是 `none`，按游戏在不在主机上判断；20 分钟不动算卡住，等一会儿自动重来这一步。

### 记录、更新、删除

- 存放位置的 `<文件夹>/` 里只有完成标记，多记 `"kind":"pkg"` 和 `content_ids`。每装好一步写一次，本体装完就算装好。
- 本体交给主机之前，先在本机 `console-handoffs.json` 记下文件夹名，装好后写了完成标记再清掉。中途断了，主机上可能已经有这款游戏，存放位置里却还没有标记：有这条记录就认得是自己没装完的，接着装、也能卸载，不当成同编号的其他游戏拦下。
- 装过的组、而且主机上还装着的不重装。在主机上被删掉的，再装就全部重装。
- 删除时先确认游戏没在运行，再从主机卸载（连同补丁）、删 backport 和完成标记。
- 桌面图标和「装好了」的通知由系统负责，盘游不再注册、不再通知。
- 电脑上的盘游装不了，提示到主机上装。

## 不做

- **不安装、直接运行 fPKG**（Kraken Mount 那样）：要搬整套 ampr-emu-ng，追着它的格式改；只能跑明文 debug fPKG，作者自己也标着实验性。
- **把 fPKG 解成游戏文件夹**：装好后是主机原生的游戏，没有必要。
- 安装前算主机空间够不够：装不下时系统会回「主机存储空间不够」。

## 还没验证

Pro 机型补丁；PS4 包能不能经同一个接口装。
