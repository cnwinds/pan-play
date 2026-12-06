#include "pkg_server.hpp"

#include "panplay/socket_util.hpp"
#include "panplay/trace.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <vector>

namespace {

constexpr std::size_t kChunk = 1u << 20;
// 这么小以内的一段直接向网盘要一次；安装服务开头会东一块西一块地读包头、包尾。
constexpr std::int64_t kSmallRead = 4ll << 20;
// 从共用下载流已经拉到的位置往前这么远以内的请求接着用它，再远就单开会话。
constexpr std::int64_t kJoinAhead = 64ll << 20;
// 共用下载流替还没发走的请求留的数据最多这么多，再多就等慢的请求先发走一些。
constexpr std::int64_t kKeepMax = 64ll << 20;
// 前一段发完、下一段还没来时，流最前面这么多先留着（拉一块可能比前一段多出一点）。
constexpr std::int64_t kKeepTail = 2ll << 20;
// 单开的会话读完留一个，下一段很可能接着读。
constexpr std::size_t kIdleSessions = 1;

double now_seconds() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string lower(std::string text) {
  for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return text;
}

std::string trim(const std::string& text) {
  std::size_t begin = 0;
  std::size_t end = text.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
  return text.substr(begin, end - begin);
}

class DirectReader : public PackageReader {
 public:
  DirectReader(std::shared_ptr<panplay::DrivePlugin> drive, std::string file_id, std::int64_t offset, std::int64_t end)
      : drive_(std::move(drive)), file_id_(std::move(file_id)), offset_(offset), end_(end) {}

  std::size_t read(std::uint8_t* out, std::size_t size, std::string* error) override {
    if (!loaded_) {
      loaded_ = true;
      panplay::ReadResult result = drive_->read_at(file_id_, offset_, static_cast<std::size_t>(end_ - offset_));
      if (!result.error.empty()) {
        *error = result.error;
        return 0;
      }
      if (static_cast<std::int64_t>(result.bytes.size()) != end_ - offset_) {
        *error = "网盘返回的数据不完整";
        return 0;
      }
      bytes_ = std::move(result.bytes);
    }
    const std::size_t n = std::min(size, bytes_.size() - at_);
    if (n == 0) {
      *error = "读过头了";
      return 0;
    }
    std::memcpy(out, bytes_.data() + at_, n);
    at_ += n;
    return n;
  }

 private:
  std::shared_ptr<panplay::DrivePlugin> drive_;
  std::string file_id_;
  std::int64_t offset_;
  std::int64_t end_;
  bool loaded_ = false;
  std::vector<std::uint8_t> bytes_;
  std::size_t at_ = 0;
};

class DriveSource;

class SessionReader : public PackageReader {
 public:
  SessionReader(std::shared_ptr<DriveSource> owner, std::unique_ptr<panplay::DownloadSession> session, std::int64_t end)
      : owner_(std::move(owner)), session_(std::move(session)), end_(end) {}
  ~SessionReader() override;

  std::size_t read(std::uint8_t* out, std::size_t size, std::string* error) override {
    const std::int64_t left = end_ - session_->position();
    if (left <= 0) {
      *error = "读过头了";
      return 0;
    }
    const std::size_t want = static_cast<std::size_t>(std::min<std::int64_t>(left, static_cast<std::int64_t>(size)));
    std::size_t got = 0;
    while (got < want) {
      const std::size_t n = session_->read(out + got, want - got, error);
      if (n == 0) {
        if (error->empty()) *error = "网盘里的文件提前结束了";
        healthy_ = false;
        return 0;
      }
      got += n;
    }
    return got;
  }

 private:
  std::shared_ptr<DriveSource> owner_;
  std::unique_ptr<panplay::DownloadSession> session_;
  std::int64_t end_;
  bool healthy_ = true;
};

using StreamSlot = std::multiset<std::int64_t>::iterator;

class StreamReader : public PackageReader {
 public:
  StreamReader(std::shared_ptr<DriveSource> owner, StreamSlot slot, std::int64_t at, std::int64_t end)
      : owner_(std::move(owner)), slot_(slot), at_(at), end_(end) {}
  ~StreamReader() override;

  std::size_t read(std::uint8_t* out, std::size_t size, std::string* error) override;

