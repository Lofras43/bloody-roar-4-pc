#include "vu1_fast.h"

#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#define VU1_AOT_NO_USING
#include "runtime/vu1_aot.h"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <vector>

#include <smmintrin.h>

namespace
{
    constexpr uint32_t kCodeSize = PS2_VU1_CODE_SIZE;
    constexpr uint32_t kDataMask = PS2_VU1_DATA_SIZE - 1u;
    constexpr uint32_t kPairs = kCodeSize / 8u;
    constexpr uint32_t kMaxCycles = 4'000'000u; // a program this long is a runaway loop

    struct Vu;
    struct Dec;
    using OpFn = void (*)(Vu &, const Dec &);

    enum Kind : uint8_t
    {
        KNone,
        KFdiv,
        KWaitQ,
        KEfu,
        KWaitP,
        KKick
    };

    struct Dec
    {
        OpFn up = nullptr;
        OpFn lo = nullptr;
        uint32_t upper = 0;
        uint32_t lower = 0;
        std::array<uint8_t, 4> rdReg{};  // VF registers read by the pair...
        std::array<uint8_t, 4> rdMask{}; // ...and their lanes (x=8 y=4 z=2 w=1)
        uint16_t viRead = 0;
        uint8_t rdCount = 0;
        uint8_t upReg = 0; // VF written by the upper instruction
        uint8_t upMask = 0;
        uint8_t loReg = 0; // VF written by the lower one, 0 if the upper one overrides it
        uint8_t loMask = 0;
        uint8_t loadVi = 0; // VI with load latency
        uint8_t fs = 0, ft = 0, fd = 0, dest = 0;
        Kind kind = KNone;
        bool iBit = false;
        bool eBit = false;
        bool aluVi = false; // the next branch still sees the old value
        bool valid = false;
        bool special = false; // iBit, eBit, stalls on units, or a VI load: leaves the short path
    };

    // Component order in memory is x,y,z,w = lanes 0..3; the ISA's dest field has x in bit 3.
    alignas(16) constexpr uint32_t kLaneMask[16][4] = {
        {0, 0, 0, 0}, {0, 0, 0, ~0u}, {0, 0, ~0u, 0}, {0, 0, ~0u, ~0u},
        {0, ~0u, 0, 0}, {0, ~0u, 0, ~0u}, {0, ~0u, ~0u, 0}, {0, ~0u, ~0u, ~0u},
        {~0u, 0, 0, 0}, {~0u, 0, 0, ~0u}, {~0u, 0, ~0u, 0}, {~0u, 0, ~0u, ~0u},
        {~0u, ~0u, 0, 0}, {~0u, ~0u, 0, ~0u}, {~0u, ~0u, ~0u, 0}, {~0u, ~0u, ~0u, ~0u}};
    constexpr uint8_t kReverse4[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};

    inline __m128 laneMask(uint32_t dest) { return _mm_load_ps(reinterpret_cast<const float *>(kLaneMask[dest & 15u])); }
    inline __m128i laneMaskI(uint32_t dest) { return _mm_load_si128(reinterpret_cast<const __m128i *>(kLaneMask[dest & 15u])); }

    // Inf/NaN bit patterns are ordinary huge numbers on the VU; the host needs them clamped to +-FLT_MAX.
    inline __m128 clampHuge(__m128 v)
    {
        const __m128i i = _mm_castps_si128(v);
        return _mm_castsi128_ps(_mm_min_epu32(_mm_min_epi32(i, _mm_set1_epi32(0x7F7FFFFF)),
                                              _mm_set1_epi32(static_cast<int>(0xFF7FFFFFu))));
    }
    inline float clampHuge(float v) { return _mm_cvtss_f32(clampHuge(_mm_set_ss(v))); }

    struct FlagEntry
    {
        uint32_t ready = 0;
        uint32_t value = 0;
    };

    // Values become visible in issue order, kFmacLatency cycles later, so a short ring is enough.
    struct FlagRing
    {
        std::array<FlagEntry, 8> entries{};
        uint32_t head = 0;

        void reset(uint32_t value)
        {
            entries.fill({0u, value});
            head = 0;
        }
        void push(uint32_t ready, uint32_t value) { entries[++head & 7u] = {ready, value}; }
        uint32_t newest() const { return entries[head & 7u].value; }
        uint32_t newestReady() const { return entries[head & 7u].ready; }
        void replaceNewest(uint32_t value) { entries[head & 7u].value = value; }
        uint32_t read(uint32_t cycle) const
        {
            for (uint32_t i = 0; i < 8u; ++i)
            {
                const FlagEntry &entry = entries[(head - i) & 7u];
                if (entry.ready <= cycle)
                    return entry.value;
            }
            return entries[(head + 1u) & 7u].value;
        }
    };

    struct Vu
    {
        __m128 vf[32];
        __m128 acc;
        __m128 upResult;
        __m128i vfReady[32];
        int32_t vi[16];
        uint32_t viReady[16];
        uint32_t cycle = 0;
        uint32_t pc = 0;
        uint32_t viBusy = 0;
        float q = 1.0f, qNext = 1.0f;
        uint32_t qReady = 0, qStatus = 0;
        bool qPending = false;
        float p = 0.0f;
        std::array<float, 2> pNext{};
        std::array<uint32_t, 2> pReady{};
        uint32_t pCount = 0;
        uint32_t efuReady = 0;
        uint32_t kickReady = 0;
        float i = 0.0f;
        uint32_t r = 0x3F800000u;
        FlagRing mac, status, clip;
        bool trackMac = true;

        int32_t branchBackup = 0;
        uint32_t branchBackupReg = 0; // valid for the pair after the ALU op
        uint32_t aluReg = 0;
        int32_t aluOld = 0;
        uint32_t branchTarget = 0;
        uint32_t branchDelay = 0; // 2 = taken in this pair, 1 = delay slot

        uint32_t top = 0, itop = 0;
        uint8_t *data = nullptr;
        PS2Memory *memory = nullptr;
        std::vector<std::vector<uint8_t>> *capture = nullptr;
        std::array<uint8_t, 0x10000> packet{};
        uint32_t hostMxcsr = 0;
        uint32_t vuMxcsr = 0;

        void settleQ()
        {
            if (qPending && qReady <= cycle)
            {
                q = qNext;
                qPending = false;
            }
        }
        void settleP()
        {
            while (pCount != 0u && pReady[0] <= cycle)
            {
                p = pNext[0];
                pNext[0] = pNext[1];
                pReady[0] = pReady[1];
                --pCount;
            }
        }
        int32_t branchVi(uint32_t reg) const { return reg != 0u && reg == branchBackupReg ? branchBackup : vi[reg]; }
        void setAlu(uint32_t reg, int32_t value)
        {
            aluOld = vi[reg];
            vi[reg] = static_cast<int16_t>(value);
            vi[0] = 0;
        }
        void queueQ(float value, uint32_t latency, uint32_t di)
        {
            qNext = clampHuge(value);
            qReady = cycle + latency;
            qStatus = di;
            qPending = true;
        }
        void queueP(float value, uint32_t latency)
        {
            settleP();
            const uint32_t slot = pCount < 2u ? pCount++ : 1u;
            pNext[slot] = clampHuge(value);
            pReady[slot] = cycle + latency;
            efuReady = cycle + latency - 1u;
        }
        void kick(uint32_t qword);
    };

    // ---- upper instructions ----------------------------------------------------------------------------

