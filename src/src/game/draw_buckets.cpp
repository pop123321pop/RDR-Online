// The engine's render buckets (draw lists) hold 200 entries each, and its add (US 0x51600) drops the 201st and every
// later one of a frame without a word. Every active zone node adds itself each frame before any culling, so a level
// with more than 200 nodes in one bucket lost the nodes loaded last (the unified map: Brimstone station's roof, sign
// and windows). The entries past 200 are kept here, in host memory, and drawn in batches of 200 through the game's
// own bucket draw. No guest structure changes size: with 200 or fewer entries in a bucket nothing here runs.
//
// Guest layout (US 0x51220..0x51D40, the only code that touches it): bucket = { u32 mode (0 as added, 1 sorted by
// the key, 2 sorted by depth); u32 count; { f32 key; u32 object } x 200; u32 before; u32 after; u8 flags[2]; pad },
// 0x654 bytes; the draws index a sorted bucket through a 200 byte array of byte indices on their own stack.
//
// The add binds by name ([names] BucketAdd): a release whose config does not name it keeps the engine's 200.
#include "draw_buckets.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "xdk/hle.h"

using namespace kernel;

X86_EXTERN_FUNC(__imp__sub_BucketDraw);

namespace {

constexpr hle::Va kBuckets = SYM(Buckets);
constexpr uint32_t kBucketSize = 0x654;
constexpr uint32_t kMode = 0, kCount = 4, kEntries = 8;
constexpr uint32_t kEngineCap = 200;   // entries a guest bucket holds, and the draws' index array
constexpr uint32_t kOverflowCap = 16184;  // kept past those, a bucket: 16384 in all
constexpr uint32_t kMaxBuckets = 128;  // a level makes about 30

struct Entry {
    uint32_t key;  // the float's bits
    uint32_t object;
};
static_assert(sizeof(Entry) == 8);

std::vector<Entry> g_over[kMaxBuckets];  // a bucket's entries past 200 this frame; the game thread alone
uint32_t g_peak[kMaxBuckets] = {};       // the most a bucket held, as logged
uint32_t g_array = 0;                    // the bucket array the peaks are of
int g_drawing = -1;                      // the bucket being drawn in batches
uint64_t g_refused = 0;
bool g_announced = false;

// RDR_BUCKET_CAP=200 gives the engine's own behaviour back (the before picture of a comparison); 1..199 is a test:
// a bucket's entries past that many go through the overflow, so every level exercises the batches, sorted ones too.
int CapSetting() {
    static const int setting = [] {
        const char* v = std::getenv("RDR_BUCKET_CAP");
        return v ? std::atoi(v) : 0;
    }();
    return setting;
}
bool Lifted() { return CapSetting() != int(kEngineCap); }
// entries a guest bucket is given before the overflow takes the rest
uint32_t Batch() {
    int setting = CapSetting();
    return setting >= 1 && setting < int(kEngineCap) ? uint32_t(setting) : kEngineCap;
}

// A bucket sorted by depth gets its keys inside the game's draw (0x512C6..0x51327): an object with a matrix (+0x10)
// has its position (matrix +0x24) put through the view matrix by the game's transform, the key is minus the depth;
// one without keeps the key it was added with (+0x18). The matrix and the transform are read out of the draw's own
// code, so no release needs them named: push imm32 at +0x3C, call rel32 at +0x5A.
struct DepthCode {
    uint32_t matrix = 0, transform = 0;
};
const DepthCode& Depth() {
    static const DepthCode code = [] {
        DepthCode d;
        uint32_t draw = SYM(BucketDraw);
        if (draw < 0x10000 || draw >= 0x4000000) draw = 0;
        const uint8_t* p = static_cast<const uint8_t*>(HostPtr(draw));
        // cmp dword [esi], 2 at +0xC; push imm32 at +0x3C; lea ecx, [esp+0x14] at +0x41; call at +0x5A
        bool known = draw && p[0x0C] == 0x83 && p[0x0D] == 0x3E && p[0x0E] == 0x02 && p[0x3C] == 0x68 && p[0x41] == 0x8D &&
                     p[0x5A] == 0xE8;
        if (known) {
            d.matrix = R32(draw + 0x3D);
            d.transform = draw + 0x5F + R32(draw + 0x5B);
            if (d.matrix < 0x10000 || d.matrix >= 0x4000000 || d.transform < 0x10000 || d.transform >= 0x4000000) d = {};
        }
        LOGR("draw lists: depth keys %s (view matrix %08X, transform %08X)",
             d.matrix ? "worked out here for a list past the cap" : "left to the game, a batch at a time", d.matrix,
             d.transform);
        return d;
    }();
    return code;
}

float KeyOf(const Entry& e) {
    float f;
    std::memcpy(&f, &e.key, 4);
    return f;
}

// puts the bucket's own first 200 entries, count and mode back, however the batches end
struct Restore {
    uint32_t bucket, mode, count;
    Entry saved[kEngineCap];
    ~Restore() {
        std::memcpy(HostPtr(bucket + kEntries), saved, count * sizeof(Entry));
        W32(bucket + kCount, count);
        W32(bucket + kMode, mode);
        g_drawing = -1;
    }
};

}  // namespace

