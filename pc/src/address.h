#pragma once

#include <string>

// bind アドレスの判定。OS 依存のヘッダは使わない（テストから単体で呼べるようにする）

namespace qvdp {

// address が IPv4 のループバック（127.0.0.0/8）か。
// 10 進 4 組（各 1〜3 桁、0〜255）だけを解釈し、それ以外の書き方は false を返す。
// false は「外に出ている可能性がある」側に倒れるので、警告を出し損ねることはない
bool IsLoopbackAddress(const std::string& address);

}  // namespace qvdp
