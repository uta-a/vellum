#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// QVDP v1（docs/protocol.md）のパケット解析。
// ソケットにも Android にも依存しないので、ホスト上の単体テスト（tests/）からそのまま呼べる。
//
// サーバーから来るバイト列はすべて untrusted として扱う。検証に失敗したら false を返し、
// error に理由を入れる（ログ出力は呼び出し側の責任）。呼び出し側は失敗したら接続を切ること。
//
// 前提: QVDP には認証も暗号化も無い。信頼できる LAN 内（将来は Tailscale 越し）で使う
// デバッグ・個人用途に限る。接続先を詐称されれば画面に任意の内容を描けるが、
// ここでの検証はあくまでメモリ安全性と状態の一貫性を守るためのもの。

namespace qvdp {

constexpr uint32_t kMagic = 0x50445651;  // 'QVDP'（リトルエンディアンで 'Q','V','D','P'）
constexpr size_t kHeaderSize = 16;

constexpr uint8_t kTypeTileBatch = 0;
constexpr uint8_t kTypeHevcFrame = 1;
constexpr uint8_t kTypeResendReq = 2;
constexpr uint8_t kTypeConfig = 3;
constexpr uint8_t kTypeTileHashes = 4;
constexpr uint8_t kTypePing = 5;
constexpr uint8_t kTypePong = 6;
constexpr uint8_t kTypeBatchAck = 7;
constexpr uint8_t kTypeClientCaps = 8;
constexpr uint8_t kTypeKeyframeReq = 9;
constexpr uint8_t kTypeScreenList = 10;
constexpr uint8_t kTypeAudioFrame = 11;

constexpr uint8_t kAudioCodecPcm16Le = 1;
constexpr size_t kAudioFrameHeaderSize = 8;
constexpr size_t kMaxAudioFramePcmBytes = 64 * 1024;

constexpr uint8_t kCodecRaw = 0;
constexpr uint8_t kCodecLz4 = 1;

// hevc_frame の video_codec。それ以外を受けたら切断する
constexpr uint8_t kVideoCodecHevc = 1;

// config の flags bit0: サーバーが hevc_frame を送れる（同一判定には含めない）
constexpr uint16_t kConfigFlagHevcCapable = 1u << 0;
// config の flags bit1: サーバーが複数画面を送れる（docs/protocol.md 「複数画面」節）
constexpr uint16_t kConfigFlagMultiScreen = 1u << 1;
// client_caps の flags bit0: クライアントが HEVC をデコードできる
constexpr uint32_t kClientCapsHevcDecode = 1u << 0;
// client_caps の flags bit1: クライアントが複数画面を受けられる
constexpr uint32_t kClientCapsMultiScreen = 1u << 1;
// client_caps の flags bits 8-15: クライアントが受けられる最大画面数（screen 0 を含む）
constexpr uint32_t kClientCapsMaxScreensShift = 8;
constexpr uint32_t kClientCapsMaxScreensMask = 0xff;
// hevc_frame の flags bit0: IDR（VPS/SPS/PPS を含む）
constexpr uint8_t kHevcFrameFlagIdr = 1u << 0;

// 同時に受けられる画面数の上限。screen_list の count はこれ以下でなければならない
constexpr int kMaxScreens = 3;
// screen_list の 1 画面ぶんの key の上限バイト数
constexpr size_t kMaxScreenKeyLen = 64;

// client_caps の flags から、クライアントが申告した最大画面数（bits 8-15）を取り出す
inline uint32_t ClientCapsMaxScreens(uint32_t flags) {
    return (flags >> kClientCapsMaxScreensShift) & kClientCapsMaxScreensMask;
}

// 仕様の上限。これを超える payload_len を受けたら接続を切る
constexpr uint32_t kMaxPayload = 32u * 1024 * 1024;
// config の寸法上限。ランタイムの maxSwapchainImage と併せて使う
constexpr int kMaxDimension = 8192;
// 画面全体の CPU 側コピー（幅×高さ×4）が現実的な範囲に収まるようにする
constexpr int64_t kMaxPixels = 16ll * 1024 * 1024;
constexpr int kMinTileSize = 8;
constexpr int kMaxTileSize = 256;
// config の payload は固定長
constexpr size_t kConfigPayloadSize = 12;
// 1 タイルのエントリは最低でも u16+u16+u32+1 バイト
constexpr size_t kMinTileEntrySize = 9;
// ping / pong の payload は u64 server_time_us だけ
constexpr size_t kPingPayloadSize = 8;
// batch_ack の payload は u16 frame_seq + u16 reserved
constexpr size_t kBatchAckPayloadSize = 4;
// client_caps の payload は u32 flags だけ
constexpr size_t kClientCapsPayloadSize = 4;
// hevc_frame の固定部（video_codec + flags + reserved + width + height）。これに続けて data
constexpr size_t kHevcFrameHeaderSize = 8;

struct PacketHeader {
    uint8_t type = 0;
    uint8_t codec = 0;
    uint16_t frameSeq = 0;
    uint32_t payloadLen = 0;
    uint32_t screenId = 0;
};

// config で決まる画面とタイルの構成
struct ScreenConfig {
    int width = 0;
    int height = 0;
    int tileSize = 0;
    int tilesX = 0;
    int tilesY = 0;
    // bit0: サーバーが hevc_frame を送れる。画面構成の同一判定には含めない（docs/protocol.md）
    uint16_t flags = 0;

