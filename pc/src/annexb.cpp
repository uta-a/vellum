#include "annexb.h"

namespace qvdp {
namespace {

// data[pos] からスタートコード（00 00 01 または 00 00 00 01）が始まっていれば、
// その長さ（3 か 4）を返す。始まっていなければ 0。4 バイト版を先に見て、長い方を優先する
size_t StartCodeLengthAt(const uint8_t* data, size_t size, size_t pos) {
    if (pos + 4 <= size && data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 0 &&
        data[pos + 3] == 1) {
        return 4;
    }
    if (pos + 3 <= size && data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1) {
        return 3;
    }
    return 0;
}

}  // namespace

bool SplitAnnexBNalUnits(const uint8_t* data, size_t size, std::vector<NalUnit>* units) {
    units->clear();
    if (data == nullptr || size == 0) {
        return false;
    }

    // 最初のスタートコードを探す
    size_t pos = 0;
    size_t startCodeLen = 0;
    while (pos < size) {
        startCodeLen = StartCodeLengthAt(data, size, pos);
        if (startCodeLen > 0) {
            break;
        }
        ++pos;
    }
    if (startCodeLen == 0) {
        return false;  // スタートコードが 1 つもない
    }

    size_t nalStart = pos + startCodeLen;
    pos = nalStart;
    while (pos < size) {
        const size_t len = StartCodeLengthAt(data, size, pos);
        if (len == 0) {
            ++pos;
            continue;
        }
        // 直前の NAL（nalStart から pos の手前まで。末尾のトレーリングゼロは含めても
        // nal_unit_type の判定には影響しないためそのまま渡す）
        if (pos > nalStart) {
            NalUnit unit;
            unit.data = data + nalStart;
            unit.size = pos - nalStart;
            units->push_back(unit);
        }
        pos += len;
        nalStart = pos;
    }
    // 最後の NAL（末尾までスタートコードが出てこない残り）
    if (nalStart < size) {
        NalUnit unit;
        unit.data = data + nalStart;
        unit.size = size - nalStart;
        units->push_back(unit);
    }
    return !units->empty();
}

bool ContainsHevcIdr(const std::vector<NalUnit>& units) {
    for (const NalUnit& unit : units) {
        if (IsHevcIdrNalType(unit.HevcNalType())) {
            return true;
        }
    }
    return false;
}

bool ContainsHevcParameterSet(const std::vector<NalUnit>& units) {
    for (const NalUnit& unit : units) {
        if (IsHevcParameterSetNalType(unit.HevcNalType())) {
            return true;
        }
    }
    return false;
}

}  // namespace qvdp
