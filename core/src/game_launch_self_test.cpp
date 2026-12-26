#include "panplay/game_launch.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <vector>

namespace panplay {
namespace {

namespace fs = std::filesystem;

int fail(const std::string& message) {
  std::cerr << "游戏启动自检失败: " << message << "\n";
  return 1;
}

int check_pick_fakelib(const fs::path& root) {
  const fs::path game = root / "game";
  fs::create_directories(game);
  if (!pick_fakelib(game).empty()) return fail("没有 fakelib 时应为空");
  fs::create_directories(game / "fakelib");
  if (pick_fakelib(game) != "fakelib") return fail("应找到 fakelib");
  fs::create_directories(game / "fakelib2");
  if (pick_fakelib(game) != "fakelib2") return fail("fakelib2 应优先");
  return 0;
}

int check_sandbox(const fs::path& root) {
  const fs::path sandbox = root / "sandbox";
  fs::create_directories(sandbox);
  std::string error;
  if (!sandbox_lib_dir(sandbox, "PPSA01234", &error).empty() || error.empty()) return fail("没有沙盒时应报错");

  // 别的游戏、没有 app0 的旧沙盒、名字不对的都不算。
  fs::create_directories(sandbox / "PPSA09999_000" / "app0");
  fs::create_directories(sandbox / "PPSA09999_000" / "aBcD" / "common" / "lib");
  fs::create_directories(sandbox / "PPSA01234_005" / "xYz" / "common" / "lib");
  fs::create_directories(sandbox / "PPSA01234_x" / "app0");
  error.clear();
  if (!sandbox_lib_dir(sandbox, "PPSA01234", &error).empty()) return fail("没有 app0 的沙盒不该用");

  fs::create_directories(sandbox / "PPSA01234_000" / "app0");
  error.clear();
  if (!sandbox_lib_dir(sandbox, "PPSA01234", &error).empty() || error.find("common/lib") == std::string::npos) {
    return fail("沙盒里没有 common/lib 时应说明: " + error);
  }
  fs::create_directories(sandbox / "PPSA01234_000" / "Rnd01" / "common" / "lib");
  const fs::path first = sandbox / "PPSA01234_000" / "Rnd01" / "common" / "lib";
  if (sandbox_lib_dir(sandbox, "PPSA01234", &error) != first.u8string()) return fail("没找到沙盒的系统库目录");

  fs::create_directories(sandbox / "PPSA01234_001" / "app0");
  fs::create_directories(sandbox / "PPSA01234_001" / "Rnd02" / "common" / "lib");
  const fs::path second = sandbox / "PPSA01234_001" / "Rnd02" / "common" / "lib";
  if (sandbox_lib_dir(sandbox, "PPSA01234", &error) != second.u8string()) return fail("几个沙盒时应取编号最大的");
  return 0;
}

void touch(const fs::path& path) {
  fs::create_directories(path.parent_path());
  std::ofstream(path, std::ios::binary) << "x";
}

int check_backport_dir(const fs::path& root) {
  const fs::path backports = root / "backports";
  if (!find_backport_dir(backports, "PPSA01234").empty()) return fail("没有 backports 目录时应为空");
  fs::create_directories(backports / "PPSA09999");
  touch(backports / "PPSA01234.txt");
  if (!find_backport_dir(backports, "PPSA01234").empty()) return fail("别的游戏、同名文件不该算");
  fs::create_directories(backports / "PPSA01234-v1.05");
  fs::create_directories(backports / "PPSA01234 FW4");
  if (find_backport_dir(backports, "PPSA01234").filename() != "PPSA01234 FW4") return fail("几个时应取名字最小的");
  fs::create_directories(backports / "PPSA01234");
  if (find_backport_dir(backports, "PPSA01234").filename() != "PPSA01234") return fail("名字正好是 Title ID 的应优先");
  return 0;
}

int check_redirect_plan(const fs::path& root) {
  const fs::path backport = root / "bp";
  const fs::path app0 = root / "app0";
  touch(app0 / "eboot.bin");
  fs::create_directories(app0 / "sce_module");
  fs::create_directories(app0 / "sub");
  touch(backport / "eboot.bin");
  touch(backport / "fakelib" / "libc.prx");
  touch(backport / "fakelib2" / "libc.prx");
  touch(backport / "sce_module" / "libfoo.prx");
  touch(backport / "newdir" / "a.bin");
  touch(backport / "sub" / "fakelib" / "x.prx");
  fs::create_directories(backport / "sub" / "empty");

  std::vector<BackportRedirect> plan;
  if (auto error = plan_backport_redirects(backport, app0, &plan); !error.empty()) return fail("排重定向出错: " + error);
  std::string got;
  for (const auto& r : plan) {
    got += fs::u8path(r.to).lexically_relative(app0).generic_u8string() + (r.whole_dir ? "/*" : "") + "|";
    if (fs::u8path(r.from).lexically_relative(backport) != fs::u8path(r.to).lexically_relative(app0)) {
      return fail("重定向的来源和去处对不上: " + r.from + " -> " + r.to);
    }
  }
  if (got != "eboot.bin|newdir/*|sce_module/libfoo.prx|sub/empty/*|sub/fakelib/*|") {
    return fail("重定向不对（根上的 fakelib 不算、没有的目录整个放、有的目录往里走）: " + got);
  }

  touch(app0 / "clash");
  touch(backport / "clash" / "y.bin");
  if (plan_backport_redirects(backport, app0, &plan).empty() || !plan.empty()) return fail("游戏里是文件、backport 里是目录时应报错");
  fs::remove_all(backport / "clash");

  for (std::size_t i = 0; i < kMaxBackportRedirects; ++i) touch(backport / "sce_module" / ("m" + std::to_string(i) + ".prx"));
  if (plan_backport_redirects(backport, app0, &plan).find("256") == std::string::npos || !plan.empty()) {
    return fail("超过 256 条时应报错");
  }
  return 0;
}

int check_homebrew_param() {
  const auto param = [](const std::string& sdk, const std::string& required) {
    return "{\"titleId\":\"PPSA01234\",\"requiredSystemSoftwareVersion\":\"" + required + "\",\"sdkVersion\":\"" + sdk + "\"}";
  };
  const std::string zero = "0x0000000000000000";
  if (!homebrew_param(param(zero, zero))) return fail("两个版本都是 0 的是移植、自制游戏");
  if (homebrew_param(param("0x1200000000000000", "0x1200000000000000"))) return fail("正式游戏不该算移植游戏");
  if (homebrew_param(param("0x0100000000000000", "0x0720000000000000"))) return fail("降级过 SDK 版本的正式游戏不该算");
  if (homebrew_param(param(zero, "0x0403000000000000"))) return fail("只有 SDK 版本是 0 的不该算");
  if (homebrew_param(param("", "")) || homebrew_param(param("0x", zero))) return fail("没写版本的不该算");
  if (homebrew_param("{\"sdkVersion\":\"" + zero + "\"}")) return fail("缺一个版本的不该算");
  if (homebrew_param("") || homebrew_param("{坏的")) return fail("读不懂的 param.json 不该算");
  return 0;
}

int check_tracker() {
  LaunchTracker tracker;
  if (tracker.last("PPSA01234")) return fail("还没启动过时不该有记录");

  // 进程起来后挂上 fakelib，几秒后退出。
  tracker.exec("PPSA01234", 77, 1000);
  tracker.fakelib(77, "fakelib", "panplay", "", 40);
  auto report = tracker.last("PPSA01234");
  if (!report || report->pid != 77 || report->at != 1000) return fail("进程执行没记上");
  if (report->fakelib != "fakelib" || report->mount_ms != 40 || !report->fakelib_error.empty()) return fail("fakelib 结果没记上");
  tracker.exited(77, 7000);
  report = tracker.last("PPSA01234");
  if (!report || report->exited_at != 7000) return fail("退出时间没记上");

  // 退出后马上换新进程：同一次启动，fakelib 结果等新进程重新报。
  tracker.exec("PPSA01234", 78, 9000);
  report = tracker.last("PPSA01234");
  if (!report || report->pid != 78 || report->exited_at != 0 || report->at != 1000 || !report->fakelib.empty()) {
    return fail("退出后马上又执行应算同一次启动");
  }
  tracker.exited(77, 9100);
  report = tracker.last("PPSA01234");
  if (!report || report->exited_at != 0) return fail("旧进程迟到的退出不该算到新进程上");
  tracker.exec("PPSA01234", 78, 9200);
  if (tracker.last("PPSA01234")->at != 1000) return fail("同一进程重复执行不该重开一次");
  tracker.exited(78, 60000);

  // 隔了很久再启动：新的一次。
  tracker.exec("PPSA01234", 90, 200000);
  report = tracker.last("PPSA01234");
  if (!report || report->at != 200000 || report->exited_at != 0) return fail("隔很久再启动应是新的一次");
  tracker.fakelib(90, "fakelib2", "panplay", "mount: Operation not permitted", 12);
  report = tracker.last("PPSA01234");
  if (!report || report->fakelib_error.empty() || report->mount_ms != -1) return fail("挂载失败时不该有用时");

  tracker.redirected(90, 12, "");
  report = tracker.last("PPSA01234");
  if (!report || report->redirects != 12 || !report->redirect_error.empty()) return fail("重定向条数没记上");

  const std::string json = launch_report_json(*report);
  if (json.find("\"pid\":90") == std::string::npos || json.find("\"fakelib\":\"fakelib2\"") == std::string::npos ||
      json.find("\"redirects\":12") == std::string::npos) {
    return fail("JSON 不对: " + json);
  }
  tracker.exited(90, 300000);
  tracker.exec("PPSA01234", 91, 302000);
  report = tracker.last("PPSA01234");
  if (!report || report->redirects != -1) return fail("新进程的重定向结果要重新报");
  tracker.redirected(91, 3, "ioctl: Operation not permitted");
  if (tracker.last("PPSA01234")->redirects != -1) return fail("重定向失败时不该有条数");

  tracker.data_failed(91, "nmount: Operation not permitted");
  report = tracker.last("PPSA01234");
  if (!report || launch_report_json(*report).find("\"data_error\":\"nmount: Operation not permitted\"") == std::string::npos) {
    return fail("/data 没挂上的原因没记上");
  }
  tracker.exited(91, 303000);
  tracker.exec("PPSA01234", 92, 304000);
  if (!tracker.last("PPSA01234")->data_error.empty()) return fail("新进程的 /data 结果要重新报");
  return 0;
}

}  // namespace

int run_game_launch_self_test() {
  const fs::path root = fs::temp_directory_path() / ("panplay-game-launch-" + std::to_string(std::rand()));
  std::error_code ec;
  fs::remove_all(root, ec);
  int result = check_pick_fakelib(root);
  if (!result) result = check_sandbox(root);
  if (!result) result = check_backport_dir(root);
  if (!result) result = check_redirect_plan(root);
  if (!result) result = check_homebrew_param();
  if (!result) result = check_tracker();
  fs::remove_all(root, ec);
  return result;
}

}  // namespace panplay
