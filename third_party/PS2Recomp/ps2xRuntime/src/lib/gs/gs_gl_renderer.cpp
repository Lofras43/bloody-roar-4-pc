#include "gs_gl_renderer.h"
#include "texture_hd.h"
#include "Replay.h"
#include "WideView.h"

#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <thread>
#include <unordered_map>
#include <vector>

// The few GLFW calls needed; raylib carries the library.
extern "C"
{
    struct GLFWwindow;
    GLFWwindow *glfwGetCurrentContext(void);
    void glfwMakeContextCurrent(GLFWwindow *window);
    GLFWwindow *glfwCreateWindow(int width, int height, const char *title, void *monitor, GLFWwindow *share);
    void glfwDefaultWindowHints(void);
    void glfwWindowHint(int hint, int value);
    void (*glfwGetProcAddress(const char *name))(void);
}

#if defined(_WIN32) && !defined(_WIN64)
#define GS_GL_CALL __stdcall
#else
#define GS_GL_CALL
#endif

namespace
{
    using GLenum = unsigned;
    using GLsync = struct GsGlSync *;

    enum : GLenum
    {
        kTriangles = 0x0004,
        kNever = 0x0200, kAlways = 0x0207, kGreater = 0x0204, kGequal = 0x0206,
        kZero = 0, kOne = 1, kDstAlpha = 0x0304, kSrc1Color = 0x88F9,
        kFuncAdd = 0x8006, kFuncReverseSubtract = 0x800B,
        kBlend = 0x0BE2, kDepthTest = 0x0B71, kScissorTest = 0x0C11, kDepthClamp = 0x864F, kCullFace = 0x0B44, kDither = 0x0BD0,
        kTexture2D = 0x0DE1, kTexture0 = 0x84C0,
        kMinFilter = 0x2801, kMagFilter = 0x2800, kWrapS = 0x2802, kWrapT = 0x2803, kMaxLevel = 0x813D,
        kNearest = 0x2600, kLinear = 0x2601, kClampToEdge = 0x812F,
        kUnsignedByte = 0x1401, kUnsignedShort = 0x1403, kUnsignedInt = 0x1405, kFloat = 0x1406,
        kRed = 0x1903, kRgba = 0x1908, kR8 = 0x8229, kRgba8 = 0x8058,
        kDepthComponent = 0x1902, kDepth16 = 0x81A5, kDepth24 = 0x81A6, kDepth32F = 0x8CAC,
        kFramebuffer = 0x8D40, kReadFramebuffer = 0x8CA8, kDrawFramebuffer = 0x8CA9, kColorAttachment0 = 0x8CE0, kDepthAttachment = 0x8D00,
        kFramebufferComplete = 0x8CD5, kColorBufferBit = 0x4000, kDepthBufferBit = 0x100,
        kArrayBuffer = 0x8892, kStreamDraw = 0x88E0,
        kVertexShader = 0x8B31, kFragmentShader = 0x8B30, kCompileStatus = 0x8B81, kLinkStatus = 0x8B82,
        kUnpackAlignment = 0x0CF5, kUnpackRowLength = 0x0CF2, kPackAlignment = 0x0D05,
        kSyncGpuCommandsComplete = 0x9117, kSyncFlushCommandsBit = 1, kTimeoutExpired = 0x911B,
        kRenderer = 0x1F01, kVersion = 0x1F02,
    };

    // Every entry point, by its name without the "gl".
#define GS_GL_FUNCTIONS(X)                                                                                             \
    X(const unsigned char *, GetString, (GLenum))                                                                      \
    X(GLenum, GetError, ())                                                                                            \
    X(void, Enable, (GLenum))                                                                                          \
    X(void, Disable, (GLenum))                                                                                         \
    X(void, Viewport, (int, int, int, int))                                                                            \
    X(void, Scissor, (int, int, int, int))                                                                             \
    X(void, ClearColor, (float, float, float, float))                                                                  \
    X(void, ClearDepth, (double))                                                                                      \
    X(void, Clear, (unsigned))                                                                                         \
    X(void, ColorMask, (unsigned char, unsigned char, unsigned char, unsigned char))                                   \
    X(void, DepthMask, (unsigned char))                                                                                \
    X(void, DepthFunc, (GLenum))                                                                                       \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                                                       \
    X(void, BlendEquationSeparate, (GLenum, GLenum))                                                                   \
    X(void, PixelStorei, (GLenum, int))                                                                                \
    X(void, ReadPixels, (int, int, int, int, GLenum, GLenum, void *))                                                  \
    X(void, GenTextures, (int, unsigned *))                                                                            \
    X(void, DeleteTextures, (int, const unsigned *))                                                                   \
    X(void, BindTexture, (GLenum, unsigned))                                                                           \
    X(void, ActiveTexture, (GLenum))                                                                                   \
    X(void, TexParameteri, (GLenum, GLenum, int))                                                                      \
    X(void, TexImage2D, (GLenum, int, int, int, int, int, GLenum, GLenum, const void *))                               \
    X(void, TexSubImage2D, (GLenum, int, int, int, int, int, GLenum, GLenum, const void *))                            \
    X(void, GenFramebuffers, (int, unsigned *))                                                                        \
    X(void, DeleteFramebuffers, (int, const unsigned *))                                                               \
    X(void, BindFramebuffer, (GLenum, unsigned))                                                                       \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, unsigned, int))                                             \
    X(GLenum, CheckFramebufferStatus, (GLenum))                                                                        \
    X(void, BlitFramebuffer, (int, int, int, int, int, int, int, int, unsigned, GLenum))                               \
    X(void, GenVertexArrays, (int, unsigned *))                                                                        \
    X(void, BindVertexArray, (unsigned))                                                                               \
    X(void, GenBuffers, (int, unsigned *))                                                                             \
    X(void, BindBuffer, (GLenum, unsigned))                                                                            \
    X(void, BufferData, (GLenum, ptrdiff_t, const void *, GLenum))                                                     \
    X(void, BufferSubData, (GLenum, ptrdiff_t, ptrdiff_t, const void *))                                               \
    X(void, EnableVertexAttribArray, (unsigned))                                                                       \
    X(void, VertexAttribPointer, (unsigned, int, GLenum, unsigned char, int, const void *))                            \
    X(void, DrawArrays, (GLenum, int, int))                                                                            \
    X(unsigned, CreateShader, (GLenum))                                                                                \
    X(void, ShaderSource, (unsigned, int, const char *const *, const int *))                                           \
    X(void, CompileShader, (unsigned))                                                                                 \
    X(void, GetShaderiv, (unsigned, GLenum, int *))                                                                    \
    X(void, GetShaderInfoLog, (unsigned, int, int *, char *))                                                          \
    X(unsigned, CreateProgram, ())                                                                                     \
    X(void, AttachShader, (unsigned, unsigned))                                                                        \
    X(void, BindAttribLocation, (unsigned, unsigned, const char *))                                                    \
    X(void, BindFragDataLocationIndexed, (unsigned, unsigned, unsigned, const char *))                                 \
    X(void, LinkProgram, (unsigned))                                                                                   \
    X(void, GetProgramiv, (unsigned, GLenum, int *))                                                                   \
    X(void, GetProgramInfoLog, (unsigned, int, int *, char *))                                                         \
    X(void, UseProgram, (unsigned))                                                                                    \
    X(int, GetUniformLocation, (unsigned, const char *))                                                               \
    X(void, Uniform1i, (int, int))                                                                                     \
    X(void, Uniform1f, (int, float))                                                                                   \
    X(void, Uniform2f, (int, float, float))                                                                            \
    X(void, Uniform4i, (int, int, int, int, int))                                                                      \
    X(GLsync, FenceSync, (GLenum, unsigned))                                                                           \
    X(void, DeleteSync, (GLsync))                                                                                      \
    X(GLenum, ClientWaitSync, (GLsync, unsigned, uint64_t))                                                            \
    X(void, WaitSync, (GLsync, unsigned, uint64_t))                                                                    \
    X(void, Flush, ())

    struct EveryGL
    {
#define GS_GL_MEMBER(ret, name, args) ret(GS_GL_CALL *name) args = nullptr;
        GS_GL_FUNCTIONS(GS_GL_MEMBER)
#undef GS_GL_MEMBER
        const char *load()
        {
#define GS_GL_LOAD(ret, name, args)                                                       \
    name = reinterpret_cast<ret(GS_GL_CALL *) args>(glfwGetProcAddress("gl" #name));       \
    if (!name)                                                                            \
        return "gl" #name;
            GS_GL_FUNCTIONS(GS_GL_LOAD)
#undef GS_GL_LOAD
            // OpenGL 4.4: memory of the card this side writes to directly.
            BufferStorage = reinterpret_cast<decltype(BufferStorage)>(glfwGetProcAddress("glBufferStorage"));
            MapBufferRange = reinterpret_cast<decltype(MapBufferRange)>(glfwGetProcAddress("glMapBufferRange"));
            return nullptr;
        }
        void(GS_GL_CALL *BufferStorage)(GLenum, ptrdiff_t, const void *, unsigned) = nullptr;
        void *(GS_GL_CALL *MapBufferRange)(GLenum, ptrdiff_t, ptrdiff_t, unsigned) = nullptr;
    };

    // Drivers take their time over every call, also over those that change nothing: these are left out here.
    struct GL : EveryGL
    {
        void BindFramebuffer(GLenum target, unsigned buffer)
        {
            const bool draw = target != kReadFramebuffer, read = target != kDrawFramebuffer;
            if ((!draw || m_draw == buffer) && (!read || m_read == buffer))
                return;
            EveryGL::BindFramebuffer(target, buffer);
            if (draw)
                m_draw = buffer;
            if (read)
                m_read = buffer;
        }
        void ActiveTexture(GLenum unit)
        {
            if (change(m_unit, unit - kTexture0))
                EveryGL::ActiveTexture(unit);
        }
        void BindTexture(GLenum target, unsigned texture)
        {
            if (m_unit >= 2u || change(m_textures[m_unit], texture))
                EveryGL::BindTexture(target, texture);
        }
        void DeleteTextures(int count, const unsigned *names)
        {
            EveryGL::DeleteTextures(count, names);
            m_textures = {kUnknown, kUnknown};
        }
        void DeleteFramebuffers(int count, const unsigned *names)
        {
            EveryGL::DeleteFramebuffers(count, names);
            m_draw = m_read = kUnknown;
        }
        void UseProgram(unsigned program)
        {
            if (change(m_program, program))
                EveryGL::UseProgram(program);
        }
        void BindVertexArray(unsigned array)
        {
            if (change(m_array, array))
                EveryGL::BindVertexArray(array);
        }
        void BindBuffer(GLenum target, unsigned buffer)
        {
            if (change(m_buffer, buffer))
                EveryGL::BindBuffer(target, buffer);
        }
        void Viewport(int x, int y, int w, int h)
        {
            if (change(m_viewport, {x, y, w, h}))
                EveryGL::Viewport(x, y, w, h);
        }
        void Scissor(int x, int y, int w, int h)
        {
            if (change(m_scissor, {x, y, w, h}))
                EveryGL::Scissor(x, y, w, h);
        }
        void Enable(GLenum what) { toggle(what, true); }
        void Disable(GLenum what) { toggle(what, false); }
        void DepthFunc(GLenum how)
        {
            if (change(m_depthFunc, how))
                EveryGL::DepthFunc(how);
        }
        void DepthMask(unsigned char on)
        {
            if (change(m_depthMask, static_cast<unsigned>(on)))
                EveryGL::DepthMask(on);
        }
        void ColorMask(unsigned char r, unsigned char g, unsigned char b, unsigned char a)
        {
            if (change(m_colorMask, {r, g, b, a}))
                EveryGL::ColorMask(r, g, b, a);
        }
        void BlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d)
        {
            if (change(m_blendFunc, {static_cast<int>(a), static_cast<int>(b), static_cast<int>(c), static_cast<int>(d)}))
                EveryGL::BlendFuncSeparate(a, b, c, d);
        }
        void BlendEquationSeparate(GLenum a, GLenum b)
        {
            if (change(m_blendEquation, {static_cast<int>(a), static_cast<int>(b), 0, 0}))
                EveryGL::BlendEquationSeparate(a, b);
        }

    private:
        static constexpr unsigned kUnknown = ~0u;
        template <typename T>
        static bool change(T &known, const T &wanted)
        {
            if (known == wanted)
                return false;
            known = wanted;
            return true;
        }
        void toggle(GLenum what, bool on)
        {
            for (auto &[known, state] : m_switches)
                if (known == what)
                {
                    if (state != on)
                        on ? EveryGL::Enable(what) : EveryGL::Disable(what);
                    state = on;
                    return;
                }
            on ? EveryGL::Enable(what) : EveryGL::Disable(what);
            m_switches.emplace_back(what, on);
        }
        using Four = std::array<int, 4>;
        unsigned m_draw = kUnknown, m_read = kUnknown, m_unit = kUnknown, m_program = kUnknown, m_array = kUnknown, m_buffer = kUnknown, m_depthFunc = kUnknown, m_depthMask = kUnknown;
        std::array<unsigned, 2> m_textures{kUnknown, kUnknown};
        Four m_viewport{-1, -1, -1, -1}, m_scissor{-1, -1, -1, -1}, m_colorMask{-1, -1, -1, -1}, m_blendFunc{-1, -1, -1, -1}, m_blendEquation{-1, -1, -1, -1};
        std::vector<std::pair<GLenum, bool>> m_switches;
    };

    const char *const kVertexSource = R"(#version 330 core
in vec3 aPos;
in vec4 aTex;
in vec4 aColor;
uniform vec2 uSize;
noperspective out vec4 vTex;
noperspective out vec4 vColor;
void main()
{
    gl_Position = vec4(aPos.xy / uSize * 2.0 - 1.0, aPos.z * 2.0 - 1.0, 1.0);
    vTex = aTex;
    vColor = aColor;
}
)";

    // Integer arithmetic throughout, as the GS does it.
    const char *const kFragmentSource = R"(#version 330 core
