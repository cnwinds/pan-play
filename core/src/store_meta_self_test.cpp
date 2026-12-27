#include "panplay/store_meta.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include <zlib.h>

namespace panplay {
namespace {

int fail(const std::string& message) {
  std::cerr << "商店资料自检失败: " << message << "\n";
  return 1;
}

std::string env_script(const std::string& id, const std::string& json) {
  return "<script id=\"env:" + id + "\" type=\"application/json\">" + json + "</script>";
}

std::string sample_page(std::int64_t concept_id, const std::string& concept_name,
                        const std::string& image = "https://img.test/m.png") {
  const std::string key = "Concept:" + std::to_string(concept_id);
  return "<html><head><script id=\"wca-config\" type=\"application/json\">{\"env\":\"production\"}</script></head><body>" +
         env_script("a", "{\"args\":{},\"cache\":{\"" + key + "\":{\"id\":\"" + std::to_string(concept_id) +
                             "\",\"name\":\"" + concept_name +
                             "\",\"defaultProduct\":{\"__ref\":\"Product:HP0001-PPSA00001_00-X\"},\"media\":["
                             "{\"type\":\"IMAGE\",\"role\":\"SCREENSHOT\",\"url\":\"https://img.test/s.jpg\"},"
                             "{\"type\":\"IMAGE\",\"role\":\"MASTER\",\"url\":\"" + image + "\"}]}}}") +
         env_script("b", "{\"cache\":{\"" + key +
                             "\":{\"publisherName\":\"盘游工作室\",\"localizedGenres\":[{\"value\":\"动作\"},{\"value\":\"冒险\"}],"
                             "\"releaseDate\":{\"value\":\"2024-05-01T00:00:00Z\"},\"descriptions\":[{\"type\":\"SHORT\","
                             "\"value\":\"短简介\"},{\"type\":\"LONG\",\"value\":\"第一行<br>第二行 &amp; 更多\"}],"
                             "\"compatibilityNoticesByPlatform\":{\"Common\":[{\"type\":\"NO_OF_PLAYERS\",\"value\":\"2\"},"
                             "{\"type\":\"PS_PLUS_REQUIRED\",\"value\":\"true\"}]}},"
                             "\"Product:HP0001-PPSA00001_00-X\":{\"name\":\"测试游戏 (简体中文, 英语)\","
                             "\"starRating\":{\"averageRating\":4.53,\"totalRatingsCount\":1200,\"ratingsDistribution\":["
                             "{\"rating\":5,\"percentageRaw\":70},{\"rating\":4,\"percentageRaw\":20},{\"rating\":3,"
                             "\"percentageRaw\":5},{\"rating\":2,\"percentageRaw\":3},{\"rating\":1,\"percentageRaw\":2}]},"
                             "\"screenLanguages\":[\"en\",\"zh-Hans\"],\"spokenLanguages\":[\"en\",\"ja\"],\"platforms\":[\"PS5\"],"
                             "\"compatibilityNoticesByPlatform\":{\"Common\":[{\"type\":\"NO_OF_PLAYERS\",\"value\":\"4\"},"
                             "{\"type\":\"ONLINE_PLAY_MODE\",\"value\":\"OPTIONAL\"},{\"type\":\"IN_GAME_PURCHASES\","
                             "\"value\":\"OPTIONAL\"}]},\"storeDisplayClassification\":\"FULL_GAME\",\"edition\":{\"name\":"
                             "\"标准版\"}}}}") +
         "</body></html>";
}

std::string empty_page() { return env_script("x", "{\"cache\":{},\"translations\":{}}"); }

int check_names() {
  const std::pair<const char*, const char*> cases[] = {
      {"Ghost of Tsushima 导演剪辑版 (泰语, 日语, 韩语, 简体中文, 繁体中文, 英语)", "Ghost of Tsushima 导演剪辑版"},
      {"狂想樂園 (中韓文版)", "狂想樂園"},
      {"《失落之魂》", "失落之魂"},
      {"游戏（简体中文版）", "游戏"},
      {"Marvel's Spider-Man 2 (PS5)", "Marvel's Spider-Man 2 (PS5)"},
      {"  ASTRO BOT  ", "ASTRO BOT"},
  };
  for (const auto& [input, expected] : cases) {
    if (clean_store_name(input) != expected) return fail(std::string("名称清洗不对: ") + input + " -> " + clean_store_name(input));
  }
  return 0;
}

int check_parse() {
  const StoreMeta meta = parse_concept_page(sample_page(42, "《测试游戏》"), 42);
  if (!meta.found || meta.name != "测试游戏") return fail("没有取到概念名: " + meta.name);
  if (meta.cover_url != "https://img.test/m.png") return fail("封面应优先用 MASTER: " + meta.cover_url);
  if (meta.publisher != "盘游工作室" || meta.genres != "动作 / 冒险") return fail("发行商或类型不对");
  if (meta.release_date != "2024-05-01") return fail("发售日不对: " + meta.release_date);
  if (meta.description != "第一行\n第二行 & 更多") return fail("简介应优先用长简介并去掉标记: " + meta.description);
  if (meta.rating_count != 1200 || meta.rating < 4.52 || meta.rating > 4.54) return fail("评分不对");
  if (meta.rating_dist != std::vector<int>{70, 20, 5, 3, 2}) return fail("评分分布不对");
  if (!meta.has_cn_sub() || meta.has_cn_voice()) return fail("中文字幕或语音判断不对");
  if (meta.platforms != std::vector<std::string>{"PS5"}) return fail("平台不对");
  if (meta.players != 4) return fail("人数应以商品为准: " + std::to_string(meta.players));
  if (meta.online_play != "OPTIONAL" || !meta.ps_plus_required || !meta.in_game_purchases) return fail("联机与付费不对");
  if (meta.classification != "FULL_GAME" || meta.edition != "标准版") return fail("版本不对");
  if (meta.meta_ver != kStoreMetaVersion) return fail("解析结果应带当前版本号");

  const StoreMeta product_only = parse_concept_page(sample_page(42, ""), 42);
  if (product_only.name != "测试游戏") return fail("概念没有名称时应回退到默认商品名: " + product_only.name);
  if (parse_concept_page(empty_page(), 42).found) return fail("空页面不应算收录");
  if (parse_concept_page(sample_page(42, "x"), 43).found) return fail("别的概念不应算收录");
  return 0;
}

int check_cache() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("panplay-store-meta-test-" + std::to_string(std::rand()));
  std::filesystem::remove_all(dir);

