#include "panplay/drive.hpp"

#include "panplay/http.hpp"
#include "panplay/json.hpp"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace panplay {
namespace {

std::int64_t now_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string now_ms_text() {
  return std::to_string(
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count());
}

// 下载地址约 8 小时失效，提前换。
constexpr std::int64_t kDlinkLifetimeSeconds = 6 * 3600;
constexpr int kListPageSize = 1000;

const std::string kPassport = "https://passport.baidu.com";
const std::string kPanHome = "https://pan.baidu.com/disk/home";
const std::string kBrowserUa =
    "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/130.0 Safari/537.36";
const std::string kPanUa = "pan.baidu.com";
constexpr int kQrLifetimeSeconds = 300;
// passport 的长轮询最多挂 30 秒左右才回 errno=1。超时要比它长，不然手机确认的消息可能送到一半被我们断开。
constexpr int kLongPollTimeoutMs = 40000;
// 百度返回 -6 表示登录态失效。
constexpr int kErrnoNotLoggedIn = -6;
// 网页接口（建目录、移动、删除）要带 bdstoken。用网盘客户端的 UA，和盘架一样。
const std::string kNetdiskUa =
    "netdisk;P2SP;3.0.0.8;netdisk;11.12.3;ANG-AN00;android-android;10.0;JSbridge4.4.0;jointBridge;1.1.0;";
// 百度风控要求安全验证时（网页版会弹短信验证）删不掉文件，移动不受影响，改为移进这个目录等用户自己清空。
// 和盘架共用；以前放在根目录的 /盘游待删除 由盘架启动时并进来。
constexpr int kErrnoNeedVerify = 132;
const std::string kTrashDir = "/盘游/待删除";

bool write_file_atomic(const std::string& path, const std::string& text) {
  const std::filesystem::path target = std::filesystem::u8path(path);
  std::filesystem::path temp = target;
  temp += ".tmp";
  {
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << text;
    if (!out) return false;
  }
#if defined(_WIN32)
  return MoveFileExW(temp.wstring().c_str(), target.wstring().c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
  std::error_code ec;
  std::filesystem::rename(temp, target, ec);
  return !ec;
#endif
}

bool link_expired_status(int status) { return status == 403 || status == 404 || status == 410; }

// "bytes 100-199/1000" 里的 100；格式不对时返回 -1。
std::int64_t range_start(const std::string& content_range) {
  const auto space = content_range.find(' ');
  const auto dash = content_range.find('-');
  if (space == std::string::npos || dash == std::string::npos || dash <= space + 1) return -1;
  std::int64_t value = 0;
  for (std::size_t i = space + 1; i < dash; ++i) {
    const char ch = content_range[i];
    if (ch < '0' || ch > '9' || value > (INT64_MAX - 9) / 10) return -1;
    value = value * 10 + (ch - '0');
  }
  return value;
}

std::string lower(std::string value) {
  for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return value;
}

std::string trim(const std::string& value) {
  const auto begin = value.find_first_not_of(" \t");
  if (begin == std::string::npos) return "";
  return value.substr(begin, value.find_last_not_of(" \t") - begin + 1);
}

std::string url_host(const std::string& url) {
  const auto scheme = url.find("://");
  const std::size_t start = scheme == std::string::npos ? 0 : scheme + 3;
  const auto end = url.find_first_of(":/?#", start);
  return lower(url.substr(start, end == std::string::npos ? std::string::npos : end - start));
}

std::string response_header(const HttpResponse& response, const std::string& name) {
  for (const auto& header : response.headers) {
    if (header.first == name) return header.second;
  }
  return {};
}

// 把 Location 头（可能是相对地址）换成完整地址。
std::string absolute_url(const std::string& base, const std::string& location) {
  if (location.rfind("http://", 0) == 0 || location.rfind("https://", 0) == 0) return location;
  const auto scheme_end = base.find("://");
  const std::string scheme = scheme_end == std::string::npos ? "https" : base.substr(0, scheme_end);
  if (location.rfind("//", 0) == 0) return scheme + ":" + location;
  const auto path_start = base.find('/', scheme_end == std::string::npos ? 0 : scheme_end + 3);
  const std::string origin = base.substr(0, path_start);
  if (!location.empty() && location.front() == '/') return origin + location;
  std::string dir = path_start == std::string::npos ? "/" : base.substr(path_start, base.find('?', path_start) - path_start);
  return origin + dir.substr(0, dir.rfind('/') + 1) + location;
}

// passport 的接口回 JSONP：callback({...})，也可能直接是 JSON。
Json parse_jsonp(const std::string& text) {
  const auto open = text.find_first_of("({");
  if (open == std::string::npos) return {};
  if (text[open] == '{') return Json::parse(text.substr(open), nullptr);
  const auto close = text.rfind(')');
  if (close == std::string::npos || close <= open) return {};
  return Json::parse(text.substr(open + 1, close - open - 1), nullptr);
}

std::string random_gid() {
  std::random_device device;
  std::mt19937 engine(device());
  std::uniform_int_distribution<int> digit(0, 15);
  static const char* hex = "0123456789ABCDEF";
  std::string gid;
  for (const int group : {8, 4, 4, 4, 12}) {
    if (!gid.empty()) gid += '-';
    for (int i = 0; i < group; ++i) gid += hex[digit(engine)];
  }
  return gid;
}

// 登录过程要跨 passport.baidu.com 和 pan.baidu.com 收集 cookie，两边各有一个 STOKEN，按域名分开存。
class CookieJar {
 public:
  void absorb(const HttpResponse& response, const std::string& url) {
    const std::string host = url_host(url);
    for (const auto& [name, line] : response.headers) {
      if (name != "set-cookie") continue;
      std::stringstream parts(line);
      std::string pair;
      std::getline(parts, pair, ';');
      const auto eq = pair.find('=');
      if (eq == std::string::npos) continue;
      Cookie cookie{trim(pair.substr(0, eq)), trim(pair.substr(eq + 1)), host};
      std::string attr;
      while (std::getline(parts, attr, ';')) {
        attr = trim(attr);
        if (lower(attr.substr(0, 7)) != "domain=") continue;
        cookie.domain = lower(attr.substr(7));
        if (!cookie.domain.empty() && cookie.domain.front() == '.') cookie.domain.erase(0, 1);
      }
      cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                    [&](const Cookie& c) { return c.name == cookie.name && c.domain == cookie.domain; }),
                     cookies_.end());
      if (!cookie.value.empty() && lower(cookie.value) != "deleted") cookies_.push_back(std::move(cookie));
    }
  }

  std::string header(const std::string& url) const {
    const std::string host = url_host(url);
    std::string out;
    for (const Cookie& cookie : cookies_) {
      if (!matches(host, cookie.domain)) continue;
      if (!out.empty()) out += "; ";
      out += cookie.name + "=" + cookie.value;
    }
    return out;
  }