    inline void setFlags(Vu &s, __m128 raw, __m128 result, uint32_t dest)
    {
        if (!s.trackMac)
            return;
        const uint32_t lanes = kReverse4[dest];
        const uint32_t sign = static_cast<uint32_t>(_mm_movemask_ps(result)) & lanes;
        const uint32_t zero = static_cast<uint32_t>(_mm_movemask_ps(_mm_cmpeq_ps(result, _mm_setzero_ps()))) & lanes;
        const __m128i magnitude = _mm_and_si128(_mm_castps_si128(raw), _mm_set1_epi32(0x7FFFFFFF));
        const uint32_t over = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(
                                  _mm_cmpgt_epi32(magnitude, _mm_set1_epi32(0x7F7FFFFE))))) & lanes;
        s.mac.push(s.cycle + 4u, kReverse4[zero] | (kReverse4[sign] << 4) | (kReverse4[over] << 12));
        const uint32_t current = (zero ? 1u : 0u) | (sign ? 2u : 0u) | (over ? 8u : 0u);
        s.status.push(s.cycle + 4u, (s.status.newest() & 0xFF0u) | current | (current << 6));
    }

    enum class Arith
    {
        Add,
        Sub,
        Mul,
        Madd,
        Msub,
        Max,
        Mini
    };
    enum class Src
    {
        X,
        Y,
        Z,
        W,
        Q,
        I,
        Vt
    };

    template <Src S>
    inline __m128 secondOperand(Vu &s, const Dec &d)
    {
        if constexpr (S == Src::X)
            return clampHuge(_mm_shuffle_ps(s.vf[d.ft], s.vf[d.ft], 0x00));
        else if constexpr (S == Src::Y)
            return clampHuge(_mm_shuffle_ps(s.vf[d.ft], s.vf[d.ft], 0x55));
        else if constexpr (S == Src::Z)
            return clampHuge(_mm_shuffle_ps(s.vf[d.ft], s.vf[d.ft], 0xAA));
        else if constexpr (S == Src::W)
            return clampHuge(_mm_shuffle_ps(s.vf[d.ft], s.vf[d.ft], 0xFF));
        else if constexpr (S == Src::Q)
        {
            s.settleQ();
            return _mm_set1_ps(s.q);
        }
        else if constexpr (S == Src::I)
            return _mm_set1_ps(s.i);
        else
            return clampHuge(s.vf[d.ft]);
    }

    template <Arith A, Src S, bool ToAcc>
    void upArith(Vu &s, const Dec &d)
    {
        const __m128 a = clampHuge(s.vf[d.fs]);
        const __m128 b = secondOperand<S>(s, d);
        __m128 raw;
        if constexpr (A == Arith::Add)
            raw = _mm_add_ps(a, b);
        else if constexpr (A == Arith::Sub)
            raw = _mm_sub_ps(a, b);
        else if constexpr (A == Arith::Mul)
            raw = _mm_mul_ps(a, b);
        else if constexpr (A == Arith::Madd)
            raw = _mm_add_ps(s.acc, _mm_mul_ps(a, b));
        else if constexpr (A == Arith::Msub)
            raw = _mm_sub_ps(s.acc, _mm_mul_ps(a, b));
        else if constexpr (A == Arith::Max)
            raw = _mm_max_ps(a, b);
        else
            raw = _mm_min_ps(a, b);

        __m128 result = raw;
        if constexpr (A != Arith::Max && A != Arith::Mini)
        {
            result = clampHuge(raw);
            setFlags(s, raw, result, d.dest);
        }
        if constexpr (ToAcc)
            s.acc = _mm_blendv_ps(s.acc, result, laneMask(d.dest));
        else
            s.upResult = result;
    }

    template <bool Subtract>
    void upOuter(Vu &s, const Dec &d)
    {
        const __m128 a = clampHuge(s.vf[d.fs]);
        const __m128 b = clampHuge(s.vf[d.ft]);
        const __m128 product = _mm_mul_ps(_mm_shuffle_ps(a, a, _MM_SHUFFLE(3, 0, 2, 1)),
                                          _mm_shuffle_ps(b, b, _MM_SHUFFLE(3, 1, 0, 2)));
        __m128 raw = Subtract ? _mm_sub_ps(s.acc, product) : product;
        raw = _mm_blend_ps(raw, _mm_setzero_ps(), 8);
        const __m128 result = clampHuge(raw);
        setFlags(s, raw, result, d.dest);
        if constexpr (Subtract)
            s.upResult = result;
        else
            s.acc = _mm_blendv_ps(s.acc, result, laneMask(d.dest));
    }

    template <int Shift>
    void upItof(Vu &s, const Dec &d)
    {
        s.upResult = _mm_mul_ps(_mm_cvtepi32_ps(_mm_castps_si128(s.vf[d.fs])),
                                _mm_set1_ps(1.0f / static_cast<float>(1 << Shift)));
    }

    template <int Shift>
    void upFtoi(Vu &s, const Dec &d)
    {
        const __m128 scaled = _mm_mul_ps(clampHuge(s.vf[d.fs]), _mm_set1_ps(static_cast<float>(1 << Shift)));
        const __m128i converted = _mm_cvttps_epi32(scaled); // out of range gives 0x80000000
        const __m128i tooBig = _mm_castps_si128(_mm_cmpge_ps(scaled, _mm_set1_ps(2147483648.0f)));
        s.upResult = _mm_castsi128_ps(_mm_xor_si128(converted, tooBig));
    }

    void upAbs(Vu &s, const Dec &d)
    {
        s.upResult = _mm_and_ps(clampHuge(s.vf[d.fs]), _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF)));
    }

    void upClip(Vu &s, const Dec &d)
    {
        const uint32_t w = static_cast<uint32_t>(_mm_extract_epi32(_mm_castps_si128(s.vf[d.ft]), 3));
        const __m128i limit = _mm_set1_epi32((w & 0x7F800000u) != 0u ? static_cast<int32_t>(w & 0x7FFFFFFFu) : 0x007FFFFF);
        const __m128i v = _mm_castps_si128(s.vf[d.fs]);
        const uint32_t positive = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(v, limit))));
        const uint32_t negative = static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(
            _mm_cmpgt_epi32(_mm_xor_si128(v, _mm_set1_epi32(static_cast<int>(0x80000000u))), limit))));
        uint32_t flags = 0u;
        for (uint32_t c = 0; c < 3u; ++c)
            flags |= (((positive >> c) & 1u) | (((negative >> c) & 1u) << 1)) << (c * 2u);
        s.clip.push(s.cycle + 4u, ((s.clip.newest() << 6) | flags) & 0xFFFFFFu);
    }

    void upNop(Vu &, const Dec &) {}

    // ---- lower instructions ----------------------------------------------------------------------------

    inline uint32_t VIT(uint32_t i) { return (i >> 16) & 15u; }
    inline uint32_t VIS(uint32_t i) { return (i >> 11) & 15u; }
    inline uint32_t VID(uint32_t i) { return (i >> 6) & 15u; }
    inline int32_t IMM11(uint32_t i) { return static_cast<int32_t>(i << 21) >> 21; }
    inline int32_t IMM15(uint32_t i) { return static_cast<int32_t>((i & 0x7FFu) | ((i >> 10) & 0x7800u)); }
    inline uint32_t IMM12(uint32_t i) { return ((i >> 10) & 0x800u) | (i & 0x7FFu); }

    inline void writeLower(Vu &s, const Dec &d, __m128 value)
    {
        s.vf[d.loReg] = _mm_blendv_ps(s.vf[d.loReg], value, laneMask(d.loMask));
    }
    inline __m128 loadQ(Vu &s, uint32_t address) { return _mm_loadu_ps(reinterpret_cast<const float *>(s.data + address)); }
    inline void storeQ(Vu &s, uint32_t address, __m128 value, uint32_t dest)
    {
        float *target = reinterpret_cast<float *>(s.data + address);
        _mm_storeu_ps(target, dest == 15u ? value : _mm_blendv_ps(_mm_loadu_ps(target), value, laneMask(dest)));
    }
    inline uint32_t memAddress(int32_t qword) { return (static_cast<uint32_t>(qword) * 16u) & kDataMask; }

    void loNop(Vu &, const Dec &) {}
    void loLq(Vu &s, const Dec &d) { writeLower(s, d, loadQ(s, memAddress(s.vi[VIS(d.lower)] + IMM11(d.lower)))); }
    void loSq(Vu &s, const Dec &d) { storeQ(s, memAddress(s.vi[VIT(d.lower)] + IMM11(d.lower)), s.vf[(d.lower >> 11) & 31u], (d.lower >> 21) & 15u); }
    void loLqi(Vu &s, const Dec &d)
    {
        const uint32_t is = VIS(d.lower);
        writeLower(s, d, loadQ(s, memAddress(static_cast<uint16_t>(s.vi[is]))));
        s.setAlu(is, s.vi[is] + 1);
    }
    void loSqi(Vu &s, const Dec &d)
    {
        const uint32_t it = VIT(d.lower);
        storeQ(s, memAddress(static_cast<uint16_t>(s.vi[it])), s.vf[(d.lower >> 11) & 31u], (d.lower >> 21) & 15u);
        s.setAlu(it, s.vi[it] + 1);
    }
    void loLqd(Vu &s, const Dec &d)
    {
        const uint32_t is = VIS(d.lower);
        s.setAlu(is, s.vi[is] - 1);
        writeLower(s, d, loadQ(s, memAddress(static_cast<uint16_t>(s.vi[is]))));
    }
    void loSqd(Vu &s, const Dec &d)
    {
        const uint32_t it = VIT(d.lower);
        s.setAlu(it, s.vi[it] - 1);
        storeQ(s, memAddress(static_cast<uint16_t>(s.vi[it])), s.vf[(d.lower >> 11) & 31u], (d.lower >> 21) & 15u);
    }
    inline uint32_t firstLane(uint32_t dest) { return dest & 8u ? 0u : dest & 4u ? 1u : dest & 2u ? 2u : 3u; }
    inline void loadInteger(Vu &s, const Dec &d, uint32_t address)
    {
        int16_t value;
        std::memcpy(&value, s.data + address + firstLane((d.lower >> 21) & 15u) * 4u, sizeof(value));
        s.vi[VIT(d.lower)] = value;
        s.vi[0] = 0;
    }
    inline void storeInteger(Vu &s, const Dec &d, uint32_t address)
    {
        storeQ(s, address, _mm_castsi128_ps(_mm_set1_epi32(static_cast<uint16_t>(s.vi[VIT(d.lower)]))), (d.lower >> 21) & 15u);
    }
    void loIlw(Vu &s, const Dec &d) { loadInteger(s, d, memAddress(s.vi[VIS(d.lower)] + IMM11(d.lower))); }
    void loIsw(Vu &s, const Dec &d) { storeInteger(s, d, memAddress(s.vi[VIS(d.lower)] + IMM11(d.lower))); }
    void loIlwr(Vu &s, const Dec &d) { loadInteger(s, d, memAddress(static_cast<uint16_t>(s.vi[VIS(d.lower)]))); }
    void loIswr(Vu &s, const Dec &d) { storeInteger(s, d, memAddress(static_cast<uint16_t>(s.vi[VIS(d.lower)]))); }

    void loIaddiu(Vu &s, const Dec &d) { s.setAlu(VIT(d.lower), s.vi[VIS(d.lower)] + IMM15(d.lower)); }
    void loIsubiu(Vu &s, const Dec &d) { s.setAlu(VIT(d.lower), s.vi[VIS(d.lower)] - IMM15(d.lower)); }
    void loIadd(Vu &s, const Dec &d) { s.setAlu(VID(d.lower), s.vi[VIS(d.lower)] + s.vi[VIT(d.lower)]); }
    void loIsub(Vu &s, const Dec &d) { s.setAlu(VID(d.lower), s.vi[VIS(d.lower)] - s.vi[VIT(d.lower)]); }
    void loIand(Vu &s, const Dec &d) { s.setAlu(VID(d.lower), s.vi[VIS(d.lower)] & s.vi[VIT(d.lower)]); }
    void loIor(Vu &s, const Dec &d) { s.setAlu(VID(d.lower), s.vi[VIS(d.lower)] | s.vi[VIT(d.lower)]); }
    void loIaddi(Vu &s, const Dec &d) { s.setAlu(VIT(d.lower), s.vi[VIS(d.lower)] + (static_cast<int32_t>(d.lower << 21) >> 27)); }
    void loMtir(Vu &s, const Dec &d)
    {
        alignas(16) int32_t words[4];
        _mm_store_si128(reinterpret_cast<__m128i *>(words), _mm_castps_si128(s.vf[(d.lower >> 11) & 31u]));
        s.setAlu(VIT(d.lower), words[(d.lower >> 21) & 3u]);
    }

    inline void setVi(Vu &s, uint32_t reg, uint32_t value)
    {
        s.vi[reg] = static_cast<int16_t>(value);
        s.vi[0] = 0;
    }
    void loFceq(Vu &s, const Dec &d) { setVi(s, 1u, s.clip.read(s.cycle) == (d.lower & 0xFFFFFFu)); }
    void loFcand(Vu &s, const Dec &d) { setVi(s, 1u, (s.clip.read(s.cycle) & d.lower & 0xFFFFFFu) != 0u); }
    void loFcor(Vu &s, const Dec &d) { setVi(s, 1u, (s.clip.read(s.cycle) | (d.lower & 0xFFFFFFu)) == 0xFFFFFFu); }
    void loFcget(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), s.clip.read(s.cycle) & 0xFFFu); }
    void loFcset(Vu &s, const Dec &d) { s.clip.push(s.cycle + 4u, d.lower & 0xFFFFFFu); }

    uint32_t readStatus(Vu &s)
    {
        if (s.qPending)
        {
            const bool visible = s.qReady <= s.cycle;
            s.settleQ();
            if (visible)
                s.status.replaceNewest((s.status.newest() & 0xFCFu) | s.qStatus | (s.qStatus << 6));
        }
        return s.status.read(s.cycle) & 0xFFFu;
    }
    void loFseq(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), readStatus(s) == IMM12(d.lower)); }
    void loFsand(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), readStatus(s) & IMM12(d.lower)); }
    void loFsor(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), readStatus(s) | IMM12(d.lower)); }
    void loFsset(Vu &s, const Dec &d) { s.status.push(s.cycle + 4u, (s.status.newest() & 0x3Fu) | (IMM12(d.lower) & 0xFC0u)); }
    void loFmeq(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), (s.mac.read(s.cycle) & 0xFFFFu) == static_cast<uint16_t>(s.vi[VIS(d.lower)])); }
    void loFmand(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), s.mac.read(s.cycle) & static_cast<uint16_t>(s.vi[VIS(d.lower)])); }
    void loFmor(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), s.mac.read(s.cycle) | static_cast<uint16_t>(s.vi[VIS(d.lower)])); }

    inline void branchTo(Vu &s, uint32_t target)
    {
        s.branchTarget = target & (kCodeSize - 1u);
        s.branchDelay = 2u;
    }
    inline void branchRel(Vu &s, const Dec &d, bool taken)
    {
        if (taken)
            branchTo(s, s.pc + 8u + static_cast<uint32_t>(IMM11(d.lower) * 8));
    }
    inline void link(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), (s.pc + 16u) / 8u); }
    void loB(Vu &s, const Dec &d) { branchRel(s, d, true); }
    void loBal(Vu &s, const Dec &d)
    {
        branchRel(s, d, true);
        link(s, d);
    }
    void loJr(Vu &s, const Dec &d) { branchTo(s, static_cast<uint16_t>(s.branchVi(VIS(d.lower))) * 8u); }
    void loJalr(Vu &s, const Dec &d)
    {
        loJr(s, d);
        link(s, d);
    }
    void loIbeq(Vu &s, const Dec &d) { branchRel(s, d, static_cast<int16_t>(s.branchVi(VIS(d.lower))) == static_cast<int16_t>(s.branchVi(VIT(d.lower)))); }
    void loIbne(Vu &s, const Dec &d) { branchRel(s, d, static_cast<int16_t>(s.branchVi(VIS(d.lower))) != static_cast<int16_t>(s.branchVi(VIT(d.lower)))); }
    void loIbltz(Vu &s, const Dec &d) { branchRel(s, d, static_cast<int16_t>(s.branchVi(VIS(d.lower))) < 0); }
    void loIbgtz(Vu &s, const Dec &d) { branchRel(s, d, static_cast<int16_t>(s.branchVi(VIS(d.lower))) > 0); }
    void loIblez(Vu &s, const Dec &d) { branchRel(s, d, static_cast<int16_t>(s.branchVi(VIS(d.lower))) <= 0); }
    void loIbgez(Vu &s, const Dec &d) { branchRel(s, d, static_cast<int16_t>(s.branchVi(VIS(d.lower))) >= 0); }

    void loMove(Vu &s, const Dec &d) { writeLower(s, d, s.vf[(d.lower >> 11) & 31u]); }
    void loMr32(Vu &s, const Dec &d)
    {
        const __m128 v = s.vf[(d.lower >> 11) & 31u];
        writeLower(s, d, _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 3, 2, 1)));
    }
    void loMfir(Vu &s, const Dec &d) { writeLower(s, d, _mm_castsi128_ps(_mm_set1_epi32(static_cast<int16_t>(s.vi[VIS(d.lower)])))); }
    void loMfp(Vu &s, const Dec &d)
    {
        s.settleP();
        writeLower(s, d, _mm_set1_ps(s.p));
    }
    void loRget(Vu &s, const Dec &d) { writeLower(s, d, _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(s.r)))); }
    void loRnext(Vu &s, const Dec &d)
    {
        s.r = (((s.r << 1) ^ ((s.r >> 4) & 1u) ^ ((s.r >> 22) & 1u)) & 0x7FFFFFu) | 0x3F800000u;
        loRget(s, d);
    }

    inline float component(Vu &s, uint32_t reg, uint32_t lane)
    {
        alignas(16) float values[4];
        _mm_store_ps(values, s.vf[reg]);
        return values[lane & 3u];
    }
    // Denormals read as signed zero, as with DAZ, but usable in plain comparisons too.
    inline float operand(Vu &s, uint32_t reg, uint32_t lane)
    {
        const float v = clampHuge(component(s, reg, lane));
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        if ((bits & 0x7F800000u) == 0u)
            bits &= 0x80000000u;
        float out;
        std::memcpy(&out, &bits, 4);
        return out;
    }
    inline float operandS(Vu &s, const Dec &d, uint32_t lane) { return operand(s, (d.lower >> 11) & 31u, lane); }
    inline float fsf(Vu &s, const Dec &d) { return operandS(s, d, d.lower >> 21); }
    inline float ftf(Vu &s, const Dec &d) { return operand(s, (d.lower >> 16) & 31u, d.lower >> 23); }
    inline uint32_t componentBits(Vu &s, const Dec &d)
    {
        const float v = component(s, (d.lower >> 11) & 31u, d.lower >> 21);
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        return bits;
    }
    void loRinit(Vu &s, const Dec &d) { s.r = 0x3F800000u | (componentBits(s, d) & 0x7FFFFFu); }
    void loRxor(Vu &s, const Dec &d) { s.r = 0x3F800000u | ((s.r ^ componentBits(s, d)) & 0x7FFFFFu); }

    constexpr float kFloatMax = std::numeric_limits<float>::max();
    inline float sqrtHost(float v) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(v))); }
    inline float divHost(float a, float b) { return _mm_cvtss_f32(_mm_div_ss(_mm_set_ss(a), _mm_set_ss(b))); }

    void loDiv(Vu &s, const Dec &d)
    {
        const float num = fsf(s, d), den = ftf(s, d);
        if (den == 0.0f)
            s.queueQ(std::signbit(num) != std::signbit(den) ? -kFloatMax : kFloatMax, 7u, num == 0.0f ? 0x10u : 0x20u);
        else
            s.queueQ(divHost(num, den), 7u, 0u);
    }
    void loSqrt(Vu &s, const Dec &d)
    {
        const float v = ftf(s, d);
        s.queueQ(sqrtHost(std::fabs(v)), 7u, v < 0.0f ? 0x10u : 0u);
    }
    void loRsqrt(Vu &s, const Dec &d)
    {
        const float num = fsf(s, d), radicand = ftf(s, d);
        const float den = sqrtHost(std::fabs(radicand));
        if (den != 0.0f)
            s.queueQ(divHost(num, den), 13u, radicand < 0.0f ? 0x10u : 0u);
        else
            s.queueQ(std::signbit(num) ? -kFloatMax : kFloatMax, 13u, num == 0.0f ? 0x10u : 0x20u);
    }

    float poly(float x, const float *c, int n)
    {
        float v = c[n - 1];
        for (int i = n - 2; i >= 0; --i)
            v = c[i] + x * v;
        return v;
    }
    float vuEatan(float v)
    {
        static constexpr float c[] = {0.999999344348907f, -0.333298563957214f, 0.199465364217758f, -0.13085337519646f,
                                      0.096420042216778f, -0.055909886956215f, 0.021861229091883f, -0.004054057877511f};
        return 0.785398185253143f + v * poly(v * v, c, 8);
    }
    float vuEsin(float v)
    {
        static constexpr float c[] = {1.0f, -0.166666567325592f, 0.008333025500178f, -0.000198074136279f, 0.000002601886990f};
        return v * poly(v * v, c, 5);
    }
    float vuEexp(float v)
    {
        static constexpr float c[] = {0.249998688697815f, 0.031257584691048f, 0.002591371303424f,
                                      0.000171562001924f, 0.000005430199963f, 0.000000690600018f};
        float x = 1.0f + v * poly(v, c, 6);
        x *= x;
        x *= x;
        return x != 0.0f ? divHost(1.0f, x) : kFloatMax;
    }

    template <int Op>
    void loEfu(Vu &s, const Dec &d)
    {
        const auto squares = [&]
        {
            const float x = operandS(s, d, 0), y = operandS(s, d, 1), z = operandS(s, d, 2);
            return x * x + y * y + z * z;
        };
        const auto reciprocal = [](float v) { return v != 0.0f ? divHost(1.0f, v) : v; };
        if constexpr (Op == 0x70)
            s.queueP(squares(), 11u);
        else if constexpr (Op == 0x71)
            s.queueP(reciprocal(squares()), 18u);
        else if constexpr (Op == 0x72)
            s.queueP(sqrtHost(squares()), 18u);
        else if constexpr (Op == 0x73)
            s.queueP(reciprocal(sqrtHost(squares())), 24u);
        else if constexpr (Op == 0x74 || Op == 0x75)
        {
            const float x = operandS(s, d, 0), y = operandS(s, d, Op == 0x74 ? 1 : 2);
            s.queueP(x != 0.0f ? vuEatan(divHost(y, x)) : 0.0f, 54u);
        }
        else if constexpr (Op == 0x76)
            s.queueP(operandS(s, d, 0) + operandS(s, d, 1) + operandS(s, d, 2) + operandS(s, d, 3), 12u);
        else if constexpr (Op == 0x78)
        {
            const float v = fsf(s, d);
            s.queueP(v >= 0.0f ? sqrtHost(v) : v, 12u);
        }
        else if constexpr (Op == 0x79)
        {
            const float v = fsf(s, d);
            s.queueP(v >= 0.0f ? reciprocal(sqrtHost(v)) : v, 18u);
        }
        else if constexpr (Op == 0x7A)
            s.queueP(reciprocal(fsf(s, d)), 12u);
        else if constexpr (Op == 0x7C)
            s.queueP(vuEsin(fsf(s, d)), 29u);
        else if constexpr (Op == 0x7D)
            s.queueP(vuEatan(fsf(s, d)), 54u);
        else
            s.queueP(vuEexp(fsf(s, d)), 44u);
    }

    void loXtop(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), s.top & 0x3FFu); }
    void loXitop(Vu &s, const Dec &d) { setVi(s, VIT(d.lower), s.itop & 0x3FFu); }
    void loXgkick(Vu &s, const Dec &d) { s.kick(static_cast<uint16_t>(s.vi[VIS(d.lower)])); }

    void Vu::kick(uint32_t qword)
    {
        const uint32_t start = (qword * 16u) & kDataMask;
        uint32_t bytes = 0u;
        for (bool eop = false; !eop;)
        {
            uint64_t tag;
            std::memcpy(&tag, data + ((start + bytes) & kDataMask), sizeof(tag));
            const uint64_t nloop = tag & 0x7FFFu;
            const uint32_t format = static_cast<uint32_t>(tag >> 58) & 3u;
            uint64_t nreg = tag >> 60;
            nreg = nreg == 0u ? 16u : nreg;
            uint64_t size = 16u;
            if (format == 0u)
                size += nloop * nreg * 16u;
            else if (format == 1u)
                size += ((nloop * nreg + 1u) & ~1ull) * 8u;
            else
                size += nloop * 16u;
            if (bytes + size > packet.size())
                return; // malformed packet, the reference engine drops it as well
            bytes += static_cast<uint32_t>(size);
            eop = ((tag >> 15) & 1u) != 0u;
        }
        kickReady = cycle + bytes / 8u;

        const uint8_t *source = data + start;
        if (start + bytes > PS2_VU1_DATA_SIZE)
        {
            for (uint32_t i = 0; i < bytes; i += 16u)
                std::memcpy(packet.data() + i, data + ((start + i) & kDataMask), 16u);
            source = packet.data();
        }
        if (capture)
        {
            capture->emplace_back(source, source + bytes);
            return;
        }
        _mm_setcsr(hostMxcsr);
        memory->submitGifPacket(GifPathId::Path1, source, bytes);
        _mm_setcsr(vuMxcsr);
    }

    // ---- decoding --------------------------------------------------------------------------------------

    template <Src S, bool A>
    OpFn arithBySource(uint32_t group)
    {
        switch (group)
        {
        case 0: return upArith<Arith::Add, S, A>;
        case 1: return upArith<Arith::Sub, S, A>;
        case 2: return upArith<Arith::Madd, S, A>;
        case 3: return upArith<Arith::Msub, S, A>;
        case 4: return upArith<Arith::Max, S, false>;
        case 5: return upArith<Arith::Mini, S, false>;
        default: return upArith<Arith::Mul, S, A>;
        }
    }

    template <bool A>
    OpFn arithBroadcast(uint32_t op)
    {
        switch (op & 3u)
        {
        case 0: return arithBySource<Src::X, A>(op >> 2);
        case 1: return arithBySource<Src::Y, A>(op >> 2);
        case 2: return arithBySource<Src::Z, A>(op >> 2);
        default: return arithBySource<Src::W, A>(op >> 2);
        }
    }

    template <bool A>
    OpFn arithOther(uint32_t op) // 0x1C..0x2F, shared layout of the VF and ACC forms
    {
        switch (op)
        {
        case 0x1C: return upArith<Arith::Mul, Src::Q, A>;
        case 0x1E: return upArith<Arith::Mul, Src::I, A>;
        case 0x20: return upArith<Arith::Add, Src::Q, A>;
        case 0x21: return upArith<Arith::Madd, Src::Q, A>;
        case 0x22: return upArith<Arith::Add, Src::I, A>;
        case 0x23: return upArith<Arith::Madd, Src::I, A>;
        case 0x24: return upArith<Arith::Sub, Src::Q, A>;
        case 0x25: return upArith<Arith::Msub, Src::Q, A>;
        case 0x26: return upArith<Arith::Sub, Src::I, A>;
        case 0x27: return upArith<Arith::Msub, Src::I, A>;
        case 0x28: return upArith<Arith::Add, Src::Vt, A>;
        case 0x29: return upArith<Arith::Madd, Src::Vt, A>;
        case 0x2A: return upArith<Arith::Mul, Src::Vt, A>;
        case 0x2C: return upArith<Arith::Sub, Src::Vt, A>;
        case 0x2D: return upArith<Arith::Msub, Src::Vt, A>;
        case 0x2E: return upOuter<!A>;
        default: return nullptr;
        }
    }

    void addRead(Dec &d, uint32_t reg, uint32_t lanes)
    {
        if (reg != 0u && lanes != 0u && d.rdCount < 4u)
        {
            d.rdReg[d.rdCount] = static_cast<uint8_t>(reg);
            d.rdMask[d.rdCount++] = static_cast<uint8_t>(lanes);
        }
    }
    inline uint32_t laneBit(uint32_t component) { return 8u >> (component & 3u); }

    bool decodeUpper(Dec &d)
    {
        const uint32_t u = d.upper;
        const uint32_t op = u & 0x3Fu;
        d.dest = static_cast<uint8_t>((u >> 21) & 15u);
        d.ft = static_cast<uint8_t>((u >> 16) & 31u);
        d.fs = static_cast<uint8_t>((u >> 11) & 31u);
        d.fd = static_cast<uint8_t>((u >> 6) & 31u);
        if (op < 0x30u)
        {
            addRead(d, d.fs, d.dest);
            if (op < 0x1Cu)
            {
                d.up = arithBroadcast<false>(op);
                addRead(d, d.ft, laneBit(op));
            }
            else
            {
                if (op >= 0x28u)
                    addRead(d, d.ft, op == 0x2Eu ? 0xEu : d.dest);
                if (op == 0x1Du)
                    d.up = upArith<Arith::Max, Src::I, false>;
                else if (op == 0x1Fu)
                    d.up = upArith<Arith::Mini, Src::I, false>;
                else if (op == 0x2Bu)
                    d.up = upArith<Arith::Max, Src::Vt, false>;
                else if (op == 0x2Fu)
                    d.up = upArith<Arith::Mini, Src::Vt, false>;
                else
                    d.up = arithOther<false>(op);
            }
            d.upReg = d.fd;
            d.upMask = d.dest;
            return d.up != nullptr;
        }
        if (op < 0x3Cu)
            return false;

        const uint32_t sp = (u & 3u) | ((u >> 4) & 0x7Cu);
        if (sp == 0x2Fu || sp == 0x30u)
        {
            d.up = upNop;
            return true;
        }
        if (sp == 0x1Fu)
        {
            d.up = upClip;
            addRead(d, d.fs, 0xEu);
            addRead(d, d.ft, 0x1u);
            return true;
        }
        if ((sp >= 0x10u && sp <= 0x17u) || sp == 0x1Du)
        {
            static constexpr OpFn convert[8] = {upItof<0>, upItof<4>, upItof<12>, upItof<15>,
                                                upFtoi<0>, upFtoi<4>, upFtoi<12>, upFtoi<15>};
            d.up = sp == 0x1Du ? upAbs : convert[sp - 0x10u];
            addRead(d, d.fs, d.dest);
            d.upReg = d.ft;
            d.upMask = d.dest;
            return true;
        }
        addRead(d, d.fs, d.dest);
        if (sp < 0x10u || (sp >= 0x18u && sp <= 0x1Bu))
        {
            d.up = arithBroadcast<true>(sp);
            addRead(d, d.ft, laneBit(sp));
        }
        else
        {
            d.up = arithOther<true>(sp);
            if (sp >= 0x28u)
                addRead(d, d.ft, sp == 0x2Eu ? 0xEu : d.dest);
        }
        return d.up != nullptr;
    }

    bool decodeLower(Dec &d)
    {
        const uint32_t l = d.lower;
        const uint32_t vfS = (l >> 11) & 31u, vfT = (l >> 16) & 31u, dest = (l >> 21) & 15u;
        const auto readVi = [&](uint32_t reg) { d.viRead |= static_cast<uint16_t>((1u << reg) & 0xFFFEu); };
        const auto writeVf = [&](uint32_t reg)
        {
            d.loReg = static_cast<uint8_t>(reg);
            d.loMask = static_cast<uint8_t>(reg == 0u ? 0u : dest);
        };
        d.lo = nullptr;
        if (l == 0u || l == 0x8000033Cu)
        {
            d.lo = loNop;
            return true;
        }
        switch (l >> 25)
        {
        case 0x00: d.lo = loLq; readVi(VIS(l)); writeVf(vfT); return true;
        case 0x01: d.lo = loSq; readVi(VIT(l)); addRead(d, vfS, dest); return true;
        case 0x04: d.lo = loIlw; readVi(VIS(l)); d.loadVi = static_cast<uint8_t>(VIT(l)); return true;
        case 0x05: d.lo = loIsw; readVi(VIS(l)); readVi(VIT(l)); return true;
        case 0x08: d.lo = loIaddiu; d.aluVi = true; readVi(VIS(l)); return true;
        case 0x09: d.lo = loIsubiu; d.aluVi = true; readVi(VIS(l)); return true;
        case 0x10: d.lo = loFceq; return true;
        case 0x11: d.lo = loFcset; return true;
        case 0x12: d.lo = loFcand; return true;
        case 0x13: d.lo = loFcor; return true;
        case 0x14: d.lo = loFseq; return true;
        case 0x15: d.lo = loFsset; return true;
        case 0x16: d.lo = loFsand; return true;
        case 0x17: d.lo = loFsor; return true;
        case 0x18: d.lo = loFmeq; readVi(VIS(l)); return true;
        case 0x1A: d.lo = loFmand; readVi(VIS(l)); return true;
        case 0x1B: d.lo = loFmor; readVi(VIS(l)); return true;
        case 0x1C: d.lo = loFcget; return true;
        case 0x20: d.lo = loB; return true;
        case 0x21: d.lo = loBal; return true;
        case 0x24: d.lo = loJr; readVi(VIS(l)); return true;
        case 0x25: d.lo = loJalr; readVi(VIS(l)); return true;
        case 0x28: d.lo = loIbeq; readVi(VIS(l)); readVi(VIT(l)); return true;
        case 0x29: d.lo = loIbne; readVi(VIS(l)); readVi(VIT(l)); return true;
        case 0x2C: d.lo = loIbltz; readVi(VIS(l)); return true;
        case 0x2D: d.lo = loIbgtz; readVi(VIS(l)); return true;
        case 0x2E: d.lo = loIblez; readVi(VIS(l)); return true;
        case 0x2F: d.lo = loIbgez; readVi(VIS(l)); return true;
        case 0x40: break;
        default: return false;
        }
        switch (l & 0x3Fu)
        {
        case 0x30: d.lo = loIadd; break;
        case 0x31: d.lo = loIsub; break;
        case 0x34: d.lo = loIand; break;
        case 0x35: d.lo = loIor; break;
        case 0x32: d.lo = loIaddi; d.aluVi = true; readVi(VIS(l)); return true;
        default: break;
        }
        if (d.lo)
        {
            d.aluVi = true;
            readVi(VIS(l));
            readVi(VIT(l));
            return true;
        }
        if ((l & 0x3Fu) < 0x3Cu)
            return false;
        const uint32_t sp = (l & 3u) | ((l >> 4) & 0x7Cu);
        const auto efu = [&](OpFn fn, uint32_t lanes)
        {
            d.lo = fn;
            d.kind = KEfu;
            addRead(d, vfS, lanes);
            return true;
        };
        const uint32_t fsfLane = laneBit(l >> 21), ftfLane = laneBit(l >> 23);
        switch (sp)
        {
        case 0x30: d.lo = loMove; addRead(d, vfS, dest); writeVf(vfT); return true;
        case 0x31: d.lo = loMr32; addRead(d, vfS, 0xFu); writeVf(vfT); return true;
        case 0x34: d.lo = loLqi; d.aluVi = true; readVi(VIS(l)); writeVf(vfT); return true;
        case 0x35: d.lo = loSqi; d.aluVi = true; readVi(VIT(l)); addRead(d, vfS, dest); return true;
        case 0x36: d.lo = loLqd; d.aluVi = true; readVi(VIS(l)); writeVf(vfT); return true;
        case 0x37: d.lo = loSqd; d.aluVi = true; readVi(VIT(l)); addRead(d, vfS, dest); return true;
        case 0x38: d.lo = loDiv; d.kind = KFdiv; addRead(d, vfS, fsfLane); addRead(d, vfT, ftfLane); return true;
        case 0x39: d.lo = loSqrt; d.kind = KFdiv; addRead(d, vfT, ftfLane); return true;
        case 0x3A: d.lo = loRsqrt; d.kind = KFdiv; addRead(d, vfS, fsfLane); addRead(d, vfT, ftfLane); return true;
        case 0x3B: d.lo = loNop; d.kind = KWaitQ; return true;
        case 0x3C: d.lo = loMtir; d.aluVi = true; addRead(d, vfS, fsfLane); return true;
        case 0x3D: d.lo = loMfir; readVi(VIS(l)); writeVf(vfT); return true;
        case 0x3E: d.lo = loIlwr; readVi(VIS(l)); d.loadVi = static_cast<uint8_t>(VIT(l)); return true;
        case 0x3F: d.lo = loIswr; readVi(VIS(l)); readVi(VIT(l)); return true;
        case 0x40: d.lo = loRnext; writeVf(vfT); return true;
        case 0x41: d.lo = loRget; writeVf(vfT); return true;
        case 0x42: d.lo = loRinit; addRead(d, vfS, fsfLane); return true;
        case 0x43: d.lo = loRxor; addRead(d, vfS, fsfLane); return true;
        case 0x64: d.lo = loMfp; writeVf(vfT); return true;
        case 0x68: d.lo = loXtop; return true;
        case 0x69: d.lo = loXitop; return true;
        case 0x6C: d.lo = loXgkick; d.kind = KKick; readVi(VIS(l)); return true;
        case 0x70: return efu(loEfu<0x70>, 0xEu);
        case 0x71: return efu(loEfu<0x71>, 0xEu);
        case 0x72: return efu(loEfu<0x72>, 0xEu);
        case 0x73: return efu(loEfu<0x73>, 0xEu);
        case 0x74: return efu(loEfu<0x74>, 0xCu);
        case 0x75: return efu(loEfu<0x75>, 0xAu);
        case 0x76: return efu(loEfu<0x76>, 0xFu);
        case 0x78: return efu(loEfu<0x78>, fsfLane);
        case 0x79: return efu(loEfu<0x79>, fsfLane);
        case 0x7A: return efu(loEfu<0x7A>, fsfLane);
        case 0x7B: d.lo = loNop; d.kind = KWaitP; return true;
        case 0x7C: return efu(loEfu<0x7C>, fsfLane);
        case 0x7D: return efu(loEfu<0x7D>, fsfLane);
        case 0x7E: return efu(loEfu<0x7E>, fsfLane);
        default: return false;
        }
    }

    uint32_t aluTarget(uint32_t l)
    {
        const uint32_t op = l >> 25;
        if (op == 0x08u || op == 0x09u)
            return VIT(l);
        if ((l & 0x3Fu) == 0x32u)
            return VIT(l);
        if ((l & 0x3Fu) < 0x3Cu)
            return VID(l);
        const uint32_t sp = (l & 3u) | ((l >> 4) & 0x7Cu);
        return sp == 0x34u || sp == 0x36u ? VIS(l) : VIT(l);
    }

    bool readsFlags(uint32_t l)
    {
        const uint32_t op = l >> 25;
        return op == 0x14u || op == 0x16u || op == 0x17u || op == 0x18u || op == 0x1Au || op == 0x1Bu;
    }
}

