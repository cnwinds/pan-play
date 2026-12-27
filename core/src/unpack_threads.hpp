#pragma once

#include <chrono>

namespace panplay {

// UnRAR 每解一批数据（4 MB 压缩数据）前问：最多能用 most 个线程，这一批用几个。
// 主机上开着游戏时只用 2 个，把 CPU 让给游戏；装的中途开关游戏，两秒左右跟着变。
unsigned unpack_threads(unsigned most);

// 自测用：隔多久查一次有没有开着游戏，负数恢复平常的。
void set_unpack_threads_probe_interval_for_test(std::chrono::milliseconds interval);

}  // namespace panplay