  // 对 host 生效的同名 cookie 里取域名最具体的那个。
  std::string get(const std::string& name, const std::string& host) const {
    const Cookie* best = nullptr;
    for (const Cookie& cookie : cookies_) {
      if (cookie.name != name || !matches(host, cookie.domain)) continue;
      if (best == nullptr || cookie.domain.size() > best->domain.size()) best = &cookie;
    }
    return best == nullptr ? "" : best->value;
  }

 private:
  struct Cookie {
    std::string name;
    std::string value;
    std::string domain;
  };

  static bool matches(const std::string& host, const std::string& domain) {
    return host == domain ||
           (host.size() > domain.size() && host.compare(host.size() - domain.size() - 1, std::string::npos, "." + domain) == 0);
  }

  std::vector<Cookie> cookies_;
};

bool valid_file_id(const std::string& id) {
  return !id.empty() && id.size() <= 20 && id.front() != '0' && id.find_first_not_of("0123456789") == std::string::npos;
}

// 与盘架一样，只提交一次完整路径。PKG 的创建回执对应 @pkg，后续移动和清理要用它的上级编号。
template <typename List, typename Create>
std::string prepare_item_directory(const std::string& dest, std::string& stage_id, List list, Create create) {
  const auto slash = dest.rfind('/');
  const bool pkg = dest.substr(slash + 1) == "@pkg";
  const auto stage = pkg ? dest.substr(0, slash) : dest;
  const auto split = stage.rfind('/');
  if (split == std::string::npos || split == 0 || split + 1 == stage.size()) return "无效的临时目录";
  const auto parent = stage.substr(0, split);
  const auto name = stage.substr(split + 1);
  std::string error;
  const auto before = list(parent, &error);
  if (!error.empty()) return error;
  for (const auto& entry : before) {
    if (entry.name == name || entry.path == stage) return "临时目录已被占用，请重试";
  }

  std::string created_id;
  if (auto why = create(dest, &created_id); !why.empty()) return why;
  // 新目录可能稍后才出现在列表中。只重查，不重复建目录，也不接管已有目录。
  for (const int delay_ms : {0, 200, 500, 1000}) {
    if (delay_ms) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    const auto entries = list(parent, &error);
    if (!error.empty()) return error;
    const auto top = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.name == name; });
    if (top == entries.end()) continue;
    if (!top->is_dir || !valid_file_id(top->file_id) || top->path != stage) break;
    auto actual_id = top->file_id;
    if (pkg) {
      const auto children = list(stage, &error);
      if (!error.empty()) return error;
      if (children.empty()) continue;
      const auto& child = children.front();
      if (children.size() != 1 || !child.is_dir || child.name != "@pkg" || child.path != dest ||
          !valid_file_id(child.file_id)) break;
      actual_id = child.file_id;
    }
    if (!created_id.empty() && created_id != actual_id) break;
    stage_id = top->file_id;
    return "";
  }
  return "无法确认新建的临时目录，请检查 " + stage;
}

class BaiduStream final : public ByteStream {
 public:
  BaiduStream(std::unique_ptr<HttpStream> http, std::int64_t expected) : http_(std::move(http)), left_(expected) {}

  std::size_t read(std::uint8_t* dst, std::size_t size, std::string* error) override {
    if (left_ == 0) return 0;
    if (left_ > 0) size = static_cast<std::size_t>(std::min<std::int64_t>(static_cast<std::int64_t>(size), left_));
    const std::size_t got = http_->read(dst, size, error);
    if (got == 0 && error->empty() && left_ > 0) *error = "下载提前结束";
    if (left_ > 0) left_ -= static_cast<std::int64_t>(got);
    return got;
  }

  void abort() override { http_->abort(); }

 private:
  std::unique_ptr<HttpStream> http_;
  std::int64_t left_;
};

// 登录走百度网盘网页版的扫码流程，拿到 BDUSS（和 STOKEN）后，列目录、取下载地址都带这组 cookie，
// 不需要开放平台的应用和密钥。
class BaiduDrive final : public DrivePlugin {
 public:
  explicit BaiduDrive(BaiduConfig config) : config_(std::move(config)) { load_session_locked(); }

  std::string id() const override { return "baidu"; }
  std::string display_name() const override { return "百度网盘"; }

  LoginChallenge start_login() override {
    LoginChallenge challenge;
    const std::string gid = random_gid();
    const std::string t = now_ms_text();
    HttpResponse response = client_.send({kPassport + "/v2/api/getqrcode?lp=pc&qrloginfrom=pc&gid=" + gid +
                                              "&apiver=v3&tt=" + t + "&tpl=netdisk&_=" + t,
                                          "GET",
                                          "",
                                          {{"User-Agent", kBrowserUa}, {"Referer", "https://pan.baidu.com/"}}});
    if (!response.error.empty()) {
      challenge.error = response.error;
      return challenge;
    }
    const Json json = parse_jsonp(response.body);
    const std::string sign = json.str("sign");
    std::string image = json.str("imgurl");
    if (sign.empty() || image.empty()) {
      challenge.error = "百度没有返回登录二维码";
      return challenge;
    }
    if (const auto scheme = image.find("://"); scheme != std::string::npos) image = image.substr(scheme + 3);
    challenge.qrcode_url = "https://" + image;
    // 轮询时要用到 sign、gid 和过期时间，一起放进 device_code，服务重启后也能接着等。
    challenge.device_code = sign + ":" + gid + ":" + std::to_string(now_seconds() + kQrLifetimeSeconds);
    challenge.expires_in = kQrLifetimeSeconds;
    challenge.interval_seconds = 1;
    return challenge;
  }

