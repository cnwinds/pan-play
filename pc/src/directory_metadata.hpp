#pragma once

#include "panplay/drive.hpp"

// 只读转存出的单项。失败返回空字符串并设置 error，不按文件名或目录名猜编号。
std::string directory_title_id(panplay::DrivePlugin& drive, const panplay::DriveEntry& entry,
                               const std::string& format, std::string* error);

int run_directory_metadata_self_test();
