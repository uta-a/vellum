#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

// QVDP v1（docs/protocol.md）のパケット組み立てと解釈。
// リトルエンディアン固定。Quest 側と同じ実装をそのまま移植できるよう、
// OS 依存のヘッダは一切使わない。

namespace qvdp {

constexpr uint32_t kMagic = 0x50445651u;  // 'QVDP'
constexpr size_t kHeaderSize = 16;
constexpr uint32_t kMaxPayloadLen = 32u * 1024u * 1024u;  // 32MiB。超えたら接続を切る
constexpr int kTileSize = 64;
constexpr uint32_t kPingPayloadLen = 8;  // ping / pong の payload_len は常に 8
constexpr uint32_t kBatchAckPayloadLen = 4;  // batch_ack の payload_len は常に 4
// 未確認の tile_batch がこのフレーム数以上残っている間は、新しいフレームの tile_batch を送らない
constexpr size_t kMaxUnackedFrames = 2;

enum PacketType : uint8_t {
    kTypeTileBatch = 0,
    kTypeHevcFrame = 1,
    kTypeResendReq = 2,
    kTypeConfig = 3,
    kTypeTileHashes = 4,
    kTypePing = 5,
    kTypePong = 6,
    kTypeBatchAck = 7,
    kTypeClientCaps = 8,
    kTypeKeyframeReq = 9,
    kTypeScreenList = 10,
    kTypeAudioFrame = 11,
};

constexpr uint8_t kAudioCodecPcm16Le = 1;
constexpr size_t kAudioFrameHeaderSize = 8;

enum Codec : uint8_t {
    kCodecRaw = 0,
    kCodecLz4 = 1,
};

// config の flags（bit0）: サーバーが hevc_frame を送れる
constexpr uint16_t kConfigFlagHevc = 0x0001;
// config の flags（bit1）: サーバーが複数画面を送れる（docs/protocol.md 「複数画面」節）
constexpr uint16_t kConfigFlagMultiScreen = 0x0002;

// client_caps の flags（bit0）: クライアントが HEVC をデコードできる
constexpr uint32_t kClientCapHevc = 0x0001;
// client_caps の flags（bit1）: クライアントが複数画面を受けられる
constexpr uint32_t kClientCapMultiScreen = 0x0002;
// client_caps の flags（bits 8-15）: クライアントが受けられる最大画面数（screen 0 を含む）
constexpr uint32_t kClientCapMaxScreensShift = 8;
constexpr uint32_t kClientCapMaxScreensMask = 0xff;

// client_caps の flags から、クライアントが申告した最大画面数（bits 8-15）を取り出す
inline uint32_t ClientCapMaxScreens(uint32_t flags) {
    return (flags >> kClientCapMaxScreensShift) & kClientCapMaxScreensMask;
}

// 同時に送る画面数の上限。type=10 screen_list の count はこれ以下でなければならない
constexpr size_t kMaxScreens = 3;
// screen_list の 1 画面ぶんの key の上限バイト数
constexpr size_t kMaxScreenKeyLen = 64;

// hevc_frame の flags（bit0）: IDR（VPS/SPS/PPS を含む）
constexpr uint8_t kHevcFlagIdr = 0x01;

// hevc_frame の video_codec: 1 = HEVC Annex-B（それ以外を受けたら切断）
constexpr uint8_t kVideoCodecHevc = 1;

// hevc_frame の payload ヘッダ（video_codec/flags/reserved/width/height）のバイト数
constexpr size_t kHevcFrameHeaderSize = 8;

// client_caps の payload_len は常に 4
constexpr uint32_t kClientCapsPayloadLen = 4;

struct PacketHeader {
    uint8_t type = 0;
    uint8_t codec = 0;
    uint16_t frameSeq = 0;
    uint32_t payloadLen = 0;
    uint32_t screenId = 0;  // 予約。現在は常に 0
};

struct TileIndex {
    uint16_t x = 0;
    uint16_t y = 0;

    bool operator==(const TileIndex& other) const { return x == other.x && y == other.y; }
    bool operator<(const TileIndex& other) const {
        return y != other.y ? y < other.y : x < other.x;
    }
};

// tile_batch に載せる 1 タイル分。data は codec に従って圧縮済み（raw ならそのまま）
struct TilePayload {
    TileIndex index;
    std::vector<uint8_t> data;
};

// screen_list に載せる 1 画面分。key はそのモニタの安定した識別子
struct ScreenListEntry {
    uint32_t screenId = 0;
    std::vector<uint8_t> key;
};

// --- リトルエンディアンの読み書き ---

inline void PutU8(std::vector<uint8_t>& out, uint8_t v) { out.push_back(v); }

inline void PutU16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xff));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
}