noperspective in vec4 vTex;    // s, t (texels, times q), q, fog
noperspective in vec4 vColor;
uniform sampler2D uTexture;
uniform sampler2D uPalette;
uniform float uShift;          // how far the geometry was moved, in pixels
uniform ivec4 uKind;           // 0 plain, 1 indexed, 2 direct, 3 drawn buffer, 4 enlarged; palette row; linear; scale of the buffer
uniform ivec4 uWrap;           // mode u, mode v, width, height
uniform ivec4 uRegion;         // min u, max u, min v, max v
uniform ivec4 uCombine;        // function, texture alpha counts, buffer without alpha, fog
uniform ivec4 uTexa;           // ta0, aem
uniform ivec4 uFogColor;
uniform ivec4 uTest;           // compare, reference, 1: keep passing 2: keep failing, alpha forced
uniform ivec4 uBlend;          // enabled, factor (<0: source alpha), source share of it, plain source share
uniform ivec4 uBlend2;         // destination share of the factor, plain destination share
out vec4 oColor;
out vec4 oFactor;

int wrapped(int c, int mode, int size, int lo, int hi, int s)
{
    if (mode == 0) return c & (size * s - 1);
    if (mode == 1) return clamp(c, 0, size * s - 1);
    if (mode == 2) return clamp(c, lo * s, hi * s + s - 1);
    int texel = c >= 0 ? c / s : -((s - 1 - c) / s);
    return ((texel & lo) | hi) * s + (c - texel * s);
}
int wrapU(int c, int s)
{
    if (uWrap.x == 0 && s > 1) { int n = uWrap.z * s; c %= n; return c < 0 ? c + n : c; }
    return wrapped(c, uWrap.x, uWrap.z, uRegion.x, uRegion.y, s);
}
int wrapV(int c, int s)
{
    if (uWrap.y == 0 && s > 1) { int n = uWrap.w * s; c %= n; return c < 0 ? c + n : c; }
    return wrapped(c, uWrap.y, uWrap.w, uRegion.z, uRegion.w, s);
}
ivec4 texel(int u, int v)
{
    ivec2 at = min(ivec2(u, v), textureSize(uTexture, 0) - 1);
    vec4 raw = texelFetch(uTexture, at, 0);
    if (uKind.x == 1)
        raw = texelFetch(uPalette, ivec2(int(raw.r * 255.0 + 0.5), uKind.y), 0);
    ivec4 c = ivec4(raw * 255.0 + 0.5);
    if (uCombine.z != 0)
        c.a = (uTexa.y != 0 && c.rgb == ivec3(0)) ? 0 : uTexa.x;
    return c;
}
// One of three levels of an enlarged texture, the last as large as the original.
vec4 enlarged(vec2 uv, int level)
{
    int s = 4 >> level;
    vec2 p = uv * float(s) - 0.5;
    ivec2 i = ivec2(floor(p)), last = textureSize(uTexture, level) - 1;
    vec2 f = p - vec2(i);
    int u0 = min(wrapU(i.x, s), last.x), u1 = min(wrapU(i.x + 1, s), last.x), v0 = min(wrapV(i.y, s), last.y), v1 = min(wrapV(i.y + 1, s), last.y);
    return mix(mix(texelFetch(uTexture, ivec2(u0, v0), level), texelFetch(uTexture, ivec2(u1, v0), level), f.x),
               mix(texelFetch(uTexture, ivec2(u0, v1), level), texelFetch(uTexture, ivec2(u1, v1), level), f.x), f.y);
}
bool compare(int a, int b, int how)
{
    if (how == 0) return false;
    if (how == 2) return a < b;
    if (how == 3) return a <= b;
    if (how == 4) return a == b;
    if (how == 5) return a >= b;
    if (how == 6) return a > b;
    if (how == 7) return a != b;
    return true;
}
void main()
{
    vec4 at = vTex - (dFdx(vTex) + dFdy(vTex)) * uShift;
    ivec4 shade = ivec4(clamp(vColor + 1.0 / 64.0, 0.0, 255.0));
    ivec4 c = shade;
    if (uKind.x != 0)
    {
        int s = uKind.w;
        ivec2 uv = ivec2(floor(at.xy / at.z * 256.0 * float(s) + 0.5));
        ivec4 t;
        if (uKind.x == 4)
        {
            vec2 st = at.xy / at.z;
            float level = clamp(log2(max(max(length(dFdx(st)), length(dFdy(st))) * 4.0, 0.001)), 0.0, 2.0);
            int near = int(level);
            vec4 c0 = enlarged(st, near);
            if (level > float(near))
                c0 = mix(c0, enlarged(st, near + 1), level - float(near));
            t = ivec4(c0 * 255.0 + 0.5);
        }
        else if (uKind.z != 0)
        {
            uv -= 128;
            ivec2 i = uv >> 8, f = (uv >> 4) & 15;
            int u0 = wrapU(i.x, s), u1 = wrapU(i.x + 1, s), v0 = wrapV(i.y, s), v1 = wrapV(i.y + 1, s);
            ivec4 a = texel(u0, v0), b = texel(u1, v0), p = texel(u0, v1), q = texel(u1, v1);
            a += ((b - a) * f.x) >> 4;
            p += ((q - p) * f.x) >> 4;
            t = a + (((p - a) * f.y) >> 4);
        }
        else
            t = texel(wrapU(uv.x >> 8, s), wrapV(uv.y >> 8, s));
        ivec4 lit = min((t * shade) >> 7, ivec4(255));
        if (uCombine.x == 0) c = lit;
        else if (uCombine.x == 2) c = ivec4(min(lit.rgb + shade.a, ivec3(255)), min(t.a + shade.a, 255));
        else if (uCombine.x == 3) c = ivec4(min(lit.rgb + shade.a, ivec3(255)), t.a);
        else c = t;
        if (uCombine.y == 0) c.a = shade.a;
    }
    if (uTest.z != 0 && compare(c.a, uTest.y, uTest.x) != (uTest.z == 1))
        discard;
    if (uCombine.w != 0)
    {
        int f = int(clamp(at.w + 1.0 / 64.0, 0.0, 255.0));
        c.rgb = ((c.rgb * f) >> 8) + ((uFogColor.rgb * (255 - f)) >> 8);
    }
    float share = 1.0, rest = 0.0;
    if (uBlend.x != 0)
    {
        float f = float(uBlend.y < 0 ? c.a : uBlend.y) / 128.0;
        share = abs(float(uBlend.z) * f + float(uBlend.w));
        rest = clamp(float(uBlend2.x) * f + float(uBlend2.y), 0.0, 1.0);
    }
    oColor = vec4(vec3(c.rgb) * share, float(uTest.w != 0 ? (c.a | 128) : c.a)) / 255.0;
    oFactor = vec4(rest);
}
)";

    constexpr uint32_t kPaletteRows = 512u;
    constexpr uint32_t kPageW = 64u, kPageH = 32u;
    constexpr uint32_t kBufferVertices = 1u << 17u;

    struct Vertex
    {
        float x, y, z;
        float tex[4];
        uint8_t color[4];
    };

    struct Rect
    {
        int x0 = 0, y0 = 0, x1 = -1, y1 = -1; // inclusive
        bool empty() const { return x1 < x0 || y1 < y0; }
        bool contains(const Rect &r) const { return r.x0 >= x0 && r.y0 >= y0 && r.x1 <= x1 && r.y1 <= y1; }
        void add(const Rect &r)
        {
            if (empty())
                *this = r;
            else
                *this = {std::min(x0, r.x0), std::min(y0, r.y0), std::max(x1, r.x1), std::max(y1, r.y1)};
        }
    };

    // Of the window's thread and of the GS thread at once: frames outlive the renderer.
    struct Frame final : GSGpuFrame
    {
        const GL *gl = nullptr;
        unsigned texture = 0;
        uint32_t width = 0, height = 0;
        std::atomic<GLsync> drawn{nullptr}, shown{nullptr};
        uint32_t AcquireTexture() override
        {
            // The GPU waits, not this thread.
            if (GLsync sync = drawn.load(std::memory_order_acquire))
                gl->WaitSync(sync, 0u, ~0ull);
            return texture;
        }
        void ReleaseTexture() override
        {
            GLsync old = shown.exchange(gl->FenceSync(kSyncGpuCommandsComplete, 0u), std::memory_order_acq_rel);
            if (old)
                gl->DeleteSync(old);
        }
    };
}

struct GSGlRenderer::Impl
{
    GL gl;
    GLFWwindow *context = nullptr;
    bool current = false;
    uint8_t *vram = nullptr;
    int scale = 1, wantedScale = 1;
    bool reset = false; // asked for, by any thread
    std::function<void(const Pages &)> read;

    struct Target
    {
        uint32_t page = 0, fbw = 1, height = 0; // GS pixels
        uint32_t depthPsm = 0;
        unsigned texture = 0;
        // Local memory is newer in some block of the page; this is newer in the blocks of `newer`.
        Pages stale, ahead;
        std::array<uint32_t, GSFast::kPages> newer{};
    };
    std::vector<std::unique_ptr<Target>> colors, depths;
    std::map<std::pair<unsigned, unsigned>, unsigned> framebuffers;

    struct Image
    {
        unsigned texture = 0;
        uint32_t width = 0, height = 0;
        bool indexed = false;
        uint32_t seen = 0, last = 0, looks = 0; // frames it was in; the last of them; palettes it was enlarged with
    };
    // The same enlarged, by picture and palette.
    struct Large
    {
        unsigned texture = 0; // none yet
        size_t bytes = 0;
        uint32_t last = 0;
    };
    std::unordered_map<uint64_t, Large> larges;
    size_t largeBytes = 0;
    std::unique_ptr<TextureHd> hd;
    uint32_t frameNumber = 0;
    static constexpr size_t kMostLargeBytes = 1536u << 20u;

