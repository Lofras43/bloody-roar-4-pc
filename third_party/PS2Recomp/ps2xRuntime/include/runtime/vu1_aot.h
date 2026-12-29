#pragma once

// Support for the C++ that tools/vu1_aot.py writes: what a compiled VU1 microprogram exchanges with the
// runtime, and the arithmetic of the VU as Vu1FastEngine implements it.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>

#include <smmintrin.h>

struct Vu1AotState
{
    __m128 vf[32];
    __m128 acc;
    int32_t vi[16];
    float q, p, i;
    uint32_t r;
    uint32_t mac, status, clip;
    uint32_t pc;
    uint32_t top, itop;
    int32_t budget;  // backward jumps left before the program counts as runaway
    bool ended;      // false: the interpreter has to go on from pc
    uint8_t *data;
    void *owner;
    void (*kick)(void *owner, uint32_t qword);
};

struct Vu1AotProgram
{
    const uint32_t *code;
    uint32_t bytes;
    // entry is an instruction index. False when it is unknown (nothing has run then).
    bool (*run)(Vu1AotState &state, uint32_t entry);
};

void registerVu1Aot(const Vu1AotProgram *const *programs, uint32_t count);

namespace vu1aot
{
#if defined(_MSC_VER) && !defined(__clang__)
#define VU1_INLINE static __forceinline
#else
#define VU1_INLINE static inline __attribute__((always_inline, unused))
#endif