  // 一次长轮询最多挂 30 秒左右，有扫码或确认的动静会立刻返回。
  LoginPoll poll_login(const LoginChallenge& challenge) override {
    LoginPoll poll;
    poll.retry_after_seconds = 1;
    const auto first = challenge.device_code.find(':');
    const auto second = first == std::string::npos ? std::string::npos : challenge.device_code.find(':', first + 1);
    if (second == std::string::npos) {
      poll.error = "登录二维码无效，请重新获取";
      return poll;
    }
    const std::string sign = challenge.device_code.substr(0, first);
    const std::string gid = challenge.device_code.substr(first + 1, second - first - 1);
    std::int64_t deadline = 0;
    try {
      deadline = std::stoll(challenge.device_code.substr(second + 1));
    } catch (const std::exception&) {
    }
    if (now_seconds() > deadline) {
      poll.expired = true;
      poll.error = "二维码已过期";
      return poll;
    }

    const std::string t = now_ms_text();
    HttpRequest request{kPassport + "/channel/unicast?channel_id=" + sign + "&tpl=netdisk&gid=" + gid +
                            "&apiver=v3&tt=" + t + "&_=" + t,
                        "GET",
                        "",
                        {{"User-Agent", kBrowserUa}, {"Referer", "https://pan.baidu.com/"}}};
    request.timeout_ms = kLongPollTimeoutMs;
    const HttpResponse response = client_.send(request);
    if (!response.error.empty()) return poll;
    const Json json = parse_jsonp(response.body);
    const std::string channel = json.str("channel_v");
    if (json.num("errno") != 0 || channel.empty()) return poll;
    const Json state = Json::parse(channel, nullptr);
    const int status = static_cast<int>(state.num("status"));
    if (status == 1) {
      poll.scanned = true;
      return poll;
    }
    if (status == 2) {
      poll.error = "已在手机上取消登录";
      return poll;
    }
    const std::string ticket = state.str("v");
    if (status != 0 || ticket.empty()) return poll;

    Session fresh;
    if (std::string error = exchange_ticket(ticket, &fresh); !error.empty()) {
      poll.error = error;
      return poll;
    }
    std::lock_guard<std::mutex> lock(mu_);
    session_ = fresh;
    dlinks_.clear();
    save_session_locked();
    poll.done = true;
    return poll;
  }

  bool session_valid() override {
    std::lock_guard<std::mutex> lock(mu_);
    return !session_.bduss.empty();
  }

  void logout() override {
    std::lock_guard<std::mutex> lock(mu_);
    session_ = {};
    dlinks_.clear();
    save_session_locked();
  }

  std::vector<DriveEntry> list(const std::string& path, std::string* error) override {
    return list_directory(path, error, false);
  }

 private:
  std::vector<DriveEntry> list_directory(const std::string& path, std::string* error, bool missing_as_empty) {
    std::vector<DriveEntry> entries;
    const std::string cookie = pan_cookie();
    if (cookie.empty()) {
      if (error) *error = "百度未登录";
      return entries;
    }
    const std::string dir = path.empty() ? "/" : path;
    for (int start = 0;; start += kListPageSize) {
      const std::string url = "https://pan.baidu.com/rest/2.0/xpan/file?method=list&dir=" + url_encode(dir) +
                              "&start=" + std::to_string(start) + "&limit=" + std::to_string(kListPageSize);
      HttpResponse response = client_.send({url, "GET", "", {{"User-Agent", kPanUa}, {"Cookie", cookie}}});
      if (!response.error.empty()) {
        if (error) *error = response.error;
        return {};
      }
      std::string parse_error;
      Json json = Json::parse(response.body, &parse_error);
      const auto* result = json.get("errno");
      if (response.status != 200 || !parse_error.empty() || !result || result->type != Json::Type::number) {
        if (error) *error = "百度列目录返回异常，状态 " + std::to_string(response.status);
        return {};
      }
      const int code = static_cast<int>(json.num("errno"));
      if (missing_as_empty && code == -9 && start == 0) return {};
      if (code != 0) {
        if (error) *error = code == kErrnoNotLoggedIn ? signed_out() : "百度列目录失败 errno=" + std::to_string(code);
        return {};
      }
      const Json* list = json.get("list");
      if (!list || list->type != Json::Type::array) {
        if (error) *error = "百度未返回网盘目录清单";
        return {};
      }
      for (const Json& item : list->array) {
        DriveEntry entry;
        entry.file_id = item.str("fs_id");
        entry.name = item.str("server_filename");
        entry.path = item.str("path");
        entry.is_dir = item.num("isdir") != 0;
        entry.content_hash = item.str("md5");
        const std::string size_text = item.str("size");
        try {
          entry.size = size_text.empty() ? 0 : std::stoll(size_text);
        } catch (const std::exception&) {
          entry.size = 0;
        }
        entries.push_back(std::move(entry));
      }
      if (static_cast<int>(list->array.size()) < kListPageSize) break;
    }
    return entries;
  }

 public:
  ReadResult read_at(const std::string& file_id, std::int64_t offset, std::size_t length) override {
    ReadResult result;
    if (offset < 0 || length == 0) {
      result.error = "读取范围无效";
      return result;
    }
    const std::string range =
        "bytes=" + std::to_string(offset) + "-" + std::to_string(offset + static_cast<std::int64_t>(length) - 1);
    for (int attempt = 0; attempt < 2; ++attempt) {
      std::string url;
      bool resolved = false;
      if (auto error = download_url(file_id, attempt > 0, &url, &resolved); !error.empty()) {
        result.error = error;
        return result;
      }
      HttpResponse body = client_.send({url, "GET", "", download_headers(resolved, range)});
      result.status = body.status;
      if (!body.error.empty()) {
        if (resolved && attempt == 0) continue;
        result.error = body.error;
        return result;
      }
      if ((link_expired_status(body.status) || (resolved && body.status != 206)) && attempt == 0) continue;
      if (body.status != 206) {
        result.error = "下载没有按偏移返回，状态 " + std::to_string(body.status);
        return result;
      }
      remember_resolved(file_id, url, body.final_url);
      result.bytes.assign(body.body.begin(), body.body.end());
      return result;
    }
    result.error = "下载地址失效";
    return result;
  }

  std::unique_ptr<ByteStream> open_stream(const std::string& file_id, std::int64_t offset, std::string* error,
                                          AbortSignal* abort) override {
    return open_bytes(file_id, offset, -1, error, abort);
  }

  std::unique_ptr<ByteStream> open_range(const std::string& file_id, std::int64_t offset, std::int64_t length,
                                         std::string* error, AbortSignal* abort) override {
    return open_bytes(file_id, offset, length, error, abort);
  }

  // 小文件一次 multipart 传完，带登录 cookie 就行；ondup=overwrite 覆盖同名文件，上级目录没有时自动建。
  std::string write_small_file(const std::string& path, const std::string& bytes) override {
    const std::string cookie = pan_cookie();
    if (cookie.empty()) return "百度未登录";
    const std::string boundary = "----panplay" + now_ms_text();
    const std::string name = path.substr(path.rfind('/') + 1);
    const std::string body = "--" + boundary + "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"" + name +
                             "\"\r\nContent-Type: application/octet-stream\r\n\r\n" + bytes + "\r\n--" + boundary +
                             "--\r\n";
    const HttpResponse response =
        client_.send({"https://d.pcs.baidu.com/rest/2.0/pcs/file?method=upload&app_id=250528&ondup=overwrite&path=" +
                          url_encode(path),
                      "POST",
                      body,
                      {{"User-Agent", kPanUa},
                       {"Cookie", cookie},
                       {"Content-Type", "multipart/form-data; boundary=" + boundary}}});
    if (!response.error.empty()) return response.error;
    const Json json = Json::parse(response.body, nullptr);
    if (response.status == 200 && !json.str("fs_id").empty()) return "";
    const int code = static_cast<int>(json.num("error_code"));
    if (code == 110 || code == 111 || json.num("errno") == kErrnoNotLoggedIn) return signed_out();
    return "上传失败，状态 " + std::to_string(response.status) + (code != 0 ? " error_code=" + std::to_string(code) : "");
  }