    // Nothing when there is none to use.
    unsigned large(Image &image, uint64_t shows, const GSFast::Texture &source, const uint32_t *clut)
    {
        if (!hd || !TextureHd::s_on.load(std::memory_order_relaxed) || image.width < 8u || image.height < 8u || image.width * image.height > 512u * 512u)
            return 0;
        if (image.last != frameNumber)
        {
            image.last = frameNumber;
            ++image.seen;
        }
        uint64_t key = shows * 0x9E3779B97F4A7C15ull;
        if (image.indexed)
            key ^= paletteHashes[static_cast<size_t>(paletteRow)];
        key = (key ^ (key >> 31u)) * 0xBF58476D1CE4E5B9ull;
        const auto known = larges.find(key);
        if (known != larges.end())
        {
            known->second.last = frameNumber;
            return known->second.texture;
        }
        // Pictures of a film are gone before they would be ready, and colours that pulse never end.
        if (image.seen < 4u || image.looks >= 8u)
            return 0;
        ++image.looks;
        larges[key].last = frameNumber;
        std::vector<uint32_t> rgba(static_cast<size_t>(image.width) * image.height);
        if (image.indexed)
            for (size_t i = 0; i < rgba.size(); ++i)
                rgba[i] = clut[source.indices[i]];
        else
            std::memcpy(rgba.data(), source.texels, rgba.size() * 4u);
        const uint64_t c = state.context.clamp;
        hd->want(key, std::move(rgba), static_cast<int>(image.width), static_cast<int>(image.height), (c & 3u) == 0u && state.textureWidth == static_cast<int>(image.width),
                 ((c >> 2u) & 3u) == 0u && state.textureHeight == static_cast<int>(image.height));
        return 0;
    }

    // Those that are ready, a few at each frame.
    void takeLarges()
    {
        ++frameNumber;
        TextureHd::Result ready;
        for (size_t sent = 0; hd && sent < (4u << 20u) && hd->take(ready);)
        {
            const auto it = larges.find(ready.key);
            if (it == larges.end() || it->second.texture != 0u)
                continue;
            unsigned texture = 0;
            gl.GenTextures(1, &texture);
            gl.ActiveTexture(kTexture0);
            gl.BindTexture(kTexture2D, texture);
            gl.TexParameteri(kTexture2D, kMinFilter, 0x2700); // by level, though the shader chooses
            gl.TexParameteri(kTexture2D, kMagFilter, static_cast<int>(kNearest));
            gl.TexParameteri(kTexture2D, kWrapS, static_cast<int>(kClampToEdge));
            gl.TexParameteri(kTexture2D, kWrapT, static_cast<int>(kClampToEdge));
            gl.TexParameteri(kTexture2D, kMaxLevel, 2);
            size_t bytes = 0;
            for (int level = 0; level < 3; ++level)
            {
                gl.TexImage2D(kTexture2D, level, static_cast<int>(kRgba8), ready.width >> level, ready.height >> level, 0, kRgba, kUnsignedByte, ready.levels[level].data());
                bytes += ready.levels[level].size() * 4u;
            }
            it->second.texture = texture;
            it->second.bytes = bytes;
            largeBytes += bytes;
            sent += bytes;
        }
        while (largeBytes > kMostLargeBytes)
        {
            auto oldest = larges.end();
            for (auto it = larges.begin(); it != larges.end(); ++it)
                if (it->second.texture != 0u && (oldest == larges.end() || it->second.last < oldest->second.last))
                    oldest = it;
            if (oldest == larges.end() || oldest->second.last + 120u > frameNumber)
                break;
            // Asked for again, it comes from the disk.
            deleteTexture(oldest->second.texture);
            largeBytes -= oldest->second.bytes;
            larges.erase(oldest);
            for (auto &image : images)
                image.second.looks = 0u;
        }
    }
    // By what they show: the game loads the same pictures into local memory over and over.
    std::unordered_map<uint64_t, Image> images;
    std::unordered_map<const void *, uint64_t> imageOf;
    size_t imageBytes = 0;
    static constexpr size_t kMostImageBytes = 512u << 20u;
    void forgetImages()
    {
        for (auto &image : images)
            deleteTexture(image.second.texture);
        images.clear();
        imageOf.clear();
        imageBytes = 0;
    }
    static uint64_t contentHash(const void *data, size_t size, uint64_t seed)
    {
        const uint8_t *p = static_cast<const uint8_t *>(data);
        uint64_t h[4] = {seed ^ 0x9E3779B97F4A7C15ull, seed + 0xC2B2AE3D27D4EB4Full, ~seed, seed * 0x165667B19E3779F9ull + 1u};
        size_t i = 0;
        for (; i + 32u <= size; i += 32u)
            for (size_t k = 0; k < 4u; ++k)
            {
                uint64_t v;
                std::memcpy(&v, p + i + k * 8u, 8u);
                h[k] = (h[k] ^ v) * 0xFF51AFD7ED558CCDull;
                h[k] = (h[k] << 29u) | (h[k] >> 35u);
            }
        uint64_t out = size;
        for (; i < size; ++i)
            out = (out ^ p[i]) * 1099511628211ull;
        for (uint64_t part : h)
        {
            out = (out ^ part) * 0xC4CEB9FE1A85EC53ull;
            out ^= out >> 33u;
        }
        return out;
    }

    // Uniforms are only sent when they change.
    std::array<std::array<int, 4>, 64> sent{};
    std::array<bool, 64> everSent{};
    void uniform(int location, int a, int b, int c, int d)
    {
        const std::array<int, 4> value{a, b, c, d};
        if (location < 0)
            return;
        if (location < 64)
        {
            if (everSent[location] && sent[location] == value)
                return;
            everSent[location] = true;
            sent[location] = value;
        }
        gl.Uniform4i(location, a, b, c, d);
    }
    std::unordered_map<uint64_t, uint32_t> paletteRows;
    std::vector<uint64_t> paletteHashes = std::vector<uint64_t>(kPaletteRows, 0u);
    uint32_t nextPalette = 0;
    unsigned paletteTexture = 0;

    unsigned program = 0, vertexArray = 0, vertexBuffer = 0;
    struct Uniforms
    {
        int size, texture, palette, shift, kind, wrap, region, combine, texa, fogColor, test, blend, blend2;
    } u{};
    std::vector<Vertex> vertices; // being drawn
    bool wide = false; // a fight in 16:9
    // What waits to be drawn, with all it needs. The game draws its fighters a strip at a time and each strip twice,
    // first what it looks like and then the light it reflects, with everything changing in between. The lights only
    // add to the nearest surface, so they can as well come after all the strips: two long lists take the place of
    // a thousand short ones. `kLight` follows `kSolid`.
    struct Batch
    {
        std::vector<Vertex> vertices;
        GSDrawState state{};
        Target *color = nullptr, *depth = nullptr;
        uint32_t zbits = 32;
        unsigned sourceTexture = 0;
        int sourceKind = 0, sourceScale = 1, paletteRow = 0;
        bool sourceOpaque = false;
    };
    enum : size_t
    {
        kSolid,
        kLight
    };
    std::array<Batch, 2> batches;
    size_t filling = kSolid;
    bool waiting() const { return !batches[kSolid].vertices.empty() || !batches[kLight].vertices.empty(); }
    uint32_t palettesSince = 0; // new ones since nothing waited: their places are used again and again

    // Changes places with what is set now.
    void exchange(Batch &b)
    {
        std::swap(b.vertices, vertices);
        std::swap(b.state, state);
        std::swap(b.color, color);
        std::swap(b.depth, depth);
        std::swap(b.zbits, zbits);
        std::swap(b.sourceTexture, sourceTexture);
        std::swap(b.sourceKind, sourceKind);
        std::swap(b.sourceScale, sourceScale);
        std::swap(b.paletteRow, paletteRow);
        std::swap(b.sourceOpaque, sourceOpaque);
    }
    void flush(size_t which)
    {
        Batch &b = batches[which];
        if (b.vertices.empty())
            return;
        exchange(b);
        drawNow();
        exchange(b);
    }
    void flush()
    {
        flush(kSolid);
        flush(kLight);
        palettesSince = 0;
    }

    static bool sameSurfaces(const GSDrawState &a, const GSDrawState &b)
    {
        const auto &x = a.context, &y = b.context;
        return x.frame.fbp == y.frame.fbp && x.frame.fbw == y.frame.fbw && x.frame.psm == y.frame.psm && x.zbuf.zbp == y.zbuf.zbp && x.zbuf.psm == y.zbuf.psm &&
               x.scissor.x0 == y.scissor.x0 && x.scissor.x1 == y.scissor.x1 && x.scissor.y0 == y.scissor.y0 && x.scissor.y1 == y.scissor.y1;
    }
    // Triangles that hide what is behind them.
    static bool solid(const GSDrawState &s)
    {
        const auto &c = s.context;
        const uint32_t ztst = static_cast<uint32_t>((c.test >> 17u) & 3u);
        const bool cut = (c.test & 1u) != 0u && ((c.test >> 1u) & 7u) == 5u && ((c.test >> 4u) & 0xFFu) >= 0x30u && ((c.test >> 12u) & 3u) <= 1u;
        const bool usual = (c.alpha & 0xFFu) == 0x44u;
        return s.prim.type >= GS_PRIM_TRIANGLE && s.prim.type <= GS_PRIM_TRIFAN && ztst == 2u && !c.zbuf.zmask && c.frame.fbmsk == 0u && c.frame.psm == GS_PSM_CT32 &&
               ((c.test >> 14u) & 1u) == 0u && c.fba == 0u && (s.prim.abe ? usual && cut : (c.test & 1u) == 0u || cut);
    }
    // Triangles that only add to what is there, at the very same depth.
    static bool light(const GSDrawState &s)
    {
        const auto &c = s.context;
        return s.prim.type >= GS_PRIM_TRIANGLE && s.prim.type <= GS_PRIM_TRIFAN && s.prim.abe && (c.alpha & 3u) == 0u && ((c.alpha >> 2u) & 3u) == 2u && ((c.alpha >> 6u) & 3u) == 1u &&
               ((c.test >> 17u) & 3u) == 2u && (c.test & 1u) == 0u && ((c.test >> 14u) & 1u) == 0u && c.fba == 0u && c.frame.fbmsk == 0u && c.frame.psm == GS_PSM_CT32;
    }
    // Whether what is set now can go on with that batch.
    bool continues(const Batch &b) const
    {
        const auto &x = b.state.context, &y = state.context;
        const bool textured = state.prim.tme;
        return b.color == color && b.depth == depth && b.sourceTexture == sourceTexture && b.sourceKind == sourceKind && b.sourceScale == sourceScale &&
               (sourceKind != 1 || b.paletteRow == paletteRow) && b.sourceOpaque == sourceOpaque && sameSurfaces(b.state, state) && x.zbuf.zmask == y.zbuf.zmask &&
               x.frame.fbmsk == y.frame.fbmsk && x.test == y.test && (!state.prim.abe || x.alpha == y.alpha) && x.fba == y.fba && b.state.prim.abe == state.prim.abe &&
               b.state.prim.tme == textured && b.state.prim.fge == state.prim.fge && (b.state.prim.type == GS_PRIM_SPRITE) == (state.prim.type == GS_PRIM_SPRITE) &&
               (!textured || (x.clamp == y.clamp && x.tex0.tfx == y.tex0.tfx && x.tex0.tcc == y.tex0.tcc && b.state.texa.ta0 == state.texa.ta0 && b.state.texa.aem == state.texa.aem &&
                              b.state.textureWidth == state.textureWidth && b.state.textureHeight == state.textureHeight && b.state.linearFilter == state.linearFilter)) &&
               (!state.prim.fge || (b.state.fogR == state.fogR && b.state.fogG == state.fogG && b.state.fogB == state.fogB)) && b.state.colclamp == state.colclamp && b.state.pabe == state.pabe;
    }
    uint32_t bufferAt = 0;
    static constexpr uint32_t kParts = 3u;
    Vertex *mapped = nullptr; // the buffer itself, where the driver can
    uint32_t part = 0;
    int sentWidth = -1, sentHeight = -1, sentSprite = -1;
    std::array<GLsync, kParts> partDone{};

    // A native-size buffer to go through on the way to and from local memory, and a copy of the buffer being drawn.
    unsigned transferTexture = 0, transferBuffer = 0;
    unsigned copyTexture = 0;
    uint32_t copyWidth = 0, copyHeight = 0;
    std::vector<uint32_t> pixels;