    VU1_INLINE uint32_t at(int32_t qword) { return (static_cast<uint32_t>(qword) & 0x3FFu) * 16u; }
    VU1_INLINE __m128 huge(__m128 v)
    {
        const __m128i i = _mm_castps_si128(v);
        return _mm_castsi128_ps(_mm_min_epu32(_mm_min_epi32(i, _mm_set1_epi32(0x7F7FFFFF)), _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))));
    }
    template <int Lane>
    VU1_INLINE __m128 splat(__m128 v) { return _mm_shuffle_ps(v, v, Lane * 0x55); }
    VU1_INLINE __m128 loadQ(const uint8_t *p) { return _mm_loadu_ps(reinterpret_cast<const float *>(p)); }
    template <int Mask>
    VU1_INLINE void storeQ(uint8_t *p, __m128 v)
    {
        float *target = reinterpret_cast<float *>(p);
        if constexpr (Mask == 15)
            _mm_storeu_ps(target, v);
        else if constexpr (Mask != 0)
            _mm_storeu_ps(target, _mm_blend_ps(_mm_loadu_ps(target), v, Mask));
    }
    VU1_INLINE int32_t loadHalf(const uint8_t *p)
    {
        int16_t v;
        std::memcpy(&v, p, sizeof(v));
        return v;
    }
    VU1_INLINE __m128 integers(int32_t v) { return _mm_castsi128_ps(_mm_set1_epi32(v)); }
    VU1_INLINE float fromBits(uint32_t v)
    {
        float f;
        std::memcpy(&f, &v, sizeof(f));
        return f;
    }
    VU1_INLINE uint32_t toBits(float f)
    {
        uint32_t v;
        std::memcpy(&v, &f, sizeof(v));
        return v;
    }
    template <int Lane>
    VU1_INLINE uint32_t laneBits(__m128 v) { return static_cast<uint32_t>(_mm_extract_epi32(_mm_castps_si128(v), Lane)); }
    template <int Lane>
    VU1_INLINE float operand(__m128 v)
    {
        uint32_t bits = laneBits<Lane>(huge(v));
        if ((bits & 0x7F800000u) == 0u)
            bits &= 0x80000000u;
        return fromBits(bits);
    }

    VU1_INLINE __m128 magnitude(__m128 v) { return _mm_and_ps(v, _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF))); }
    template <int Shift>
    VU1_INLINE __m128 itof(__m128 v) { return _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(v)), _mm_set1_ps(1.0f / static_cast<float>(1 << Shift))); }
    template <int Shift>
    VU1_INLINE __m128 ftoi(__m128 v)
    {
        const __m128 scaled = _mm_mul_ps(v, _mm_set1_ps(static_cast<float>(1 << Shift)));
        const __m128i tooBig = _mm_castps_si128(_mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f)));
        return _mm_castsi128_ps(_mm_xor_si128(_mm_cvttps_epi32(scaled), tooBig));
    }
    VU1_INLINE __m128 outer(__m128 a, __m128 b)
    {
        return _mm_blend_ps(_mm_mul_ps(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1)), _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 1, 0, 2))), _mm_setzero_ps(), 8);
    }
    VU1_INLINE uint32_t reverse4(uint32_t v) { return (0xF7B3D591E6A2C480ull >> (v * 4u)) & 15u; }
    VU1_INLINE uint32_t macFlags(__m128 raw, __m128 result, uint32_t dest)
    {
        const uint32_t sign = reverse4(static_cast<uint32_t>(_mm_movemask_ps(result))) & dest;
        const uint32_t zero = reverse4(static_cast<uint32_t>(_mm_movemask_ps(_mm_cmpeq_ps(result, _mm_setzero_ps())))) & dest;
        const __m128i size = _mm_and_si128(_mm_castps_si128(raw), _mm_set1_epi32(0x7FFFFFFF));
        const uint32_t over = reverse4(static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(size, _mm_set1_epi32(0x7F7FFFFE)))))) & dest;
        return zero | (sign << 4) | (over << 12);
    }
    VU1_INLINE uint32_t statusFlags(uint32_t mac)
    {
        const uint32_t now = ((mac & 0xFu) ? 1u : 0u) | ((mac & 0xF0u) ? 2u : 0u) | ((mac & 0xF000u) ? 8u : 0u);
        return now | (now << 6);
    }
    VU1_INLINE uint32_t clipFlags(__m128 fs, __m128 ft)
    {
        const uint32_t w = laneBits<3>(ft);
        const __m128i limit = _mm_set1_epi32((w & 0x7F800000u) != 0u ? static_cast<int32_t>(w & 0x7FFFFFFFu) : 0x007FFFFF);
        const __m128i v = _mm_castps_si128(fs);
        const uint32_t positive = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(v, limit))));
        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(_mm_xor_si128(v, _mm_set1_epi32(static_cast<int>(0x80000000u))), limit))));
        auto spread = [](uint32_t m) { return (m & 1u) | ((m & 2u) << 1) | ((m & 4u) << 2); };
        return spread(positive) | (spread(negative) << 1);
    }
    VU1_INLINE uint32_t nextRandom(uint32_t r) { return (((r << 1) ^ ((r >> 4) & 1u) ^ ((r >> 22) & 1u)) & 0x7FFFFFu) | 0x3F800000u; }

    constexpr float kMax = std::numeric_limits<float>::max();
    VU1_INLINE float clampOne(float v) { return _mm_cvtss_f32(huge(_mm_set_ss(v))); }
    VU1_INLINE float divide(float a, float b) { return _mm_cvtss_f32(_mm_div_ss(_mm_set_ss(a), _mm_set_ss(b))); }
    VU1_INLINE float root(float v) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v))); }
    VU1_INLINE float vuDiv(float num, float den, uint32_t &status)
    {
        if (den == 0.0f)
        {
            status = num == 0.0f ? 0x10u : 0x20u;
            return ((toBits(num) ^ toBits(den)) >> 31) != 0u ? -kMax : kMax;
        }
        status = 0u;
        return clampOne(divide(num, den));
    }
    VU1_INLINE float vuSqrt(float v, uint32_t &status)
    {
        status = v < 0.0f ? 0x10u : 0u;
        return clampOne(root(std::fabs(v)));
    }
    VU1_INLINE float vuRsqrt(float num, float radicand, uint32_t &status)
    {
        const float den = root(std::fabs(radicand));
        if (den != 0.0f)
        {
            status = radicand < 0.0f ? 0x10u : 0u;
            return clampOne(divide(num, den));
        }
        status = num == 0.0f ? 0x10u : 0x20u;
        return (toBits(num) >> 31) != 0u ? -kMax : kMax;
    }

    static inline float poly(float x, const float *c, int n)
    {
        float v = c[n - 1];
        for (int i = n - 2; i >= 0; --i)
            v = c[i] + x * v;
        return v;
    }
    static inline float atanSeries(float v)
    {
        static constexpr float c[] = {0.999999344348907f, -0.333298563957214f, 0.199465364217758f, -0.13085337519646f,
                                      0.096420042216778f, -0.055909886956215f, 0.021861229091883f, -0.004054057877511f};
        return 0.785398185253143f + v * poly(v * v, c, 8);
    }
    VU1_INLINE float reciprocal(float v) { return v != 0.0f ? divide(1.0f, v) : v; }
    VU1_INLINE float efu70(float x, float y, float z, float) { return clampOne(x * x + y * y + z * z); }
    VU1_INLINE float efu71(float x, float y, float z, float) { return clampOne(reciprocal(x * x + y * y + z * z)); }
    VU1_INLINE float efu72(float x, float y, float z, float) { return clampOne(root(x * x + y * y + z * z)); }
    VU1_INLINE float efu73(float x, float y, float z, float) { return clampOne(reciprocal(root(x * x + y * y + z * z))); }
    VU1_INLINE float efu74(float x, float y, float, float) { return clampOne(x != 0.0f ? atanSeries(divide(y, x)) : 0.0f); }
    VU1_INLINE float efu75(float x, float, float z, float) { return clampOne(x != 0.0f ? atanSeries(divide(z, x)) : 0.0f); }
    VU1_INLINE float efu76(float x, float y, float z, float w) { return clampOne(x + y + z + w); }
    VU1_INLINE float efu78(float v) { return clampOne(v >= 0.0f ? root(v) : v); }
    VU1_INLINE float efu79(float v) { return clampOne(v >= 0.0f ? reciprocal(root(v)) : v); }
    VU1_INLINE float efu7A(float v) { return clampOne(reciprocal(v)); }
    VU1_INLINE float efu7C(float v)
    {
        static constexpr float c[] = {1.0f, -0.166666567325592f, 0.008333025500178f, -0.000198074136279f, 0.000002601886990f};
        return clampOne(v * poly(v * v, c, 5));
    }
    VU1_INLINE float efu7D(float v) { return clampOne(atanSeries(v)); }
    VU1_INLINE float efu7E(float v)
    {
        static constexpr float c[] = {0.249998688697815f, 0.031257584691048f, 0.002591371303424f, 0.000171562001924f, 0.000005430199963f, 0.000000690600018f};
        float x = 1.0f + v * poly(v, c, 6);
        x *= x;
        x *= x;
        return clampOne(x != 0.0f ? divide(1.0f, x) : kMax);
    }
}
#if !defined(VU1_AOT_NO_USING)
using namespace vu1aot;
#endif

