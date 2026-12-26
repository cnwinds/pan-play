# 0002 PS5 上只发一个 elf，自己装桌面图标

状态：已接受（2026-10-17）

## 决定

- 只发一个 `panplay.elf`，用 payload 加载器发送，不依赖 websrv 的 Homebrew Launcher。
- 桌面图标是一个只打开网页的假应用：`/user/app/PANP00001/sce_sys/` 下写 `param.json`（`deeplinkUri` 为 `http://127.0.0.1:8734`）和打包在 elf 里的 `icon0.png`，再注册。点它不会启动盘游，只打开页面。
- 每次启动先检查图标，已注册且内容没变就跳过。「已注册」以盘游自己写的 `panplay.registered` 为准：固件 13 上注册成功也不生成 `/user/appmeta/PANP00001`。已有盘游在运行时也做这一步，重新发送一次 elf 就能把图标装回来。
- 主机上按 `127.0.0.1` 打开，开了访问口令也不用输。

### 加载安装库的顺序不能变

1. 用进程原来的身份加载 `libSceSystemService`、`libSceUserService` 并初始化用户服务，再加载 `libSceAppInstUtil` 并初始化。
2. 然后才把身份临时换成 `0x4800000000000006`，写文件、注册，再换回来。
3. 固件 12 以下用 `sceAppInstUtilAppInstallTitleDir`（按 NID `Wudg3Xe3heE` 找）只注册这一个目录；12 起用 `sceAppInstUtilAppInstallAll`。返回 `0x80990002`（已存在）也算成功。

踩过的坑：

- 这些库不能在链接时依赖：有一个加载失败，载荷在进 `main` 之前就退出，日志一行都没有。所以装图标时才 `dlopen`。
- 顶着特权身份 `dlopen` 会卡住不返回，还占着模块加载锁，服务每个请求开新线程也要这把锁，浏览器就一直转圈。
- 装图标前写 `dashboard-icon.pending`，做完删掉。下次启动它还在，说明上次卡住了，跳过一次并通知，盘游照常启动。