    GSDrawState state{};
    Target *color = nullptr, *depth = nullptr;
    Rect covered;
    uint32_t zbits = 32;
    unsigned sourceTexture = 0;
    int sourceKind = 0, sourceScale = 1, paletteRow = 0;
    bool sourceOpaque = false;

    std::vector<std::shared_ptr<Frame>> pool;
    std::array<std::shared_ptr<Frame>, 2> recent;

    uint64_t draws = 0, readbacks = 0, refreshes = 0, copies = 0, uploads = 0, captures = 0;
    bool stats = std::getenv("PS2X_PERF_LOG") != nullptr;
    uint32_t reported = 0;
    // PS2X_GL_DUMP=<path prefix> saves every PS2X_GL_DUMP_EVERY-th frame as the window shows it.
    const char *dump = std::getenv("PS2X_GL_DUMP");
    uint64_t dumpEvery = std::getenv("PS2X_GL_DUMP_EVERY") ? std::max(8ull, std::strtoull(std::getenv("PS2X_GL_DUMP_EVERY"), nullptr, 0)) : 600ull;
    bool pretend = std::getenv("PS2X_GL_NULL") != nullptr; // everything but the drawing, to measure the rest
    bool explain = std::getenv("PS2X_GL_READS") != nullptr;

    void complain(uint32_t bit, const char *what)
    {
        if (reported & (1u << bit))
            return;
        reported |= 1u << bit;
        std::fprintf(stderr, "[gl] not drawn exactly: %s (alpha=%llx test=%llx fbmsk=%08x)\n", what, static_cast<unsigned long long>(state.context.alpha),
                     static_cast<unsigned long long>(state.context.test), state.context.frame.fbmsk);
    }

    void makeCurrent()
    {
        if (!current)
        {
            glfwMakeContextCurrent(context);
            current = true;
            setUp();
        }
        if (!reset)
            return;
        reset = false;
        for (auto *list : {&colors, &depths})
        {
            for (auto &t : *list)
                deleteTexture(t->texture);
            list->clear();
        }
        forgetImages();
        scale = wantedScale;
    }

    unsigned makeTexture(GLenum internal, GLenum format, GLenum type, uint32_t width, uint32_t height, GLenum filter = kNearest)
    {
        unsigned texture = 0;
        gl.GenTextures(1, &texture);
        gl.ActiveTexture(kTexture0);
        gl.BindTexture(kTexture2D, texture);
        gl.TexParameteri(kTexture2D, kMinFilter, static_cast<int>(filter));
        gl.TexParameteri(kTexture2D, kMagFilter, static_cast<int>(filter));
        gl.TexParameteri(kTexture2D, kWrapS, static_cast<int>(kClampToEdge));
        gl.TexParameteri(kTexture2D, kWrapT, static_cast<int>(kClampToEdge));
        gl.TexParameteri(kTexture2D, kMaxLevel, 0);
        gl.TexImage2D(kTexture2D, 0, static_cast<int>(internal), static_cast<int>(width), static_cast<int>(height), 0, format, type, nullptr);
        return texture;
    }