#define VU1_EACH_VF(M) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15) M(16) \
    M(17) M(18) M(19) M(20) M(21) M(22) M(23) M(24) M(25) M(26) M(27) M(28) M(29) M(30) M(31)
#define VU1_EACH_VI(M) M(1) M(2) M(3) M(4) M(5) M(6) M(7) M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15)
#define VU1_LOAD_VF(n) __m128 vf##n = s.vf[n];
#define VU1_LOAD_VI(n) int32_t vi##n = s.vi[n];
#define VU1_SAVE_VF(n) s.vf[n] = vf##n;
#define VU1_SAVE_VI(n) s.vi[n] = vi##n;
#define VF0 _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f)

// The registers live in locals, so the compiler keeps them in host registers and drops unused results.
#define VU1_AOT_ENTER                                                                                          \
    VU1_EACH_VF(VU1_LOAD_VF)                                                                                   \
    VU1_EACH_VI(VU1_LOAD_VI)                                                                                   \
    __m128 acc = s.acc, up = acc, raw = acc, res = acc, load = acc;                                            \
    float q = s.q, p = s.p, fi = s.i, qn = q, pn0 = p, pn1 = p;                                                \
    uint32_t rnd = s.r, flags = 0u, qst = 0u, jump = 0u;                                                       \
    uint32_t cl0 = s.clip, cl1 = cl0, cl2 = cl0, cl3 = cl0, cl4 = cl0, cl5 = cl0;                              \
    uint32_t mc0 = s.mac, mc1 = mc0, mc2 = mc0, mc3 = mc0, mc4 = mc0, mc5 = mc0;                               \
    uint32_t st0 = s.status, st1 = st0, st2 = st0, st3 = st0, st4 = st0, st5 = st0;                            \
    uint32_t endPc = 0u;                                                                                       \
    int32_t bk = 0;                                                                                            \
    bool taken = false;                                                                                        \
    uint8_t *const data = s.data;                                                                              \
    (void)up; (void)raw; (void)res; (void)load; (void)pn0; (void)pn1; (void)qn; (void)flags; (void)qst;        \
    (void)jump; (void)cl1; (void)cl2; (void)cl3; (void)cl4; (void)cl5; (void)mc1; (void)mc2; (void)mc3;        \
    (void)mc4; (void)mc5; (void)st1; (void)st2; (void)st3; (void)st4; (void)st5; (void)bk; (void)taken;        \
    (void)data;                                                                                                \
    s.ended = false;                                                                                           \
    if (false)                                                                                                 \
    {                                                                                                          \
    programLeft:                                                                                               \
        VU1_EACH_VF(VU1_SAVE_VF)                                                                               \
        VU1_EACH_VI(VU1_SAVE_VI)                                                                               \
        s.acc = acc;                                                                                           \
        s.q = q;                                                                                               \
        s.p = p;                                                                                               \
        s.i = fi;                                                                                              \
        s.r = rnd;                                                                                             \
        s.clip = cl0;                                                                                          \
        s.mac = mc0;                                                                                           \
        s.status = st0;                                                                                        \
        s.pc = endPc;                                                                                          \
        return true;                                                                                           \
    }

#define VU1_AOT_LEAVE(where)                                                                                   \
    {                                                                                                          \
        endPc = (where);                                                                                       \
        goto programLeft;                                                                                      \
    }
#define VU1_AOT_END(where)                                                                                     \
    {                                                                                                          \
        s.ended = true;                                                                                        \
        endPc = (where);                                                                                       \
        goto programLeft;                                                                                      \
    }