inline void PutU32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xff));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xff));
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xff));
}

inline void PutU64(std::vector<uint8_t>& out, uint64_t v) {
    PutU32(out, static_cast<uint32_t>(v & 0xffffffffu));
    PutU32(out, static_cast<uint32_t>(v >> 32));
}

inline uint16_t GetU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t GetU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t GetU64(const uint8_t* p) {
    return static_cast<uint64_t>(GetU32(p)) | (static_cast<uint64_t>(GetU32(p + 4)) << 32);
}

// --- ヘッダ ---

// out の末尾に 16 バイトのヘッダを追加する
void WriteHeader(std::vector<uint8_t>& out, const PacketHeader& header);

// 先頭 16 バイトをヘッダとして解釈する。magic 不一致と payload_len 超過は false
bool ParseHeader(const uint8_t* data, size_t len, PacketHeader* header);

// --- サーバー → クライアント ---

// type=3 config。flags は kConfigFlagHevc など（既定 0 は動画モード非対応）
std::vector<uint8_t> BuildConfig(uint16_t width, uint16_t height, uint16_t tileSize,
                                 uint16_t tilesX, uint16_t tilesY, uint16_t frameSeq,
                                 uint16_t flags = 0);

// type=0 tile_batch。tiles[begin, end) を 1 パケットにまとめる
std::vector<uint8_t> BuildTileBatch(const TilePayload* tiles, size_t count, uint8_t codec,
                                    uint16_t frameSeq);

// type=4 tile_hashes。hashes は行優先で tiles_x * tiles_y 個
std::vector<uint8_t> BuildTileHashes(const std::vector<uint32_t>& hashes, uint16_t frameSeq);

// type=5 ping。serverTimeUs はサーバーの単調増加クロック（マイクロ秒）
std::vector<uint8_t> BuildPing(uint64_t serverTimeUs, uint16_t frameSeq);

// type=1 hevc_frame。data は HEVC Annex-B の 1 アクセスユニット（1 バイト以上）。
// isIdr が true なら flags の bit0（IDR）を立てる
std::vector<uint8_t> BuildHevcFrame(uint16_t frameSeq, bool isIdr, uint16_t width, uint16_t height,
                                    const uint8_t* data, size_t size);

// type=10 screen_list。接続全体のパケットなのでヘッダの screen_id は常に 0。
// entries.size() は kMaxScreens 以下、各 key.size() は kMaxScreenKeyLen 以下であること（呼び出し側の責任）
std::vector<uint8_t> BuildScreenList(const std::vector<ScreenListEntry>& entries, uint16_t frameSeq);

// --- クライアント → サーバー ---

// type=6 pong の payload を解釈する。payload_len が 8 でなければ false（＝接続を切る）
bool ParsePong(const uint8_t* payload, size_t payloadLen, uint64_t* serverTimeUs);

// テストとクライアント実装の確認用。サーバーは使わない
std::vector<uint8_t> BuildPong(uint64_t serverTimeUs, uint16_t frameSeq);

// 送った ping の時刻を直近 kPingHistory 件だけ覚えておき、返ってきた pong と照合する。
// 送っていない時刻や、同じ ping への 2 度目の pong は往復時間に数えない
constexpr size_t kPingHistory = 8;

class PingHistory {
public:
    // 送った ping の時刻を覚える。kPingHistory 件を超えたら古いものから忘れる
    void Add(uint64_t serverTimeUs);

    // serverTimeUs が覚えている ping のどれかと一致し、nowUs 以前なら、その ping を忘れて
    // 往復時間（マイクロ秒）を rttUs に入れて true。それ以外は false（何も変えない）
    bool Match(uint64_t serverTimeUs, uint64_t nowUs, uint64_t* rttUs);

private:
    uint64_t times_[kPingHistory] = {};
    bool valid_[kPingHistory] = {};
    size_t next_ = 0;
};

// type=7 batch_ack の payload を解釈する。payload_len が 4 でなければ false（＝接続を切る）。
// reserved は見ない
bool ParseBatchAck(const uint8_t* payload, size_t payloadLen, uint16_t* frameSeq);

// テストとクライアント実装の確認用。サーバーは使わない
std::vector<uint8_t> BuildBatchAck(uint16_t frameSeq);

// type=8 client_caps の payload を解釈する。payload_len が 4 でなければ false（＝接続を切る）
bool ParseClientCaps(const uint8_t* payload, size_t payloadLen, uint32_t* flags);

// テストとクライアント実装の確認用。サーバーは使わない
std::vector<uint8_t> BuildClientCaps(uint32_t flags, uint16_t frameSeq);