    unsigned framebuffer(unsigned colorTexture, unsigned depthTexture)
    {
        unsigned &id = framebuffers[{colorTexture, depthTexture}];
        if (!id)
        {
            gl.GenFramebuffers(1, &id);
            gl.BindFramebuffer(kFramebuffer, id);
            if (colorTexture)
                gl.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, colorTexture, 0);
            if (depthTexture)
                gl.FramebufferTexture2D(kFramebuffer, kDepthAttachment, kTexture2D, depthTexture, 0);
            if (colorTexture && gl.CheckFramebufferStatus(kFramebuffer) != kFramebufferComplete)
                std::fprintf(stderr, "[gl] incomplete framebuffer\n");
        }
        return id;
    }

    void deleteTexture(unsigned texture)
    {
        for (auto it = framebuffers.begin(); it != framebuffers.end();)
            if (it->first.first == texture || it->first.second == texture)
            {
                gl.DeleteFramebuffers(1, &it->second);
                it = framebuffers.erase(it);
            }
            else
                ++it;
        gl.DeleteTextures(1, &texture);
    }

    unsigned compile(GLenum kind, const char *source)
    {
        const unsigned shader = gl.CreateShader(kind);
        gl.ShaderSource(shader, 1, &source, nullptr);
        gl.CompileShader(shader);
        int ok = 0;
        gl.GetShaderiv(shader, kCompileStatus, &ok);
        if (!ok)
        {
            char log[2048] = {};
            gl.GetShaderInfoLog(shader, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[gl] shader: %s\n", log);
        }
        return shader;
    }

    bool buildProgram()
    {
        program = gl.CreateProgram();
        gl.AttachShader(program, compile(kVertexShader, kVertexSource));
        gl.AttachShader(program, compile(kFragmentShader, kFragmentSource));
        gl.BindAttribLocation(program, 0, "aPos");
        gl.BindAttribLocation(program, 1, "aTex");
        gl.BindAttribLocation(program, 2, "aColor");
        gl.BindFragDataLocationIndexed(program, 0, 0, "oColor");
        gl.BindFragDataLocationIndexed(program, 0, 1, "oFactor");
        gl.LinkProgram(program);
        int ok = 0;
        gl.GetProgramiv(program, kLinkStatus, &ok);
        if (!ok)
        {
            char log[2048] = {};
            gl.GetProgramInfoLog(program, sizeof(log) - 1, nullptr, log);
            std::fprintf(stderr, "[gl] program: %s\n", log);
        }
        return ok != 0;
    }

    void setUp()
    {
        gl.UseProgram(program);
        auto at = [&](const char *name) { return gl.GetUniformLocation(program, name); };
        u = {at("uSize"), at("uTexture"), at("uPalette"), at("uShift"), at("uKind"), at("uWrap"), at("uRegion"),
             at("uCombine"), at("uTexa"), at("uFogColor"), at("uTest"), at("uBlend"), at("uBlend2")};
        gl.Uniform1i(u.texture, 0);
        gl.Uniform1i(u.palette, 1);
        gl.GenVertexArrays(1, &vertexArray);
        gl.BindVertexArray(vertexArray);
        gl.GenBuffers(1, &vertexBuffer);
        gl.BindBuffer(kArrayBuffer, vertexBuffer);
        const char *map = std::getenv("PS2X_GL_MAP");
        if (gl.BufferStorage && gl.MapBufferRange && (!map || *map != '0'))
        {
            constexpr unsigned kWrite = 0x2u, kPersistent = 0x40u, kCoherent = 0x80u;
            const auto all = static_cast<ptrdiff_t>(kParts * kBufferVertices * sizeof(Vertex));
            gl.GetError();
            gl.BufferStorage(kArrayBuffer, all, nullptr, kWrite | kPersistent | kCoherent);
            if (gl.GetError() == 0u)
                mapped = static_cast<Vertex *>(gl.MapBufferRange(kArrayBuffer, 0, all, kWrite | kPersistent | kCoherent));
            if (!mapped)
            {
                // Its storage is fixed now: another one for the old way.
                gl.GenBuffers(1, &vertexBuffer);
                gl.BindBuffer(kArrayBuffer, vertexBuffer);
            }
        }
        std::fprintf(stderr, "[gl] vertices %s\n", mapped ? "written straight to the card" : "sent with every draw");
        if (!mapped)
            gl.BufferData(kArrayBuffer, static_cast<ptrdiff_t>(kBufferVertices * sizeof(Vertex)), nullptr, kStreamDraw);
        const int sizes[3] = {3, 4, 4};
        size_t offset = 0;
        for (unsigned i = 0; i < 3u; ++i)
        {
            gl.EnableVertexAttribArray(i);
            gl.VertexAttribPointer(i, sizes[i], i == 2u ? kUnsignedByte : kFloat, 0, sizeof(Vertex), reinterpret_cast<const void *>(offset));
            offset += static_cast<size_t>(sizes[i]) * sizeof(float);
        }
        gl.PixelStorei(kUnpackAlignment, 1);
        gl.PixelStorei(kPackAlignment, 1);
        gl.Disable(kCullFace);
        gl.Disable(kDither);
        gl.Enable(kDepthClamp);
        if (const char *folder = std::getenv("PS2X_HD_FOLDER"); folder && *folder)
        {
            const char *on = std::getenv("PS2X_HD");
            TextureHd::s_on = !on || *on != '0';
            hd = std::make_unique<TextureHd>(folder);
        }
        paletteTexture = makeTexture(kRgba8, kRgba, kUnsignedByte, 256u, kPaletteRows);
        transferTexture = makeTexture(kRgba8, kRgba, kUnsignedByte, 1024u, 1024u);
        transferBuffer = framebuffer(transferTexture, 0u);
    }

    // ---- Buffers -----------------------------------------------------------------------------------

    static uint32_t pageOf(const Target &t, uint32_t x, uint32_t y)
    {
        return (t.page + (y / kPageH) * t.fbw + x / kPageW) % GSFast::kPages;
    }
    static Pages pagesOf(uint32_t page, uint32_t fbw, const Rect &r)
    {
        Pages pages;
        const uint32_t x1 = std::min<uint32_t>(static_cast<uint32_t>(r.x1) / kPageW, fbw - 1u);
        for (uint32_t y = static_cast<uint32_t>(r.y0) / kPageH; y <= static_cast<uint32_t>(r.y1) / kPageH; ++y)
            for (uint32_t x = static_cast<uint32_t>(r.x0) / kPageW; x <= x1; ++x)
                pages.set((page + y * fbw + x) % GSFast::kPages);
        return pages;
    }

    Target *findColor(uint32_t page, uint32_t fbw) const
    {
        for (const auto &t : colors)
            if (t->page == page && t->fbw == fbw)
                return t.get();
        return nullptr;
    }

    void allocate(Target &t, uint32_t height, bool isDepth)
    {
        const uint32_t w = t.fbw * 64u * static_cast<uint32_t>(scale), h = height * static_cast<uint32_t>(scale);
        unsigned texture;
        if (isDepth)
        {
            const GLenum internal = zbits == 16u ? kDepth16 : zbits == 24u ? kDepth24 : kDepth32F;
            texture = makeTexture(internal, kDepthComponent, zbits == 16u ? kUnsignedShort : zbits == 24u ? kUnsignedInt : kFloat, w, h);
        }
        else
            texture = makeTexture(kRgba8, kRgba, kUnsignedByte, w, h);
        const unsigned target = isDepth ? framebuffer(0u, texture) : framebuffer(texture, 0u);
        gl.BindFramebuffer(kFramebuffer, target);
        gl.Disable(kScissorTest);
        gl.ColorMask(1, 1, 1, 1);
        gl.DepthMask(1);
        gl.ClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        gl.ClearDepth(0.0);
        gl.Clear(isDepth ? kDepthBufferBit : kColorBufferBit);
        if (t.texture)
        {
            const unsigned old = isDepth ? framebuffer(0u, t.texture) : framebuffer(t.texture, 0u);
            gl.BindFramebuffer(kReadFramebuffer, old);
            gl.BindFramebuffer(kDrawFramebuffer, target);
            const int oldH = static_cast<int>(t.height * static_cast<uint32_t>(scale));
            gl.BlitFramebuffer(0, 0, static_cast<int>(w), oldH, 0, 0, static_cast<int>(w), oldH, isDepth ? kDepthBufferBit : kColorBufferBit, kNearest);
            deleteTexture(t.texture);
        }
        t.texture = texture;
        t.height = height;
    }

    static uint32_t heightFor(uint32_t fbw, int rows)
    {
        const uint32_t usual = fbw >= 4u ? 512u : 256u;
        return static_cast<uint32_t>(rows) <= usual ? usual : 1024u;
    }

    Target &colorTarget(uint32_t page, uint32_t fbw)
    {
        if (Target *t = findColor(page, fbw))
            return *t;
        auto t = std::make_unique<Target>();
        t->page = page;
        t->fbw = fbw;
        t->stale.set();
        allocate(*t, heightFor(fbw, 0), false);
        colors.push_back(std::move(t));
        return *colors.back();
    }

    // Copies the stale pages within `r` from local memory.
    void refresh(Target &t, const Rect &r)
    {
        const GSMem::PixelOffsetFn offset = GSMem::TargetPixelOffset(GS_PSM_CT32);
        const uint32_t s = static_cast<uint32_t>(scale);
        const uint32_t x1 = std::min<uint32_t>(static_cast<uint32_t>(r.x1) / kPageW, t.fbw - 1u);
        const uint32_t y1 = std::min<uint32_t>(static_cast<uint32_t>(r.y1), t.height - 1u) / kPageH;
        // Pages newer in part on both sides meet in local memory.
        const Pages both = t.stale & t.ahead & pagesOf(t.page, t.fbw, r);
        if (both.any())
            readBack(t, both);
        for (uint32_t py = static_cast<uint32_t>(r.y0) / kPageH; py <= y1; ++py)
            for (uint32_t px = static_cast<uint32_t>(r.x0) / kPageW; px <= x1;)
            {
                uint32_t run = 0;
                while (px + run <= x1 && t.stale.test(pageOf(t, (px + run) * kPageW, py * kPageH)))
                    ++run;
                if (run == 0u)
                {
                    ++px;
                    continue;
                }
                ++refreshes;
                const uint32_t w = run * kPageW, x0 = px * kPageW, y0 = py * kPageH;
                pixels.resize(static_cast<size_t>(w) * kPageH);
                for (uint32_t y = 0; y < kPageH; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                        std::memcpy(&pixels[static_cast<size_t>(y) * w + x], vram + (offset(t.page * 32u, t.fbw, x0 + x, y0 + y) & 0x3FFFFFu), 4u);
                gl.ActiveTexture(kTexture0);
                gl.BindTexture(kTexture2D, s == 1u ? t.texture : transferTexture);
                gl.TexSubImage2D(kTexture2D, 0, static_cast<int>(s == 1u ? x0 : 0u), static_cast<int>(s == 1u ? y0 : 0u), static_cast<int>(w), static_cast<int>(kPageH), kRgba, kUnsignedByte, pixels.data());
                if (s != 1u)
                {
                    const unsigned to = framebuffer(t.texture, 0u);
                    gl.BindFramebuffer(kReadFramebuffer, transferBuffer);
                    gl.BindFramebuffer(kDrawFramebuffer, to);
                    gl.Disable(kScissorTest);
                    gl.ColorMask(1, 1, 1, 1);
                    gl.BlitFramebuffer(0, 0, static_cast<int>(w), static_cast<int>(kPageH), static_cast<int>(x0 * s), static_cast<int>(y0 * s),
                                       static_cast<int>((x0 + w) * s), static_cast<int>((y0 + kPageH) * s), kColorBufferBit, kNearest);
                }
                for (uint32_t i = 0; i < run; ++i)
                    t.stale.reset(pageOf(t, (px + i) * kPageW, py * kPageH));
                px += run;
            }
    }

    static uint32_t blockAt(uint32_t x, uint32_t y)
    {
        static const std::array<uint8_t, 32> table = []()
        {
            std::array<uint8_t, 32> blocks{};
            for (uint32_t by = 0; by < 4u; ++by)
                for (uint32_t bx = 0; bx < 8u; ++bx)
                    blocks[by * 8u + bx] = static_cast<uint8_t>(GSMem::PageBitOffset(GS_PSM_CT32, bx * 8u, by * 8u) >> 11u);
            return blocks;
        }();
        return table[((y >> 3u) & 3u) * 8u + ((x >> 3u) & 7u)];
    }

    void readBack(Target &t, const Pages &wanted)
    {
        const GSMem::PixelOffsetFn offset = GSMem::TargetPixelOffset(GS_PSM_CT32);
        const int s = scale;
        Pages done;
        for (uint32_t py = 0; py < t.height / kPageH; ++py)
            for (uint32_t px = 0; px < t.fbw;)
            {
                uint32_t run = 0;
                while (px + run < t.fbw)
                {
                    const uint32_t page = pageOf(t, (px + run) * kPageW, py * kPageH);
                    if (!t.ahead.test(page) || !wanted.test(page) || done.test(page))
                        break;
                    ++run;
                }
                if (run == 0u)
                {
                    ++px;
                    continue;
                }
                const uint32_t w = run * kPageW, x0 = px * kPageW, y0 = py * kPageH;
                pixels.resize(static_cast<size_t>(w) * kPageH);
                const unsigned from = framebuffer(t.texture, 0u);
                gl.BindFramebuffer(kReadFramebuffer, from);
                int rx = static_cast<int>(x0), ry = static_cast<int>(y0);
                if (s != 1)
                {
                    gl.BindFramebuffer(kDrawFramebuffer, transferBuffer);
                    gl.Disable(kScissorTest);
                    gl.ColorMask(1, 1, 1, 1);
                    gl.BlitFramebuffer(rx * s, ry * s, (rx + static_cast<int>(w)) * s, (ry + static_cast<int>(kPageH)) * s, 0, 0, static_cast<int>(w), static_cast<int>(kPageH), kColorBufferBit, kNearest);
                    gl.BindFramebuffer(kReadFramebuffer, transferBuffer);
                    rx = ry = 0;
                }
                gl.ReadPixels(rx, ry, static_cast<int>(w), static_cast<int>(kPageH), kRgba, kUnsignedByte, pixels.data());
                for (uint32_t y = 0; y < kPageH; ++y)
                    for (uint32_t x = 0; x < w; ++x)
                        if ((t.newer[pageOf(t, x0 + x, y0)] >> blockAt(x, y)) & 1u)
                            std::memcpy(vram + (offset(t.page * 32u, t.fbw, x0 + x, y0 + y) & 0x3FFFFFu), &pixels[static_cast<size_t>(y) * w + x], 4u);
                for (uint32_t i = 0; i < run; ++i)
                    done.set(pageOf(t, (px + i) * kPageW, py * kPageH));
                px += run;
            }
        t.ahead &= ~done;
        for (uint32_t i = 0; i < GSFast::kPages; ++i)
            if (done.test(i))
                t.newer[i] = 0u;
        if (done.any())
        {
            ++readbacks;
            if (explain)
            {
                uint32_t first = 0, last = 0;
                for (uint32_t i = 0; i < GSFast::kPages; ++i)
                    if (done.test(i))
                        last = i, first = done.count() && first == 0u ? i : first;
                std::fprintf(stderr, "[gl-read] frame=%llu buffer=%x/%u pages=%x-%x (%zu) current=%x/%u covered=%d,%d-%d,%d tex=%x/%u/%x %ux%u tme=%d\n", static_cast<unsigned long long>(captures), t.page, t.fbw, first, last, done.count(),
                             color ? color->page : 0u, color ? color->fbw : 0u, covered.x0, covered.y0, covered.x1, covered.y1, state.context.tex0.tbp0, state.context.tex0.tbw, state.context.tex0.psm, state.textureWidth, state.textureHeight, state.prim.tme);
            }
            if (read)
                read(done);
        }
    }

    // The primitives to come may draw anywhere in `r`.
    // With `replaces`, one primitive replaces all of `r`.
    void cover(const Rect &r, bool replaces)
    {
        Rect all = covered;
        all.add(r);
        const int rows = all.y1 + 1;
        if (static_cast<uint32_t>(rows) > color->height)
            allocate(*color, heightFor(color->fbw, rows), false);
        if (depth && static_cast<uint32_t>(rows) > depth->height)
            allocate(*depth, heightFor(depth->fbw, rows), true);
        const Pages pages = pagesOf(color->page, color->fbw, all);
        for (auto &t : colors)
            if (t.get() != color && (t->ahead & pages).any())
                readBack(*t, pages);
        if (replaces)
        {
            // Pages it fills need nothing of what they held.
            for (int y = (r.y0 + 31) / 32 * 32; y + 31 <= r.y1; y += 32)
                for (int x = (r.x0 + 63) / 64 * 64; x + 63 <= r.x1; x += 64)
                    color->stale.reset(pageOf(*color, static_cast<uint32_t>(x), static_cast<uint32_t>(y)));
        }
        if ((color->stale & pages).any())
            refresh(*color, all);
        for (int y = all.y0 & ~7; y <= all.y1; y += 8)
            for (int x = all.x0 & ~7; x <= all.x1;)
            {
                const uint32_t page = pageOf(*color, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                if (color->newer[page] == 0xFFFFFFFFu)
                {
                    x = (x & ~63) + 64;
                    continue;
                }
                color->newer[page] |= 1u << blockAt(static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                x += 8;
            }
        color->ahead |= pages;
        for (auto &t : colors)
            if (t.get() != color)
                t->stale |= pages;
        covered = all;
    }

    // ---- Drawing -----------------------------------------------------------------------------------

    uint64_t lastPalette = 0; // and where it is; 0 for none
    uint32_t lastPaletteRow = 0;
    uint32_t palette(const uint32_t *clut)
    {
        const uint64_t hash = contentHash(clut, 1024u, 0u) | 1u;
        if (hash == lastPalette)
            return lastPaletteRow;
        lastPalette = 0u;
        const auto known = paletteRows.find(hash);
        if (known != paletteRows.end())
        {
            lastPalette = hash;
            return lastPaletteRow = known->second;
        }
        if (++palettesSince > kPaletteRows / 2u)
            flush();
        const uint32_t row = nextPalette++ % kPaletteRows;
        if (paletteHashes[row] != 0u)
            paletteRows.erase(paletteHashes[row]);
        paletteHashes[row] = hash;
        paletteRows[hash] = row;
        gl.ActiveTexture(kTexture0);
        gl.BindTexture(kTexture2D, paletteTexture);
        gl.TexSubImage2D(kTexture2D, 0, 0, static_cast<int>(row), 256, 1, kRgba, kUnsignedByte, clut);
        return row;
    }

    void setBlend(bool &twice)
    {
        const auto &ctx = state.context;
        twice = false;
        if (!state.prim.abe)
        {
            gl.Disable(kBlend);
            uniform(u.blend, 0, 0, 0, 0);
            return;
        }
        const uint32_t reg = static_cast<uint32_t>(ctx.alpha);
        const uint32_t a = reg & 3u, b = (reg >> 2u) & 3u, c = (reg >> 4u) & 3u, d = (reg >> 6u) & 3u;
        const int as = (a == 0u) - (b == 0u), ds = d == 0u, ad = (a == 1u) - (b == 1u), dd = d == 1u;
        int factor = c == 0u ? -1 : static_cast<int>((ctx.alpha >> 32u) & 0xFFu);
        GLenum from = kOne, onto = kSrc1Color;
        if (c == 1u)
        {
            if (ctx.frame.psm == GS_PSM_CT24)
                factor = 128;
            else if (as == 1 && ds == 0 && ad == 0 && dd == 1)
            {
                // Source times the alpha in the buffer, where 128 is one: twice what OpenGL makes of it.
                factor = 128;
                from = kDstAlpha;
                twice = true;
            }
            else
            {
                factor = 128;
                complain(0, "blending by the buffer's alpha");
            }
        }
        if (state.pabe)
            complain(1, "blending per pixel");
        if (ad == 1 && dd == 1)
            complain(2, "brightening the buffer");
        gl.Enable(kBlend);
        gl.BlendFuncSeparate(from, onto, kOne, kZero);
        gl.BlendEquationSeparate(as < 0 && ds == 0 ? kFuncReverseSubtract : kFuncAdd, kFuncAdd);
        uniform(u.blend, 1, factor, as, ds);
        uniform(u.blend2, ad, dd, 0, 0);
    }

    // Some drivers keep the processor busy while they wait: this looks now and then instead.
    void waitFor(GLsync what)
    {
        if (gl.ClientWaitSync(what, kSyncFlushCommandsBit, 0u) != kTimeoutExpired)
            return;
        const Timed timed(waitTime);
        for (int i = 0; i < 2000 && gl.ClientWaitSync(what, 0u, 0u) == kTimeoutExpired; ++i)
            std::this_thread::sleep_for(std::chrono::microseconds(500));
    }

    // Where the time goes, for the log.
    using Clock = std::chrono::steady_clock;
    struct Timed
    {
        explicit Timed(Clock::duration &into) : total(into), from(Clock::now()) {}
        ~Timed() { total += Clock::now() - from; }
        Clock::duration &total;
        Clock::time_point from;
    };
    Clock::duration drawTime{}, captureTime{}, waitTime{};
    uint64_t verticesDrawn = 0;

    void drawNow()
    {
        if (vertices.empty() || !color)
        {
            vertices.clear();
            return;
        }
        const Timed timed(drawTime);
        verticesDrawn += vertices.size();
        ++draws;
        const auto &ctx = state.context;
        const uint32_t count = static_cast<uint32_t>(vertices.size());
        gl.BindBuffer(kArrayBuffer, vertexBuffer);
        if (mapped && count <= kBufferVertices)
        {
            // Three parts in turn, each used again once the card is done with it.
            if (bufferAt + count > (part + 1u) * kBufferVertices)
            {
                if (GLsync old = partDone[part])
                    gl.DeleteSync(old);
                partDone[part] = gl.FenceSync(kSyncGpuCommandsComplete, 0u);
                part = (part + 1u) % kParts;
                bufferAt = part * kBufferVertices;
                if (partDone[part])
                    waitFor(partDone[part]);
            }
            std::memcpy(mapped + bufferAt, vertices.data(), count * sizeof(Vertex));
        }
        else if (mapped)
        {
            // More than fits, which does not happen: nothing to draw it from.
            vertices.clear();
            return;
        }
        else if (bufferAt + count > kBufferVertices)
        {
            // The driver hands out fresh memory while the GPU still reads the old.
            gl.BufferData(kArrayBuffer, static_cast<ptrdiff_t>(std::max(kBufferVertices, count) * sizeof(Vertex)), nullptr, kStreamDraw);
            bufferAt = 0;
        }
        if (!mapped)
            gl.BufferSubData(kArrayBuffer, static_cast<ptrdiff_t>(bufferAt * sizeof(Vertex)), static_cast<ptrdiff_t>(count * sizeof(Vertex)), vertices.data());

        const unsigned target = framebuffer(color->texture, depth ? depth->texture : 0u);
        gl.BindFramebuffer(kFramebuffer, target);
        const int s = scale;
        const int width = static_cast<int>(color->fbw * 64u) * s;
        const int height = static_cast<int>(depth ? std::min(color->height, depth->height) : color->height) * s;
        gl.Viewport(0, 0, width, height);
        gl.Enable(kScissorTest);
        const int sx0 = ctx.scissor.x0 * s, sy0 = ctx.scissor.y0 * s;
        gl.Scissor(sx0, sy0, std::max(0, std::min((ctx.scissor.x1 + 1) * s, width) - sx0), std::max(0, std::min((ctx.scissor.y1 + 1) * s, height) - sy0));

        gl.UseProgram(program);
        gl.BindVertexArray(vertexArray);
        if (sentWidth != width || sentHeight != height)
        {
            gl.Uniform2f(u.size, static_cast<float>(width), static_cast<float>(height));
            sentWidth = width, sentHeight = height;
        }
        if (const int sprite = state.prim.type == GS_PRIM_SPRITE ? 1 : 0; sprite != sentSprite)
        {
            gl.Uniform1f(u.shift, sprite ? 0.0f : 1.0f / 64.0f);
            sentSprite = sprite;
        }
        uniform(u.kind, sourceKind, paletteRow, state.linearFilter ? 1 : 0, sourceScale);
        if (sourceKind != 0)
        {
            gl.ActiveTexture(kTexture0);
            gl.BindTexture(kTexture2D, sourceTexture);
            gl.ActiveTexture(kTexture0 + 1u);
            gl.BindTexture(kTexture2D, paletteTexture);
            const uint64_t c = ctx.clamp;
            auto bits = [c](uint32_t at) { return static_cast<int>((c >> at) & 0x3FFu); };
            uniform(u.wrap, static_cast<int>(c & 3u), static_cast<int>((c >> 2u) & 3u), state.textureWidth, state.textureHeight);
            uniform(u.region, bits(4), bits(14), bits(24), bits(34));
            uniform(u.texa, state.texa.ta0, state.texa.aem ? 1 : 0, 0, 0);
        }
        uniform(u.combine, ctx.tex0.tfx, ctx.tex0.tcc, sourceOpaque ? 1 : 0, state.prim.fge ? 1 : 0);
        uniform(u.fogColor, state.fogR, state.fogG, state.fogB, 0);

        const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17u) & 3u);
        const bool writesZ = depth && !ctx.zbuf.zmask;
        if (depth)
        {
            gl.Enable(kDepthTest);
            gl.DepthFunc(ztst == 2u ? kGequal : ztst == 3u ? kGreater : kAlways);
        }
        else
            gl.Disable(kDepthTest);
        bool twice = false;
        setBlend(twice);

        const uint32_t mask = ctx.frame.fbmsk;
        bool channel[4];
        for (uint32_t i = 0; i < 4u; ++i)
        {
            const uint32_t part = (mask >> (i * 8u)) & 0xFFu;
            channel[i] = part != 0xFFu;
            if (part != 0u && part != 0xFFu)
                complain(3, "part of a channel masked");
        }
        if (ctx.frame.psm == GS_PSM_CT24)
            channel[3] = false;
        if (((ctx.test >> 14u) & 1u) != 0u && ctx.frame.psm == GS_PSM_CT32)
            complain(4, "testing the buffer's alpha");

        // `keep`: 0 every pixel, 1 those that pass the alpha test, 2 those that fail.
        auto pass = [&](int keep, bool rgb, bool alpha, bool z)
        {
            if (!rgb && !alpha && !z)
                return;
            uniform(u.test, static_cast<int>((ctx.test >> 1u) & 7u), static_cast<int>((ctx.test >> 4u) & 0xFFu), keep, static_cast<int>(ctx.fba & 1u));
            gl.DepthMask(z ? 1 : 0);
            auto draw = [&](bool a, bool writeZ)
            {
                gl.DepthMask(writeZ ? 1 : 0);
                gl.ColorMask(rgb && channel[0], rgb && channel[1], rgb && channel[2], a);
                if (!pretend && !Replay::skipping())
                    gl.DrawArrays(kTriangles, static_cast<int>(bufferAt), static_cast<int>(count));
            };
            if (twice)
                draw(false, false);
            draw(alpha && channel[3], z);
        };
        const uint32_t how = static_cast<uint32_t>((ctx.test >> 1u) & 7u);
        const uint32_t fail = static_cast<uint32_t>((ctx.test >> 12u) & 3u);
        const bool tested = (ctx.test & 1u) != 0u && how != 1u;
        if (!tested || (fail == 1u && !writesZ))
            pass(0, true, true, writesZ);
        else
        {
            pass(1, true, true, writesZ);
            if (fail == 1u)
                pass(2, true, true, false);
            else if (fail == 2u)
                pass(2, false, false, writesZ);
            else if (fail == 3u)
                pass(2, true, false, false);
        }
        bufferAt += count;
        vertices.clear();
    }
};

GSGlRenderer::GSGlRenderer() : m(std::make_unique<Impl>())
{
}

GSGlRenderer::~GSGlRenderer()
{
    // The context goes with the window library.
    if (m->current)
        glfwMakeContextCurrent(nullptr);
}

std::unique_ptr<GSGlRenderer> GSGlRenderer::Create()
{
    GLFWwindow *window = glfwGetCurrentContext();
    if (!window)
    {
        std::fprintf(stderr, "[gl] no OpenGL window\n");
        return nullptr;
    }
    std::unique_ptr<GSGlRenderer> renderer(new GSGlRenderer());
    Impl &r = *renderer->m;
    glfwDefaultWindowHints();
    glfwWindowHint(0x00020004, 0);          // not visible
    int samples = 0;
    if (auto getInteger = reinterpret_cast<void(GS_GL_CALL *)(GLenum, int *)>(glfwGetProcAddress("glGetIntegerv")))
        getInteger(0x80A9u, &samples);
    glfwWindowHint(0x0002100D, samples);    // contexts that share want the same format
    glfwWindowHint(0x00022002, 3);          // OpenGL 3.3
    glfwWindowHint(0x00022003, 3);
    glfwWindowHint(0x00022008, 0x00032001); // core profile
    r.context = glfwCreateWindow(16, 16, "BR4 GS", nullptr, window);
    glfwDefaultWindowHints();
    if (!r.context)
    {
        std::fprintf(stderr, "[gl] no second OpenGL 3.3 context\n");
        return nullptr;
    }
    glfwMakeContextCurrent(r.context);
    const char *missing = r.gl.load();
    bool ok = missing == nullptr;
    if (missing)
        std::fprintf(stderr, "[gl] the driver lacks %s\n", missing);
    else
    {
        std::fprintf(stderr, "[gl] %s, %s\n", reinterpret_cast<const char *>(r.gl.GetString(kRenderer)), reinterpret_cast<const char *>(r.gl.GetString(kVersion)));
        ok = r.buildProgram();
    }
    glfwMakeContextCurrent(window);
    if (!ok)
        return nullptr;
    return renderer;
}

void GSGlRenderer::SetMemory(uint8_t *vram)
{
    m->vram = vram;
}

int GSGlRenderer::scale() const
{
    return m->scale;
}

void GSGlRenderer::SetScale(int scale)
{
    if (scale == m->wantedScale)
        return;
    m->wantedScale = scale;
    Reset();
}

void GSGlRenderer::Reset()
{
    Impl &r = *m;
    for (Impl::Batch &batch : r.batches)
        batch.vertices.clear();
    r.color = r.depth = nullptr;
    // Nothing of what the buffers hold counts any more; the GS thread frees them.
    for (auto &t : r.colors)
        t->ahead.reset();
    r.reset = true;
}

void GSGlRenderer::ForgetTextures()
{
    m->makeCurrent();
    m->flush();
    m->imageOf.clear(); // the memory they were decoded to goes; what they show stays known
}

bool GSGlRenderer::SamplesBuffer(const GSDrawState &state) const
{
    const auto &tex = state.context.tex0;
    if (!state.prim.tme || (tex.psm != GS_PSM_CT32 && tex.psm != GS_PSM_CT24) || (tex.tbp0 & 31u) != 0u)
        return false;
    const Impl::Target *t = m->findColor(tex.tbp0 / 32u, std::max<uint32_t>(tex.tbw, 1u));
    return t && t->ahead.any();
}

bool GSGlRenderer::Ahead(const Pages &pages) const
{
    for (const auto &t : m->colors)
        if ((t->ahead & pages).any())
            return true;
    return false;
}

void GSGlRenderer::OnReadBack(std::function<void(const Pages &)> read)
{
    m->read = std::move(read);
}

void GSGlRenderer::ReadBack(const Pages &pages)
{
    if (!m->waiting() && !Ahead(pages))
        return;
    m->makeCurrent();
    m->flush();
    for (auto &t : m->colors)
        if ((t->ahead & pages).any())
            m->readBack(*t, pages);
    // Primitives that follow have to say again what they draw over.
    m->covered = {};
}

void GSGlRenderer::ReadBack(const Pages &pages, const Blocks &blocks)
{
    Pages needed;
    for (const auto &t : m->colors)
        if (const Pages both = pages & t->ahead; both.any())
            for (uint32_t i = 0; i < GSFast::kPages; ++i)
                if (both.test(i) && (t->newer[i] & blocks.mask[i]) != 0u)
                    needed.set(i);
    if (needed.any())
        ReadBack(needed);
}

void GSGlRenderer::Overwrite(const Pages &pages, const Blocks &touched, const Blocks &over)
{
    if (!Ahead(pages))
    {
        // Nothing drawn lies there. The textures of the next thing to draw: a good place to end this one's lists.
        m->flush();
        for (auto &t : m->colors)
            t->stale |= pages;
        return;
    }
    Blocks merged;
    for (uint32_t i = 0; i < GSFast::kPages; ++i)
        merged.mask[i] = touched.mask[i] & ~over.mask[i];
    ReadBack(pages, merged);
    m->flush();
    for (auto &t : m->colors)
    {
        for (uint32_t i = 0; i < GSFast::kPages; ++i)
            if (pages.test(i) && touched.mask[i] != 0u)
            {
                t->stale.set(i);
                t->newer[i] &= ~touched.mask[i];
                if (t->newer[i] == 0u)
                    t->ahead.reset(i);
            }
    }
    m->covered = {};
}

GSGlRenderer::Blocks GSGlRenderer::Blocks::Of(uint32_t base, uint32_t bw, uint32_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, bool whole)
{
    uint32_t blockW = 8u, blockH = 8u, pageW = 64u, pageH = 32u;
    switch (psm)
    {
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        blockW = 16u, pageH = 64u;
        break;
    case GS_PSM_T8:
        blockW = blockH = 16u, pageW = 128u, pageH = 64u;
        break;
    case GS_PSM_T4:
        blockW = 32u, blockH = 16u, pageW = pageH = 128u;
        break;
    case GS_PSM_CT32:
    case GS_PSM_Z32:
        break;
    default:
        // Part of each word only.
        if (whole)
            return {};
        break;
    }
    if (whole)
    {
        x0 = (x0 + blockW - 1u) / blockW * blockW;
        y0 = (y0 + blockH - 1u) / blockH * blockH;
        x1 = (x1 + 1u) / blockW * blockW;
        y1 = (y1 + 1u) / blockH * blockH;
        if (x0 >= x1 || y0 >= y1)
            return {};
        --x1, --y1;
    }
    Blocks out;
    const uint32_t pagesPerRow = std::max<uint32_t>(1u, bw * 64u / pageW);
    for (uint32_t y = y0 / blockH * blockH; y <= y1; y += blockH)
        for (uint32_t x = x0 / blockW * blockW; x <= x1; x += blockW)
        {
            const uint32_t block = base + ((y / pageH) * pagesPerRow + x / pageW) * 32u + (GSMem::PageBitOffset(psm, x % pageW, y % pageH) >> 11u);
            out.mask[(block >> 5u) % GSFast::kPages] |= 1u << (block & 31u);
        }
    return out;
}

void GSGlRenderer::Written(const Pages &pages)
{
    m->flush();
    for (auto &t : m->colors)
    {
        t->stale |= pages;
        t->ahead &= ~pages;
        for (uint32_t i = 0; i < GSFast::kPages; ++i)
            if (pages.test(i))
                t->newer[i] = 0u;
    }
    m->covered = {};
}

void GSGlRenderer::Begin(const GSDrawState &state, const GSFast::Texture &source, uint32_t sourceHeight, bool changed, const uint32_t *clut)
{
    Impl &r = *m;
    r.makeCurrent();
    const auto &ctx = state.context;
    static const bool together = !std::getenv("PS2X_GL_BATCH") || *std::getenv("PS2X_GL_BATCH") != '0';
    const bool sampled = state.prim.tme && !source.indices && !source.texels; // a buffer: it has to be complete
    const bool isSolid = together && !sampled && Impl::solid(state), isLight = together && !sampled && !isSolid && Impl::light(state);
    // Lights wait for more solids only over solids.
    bool waits = isSolid || isLight;
    for (const Impl::Batch &batch : r.batches)
        waits = waits && (batch.vertices.empty() || Impl::sameSurfaces(batch.state, state));
    if (!r.batches[Impl::kSolid].vertices.empty())
        waits = waits && Impl::solid(r.batches[Impl::kSolid].state);
    if (!waits)
        r.flush();
    r.state = state;
    r.wide = WideView::active();
    // What was said to be drawn over still is, on the same buffers.
    const Impl::Target *const colorBefore = r.color, *const depthBefore = r.depth;
    if (sampled)
        r.covered = {};
    const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);

    // A texture that is one of the buffers.
    Impl::Target *drawn = nullptr;
    r.sourceKind = 0;
    r.sourceScale = 1;
    r.sourceOpaque = false;
    if (state.prim.tme && !source.indices && !source.texels)
    {
        drawn = r.findColor(ctx.tex0.tbp0 / 32u, std::max<uint32_t>(ctx.tex0.tbw, 1u));
        if (drawn)
        {
            const Rect whole{0, 0, static_cast<int>(std::min<uint32_t>(state.textureWidth, drawn->fbw * 64u)) - 1, static_cast<int>(std::min<uint32_t>(state.textureHeight, drawn->height)) - 1};
            // What local memory has on top of it, except where another buffer lies.
            Pages others;
            for (auto &t : r.colors)
                if (t.get() != drawn)
                    others |= t->ahead;
            const Pages fresh = drawn->stale & others;
            drawn->stale &= ~fresh;
            if ((drawn->stale & Impl::pagesOf(drawn->page, drawn->fbw, whole)).any())
                r.refresh(*drawn, whole);
            drawn->stale |= fresh;
            r.sourceKind = 3;
            r.sourceScale = r.scale;
            r.sourceOpaque = ctx.tex0.psm == GS_PSM_CT24;
            r.sourceTexture = drawn->texture;
        }
    }
    else if (state.prim.tme)
    {
        const void *key = source.indices ? static_cast<const void *>(source.indices) : source.texels;
        const bool indexed = source.indices != nullptr;
        const size_t bytes = static_cast<size_t>(source.stride) * sourceHeight * (indexed ? 1u : 4u);
        uint64_t &shows = r.imageOf[key];
        if (changed || shows == 0u)
            shows = Impl::contentHash(key, bytes, (static_cast<uint64_t>(source.stride) << 33u) ^ (static_cast<uint64_t>(sourceHeight) << 1u) ^ (indexed ? 1u : 0u)) | 1u;
        if (r.imageBytes > Impl::kMostImageBytes)
        {
            const uint64_t current = shows;
            r.forgetImages();
            r.imageOf[key] = current;
        }
        Impl::Image &image = r.images[r.imageOf[key]];
        const bool fresh = !image.texture;
        if (fresh)
        {
            r.imageBytes += bytes;
            image.texture = r.makeTexture(indexed ? kR8 : kRgba8, indexed ? kRed : kRgba, kUnsignedByte, source.stride, sourceHeight);
            image.width = source.stride;
            image.height = sourceHeight;
            image.indexed = indexed;
        }
        if (fresh)
        {
            ++r.uploads;
            r.gl.ActiveTexture(kTexture0);
            r.gl.BindTexture(kTexture2D, image.texture);
            r.gl.TexSubImage2D(kTexture2D, 0, 0, 0, static_cast<int>(image.width), static_cast<int>(image.height), indexed ? kRed : kRgba, kUnsignedByte, key);
        }
        r.sourceTexture = image.texture;
        r.sourceKind = indexed ? 1 : 2;
        if (indexed && clut)
            r.paletteRow = static_cast<int>(r.palette(clut));
        if (!indexed || clut)
            if (const unsigned large = r.large(image, r.imageOf[key], source, clut))
            {
                r.sourceTexture = large;
                r.sourceKind = 4;
            }
    }

    r.color = &r.colorTarget(ctx.frame.fbp, fbw);
    r.depth = nullptr;
    if (GSFast::UsesDepth(state))
    {
        const uint32_t psm = ctx.zbuf.psm;
        r.zbits = psm == GS_PSM_Z24 || psm == GS_PSM_CT24 ? 24u : psm == GS_PSM_Z32 || psm == GS_PSM_CT32 ? 32u : 16u;
        for (auto &t : r.depths)
            if (t->page == ctx.zbuf.zbp && t->fbw == fbw && t->depthPsm == psm)
                r.depth = t.get();
        if (!r.depth)
        {
            auto t = std::make_unique<Impl::Target>();
            t->page = ctx.zbuf.zbp;
            t->fbw = fbw;
            t->depthPsm = psm;
            r.allocate(*t, r.color->height, true);
            r.depths.push_back(std::move(t));
            r.depth = r.depths.back().get();
        }
    }
    if (r.color != colorBefore || r.depth != depthBefore)
        r.covered = {};
    if (drawn && drawn == r.color)
    {
        // It draws on what it samples: sample it as it is now.
        ++r.copies;
        const uint32_t w = drawn->fbw * 64u * static_cast<uint32_t>(r.scale), h = drawn->height * static_cast<uint32_t>(r.scale);
        if (w != r.copyWidth || h != r.copyHeight)
        {
            if (r.copyTexture)
                r.deleteTexture(r.copyTexture);
            r.copyTexture = r.makeTexture(kRgba8, kRgba, kUnsignedByte, w, h);
            r.copyWidth = w;
            r.copyHeight = h;
        }
        const unsigned from = r.framebuffer(drawn->texture, 0u), to = r.framebuffer(r.copyTexture, 0u);
        r.gl.BindFramebuffer(kReadFramebuffer, from);
        r.gl.BindFramebuffer(kDrawFramebuffer, to);
        r.gl.Disable(kScissorTest);
        r.gl.ColorMask(1, 1, 1, 1);
        r.gl.BlitFramebuffer(0, 0, static_cast<int>(w), static_cast<int>(h), 0, 0, static_cast<int>(w), static_cast<int>(h), kColorBufferBit, kNearest);
        r.sourceTexture = r.copyTexture;
    }

    // Where it goes, and what has to be drawn first.
    r.filling = isLight && waits ? Impl::kLight : Impl::kSolid;
    if (Impl::Batch &batch = r.batches[r.filling]; !batch.vertices.empty() && !r.continues(batch))
    {
        // Another light: the ones before belong under the solids that came with them.
        r.flush(Impl::kSolid);
        if (r.filling == Impl::kLight)
            r.flush(Impl::kLight);
    }
    if (Impl::Batch &batch = r.batches[r.filling]; batch.vertices.empty())
    {
        batch.state = r.state;
        batch.color = r.color;
        batch.depth = r.depth;
        batch.zbits = r.zbits;
        batch.sourceTexture = r.sourceTexture;
        batch.sourceKind = r.sourceKind;
        batch.sourceScale = r.sourceScale;
        batch.paletteRow = r.paletteRow;
        batch.sourceOpaque = r.sourceOpaque;
    }
}

