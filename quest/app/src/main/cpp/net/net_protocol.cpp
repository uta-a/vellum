#include "net_protocol.h"

#include <cstdarg>
#include <cstdio>

#include "third_party/lz4.h"

namespace qvdp {
namespace {

// 常に false を返す。呼び出し側が `return Fail(error, ...)` と書けるようにしてある
bool Fail(std::string* error, const char* format, ...) {
    if (error == nullptr) {
        return false;
    }
    char buffer[192];
    va_list args;
    va_start(args, format);
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    *error = buffer;
    return false;
}

}  // namespace

uint16_t GetU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t GetU32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t GetU64(const uint8_t* p) {
    return static_cast<uint64_t>(GetU32(p)) | (static_cast<uint64_t>(GetU32(p + 4)) << 32);
}

void PutU16(uint8_t* p, uint16_t value) {
    p[0] = static_cast<uint8_t>(value & 0xff);
    p[1] = static_cast<uint8_t>(value >> 8);
}

void PutU32(uint8_t* p, uint32_t value) {
    p[0] = static_cast<uint8_t>(value & 0xff);
    p[1] = static_cast<uint8_t>((value >> 8) & 0xff);
    p[2] = static_cast<uint8_t>((value >> 16) & 0xff);
    p[3] = static_cast<uint8_t>((value >> 24) & 0xff);
}

void PutU64(uint8_t* p, uint64_t value) {
    PutU32(p, static_cast<uint32_t>(value & 0xffffffffu));
    PutU32(p + 4, static_cast<uint32_t>(value >> 32));
}

uint32_t Fnv1a(const uint8_t* data, size_t size) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 16777619u;
    }
    return hash;
}

bool PayloadReader::U16(uint16_t* out) {
    const uint8_t* p = nullptr;
    if (!Bytes(2, &p)) {
        return false;
    }
    *out = GetU16(p);
    return true;
}

bool PayloadReader::U32(uint32_t* out) {
    const uint8_t* p = nullptr;
    if (!Bytes(4, &p)) {
        return false;
    }
    *out = GetU32(p);
    return true;
}

bool PayloadReader::Bytes(size_t count, const uint8_t** out) {
    if (count > size_ - pos_) {
        return false;
    }
    *out = data_ + pos_;
    pos_ += count;
    return true;
}

bool ParseHeader(const uint8_t* data, size_t size, PacketHeader* header, std::string* error,
                 bool allowNonZeroScreenId) {
    if (size < kHeaderSize) {
        return Fail(error, "header is %zu bytes (expected %zu)", size, kHeaderSize);
    }
    const uint32_t magic = GetU32(&data[0]);
    if (magic != kMagic) {
        return Fail(error, "bad magic 0x%08x", magic);
    }
    header->type = data[4];
    header->codec = data[5];
    header->frameSeq = GetU16(&data[6]);
    header->payloadLen = GetU32(&data[8]);
    header->screenId = GetU32(&data[12]);
    if (header->payloadLen > kMaxPayload) {
        return Fail(error, "payload_len %u exceeds the %u byte limit", header->payloadLen, kMaxPayload);
    }
    if (header->codec != kCodecRaw && header->codec != kCodecLz4) {
        return Fail(error, "unknown codec %u", header->codec);
    }
    if (!allowNonZeroScreenId && header->screenId != 0) {
        return Fail(error, "screen_id %u is not supported (v1 expects 0)", header->screenId);
    }
    return true;
}

bool ParseConfig(const uint8_t* payload, size_t size, int maxWidth, int maxHeight, ScreenConfig* config,
                 std::string* error) {
    if (size != kConfigPayloadSize) {
        return Fail(error, "config payload is %zu bytes (expected %zu)", size, kConfigPayloadSize);
    }
    ScreenConfig parsed;
    parsed.width = GetU16(&payload[0]);
    parsed.height = GetU16(&payload[2]);
    parsed.tileSize = GetU16(&payload[4]);
    parsed.tilesX = GetU16(&payload[6]);
    parsed.tilesY = GetU16(&payload[8]);
    parsed.flags = GetU16(&payload[10]);

    const int limitWidth = (maxWidth > 0) ? std::min(kMaxDimension, maxWidth) : kMaxDimension;
    const int limitHeight = (maxHeight > 0) ? std::min(kMaxDimension, maxHeight) : kMaxDimension;
    if (parsed.width <= 0 || parsed.height <= 0 || parsed.width > limitWidth ||
        parsed.height > limitHeight) {
        return Fail(error, "config %dx%d is out of range (limit %dx%d)", parsed.width, parsed.height,
                    limitWidth, limitHeight);
    }
    if (static_cast<int64_t>(parsed.width) * parsed.height > kMaxPixels) {
        return Fail(error, "config %dx%d exceeds the %lld pixel limit", parsed.width, parsed.height,
                    static_cast<long long>(kMaxPixels));
    }
    if (parsed.tileSize < kMinTileSize || parsed.tileSize > kMaxTileSize) {
        return Fail(error, "config tile_size %d is out of range", parsed.tileSize);
    }
    // タイル数は寸法から一意に決まる。食い違う config をそのまま使うと座標の範囲検証が破綻する
    if (parsed.tilesX != (parsed.width + parsed.tileSize - 1) / parsed.tileSize ||
        parsed.tilesY != (parsed.height + parsed.tileSize - 1) / parsed.tileSize) {
        return Fail(error, "config tiles %dx%d do not match %dx%d / %d", parsed.tilesX, parsed.tilesY,
                    parsed.width, parsed.height, parsed.tileSize);
    }
    *config = parsed;
    return true;
}

