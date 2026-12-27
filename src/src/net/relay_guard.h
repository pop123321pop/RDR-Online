#pragma once
#include <cstring>

namespace net {
inline bool RelayMayForward(const char* data, int size, int member, int host) {
    if (member == host) return true;   // the host also reports hits for its bots
    struct Rule { const char* magic; int size, sender; bool host_only; };
    static constexpr Rule rules[] = {
        {"RDON", 148, 20, false}, {"RDS3", 124, 8, false}, {"RDC1", 124, 4, false},
        {"RDK1", 12, 6, true},    {"RDP1", 110, 6, false}, {"RDO1", 66, 12, true},
        {"RDB1", 492, 8, true},   {"RDI1", 16, 4, false},  {"RDM1", 12, 4, false},
        {"RDB1", 16, 4, false},   {"RDH1", 36, 4, false},  {"RDG1", 16, 4, true},
        {"RDW1", 20, 4, false},   {"RDA1", 44, 4, true},   {"RDQ1", 16, 4, false},
    };
    for (const auto& r : rules) if (size == r.size && !std::memcmp(data, r.magic, 4))
        return !r.host_only && data[r.sender] != host;   // older clients can keep a previous seat after a relay restart
    return true;
}
}  // namespace net