 private:
  std::shared_ptr<DriveSource> owner_;
  StreamSlot slot_;
  std::int64_t at_;
  std::int64_t end_;
};

// 13.40 的安装服务按顺序一段段要整个包（每段 18 MB），两条连接交替，前一段没发完就要下一段。
// 所以整个包共用一条下载流顺序往下拉：后一段的请求先把前一段还没发走的数据拉进来留着，下载的都用得上。
// 每个请求各开一个会话时，会话各自往后预读，大半白下（2026-12-06 装 PPSA38500 只用上两成）。
class DriveSource : public PackageSource, public std::enable_shared_from_this<DriveSource> {
 public:
  DriveSource(std::shared_ptr<panplay::DrivePlugin> drive, panplay::DriveEntry file, const panplay::CancelToken* cancel,
              panplay::DownloadOptions download)
      : drive_(std::move(drive)), file_(std::move(file)), cancel_(cancel), download_(std::move(download)) {}

  std::int64_t size() const override { return file_.size; }

  std::unique_ptr<PackageReader> open(std::int64_t offset, std::int64_t end, std::string* error) override {
    if (end - offset <= kSmallRead) return std::make_unique<DirectReader>(drive_, file_.file_id, offset, end);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (join_stream_locked(offset, error)) {
        return std::make_unique<StreamReader>(shared_from_this(), readers_.insert(offset), offset, end);
      }
      if (!error->empty()) return nullptr;
    }
    PANPLAY_DEBUG("安装包服务：" + file_.name + " 从 " + std::to_string(offset) + " 读，离共用下载流太远，单开会话");
    std::unique_ptr<panplay::DownloadSession> session;
    {
      std::lock_guard<std::mutex> lock(mu_);
      for (auto it = idle_.begin(); it != idle_.end(); ++it) {
        if ((*it)->position() == offset) {
          session = std::move(*it);
          idle_.erase(it);
          break;
        }
      }
    }
    if (!session) {
      session = std::make_unique<panplay::DownloadSession>(
          *drive_, std::vector<panplay::DownloadExtent>{{file_.file_id, 0, file_.size, file_.size}}, cancel_, download_);
      if (offset > 0) {
        if (auto seek_error = session->seek(offset); !seek_error.empty()) {
          *error = seek_error;
          return nullptr;
        }
      }
    }
    return std::make_unique<SessionReader>(shared_from_this(), std::move(session), end);
  }

  void give_back(std::unique_ptr<panplay::DownloadSession> session) {
    if (session->position() >= file_.size) return;
    std::lock_guard<std::mutex> lock(mu_);
    idle_.push_back(std::move(session));
    while (idle_.size() > kIdleSessions) idle_.erase(idle_.begin());
  }

  // 从共用下载流读 [*at, end) 接下来的一块。还没拉到时由一个请求去流里往下拉，拉到的先留着给别的请求。
  std::size_t stream_read(StreamSlot* slot, std::int64_t* at, std::int64_t end, std::uint8_t* out, std::size_t size,
                          std::string* error) {
    std::unique_lock<std::mutex> lock(mu_);
    for (;;) {
      if (*at < kept_from_) {
        *error = "安装包缓冲里少了要读的数据";
        return 0;
      }
      if (*at < pulled_) {
        const std::int64_t want = std::min({static_cast<std::int64_t>(size), end - *at, pulled_ - *at});
        copy_kept_locked(*at, out, want);
        *at += want;
        readers_.erase(*slot);
        *slot = readers_.insert(*at);
        trim_locked();
        cv_.notify_all();
        return static_cast<std::size_t>(want);
      }
      if (!failed_.empty()) {
        *error = failed_;
        return 0;
      }
      if (cancel_ != nullptr && cancel_->cancelled()) {
        *error = "interrupted";
        return 0;
      }
      if (pulling_ || pulled_ - *readers_.begin() >= kKeepMax) {
        cv_.wait_for(lock, std::chrono::milliseconds(100));
        continue;
      }
      pulling_ = true;
      if (pull_buffer_.empty()) pull_buffer_.resize(kChunk);
      lock.unlock();
      std::string pull_error;
      const std::size_t n = stream_->read(pull_buffer_.data(), pull_buffer_.size(), &pull_error);
      lock.lock();
      pulling_ = false;
      if (n == 0) {
        failed_ = pull_error.empty() ? "网盘里的文件提前结束了" : pull_error;
      } else {
        // 等数据时每次只拉到几十 KB，接在上一块后面，免得块太多、内存比数据大得多。
        if (kept_.empty() || kept_.back().size() + n > kChunk) {
          kept_.emplace_back();
          kept_.back().reserve(kChunk);
        }
        kept_.back().insert(kept_.back().end(), pull_buffer_.begin(), pull_buffer_.begin() + static_cast<std::ptrdiff_t>(n));
        pulled_ += static_cast<std::int64_t>(n);
        trim_locked();
      }
      cv_.notify_all();
    }
  }