bool ParseTileBatch(const uint8_t* payload, size_t size, uint8_t codec, const ScreenConfig& config,
                    uint8_t* scratch, size_t scratchSize, TileSink* sink, uint32_t* tileCount,
                    std::string* error) {
    if (scratchSize < static_cast<size_t>(config.tileSize) * config.tileSize * 4) {
        return Fail(error, "scratch buffer is too small for a %dpx tile", config.tileSize);
    }
    PayloadReader reader(payload, size);
    uint32_t count = 0;
    if (!reader.U32(&count)) {
        return Fail(error, "tile_batch payload is %zu bytes (expected at least 4)", size);
    }
    // 1 タイルの最小サイズで上限を与える。tile_count だけを信じて確保はしない
    if (count > reader.remaining() / kMinTileEntrySize) {
        return Fail(error, "tile_count %u does not fit in %zu bytes", count, reader.remaining());
    }

    for (uint32_t i = 0; i < count; ++i) {
        uint16_t tileX = 0;
        uint16_t tileY = 0;
        uint32_t dataLen = 0;
        const uint8_t* data = nullptr;
        if (!reader.U16(&tileX) || !reader.U16(&tileY) || !reader.U32(&dataLen)) {
            return Fail(error, "tile_batch entry %u is truncated", i);
        }
        if (tileX >= config.tilesX || tileY >= config.tilesY) {
            return Fail(error, "tile (%u, %u) is outside the %dx%d grid", tileX, tileY, config.tilesX,
                        config.tilesY);
        }
        if (dataLen == 0 || !reader.Bytes(dataLen, &data)) {
            return Fail(error, "tile (%u, %u) data_len %u does not fit in the payload", tileX, tileY,
                        dataLen);
        }

        const int tileWidth = config.TileWidth(tileX);
        const int tileHeight = config.TileHeight(tileY);
        const int rawBytes = tileWidth * tileHeight * 4;
        const uint8_t* raw = nullptr;
        if (codec == kCodecRaw) {
            if (dataLen != static_cast<uint32_t>(rawBytes)) {
                return Fail(error, "raw tile (%u, %u) is %u bytes (expected %d)", tileX, tileY, dataLen,
                            rawBytes);
            }
            raw = data;
        } else {
            // 展開先の容量は rawBytes ちょうど。LZ4_decompress_safe はそれを超えて書かないので
            // 壊れた・細工された入力でもバッファオーバーフローにはならない。
            // 戻り値が rawBytes と厳密に一致しない（短い・失敗）ものは受け付けない
            const int decoded = LZ4_decompress_safe(reinterpret_cast<const char*>(data),
                                                    reinterpret_cast<char*>(scratch),
                                                    static_cast<int>(dataLen), rawBytes);
            if (decoded != rawBytes) {
                return Fail(error, "lz4 tile (%u, %u) decompressed to %d bytes (expected %d)", tileX,
                            tileY, decoded, rawBytes);
            }
            raw = scratch;
        }
        sink->OnTile(tileX, tileY, tileWidth, tileHeight, raw, static_cast<size_t>(rawBytes));
    }

    if (reader.remaining() != 0) {
        return Fail(error, "tile_batch has %zu trailing bytes", reader.remaining());
    }
    *tileCount = count;
    return true;
}

bool ParseTileHashes(const uint8_t* payload, size_t size, size_t tileCount, std::vector<uint32_t>* hashes,
                     std::string* error) {
    if (size != 4 + tileCount * 4) {
        return Fail(error, "tile_hashes payload is %zu bytes (expected %zu)", size, 4 + tileCount * 4);
    }
    const uint32_t count = GetU32(&payload[0]);
    if (count != tileCount) {
        return Fail(error, "tile_hashes count %u does not match the %zu tile grid", count, tileCount);
    }
    hashes->resize(tileCount);
    for (size_t i = 0; i < tileCount; ++i) {
        (*hashes)[i] = GetU32(&payload[4 + i * 4]);
    }
    return true;
}

