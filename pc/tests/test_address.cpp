// bind アドレスがループバックかどうかの判定を確認する（外向き bind の警告に使う）
#undef NDEBUG
#include <cassert>
#include <cstdio>

#include "address.h"

using namespace qvdp;

namespace {

void TestLoopback() {
    assert(IsLoopbackAddress("127.0.0.1"));
    assert(IsLoopbackAddress("127.255.255.254"));
    assert(IsLoopbackAddress("127.0.0.0"));
}

void TestNotLoopback() {
    // すべてのインターフェースと、127/8 のすぐ外側
    assert(!IsLoopbackAddress("0.0.0.0"));
    assert(!IsLoopbackAddress("128.0.0.1"));
    assert(!IsLoopbackAddress("126.255.255.255"));
    assert(!IsLoopbackAddress("192.168.1.10"));
}

void TestMalformed() {
    // 解釈できない文字列はループバック扱いしない（警告を出す側に倒す）
    assert(!IsLoopbackAddress(""));
    assert(!IsLoopbackAddress("localhost"));
    assert(!IsLoopbackAddress("127"));
    assert(!IsLoopbackAddress("127.0.0"));
    assert(!IsLoopbackAddress("127.0.0.1.2"));
    assert(!IsLoopbackAddress("127.0.0.256"));
    assert(!IsLoopbackAddress("127.0.0."));
    assert(!IsLoopbackAddress(".127.0.0.1"));
    assert(!IsLoopbackAddress("127..0.1"));
    assert(!IsLoopbackAddress("127.0.0.1 "));
    assert(!IsLoopbackAddress(" 127.0.0.1"));
    assert(!IsLoopbackAddress("127.0.0.1a"));
    assert(!IsLoopbackAddress("0127.0.0.1"));  // 4 桁
    assert(!IsLoopbackAddress("-127.0.0.1"));
    assert(!IsLoopbackAddress("::1"));  // IPv6 は扱わない
}

}  // namespace

int main() {
    TestLoopback();
    TestNotLoopback();
    TestMalformed();
    std::printf("test_address: ok\n");
    return 0;
}