namespace
{
    const Vu1AotProgram *const *g_aotPrograms = nullptr;
    uint32_t g_aotCount = 0u;
}

void registerVu1Aot(const Vu1AotProgram *const *programs, uint32_t count)
{
    g_aotPrograms = programs;
    g_aotCount = count;
}

struct Vu1FastEngine::Impl
{
    Vu s;
    // The compiled program loaded at address 0, if any (PS2X_VU1_AOT=0 interprets everything).
    const Vu1AotProgram *aot = nullptr;
    bool aotEnabled = true;
    uint64_t compiled = 0;
    std::unordered_set<uint64_t> missing;
    Vu1AotState native{};
    std::vector<Dec> code = std::vector<Dec>(kPairs);
    std::vector<uint8_t> image = std::vector<uint8_t>(kCodeSize, 0xFFu);
    uint64_t generation = ~0ull;
    bool codeReadsFlags = true;
    bool verify = false;
    bool stats = false;
    uint64_t pairs = 0, cycles = 0, programs = 0, mismatches = 0;
    double seconds = 0.0;
    uint64_t dumpGeneration = ~0ull, dumpHash = 0;
    std::unordered_set<uint64_t> dumped;
    std::chrono::steady_clock::time_point lastReport = std::chrono::steady_clock::now();

