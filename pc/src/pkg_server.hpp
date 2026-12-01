#pragma once

#include "panplay/download.hpp"
#include "panplay/drive.hpp"

#include <cstdint>
#include <memory>
#include <string>

// 把 PKG 交给主机的安装服务读的本机 HTTP 服务（ADR 0014）：网盘里没压缩的 PKG 边下载边交给它装，主机上不落盘；
// 存放位置不在 /data 下（安装服务读不到）的解压出来的 PKG 也从这里读。只听 127.0.0.1，地址里带随机令牌。

// 安装服务按 Range 一段段地要。一个读取器只给一条连接用，从 open 给的位置顺序读。
class PackageReader {
 public:
  virtual ~PackageReader() = default;
  // 返回读到的字节数，0 是出错（看 error）。
  virtual std::size_t read(std::uint8_t* out, std::size_t size, std::string* error) = 0;
};

class PackageSource {
 public:
  virtual ~PackageSource() = default;
  virtual std::int64_t size() const = 0;
  // 从 offset 起读到 end（不含）。可能几条连接同时在读。
  virtual std::unique_ptr<PackageReader> open(std::int64_t offset, std::int64_t end, std::string* error) = 0;
};

// 网盘里的一个文件。大段按顺序读的用下载会话（多连接，ADR 0009），读完一段留着，下一段接着读的直接用；
// 零碎的小段直接请求。
std::shared_ptr<PackageSource> drive_package_source(std::shared_ptr<panplay::DrivePlugin> drive, panplay::DriveEntry file,
                                                    const panplay::CancelToken* cancel, panplay::DownloadOptions download);
// 本机上的一个文件。
std::shared_ptr<PackageSource> local_package_source(const std::string& path, std::int64_t size);

struct PackageServing {
  // 一共发出去多少字节（重读的也算），读到的最远位置，最近一次有请求的时间（本进程单调时钟上的秒数）。
  std::int64_t sent = 0;
  std::int64_t furthest = 0;
  double active_at = 0;
  int connections = 0;
  // 读网盘出错时的原因，没出错为空。
  std::string error;
};

// 开始提供，返回给安装服务的地址。出错时返回空、error 写原因。
std::string serve_package(std::shared_ptr<PackageSource> source, const std::string& name, std::string* error);
// 不再提供：还连着的请求发完手上这一块就断开。
void stop_serving(const std::string& url);
PackageServing package_serving(const std::string& url);

int run_package_server_self_test();
