# 从源码构建

日常使用下载 [Releases](https://github.com/cnwinds/pan-play/releases) 即可。

界面打包在程序里，单独一个文件拷到哪都能用。程序旁边（或上一两级目录、当前目录）有 `ui/` 时优先用它，改界面不用重新编译。

## Windows

装 [MSYS2](https://www.msys2.org/)，在 MINGW64 终端里：

```bash
pacman -S mingw-w64-x86_64-{gcc,cmake,ninja,zlib}
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build
./build/panplay.exe self-test
```

在 PowerShell 里编译时，先把 `C:\msys64\mingw64\bin` 加进 `PATH`。

## Linux

```bash
cmake -S . -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-linux
```

## PS5

需要 [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) 和 clang / lld 18 以上，产物是 `panplay.elf`：

```bash
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk
$PS5_PAYLOAD_SDK/bin/prospero-cmake -S . -B build-ps5 -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build-ps5
```

改了 `ps5/icon.svg` 后要重新生成 `icon0.png`（512×512），比如用 Chrome：`chrome --headless=new --window-size=512,512 --screenshot=ps5/icon0.png file:///<仓库路径>/ps5/icon.svg`。

Linux 和 PS5 在 CMake 配置时会下载 zlib、mbedTLS 和根证书包。

## 自测和调试

- `panplay self-test` 要用 `rar` 和 `7z` 现做测试压缩包：Windows 上默认用装在 `C:\Program Files` 的 WinRAR 和 7-Zip，其他平台从 `PATH` 找，也可以用 `PANPLAY_RAR`、`PANPLAY_7Z` 指定。
- `panplay help` 列出全部子命令。常用的：
  - `bench-sim`：用虚拟时间跑下载策略的各个场景；
  - `bench-download <网盘目录>`：只下不解压；
  - `bench-unpack <本机压缩包目录> <装到的目录>`：只解不下；
  - `dummy-ftp <端口> <根目录> [--zftpd]`：在本机模拟主机的 FTP。
- 环境变量：
  - `PANPLAY_DATA_DIR`：换一个数据目录，调试时不碰平时用的设置和登录状态；
  - `PANPLAY_LOG=error|warn|info|debug`：日志级别；
  - `PANPLAY_FTP_TRACE=1`：记下 FTP 的每条命令。
- 日志在数据目录的 `panplay.log`，超过 2 MB 换新文件，留一份旧的。怎么看见 [ADR 0001](adr/0001-streaming-drive-and-sink.md) 的「诊断日志」。

推送后 GitHub Actions 会编出三个平台的包，发版见[发布流程](agents/release.md)。
