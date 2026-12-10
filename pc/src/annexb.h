#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

// Annex-B（H.264/HEVC がスタートコードで NAL を区切る形式）の分解と、HEVC の NAL type 判定。
// HEVC 動画モード（AMF エンコーダの出力の解析、SPS/PPS/VPS・IDR の検出）の下準備

namespace qvdp {

// Annex-B の 1 個の NAL 単位（スタートコードを除いたバイト列への参照）
struct NalUnit {
    const uint8_t* data = nullptr;
    size_t size = 0;

    // HEVC の NAL unit header（2 バイト）の nal_unit_type（先頭バイトの下位から見て
    // forbidden_zero_bit(1) + nal_unit_type(6) + nuh_layer_id 上位1bit）
    // data[0] の bit7 は forbidden_zero_bit（常に0）なので無視し、bit6..1 を右詰めで取り出す
    int HevcNalType() const {
        if (size < 2) {
            return -1;
        }
        return (data[0] >> 1) & 0x3f;
    }
};

// HEVC の NAL type。docs 記載のとおり 19/20 が IDR、32/33/34 が VPS/SPS/PPS
constexpr int kHevcNalTypeIdrWRadl = 19;
constexpr int kHevcNalTypeIdrNLp = 20;
constexpr int kHevcNalTypeVps = 32;
constexpr int kHevcNalTypeSps = 33;
constexpr int kHevcNalTypePps = 34;

inline bool IsHevcIdrNalType(int nalType) {
    return nalType == kHevcNalTypeIdrWRadl || nalType == kHevcNalTypeIdrNLp;
}

inline bool IsHevcParameterSetNalType(int nalType) {
    return nalType == kHevcNalTypeVps || nalType == kHevcNalTypeSps || nalType == kHevcNalTypePps;
}

// Annex-B のバイト列を NAL 単位（スタートコードを除く）に分解する。
// 3 バイト（00 00 01）・4 バイト（00 00 00 01）のスタートコードの両方に対応し、混在も許す。
// スタートコードが 1 つもなければ units は空で false を返す
bool SplitAnnexBNalUnits(const uint8_t* data, size_t size, std::vector<NalUnit>* units);

// units のいずれかが HEVC の IDR（NAL type 19/20）なら true
bool ContainsHevcIdr(const std::vector<NalUnit>& units);

// units のいずれかが HEVC のパラメータセット（VPS/SPS/PPS、NAL type 32/33/34）なら true
bool ContainsHevcParameterSet(const std::vector<NalUnit>& units);

// HVCC 形式（ビッグエンディアンの長さプレフィックス付き NALU 列。macOS VideoToolbox 等の出力）を
// HEVC Annex-B（4 バイトスタートコード 00 00 00 01 区切り）へ変換する。
// - nalLengthSize: 長さフィールドのバイト数（1, 2, 4 のいずれか。通常 4）
// - parameterSets: 先頭に付加する VPS/SPS/PPS の生 NALU 列（スタートコードなし）。不要なら空
// - 不正な長さ・範囲外・空 NALU・出力が空になる入力は false を返す
bool ConvertHvccToAnnexB(const uint8_t* hvccData, size_t hvccSize, size_t nalLengthSize,
                         const std::vector<NalUnit>& parameterSets, std::vector<uint8_t>* out);

}  // namespace qvdp