  void leave_stream(StreamSlot slot) {
    std::lock_guard<std::mutex> lock(mu_);
    readers_.erase(slot);
    trim_locked();
    cv_.notify_all();
  }

 private:
  // 请求离流拉到的位置不远就接着用；流上没有请求时挪到 offset，流出过错就换一条。
  bool join_stream_locked(std::int64_t offset, std::string* error) {
    if (stream_ && failed_.empty() && offset >= kept_from_ && offset <= pulled_ + kJoinAhead) return true;
    if (!readers_.empty()) return false;
    if (!stream_ || !failed_.empty() || !stream_->seek(offset).empty()) {
      stream_.reset();
      auto stream = std::make_unique<panplay::DownloadSession>(
          *drive_, std::vector<panplay::DownloadExtent>{{file_.file_id, 0, file_.size, file_.size}}, cancel_, download_);
      if (auto seek_error = stream->seek(offset); !seek_error.empty()) {
        *error = seek_error;
        return false;
      }
      stream_ = std::move(stream);
    }
    failed_.clear();
    kept_.clear();
    kept_from_ = pulled_ = offset;
    return true;
  }

  void copy_kept_locked(std::int64_t at, std::uint8_t* out, std::int64_t want) {
    std::int64_t chunk_from = kept_from_;
    std::int64_t copied = 0;
    for (const auto& chunk : kept_) {
      const std::int64_t chunk_end = chunk_from + static_cast<std::int64_t>(chunk.size());
      if (at + copied < chunk_end) {
        const std::int64_t n = std::min(chunk_end - (at + copied), want - copied);
        std::memcpy(out + copied, chunk.data() + (at + copied - chunk_from), static_cast<std::size_t>(n));
        copied += n;
        if (copied == want) return;
      }
      chunk_from = chunk_end;
    }
  }

  // 所有请求都读过的数据扔掉，流最前面留一点。
  void trim_locked() {
    std::int64_t keep_from = pulled_ - kKeepTail;
    if (!readers_.empty()) keep_from = std::min(keep_from, *readers_.begin());
    while (!kept_.empty() && kept_from_ + static_cast<std::int64_t>(kept_.front().size()) <= keep_from) {
      kept_from_ += static_cast<std::int64_t>(kept_.front().size());
      kept_.pop_front();
    }
  }

  std::shared_ptr<panplay::DrivePlugin> drive_;
  panplay::DriveEntry file_;
  const panplay::CancelToken* cancel_;
  panplay::DownloadOptions download_;
  std::mutex mu_;
  std::vector<std::unique_ptr<panplay::DownloadSession>> idle_;
  // 共用下载流：kept_ 是 [kept_from_, pulled_) 的数据，readers_ 是正从流里读的请求读到的位置。
  // 同一时间只有 pulling_ 的那个请求在锁外调 stream_->read、用 pull_buffer_；流上有请求时 stream_ 不换不挪。
  std::condition_variable cv_;
  std::unique_ptr<panplay::DownloadSession> stream_;
  std::vector<std::uint8_t> pull_buffer_;
  std::deque<std::vector<std::uint8_t>> kept_;
  std::int64_t kept_from_ = 0;
  std::int64_t pulled_ = 0;
  std::multiset<std::int64_t> readers_;
  bool pulling_ = false;
  std::string failed_;
};

SessionReader::~SessionReader() {
  if (healthy_ && session_) owner_->give_back(std::move(session_));
}

StreamReader::~StreamReader() { owner_->leave_stream(slot_); }

std::size_t StreamReader::read(std::uint8_t* out, std::size_t size, std::string* error) {
  if (at_ >= end_) {
    *error = "读过头了";
    return 0;
  }
  return owner_->stream_read(&slot_, &at_, end_, out, size, error);
}

class FileReader : public PackageReader {
 public:
  FileReader(const std::string& path, std::int64_t offset) : in_(std::filesystem::u8path(path), std::ios::binary) {
    if (in_) in_.seekg(static_cast<std::streamoff>(offset));
  }

  std::size_t read(std::uint8_t* out, std::size_t size, std::string* error) override {
    in_.read(reinterpret_cast<char*>(out), static_cast<std::streamsize>(size));
    const auto n = static_cast<std::size_t>(in_.gcount());
    if (n == 0) *error = "读不了本机上的安装包";
    return n;
  }