// Most of what is drawn. Positions are sixteenths below 4096, so all of this is exact in floats.
void GSGlRenderer::AddTriangle(const GSVertex *v)
{
    Impl &r = *m;
    const GSDrawState &state = r.state;
    const auto &ctx = state.context;
    const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f, ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
    float x[3], y[3];
    for (uint32_t i = 0; i < 3u; ++i)
        x[i] = v[i].x - ofx, y[i] = v[i].y - ofy;
    // The bars and letters over a wide fight: in front of everything and flat. What covers the picture still does.
    if (r.wide && v[0].z >= 65000.0 && v[0].z == v[1].z && v[0].z == v[2].z && !(std::min({x[0], x[1], x[2]}) <= 0.0f && std::max({x[0], x[1], x[2]}) >= 640.0f))
        for (float &at : x)
            at = 320.0f + (at - 320.0f) * (WideView::kOwnAspect / WideView::kAspect);
    const float minX = std::min({x[0], x[1], x[2]}), maxX = std::max({x[0], x[1], x[2]}), minY = std::min({y[0], y[1], y[2]}), maxY = std::max({y[0], y[1], y[2]});
    auto down = [](float a) { const int i = static_cast<int>(a); return i - (static_cast<float>(i) > a ? 1 : 0); };
    auto up = [](float a) { const int i = static_cast<int>(a); return i + (static_cast<float>(i) < a ? 1 : 0); };
    // Pixels a scaled triangle covers can lie up to one GS pixel before the first the GS would draw.
    const Rect box{std::max(down(minX), static_cast<int>(ctx.scissor.x0)), std::max(down(minY), static_cast<int>(ctx.scissor.y0)),
                   std::min({up(maxX) - 1, static_cast<int>(ctx.scissor.x1), static_cast<int>(r.color->fbw * 64u) - 1}), std::min({up(maxY) - 1, static_cast<int>(ctx.scissor.y1), 1023})};
    if (box.empty())
        return;
    if (!r.covered.contains(box))
        r.cover(box, false);

    std::vector<Vertex> &list = r.batches[r.filling].vertices;
    const size_t at = list.size();
    if (list.capacity() < at + 3u)
        list.reserve(std::max<size_t>(at * 2u, 4096u));
    list.resize(at + 3u);
    Vertex *out = list.data() + at;
    const float s = static_cast<float>(r.scale);
    const double zmax = r.zbits == 16u ? 65535.0 : r.zbits == 24u ? 16777215.0 : 4294967295.0;
    const bool textured = state.prim.tme, fixed = state.prim.fst, smooth = state.prim.iip;
    const float w = static_cast<float>(state.textureWidth), h = static_cast<float>(state.textureHeight);
    for (uint32_t i = 0; i < 3u; ++i, ++out)
    {
        // Moved a hair so that an edge through a pixel's position includes it on the left and top only.
        out->x = x[i] * s + (0.5f - 1.0f / 64.0f);
        out->y = y[i] * s + (0.5f - 1.0f / 64.0f);
        out->z = static_cast<float>(v[i].z / zmax);
        if (!textured)
            out->tex[0] = out->tex[1] = 0.0f, out->tex[2] = 1.0f;
        else if (fixed)
            out->tex[0] = static_cast<float>(v[i].u) / 16.0f, out->tex[1] = static_cast<float>(v[i].v) / 16.0f, out->tex[2] = 1.0f;
        else
            out->tex[0] = v[i].s * w, out->tex[1] = v[i].t * h, out->tex[2] = v[i].q;
        out->tex[3] = v[i].fog;
        const GSVertex &c = v[smooth ? i : 2u];
        out->color[0] = c.r, out->color[1] = c.g, out->color[2] = c.b, out->color[3] = c.a;
    }
    if (at + 3u >= kBufferVertices - 6u)
        r.flush();
}