// a drawable into a bucket for this frame, cdecl(object, bucket, float key); the engine's own for the first 200
X86_FUNC(sub_BucketAdd) {
    uint32_t object = R32(ctx.esp + 4), index = R32(ctx.esp + 8), key = R32(ctx.esp + 12);
    uint32_t bucket = R32(kBuckets) + index * kBucketSize;
    uint32_t count = R32(bucket + kCount);
    ctx.eax = bucket;
    ctx.ecx = count;
    if (!g_announced) {
        g_announced = true;
        LOGR("draw lists: engine cap %u entries a list, %s", kEngineCap,
             Lifted() ? "lifted to 16384 (overflow kept in host memory)" : "NOT lifted (RDR_BUCKET_CAP=200)");
        if (Batch() != kEngineCap) LOGR("draw lists: TEST, batches of %u (RDR_BUCKET_CAP)", Batch());
    }
    if (int32_t(count) < int32_t(Batch())) {
        W32(bucket + kEntries + count * 8 + 4, object);
        W32(bucket + kEntries + count * 8, key);
        W32(bucket + kCount, count + 1);
        ctx.ecx = count + 1;
        ctx.edx = object;
        // the game emptied the bucket since its overflow was kept: that was an earlier frame's
        if (index < kMaxBuckets && int(index) != g_drawing && !g_over[index].empty()) g_over[index].clear();
    } else if (Lifted() && index < kMaxBuckets && g_over[index].size() < kOverflowCap) {
        g_over[index].push_back({key, object});
    } else if (Lifted() && g_refused++ % 100000 == 0) {
        LOGE("draw lists: list %u is full at %u entries, entry dropped (%llu so far)", index,
             index < kMaxBuckets ? kEngineCap + kOverflowCap : kEngineCap, static_cast<unsigned long long>(g_refused));
    }
    ctx.esp += 4;  // ret
}

namespace game {

bool BucketDrawOverflow(X86Context& ctx, uint8_t* base) {
    uint32_t array = R32(kBuckets), bucket = ctx.ecx;
    if (!array || bucket < array || (bucket - array) % kBucketSize) return false;
    uint32_t index = (bucket - array) / kBucketSize;
    if (index >= kMaxBuckets || g_drawing >= 0) return false;
    std::vector<Entry>& over = g_over[index];
    // an overflow is this frame's only while the guest bucket is still full
    const uint32_t batch = Batch();
    if (over.empty() || R32(bucket + kCount) != batch) return false;
    uint32_t mode = R32(bucket + kMode);
    if (mode > 2) return false;

    if (array != g_array) {
        g_array = array;
        std::memset(g_peak, 0, sizeof(g_peak));
    }
    uint32_t total = batch + uint32_t(over.size());
    if (total > g_peak[index]) {
        g_peak[index] = total;
        LOGR("draw lists: list %u holds %u entries (engine cap %u, cap now %u): %u drawn from the overflow, mode %u",
             index, total, kEngineCap, kEngineCap + kOverflowCap, total - batch, mode);
    }

    Restore restore;
    restore.bucket = bucket;
    restore.mode = mode;
    restore.count = batch;
    std::memcpy(restore.saved, HostPtr(bucket + kEntries), batch * sizeof(Entry));
    g_drawing = int(index);

    // a copy: a draw may add to the bucket
    static std::vector<Entry> all;
    all.assign(restore.saved, restore.saved + batch);
    all.insert(all.end(), over.begin(), over.end());
    // sorted here by the key, as the game orders such a bucket, then each batch is drawn as it stands
    uint32_t esp = ctx.esp;  // [return address][the caller's 200 byte index array]
    uint32_t order = R32(esp + 4);
    bool sorted_here = mode == 1;
    if (mode == 2 && Depth().matrix) {
        // the keys as the game makes them, with its own transform: thiscall(out, in, matrix), ret 8
        const DepthCode& depth = Depth();
        uint32_t in = esp - 0x40, out = esp - 0x60;  // free guest stack, above the call's own frame
        for (Entry& e : all) {
            uint32_t matrix = R32(e.object + 0x10);
            if (!matrix) {
                e.key = R32(e.object + 0x18);
                continue;
            }
            std::memcpy(HostPtr(in), HostPtr(matrix + 0x24), 12);
            W32(in + 12, 0x3F800000u);
            ctx.esp = esp - 0x80;
            ctx.ecx = out;
            CallGuest(ctx, depth.transform, {in, depth.matrix});
            e.key = R32(out + 8) ^ 0x80000000u;  // minus the depth
        }
        ctx.esp = esp;
        sorted_here = true;
    }
    if (sorted_here)
        std::stable_sort(all.begin(), all.end(), [](const Entry& a, const Entry& b) { return KeyOf(a) < KeyOf(b); });
    for (size_t at = 0; at < all.size(); at += batch) {
        uint32_t n = uint32_t(std::min<size_t>(batch, all.size() - at));
        std::memcpy(HostPtr(bucket + kEntries), all.data() + at, n * sizeof(Entry));
        W32(bucket + kCount, n);
        W32(bucket + kMode, sorted_here ? 0 : mode);  // as it stands, or the game sorts this batch (depth, no keys here)
        ctx.esp = esp - 8;
        W32(ctx.esp, 0xFFFFFFF0u);  // never returned to: the call comes back through the host stack
        W32(ctx.esp + 4, order);
        ctx.ecx = bucket;
        __imp__sub_BucketDraw(ctx, base);  // thiscall(bucket, order), ret 4
    }
    ctx.esp = esp + 8;  // ret 4
    return true;
}

}  // namespace game
