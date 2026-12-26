# 0012 盘架用大模型编排安装方式，盘游照编排装，有问题经网盘反馈

状态：已接受（2026-11-12）

## 背景

资源站的分享五花八门：分卷散在几个目录、补丁有的是单独文件、有的附说明要求把某个文件拷进 `fakelib`。固定规则写不全，大模型读得懂。分析放在盘架上做，不赶时间；盘游自己不调大模型。

## 决定

### 盘架：分析一条链接

- 输入分享的全部文件（路径、大小、`md5`）、说明文件内容、帖子标题和备注，重新分析时加上盘游的反馈。
- 文件按序号列给模型，模型只回序号。盘架核对序号、类型和目标路径（不能有 `..`、不能以 `/` 开头），不对就让它重来一次，还不对就不带编排。
- 一条链接一份编排，每次重新分析 `rev` 加一。分享内容变了就重新分析。

### 编排的格式

资源库里只放摘要：

```json
"plan":{"rev":2,"size":128849018880,"layers":["主游戏","降级补丁 4.xx"],"copies":1,"packages":1,"notes":["…"]}
```

完整的在 `/盘游/编排/<编号>/<surl>.json`，盘游装的时候才取，按 `rev` 缓存在 `shelf-plans/`：

```json
{"rev":2,"model":"deepseek-chat","at":1794470400,"size":128849018880,
 "layers":[{"role":"main","name":"主游戏","files":[{"path":"PPSA03016-app.part01.rar","size":4294967296,"md5":"…"}]},
           {"role":"patch","name":"v1.05 补丁","files":[…]},
           {"role":"patch","name":"FW 4xx backport","firmware":{"min":4,"max":4},"files":[…]}],
 "copies":[{"from":{"path":"apr0.4.2.1/libSceAmpr.sprx","size":423350,"md5":"…"},"to":"fakelib/libSceAmpr.sprx"}],
 "packages":[{"path":"DLC/Unlock.pkg","size":1320845,"md5":"…"}],
 "notes":["主机的 /data/shadowmount/emus/ 也要放一份 libSceAmpr.sprx"]}
```

- `layers` 按叠放顺序，第一层是主游戏。`firmware` 是只适用于某些主机固件的层，写主版本号范围，缺一头就是不限。
- `copies` 是要放进游戏目录的单独文件，只能写相对游戏目录的路径。
- `packages` 是 32 MB 以内、要在主机上安装才生效的激活包。
- `notes` 是用户要亲手做的步骤。盘游不显示它：实际出现的多半是盘游已经自动做了的事。
- fPKG 的编排带 `"kind":"pkg"`，见 [0014](0014-fpkg-install.md)。

### 盘游：照编排装

- 按 `md5` 和大小在网盘的格式目录里（往下三层）找每个文件，放在哪个子目录不要紧。
- 找齐了：只装编排里的压缩包组，按顺序叠，再把 `copies` 写进游戏目录，同名的覆盖。压缩包没变、只多了 `copies` 时显示有更新，再装只补那几个文件。
- 找不齐：自动反馈，这次照旧按规则装。
- 主机上的盘游按固件去掉不适用的层。固件比几个 backport 都新时一个都不装：原版就能跑，叠上降级过的 `eboot.bin` 反而可能起不来。电脑上的盘游不知道固件，不去掉。

### 激活包

主机上的盘游装好、注册游戏后自动装 `packages`，也会在游戏目录里往下三层找 32 MB 以内的 `.pkg`：

- 核对是 PS5 的 PKG、类型是 `PS5AC`、内容 ID 里有这款游戏的编号；对不上的不碰。
- 下载或复制到数据目录 `packages/`，换成 ShellCore 的身份调 `sceAppInstUtilInstallByPackage`，路径要写成 `/user/data/…`，否则回 `0x80b2150f`。等到 `playable` 算装好，系统回「已经装过」也算。
- 结果记在 `console-packages.json`，没装上的显示在详情页，点更新会补装。删除游戏时不单独卸这个包，只把记录去掉。

### 反馈：`/盘游/反馈/<设备 ID>.json`

```json
{"version":1,"device":{"id":"…","name":"PS5"},"updated_at":1794470400,
 "items":[{"id":"9f2c…","title_id":"PPSA03016","format":"unknown","surl":"1AbCd","plan_rev":2,
           "kind":"mismatch","detail":"找不到 apr0.4.2.1/libSceAmpr.sprx","at":1794470000}]}
```

| `kind` | 什么时候 |
|---|---|
| `mismatch` | 网盘里的文件和编排对不上（自动） |
| `install_failed` | 照编排装失败（自动） |
| `bad_review` | 标了「有问题」（自动） |
| `manual` | 点了「让盘架重新分析」 |

盘架读到后重新分析。资源库里的 `rev` 变高，或者过了 30 天，盘游就去掉这条，不需要回执。

## 不做

- 往游戏目录以外的地方放文件、换挂载工具。
- 估解压后多大。