void BuildResendReq(const std::vector<uint32_t>& tiles, int tilesX, std::vector<uint8_t>* packet,
                    uint32_t screenId) {
    const size_t count = tiles.size();
    packet->assign(kHeaderSize + 4 + count * 4, 0);
    uint8_t* p = packet->data();
    PutU32(&p[0], kMagic);
    p[4] = kTypeResendReq;
    p[5] = kCodecRaw;
    PutU16(&p[6], 0);
    PutU32(&p[8], static_cast<uint32_t>(4 + count * 4));
    PutU32(&p[12], screenId);
    PutU32(&p[kHeaderSize], static_cast<uint32_t>(count));
    for (size_t i = 0; i < count; ++i) {
        uint8_t* entry = &p[kHeaderSize + 4 + i * 4];
        PutU16(entry, static_cast<uint16_t>(tiles[i] % static_cast<uint32_t>(tilesX)));
        PutU16(entry + 2, static_cast<uint16_t>(tiles[i] / static_cast<uint32_t>(tilesX)));
    }
}

bool ParsePing(const uint8_t* payload, size_t size, uint8_t codec, uint64_t* serverTimeUs,
               std::string* error) {
    // 仕様上 ping は常に codec=0。それ以外を黙って受け入れるとサーバー側の不具合を見逃す
    if (codec != kCodecRaw) {
        return Fail(error, "ping codec %u is not raw", codec);
    }
    if (size != kPingPayloadSize) {
        return Fail(error, "ping payload is %zu bytes (expected %zu)", size, kPingPayloadSize);
    }
    *serverTimeUs = GetU64(payload);
    return true;
}

void BuildPong(uint64_t serverTimeUs, std::vector<uint8_t>* packet) {
    packet->assign(kHeaderSize + kPingPayloadSize, 0);
    uint8_t* p = packet->data();
    PutU32(&p[0], kMagic);
    p[4] = kTypePong;
    p[5] = kCodecRaw;
    PutU16(&p[6], 0);
    PutU32(&p[8], static_cast<uint32_t>(kPingPayloadSize));
    PutU32(&p[12], 0);
    PutU64(&p[kHeaderSize], serverTimeUs);
}

void BuildBatchAck(uint16_t frameSeq, std::vector<uint8_t>* packet, uint32_t screenId) {
    packet->assign(kHeaderSize + kBatchAckPayloadSize, 0);
    uint8_t* p = packet->data();
    PutU32(&p[0], kMagic);
    p[4] = kTypeBatchAck;
    p[5] = kCodecRaw;
    PutU16(&p[6], 0);
    PutU32(&p[8], static_cast<uint32_t>(kBatchAckPayloadSize));
    PutU32(&p[12], screenId);
    PutU16(&p[kHeaderSize], frameSeq);
    PutU16(&p[kHeaderSize + 2], 0);  // reserved
}

bool ParseHevcFrame(const PacketHeader& header, const uint8_t* payload, size_t size,
                    const ScreenConfig& config, HevcFrame* out, std::string* error) {
    // 仕様上 hevc_frame は常に codec=0。lz4 が来るのは想定外の実装なので拒否する
    if (header.codec != kCodecRaw) {
        return Fail(error, "hevc_frame codec %u is not raw", header.codec);
    }
    if (size < kHevcFrameHeaderSize) {
        return Fail(error, "hevc_frame payload is %zu bytes (expected at least %zu)", size,
                    kHevcFrameHeaderSize);
    }
    const uint8_t videoCodec = payload[0];
    const uint8_t flags = payload[1];
    const uint16_t width = GetU16(&payload[4]);
    const uint16_t height = GetU16(&payload[6]);
    if (videoCodec != kVideoCodecHevc) {
        return Fail(error, "hevc_frame video_codec %u is not supported", videoCodec);
    }
    if (width != config.width || height != config.height) {
        return Fail(error, "hevc_frame %dx%d does not match config %dx%d", width, height, config.width,
                    config.height);
    }
    const size_t dataLen = size - kHevcFrameHeaderSize;
    if (dataLen == 0) {
        return Fail(error, "hevc_frame has 0 bytes of data");
    }
    out->isIdr = (flags & kHevcFrameFlagIdr) != 0;
    out->data = payload + kHevcFrameHeaderSize;
    out->dataLen = dataLen;
    return true;
}

void BuildClientCaps(uint32_t flags, std::vector<uint8_t>* packet, uint32_t screenId) {
    packet->assign(kHeaderSize + kClientCapsPayloadSize, 0);
    uint8_t* p = packet->data();
    PutU32(&p[0], kMagic);
    p[4] = kTypeClientCaps;
    p[5] = kCodecRaw;
    PutU16(&p[6], 0);
    PutU32(&p[8], static_cast<uint32_t>(kClientCapsPayloadSize));
    PutU32(&p[12], screenId);
    PutU32(&p[kHeaderSize], flags);
}

