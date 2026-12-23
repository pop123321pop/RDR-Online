#include "../src/net/relay_guard.h"
#include <cassert>
#include <string>

int main() {
    struct Case { const char* magic; int size, sender; bool host_only; };
    for (Case c : {Case{"RDON",148,20,false}, {"RDS3",124,8,false}, {"RDC1",124,4,false},
                   {"RDK1",12,6,true}, {"RDP1",110,6,false}, {"RDO1",66,12,true},
                   {"RDB1",492,8,true}, {"RDI1",16,4,false}, {"RDM1",12,4,false},
                   {"RDB1",16,4,false}, {"RDH1",36,4,false}, {"RDG1",16,4,true},
                   {"RDW1",20,4,false}, {"RDA1",44,4,true}}) {
        for (int host : {0, 8}) {
            std::string p(c.magic); p.resize(c.size, 3);
            p[c.sender] = char(host);
            assert(!net::RelayMayForward(p.data(), c.size, 1, host));
            assert(net::RelayMayForward(p.data(), c.size, host, host));
            assert(net::RelayMayForward(p.data(), c.size - 1, 1, host));
            p[c.sender] = 2;
            assert(net::RelayMayForward(p.data(), c.size, 1, host) == !c.host_only);
            assert(net::RelayMayForward(p.data(), c.size, host, host));
        }
    }
    assert(net::RelayMayForward("RDX1", 4, 1, 0));
}