  std::string remove_path(const std::string& path, std::string* moved_to) override {
    if (moved_to) moved_to->clear();
    if (path.empty() || path == "/") return "不能删除网盘根目录";
    std::string token;
    if (auto error = bdstoken(&token); !error.empty()) return error;
    int code = 0;
    if (auto error = file_manager(token, "delete", "[\"" + json_escape(path) + "\"]", &code); !error.empty()) return error;
    if (code == 0) return "";
    if (code != kErrnoNeedVerify) return "百度删除失败 errno=" + std::to_string(code);
    Json created;
    if (auto error = web_api("/api/create", {{"a", "commit"}},
                             "path=" + url_encode(kTrashDir) + "&isdir=1&block_list=%5B%5D&rtype=0", token, &created);
        !error.empty()) {
      return error;
    }
    // -8：目录已经有了
    const int create_code = static_cast<int>(created.num("errno"));
    if (create_code != 0 && create_code != -8) return "百度要求安全验证、不能直接删除，建 " + kTrashDir + " 也失败了 errno=" + std::to_string(create_code);
    const std::string name = path.substr(path.rfind('/') + 1);
    for (const std::string& new_name : {name, name + " (" + now_ms_text() + ")"}) {
      const std::string item = "[{\"path\":\"" + json_escape(path) + "\",\"dest\":\"" + json_escape(kTrashDir) +
                               "\",\"newname\":\"" + json_escape(new_name) + "\"}]";
      if (auto error = file_manager(token, "move", item, &code); !error.empty()) return error;
      if (code == 0) {
        if (moved_to) *moved_to = kTrashDir;
        return "";
      }
    }
    return "百度要求安全验证、不能直接删除，移到 " + kTrashDir + " 也失败了 errno=" + std::to_string(code);
  }

  ShareListing list_share(const std::string& surl, const std::string& pwd) override {
    ShareListing listing;
    std::string randsk;
    if (auto error = verify_share(surl, pwd, false, &randsk, &listing.invalid); !error.empty()) {
      listing.error = error;
      return listing;
    }
    const std::string short_url = share_short(surl);
    std::deque<std::string> dirs{""};
    while (!dirs.empty()) {
      const std::string dir = dirs.front();
      dirs.pop_front();
      for (int page = 1;; ++page) {
        const std::string url = "https://pan.baidu.com/share/list?web=1&app_id=250528&shorturl=" + short_url +
                                (dir.empty() ? "&root=1" : "&root=0&dir=" + url_encode(dir)) + "&page=" +
                                std::to_string(page) + "&num=100&order=name&desc=0&showempty=0";
        Json json;
        if (auto error = share_get(url, "https://pan.baidu.com/s/" + surl, "BDCLND=" + randsk, kBrowserUa, &json);
            !error.empty()) {
          listing.error = error;
          return listing;
        }
        if (const int code = static_cast<int>(json.num("errno")); code != 0) {
          listing.error = share_error(code, "列分享失败");
          listing.invalid = share_gone(code);
          return listing;
        }
        const Json* list = json.get("list");
        const std::size_t count = list && list->type == Json::Type::array ? list->array.size() : 0;
        for (std::size_t i = 0; i < count; ++i) {
          const Json& item = list->array[i];
          if (item.num("isdir") != 0) {
            dirs.push_back(item.str("path"));
          } else {
            listing.files.push_back({item.str("path"), parse_size(item.str("size")), item.str("md5")});
          }
        }
        // 列分享接口限流比列自己的网盘严，翻页之间歇一下。
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        if (count < 100) break;
      }
    }
    return listing;
  }

  ShareTransfer transfer_share(const std::string& surl, const std::string& pwd, const std::string& dest_dir) override {
    return transfer_selection(surl, pwd, dest_dir, nullptr);
  }

  ShareTransfer transfer_share_item(const std::string& surl, const std::string& pwd, const std::string& file_id,
                                    const std::string& dest_dir) override {
    if (!valid_file_id(file_id)) {
      return {{}, "分享文件编号无效，请重新同步资源库", true, false, {}};
    }
    return transfer_selection(surl, pwd, dest_dir, &file_id);
  }