void GSGlRenderer::Add(const GSVertex *v, uint32_t count)
{
    Impl &r = *m;
    const GSDrawState &state = r.state;
    const auto &ctx = state.context;
    if (((ctx.test >> 17u) & 3u) == 0u)
        return;
    const bool sprite = state.prim.type == GS_PRIM_SPRITE;
    if (!sprite)
    {
        AddTriangle(v);
        return;
    }
    count = 2u;
    const double ofx = ctx.xyoffset.ofx / 16.0, ofy = ctx.xyoffset.ofy / 16.0;
    double x[3], y[3];
    double minX = 1.0e30, maxX = -1.0e30, minY = 1.0e30, maxY = -1.0e30;
    for (uint32_t i = 0; i < count; ++i)
    {
        x[i] = static_cast<double>(v[i].x) - ofx;
        y[i] = static_cast<double>(v[i].y) - ofy;
        if (r.wide && v[0].z >= 65000.0 && v[0].z == v[1].z && std::fabs(v[1].x - v[0].x) < 640.0f)
            x[i] = 320.0 + (x[i] - 320.0) * (WideView::kOwnAspect / WideView::kAspect);
        minX = std::min(minX, x[i]), maxX = std::max(maxX, x[i]);
        minY = std::min(minY, y[i]), maxY = std::max(maxY, y[i]);
    }
    const int s = r.scale;
    // Pixels a scaled triangle covers can lie up to one GS pixel before the first the GS would draw.
    Rect box{std::max(static_cast<int>(sprite ? std::ceil(minX) : std::floor(minX)), static_cast<int>(ctx.scissor.x0)), std::max(static_cast<int>(sprite ? std::ceil(minY) : std::floor(minY)), static_cast<int>(ctx.scissor.y0)),
             std::min({static_cast<int>(std::ceil(maxX)) - 1, static_cast<int>(ctx.scissor.x1), static_cast<int>(r.color->fbw * 64u) - 1}),
             std::min({static_cast<int>(std::ceil(maxY)) - 1, static_cast<int>(ctx.scissor.y1), 1023})};
    if (box.empty())
        return;
    if (!r.covered.contains(box))
    {
        // Whatever this needs from local memory lies outside of what is queued.
        const bool replaces = sprite && !state.prim.tme && !state.prim.abe && !state.prim.fge && (ctx.test & 0x4001u) == 0u && ((ctx.test >> 17u) & 3u) == 1u &&
                              ctx.frame.fbmsk == 0u && ctx.frame.psm == GS_PSM_CT32 && !r.waiting();
        r.cover(box, replaces);
    }

    const double zmax = r.zbits == 16u ? 65535.0 : r.zbits == 24u ? 16777215.0 : 4294967295.0;
    const GSVertex &last = v[count - 1u];
    double st[3][3];
    for (uint32_t i = 0; i < count; ++i)
    {
        if (!state.prim.tme)
            st[i][0] = st[i][1] = 0.0, st[i][2] = 1.0;
        else if (state.prim.fst)
            st[i][0] = v[i].u / 16.0, st[i][1] = v[i].v / 16.0, st[i][2] = 1.0;
        else
        {
            st[i][0] = static_cast<double>(v[i].s) * state.textureWidth;
            st[i][1] = static_cast<double>(v[i].t) * state.textureHeight;
            st[i][2] = sprite ? v[1].q : v[i].q;
        }
    }
    auto shaded = [&](Vertex &out, const GSVertex &c, const GSVertex &f)
    {
        out.color[0] = c.r, out.color[1] = c.g, out.color[2] = c.b, out.color[3] = c.a;
        out.tex[3] = f.fog;
    };
    if (sprite)
    {
        // Exactly the GS pixels it covers, with the coordinates it has at each.
        const double x0 = std::ceil(minX), x1 = std::ceil(maxX), y0 = std::ceil(minY), y1 = std::ceil(maxY);
        const double w = x[1] - x[0], h = y[1] - y[0];
        const double ds = w != 0.0 ? (st[1][0] - st[0][0]) / w : 0.0, dt = h != 0.0 ? (st[1][1] - st[0][1]) / h : 0.0;
        Vertex corner[4];
        for (uint32_t i = 0; i < 4u; ++i)
        {
            const double px = (i & 1u) ? x1 : x0, py = (i & 2u) ? y1 : y0;
            Vertex &c = corner[i];
            c.x = static_cast<float>(px * s);
            c.y = static_cast<float>(py * s);
            c.z = static_cast<float>(std::min(last.z, zmax) / zmax);
            // Pixel k of the picture stands for GS position k / scale; its centre is half a pixel on.
            c.tex[0] = static_cast<float>(st[0][0] + ds * (px - 0.5 / s - x[0]));
            c.tex[1] = static_cast<float>(st[0][1] + dt * (py - 0.5 / s - y[0]));
            c.tex[2] = static_cast<float>(st[1][2]);
            shaded(c, last, last);
        }
        for (uint32_t i : {0u, 1u, 2u, 2u, 1u, 3u})
            r.batches[r.filling].vertices.push_back(corner[i]);
    }
    if (r.batches[r.filling].vertices.size() >= kBufferVertices - 6u)
        r.flush();
}

