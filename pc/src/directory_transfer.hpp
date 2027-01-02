#pragma once

#include "panplay/drive.hpp"

#include <functional>

struct DirectoryItem;

// 仅复制选中的文件或文件夹。成功返回实际标题编号，失败返回空和原因。
// conflict 在读出实际编号后、移动到游戏库前检查安装状态、资源库及队列中的编号占用。
std::string transfer_directory_item(panplay::DrivePlugin& drive, const std::string& root,
                                    const std::string& surl, const std::string& pwd,
                                    const DirectoryItem& item, panplay::CancelToken& cancel,
                                    const std::function<std::string(const std::string&)>& conflict,
                                    std::string* error);

int run_directory_transfer_self_test();
