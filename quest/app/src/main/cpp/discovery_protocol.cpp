#include "discovery_protocol.h"

namespace qvdp {

namespace {

uint16_t GetU16(const uint8_t* data) { return static_cast<uint16_t>(data[0] | (data[1] << 8)); }

uint32_t GetU32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

void PutU32(std::vector<uint8_t>* out, size_t offset, uint32_t value) {
    for (size_t i = 0; i < 4; ++i) {
        (*out)[offset + i] = static_cast<uint8_t>((value >> (8 * i)) & 0xff);
    }
}

}  // namespace

std::vector<uint8_t> BuildDiscoveryRequest(uint32_t nonce) {
    // u32 magic / u8 version / u8 type / u16 reserved(0) / u32 nonce
    std::vector<uint8_t> out(kDiscoveryRequestSize, 0);
    PutU32(&out, 0, kDiscoveryMagic);
    out[4] = kDiscoveryVersion;
    out[5] = kDiscoveryTypeRequest;
    PutU32(&out, 8, nonce);
    return out;
}

bool ParseDiscoveryResponse(const uint8_t* data, size_t size, uint32_t expectedNonce, DiscoveryResponse* out) {
    // u32 magic / u8 version / u8 type / u16 tcp_port / u32 nonce / u8 name_len / u8[3] reserved /
    // u8[name_len] name
    if (data == nullptr || size < kDiscoveryResponseHeaderSize || size > kMaxDiscoveryResponseSize) {
        return false;
    }
    if (GetU32(data) != kDiscoveryMagic || data[4] != kDiscoveryVersion || data[5] != kDiscoveryTypeResponse) {
        return false;
    }
    const size_t nameLength = data[12];
    if (nameLength > kMaxDiscoveryNameBytes || size != kDiscoveryResponseHeaderSize + nameLength) {
        return false;
    }
    const uint16_t tcpPort = GetU16(data + 6);
    const uint32_t nonce = GetU32(data + 8);
    if (nonce != expectedNonce || tcpPort == 0) {
        return false;
    }
    out->nonce = nonce;
    out->tcpPort = tcpPort;
    out->osKind = data[13];
    out->name.clear();
    for (size_t i = 0; i < nameLength; ++i) {
        const uint8_t c = data[kDiscoveryResponseHeaderSize + i];
        out->name.push_back(c < 0x20 || c == 0x7f ? '?' : static_cast<char>(c));
    }
    return true;
}

bool IsPrivateIPv4(uint32_t ipv4) {
    return (ipv4 & 0xff000000u) == 0x0a000000u ||  // 10.0.0.0/8
           (ipv4 & 0xfff00000u) == 0xac100000u ||  // 172.16.0.0/12
           (ipv4 & 0xffff0000u) == 0xc0a80000u;    // 192.168.0.0/16
}

std::string FormatIPv4(uint32_t ipv4) {
    return std::to_string((ipv4 >> 24) & 0xff) + "." + std::to_string((ipv4 >> 16) & 0xff) + "." +
           std::to_string((ipv4 >> 8) & 0xff) + "." + std::to_string(ipv4 & 0xff);
}

}  // namespace qvdp
