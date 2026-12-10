// Annex-B の NAL 分解と HEVC の NAL type 判定を確認する
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <vector>

#include "annexb.h"

using namespace qvdp;

namespace {

// NAL unit header の 1 バイト目を作る（forbidden_zero_bit=0, nal_unit_type, nuh_layer_id の最上位1bit=0）
uint8_t NalHeaderByte0(int nalType) {
    return static_cast<uint8_t>((nalType & 0x3f) << 1);
}

void TestThreeByteStartCode() {
    // 00 00 01 で区切った 2 個の NAL（VPS っぽい type と、適当なペイロード）
    const uint8_t bitstream[] = {
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypeVps), 0x00, 0xaa, 0xbb,
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypeIdrWRadl), 0x00, 0xcc,
    };
    std::vector<NalUnit> units;
    assert(SplitAnnexBNalUnits(bitstream, sizeof(bitstream), &units));
    assert(units.size() == 2);
    assert(units[0].HevcNalType() == kHevcNalTypeVps);
    assert(units[0].size == 4);  // ヘッダ2バイト + 0xaa 0xbb
    assert(units[1].HevcNalType() == kHevcNalTypeIdrWRadl);
    assert(units[1].size == 3);
}

void TestFourByteStartCode() {
    // 先頭は 4 バイト、2 個目は 3 バイトのスタートコード（混在）
    const uint8_t bitstream[] = {
        0x00, 0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypeSps), 0x00, 0x11,
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypePps), 0x00, 0x22,
    };
    std::vector<NalUnit> units;
    assert(SplitAnnexBNalUnits(bitstream, sizeof(bitstream), &units));
    assert(units.size() == 2);
    assert(units[0].HevcNalType() == kHevcNalTypeSps);
    assert(units[1].HevcNalType() == kHevcNalTypePps);
}

void TestIdrAndParameterSetDetection() {
    // VPS + SPS + PPS + IDR の 1 アクセスユニット。各 NAL の 2 バイト目を非ゼロにして、
    // 直後のスタートコードと連結して 4 バイト版に化けないようにする
    // （00 00 [payload=00] の直後に 00 00 01 が続くと、そこだけ見ると 00 00 00 01 に見えてしまう）
    const uint8_t bitstream[] = {
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypeVps),         0xab,
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypeSps),         0xab,
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypePps),         0xab,
        0x00, 0x00, 0x01, NalHeaderByte0(kHevcNalTypeIdrNLp),      0xab,
    };
    std::vector<NalUnit> units;
    assert(SplitAnnexBNalUnits(bitstream, sizeof(bitstream), &units));
    assert(units.size() == 4);
    assert(ContainsHevcIdr(units));
    assert(ContainsHevcParameterSet(units));

    // P フレーム相当（IDR でもパラメータセットでもない NAL type、例えば 1 = TRAIL_R）
    const uint8_t pFrame[] = {0x00, 0x00, 0x01, NalHeaderByte0(1), 0x00, 0xff};
    std::vector<NalUnit> pUnits;
    assert(SplitAnnexBNalUnits(pFrame, sizeof(pFrame), &pUnits));
    assert(pUnits.size() == 1);
    assert(!ContainsHevcIdr(pUnits));
    assert(!ContainsHevcParameterSet(pUnits));
}

void TestNoStartCodeOrEmpty() {
    std::vector<NalUnit> units;
    // スタートコードが 1 つもない
    const uint8_t noStartCode[] = {0x01, 0x02, 0x03, 0x04, 0x05};
    assert(!SplitAnnexBNalUnits(noStartCode, sizeof(noStartCode), &units));
    assert(units.empty());

    // 空入力
    assert(!SplitAnnexBNalUnits(nullptr, 0, &units));
    assert(units.empty());

    // 3 バイトに満たない（スタートコードにすらならない）
    const uint8_t tooShort[] = {0x00, 0x00};
    assert(!SplitAnnexBNalUnits(tooShort, sizeof(tooShort), &units));
    assert(units.empty());
}

void TestConvertHvccToAnnexB() {
    // 4 バイト長プレフィックス付きの 2 NALU（IDR + TRAIL）＋ 先頭に VPS/SPS/PPS を付与
    const uint8_t vps[] = {NalHeaderByte0(kHevcNalTypeVps), 0x01, 0x10};
    const uint8_t sps[] = {NalHeaderByte0(kHevcNalTypeSps), 0x01, 0x20, 0x21};
    const uint8_t pps[] = {NalHeaderByte0(kHevcNalTypePps), 0x01, 0x30};
    const std::vector<NalUnit> paramSets = {
        {vps, sizeof(vps)},
        {sps, sizeof(sps)},
        {pps, sizeof(pps)},
    };

    const uint8_t hvcc[] = {
        0x00, 0x00, 0x00, 0x03, NalHeaderByte0(kHevcNalTypeIdrWRadl), 0x01, 0xaa,
        0x00, 0x00, 0x00, 0x02, NalHeaderByte0(1),                    0x01,
    };

    std::vector<uint8_t> annexb;
    assert(ConvertHvccToAnnexB(hvcc, sizeof(hvcc), 4, paramSets, &annexb));

    std::vector<NalUnit> parsed;
    assert(SplitAnnexBNalUnits(annexb.data(), annexb.size(), &parsed));
    assert(parsed.size() == 5);
    assert(parsed[0].HevcNalType() == kHevcNalTypeVps);
    assert(parsed[1].HevcNalType() == kHevcNalTypeSps);
    assert(parsed[2].HevcNalType() == kHevcNalTypePps);
    assert(parsed[3].HevcNalType() == kHevcNalTypeIdrWRadl);
    assert(parsed[4].HevcNalType() == 1);
    assert(ContainsHevcIdr(parsed));
    assert(ContainsHevcParameterSet(parsed));

    // パラメータセットなし（P フレーム相当）＋ 2 バイト長プレフィックス
    const uint8_t hvcc2[] = {
        0x00, 0x03, NalHeaderByte0(1), 0x01, 0xbb,
    };
    assert(ConvertHvccToAnnexB(hvcc2, sizeof(hvcc2), 2, {}, &annexb));
    assert(SplitAnnexBNalUnits(annexb.data(), annexb.size(), &parsed));
    assert(parsed.size() == 1);
    assert(!ContainsHevcIdr(parsed));
    assert(!ContainsHevcParameterSet(parsed));

    // 不正ケース（長さ超過、長さ 0、不正な nalLengthSize、空入力）
    const uint8_t truncated[] = {0x00, 0x00, 0x00, 0x10, 0x26, 0x01};
    assert(!ConvertHvccToAnnexB(truncated, sizeof(truncated), 4, {}, &annexb));
    assert(annexb.empty());

    const uint8_t zeroLen[] = {0x00, 0x00, 0x00, 0x00};
    assert(!ConvertHvccToAnnexB(zeroLen, sizeof(zeroLen), 4, {}, &annexb));
    assert(!ConvertHvccToAnnexB(hvcc, sizeof(hvcc), 3, {}, &annexb));
    assert(!ConvertHvccToAnnexB(nullptr, 0, 4, {}, &annexb));
}

}  // namespace

int main() {
    TestThreeByteStartCode();
    TestFourByteStartCode();
    TestIdrAndParameterSetDetection();
    TestNoStartCodeOrEmpty();
    TestConvertHvccToAnnexB();
    std::printf("test_annexb: ok\n");
    return 0;
}