    Impl()
    {
        std::memset(static_cast<void *>(&s.vf), 0, sizeof(s.vf));
        std::memset(s.vi, 0, sizeof(s.vi));
        s.acc = _mm_setzero_ps();
        verify = std::getenv("PS2X_VU1_VERIFY") != nullptr;
        stats = std::getenv("PS2X_PERF_LOG") != nullptr;
        const char *setting = std::getenv("PS2X_VU1_AOT");
        aotEnabled = !setting || setting[0] != '0';
    }

    static Dec decode(uint32_t lower, uint32_t upper)
    {
        Dec d;
        d.lower = lower;
        d.upper = upper;
        d.iBit = (upper & 0x80000000u) != 0u;
        d.eBit = (upper & 0x40000000u) != 0u;
        d.valid = decodeUpper(d);
        if (d.iBit)
            d.lo = loNop;
        else
            d.valid = decodeLower(d) && d.valid;
        if (d.upReg != 0u && d.loReg == d.upReg)
        {
            d.loMask = 0u; // the upper result wins the whole register
            d.loReg = 0u;
        }
        d.special = d.iBit || d.kind != KNone || d.loadVi != 0u;
        return d;
    }

    void refresh(const PS2Memory &memory)
    {
        const uint64_t current = memory.getVU1CodeGeneration();
        if (current == generation)
            return;
        const bool first = generation == ~0ull;
        generation = current;
        const uint8_t *source = memory.getVU1Code();
        // The game sends the same programs again and again.
        if (!first && std::memcmp(image.data(), source, kCodeSize) == 0)
            return;
        for (uint32_t pc = 0; pc < kCodeSize; pc += 8u)
        {
            if ((pc & 255u) == 0u && !first && std::memcmp(image.data() + pc, source + pc, 256u) == 0)
            {
                pc += 256u - 8u;
                continue;
            }
            if (std::memcmp(image.data() + pc, source + pc, 8u) == 0 && code[pc / 8u].up)
                continue;
            uint32_t words[2];
            std::memcpy(words, source + pc, 8u);
            code[pc / 8u] = decode(words[0], words[1]);
        }
        std::memcpy(image.data(), source, kCodeSize);
        aot = nullptr;
        for (uint32_t i = 0; aotEnabled && i < g_aotCount; ++i)
            if ((!aot || g_aotPrograms[i]->bytes > aot->bytes) && std::memcmp(source, g_aotPrograms[i]->code, g_aotPrograms[i]->bytes) == 0)
                aot = g_aotPrograms[i];
        codeReadsFlags = false;
        for (const Dec &d : code)
            codeReadsFlags = codeReadsFlags || (!d.iBit && readsFlags(d.lower));
    }