  std::map<std::string, HttpResponse> routes;
  routes["https://store.playstation.com/zh-hans-hk/concept/1"] = {200, empty_page(), ""};
  routes["https://store.playstation.com/zh-hant-hk/concept/1"] = {200, sample_page(1, "測試遊戲"), ""};
  routes["https://img.test/m.png?w=440&fmt=jpg"] = {200, std::string("\xFF\xD8\xFF\xE0jpeg", 8), ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/2"] = {404, "", ""};
  routes["https://store.playstation.com/zh-hant-hk/concept/2"] = {200, empty_page(), ""};
  routes["https://store.playstation.com/en-us/concept/2"] = {200, empty_page(), ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/3"] = {403, "", ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/4"] = {200, sample_page(4, "封面挂了", "https://img.test/down.png"), ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/5"] = {200, sample_page(5, "处理中又刷新"), ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/6"] = {200, sample_page(6, "AVIF封面", "https://img.test/a.png"), ""};
  routes["https://img.test/a.png?w=440&fmt=jpg"] = {200, std::string("\0\0\0\x1C" "ftypavif\0\0\0\0", 16), ""};
  int requests = 0;
  StoreMetaCache* active = nullptr;
  bool refreshed_mid_flight = false;
  const HttpFetch fake = [&](const HttpRequest& request) {
    ++requests;
    if (active != nullptr && !refreshed_mid_flight && request.url.find("/concept/5") != std::string::npos) {
      refreshed_mid_flight = true;
      active->refresh(5);
    }
    const auto it = routes.find(request.url);
    if (it == routes.end()) return HttpResponse{0, "", "unexpected " + request.url};
    return it->second;
  };

  int result = 0;
  {
    StoreMetaCache cache(dir, fake, 0);
    StoreMeta meta;
    if (cache.lookup(1, &meta) != StoreMetaState::pending) result = fail("首次查询应排队");
    cache.lookup(2, nullptr);
    cache.lookup(3, nullptr);
    while (cache.run_once()) {
    }
    if (!result && cache.lookup(1, &meta) != StoreMetaState::ready) result = fail("补齐后应就绪");
    if (!result && (meta.locale != "zh-hant-hk" || meta.name != "測試遊戲")) result = fail("应回退到港服繁体: " + meta.locale);
    if (!result && !meta.has_cover) result = fail("封面没有落到本机");
    if (!result && cache.lookup(2, nullptr) != StoreMetaState::missing) result = fail("三个地区都没有时应记为未收录");
    if (!result && cache.lookup(3, nullptr) != StoreMetaState::offline) result = fail("商店拒绝时应稍后重试");

    if (!result) {
      cache.lookup(4, nullptr);
      while (cache.run_once()) {
      }
      const int before = requests;
      if (cache.lookup(4, &meta) != StoreMetaState::ready || meta.has_cover) result = fail("封面下载失败时资料仍应就绪");
      else if (cache.run_once() || requests != before) result = fail("封面失败后不应立刻反复重试");
    }
    if (!result) {
      const int before = requests;
      cache.refresh(1);
      if (cache.lookup(1, nullptr) != StoreMetaState::pending) result = fail("重新获取时应显示补齐中");
      while (cache.run_once()) {
      }
      if (!result && requests - before != 3) result = fail("重新获取应重抓页面和封面，实际请求 " + std::to_string(requests - before));
    }
    if (!result) {
      active = &cache;
      cache.lookup(5, nullptr);
      if (!cache.run_once() || !refreshed_mid_flight) result = fail("没有处理概念 5");
      else if (cache.lookup(5, nullptr) != StoreMetaState::pending) result = fail("处理中途的重新获取被吞掉了");
      while (cache.run_once()) {
      }
      active = nullptr;
      if (!result && cache.lookup(5, nullptr) != StoreMetaState::ready) result = fail("概念 5 最终应就绪");
    }
    if (!result) {
      cache.lookup(6, nullptr);
      while (cache.run_once()) {
      }
      if (cache.lookup(6, &meta) != StoreMetaState::ready || !meta.has_cover) result = fail("AVIF 封面应能落到本机");
    }
  }
  if (!result) {
    const int before = requests;
    StoreMetaCache reopened(dir, fake, 0);
    StoreMeta meta;
    if (reopened.lookup(1, &meta) != StoreMetaState::ready || meta.name != "測試遊戲" || !meta.has_cover) {
      result = fail("重开后没有读到缓存");
    } else if (reopened.lookup(2, nullptr) != StoreMetaState::missing) {
      result = fail("未收录记录没有持久化");
    } else if (reopened.lookup(3, nullptr) != StoreMetaState::pending) {
      result = fail("网络失败不应写进缓存");
    } else if (requests != before) {
      result = fail("命中缓存时不应联网");
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

// 旧版本缓存里的记录在后台补抓新字段：期间照常显示，不重下封面，抓不到时保留旧资料。
int check_upgrade() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("panplay-store-meta-upgrade-" + std::to_string(std::rand()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "covers");
  const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
  const auto entry = [&](const char* name) {
    return std::string("{\"found\":true,\"locale\":\"zh-hans-hk\",\"name\":\"") + name +
           "\",\"cover_url\":\"https://img.test/m.png\",\"publisher\":\"\",\"genres\":\"\",\"release_date\":\"\","
           "\"description\":\"旧简介\",\"fetched_at\":" + std::to_string(now) + "}";
  };
  {
    std::ofstream out(dir / "store-meta.json", std::ios::binary);
    out << "{\"version\":2,\"concepts\":{\"7\":" << entry("旧名七") << ",\"8\":" << entry("旧名八") << "}}";
    std::ofstream(dir / "covers" / "7.img", std::ios::binary) << "old";
    std::ofstream(dir / "covers" / "8.img", std::ios::binary) << "old";
  }

  std::map<std::string, HttpResponse> routes;
  routes["https://store.playstation.com/zh-hans-hk/concept/7"] = {200, sample_page(7, "新名七"), ""};
  for (const char* locale : {"zh-hans-hk", "zh-hant-hk", "en-us"}) {
    routes[std::string("https://store.playstation.com/") + locale + "/concept/8"] = {200, empty_page(), ""};
  }
  std::vector<std::string> requested;
  const HttpFetch fake = [&](const HttpRequest& request) {
    requested.push_back(request.url);
    const auto it = routes.find(request.url);
    if (it == routes.end()) return HttpResponse{0, "", "unexpected " + request.url};
    return it->second;
  };

  int result = 0;
  {
    StoreMetaCache cache(dir, fake, 0);
    StoreMeta meta;
    if (cache.lookup(7, &meta) != StoreMetaState::ready || meta.name != "旧名七") result = fail("补抓期间应照常显示旧资料");
    cache.lookup(8, nullptr);
    while (cache.run_once()) {
    }
    if (!result && (cache.lookup(7, &meta) != StoreMetaState::ready || meta.rating_count != 1200 || !meta.has_cover)) {
      result = fail("补抓后应有评分且保留封面");
    }
    if (!result) {
      for (const auto& url : requested) {
        if (url.find("img.test") != std::string::npos) result = fail("补抓不应重下封面");
      }
    }
    if (!result && (cache.lookup(8, &meta) != StoreMetaState::ready || meta.name != "旧名八" ||
                    meta.meta_ver != kStoreMetaVersion)) {
      result = fail("补抓没取到时应保留旧资料");
    }
    const std::size_t before = requested.size();
    if (!result && (cache.run_once() || requested.size() != before)) result = fail("补抓过的不应再抓");
  }
  if (!result) {
    StoreMetaCache reopened(dir, fake, 0);
    StoreMeta meta;
    reopened.lookup(7, &meta);
    if (meta.rating_dist != std::vector<int>{70, 20, 5, 3, 2} || meta.screen_langs.size() != 2 || meta.players != 4 ||
        meta.edition != "标准版" || !meta.ps_plus_required) {
      result = fail("新字段没有持久化");
    } else if (reopened.run_once()) {
      result = fail("重开后不应再补抓");
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

// 早先缓存的 AVIF、WebP 封面 PS5 显示不了，重开后只重下封面，换成 JPEG。
int check_legacy_cover() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("panplay-store-meta-cover-" + std::to_string(std::rand()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "covers");
  const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
  const auto entry = [&](const char* image) {
    return std::string("{\"found\":true,\"locale\":\"zh-hans-hk\",\"name\":\"旧封面\",\"cover_url\":\"") + image +
           "\",\"meta_ver\":" + std::to_string(kStoreMetaVersion) + ",\"fetched_at\":" + std::to_string(now) + "}";
  };
  {
    std::ofstream out(dir / "store-meta.json", std::ios::binary);
    out << "{\"version\":3,\"concepts\":{\"9\":" << entry("https://img.test/avif.jpg") << ",\"10\":"
        << entry("https://img.test/webp.png") << ",\"11\":" << entry("https://img.test/ok.jpg") << "}}";
    std::ofstream(dir / "covers" / "9.img", std::ios::binary) << std::string("\0\0\0\x1C" "ftypavif\0\0\0\0", 16);
    std::ofstream(dir / "covers" / "10.img", std::ios::binary) << std::string("RIFF\0\0\0\0WEBPVP8 ", 16);
    std::ofstream(dir / "covers" / "11.img", std::ios::binary) << std::string("\xFF\xD8\xFF\xE0jpeg", 8);
  }

  const std::string jpeg("\xFF\xD8\xFF\xE0new", 7);
  std::vector<std::string> requested;
  const HttpFetch fake = [&](const HttpRequest& request) {
    requested.push_back(request.url);
    if (request.url.find("img.test/avif.jpg?w=440&fmt=jpg") != std::string::npos ||
        request.url.find("img.test/webp.png?w=440&fmt=jpg") != std::string::npos) {
      return HttpResponse{200, jpeg, ""};
    }
    return HttpResponse{0, "", "unexpected " + request.url};
  };

  int result = 0;
  {
    StoreMetaCache cache(dir, fake, 0);
    StoreMeta meta;
    if (cache.lookup(9, &meta) != StoreMetaState::pending || meta.name != "旧封面") {
      result = fail("换封面期间应照常显示资料，并让页面等封面");
    }
    cache.lookup(10, nullptr);
    cache.lookup(11, nullptr);
    while (cache.run_once()) {
    }
    if (!result && requested.size() != 2) result = fail("应只重下两张旧格式封面，实际请求 " + std::to_string(requested.size()));
    for (const char* id : {"9", "10"}) {
      std::ifstream in(dir / "covers" / (std::string(id) + ".img"), std::ios::binary);
      const std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
      if (!result && bytes != jpeg) result = fail(std::string("封面 ") + id + " 没有换成 JPEG");
    }
    if (!result && (cache.lookup(9, &meta) != StoreMetaState::ready || !meta.has_cover)) result = fail("换完应有封面");
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

std::string gzip_text(const std::string& text) {
  z_stream stream{};
  deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
  std::string out(deflateBound(&stream, static_cast<uLong>(text.size())), '\0');
  stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(text.data()));
  stream.avail_in = static_cast<uInt>(text.size());
  stream.next_out = reinterpret_cast<Bytef*>(out.data());
  stream.avail_out = static_cast<uInt>(out.size());
  deflate(&stream, Z_FINISH);
  out.resize(stream.total_out);
  deflateEnd(&stream);
  return out;
}

// 概念页要 gzip 并能解开；连接中途断掉时重试，连着断三次才算取不到。
int check_page_transfer() {
  int requests = 0;
  bool asked_gzip = false;
  const HttpFetch gzipped = [&](const HttpRequest& request) {
    ++requests;
    for (const auto& [name, value] : request.headers) asked_gzip = asked_gzip || (name == "Accept-Encoding" && value == "gzip");
    return HttpResponse{200, gzip_text(sample_page(12, "压缩页面")), ""};
  };
  StoreMeta meta;
  std::string error;
  if (!fetch_store_meta(12, gzipped, &meta, &error) || meta.name != "压缩页面") return fail("gzip 页面没解开: " + error);
  if (!asked_gzip) return fail("概念页应要 gzip");

  requests = 0;
  const HttpFetch flaky = [&](const HttpRequest&) {
    return ++requests < 3 ? HttpResponse{0, "", "下载连接中断"} : HttpResponse{200, sample_page(13, "断了两次"), ""};
  };
  if (!fetch_store_meta(13, flaky, &meta, &error) || meta.name != "断了两次" || requests != 3) {
    return fail("连接中途断掉应重试，实际请求 " + std::to_string(requests));
  }

  requests = 0;
  const HttpFetch down = [&](const HttpRequest&) {
    ++requests;
    return HttpResponse{0, "", "下载连接中断"};
  };
  error.clear();
  if (fetch_store_meta(14, down, &meta, &error) || error.empty() || requests != 3) {
    return fail("连着断三次应算取不到，实际请求 " + std::to_string(requests));
  }
  return 0;
}

// 页面来要还没下好的封面时插到队头先抓；商店没收录或正在退避时不白跑。
int check_request_cover() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("panplay-store-meta-priority-" + std::to_string(std::rand()));
  std::filesystem::remove_all(dir);

  const std::string jpeg("\xFF\xD8\xFF\xE0jpeg", 8);
  std::map<std::string, HttpResponse> routes;
  routes["https://store.playstation.com/zh-hans-hk/concept/20"] = {200, sample_page(20, "先排的", "https://img.test/20.png"), ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/21"] = {200, sample_page(21, "插队的", "https://img.test/21.png"), ""};
  routes["https://store.playstation.com/zh-hans-hk/concept/22"] = {403, "", ""};
  for (const char* locale : {"zh-hans-hk", "zh-hant-hk", "en-us"}) {
    routes[std::string("https://store.playstation.com/") + locale + "/concept/23"] = {200, empty_page(), ""};
  }
  routes["https://store.playstation.com/zh-hans-hk/concept/24"] = {200, sample_page(24, "直接要的", "https://img.test/24.png"), ""};
  routes["https://img.test/20.png?w=440&fmt=jpg"] = {200, jpeg, ""};
  routes["https://img.test/21.png?w=440&fmt=jpg"] = {200, jpeg, ""};
  routes["https://img.test/24.png?w=440&fmt=jpg"] = {200, jpeg, ""};
  std::vector<std::string> requested;
  const HttpFetch fake = [&](const HttpRequest& request) {
    requested.push_back(request.url);
    const auto it = routes.find(request.url);
    if (it == routes.end()) return HttpResponse{0, "", "unexpected " + request.url};
    return it->second;
  };

  int result = 0;
  StoreMetaCache cache(dir, fake, 0);
  cache.lookup(20, nullptr);
  cache.lookup(21, nullptr);
  cache.request_cover(21);
  if (!cache.run_once() || requested.empty() || requested[0].find("/concept/21") == std::string::npos) {
    result = fail("页面在等的封面应插到队头先抓: " + (requested.empty() ? "" : requested[0]));
  }
  while (cache.run_once()) {
  }
  StoreMeta meta;
  if (!result && (cache.lookup(21, &meta) != StoreMetaState::ready || !meta.has_cover || meta.name != "插队的")) {
    result = fail("插队的封面没有下好");
  }
  if (!result && (cache.lookup(20, &meta) != StoreMetaState::ready || !meta.has_cover)) {
    result = fail("先排的封面没有下好");
  }
  // 资料还在、只是本机封面文件没了：请求封面只重下封面，不再抓整个商店页。
  if (!result) {
    std::error_code ec;
    std::filesystem::remove(cache.cover_file(21), ec);
    requested.clear();
    cache.request_cover(21);
    if (!cache.run_once() || requested.size() != 1 || requested[0].find("img.test/21.png") == std::string::npos) {
      result = fail("缺封面时应只重下封面，实际请求 " + std::to_string(requested.size()));
    } else if (cache.lookup(21, &meta) != StoreMetaState::ready || !meta.has_cover) {
      result = fail("重下的封面没有落盘");
    }
  }
  // 没查过的 concept 直接来要封面也能抓。
  if (!result) {
    requested.clear();
    cache.request_cover(24);
    if (!cache.run_once() || cache.lookup(24, &meta) != StoreMetaState::ready || !meta.has_cover) {
      result = fail("直接请求的封面没有抓");
    }
  }
  // 正在退避（商店拒绝）的、商店明确没收录的，不因为页面要封面就立刻重抓。
  if (!result) {
    cache.lookup(22, nullptr);
    while (cache.run_once()) {
    }
    if (cache.lookup(22, nullptr) != StoreMetaState::offline) {
      result = fail("商店拒绝后应进入退避");
    } else {
      requested.clear();
      cache.request_cover(22);
      if (cache.run_once() || !requested.empty()) result = fail("退避期间请求封面不应马上重抓");
    }
  }
  if (!result) {
    cache.lookup(23, nullptr);
    while (cache.run_once()) {
    }
    if (cache.lookup(23, nullptr) != StoreMetaState::missing) {
      result = fail("三个地区都没有时应记为未收录");
    } else {
      requested.clear();
      cache.request_cover(23);
      if (cache.run_once() || !requested.empty()) result = fail("商店没收录的不应再去抓封面");
    }
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

// 图床连不上时：先向商店要图，商店没有再下原图；早先缓存里没有商品编号的先补查。本机已有的封面不被替换。
int check_cover_fallback() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("panplay-store-meta-fallback-" + std::to_string(std::rand()));
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir / "covers");
  const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch()).count();
  {
    std::ofstream out(dir / "store-meta.json", std::ios::binary);
    out << "{\"version\":3,\"concepts\":{\"42\":{\"found\":true,\"locale\":\"zh-hans-hk\",\"name\":\"旧缓存\",\"cover_url\":"
           "\"https://image.api.playstation.com/vulcan/ap/rnd/42.png\",\"meta_ver\":"
        << kStoreMetaVersion << ",\"fetched_at\":" << now << "}}}";
  }
  const std::string host = "https://image.api.playstation.com/vulcan/ap/rnd/";
  const std::string store_image =
      "https://store.playstation.com/store/api/chihiro/00_09_000/container/HK/zh/19/HP0001-PPSA00001_00-X/image?w=440&h=440";
  const std::string from_store("\xFF\xD8\xFF\xE0store", 9);
  const std::string original("\x89PNG original", 13);
  bool store_has_image = true;
  std::vector<std::string> requested;
  const HttpFetch fake = [&](const HttpRequest& request) {
    requested.push_back(request.url);
    for (const int id : {40, 41, 42}) {
      const std::string text = std::to_string(id);
      if (request.url == "https://store.playstation.com/zh-hans-hk/concept/" + text) {
        return HttpResponse{200, sample_page(id, "图床坏了" + text, host + text + ".png"), ""};
      }
      if (request.url == "https://vulcan.dl.playstation.net/ap/rnd/" + text + ".png") return HttpResponse{200, original, ""};
    }
    if (request.url == store_image) {
      return store_has_image ? HttpResponse{200, from_store, ""} : HttpResponse{404, "{\"codes\":[]}", ""};
    }
    return HttpResponse{0, "", "证书校验失败: image.api.playstation.com"};
  };
  const auto saved = [&](const StoreMetaCache& cache, std::int64_t id) {
    std::ifstream in(cache.cover_file(id), std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  };

  int result = 0;
  {
    StoreMetaCache cache(dir, fake, 0);
    StoreMeta meta;
    const auto run = [&](std::int64_t id) {
      cache.lookup(id, nullptr);
      while (cache.run_once()) {
      }
      return cache.lookup(id, &meta) == StoreMetaState::ready && meta.has_cover;
    };
    if (!run(40) || saved(cache, 40) != from_store) result = fail("图床连不上时应向商店要封面");
    if (!result && meta.product_id != "HP0001-PPSA00001_00-X") result = fail("没有取到默认商品编号: " + meta.product_id);
    if (!result && (!run(42) || saved(cache, 42) != from_store)) result = fail("早先的缓存没有商品编号时应补查后再取封面");
    store_has_image = false;
    if (!result && (!run(41) || saved(cache, 41) != original)) result = fail("商店也没有时应下原图");
    if (!result) {
      requested.clear();
      cache.refresh(40);
      while (cache.run_once()) {
      }
      if (saved(cache, 40) != from_store || requested.size() != 2) result = fail("图床连不上时不该动本机已有的封面");
    }
  }
  if (!result) {
    StoreMetaCache reopened(dir, fake, 0);
    StoreMeta meta;
    reopened.lookup(41, &meta);
    if (meta.product_id != "HP0001-PPSA00001_00-X") result = fail("商品编号没有持久化");
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

// 后台同时抓多款：和盘架一样几个线程一起抓，不然整个游戏库要排很久。
int check_workers() {
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() / ("panplay-store-meta-workers-" + std::to_string(std::rand()));
  std::filesystem::remove_all(dir);

  const std::string jpeg("\xFF\xD8\xFF\xE0jpeg", 8);
  std::mutex gate_mu;
  std::condition_variable gate_cv;
  int arrived = 0;
  const HttpFetch fake = [&](const HttpRequest& request) {
    const bool first = request.url.find("/concept/30") != std::string::npos;
    const bool second = request.url.find("/concept/31") != std::string::npos;
    if (first || second) {
      std::unique_lock<std::mutex> lock(gate_mu);
      ++arrived;
      gate_cv.notify_all();
      // 只有一个线程时等满 5 秒超时，后面的检查会发现没同时抓。
      gate_cv.wait_for(lock, std::chrono::seconds(5), [&] { return arrived >= 2; });
      return HttpResponse{200, sample_page(first ? 30 : 31, first ? "并发甲" : "并发乙",
                                           first ? "https://img.test/30.png" : "https://img.test/31.png"),
                          ""};
    }
    if (request.url.find("img.test/") != std::string::npos) return HttpResponse{200, jpeg, ""};
    return HttpResponse{0, "", "unexpected " + request.url};
  };

  int result = 0;
  {
    StoreMetaCache cache(dir, fake, 0);
    cache.lookup(30, nullptr);
    cache.lookup(31, nullptr);
    cache.start();
    StoreMeta a;
    StoreMeta b;
    bool ready = false;
    for (int i = 0; i < 300 && !ready; ++i) {
      ready = cache.lookup(30, &a) == StoreMetaState::ready && a.name == "并发甲" && a.has_cover &&
              cache.lookup(31, &b) == StoreMetaState::ready && b.name == "并发乙" && b.has_cover;
      if (!ready) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!ready) result = fail("后台没有同时抓这两款");
  }
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  return result;
}

}  // namespace

int run_store_meta_self_test() {
  if (const int code = check_names()) return code;
  if (const int code = check_parse()) return code;
  if (const int code = check_page_transfer()) return code;
  if (const int code = check_cache()) return code;
  if (const int code = check_upgrade()) return code;
  if (const int code = check_legacy_cover()) return code;
  if (const int code = check_request_cover()) return code;
  if (const int code = check_cover_fallback()) return code;
  return check_workers();
}

}  // namespace panplay
