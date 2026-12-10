#include "protocol.h"

#include <cassert>

namespace qvdp {

void WriteHeader(std::vector<uint8_t>& out, const PacketHeader& header) {
    PutU32(out, kMagic);
    PutU8(out, header.type);
    PutU8(out, header.codec);
    PutU16(out, header.frameSeq);
    PutU32(out, header.payloadLen);
    PutU32(out, header.screenId);
}

bool ParseHeader(const uint8_t* data, size_t len, PacketHeader* header) {
    if (len < kHeaderSize) {
        return false;
    }
    if (GetU32(data) != kMagic) {
        return false;
    }
    const uint32_t payloadLen = GetU32(data + 8);
    if (payloadLen > kMaxPayloadLen) {
        return false;
    }
    header->type = data[4];
    header->codec = data[5];
    header->frameSeq = GetU16(data + 6);
    header->payloadLen = payloadLen;
    header->screenId = GetU32(data + 12);
    return true;
}

std::vector<uint8_t> BuildConfig(uint16_t width, uint16_t height, uint16_t tileSize,
                                 uint16_t tilesX, uint16_t tilesY, uint16_t frameSeq,
                                 uint16_t flags) {
    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + 12);

    PacketHeader header;
    header.type = kTypeConfig;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = 12;
    WriteHeader(packet, header);

    PutU16(packet, width);
    PutU16(packet, height);
    PutU16(packet, tileSize);
    PutU16(packet, tilesX);
    PutU16(packet, tilesY);
    PutU16(packet, flags);
    return packet;
}

std::vector<uint8_t> BuildTileBatch(const TilePayload* tiles, size_t count, uint8_t codec,
                                    uint16_t frameSeq) {
    size_t payloadLen = 4;
    for (size_t i = 0; i < count; ++i) {
        payloadLen += 8 + tiles[i].data.size();
    }
    // 呼び出し側で 32MiB 以下に分割してから渡すこと（u32 に切り詰めて壊れたパケットを作らない）
    assert(payloadLen <= kMaxPayloadLen);

    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + payloadLen);

    PacketHeader header;
    header.type = kTypeTileBatch;
    header.codec = codec;
    header.frameSeq = frameSeq;
    header.payloadLen = static_cast<uint32_t>(payloadLen);
    WriteHeader(packet, header);

    PutU32(packet, static_cast<uint32_t>(count));
    for (size_t i = 0; i < count; ++i) {
        PutU16(packet, tiles[i].index.x);
        PutU16(packet, tiles[i].index.y);
        PutU32(packet, static_cast<uint32_t>(tiles[i].data.size()));
        packet.insert(packet.end(), tiles[i].data.begin(), tiles[i].data.end());
    }
    return packet;
}

std::vector<uint8_t> BuildTileHashes(const std::vector<uint32_t>& hashes, uint16_t frameSeq) {
    assert(4 + hashes.size() * 4 <= kMaxPayloadLen);

    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + 4 + hashes.size() * 4);

    PacketHeader header;
    header.type = kTypeTileHashes;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = static_cast<uint32_t>(4 + hashes.size() * 4);
    WriteHeader(packet, header);

    PutU32(packet, static_cast<uint32_t>(hashes.size()));
    for (uint32_t hash : hashes) {
        PutU32(packet, hash);
    }
    return packet;
}

namespace {

// ping と pong は type だけが違い、payload は同じ u64 1 つ
std::vector<uint8_t> BuildTimestampPacket(uint8_t type, uint64_t serverTimeUs, uint16_t frameSeq) {
    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + kPingPayloadLen);

    PacketHeader header;
    header.type = type;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = kPingPayloadLen;
    WriteHeader(packet, header);

    PutU64(packet, serverTimeUs);
    return packet;
}

}  // namespace

std::vector<uint8_t> BuildPing(uint64_t serverTimeUs, uint16_t frameSeq) {
    return BuildTimestampPacket(kTypePing, serverTimeUs, frameSeq);
}