    bool operator==(const ScreenConfig& other) const {
        return width == other.width && height == other.height && tileSize == other.tileSize &&
               tilesX == other.tilesX && tilesY == other.tilesY;
    }
    bool operator!=(const ScreenConfig& other) const { return !(*this == other); }

    size_t TileCount() const { return static_cast<size_t>(tilesX) * tilesY; }
    // 端のタイルは切り詰める
    int TileWidth(int tileX) const { return std::min(tileSize, width - tileX * tileSize); }
    int TileHeight(int tileY) const { return std::min(tileSize, height - tileY * tileSize); }
};

uint16_t GetU16(const uint8_t* p);
uint32_t GetU32(const uint8_t* p);
uint64_t GetU64(const uint8_t* p);
void PutU16(uint8_t* p, uint16_t value);
void PutU32(uint8_t* p, uint32_t value);
void PutU64(uint8_t* p, uint64_t value);

// 仕様どおり FNV-1a 32bit。サーバー側と同じ実装であること
uint32_t Fnv1a(const uint8_t* data, size_t size);

// payload を末尾を超えずに順に読む。残りが足りなければ false を返し、位置は進めない
class PayloadReader {
public:
    PayloadReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool U16(uint16_t* out);
    bool U32(uint32_t* out);
    bool Bytes(size_t count, const uint8_t** out);
    size_t remaining() const { return size_ - pos_; }

private:
    const uint8_t* data_;
    size_t size_;
    size_t pos_ = 0;
};

// hevc_frame の解析結果。data はホストの payload バッファを指すので、呼び出し中しか有効でない
struct HevcFrame {
    bool isIdr = false;
    const uint8_t* data = nullptr;
    size_t dataLen = 0;
};

// screen_list の 1 画面ぶんのエントリ
struct ScreenListEntry {
    uint32_t screenId = 0;
    std::vector<uint8_t> key;
};

// 展開済みタイルの受け取り先。ParseTileBatch が 1 枚ごとに呼ぶ
class TileSink {
public:
    virtual ~TileSink() = default;
    // bgra は BGRA8・上から下の行順、bytes は width*height*4。呼び出し中しか有効でない
    virtual void OnTile(int tileX, int tileY, int width, int height, const uint8_t* bgra, size_t bytes) = 0;
};

// data は 16 バイト以上。magic / payload_len / codec / screen_id を検証する。
// allowNonZeroScreenId が false（既定）なら screen_id != 0 を拒否する
bool ParseHeader(const uint8_t* data, size_t size, PacketHeader* header, std::string* error,
                 bool allowNonZeroScreenId = false);

// maxWidth / maxHeight は 0 なら kMaxDimension だけを上限に使う
bool ParseConfig(const uint8_t* payload, size_t size, int maxWidth, int maxHeight, ScreenConfig* config,
                 std::string* error);

// scratch は tileSize*tileSize*4 バイト以上。LZ4 の展開先として使い回す。
// 解析できたタイルは順に sink->OnTile に渡す。途中で失敗した場合、それまでに渡した分は取り消せない
bool ParseTileBatch(const uint8_t* payload, size_t size, uint8_t codec, const ScreenConfig& config,
                    uint8_t* scratch, size_t scratchSize, TileSink* sink, uint32_t* tileCount,
                    std::string* error);

// count は tilesX*tilesY と一致している必要がある
bool ParseTileHashes(const uint8_t* payload, size_t size, size_t tileCount, std::vector<uint32_t>* hashes,
                     std::string* error);

// tiles はタイル番号（行優先）。空なら count=0（全画面再送）として組み立てる
void BuildResendReq(const std::vector<uint32_t>& tiles, int tilesX, std::vector<uint8_t>* packet,
                    uint32_t screenId = 0);

// payload は 8 バイトちょうどで、codec は raw。serverTime はサーバーの時計なので、
// クライアントは解釈せずに返すだけ
bool ParsePing(const uint8_t* payload, size_t size, uint8_t codec, uint64_t* serverTimeUs,
               std::string* error);

// ping の payload（server_time_us）をそのまま返す pong を組み立てる
void BuildPong(uint64_t serverTimeUs, std::vector<uint8_t>* packet);

// 受信し終えた tile_batch のヘッダの frame_seq を返す batch_ack を組み立てる（流量制御）
void BuildBatchAck(uint16_t frameSeq, std::vector<uint8_t>* packet, uint32_t screenId = 0);

// ヘッダの codec は raw（それ以外は拒否）。width/height は config と一致しなければ拒否する。
// data は payload の残り 1 バイト以上が必要（0 バイトは拒否）
bool ParseHevcFrame(const PacketHeader& header, const uint8_t* payload, size_t size,
                    const ScreenConfig& config, HevcFrame* out, std::string* error);

// クライアントのデコード能力を通知する client_caps を組み立てる
void BuildClientCaps(uint32_t flags, std::vector<uint8_t>* packet, uint32_t screenId = 0);

// bit1（複数画面を受けられる）と bits 8-15（受けられる最大画面数）を追加して client_caps を組み立てる。
// maxScreens が 1 以上のときだけ bit1 を立てる（0 以下は複数画面非対応として送る）。255 を超えるぶんは切り詰める
void BuildClientCaps(uint32_t flags, int maxScreens, std::vector<uint8_t>* packet);

// 次の hevc_frame を IDR にしてほしいという keyframe_req を組み立てる（payload なし）
void BuildKeyframeReq(std::vector<uint8_t>* packet, uint32_t screenId = 0);

// type=10 screen_list を解析する。maxScreens は呼び出し側（クライアント自身）が申告した最大画面数。
// count は maxScreens 以下、かつ kMaxScreens(3) 以下でなければならない。key_len は kMaxScreenKeyLen(64) 以下。
// reserved は検査しない
bool ParseScreenList(const uint8_t* payload, size_t size, int maxScreens,
                     std::vector<ScreenListEntry>* entries, std::string* error);

struct AudioFrameView {
    uint8_t channels = 0;
    uint32_t sampleRate = 0;
    const uint8_t* pcm = nullptr;
    size_t pcmLen = 0;
};

// type=11 audio_frame を検証する（screenId==0, codec==raw, PCM16LE, 1..64KiB, チャンネル境界整合）
bool ParseAudioFrame(const PacketHeader& header, const uint8_t* payload, size_t size,
                     AudioFrameView* out, std::string* error);

}  // namespace qvdp
