#pragma once

#include <cstddef>
#include <cstdint>

namespace panplay {

// 解压字典这种动辄几百 MB 到几 GB 的内存直接向系统要，释放时马上还给系统。
// PS5 的 libc 堆释放后不把内存还给系统：4 GB 字典用过一次就一直占着，主机上别的程序跟着缺内存；
// 下次再要 4 GB 也只能在堆的碎片里找，常常要不到。
// 要不到时返回 nullptr。
void* big_alloc(std::size_t size);
void big_free(void* address);

// big_alloc 来的块从 address 起 bytes 字节的内容不要了：整页交给系统丢掉，块仍然能用，
// 之后读到的是 0 或旧内容。返回丢掉了多少字节，走堆的小块不处理，返回 0。
std::size_t big_discard(void* address, std::size_t bytes);

// UnRAR 解非固实文件前调用：前面的文件在字典开头写过 used 字节，写得够多（被系统换到硬盘的可能大）时丢掉，
// 返回 true；写得少的那段多半还在内存里，留着，返回 false。
bool window_reuse(void* window, std::size_t used);

// 比字典大的文件会把窗口写满一圈再从头覆盖。放不进内存的那部分字典早被系统换到了硬盘，覆盖前系统会先一页页读回来，
// 白读一遍（ADR 0001「诊断日志」）。所以窗口比字典多留一段：写到哪，前面这么长一段里的旧内容离得都比字典远，
// 不会再被引用，覆盖前先交给系统丢掉。
// UnRAR 要窗口前问：字典 window 字节时另外多留多少字节，字典小、一直在内存里的不留，返回 0。
std::size_t window_slack(std::uint64_t window);
// 丢掉窗口里 [offset, offset + bytes) 的旧内容。
void window_discard(void* window, std::size_t offset, std::size_t bytes);
// 自测用：字典不小于 min_window 就多留 slack 字节，丢掉的内容先填成 0xDD，误丢了还要用的就会校验不过。slack 为 0 恢复平常的。
void set_window_slack_for_test(std::size_t min_window, std::size_t slack);

// 现在和最多同时占着多少字节、一共丢掉过多少字节，记日志用。
std::uint64_t big_memory_in_use();
std::uint64_t big_memory_peak();
std::uint64_t big_memory_discarded();

// 自测用：单次要的超过这么多字节就当作要不到，0 是不限制。
void set_big_memory_limit(std::size_t bytes);

}  // namespace panplay