std::vector<uint8_t> BuildHevcFrame(uint16_t frameSeq, bool isIdr, uint16_t width, uint16_t height,
                                    const uint8_t* data, size_t size) {
    const size_t payloadLen = kHevcFrameHeaderSize + size;
    assert(payloadLen <= kMaxPayloadLen);

    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + payloadLen);

    PacketHeader header;
    header.type = kTypeHevcFrame;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = static_cast<uint32_t>(payloadLen);
    WriteHeader(packet, header);

    PutU8(packet, kVideoCodecHevc);
    PutU8(packet, isIdr ? kHevcFlagIdr : 0);
    PutU16(packet, 0);  // reserved
    PutU16(packet, width);
    PutU16(packet, height);
    packet.insert(packet.end(), data, data + size);
    return packet;
}

std::vector<uint8_t> BuildScreenList(const std::vector<ScreenListEntry>& entries, uint16_t frameSeq) {
    assert(entries.size() <= kMaxScreens);
    size_t payloadLen = 4;
    for (const ScreenListEntry& entry : entries) {
        assert(entry.key.size() <= kMaxScreenKeyLen);
        payloadLen += 8 + entry.key.size();
    }
    assert(payloadLen <= kMaxPayloadLen);

    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + payloadLen);

    PacketHeader header;
    header.type = kTypeScreenList;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = static_cast<uint32_t>(payloadLen);
    header.screenId = 0;  // 接続全体のパケット
    WriteHeader(packet, header);

    PutU32(packet, static_cast<uint32_t>(entries.size()));
    for (const ScreenListEntry& entry : entries) {
        PutU32(packet, entry.screenId);
        PutU8(packet, static_cast<uint8_t>(entry.key.size()));
        PutU8(packet, 0);  // reserved
        PutU8(packet, 0);  // reserved
        PutU8(packet, 0);  // reserved
        packet.insert(packet.end(), entry.key.begin(), entry.key.end());
    }
    return packet;
}

bool ParsePong(const uint8_t* payload, size_t payloadLen, uint64_t* serverTimeUs) {
    if (payloadLen != kPingPayloadLen) {
        return false;
    }
    *serverTimeUs = GetU64(payload);
    return true;
}

std::vector<uint8_t> BuildPong(uint64_t serverTimeUs, uint16_t frameSeq) {
    return BuildTimestampPacket(kTypePong, serverTimeUs, frameSeq);
}

void PingHistory::Add(uint64_t serverTimeUs) {
    times_[next_] = serverTimeUs;
    valid_[next_] = true;
    next_ = (next_ + 1) % kPingHistory;
}

bool PingHistory::Match(uint64_t serverTimeUs, uint64_t nowUs, uint64_t* rttUs) {
    if (serverTimeUs > nowUs) {
        return false;
    }
    for (size_t i = 0; i < kPingHistory; ++i) {
        if (valid_[i] && times_[i] == serverTimeUs) {
            valid_[i] = false;
            *rttUs = nowUs - serverTimeUs;
            return true;
        }
    }
    return false;
}

bool ParseBatchAck(const uint8_t* payload, size_t payloadLen, uint16_t* frameSeq) {
    if (payloadLen != kBatchAckPayloadLen) {
        return false;
    }
    *frameSeq = GetU16(payload);
    return true;
}

std::vector<uint8_t> BuildBatchAck(uint16_t frameSeq) {
    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + kBatchAckPayloadLen);

    PacketHeader header;
    header.type = kTypeBatchAck;
    header.codec = kCodecRaw;
    header.frameSeq = 0;  // サーバーが照合するのは payload の frame_seq だけ
    header.payloadLen = kBatchAckPayloadLen;
    WriteHeader(packet, header);

    PutU16(packet, frameSeq);
    PutU16(packet, 0);  // reserved
    return packet;
}

bool ParseClientCaps(const uint8_t* payload, size_t payloadLen, uint32_t* flags) {
    if (payloadLen != kClientCapsPayloadLen) {
        return false;
    }
    *flags = GetU32(payload);
    return true;
}

std::vector<uint8_t> BuildClientCaps(uint32_t flags, uint16_t frameSeq) {
    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + kClientCapsPayloadLen);

    PacketHeader header;
    header.type = kTypeClientCaps;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = kClientCapsPayloadLen;
    WriteHeader(packet, header);

    PutU32(packet, flags);
    return packet;
}