 private:
  ShareTransfer transfer_selection(const std::string& surl, const std::string& pwd, const std::string& dest_dir,
                                   const std::string* file_id) {
    ShareTransfer out;
    std::string token;
    if (auto error = bdstoken(&token); !error.empty()) {
      out.error = error;
      return out;
    }
    if (file_id) {
      out.error = prepare_item_directory(dest_dir, out.created_dir_id,
          [&](const std::string& path, std::string* error) { return list_directory(path, error, true); },
          [&](const std::string& path, std::string* id) { return make_dir(token, path, id); });
    } else {
      const auto slash = dest_dir.find_last_of('/');
      if (slash != 0 && slash != std::string::npos) out.error = make_dir(token, dest_dir.substr(0, slash));
      if (out.error.empty()) out.error = make_dir(token, dest_dir);
    }
    if (!out.error.empty()) return out;
    std::string randsk;
    if (!pwd.empty()) {
      if (auto error = verify_share(surl, pwd, true, &randsk, &out.invalid); !error.empty()) {
        out.error = error;
        return out;
      }
    }
    const std::string short_url = share_short(surl);
    const std::string feature = surl.rfind('5', 0) == 0 ? surl : "1" + short_url;
    std::string cookie = pan_cookie() + (randsk.empty() ? "" : "; BDCLND=" + randsk);
    // 分享页对浏览器 UA 会跳登录页、藏起 bdstoken 这些字段，要用网盘客户端的 UA。
    const HttpResponse page =
        client_.send({"https://pan.baidu.com/s/" + feature, "GET", "",
                      {{"User-Agent", kNetdiskUa},
                       {"Referer", pwd.empty() ? kPanHome : "https://pan.baidu.com/share/init?surl=" + short_url},
                       {"Cookie", cookie}}});
    if (!page.error.empty()) {
      out.error = page.error;
      return out;
    }
    if (page.final_url.find("/error") != std::string::npos || page.body.find("error-404") != std::string::npos ||
        page.body.find("platform-non-found") != std::string::npos ||
        page.body.find("share-error-left") != std::string::npos) {
      out.error = "分享链接已失效或不存在";
      out.invalid = true;
      return out;
    }
    if (page.final_url.find("/share/init") != std::string::npos) {
      out.error = "需要提取码或提取码错误";
      out.invalid = true;
      return out;
    }
    const auto [page_token, share_id, share_uk] = share_fields(page.body);
    if (page_token.empty()) {
      out.error = "分享页里没有登录态，请重新扫码登录";
      return out;
    }
    if (share_id.empty() || share_uk.empty()) {
      out.error = "分享页缺少 shareid / share_uk";
      out.invalid = true;
      return out;
    }

    // 公开目录的转存可能需要分享页临时下发的访客标记，仅用于本次请求。
    for (const auto& [name, value] : page.headers) {
      if (name != "set-cookie") continue;
      if (value.rfind("PANPSC=", 0) == 0 || value.rfind("BAIDUID=", 0) == 0 || value.rfind("BAIDUID_BFESS=", 0) == 0) {
        cookie += "; " + value.substr(0, value.find(';'));
      }
    }
    std::string fsids;
    if (file_id) {
      // 不能转成浮点数，部分百度文件编号超过 2^53。单项绝不列出或转存分享根目录。
      fsids = *file_id;
    } else {
      Json listed;
      if (auto error = share_get("https://pan.baidu.com/share/list?app_id=250528&bdstoken=" + page_token +
                                     "&channel=chunlei&root=1&shorturl=" + short_url + "&web=5",
                                 "https://pan.baidu.com/s/" + feature, cookie, kBrowserUa, &listed);
          !error.empty()) {
        out.error = error;
        return out;
      }
      if (const int code = static_cast<int>(listed.num("errno")); code != 0) {
        out.error = share_error(code, "列分享失败");
        out.invalid = share_gone(code);
        return out;
      }
      if (const Json* list = listed.get("list"); list && list->type == Json::Type::array) {
        for (const Json& item : list->array) {
          if (item.str("fs_id").empty()) continue;
          fsids += (fsids.empty() ? "" : ",") + item.str("fs_id");
          out.names.push_back(item.str("server_filename"));
        }
      }
      if (fsids.empty()) {
        out.error = "分享内容为空";
        out.invalid = true;
        return out;
      }
    }

    HttpRequest request{"https://pan.baidu.com/share/transfer?app_id=250528&bdstoken=" + page_token +
                            "&channel=chunlei&clienttype=0&from=" + share_uk + "&shareid=" + share_id + "&web=1",
                        "POST",
                        "fsidlist=" + url_encode("[" + fsids + "]") + "&path=" + url_encode(dest_dir),
                        {{"User-Agent", kBrowserUa},
                         {"Referer", "https://pan.baidu.com/s/" + feature},
                         {"Content-Type", "application/x-www-form-urlencoded"},
                         {"Cookie", cookie}}};
    // 大分享转存要百度那边拷一会儿。
    request.timeout_ms = 180000;
    const HttpResponse response = client_.send(request);
    if (!response.error.empty()) {
      out.error = response.error;
      return out;
    }
    const Json json = Json::parse(response.body, nullptr);
    const auto* result = json.get("errno");
    if (response.status != 200 || !result || result->type != Json::Type::number) {
      out.error = "百度转存接口返回异常，请稍后重试";
      return out;
    }
    const int code = static_cast<int>(json.num("errno"));
    if (code == 0) return out;
    const std::string message = json.str("show_msg").empty() ? json.str("err_msg") : json.str("show_msg");
    std::vector<int> item_codes;
    if (const Json* info = json.get("info"); info && info->type == Json::Type::array) {
      for (const Json& item : info->array) {
        if (const int item_code = static_cast<int>(item.num("errno")); item_code != 0) item_codes.push_back(item_code);
      }
    }
    const auto all_exist = !item_codes.empty() && std::all_of(item_codes.begin(), item_codes.end(),
                                                             [](int c) { return c == -30 || c == -8; });
    // 百度偶尔回「已存在」但目标目录里并没有，要列一下核实，不然这款游戏会被当成已经在网盘里。
    if (code == 4 || code == -8 || code == -30 || (code == 12 && all_exist)) {
      if (file_id) {
        out.error = "临时目录已有同名内容，无法确认本次转存，请重试";
        return out;
      }
      std::string list_error;
      const auto entries = list(dest_dir, &list_error);
      const bool present = list_error.empty() && std::any_of(entries.begin(), entries.end(), [&](const DriveEntry& entry) {
        return std::find(out.names.begin(), out.names.end(), entry.name) != out.names.end();
      });
      if (!present) out.error = "百度说已经存过，但 " + dest_dir + " 里没有，请重试 errno=" + std::to_string(code);
      return out;
    }
    const bool full = code == -10 || code == -32 ||
                      std::any_of(item_codes.begin(), item_codes.end(), [](int c) { return c == -10 || c == -32; }) ||
                      message.find("空间不足") != std::string::npos || message.find("容量不足") != std::string::npos;
    if (full) {
      out.quota = true;
      out.error = message.empty() ? "网盘空间不足" : message;
      return out;
    }
    if (share_gone(code)) {
      out.invalid = true;
      out.error = message.empty() ? share_error(code, "链接已失效") : message;
      return out;
    }
    if (code == 12 && json.num("target_file_nums") > json.num("target_file_nums_limit") &&
        json.num("target_file_nums_limit") > 0) {
      out.error = "分享里的文件数（" + json.str("target_file_nums") + "）超过一次能转存的上限（" +
                  json.str("target_file_nums_limit") + "）";
      return out;
    }
    out.error = (message.empty() ? "转存失败" : message) + " errno=" + std::to_string(code) +
                (item_codes.empty() ? "" : "（" + std::to_string(item_codes.front()) + "）");
    return out;
  }

 public:
  std::string ensure_directory(const std::string& path) override {
    if (path.empty() || path.front() != '/') return "无效的网盘目录";
    std::string token;
    if (auto error = bdstoken(&token); !error.empty()) return error;
    std::string directory;
    for (std::size_t pos = 1; pos < path.size();) {
      const auto next = std::min(path.find('/', pos), path.size());
      const auto segment = path.substr(pos, next - pos);
      if (segment.empty() || segment == "." || segment == "..") return "无效的网盘目录";
      directory += "/" + segment;
      if (auto error = make_dir(token, directory); !error.empty()) return error;
      pos = next + 1;
    }
    return "";
  }

  std::string move_path(const std::string& from, const std::string& to) override {
    std::string token;
    if (auto error = bdstoken(&token); !error.empty()) return error;
    const auto slash = to.find_last_of('/');
    const std::string dir = slash == 0 ? "/" : to.substr(0, slash);
    const std::string item = "[{\"path\":\"" + json_escape(from) + "\",\"dest\":\"" + json_escape(dir) +
                             "\",\"newname\":\"" + json_escape(to.substr(slash + 1)) + "\"}]";
    int code = 0;
    if (auto error = file_manager(token, "move", item, &code); !error.empty()) return error;
    return code == 0 ? "" : "百度移动失败 errno=" + std::to_string(code);
  }