 private:
  std::ifstream in_;
};

class LocalSource : public PackageSource {
 public:
  LocalSource(std::string path, std::int64_t size) : path_(std::move(path)), size_(size) {}
  std::int64_t size() const override { return size_; }
  std::unique_ptr<PackageReader> open(std::int64_t offset, std::int64_t, std::string*) override {
    return std::make_unique<FileReader>(path_, offset);
  }

 private:
  std::string path_;
  std::int64_t size_;
};

struct Served {
  std::shared_ptr<PackageSource> source;
  std::string name;
  std::atomic<bool> stopped{false};
  std::mutex mu;
  PackageServing stats;
};

std::mutex served_mu;
std::map<std::string, std::shared_ptr<Served>> served;
SOCKET listener = INVALID_SOCKET;
std::uint16_t listen_port = 0;

std::shared_ptr<Served> find_served(const std::string& token) {
  std::lock_guard<std::mutex> lock(served_mu);
  const auto it = served.find(token);
  return it == served.end() ? nullptr : it->second;
}

std::string token_of(const std::string& target) {
  std::string path = target.substr(0, target.find('?'));
  const auto slash = path.rfind('/');
  if (slash != std::string::npos) path = path.substr(slash + 1);
  if (path.size() > 4 && lower(path.substr(path.size() - 4)) == ".pkg") path.resize(path.size() - 4);
  return path;
}

// "bytes=a-b"、"bytes=a-"、"bytes=-n"，只认第一段。认不出时返回 false。
bool parse_range(const std::string& header, std::int64_t total, std::int64_t* start, std::int64_t* end) {
  const std::string value = lower(trim(header));
  if (value.rfind("bytes=", 0) != 0) return false;
  std::string spec = value.substr(6);
  spec = trim(spec.substr(0, spec.find(',')));
  const auto dash = spec.find('-');
  if (dash == std::string::npos) return false;
  const std::string first = trim(spec.substr(0, dash));
  const std::string second = trim(spec.substr(dash + 1));
  try {
    if (first.empty()) {
      if (second.empty()) return false;
      const std::int64_t suffix = std::stoll(second);
      if (suffix <= 0) return false;
      *start = std::max<std::int64_t>(0, total - suffix);
      *end = total - 1;
      return total > 0;
    }
    *start = std::stoll(first);
    *end = second.empty() ? total - 1 : std::min<std::int64_t>(std::stoll(second), total - 1);
  } catch (const std::exception&) {
    return false;
  }
  return *start >= 0 && *start <= *end && *start < total;
}

bool send_text(SOCKET client, const std::string& text) { return panplay::send_all(client, text.data(), text.size()); }

void reply_status(SOCKET client, int code, const char* reason, const std::string& extra, bool keep) {
  send_text(client, "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\nContent-Length: 0\r\n" + extra +
                        "Connection: " + (keep ? "keep-alive" : "close") + "\r\n\r\n");
}

