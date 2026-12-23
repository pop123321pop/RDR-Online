#include "../src/net/join_code.h"
#include <cassert>

int main() {
    using namespace net::join_code;
    for (auto ip : {"", "1.2.3", "1.2.3.4.", "1.2.3.4:80", "-1.2.3.4", "1.02.3.4", "1.2.3.256",
                    "0.1.2.3", "10.1.2.3", "127.0.0.1", "100.64.0.0", "100.127.255.255", "169.254.1.2",
                    "172.16.0.1", "172.31.255.255", "192.168.1.2", "192.0.2.1", "198.18.1.2", "198.51.100.1",
                    "203.0.113.3", "224.1.1.1", "255.255.255.255"}) assert(!PublicIPv4(ip));
    for (auto ip : {"100.63.255.255", "100.128.0.1", "172.15.1.2", "172.32.1.2", "8.8.4.4"}) assert(PublicIPv4(ip));
    std::vector<std::string> out;
    auto code = Encode("8.8.4.4", "192.168.1.22", 27062);
    assert(code == "BAEAJB-GAXAAT-N4PYAS");   // tools/joincode.py, including the fallback port
    assert(Decode(code, out) && out.size() == 2 && out[0] == "192.168.1.22:27062" && out[1] == "8.8.4.4:27062");
    assert(Decode(Encode("100.64.0.1", "192.168.1.22", 27050), out) && out.size() == 1 && out[0] == "192.168.1.22:27050");
    assert(Decode(Encode("8.8.4.4", "", 27050), out) && out.size() == 1 && out[0] == "8.8.4.4:27050");
    code[0] = 'A';
    assert(!Decode(code, out));
}