void BuildClientCaps(uint32_t flags, int maxScreens, std::vector<uint8_t>* packet) {
    uint32_t combined = flags;
    if (maxScreens > 0) {
        const uint32_t clamped = static_cast<uint32_t>(std::min(maxScreens, 255));
        combined |= kClientCapsMultiScreen;
        combined |= (clamped & kClientCapsMaxScreensMask) << kClientCapsMaxScreensShift;
    }
    BuildClientCaps(combined, packet);
}

bool ParseScreenList(const uint8_t* payload, size_t size, int maxScreens,
                     std::vector<ScreenListEntry>* entries, std::string* error) {
    entries->clear();
    PayloadReader reader(payload, size);
    uint32_t count = 0;
    if (!reader.U32(&count)) {
        return Fail(error, "screen_list payload is %zu bytes (expected at least 4)", size);
    }
    const int effectiveMax = std::max(0, std::min(maxScreens, kMaxScreens));
    if (count > static_cast<uint32_t>(effectiveMax)) {
        return Fail(error, "screen_list count %u exceeds the max %d screens", count, effectiveMax);
    }

    entries->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t screenId = 0;
        const uint8_t* keyLenAndReserved = nullptr;
        if (!reader.U32(&screenId) || !reader.Bytes(4, &keyLenAndReserved)) {
            return Fail(error, "screen_list entry %u is truncated", i);
        }
        const uint8_t keyLen = keyLenAndReserved[0];
        // keyLenAndReserved[1..3] は reserved。前方互換のため検査しない
        if (keyLen > kMaxScreenKeyLen) {
            return Fail(error, "screen_list entry %u key_len %u exceeds %zu", i, keyLen, kMaxScreenKeyLen);
        }
        const uint8_t* keyBytes = nullptr;
        if (keyLen > 0 && !reader.Bytes(keyLen, &keyBytes)) {
            return Fail(error, "screen_list entry %u key does not fit in the payload", i);
        }
        ScreenListEntry entry;
        entry.screenId = screenId;
        if (keyLen > 0) {
            entry.key.assign(keyBytes, keyBytes + keyLen);
        }
        entries->push_back(std::move(entry));
    }

    if (reader.remaining() != 0) {
        return Fail(error, "screen_list has %zu trailing bytes", reader.remaining());
    }
    return true;
}

void BuildKeyframeReq(std::vector<uint8_t>* packet, uint32_t screenId) {
    packet->assign(kHeaderSize, 0);
    uint8_t* p = packet->data();
    PutU32(&p[0], kMagic);
    p[4] = kTypeKeyframeReq;
    p[5] = kCodecRaw;
    PutU16(&p[6], 0);
    PutU32(&p[8], 0);
    PutU32(&p[12], screenId);
}

bool ParseAudioFrame(const PacketHeader& header, const uint8_t* payload, size_t size,
                     AudioFrameView* out, std::string* error) {
    if (header.screenId != 0) {
        return Fail(error, "audio_frame must use screen_id 0 (got %u)", header.screenId);
    }
    if (header.codec != kCodecRaw) {
        return Fail(error, "audio_frame codec %u is not raw", header.codec);
    }
    if (payload == nullptr || size <= kAudioFrameHeaderSize) {
        return Fail(error, "audio_frame payload too short (%zu bytes)", size);
    }
    const size_t pcmLen = size - kAudioFrameHeaderSize;
    if (pcmLen > kMaxAudioFramePcmBytes) {
        return Fail(error, "audio_frame pcmLen %zu exceeds %zu byte limit", pcmLen,
                    kMaxAudioFramePcmBytes);
    }
    const uint8_t audioCodec = payload[0];
    const uint8_t channels = payload[1];
    const uint32_t sampleRate = GetU32(payload + 4);
    if (audioCodec != kAudioCodecPcm16Le || (channels != 1 && channels != 2) ||
        sampleRate < 8000 || sampleRate > 192000) {
        return Fail(error, "invalid audio_frame format (codec=%u ch=%u rate=%u)", audioCodec,
                    channels, sampleRate);
    }
    if ((pcmLen % (static_cast<size_t>(channels) * 2)) != 0) {
        return Fail(error, "audio_frame pcmLen %zu not aligned to frame size", pcmLen);
    }
    out->channels = channels;
    out->sampleRate = sampleRate;
    out->pcm = payload + kAudioFrameHeaderSize;
    out->pcmLen = pcmLen;
    return true;
}

}  // namespace qvdp