void GSGlRenderer::Flush()
{
    m->flush();
}

std::shared_ptr<GSGpuFrame> GSGlRenderer::Capture(uint32_t fbp, uint32_t fbw, uint32_t x, uint32_t y, uint32_t width, uint32_t height)
{
    Impl &r = *m;
    r.makeCurrent();
    r.flush();
    const auto captureStart = Impl::Clock::now();
    Impl::Target &t = r.colorTarget(fbp, fbw);
    const Rect shown{static_cast<int>(x), static_cast<int>(y), static_cast<int>(x + width) - 1, static_cast<int>(y + height) - 1};
    if (y + height > t.height)
        r.allocate(t, 1024u, false);
    const Pages pages = Impl::pagesOf(t.page, t.fbw, shown);
    for (auto &other : r.colors)
        if (other.get() != &t && (other->ahead & pages & t.stale).any())
            r.readBack(*other, pages & t.stale);
    if ((t.stale & pages).any())
        r.refresh(t, shown);

    const uint32_t s = static_cast<uint32_t>(r.scale), w = width * s, h = height * s;
    std::shared_ptr<Frame> frame;
    for (auto it = r.pool.begin(); it != r.pool.end();)
    {
        if (it->use_count() != 1)
        {
            ++it;
            continue;
        }
        if ((*it)->width != w || (*it)->height != h)
        {
            r.deleteTexture((*it)->texture);
            it = r.pool.erase(it);
            continue;
        }
        frame = *it;
        break;
    }
    if (!frame)
    {
        frame = std::make_shared<Frame>();
        frame->gl = &r.gl;
        frame->width = w;
        frame->height = h;
        frame->texture = r.makeTexture(kRgba8, kRgba, kUnsignedByte, w, h, kLinear);
        r.pool.push_back(frame);
    }
    if (GLsync shownBefore = frame->shown.exchange(nullptr, std::memory_order_acq_rel))
    {
        r.gl.WaitSync(shownBefore, 0u, ~0ull);
        r.gl.DeleteSync(shownBefore);
    }
    const unsigned from = r.framebuffer(t.texture, 0u), to = r.framebuffer(frame->texture, 0u);
    r.gl.BindFramebuffer(kReadFramebuffer, from);
    r.gl.BindFramebuffer(kDrawFramebuffer, to);
    r.gl.Disable(kScissorTest);
    r.gl.ColorMask(1, 1, 1, 1);
    const int sx = static_cast<int>(x * s), sy = static_cast<int>(y * s), sw = static_cast<int>(w), sh = static_cast<int>(h);
    r.gl.BlitFramebuffer(sx, sy, sx + sw, sy + sh, 0, 0, sw, sh, kColorBufferBit, kNearest);
    if (r.dump)
    {
        // Only the frames right before a saved one are drawn, which makes a long replay quick.
        const uint64_t at = r.captures % r.dumpEvery;
        r.pretend = at + 4u < r.dumpEvery;
        if (at + 1u == r.dumpEvery)
        {
            std::vector<uint8_t> rgba(static_cast<size_t>(w) * h * 4u);
            r.gl.BindFramebuffer(kReadFramebuffer, to);
            r.gl.ReadPixels(0, 0, sw, sh, kRgba, kUnsignedByte, rgba.data());
            char path[512];
            std::snprintf(path, sizeof(path), "%s%05llu.ppm", r.dump, static_cast<unsigned long long>(r.captures));
            if (std::FILE *file = std::fopen(path, "wb"))
            {
                std::fprintf(file, "P6\n%u %u\n255\n", w, h);
                for (size_t i = 0; i < rgba.size(); i += 4u)
                    std::fwrite(&rgba[i], 1u, 3u, file);
                std::fclose(file);
            }
        }
    }
    GLsync done = r.gl.FenceSync(kSyncGpuCommandsComplete, 0u);
    if (GLsync old = frame->drawn.exchange(done, std::memory_order_acq_rel))
        r.gl.DeleteSync(old);
    r.gl.Flush();

    // The GPU may be up to two frames behind; more would only add delay.
    if (r.recent[0])
        if (GLsync before = r.recent[0]->drawn.load(std::memory_order_acquire))
            r.waitFor(before);
    r.recent[0] = std::move(r.recent[1]);
    r.recent[1] = frame;

    r.takeLarges();
    r.captureTime += Impl::Clock::now() - captureStart;
    if (r.stats && ++r.captures % 300u == 0u)
    {
        auto each = [](Impl::Clock::duration &d)
        {
            const double ms = std::chrono::duration<double, std::milli>(d).count() / 300.0;
            d = {};
            return ms;
        };
        const double draw = each(r.drawTime), capture = each(r.captureTime), wait = each(r.waitTime);
        std::fprintf(stderr, "[gl] ms per frame: drawing=%.2f showing=%.2f (waiting for the card %.2f) vertices=%.0f\n", draw, capture, wait, r.verticesDrawn / 300.0);
        r.verticesDrawn = 0;
        const GLenum error = r.gl.GetError();
        std::fprintf(stderr, "[gl] per frame: draws=%.1f uploads=%.2f copies=%.2f; in 300 frames: readbacks=%llu refreshes=%llu buffers=%zu+%zu textures=%zu error=%x enlarged=%zu (%zu MB, %zu to make)\n",
                     r.draws / 300.0, r.uploads / 300.0, r.copies / 300.0, static_cast<unsigned long long>(r.readbacks), static_cast<unsigned long long>(r.refreshes),
                     r.colors.size(), r.depths.size(), r.images.size(), error, r.larges.size(), r.largeBytes >> 20u, r.hd ? r.hd->waiting() : 0u);
        r.draws = r.uploads = r.copies = r.readbacks = r.refreshes = 0;
    }
    return frame;
}