bool ParseKeyframeReq(const uint8_t* /*payload*/, size_t payloadLen) { return payloadLen == 0; }

std::vector<uint8_t> BuildKeyframeReq(uint16_t frameSeq) {
    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize);

    PacketHeader header;
    header.type = kTypeKeyframeReq;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = 0;
    WriteHeader(packet, header);
    return packet;
}

void BatchAckTracker::AddFrame(uint16_t frameSeq, const std::vector<size_t>& packetBytes) {
    if (packetBytes.empty()) {
        return;
    }
    const uint64_t frame = nextFrame_++;
    for (size_t bytes : packetBytes) {
        Entry entry;
        entry.frameSeq = frameSeq;
        entry.bytes = bytes;
        entry.frame = frame;
        packets_.push_back(entry);
        bytes_ += bytes;
    }
}

bool BatchAckTracker::Ack(uint16_t frameSeq) {
    if (packets_.empty() || packets_.front().frameSeq != frameSeq) {
        return false;
    }
    bytes_ -= packets_.front().bytes;
    packets_.pop_front();
    return true;
}

size_t BatchAckTracker::UnackedFrames() const {
    if (packets_.empty()) {
        return 0;
    }
    // 同じフレームのパケットは続けて並ぶので、先頭と末尾の通し番号の差で数えられる
    return static_cast<size_t>(packets_.back().frame - packets_.front().frame + 1);
}

void BatchAckTracker::Clear() {
    packets_.clear();
    bytes_ = 0;
}

bool ParseResendReq(const uint8_t* payload, size_t payloadLen, uint16_t tilesX, uint16_t tilesY,
                    std::vector<TileIndex>* tiles) {
    tiles->clear();
    if (payloadLen < 4) {
        return false;
    }
    const uint32_t count = GetU32(payload);
    // count はタイル総数を超えない。長さもぴったり一致していなければ不正とみなす
    const uint32_t maxCount = static_cast<uint32_t>(tilesX) * static_cast<uint32_t>(tilesY);
    if (count > maxCount) {
        return false;
    }
    if (payloadLen != 4 + static_cast<size_t>(count) * 4) {
        return false;
    }

    tiles->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* entry = payload + 4 + static_cast<size_t>(i) * 4;
        TileIndex index;
        index.x = GetU16(entry);
        index.y = GetU16(entry + 2);
        if (index.x >= tilesX || index.y >= tilesY) {
            return false;
        }
        tiles->push_back(index);
    }
    return true;
}

std::vector<uint8_t> BuildResendReq(const std::vector<TileIndex>& tiles, uint16_t frameSeq) {
    assert(4 + tiles.size() * 4 <= kMaxPayloadLen);

    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + 4 + tiles.size() * 4);

    PacketHeader header;
    header.type = kTypeResendReq;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = static_cast<uint32_t>(4 + tiles.size() * 4);
    WriteHeader(packet, header);

    PutU32(packet, static_cast<uint32_t>(tiles.size()));
    for (const TileIndex& index : tiles) {
        PutU16(packet, index.x);
        PutU16(packet, index.y);
    }
    return packet;
}

bool ParseTileBatch(const uint8_t* payload, size_t payloadLen, uint16_t tilesX, uint16_t tilesY,
                    std::vector<TilePayload>* tiles) {
    tiles->clear();
    if (payloadLen < 4) {
        return false;
    }
    const uint32_t count = GetU32(payload);
    // 1 タイルあたり最低 8 バイト。これだけで払い出し前に count を弾ける
    if (static_cast<size_t>(count) * 8 > payloadLen - 4) {
        return false;
    }

    size_t offset = 4;
    tiles->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (payloadLen - offset < 8) {
            return false;
        }
        TilePayload tile;
        tile.index.x = GetU16(payload + offset);
        tile.index.y = GetU16(payload + offset + 2);
        const uint32_t dataLen = GetU32(payload + offset + 4);
        offset += 8;
        if (tile.index.x >= tilesX || tile.index.y >= tilesY) {
            return false;
        }
        if (dataLen > payloadLen - offset) {
            return false;
        }
        tile.data.assign(payload + offset, payload + offset + dataLen);
        offset += dataLen;
        tiles->push_back(std::move(tile));
    }
    return offset == payloadLen;
}