// 一条连接上按顺序处理请求，直到对方断开、说不保持连接或出错。
void handle_client(SOCKET client) {
  panplay::set_socket_timeout(client, 120000);
  std::vector<std::uint8_t> buffer;
  std::string pending;
  for (;;) {
    std::size_t head_end = 0;
    while ((head_end = pending.find("\r\n\r\n")) == std::string::npos) {
      if (pending.size() > 16384 || !panplay::recv_some(client, &pending)) {
        closesocket(client);
        return;
      }
    }
    const std::string head = pending.substr(0, head_end);
    pending.erase(0, head_end + 4);
    std::string method;
    std::string target;
    std::string version;
    std::map<std::string, std::string> headers;
    std::size_t line_start = 0;
    for (bool first = true; line_start <= head.size(); first = false) {
      std::size_t line_end = head.find("\r\n", line_start);
      if (line_end == std::string::npos) line_end = head.size();
      const std::string line = head.substr(line_start, line_end - line_start);
      line_start = line_end + 2;
      if (first) {
        const auto a = line.find(' ');
        const auto b = a == std::string::npos ? std::string::npos : line.find(' ', a + 1);
        if (b == std::string::npos) {
          closesocket(client);
          return;
        }
        method = line.substr(0, a);
        target = line.substr(a + 1, b - a - 1);
        version = line.substr(b + 1);
        continue;
      }
      const auto colon = line.find(':');
      if (colon != std::string::npos) headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
    const std::string connection = lower(headers["connection"]);
    const bool keep = version == "HTTP/1.0" ? connection == "keep-alive" : connection != "close";
    PANPLAY_DEBUG("安装包服务：" + method + " " + target + (headers.count("range") ? " " + headers["range"] : ""));
    if (method != "GET" && method != "HEAD") {
      reply_status(client, 405, "Method Not Allowed", "Allow: GET, HEAD\r\n", false);
      closesocket(client);
      return;
    }
    const auto entry = find_served(token_of(target));
    if (!entry || entry->stopped) {
      reply_status(client, 404, "Not Found", "", keep);
      if (!keep) break;
      continue;
    }
    const std::int64_t total = entry->source->size();
    std::int64_t start = 0;
    std::int64_t end = total - 1;
    const bool ranged = headers.count("range") != 0;
    if (ranged && !parse_range(headers["range"], total, &start, &end)) {
      reply_status(client, 416, "Range Not Satisfiable", "Content-Range: bytes */" + std::to_string(total) + "\r\n", keep);
      if (!keep) break;
      continue;
    }
    const std::int64_t length = total > 0 ? end - start + 1 : 0;
    std::string response = std::string("HTTP/1.1 ") + (ranged ? "206 Partial Content" : "200 OK") +
                           "\r\nContent-Type: application/octet-stream\r\nAccept-Ranges: bytes\r\nContent-Length: " +
                           std::to_string(length) + "\r\n";
    if (ranged) {
      response += "Content-Range: bytes " + std::to_string(start) + "-" + std::to_string(end) + "/" + std::to_string(total) + "\r\n";
    }
    response += std::string("Connection: ") + (keep ? "keep-alive" : "close") + "\r\n\r\n";
    if (!send_text(client, response)) break;
    if (method == "HEAD" || length == 0) {
      if (!keep) break;
      continue;
    }
    {
      std::lock_guard<std::mutex> lock(entry->mu);
      ++entry->stats.connections;
      entry->stats.active_at = now_seconds();
    }
    std::string error;
    auto reader = entry->source->open(start, end + 1, &error);
    bool ok = reader != nullptr;
    std::int64_t at = start;
    if (buffer.empty()) buffer.resize(kChunk);
    while (ok && at <= end) {
      if (entry->stopped) {
        ok = false;
        break;
      }
      const auto want = static_cast<std::size_t>(std::min<std::int64_t>(end - at + 1, static_cast<std::int64_t>(kChunk)));
      const std::size_t got = reader->read(buffer.data(), want, &error);
      if (got == 0 || !panplay::send_all(client, reinterpret_cast<const char*>(buffer.data()), got)) {
        ok = false;
        break;
      }
      at += static_cast<std::int64_t>(got);
      std::lock_guard<std::mutex> lock(entry->mu);
      entry->stats.sent += static_cast<std::int64_t>(got);
      entry->stats.furthest = std::max(entry->stats.furthest, at);
      entry->stats.active_at = now_seconds();
    }
    reader.reset();
    {
      std::lock_guard<std::mutex> lock(entry->mu);
      --entry->stats.connections;
      if (!error.empty() && error != "interrupted") entry->stats.error = error;
    }
    if (!error.empty() && error != "interrupted") panplay::log_warn("安装包服务读 " + entry->name + " 出错：" + error);
    if (!ok || !keep) break;
  }
  closesocket(client);
}

void accept_loop(SOCKET socket) {
  for (;;) {
    SOCKET client = accept(socket, nullptr, nullptr);
    if (client == INVALID_SOCKET) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      continue;
    }
    std::thread(handle_client, client).detach();
  }
}

// 第一次用时才监听，之后一直开着。端口让系统挑。
std::string ensure_listener() {
  if (listener != INVALID_SOCKET) return "";
  std::string error;
  if (!panplay::net_startup(&error)) return error;
  SOCKET socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket == INVALID_SOCKET) return "建不了给主机安装服务用的本机服务";
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 || listen(socket, 16) != 0) {
    closesocket(socket);
    return "给主机安装服务用的本机服务监听失败";
  }
  sockaddr_in bound{};
  panplay::socklen length = sizeof(bound);
  if (getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &length) != 0) {
    closesocket(socket);
    return "查不到本机服务的端口";
  }
  listen_port = ntohs(bound.sin_port);
  listener = socket;
  std::thread(accept_loop, socket).detach();
  panplay::log_info("给主机安装服务用的本机服务：127.0.0.1:" + std::to_string(listen_port));
  return "";
}

