#pragma once

#include "panplay/drive.hpp"

#include <functional>

struct DirectoryItem;

// 检查包内实际编号是否可以安装。资源库另有同编号游戏时，设置 isolated 分开存放网盘副本。
using DirectoryCheck = std::function<std::string(const std::string& serial, bool& isolated)>;

// 仅复制选中的文件或文件夹。成功返回实际游戏目录名，失败返回空和原因。
std::string transfer_directory_item(panplay::DrivePlugin& drive, const std::string& root,
                                    const std::string& surl, const std::string& pwd,
                                    const DirectoryItem& item, panplay::CancelToken& cancel,
                                    const DirectoryCheck& check, std::string* error);

int run_directory_transfer_self_test();