bool ParseTileHashes(const uint8_t* payload, size_t payloadLen, std::vector<uint32_t>* hashes) {
    hashes->clear();
    if (payloadLen < 4) {
        return false;
    }
    const uint32_t count = GetU32(payload);
    if (payloadLen != 4 + static_cast<size_t>(count) * 4) {
        return false;
    }
    hashes->reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        hashes->push_back(GetU32(payload + 4 + static_cast<size_t>(i) * 4));
    }
    return true;
}

bool ParseConfig(const uint8_t* payload, size_t payloadLen, ConfigInfo* info) {
    if (payloadLen != 12) {
        return false;
    }
    info->width = GetU16(payload);
    info->height = GetU16(payload + 2);
    info->tileSize = GetU16(payload + 4);
    info->tilesX = GetU16(payload + 6);
    info->tilesY = GetU16(payload + 8);
    info->flags = GetU16(payload + 10);
    return true;
}

bool ParseHevcFrame(const uint8_t* payload, size_t payloadLen, HevcFrameInfo* info) {
    if (payloadLen < kHevcFrameHeaderSize) {
        return false;
    }
    const uint8_t videoCodec = payload[0];
    if (videoCodec != kVideoCodecHevc) {
        return false;
    }
    const size_t dataLen = payloadLen - kHevcFrameHeaderSize;
    if (dataLen == 0) {
        return false;
    }
    info->videoCodec = videoCodec;
    info->isIdr = (payload[1] & kHevcFlagIdr) != 0;
    info->width = GetU16(payload + 4);
    info->height = GetU16(payload + 6);
    info->data.assign(payload + kHevcFrameHeaderSize, payload + payloadLen);
    return true;
}

std::vector<uint8_t> BuildAudioFrame(uint16_t frameSeq, uint32_t sampleRate, uint8_t channels,
                                     const uint8_t* pcmData, size_t pcmLen) {
    assert(pcmData != nullptr || pcmLen == 0);
    const size_t safeLen = (pcmData != nullptr) ? pcmLen : 0;
    const size_t cappedLen =
        std::min<size_t>(safeLen, static_cast<size_t>(kMaxPayloadLen) - kAudioFrameHeaderSize);
    std::vector<uint8_t> packet;
    packet.reserve(kHeaderSize + kAudioFrameHeaderSize + cappedLen);

    PacketHeader header;
    header.type = kTypeAudioFrame;
    header.codec = kCodecRaw;
    header.frameSeq = frameSeq;
    header.payloadLen = static_cast<uint32_t>(kAudioFrameHeaderSize + cappedLen);
    header.screenId = 0;
    WriteHeader(packet, header);

    packet.push_back(kAudioCodecPcm16Le);
    packet.push_back(channels);
    PutU16(packet, 0);  // reserved
    PutU32(packet, sampleRate);
    if (cappedLen > 0) {
        packet.insert(packet.end(), pcmData, pcmData + cappedLen);
    }
    return packet;
}

bool ParseAudioFrame(const uint8_t* payload, size_t payloadLen, AudioFrameInfo* info) {
    if (payload == nullptr || info == nullptr || payloadLen <= kAudioFrameHeaderSize) {
        return false;
    }
    const uint8_t codec = payload[0];
    const uint8_t channels = payload[1];
    const uint32_t rate = GetU32(payload + 4);
    if (codec != kAudioCodecPcm16Le || (channels != 1 && channels != 2) || rate < 8000 ||
        rate > 192000) {
        return false;
    }
    const size_t pcmLen = payloadLen - kAudioFrameHeaderSize;
    if ((pcmLen % (static_cast<size_t>(channels) * 2)) != 0) {
        return false;
    }
    info->audioCodec = codec;
    info->channels = channels;
    info->sampleRate = rate;
    info->pcm.assign(payload + kAudioFrameHeaderSize, payload + payloadLen);
    return true;
}

}  // namespace qvdp