std::string random_token() {
  static std::mutex mu;
  static std::mt19937_64 engine{std::random_device{}() ^
                                static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count())};
  std::lock_guard<std::mutex> lock(mu);
  char text[40];
  std::snprintf(text, sizeof(text), "%016llx%016llx", static_cast<unsigned long long>(engine()),
                static_cast<unsigned long long>(engine()));
  return text;
}

}  // namespace

std::shared_ptr<PackageSource> drive_package_source(std::shared_ptr<panplay::DrivePlugin> drive, panplay::DriveEntry file,
                                                    const panplay::CancelToken* cancel, panplay::DownloadOptions download) {
  return std::make_shared<DriveSource>(std::move(drive), std::move(file), cancel, std::move(download));
}

std::shared_ptr<PackageSource> local_package_source(const std::string& path, std::int64_t size) {
  return std::make_shared<LocalSource>(path, size);
}

std::string serve_package(std::shared_ptr<PackageSource> source, const std::string& name, std::string* error) {
  std::lock_guard<std::mutex> lock(served_mu);
  if (auto listen_error = ensure_listener(); !listen_error.empty()) {
    *error = listen_error;
    return "";
  }
  const std::string token = random_token();
  auto entry = std::make_shared<Served>();
  entry->source = std::move(source);
  entry->name = name;
  entry->stats.active_at = now_seconds();
  served[token] = std::move(entry);
  return "http://127.0.0.1:" + std::to_string(listen_port) + "/" + token + ".pkg";
}

void stop_serving(const std::string& url) {
  std::lock_guard<std::mutex> lock(served_mu);
  const auto it = served.find(token_of(url));
  if (it == served.end()) return;
  it->second->stopped = true;
  served.erase(it);
}

PackageServing package_serving(const std::string& url) {
  const auto entry = find_served(token_of(url));
  if (!entry) return {};
  std::lock_guard<std::mutex> lock(entry->mu);
  return entry->stats;
}

namespace {

class MemorySource : public PackageSource {
 public:
  explicit MemorySource(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}
  std::int64_t size() const override { return static_cast<std::int64_t>(bytes_.size()); }
  std::unique_ptr<PackageReader> open(std::int64_t offset, std::int64_t end, std::string*) override {
    class Reader : public PackageReader {
     public:
      Reader(const std::vector<std::uint8_t>& bytes, std::int64_t at, std::int64_t end) : bytes_(bytes), at_(at), end_(end) {}
      std::size_t read(std::uint8_t* out, std::size_t size, std::string* error) override {
        const auto n = static_cast<std::size_t>(std::min<std::int64_t>(end_ - at_, static_cast<std::int64_t>(size)));
        if (n == 0) *error = "读过头了";
        std::memcpy(out, bytes_.data() + at_, n);
        at_ += static_cast<std::int64_t>(n);
        return n;
      }

     private:
      const std::vector<std::uint8_t>& bytes_;
      std::int64_t at_;
      std::int64_t end_;
    };
    return std::make_unique<Reader>(bytes_, offset, end);
  }

 private:
  std::vector<std::uint8_t> bytes_;
};

// recv_some 收到 1 MB 就停，正文比它大。
bool recv_more(SOCKET socket, std::string* pending) {
  char buffer[65536];
  const int n = static_cast<int>(::recv(socket, buffer, sizeof(buffer), 0));
  if (n <= 0) return false;
  pending->append(buffer, static_cast<std::size_t>(n));
  return true;
}

// 发一个请求，读回状态码、头和正文（按 Content-Length）。
bool fetch(SOCKET socket, const std::string& request, int* code, std::string* head, std::string* body, std::string* pending) {
  if (!send_text(socket, request)) return false;
  std::size_t end = 0;
  while ((end = pending->find("\r\n\r\n")) == std::string::npos) {
    if (!recv_more(socket, pending)) return false;
  }
  *head = pending->substr(0, end);
  pending->erase(0, end + 4);
  *code = std::atoi(head->substr(9, 3).c_str());
  const auto at = lower(*head).find("content-length:");
  const std::size_t length = at == std::string::npos ? 0 : std::stoul(head->substr(at + 15));
  const bool head_only = request.rfind("HEAD", 0) == 0;
  while (!head_only && pending->size() < length) {
    if (!recv_more(socket, pending)) return false;
  }
  *body = head_only ? "" : pending->substr(0, length);
  pending->erase(0, head_only ? 0 : length);
  return true;
}

// 内容按偏移现算的假网盘，记下一共给出去多少字节。每次最多给 64 KB、停 1 毫秒，读的一方常要等数据。
class CountingDrive final : public panplay::DrivePlugin {
 public:
  explicit CountingDrive(std::int64_t size) : size_(size) {}
  static std::uint8_t byte_at(std::int64_t at) { return static_cast<std::uint8_t>((at * 131 + (at >> 9)) & 0xFF); }