    // PS2X_VU1_DUMP=<dir> keeps every distinct microcode image with the entry points used, as input for the
    // ahead-of-time compiler (tools/vu1_aot.py).
    void dump(uint32_t entry)
    {
        static const char *directory = std::getenv("PS2X_VU1_DUMP");
        if (!directory)
            return;
        if (dumpGeneration != generation)
        {
            dumpGeneration = generation;
            dumpHash = 1469598103934665603ull;
            for (uint8_t byte : image)
                dumpHash = (dumpHash ^ byte) * 1099511628211ull;
        }
        if (!dumped.insert(dumpHash ^ (static_cast<uint64_t>(entry) * 0x9E3779B97F4A7C15ull)).second)
            return;
        char path[512];
        std::snprintf(path, sizeof(path), "%s/%016llx.vu1", directory, static_cast<unsigned long long>(dumpHash));
        if (std::FILE *file = std::fopen(path, "wb"))
        {
            std::fwrite(image.data(), 1u, image.size(), file);
            std::fclose(file);
        }
        std::snprintf(path, sizeof(path), "%s/%016llx.txt", directory, static_cast<unsigned long long>(dumpHash));
        if (std::FILE *file = std::fopen(path, "a"))
        {
            std::fprintf(file, "%04x\n", entry);
            std::fclose(file);
        }
    }