  DriveQuota quota() override {
    DriveQuota quota;
    std::string token;
    if (auto error = bdstoken(&token); !error.empty()) {
      quota.error = error;
      return quota;
    }
    const HttpResponse response = client_.send(
        {"https://pan.baidu.com/api/quota?clienttype=0&app_id=250528&web=1&checkfree=1&checkexpire=1&bdstoken=" +
             url_encode(token),
         "GET", "", {{"User-Agent", kNetdiskUa}, {"Referer", kPanHome}, {"Cookie", pan_cookie()}}});
    if (!response.error.empty()) {
      quota.error = response.error;
      return quota;
    }
    const Json json = Json::parse(response.body, nullptr);
    const int code = static_cast<int>(json.num("errno"));
    if (code == kErrnoNotLoggedIn) {
      quota.error = signed_out();
      return quota;
    }
    if (code != 0) {
      quota.error = "查网盘空间失败 errno=" + std::to_string(code);
      return quota;
    }
    quota.total = parse_size(json.str("total"));
    quota.used = parse_size(json.str("used"));
    return quota;
  }

 private:
  static std::int64_t parse_size(const std::string& text) {
    try {
      return text.empty() ? 0 : std::stoll(text);
    } catch (const std::exception&) {
      return 0;
    }
  }

  // 分享页保留 /s/1 或 /s/5 的前缀，verify、list 的 shorturl 都去掉首位标记。
  static std::string share_short(const std::string& surl) {
    return !surl.empty() && (surl[0] == '1' || surl[0] == '5') ? surl.substr(1) : surl;
  }

  static bool share_gone(int code) { return code == 105 || code == -7 || code == 117 || code == -21 || code == 115; }

  static std::string share_error(int code, const std::string& fallback) {
    switch (code) {
      case -9:
      case -12: return "提取码错误";
      case -62: return "需要验证码（请求太频繁）";
      case 105:
      case -7: return "链接已失效";
      case 117: return "链接已过期";
      case -21: return "分享已取消或不存在";
      case 115: return "该文件禁止分享";
      default: return fallback + " errno=" + std::to_string(code);
    }
  }

  // 分享页里 locals 的一个字段（"bdstoken":"…" 或 "shareid":123），没有时为空。
  static std::string page_field(const std::string& html, const std::string& key) {
    const std::string needle = "\"" + key + "\":";
    const auto at = html.find(needle);
    if (at == std::string::npos) return "";
    std::size_t pos = at + needle.size();
    while (pos < html.size() && html[pos] == ' ') ++pos;
    if (pos < html.size() && html[pos] == '"') {
      const auto end = html.find('"', pos + 1);
      return end == std::string::npos ? "" : html.substr(pos + 1, end - pos - 1);
    }
    const auto end = html.find_first_of(",}\r\n", pos);
    std::string value = html.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
    return value == "null" || value == "0" || value == "false" ? "" : value;
  }

  struct ShareFields {
    std::string token;
    std::string id;
    std::string uk;
  };

  // /s/5… 页可能先写入一份未登录的占位配置。与盘架一样，从同一个完整的 locals 对象取字段。
  static ShareFields share_fields(const std::string& html) {
    const std::string marker = "locals.mset(";
    for (auto pos = html.find(marker); pos != std::string::npos;) {
      const auto begin = pos + marker.size();
      pos = html.find(marker, begin);
      const auto end = std::min(pos, html.find("</script>", begin));
      const auto fields = Json::parse(html.substr(begin, end - begin), nullptr);
      if (fields.str("loginstate") != "1" && !fields.boolean_or("loginstate", false)) continue;
      ShareFields values{fields.str("bdstoken"), fields.str("shareid"), fields.str("share_uk")};
      if (!values.token.empty() && !values.id.empty() && !values.uk.empty()) return values;
    }
    // 旧版分享页直接内嵌对象。
    if (page_field(html, "loginstate").empty()) return {};
    return {page_field(html, "bdstoken"), page_field(html, "shareid"), page_field(html, "share_uk")};
  }

  // 凭提取码换 randsk（拼进 cookie 的 BDCLND，本身已经是编码过的，不要再编码）。转存时要带上登录 cookie。
  std::string verify_share(const std::string& surl, const std::string& pwd, bool with_login, std::string* randsk,
                           bool* invalid) {
    const std::string short_url = share_short(surl);
    std::vector<std::pair<std::string, std::string>> headers{
        {"User-Agent", kBrowserUa},
        {"Referer", "https://pan.baidu.com/share/init?surl=" + short_url},
        {"Content-Type", "application/x-www-form-urlencoded"}};
    if (with_login) headers.emplace_back("Cookie", pan_cookie());
    const HttpResponse response =
        client_.send({"https://pan.baidu.com/share/verify?surl=" + short_url + "&t=" + now_ms_text() +
                          "&channel=chunlei&web=1&clienttype=0",
                      "POST", "pwd=" + url_encode(pwd) + "&vcode=&vcode_str=", headers});
    if (!response.error.empty()) return response.error;
    std::string parse_error;
    const Json json = Json::parse(response.body, &parse_error);
    if (!parse_error.empty() || json.get("errno") == nullptr) return "验证提取码时百度返回的内容看不懂";
    const int code = static_cast<int>(json.num("errno"));
    if (code != 0) {
      // 没带提取码时百度也可能回「提取码错误」，那说明不了链接失效。
      *invalid = share_gone(code) || (!pwd.empty() && (code == -9 || code == -12));
      return share_error(code, "验证提取码失败");
    }
    *randsk = json.str("randsk");
    return "";
  }

  std::string share_get(const std::string& url, const std::string& referer, const std::string& cookie,
                        const std::string& agent, Json* out) {
    const HttpResponse response =
        client_.send({url, "GET", "", {{"User-Agent", agent}, {"Referer", referer}, {"Cookie", cookie}}});
    if (!response.error.empty()) return response.error;
    std::string parse_error;
    *out = Json::parse(response.body, &parse_error);
    if (!parse_error.empty() || out->get("errno") == nullptr) {
      return "列分享时百度返回的内容看不懂，状态 " + std::to_string(response.status);
    }
    return "";
  }

  std::string make_dir(const std::string& token, const std::string& path, std::string* exclusive_id = nullptr) {
    Json created;
    if (auto error = web_api("/api/create", {{"a", "commit"}},
                             "path=" + url_encode(path) + "&isdir=1&block_list=%5B%5D&rtype=0", token, &created);
        !error.empty()) {
      return error;
    }
    // -8：目录已经有了
    const int code = static_cast<int>(created.num("errno"));
    if (code == -8 && !exclusive_id) return "";
    if (code != 0) return "建网盘目录 " + path + " 失败 errno=" + std::to_string(code);
    if (exclusive_id) {
      if ((!created.str("path").empty() && created.str("path") != path) ||
          (created.get("isdir") && created.num("isdir") != 1)) return "网盘返回的目录与请求不符，请检查 " + path;
      *exclusive_id = created.str("fs_id");  // 有些创建回执没有编号，转存前由目录列表核实。
    }
    return "";
  }