  std::atomic<std::int64_t> served{0};

  std::string id() const override { return "memory"; }
  std::string display_name() const override { return "内存"; }
  panplay::LoginChallenge start_login() override { return {}; }
  panplay::LoginPoll poll_login(const panplay::LoginChallenge&) override { return {}; }
  bool session_valid() override { return true; }
  void logout() override {}
  std::vector<panplay::DriveEntry> list(const std::string&, std::string*) override { return {}; }
  panplay::ReadResult read_at(const std::string&, std::int64_t offset, std::size_t length) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    panplay::ReadResult result;
    const std::int64_t most = std::min<std::int64_t>(static_cast<std::int64_t>(length), 64 << 10);
    const std::int64_t n = std::max<std::int64_t>(0, std::min<std::int64_t>(most, size_ - offset));
    result.bytes.resize(static_cast<std::size_t>(n));
    for (std::int64_t i = 0; i < n; ++i) result.bytes[static_cast<std::size_t>(i)] = byte_at(offset + i);
    served += n;
    return result;
  }

 private:
  std::int64_t size_;
};

// 照 13.40 安装服务的读法：按顺序一段段要，两条连接谁空了谁要下一段，前一段没发完就要下一段。
// 网盘那边下的总量不能比包大多少。
int sequential_reads_self_test() {
  constexpr std::int64_t kSize = 96ll << 20;
  constexpr std::int64_t kPiece = 6ll << 20;
  auto drive = std::make_shared<CountingDrive>(kSize);
  panplay::DriveEntry file;
  file.file_id = "game";
  file.name = "game.pkg";
  file.size = kSize;
  panplay::DownloadOptions download;
  download.window_max = 32ll << 20;
  std::string error;
  const std::string url = serve_package(drive_package_source(drive, file, nullptr, download), "game.pkg", &error);
  if (url.empty()) {
    std::cerr << "安装包服务自测失败：" << error << "\n";
    return 1;
  }
  const auto port_at = url.find(':', 7);
  const auto path_at = url.find('/', port_at);
  const auto port = static_cast<std::uint16_t>(std::stoi(url.substr(port_at + 1, path_at - port_at - 1)));
  const std::string path = url.substr(path_at);
  std::atomic<std::int64_t> next_piece{0};
  std::atomic<bool> first_started{false};
  std::atomic<int> failures{0};
  const auto client = [&] {
    std::string connect_error;
    SOCKET socket = panplay::connect_tcp("127.0.0.1", port, &connect_error);
    if (socket == INVALID_SOCKET) {
      ++failures;
      first_started = true;
      return;
    }
    std::string pending;
    for (;;) {
      const std::int64_t from = next_piece.fetch_add(1) * kPiece;
      if (from >= kSize) break;
      const std::int64_t to = std::min(from + kPiece, kSize) - 1;
      const std::string request =
          "GET " + path + " HTTP/1.1\r\nRange: bytes=" + std::to_string(from) + "-" + std::to_string(to) + "\r\n\r\n";
      if (!send_text(socket, request)) {
        ++failures;
        break;
      }
      std::size_t head_end = 0;
      while ((head_end = pending.find("\r\n\r\n")) == std::string::npos) {
        if (!recv_more(socket, &pending)) break;
      }
      const auto body_size = static_cast<std::size_t>(to - from + 1);
      // 服务端先回头、再开下载流，收到正文才说明流开好了，这时才让另一条连接开始要。
      while (head_end != std::string::npos && pending.size() < head_end + 4 + body_size) {
        if (pending.size() > head_end + 4) first_started = true;
        if (!recv_more(socket, &pending)) break;
      }
      first_started = true;
      if (head_end == std::string::npos || pending.size() < head_end + 4 + body_size || pending.compare(9, 3, "206") != 0) {
        ++failures;
        break;
      }
      for (std::size_t i = 0; i < body_size; ++i) {
        if (static_cast<std::uint8_t>(pending[head_end + 4 + i]) != CountingDrive::byte_at(from + static_cast<std::int64_t>(i))) {
          ++failures;
          break;
        }
      }
      pending.erase(0, head_end + 4 + body_size);
    }
    closesocket(socket);
  };
  std::thread first(client);
  while (!first_started) std::this_thread::sleep_for(std::chrono::milliseconds(1));
  std::thread second(client);
  first.join();
  second.join();
  stop_serving(url);
  const std::int64_t served = drive->served.load();
  if (failures != 0) {
    std::cerr << "安装包服务自测失败：两条连接交替读出来的数据不对\n";
    return 1;
  }
  if (served > kSize + kSize / 4) {
    std::cerr << "安装包服务自测失败：两条连接交替读 " << (kSize >> 20) << " MB，网盘那边下了 " << (served >> 20) << " MB\n";
    return 1;
  }
  return 0;
}

}  // namespace