    void stallUntil(uint32_t cycle)
    {
        if (cycle > s.cycle)
            s.cycle = cycle;
    }

    void stallSpecial(const Dec &d)
    {
        switch (d.kind)
        {
        case KFdiv:
        case KWaitQ:
            if (s.qPending)
            {
                stallUntil(s.qReady);
                (void)(s.trackMac ? readStatus(s) : 0u);
                s.settleQ();
            }
            break;
        case KEfu:
            stallUntil(s.efuReady);
            s.settleP();
            break;
        case KWaitP:
            if (s.pCount != 0u)
                stallUntil(s.pReady[s.pCount - 1u]);
            s.settleP();
            break;
        case KKick:
            stallUntil(s.kickReady);
            break;
        default:
            break;
        }
    }

    // False if the program ran into an instruction it cannot decode or never ended.
    bool execute()
    {
        const __m128 vf0 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
        const uint32_t firstCycle = s.cycle;
        uint32_t ending = 0u;
        for (;;)
        {
            const Dec &d = code[s.pc / 8u];
            if (!d.valid)
                return false;

            // Interlocks.
            __m128i ready = _mm_setzero_si128();
            for (uint32_t i = 0; i < d.rdCount; ++i)
                ready = _mm_max_epi32(ready, _mm_and_si128(s.vfReady[d.rdReg[i]], laneMaskI(d.rdMask[i])));
            if (_mm_movemask_epi8(_mm_cmpgt_epi32(ready, _mm_set1_epi32(static_cast<int>(s.cycle)))) != 0)
            {
                ready = _mm_max_epi32(ready, _mm_shuffle_epi32(ready, _MM_SHUFFLE(1, 0, 3, 2)));
                ready = _mm_max_epi32(ready, _mm_shuffle_epi32(ready, _MM_SHUFFLE(2, 3, 0, 1)));
                s.cycle = static_cast<uint32_t>(_mm_cvtsi128_si32(ready));
            }
            if ((d.viRead & s.viBusy) != 0u)
            {
                for (uint32_t reg = 1; reg < 16u; ++reg)
                    if (((d.viRead & s.viBusy) >> reg) & 1u)
                        stallUntil(s.viReady[reg]);
                for (uint32_t reg = 1; reg < 16u; ++reg)
                    if (s.viReady[reg] <= s.cycle)
                        s.viBusy &= ~(1u << reg);
            }
            if (d.special)
                stallSpecial(d);

            // Both halves read the state from before the pair; the upper result is committed last.
            d.up(s, d);
            d.lo(s, d);
            if (d.special)
            {
                if (d.iBit)
                {
                    float value;
                    std::memcpy(&value, &d.lower, 4);
                    s.i = clampHuge(value);
                }
                if (d.loadVi != 0u)
                {
                    s.viReady[d.loadVi] = s.cycle + 4u;
                    s.viBusy |= 1u << d.loadVi;
                }
            }
            const __m128i done = _mm_set1_epi32(static_cast<int>(s.cycle + 4u));
            if (d.loMask != 0u)
                s.vfReady[d.loReg] = _mm_blendv_epi8(s.vfReady[d.loReg], done, laneMaskI(d.loMask));
            if (d.upReg != 0u)
            {
                s.vf[d.upReg] = _mm_blendv_ps(s.vf[d.upReg], s.upResult, laneMask(d.upMask));
                s.vfReady[d.upReg] = _mm_blendv_epi8(s.vfReady[d.upReg], done, laneMaskI(d.upMask));
            }
            s.vf[0] = vf0;

            s.branchBackupReg = 0u;
            if (d.aluVi)
            {
                s.branchBackupReg = aluTarget(d.lower);
                s.branchBackup = s.aluOld;
            }

            s.pc = (s.pc + 8u) & (kCodeSize - 1u);
            if (s.branchDelay != 0u && --s.branchDelay == 0u)
                s.pc = s.branchTarget;
            ++s.cycle;
            ++pairs;

            if (ending != 0u)
                return true;
            if (d.eBit)
                ending = 1u;
            if (s.cycle - firstCycle > kMaxCycles)
                return false;
        }
    }

