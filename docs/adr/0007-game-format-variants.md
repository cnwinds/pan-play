# 0007 一款游戏可以有几种格式，镜像版在 PS5 上读写挂载

状态：已接受（2026-10-24）

## 背景

资源站同一款游戏常有几种格式。文件夹版玩不了时，换 exFAT 镜像版可能就能玩：比较可能的原因是内置盘区分文件名大小写，exFAT 不区分。

## 决定

### 网盘目录：一种格式一个 `@格式` 子目录

| 目录 | 内容 | 怎么装 |
|---|---|---|
| `@folder` | 文件夹版 | 解压成游戏目录 |
| `@pkg` | fPKG 安装包 | 交给主机安装，见 [0014](0014-fpkg-install.md) |
| `@zstd` | ZSTD 压缩 dump | 解压成游戏目录 |
| `@exfat` | exFAT 镜像 + backport | 解出镜像，在主机上挂载 |
| `@other` | 没标格式的 | 解压成游戏目录 |

- 每个 `@格式` 目录是一个变体，安装、评价、有没有更新都按它走。直接放在游戏目录里的压缩包也算一个变体（没分格式），排在最后。
- 详情页默认选主机上已装的，没装时按上表的顺序。文件夹版解压快、能按文件续装，所以排第一。
- **ZSTD** 是 ps5-dump-forge 定的打包格式：`ampr_zstd.index` 加 `ampr_zstd-NNN.pak`，游戏运行时由它 `fakelib` 里的 `libSceAmpr.sprx`（ampr-emu-ng）现读现解，盘游不解这一层。能不能玩取决于自带的这个库新不新，盘游不替换它。

### 主机上同一款游戏只装一种格式

各变体都装到同一个文件夹，完成标记里记 `variant`。已经装了一种时，装别的直接拒绝，提示先删除。没有 `variant` 或为空的（旧版装的、从没分格式的目录装的）算哪种都对得上。

### 镜像版

解压出来的 `.exfat` 就是游戏文件夹里的一个文件，backport 解到它旁边。镜像里大段是空的，整块全零的不写盘。续装按文件算，镜像中途断了要从头解。

游戏文件夹第一层只有一个 `.exfat`（或 `.ffpkg`）时算镜像版。注册和开机恢复时：

1. 用 `/dev/lvdctl` 把镜像读写挂成 `/dev/lvdN`，参数照 ShadowMountPlus：
   - exFAT：扇区 512，`secondary_unit` 0x10000，flags 0x14，`image_type` 0，`fstype=exfatfs`；
   - ffpkg：扇区 4096，`secondary_unit` 4096，flags 0x16，`image_type` 7，`fstype=ufs`。
2. 挂到 `/mnt/panplay/<游戏文件夹名>`，找到里面带 `sce_sys/param.json` 的游戏目录。
3. 把镜像以外的文件（backport、补丁）写进镜像里，写完记 `.panplay-overlay`，镜像和完成标记没变就不再写。
4. 之后和文件夹版一样注册（[0003](0003-register-games-on-console.md)）。`/user/app/<ID>/panplay.image` 记下游戏文件夹，开机时先挂镜像。

更新换了镜像文件时，先卸掉旧镜像再挂新的。删除时先注销、卸镜像，再删文件；游戏在运行时卸不掉，提示先关游戏。

ShadowMountPlus 或 Kraken Mount 在运行时不挂：两边同时读写挂同一个镜像会把它写坏。

### 评价带上格式

`format` 取 `folder`、`pkg`、`zstd`、`exfat`、`unknown`，和盘架一致。评价仍按内容认（[0004](0004-game-reviews.md)），格式只用来显示。

## 不做

- ffpfs（PFS 镜像）：要处理加密和签名，站上也没有。
- 只读挂载、把 backport 叠在镜像上面：叠一层区分大小写的目录，又会把大小写问题带回来。
- 同一款游戏同时装两种格式。