int run_package_server_self_test() {
  std::vector<std::uint8_t> bytes(3u << 20);
  for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>((i * 131u + (i >> 9)) & 0xFFu);
  std::string error;
  const std::string url = serve_package(std::make_shared<MemorySource>(bytes), "test.pkg", &error);
  const auto fail = [&](const std::string& what) {
    std::cerr << "安装包服务自测失败：" << what << "\n";
    stop_serving(url);
    return 1;
  };
  if (url.empty()) return fail(error);
  const auto port_at = url.find(':', 7);
  const auto path_at = url.find('/', port_at);
  const auto port = static_cast<std::uint16_t>(std::stoi(url.substr(port_at + 1, path_at - port_at - 1)));
  const std::string path = url.substr(path_at);
  SOCKET socket = panplay::connect_tcp("127.0.0.1", port, &error);
  if (socket == INVALID_SOCKET) return fail("连不上：" + error);
  std::string pending;
  int code = 0;
  std::string head;
  std::string body;
  const auto expect = [&](std::int64_t from, std::int64_t to) {
    return body == std::string(bytes.begin() + from, bytes.begin() + to + 1);
  };
  bool ok = fetch(socket, "HEAD " + path + " HTTP/1.1\r\nHost: x\r\n\r\n", &code, &head, &body, &pending) && code == 200 &&
            lower(head).find("content-length: " + std::to_string(bytes.size())) != std::string::npos;
  if (!ok) {
    closesocket(socket);
    return fail("HEAD 不对：" + head);
  }
  ok = fetch(socket, "GET " + path + " HTTP/1.1\r\nRange: bytes=100-199\r\n\r\n", &code, &head, &body, &pending) &&
       code == 206 && expect(100, 199) && head.find("Content-Range: bytes 100-199/" + std::to_string(bytes.size())) != std::string::npos;
  ok = ok && fetch(socket, "GET " + path + " HTTP/1.1\r\nRange: bytes=1000000-\r\n\r\n", &code, &head, &body, &pending) &&
       code == 206 && expect(1000000, static_cast<std::int64_t>(bytes.size()) - 1);
  ok = ok && fetch(socket, "GET " + path + " HTTP/1.1\r\nRange: bytes=-10\r\n\r\n", &code, &head, &body, &pending) &&
       code == 206 && expect(static_cast<std::int64_t>(bytes.size()) - 10, static_cast<std::int64_t>(bytes.size()) - 1);
  ok = ok && fetch(socket, "GET " + path + " HTTP/1.1\r\n\r\n", &code, &head, &body, &pending) && code == 200 &&
       expect(0, static_cast<std::int64_t>(bytes.size()) - 1);
  ok = ok && fetch(socket, "GET " + path + " HTTP/1.1\r\nRange: bytes=99999999-\r\n\r\n", &code, &head, &body, &pending) &&
       code == 416;
  ok = ok && fetch(socket, "GET /nope.pkg HTTP/1.1\r\n\r\n", &code, &head, &body, &pending) && code == 404;
  closesocket(socket);
  if (!ok) return fail("请求结果不对（" + std::to_string(code) + "）：" + head);
  const PackageServing stats = package_serving(url);
  if (stats.furthest != static_cast<std::int64_t>(bytes.size()) || stats.sent < static_cast<std::int64_t>(bytes.size())) {
    return fail("发送统计不对");
  }
  stop_serving(url);
  socket = panplay::connect_tcp("127.0.0.1", port, &error);
  if (socket == INVALID_SOCKET) return fail("停了以后连不上：" + error);
  pending.clear();
  ok = fetch(socket, "GET " + path + " HTTP/1.1\r\nConnection: close\r\n\r\n", &code, &head, &body, &pending) && code == 404;
  closesocket(socket);
  if (!ok) return fail("停了以后还能读");
  if (const int sequential = sequential_reads_self_test()) return sequential;
  std::cout << "安装包服务自测通过\n";
  return 0;
}