// type=9 keyframe_req の payload を解釈する。payload_len が 0 でなければ false（＝接続を切る）
bool ParseKeyframeReq(const uint8_t* payload, size_t payloadLen);

// テストとクライアント実装の確認用。サーバーは使わない
std::vector<uint8_t> BuildKeyframeReq(uint16_t frameSeq);

// 送った tile_batch / hevc_frame を送信順に覚えておき、batch_ack と先頭から照合する（流量制御）。
// 1 フレームの tile_batch は複数パケットに分かれうる（lz4 と raw、32MiB での分割）。
// hevc_frame は 1 フレーム = 1 パケット。tile_batch と hevc_frame は同じ記録に積んでよく、
// AddFrame・Ack はパケットの種類を区別しない（frame_seq とパケットのバイト数だけを見る）。
// batch_ack はパケットごとに 1 つ返るので、フレーム数はパケットの並びから数える
class BatchAckTracker {
public:
    // 1 フレームぶんの tile_batch を記録する。packetBytes はパケットごとのバイト数（ヘッダ込み）。
    // 送る前に呼ぶこと（送った後だと、先に届いた batch_ack を「記録が空」と取り違える）。
    // packetBytes が空なら何もしない
    void AddFrame(uint16_t frameSeq, const std::vector<size_t>& packetBytes);

    // batch_ack を 1 つ照合して、先頭のパケットを取り除く。
    // 記録が空か、先頭の frame_seq と一致しなければ false（何も変えない。呼び出し側は接続を切る）
    bool Ack(uint16_t frameSeq);

    size_t UnackedPackets() const { return packets_.size(); }
    // 未確認のパケットが残っているフレームの数
    size_t UnackedFrames() const;
    size_t UnackedBytes() const { return bytes_; }

    void Clear();

private:
    struct Entry {
        uint16_t frameSeq = 0;
        size_t bytes = 0;
        // AddFrame の通し番号。frame_seq はラップするので、フレームの区切りはこちらで数える
        uint64_t frame = 0;
    };
    std::deque<Entry> packets_;
    size_t bytes_ = 0;
    uint64_t nextFrame_ = 0;
};

// type=2 resend_req。tilesX/tilesY を超えるタイル座標や長さの食い違いは false（＝接続を切る）
bool ParseResendReq(const uint8_t* payload, size_t payloadLen, uint16_t tilesX, uint16_t tilesY,
                    std::vector<TileIndex>* tiles);

// テストとクライアント実装の確認用。サーバーは使わない
std::vector<uint8_t> BuildResendReq(const std::vector<TileIndex>& tiles, uint16_t frameSeq);

// tile_batch の payload を解釈する。往復テストとクライアント実装の確認用。
// data_len が payload の残りを超える、tile_x/tile_y が範囲外、といった入力は false
bool ParseTileBatch(const uint8_t* payload, size_t payloadLen, uint16_t tilesX, uint16_t tilesY,
                    std::vector<TilePayload>* tiles);

// tile_hashes の payload を解釈する。往復テスト用
bool ParseTileHashes(const uint8_t* payload, size_t payloadLen, std::vector<uint32_t>* hashes);

// config の payload を解釈する。往復テスト用
struct ConfigInfo {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t tileSize = 0;
    uint16_t tilesX = 0;
    uint16_t tilesY = 0;
    uint16_t flags = 0;
};
bool ParseConfig(const uint8_t* payload, size_t payloadLen, ConfigInfo* info);

// hevc_frame の payload を解釈する。往復テストとクライアント実装の確認用。
// payload_len が 8 未満、video_codec が kVideoCodecHevc 以外、data が 0 バイトは false
struct HevcFrameInfo {
    uint8_t videoCodec = 0;
    bool isIdr = false;
    uint16_t width = 0;
    uint16_t height = 0;
    std::vector<uint8_t> data;
};
bool ParseHevcFrame(const uint8_t* payload, size_t payloadLen, HevcFrameInfo* info);

// type=11 audio_frame（フェーズ 10）。48kHz ステレオ PCM16LE 等の音声チャンクを 1 パケットにする
std::vector<uint8_t> BuildAudioFrame(uint16_t frameSeq, uint32_t sampleRate, uint8_t channels,
                                     const uint8_t* pcmData, size_t pcmLen);

struct AudioFrameInfo {
    uint8_t audioCodec = 0;
    uint8_t channels = 0;
    uint32_t sampleRate = 0;
    std::vector<uint8_t> pcm;
};
bool ParseAudioFrame(const uint8_t* payload, size_t payloadLen, AudioFrameInfo* info);

}  // namespace qvdp
