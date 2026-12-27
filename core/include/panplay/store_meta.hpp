#pragma once

#include "panplay/http.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace panplay {

// 商店资料解析出的字段集合每变一次加一，缓存里旧版本的记录会在后台重抓补全，封面不重下。
constexpr int kStoreMetaVersion = 3;

struct StoreMeta {
  std::int64_t concept_id = 0;
  bool found = false;
  bool has_cover = false;
  std::string locale;
  std::string name;
  std::string cover_url;
  std::string product_id;  // 默认商品，如 UP4664-PPSA16634_00-SATISFACTORYGAME；早先缓存的记录里没有
  std::string publisher;
  std::string genres;
  std::string release_date;
  std::string description;
  // 商店评分，rating_count 为 0 表示没人评过；rating_dist 依次是 5 星到 1 星的百分比。
  double rating = 0;
  std::int64_t rating_count = 0;
  std::vector<int> rating_dist;
  // 语言代码，如 zh-Hans、en。
  std::vector<std::string> screen_langs;
  std::vector<std::string> spoken_langs;
  std::vector<std::string> platforms;
  int players = 0;
  std::string online_play;  // REQUIRED / OPTIONAL / 空
  bool ps_plus_required = false;
  bool in_game_purchases = false;
  std::string classification;  // FULL_GAME、GAME_BUNDLE、PREMIUM_EDITION…
  std::string edition;
  int meta_ver = 0;
  std::int64_t fetched_at = 0;

  bool has_cn_sub() const;
  bool has_cn_voice() const;
};

enum class StoreMetaState { pending, ready, missing, offline };

const char* store_meta_state_name(StoreMetaState state);

using HttpFetch = std::function<HttpResponse(const HttpRequest&)>;

std::string clean_store_name(const std::string& name);
StoreMeta parse_concept_page(const std::string& html, std::int64_t concept_id);
// 商店域名下这个商品的封面（440 像素的 JPEG），图床连不上时用。商品编号认不出时为空。
std::string store_image_url(const std::string& product_id);

// 依次试港服简体、港服繁体、美服。网络失败或被拒时返回 false，没收录时返回 true 且 found 为 false。
// 连接中途断掉的页面隔 retry_wait（第二次再加倍）重试，三次都断才算失败。
bool fetch_store_meta(std::int64_t concept_id, const HttpFetch& fetch, StoreMeta* out, std::string* error,
                      const std::function<void()>& before_request = {},
                      std::chrono::milliseconds retry_wait = std::chrono::milliseconds(0));

class StoreMetaCache {
 public:
  explicit StoreMetaCache(std::filesystem::path dir, HttpFetch fetch = http_send, int min_interval_ms = 1000);
  ~StoreMetaCache();

  void start();
  StoreMetaState lookup(std::int64_t concept_id, StoreMeta* out);
  void refresh(std::int64_t concept_id);
  // 页面正在等这张封面：还没排上的插到队头先抓，和盘架一样让看得见的游戏先出图。
  void request_cover(std::int64_t concept_id);
  std::filesystem::path cover_file(std::int64_t concept_id) const;
  bool run_once();

 private:
  void enqueue_locked(std::int64_t concept_id);
  void prioritize_locked(std::int64_t concept_id);
  bool has_ready_locked() const;
  void process(std::int64_t concept_id);
  std::string cover_from_store(StoreMeta* meta, std::string* why);
  void throttle();
  void load();
  void save_locked();
  void worker_loop();

  std::filesystem::path dir_;
  HttpFetch fetch_;
  int min_interval_ms_;
  // 每个抓取线程各自记上次请求的时刻，几个线程同时抓也各自隔开 min_interval_ms。
  std::mutex throttle_mu_;
  std::map<std::thread::id, std::chrono::steady_clock::time_point> last_request_;

  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::map<std::int64_t, StoreMeta> entries_;
  std::map<std::int64_t, std::chrono::steady_clock::time_point> retry_after_;
  std::deque<std::int64_t> queue_;
  std::set<std::int64_t> queued_;
  std::set<std::int64_t> in_flight_;
  std::set<std::int64_t> forced_;
  std::set<std::int64_t> forced_running_;
  bool stop_ = false;
  std::vector<std::thread> workers_;
};

int run_store_meta_self_test();
int run_store_meta_cli(const std::string& concept_id);

}  // namespace panplay
