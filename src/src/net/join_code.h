#pragma once
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace net {
namespace join_code {
inline constexpr char kAl[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";

inline bool IPv4(const std::string& ip, uint8_t* bytes) {
    size_t pos = 0;
    for (int i = 0; i < 4; i++) {
        size_t start = pos;
        int n = 0;
        while (pos < ip.size() && ip[pos] >= '0' && ip[pos] <= '9') {
            n = n * 10 + (ip[pos++] - '0');
            if (n > 255 || (pos > start + 1 && ip[start] == '0')) return false;
        }
        if (pos == start) return false;
        bytes[i] = uint8_t(n);
        if (i < 3 && (pos == ip.size() || ip[pos++] != '.')) return false;
    }
    return pos == ip.size();
}

inline bool PublicIPv4(const std::string& ip) {
    uint8_t b[4];
    if (!IPv4(ip, b)) return false;
    int x = b[0], y = b[1], z = b[2];
    if (!x || x == 10 || x == 127 || x >= 224) return false;
    if ((x == 172 && y >= 16 && y <= 31) || (x == 192 && y == 168) ||
        (x == 100 && y >= 64 && y <= 127) || (x == 169 && y == 254)) return false;
    // Protocol assignments, documentation and benchmark networks cannot identify a home router.
    if (x == 192 && y == 0 && z == 0) return b[3] == 9 || b[3] == 10;
    return !(x == 192 && y == 0 && z == 2) && !(x == 192 && y == 88 && z == 99) &&
           !(x == 198 && (y == 18 || y == 19 || (y == 51 && z == 100))) && !(x == 203 && y == 0 && z == 113);
}

inline std::string Encode(const std::string& pub, const std::string& lan, int port) {
    uint8_t b[11] = {};
    if (PublicIPv4(pub)) IPv4(pub, b);
    if (!IPv4(lan, b + 4)) std::memset(b + 4, 0, 4);
    b[8] = uint8_t(port >> 8); b[9] = uint8_t(port & 255);
    uint8_t c = 0x5A; for (int i = 0; i < 10; i++) c = uint8_t(c * 31 + b[i] + 7);
    b[10] = c;
    std::string o; uint32_t acc = 0; int bits = 0;
    for (int i = 0; i < 11; i++) { acc = (acc << 8) | b[i]; bits += 8; while (bits >= 5) { o += kAl[(acc >> (bits - 5)) & 31]; bits -= 5; } }
    if (bits) o += kAl[(acc << (5 - bits)) & 31];
    std::string g; for (size_t i = 0; i < o.size(); i++) { if (i && i % 6 == 0) g += '-'; g += o[i]; }
    return g;
}
// -> candidate "ip:port" list, LAN first (a friend on another network gets no answer from it, a same-network friend may not reach the public address)
inline bool Decode(const std::string& code, std::vector<std::string>& out) {
    std::string s; for (char c : code) { c = char(std::toupper(uint8_t(c))); if (c == '-' || c == ' ') continue; if (c == 'O') c = '0'; if (c == 'I' || c == 'L') { if (c == 'I') c = '1'; } s += c; }
    uint8_t b[12] = {}; uint32_t acc = 0; int bits = 0, n = 0;
    for (char c : s) {
        const char* p = std::strchr(kAl, c); if (!p || !*p) return false;
        acc = (acc << 5) | uint32_t(p - kAl); bits += 5;
        if (bits >= 8) { if (n < 11) b[n++] = uint8_t((acc >> (bits - 8)) & 255); bits -= 8; }
    }
    if (n < 11) return false;
    uint8_t c = 0x5A; for (int i = 0; i < 10; i++) c = uint8_t(c * 31 + b[i] + 7);
    if (c != b[10]) return false;
    int port = (b[8] << 8) | b[9]; if (port < 1024) return false;
    char ip[32];
    out.clear();
    if (b[4] | b[5] | b[6] | b[7]) { std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u:%d", b[4], b[5], b[6], b[7], port); out.push_back(ip); }
    if (b[0] | b[1] | b[2] | b[3]) { std::snprintf(ip, sizeof(ip), "%u.%u.%u.%u:%d", b[0], b[1], b[2], b[3], port); if (std::find(out.begin(), out.end(), ip) == out.end()) out.push_back(ip); }
    return !out.empty();
}
}  // namespace join_code
}  // namespace net
