// Drop-in content tables : character / map / weapon display names are DATA, read from data\*.txt beside RDR.exe.
// One row per item, tab-separated: id <TAB> display name [<TAB> source <TAB> notes]; '#' comments; extra columns ignored.
// Order = index (append-only), so wire values (character index, map pick, weapon id) never change. A missing file / row falls back to the built-in names.
#include <cstdio>
#include <fstream>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "net/net.h"

namespace net {
namespace {
struct Row { std::string id, name; };
std::vector<Row> g_tab[3];
bool g_loaded = false;
const char* const kFile[3] = {"characters.txt", "maps.txt", "weapons.txt"};

void LoadOne(int kind) {
    g_tab[kind].clear();
    std::ifstream f(app::ExeDir() / "data" / kFile[kind]);
    std::string l;
    while (std::getline(f, l)) {
        while (!l.empty() && (l.back() == '\r' || l.back() == '\n')) l.pop_back();
        if (l.empty() || l[0] == '#') continue;
        size_t a = l.find('\t');
        if (a == std::string::npos) continue;
        size_t b = l.find('\t', a + 1);
        Row r; r.id = l.substr(0, a); r.name = l.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
        // strip the quotes the native names carry ("Gigolo" Hancock stays as is: only a whole-name quote pair is removed)
        if (r.name.size() >= 2 && r.name.front() == '"' && r.name.back() == '"') r.name = r.name.substr(1, r.name.size() - 2);
        if (r.id.empty() || r.name.empty()) continue;
        g_tab[kind].push_back(r);
    }
}
}  // namespace

void ContentLoad() {
    for (int k = 0; k < 3; k++) LoadOne(k);
    g_loaded = true;
    LOGR("content: data tables characters=%d maps=%d weapons=%d", int(g_tab[0].size()), int(g_tab[1].size()), int(g_tab[2].size()));
}
int ContentCount(int kind) { if (!g_loaded) ContentLoad(); return int(g_tab[kind].size()); }
const char* ContentId(int kind, int i) { if (!g_loaded) ContentLoad(); return i >= 0 && i < int(g_tab[kind].size()) ? g_tab[kind][size_t(i)].id.c_str() : nullptr; }
const char* ContentName(int kind, int i) { if (!g_loaded) ContentLoad(); return i >= 0 && i < int(g_tab[kind].size()) ? g_tab[kind][size_t(i)].name.c_str() : nullptr; }
int ContentFind(int kind, const char* id) {
    if (!g_loaded) ContentLoad();
    for (size_t i = 0; i < g_tab[kind].size(); i++) if (g_tab[kind][i].id == id) return int(i);
    return -1;
}
}  // namespace net