    // Runs compiled code from the current state. Returns whether the program ended; if not, the state is
    // where the interpreter has to go on.
    bool runCompiled()
    {
        if (!aot)
            return false;
        Vu1AotState &n = native;
        std::memcpy(n.vf, s.vf, sizeof(n.vf));
        std::memcpy(n.vi, s.vi, sizeof(n.vi));
        n.acc = s.acc;
        n.q = s.q;
        n.p = s.p;
        n.i = s.i;
        n.r = s.r;
        n.mac = s.mac.newest();
        n.status = s.status.newest();
        n.clip = s.clip.newest();
        n.top = s.top;
        n.itop = s.itop;
        n.budget = 1 << 20;
        n.data = s.data;
        n.owner = &s;
        n.kick = [](void *owner, uint32_t qword) { static_cast<Vu *>(owner)->kick(qword); };
        if (!aot->run(n, s.pc / 8u))
        {
            // Worth adding to the compiler's --entries list.
            if (stats && missing.insert((static_cast<uint64_t>(aot->bytes) << 32u) | s.pc).second)
                std::fprintf(stderr, "[vu1] entry %04x of a %u-byte program is not compiled\n", s.pc, aot->bytes);
            return false;
        }
        ++compiled;
        std::memcpy(s.vf, n.vf, sizeof(n.vf));
        std::memcpy(s.vi, n.vi, sizeof(n.vi));
        s.vi[0] = 0;
        s.acc = n.acc;
        s.q = n.q;
        s.p = n.p;
        s.i = n.i;
        s.r = n.r;
        s.mac.reset(n.mac);
        s.status.reset(n.status);
        s.clip.reset(n.clip);
        s.pc = n.pc;
        return n.ended;
    }

    void begin(uint32_t startPc, uint32_t top, uint32_t itop, bool resume)
    {
        // Every pipeline drained at the previous E bit, so timing restarts from zero.
        s.cycle = 0;
        for (__m128i &ready : s.vfReady)
            ready = _mm_setzero_si128();
        std::memset(s.viReady, 0, sizeof(s.viReady));
        s.viBusy = 0;
        s.qReady = s.efuReady = s.kickReady = 0;
        s.pReady = {};
        s.branchDelay = 0;
        s.branchBackupReg = 0;
        const uint32_t mac = s.mac.newest(), status = s.status.newest(), clip = s.clip.newest();
        s.mac.reset(mac);
        s.status.reset(status);
        s.clip.reset(clip);
        s.top = top;
        s.itop = itop;
        if (!resume)
            s.pc = startPc & (kCodeSize - 1u) & ~7u;
        s.trackMac = codeReadsFlags;
    }

