// 逐项核验一个提交，并给出每个 Scan 可信的帧数。
#pragma once
#include "reader.hpp"

namespace uss {

struct Report {
    bool passed = false;
    std::string json;
};

Report verify_file(const std::string &path, uss_open_intent intent, bool structure_only);

// 核对目录全树、全部定义和各数据块头段；任何不符即抛出。
void check_structure(Reader &reader);

// 为没有写者的未封存文件补上带失败标记的封存；已封存的文件只重写头部、补齐备用槽。
void repair_seal(const std::string &path, i32 failure_code);

} // namespace uss