  std::string bdstoken(std::string* token) {
    const std::string cookie = pan_cookie();
    if (cookie.empty()) return "百度未登录";
    const HttpResponse response =
        client_.send({"https://pan.baidu.com/api/gettemplatevariable?clienttype=0&app_id=250528&web=1&fields=" +
                          url_encode("[\"bdstoken\"]"),
                      "GET",
                      "",
                      {{"User-Agent", kNetdiskUa}, {"Referer", kPanHome}, {"Cookie", cookie}}});
    if (!response.error.empty()) return response.error;
    const Json json = Json::parse(response.body, nullptr);
    const int code = static_cast<int>(json.num("errno"));
    if (code == kErrnoNotLoggedIn) return signed_out();
    const Json* result = json.get("result");
    *token = result ? result->str("bdstoken") : "";
    if (code != 0 || token->empty()) return "没有拿到百度网盘的 bdstoken errno=" + std::to_string(code);
    return "";
  }

  // 调网页接口，form 是已经编好的表单。百度回的 errno 由调用方看。
  std::string web_api(const std::string& path, const std::vector<std::pair<std::string, std::string>>& query,
                      const std::string& form, const std::string& token, Json* out) {
    const std::string cookie = pan_cookie();
    if (cookie.empty()) return "百度未登录";
    std::string url = "https://pan.baidu.com" + path + "?clienttype=0&app_id=250528&web=1&bdstoken=" + url_encode(token);
    for (const auto& [key, value] : query) url += "&" + key + "=" + url_encode(value);
    const HttpResponse response = client_.send({url,
                                                "POST",
                                                form,
                                                {{"User-Agent", kNetdiskUa},
                                                 {"Referer", kPanHome},
                                                 {"Cookie", cookie},
                                                 {"Content-Type", "application/x-www-form-urlencoded"}}});
    if (!response.error.empty()) return response.error;
    std::string parse_error;
    *out = Json::parse(response.body, &parse_error);
    const auto* result = out->get("errno");
    if (response.status != 200 || !parse_error.empty() || !result || result->type != Json::Type::number) {
      return "百度返回的内容看不懂，状态 " + std::to_string(response.status);
    }
    if (out->num("errno") == kErrnoNotLoggedIn) return signed_out();
    return "";
  }

  // 同步执行。整体 errno 为 0 时还要逐项看 info，code 取整体或第一个出错项的 errno。
  std::string file_manager(const std::string& token, const std::string& opera, const std::string& filelist, int* code) {
    Json json;
    if (auto error = web_api("/api/filemanager", {{"opera", opera}, {"async", "0"}, {"onnest", "fail"}},
                             "filelist=" + url_encode(filelist) + "&ondup=fail", token, &json);
        !error.empty()) {
      return error;
    }
    *code = static_cast<int>(json.num("errno"));
    if (const Json* info = json.get("info"); *code == 0 && info && info->type == Json::Type::array) {
      for (const Json& item : info->array) {
        if (const int item_code = static_cast<int>(item.num("errno")); item_code != 0) {
          *code = item_code;
          break;
        }
      }
    }
    return "";
  }

  std::unique_ptr<ByteStream> open_bytes(const std::string& file_id, std::int64_t offset, std::int64_t length,
                                         std::string* error, AbortSignal* abort) {
    std::string range = "bytes=" + std::to_string(offset) + "-";
    if (length > 0) range += std::to_string(offset + length - 1);
    for (int attempt = 0; attempt < 2; ++attempt) {
      std::string url;
      bool resolved = false;
      if (auto link_error = download_url(file_id, attempt > 0, &url, &resolved); !link_error.empty()) {
        *error = link_error;
        return nullptr;
      }
      HttpRequest request{url, "GET", "", download_headers(resolved, range)};
      request.abort = abort;
      auto http = client_.open(request, error);
      if (!http) {
        if (abort != nullptr && abort->aborted()) return nullptr;
        if (resolved && attempt == 0) continue;
        return nullptr;
      }
      const int status = http->status();
      const bool misplaced = status == 206 && range_start(http->header("Content-Range")) != offset;
      if ((link_expired_status(status) || (resolved && (status != 206 || misplaced))) && attempt == 0) continue;
      if (status != 206 && !(status == 200 && offset == 0)) {
        *error = "下载没有按偏移返回，状态 " + std::to_string(status);
        return nullptr;
      }
      if (misplaced) {
        *error = "下载返回的数据位置不对";
        return nullptr;
      }
      remember_resolved(file_id, url, http->final_url());
      const std::int64_t content_length = http->content_length();
      return std::make_unique<BaiduStream>(std::move(http), content_length);
    }
    *error = "下载地址失效";
    return nullptr;
  }

  struct Session {
    std::string bduss;
    std::string stoken;
  };

  struct Dlink {
    std::string url;
    // dlink 每次都会重定向到下载节点，记下节点地址，后面的请求直接发过去，省一次往返。
    std::string resolved;
    std::int64_t fetched_at = 0;
  };

  // 跟着跳转一路走，把每一跳的 Set-Cookie 都收进 jar。
  HttpResponse visit(CookieJar& jar, std::string url) {
    HttpResponse response;
    for (int hop = 0; hop <= 8; ++hop) {
      HttpRequest request{url, "GET", "", {{"User-Agent", kBrowserUa}, {"Referer", "https://pan.baidu.com/"}}};
      if (const std::string cookie = jar.header(url); !cookie.empty()) request.headers.emplace_back("Cookie", cookie);
      request.follow_redirects = false;
      response = client_.send(request);
      if (!response.error.empty()) return response;
      jar.absorb(response, url);
      const std::string location = response_header(response, "location");
      if (response.status < 300 || response.status >= 400 || location.empty()) {
        response.final_url = url;
        return response;
      }
      url = absolute_url(url, location);
    }
    response.error = "跳转次数过多";
    return response;
  }