    void finish()
    {
        s.cycle += 64u; // longer than any latency: drains Q and P
        if (s.qPending && s.trackMac)
            (void)readStatus(s);
        s.settleQ();
        s.settleP();
    }
};

Vu1FastEngine::Vu1FastEngine() : m_impl(std::make_unique<Impl>()) {}
Vu1FastEngine::~Vu1FastEngine() = default;

bool Vu1FastEngine::run(VU1Interpreter &reference, PS2Memory &memory, GS &gs, uint32_t startPc, uint32_t top, uint32_t itop, bool resume)
{
    Impl &m = *m_impl;
    Vu &s = m.s;
    VU1State &state = reference.state();
    if (state.dBitEnabled || state.tBitEnabled)
        return false;

    m.refresh(memory);

    // The reference state stays authoritative between programs (savestates, debugger, fallback).
    for (uint32_t i = 0; i < 32u; ++i)
        s.vf[i] = _mm_loadu_ps(state.vf[i]);
    s.vf[0] = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);
    std::memcpy(s.vi, state.vi, sizeof(s.vi));
    s.vi[0] = 0;
    s.acc = clampHuge(_mm_loadu_ps(state.acc));
    s.q = clampHuge(state.q);
    s.p = state.p;
    s.i = clampHuge(state.i);
    s.r = state.r;
    s.qPending = false;
    s.pCount = 0;
    s.mac.reset(state.mac);
    s.status.reset(state.status);
    s.clip.reset(state.clip);
    s.pc = state.pc & (kCodeSize - 1u);
    s.memory = &memory;
    s.data = memory.getVU1Data();

    std::vector<uint8_t> referenceData, inputData;
    std::vector<std::vector<uint8_t>> packets;
    if (m.verify)
    {
        inputData.assign(s.data, s.data + PS2_VU1_DATA_SIZE);
        s.data = inputData.data();
        s.capture = &packets;
    }

    m.begin(startPc, top, itop, resume);
    const uint32_t entryPc = s.pc;
    m.dump(entryPc);
    const auto started = m.stats ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t pairsBefore = m.pairs;
    s.hostMxcsr = _mm_getcsr();
    // Round toward zero, flush denormal inputs and results: the VU's arithmetic.
    s.vuMxcsr = (s.hostMxcsr & ~0x6000u) | 0x6000u | 0x8040u;
    _mm_setcsr(s.vuMxcsr);
    const bool ok = m.runCompiled() || m.execute();
    if (ok)
        m.finish();
    _mm_setcsr(s.hostMxcsr);

    if (m.stats)
    {
        const auto now = std::chrono::steady_clock::now();
        m.seconds += std::chrono::duration<double>(now - started).count();
        m.cycles += s.cycle;
        ++m.programs;
        const double elapsed = std::chrono::duration<double>(now - m.lastReport).count();
        if (elapsed >= 5.0)
        {
            std::fprintf(stderr, "[vu1] programs/s=%.0f pairs/s=%.2fM cycles/s=%.2fM busy=%.1f%% compiled=%.1f%%\n",
                         static_cast<double>(m.programs) / elapsed, static_cast<double>(m.pairs) / elapsed / 1e6,
                         static_cast<double>(m.cycles) / elapsed / 1e6, m.seconds / elapsed * 100.0,
                         100.0 * static_cast<double>(m.compiled) / static_cast<double>(m.programs));
            m.compiled = 0;
            m.pairs = m.cycles = m.programs = 0;
            m.seconds = 0.0;
            m.lastReport = now;
        }
    }
    (void)pairsBefore;

    if (!ok)
    {
        static uint32_t reports = 0u;
        if (reports++ < 16u)
            std::fprintf(stderr, "[vu1] program at %04x stopped at %04x (lower=%08x upper=%08x)\n",
                         entryPc, s.pc, m.code[s.pc / 8u].lower, m.code[s.pc / 8u].upper);
    }

    const auto store = [&](VU1State &out)
    {
        for (uint32_t i = 0; i < 32u; ++i)
            _mm_storeu_ps(out.vf[i], s.vf[i]);
        std::memcpy(out.vi, s.vi, sizeof(s.vi));
        _mm_storeu_ps(out.acc, s.acc);
        out.q = s.q;
        out.p = s.p;
        out.i = s.i;
        out.r = s.r;
        out.pc = s.pc;
        out.mac = s.mac.newest();
        out.status = s.status.newest();
        out.clip = s.clip.newest();
        out.top = top;
        out.itop = itop;
        out.ebit = false;
        out.stoppedByD = out.stoppedByT = false;
        out.branchPending = false;
    };

    if (!m.verify)
    {
        store(state);
        return true;
    }

    // Verification: the reference engine produces the visible result, the fast one is compared with it.
    s.capture = nullptr;
    VU1State fast{};
    store(fast);
    std::vector<std::vector<uint8_t>> expected;
    if (resume)
        reference.resume(memory.getVU1Code(), kCodeSize, memory.getVU1Data(), PS2_VU1_DATA_SIZE, gs, &memory, top, itop, 1u << 24);
    else
        reference.execute(memory.getVU1Code(), kCodeSize, memory.getVU1Data(), PS2_VU1_DATA_SIZE, gs, &memory, startPc, top, itop, 1u << 24);

    char what[64] = {};
    // Saturated intermediates may round differently in the last bits; only report what could be seen.
    const auto close = [](float a, float b)
    {
        const float difference = std::fabs(a - b);
        return difference <= 1.0e-4f * std::max(std::fabs(a), std::fabs(b)) || difference < 1.0e-6f;
    };
    const VU1State &ref = reference.state();
    for (uint32_t i = 1; i < 32u && !what[0]; ++i)
        for (uint32_t c = 0; c < 4u && !what[0]; ++c)
            if (std::memcmp(&fast.vf[i][c], &ref.vf[i][c], 4) != 0 && !close(fast.vf[i][c], ref.vf[i][c]))
                std::snprintf(what, sizeof(what), "vf%u.%c %.9g != %.9g", i, "xyzw"[c], fast.vf[i][c], ref.vf[i][c]);
    for (uint32_t i = 1; i < 16u && !what[0]; ++i)
        if (static_cast<int16_t>(fast.vi[i]) != static_cast<int16_t>(ref.vi[i]))
            std::snprintf(what, sizeof(what), "vi%u %x != %x", i, fast.vi[i], ref.vi[i]);
    if (!what[0] && fast.pc != ref.pc)
        std::snprintf(what, sizeof(what), "pc %x != %x", fast.pc, ref.pc);
    if (!what[0])
        for (uint32_t i = 0; i < PS2_VU1_DATA_SIZE && !what[0]; i += 4u)
            if (std::memcmp(inputData.data() + i, memory.getVU1Data() + i, 4u) != 0)
            {
                uint32_t a, b;
                std::memcpy(&a, inputData.data() + i, 4u);
                std::memcpy(&b, memory.getVU1Data() + i, 4u);
                float fa, fb;
                std::memcpy(&fa, &a, 4u);
                std::memcpy(&fb, &b, 4u);
                // Packet fields are 12.4 fixed point or bytes: allow one unit.
                if (((a | b) & 0x7FFFFFFFu) != 0u && !close(fa, fb) && static_cast<uint32_t>(a - b + 1u) > 2u)
                    std::snprintf(what, sizeof(what), "mem[%03x.%c] %08x != %08x", i / 16u, "xyzw"[(i / 4u) & 3u], a, b);
            }
    static uint64_t checked = 0;
    ++checked;
    if (what[0] && m.mismatches++ < 40u)
        std::fprintf(stderr, "[vu1-verify] #%llu size=%u entry=%04x: %s\n", static_cast<unsigned long long>(checked), m.aot ? m.aot->bytes : 0u, entryPc, what);
    if (checked % 5000u == 0u)
        std::fprintf(stderr, "[vu1-verify] %llu programs, %llu mismatches\n", static_cast<unsigned long long>(checked), static_cast<unsigned long long>(m.mismatches));
    return true;
}
