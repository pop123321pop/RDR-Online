// RDR-Online build shim: the bundled clang has no resource headers, so MSVC intrin.h declares these SSE intrinsics as
// plain externs. Scalar definitions so the host links (used only by ImGui/SDL helper paths).
#include <intrin.h>
#include <cmath>
#include <cstring>
extern "C" {
float _mm_cvtss_f32(__m128 a) { return a.m128_f32[0]; }
__m128 _mm_set_ss(float f) { __m128 r; std::memset(&r, 0, 16); r.m128_f32[0] = f; return r; }
__m128 _mm_rsqrt_ss(__m128 a) { __m128 r = a; r.m128_f32[0] = 1.0f / std::sqrt(a.m128_f32[0]); return r; }
__m128i _mm_setzero_si128() { __m128i r; std::memset(&r, 0, 16); return r; }
__m128i _mm_loadu_si128(__m128i const* p) { __m128i r; volatile const char* s = (volatile const char*)p; char* d = (char*)&r; for (int i = 0; i < 16; i++) d[i] = s[i]; return r; } // byte copy: memcpy compiled to movaps on unaligned guest ptrs (AV in dsound mixer)
__m128i _mm_or_si128(__m128i a, __m128i b) { for (int i = 0; i < 2; i++) a.m128i_u64[i] |= b.m128i_u64[i]; return a; }
__m128i _mm_xor_si128(__m128i a, __m128i b) { for (int i = 0; i < 2; i++) a.m128i_u64[i] ^= b.m128i_u64[i]; return a; }
__m128i _mm_cmpgt_epi8(__m128i a, __m128i b) { __m128i r; for (int i = 0; i < 16; i++) r.m128i_i8[i] = a.m128i_i8[i] > b.m128i_i8[i] ? -1 : 0; return r; }
int _mm_testz_si128(__m128i a, __m128i b) { return ((a.m128i_u64[0] & b.m128i_u64[0]) | (a.m128i_u64[1] & b.m128i_u64[1])) == 0; }
}