  // 手机确认后拿到的一次性凭据换成网盘域下的 BDUSS 和 STOKEN，再用列目录确认这组 cookie 真能用。
  std::string exchange_ticket(const std::string& ticket, Session* out) {
    CookieJar jar;
    const std::string t = now_ms_text();
    const HttpResponse login =
        visit(jar, kPassport + "/v3/login/main/qrbdusslogin?v=" + t + "&bduss=" + url_encode(ticket) +
                       "&u=" + url_encode(kPanHome) + "&loginVersion=v4&qrcode=1&tpl=netdisk&apiver=v3&tt=" + t +
                       "&time=" + std::to_string(now_seconds()) + "&alg=v3");
    if (!login.error.empty()) return login.error;
    out->bduss = jar.get("BDUSS", "pan.baidu.com");
    if (out->bduss.empty()) return "换取百度登录态失败，请重新扫码";

    visit(jar, kPassport + "/v3/login/api/auth/?return_type=5&tpl=netdisk&u=" + url_encode(kPanHome));
    out->stoken = jar.get("STOKEN", "pan.baidu.com");
    if (out->stoken.empty()) {
      visit(jar, kPanHome);
      out->stoken = jar.get("STOKEN", "pan.baidu.com");
    }

    const HttpResponse check = client_.send({"https://pan.baidu.com/rest/2.0/xpan/file?method=list&dir=%2F&start=0&limit=1",
                                             "GET",
                                             "",
                                             {{"User-Agent", kPanUa}, {"Cookie", cookie_of(*out)}}});
    if (!check.error.empty()) return check.error;
    std::string parse_error;
    const Json listed = Json::parse(check.body, &parse_error);
    if (!parse_error.empty() || listed.get("errno") == nullptr || listed.num("errno") != 0) {
      return "已拿到登录态，但网盘校验没有通过，请重新扫码";
    }
    return "";
  }

  static std::string cookie_of(const Session& session) {
    if (session.bduss.empty()) return "";
    return "BDUSS=" + session.bduss + (session.stoken.empty() ? "" : "; STOKEN=" + session.stoken);
  }

  std::string pan_cookie() {
    std::lock_guard<std::mutex> lock(mu_);
    return cookie_of(session_);
  }

  // 百度说登录态失效了：清掉会话，界面会回到扫码登录。
  std::string signed_out() {
    logout();
    return "百度未登录";
  }

  // 下载地址要带登录 cookie 才给跳转；跳到的下载节点地址本身就带签名，不再带 cookie。
  std::vector<std::pair<std::string, std::string>> download_headers(bool resolved, const std::string& range) {
    std::vector<std::pair<std::string, std::string>> headers{{"User-Agent", kPanUa}, {"Range", range}};
    if (!resolved) headers.emplace_back("Cookie", pan_cookie());
    return headers;
  }

  void remember_resolved(const std::string& file_id, const std::string& requested, const std::string& final_url) {
    if (final_url.empty() || final_url == requested || final_url.rfind("https://", 0) != 0) return;
    std::lock_guard<std::mutex> lock(mu_);
    const auto it = dlinks_.find(file_id);
    if (it != dlinks_.end() && it->second.url == requested) it->second.resolved = final_url;
  }

  std::string download_url(const std::string& file_id, bool force, std::string* url, bool* resolved) {
    *resolved = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      const auto it = dlinks_.find(file_id);
      if (!force && it != dlinks_.end() && now_seconds() - it->second.fetched_at < kDlinkLifetimeSeconds) {
        *resolved = !it->second.resolved.empty();
        *url = *resolved ? it->second.resolved : it->second.url;
        return "";
      }
    }
    const std::string cookie = pan_cookie();
    if (cookie.empty()) return "百度未登录";
    const std::string meta_url = "https://pan.baidu.com/api/filemetas?dlink=1&web=1&clienttype=0&fsids=" +
                                 url_encode("[" + file_id + "]");
    HttpResponse meta = client_.send({meta_url, "GET", "", {{"User-Agent", kPanUa}, {"Cookie", cookie}}});
    if (!meta.error.empty()) return meta.error;
    std::string parse_error;
    Json json = Json::parse(meta.body, &parse_error);
    if (!parse_error.empty()) return parse_error;
    const int code = static_cast<int>(json.num("errno"));
    if (code == kErrnoNotLoggedIn) return signed_out();
    if (code != 0) return "没有拿到下载地址 errno=" + std::to_string(code);
    const Json* info = json.get("info");
    if (!info || info->type != Json::Type::array || info->array.empty()) return "没有拿到下载地址";
    const std::string dlink = info->array.front().str("dlink");
    if (dlink.empty()) return "下载地址为空";
    std::lock_guard<std::mutex> lock(mu_);
    dlinks_[file_id] = Dlink{dlink, "", now_seconds()};
    *url = dlink;
    return "";
  }

  void load_session_locked() {
    std::ifstream in(std::filesystem::u8path(config_.session_path));
    if (!in) return;
    std::stringstream buffer;
    buffer << in.rdbuf();
    Json json = Json::parse(buffer.str(), nullptr);
    session_.bduss = json.str("bduss");
    session_.stoken = json.str("stoken");
  }

  void save_session_locked() const {
    write_file_atomic(config_.session_path, "{\"bduss\":\"" + json_escape(session_.bduss) + "\",\"stoken\":\"" +
                                                json_escape(session_.stoken) + "\"}");
  }

  BaiduConfig config_;
  HttpClient client_;
  std::mutex mu_;
  Session session_;
  std::map<std::string, Dlink> dlinks_;
};

}  // namespace

int run_baidu_directory_self_test() {
  const std::string stage = "/盘游/pick-1234";
  const DriveEntry top{"9007199254740993", "pick-1234", stage, true};
  const DriveEntry child{"9007199254740994", "@pkg", stage + "/@pkg", true};
  for (const bool pkg : {false, true}) {
    const auto& dest = pkg ? child : top;
    for (const std::string mode : {"ok", "missing-id", "occupied", "denied", "wrong-id", "late", "list-error"}) {
      int creates = 0, reads = 0;
      const auto list = [&](const std::string& path, std::string* error) -> std::vector<DriveEntry> {
        if (path == "/盘游") {
          if (!creates && mode != "occupied") return {};
          if (mode == "late" && ++reads == 1) return {};
          if (mode == "list-error") *error = "读取失败";
          return {top};
        }
        if (pkg && path == stage && creates) return {child};
        *error = "列错目录";
        return {};
      };
      const auto create = [&](const std::string& path, std::string* id) -> std::string {
        ++creates;
        if (path != dest.path || mode == "denied") return "建目录失败";
        if (mode != "missing-id") *id = mode == "wrong-id" ? "123" : dest.file_id;
        return "";
      };
      std::string id;
      const auto error = prepare_item_directory(dest.path, id, list, create);
      const bool success = mode == "ok" || mode == "late" || mode == "missing-id";
      if (creates != (mode == "occupied" ? 0 : 1) || error.empty() != success || id != (success ? top.file_id : "")) {
        std::cerr << "百度单项转存建目录自测失败 " << dest.path << " " << mode << " " << error << "\n";
        return 1;
      }
    }
  }
  return 0;
}

std::unique_ptr<DrivePlugin> make_baidu_drive(BaiduConfig config) {
  return std::make_unique<BaiduDrive>(std::move(config));
}

}  // namespace panplay
