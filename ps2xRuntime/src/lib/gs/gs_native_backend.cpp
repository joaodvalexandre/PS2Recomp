// MKSM: the native GS backend (PS2X_GS_BACKEND=native), see runtime/gs/gs_native_backend.h.

#include "runtime/gs/gs_native_backend.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_native_rules.h"
#include "runtime/gs/gs_texture_cache.h"
#include "runtime/gs/gs_texture_hash.h"
#include "runtime/gs/gs_texture_overlay.h"
#include "runtime/gs/gs_texture_pack_index.h"
#include "runtime/gs/gs_texture_replacements.h"
#include "ps2_frame_counter.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <thread>
#include <cstdio>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#define NGL_API __stdcall
#else
#define NGL_API
#endif

// GLFW (in raylib) loads the GL functions of the window's context, the one current on the window thread.
typedef void (*NglProc)(void);
extern "C" NglProc glfwGetProcAddress(const char *procname);

namespace
{
    std::atomic<uint32_t> g_pictureWidth{0}, g_pictureHeight{0};

    using GLuint = unsigned int;
    using GLenum = unsigned int;
    using GLint = int;
    using GLsizei = int;
    using GLboolean = unsigned char;
    using GLfloat = float;
    using GLdouble = double;
    using GLbitfield = unsigned int;
    using GLchar = char;
    using GLsizeiptr = std::ptrdiff_t;

    enum : GLenum
    {
        kTexture2D = 0x0DE1,
        kRgba = 0x1908,
        kRgba8 = 0x8058,
        kUnsignedByte = 0x1401,
        kFloat = 0x1406,
        kMinFilter = 0x2801,
        kMagFilter = 0x2800,
        kWrapS = 0x2802,
        kWrapT = 0x2803,
        kNearest = 0x2600,
        kLinear = 0x2601,
        kRepeat = 0x2901,
        kClampToEdge = 0x812F,
        kLinearMipmapLinear = 0x2703,
        kNearestMipmapNearest = 0x2700,
        kTextureMaxLevel = 0x813D,
        kCompressedRgbaBptc = 0x8E8C,
        kNumExtensions = 0x821D,
        kTextureMaxAnisotropy = 0x84FE,    // MKSM 0122: GL_EXT/ARB_texture_filter_anisotropic, core in 4.6
        kMaxTextureMaxAnisotropy = 0x84FF,
        kExtensions = 0x1F03,
        kTexture0 = 0x84C0,
        kTexture1 = 0x84C1,
        kFramebuffer = 0x8D40,
        kReadFramebuffer = 0x8CA8,
        kDrawFramebuffer = 0x8CA9,
        kColorAttachment0 = 0x8CE0,
        kDepthAttachment = 0x8D00,
        kFramebufferComplete = 0x8CD5,
        kDepthComponent = 0x1902,
        kDepthComponent32F = 0x8CAC,
        kColorBufferBit = 0x4000,
        kDepthBufferBit = 0x0100,
        kViewport = 0x0BA2,
        kBlend = 0x0BE2,
        kDepthTest = 0x0B71,
        kCullFace = 0x0B44,
        kScissorTest = 0x0C11,
        kZero = 0,
        kOne = 1,
        kSrcAlpha = 0x0302,
        kOneMinusSrcAlpha = 0x0303,
        kSrc1Alpha = 0x8589,
        kOneMinusSrc1Alpha = 0x88FB,
        kDstAlpha = 0x0304,
        kOneMinusDstAlpha = 0x0305,
        kConstantAlpha = 0x8003,
        kOneMinusConstantAlpha = 0x8004,
        kFuncAdd = 0x8006,
        kFuncSubtract = 0x800A,
        kFuncReverseSubtract = 0x800B,
        kAlways = 0x0207,
        kGreater = 0x0204,
        kGequal = 0x0206,
        kLequal = 0x0203,
        kVertexShader = 0x8B31,
        kFragmentShader = 0x8B30,
        kCompileStatus = 0x8B81,
        kLinkStatus = 0x8B82,
        kArrayBuffer = 0x8892,
        kStreamDraw = 0x88E0,
        kTriangles = 0x0004,
        kUnpackAlignment = 0x0CF5,
        kTextureBinding2D = 0x8069,
        kFramebufferBinding = 0x8CA6,
        kCurrentProgram = 0x8B8D,
        kVertexArrayBinding = 0x85B5,
        kArrayBufferBinding = 0x8894,
        kActiveTexture = 0x84E0,
        kVersion = 0x1F02,
    };

#define NGL_FUNCS(X)                                                                                                    \
    X(void, GenTextures, (GLsizei, GLuint *))                                                                            \
    X(void, DeleteTextures, (GLsizei, const GLuint *))                                                                   \
    X(void, BindTexture, (GLenum, GLuint))                                                                               \
    X(void, TexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *))                  \
    X(void, CompressedTexImage2D, (GLenum, GLint, GLenum, GLsizei, GLsizei, GLint, GLsizei, const void *))               \
    X(void, GenerateMipmap, (GLenum))                                                                                    \
    X(const unsigned char *, GetStringi, (GLenum, GLuint))                                                                \
    X(void, TexParameteri, (GLenum, GLenum, GLint))                                                                      \
    X(void, ActiveTexture, (GLenum))                                                                                     \
    X(void, GenFramebuffers, (GLsizei, GLuint *))                                                                        \
    X(void, DeleteFramebuffers, (GLsizei, const GLuint *))                                                               \
    X(void, BindFramebuffer, (GLenum, GLuint))                                                                           \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                                               \
    X(GLenum, CheckFramebufferStatus, (GLenum))                                                                          \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))               \
    X(void, Viewport, (GLint, GLint, GLsizei, GLsizei))                                                                  \
    X(void, GetIntegerv, (GLenum, GLint *))                                                                              \
    X(const unsigned char *, GetString, (GLenum))                                                                        \
    X(GLboolean, IsEnabled, (GLenum))                                                                                    \
    X(void, Enable, (GLenum))                                                                                            \
    X(void, Disable, (GLenum))                                                                                           \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                                                         \
    X(void, BlendEquationSeparate, (GLenum, GLenum))                                                                     \
    X(void, BlendColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                                            \
    X(void, DepthFunc, (GLenum))                                                                                         \
    X(void, DepthMask, (GLboolean))                                                                                      \
    X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                                                     \
    X(void, Scissor, (GLint, GLint, GLsizei, GLsizei))                                                                   \
    X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                                            \
    X(void, ClearDepth, (GLdouble))                                                                                      \
    X(void, Clear, (GLbitfield))                                                                                         \
    X(GLuint, CreateShader, (GLenum))                                                                                    \
    X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                                       \
    X(void, CompileShader, (GLuint))                                                                                     \
    X(void, GetShaderiv, (GLuint, GLenum, GLint *))                                                                      \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                                    \
    X(void, DeleteShader, (GLuint))                                                                                      \
    X(GLuint, CreateProgram, (void))                                                                                     \
    X(void, AttachShader, (GLuint, GLuint))                                                                              \
    X(void, LinkProgram, (GLuint))                                                                                       \
    X(void, GetProgramiv, (GLuint, GLenum, GLint *))                                                                     \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                                   \
    X(void, UseProgram, (GLuint))                                                                                        \
    X(GLint, GetUniformLocation, (GLuint, const GLchar *))                                                               \
    X(void, Uniform1i, (GLint, GLint))                                                                                   \
    X(void, Uniform1f, (GLint, GLfloat))                                                                                 \
    X(void, Uniform2f, (GLint, GLfloat, GLfloat))                                                                        \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                                                      \
    X(void, Uniform3f, (GLint, GLfloat, GLfloat, GLfloat))                                                               \
    X(void, GenVertexArrays, (GLsizei, GLuint *))                                                                        \
    X(void, BindVertexArray, (GLuint))                                                                                   \
    X(void, GenBuffers, (GLsizei, GLuint *))                                                                             \
    X(void, BindBuffer, (GLenum, GLuint))                                                                                \
    X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum))                                                      \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))                              \
    X(void, EnableVertexAttribArray, (GLuint))                                                                           \
    X(void, DrawArrays, (GLenum, GLint, GLsizei))                                                                        \
    X(void, GenSamplers, (GLsizei, GLuint *))                                                                            \
    X(void, SamplerParameteri, (GLuint, GLenum, GLint))                                                                  \
    X(void, SamplerParameterf, (GLuint, GLenum, GLfloat))                                                                \
    X(void, GetFloatv, (GLenum, GLfloat *))                                                                              \
    X(void, BindSampler, (GLuint, GLuint))                                                                               \
    X(void, PixelStorei, (GLenum, GLint))

    struct GL
    {
#define NGL_DECLARE(ret, name, args) ret(NGL_API *name) args = nullptr;
        NGL_FUNCS(NGL_DECLARE)
#undef NGL_DECLARE

        bool load(std::string &missing)
        {
#define NGL_LOAD(ret, name, args)                                                                                       \
    name = reinterpret_cast<ret(NGL_API *) args>(glfwGetProcAddress("gl" #name));                                       \
    if (!name)                                                                                                          \
        missing += " gl" #name;
            NGL_FUNCS(NGL_LOAD)
#undef NGL_LOAD
            return missing.empty();
        }
    };

    // the picture handed to the window: the shown rectangle of the display buffer, moved by a fraction of a line
    const char *kOutputVertexSource = R"(#version 330 core
void main()
{
    vec2 p = vec2(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0);
    gl_Position = vec4(p, 0.0, 1.0);
}
)";
    const char *kOutputFragmentSource = R"(#version 330 core
uniform sampler2D uSrc;
uniform vec4 uOrigin; // xy: the source pixel at the output's corner; zw: one over the source size
out vec4 oColour;
void main()
{
    oColour = vec4(texture(uSrc, (uOrigin.xy + gl_FragCoord.xy) * uOrigin.zw).rgb, 1.0); // the GS alpha is not transparency
}
)";

    const char *kVertexShaderSource = R"(#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec3 aTex;
layout(location = 3) in float aFog;
uniform vec2 uInvSize;
noperspective out vec4 vColor;
noperspective out vec3 vTex;
noperspective out float vFog;
void main()
{
    gl_Position = vec4(aPos.x * uInvSize.x - 1.0, aPos.y * uInvSize.y - 1.0, aPos.z * 2.0 - 1.0, 1.0);
    vColor = aColor;
    vTex = aTex;
    vFog = aFog;
}
)";

    // Values in 0-255 as the GS computes them; the target keeps colour / 255 and alpha / 128 (0x80 is 1.0), so that
    // the blend factors As, Ad and FIX are the GPU's.
    const char *kFragmentShaderSource = R"(#version 330 core
noperspective in vec4 vColor;
noperspective in vec3 vTex;
noperspective in float vFog;
uniform sampler2D uTex;
uniform int uTme;
uniform int uTfx;
uniform int uTcc;
uniform vec2 uTexScale;
uniform vec2 uWrap;    // MKSM 0121: CLAMP's WMS and WMT when a region mode (2, 3), else 0
uniform vec4 uRegion;  // MINU, MAXU, MINV, MAXV
uniform vec2 uTexSize; // the game texture's size, in texels
uniform float uTexAlpha;
uniform int uFge;
uniform vec3 uFogColor;
uniform int uAtst;
uniform float uAref;
uniform int uAfailPass;
uniform int uFba;
uniform int uDate;       // -1 none, else the alpha bit 7 a pixel of the target must have (DATM)
uniform sampler2D uDst;  // a copy of the target before the draw
layout(location = 0, index = 0) out vec4 oColor;
layout(location = 0, index = 1) out vec4 oBlend; // the alpha the blend uses: the source alpha before FBA
// GSNative::regionCoord
float regionCoord(float mode, float coord, float lo, float hi)
{
    if (mode == 2.0)
        return clamp(coord, lo + 0.5, hi + 0.5);
    if (mode == 3.0)
    {
        float texel = floor(coord);
        return float((int(texel) & int(lo)) | int(hi)) + (coord - texel);
    }
    return coord;
}
void main()
{
    if (uDate >= 0)
    {
        // the alpha is kept as value/128: 128 and up (bit 7 set) is stored as 1.0, 127 as 253/255
        bool bit7 = texelFetch(uDst, ivec2(gl_FragCoord.xy), 0).a * 255.0 > 254.0; // GSNative::dateBit7
        if (bit7 != (uDate != 0))
            discard;
    }
    vec4 f = floor(vColor * 255.0 + 0.5);
    vec4 c = f;
    if (uTme != 0)
    {
        vec2 uv = vTex.xy / vTex.z;
        if (uWrap.x >= 2.0 || uWrap.y >= 2.0)
        {
            vec2 tx = uv * uTexSize;
            tx.x = regionCoord(uWrap.x, tx.x, uRegion.x, uRegion.y);
            tx.y = regionCoord(uWrap.y, tx.y, uRegion.z, uRegion.w);
            uv = tx / uTexSize;
        }
        vec4 s = texture(uTex, uv * uTexScale);
        vec4 t = floor(vec4(s.rgb * 255.0, s.a * uTexAlpha) + 0.5);
        if (uTfx == 1)
            c.rgb = t.rgb;
        else if (uTfx == 0)
            c.rgb = min(floor(f.rgb * t.rgb / 128.0), 255.0);
        else
            c.rgb = min(floor(f.rgb * t.rgb / 128.0) + f.a, 255.0);
        if (uTcc == 0)
            c.a = f.a;
        else if (uTfx == 0)
            c.a = min(floor(f.a * t.a / 128.0), 255.0);
        else if (uTfx == 2)
            c.a = min(t.a + f.a, 255.0);
        else
            c.a = t.a;
    }
    if (uFge != 0)
    {
        float fog = floor(vFog * 255.0 + 0.5);
        c.rgb = floor(fog * c.rgb / 256.0) + floor((255.0 - fog) * uFogColor / 256.0);
    }
    if (uAtst >= 0)
    {
        bool pass = true;
        if (uAtst == 0) pass = false;
        else if (uAtst == 2) pass = c.a < uAref;
        else if (uAtst == 3) pass = c.a <= uAref;
        else if (uAtst == 4) pass = c.a == uAref;
        else if (uAtst == 5) pass = c.a >= uAref;
        else if (uAtst == 6) pass = c.a > uAref;
        else if (uAtst == 7) pass = c.a != uAref;
        if (pass == (uAfailPass != 0))
            discard;
    }
    // FBA sets the top bit of the alpha written, not of the one blended with
    float a = uFba != 0 ? max(c.a, 128.0) : c.a;
    oColor = vec4(c.rgb / 255.0, a / 128.0);
    oBlend = vec4(0.0, 0.0, 0.0, c.a / 128.0);
}
)";

    struct Vtx
    {
        float x, y, z;
        uint8_t c[4];
        float s, t, q;
        uint8_t fog;
        uint8_t pad[3];
    };
    static_assert(sizeof(Vtx) == 32, "vertex layout");

    // Everything of a draw that sets GL state; draws with equal keys in a row are one GL draw.
    struct DrawKey
    {
        uint32_t fbp, fbw, fpsm, fbmsk;
        uint32_t zbp, zpsm, zmask, ztst;
        uint32_t ate, atst, aref, afail;
        uint32_t abe, alphaLo, alphaHi;
        uint32_t tme, tfx, tcc, linear, wrapU, wrapV;
        uint32_t regionU, regionV, region[4]; // MKSM 0121: CLAMP's region modes (2, 3; else 0) and MINU..MAXV
        uint32_t fge, fogColor, fba;
        uint32_t scissor[4];
        uint32_t texKind; // 0 none, 1 a decoded texture, 2 a colour target
        uint32_t texId;   // the decoded texture's id, or the target's FBP
        uint32_t texW, texH;
        uint32_t date, datm; // the destination alpha test: on, and the bit 7 a pixel must have to be drawn
    };

    enum class CmdKind : uint8_t
    {
        Draw,
        Texture,
        FreeTexture,
        WriteRect,
        DropTarget,
        Reset,
        Display, // MKSM: patch 0119, a flip: index into displays
    };
    struct Cmd
    {
        CmdKind kind;
        uint32_t index;
    };
    struct DrawCmd
    {
        DrawKey key;
        uint32_t first, count;
    };
    // MKSM: a replacement picture from an HD pack in PCSX2's format (PS2X_HD_TEXTURES), loaded on a worker thread
    // from the pack's cache (BC7 with its mipmaps, made by the launcher) or its PNG, uploaded on the window thread
    struct HdImage
    {
        std::atomic<int> state{0}; // 0 loading, 1 ready, 2 failed
        std::string path;          // the PNG, when there is no cache entry
        const GSTextureCache::FileEntry *cached = nullptr;
        uint32_t w = 0, h = 0, levels = 1;
        bool bc7 = false;
        std::vector<uint8_t> data;
        uint32_t gl = 0; // the window thread's texture
    };

    struct TexCmd
    {
        uint32_t id, w, h;
        std::vector<uint8_t> rgba;
        std::shared_ptr<HdImage> hd; // the pack's picture of this texture, if it has one
    };
    struct RectCmd
    {
        uint32_t fbp, fbw, psm;
        uint32_t x, y, w, h;
        std::vector<uint8_t> rgba; // the GS's alpha
    };
    struct Record
    {
        std::vector<Vtx> verts;
        std::vector<Cmd> cmds;
        std::vector<DrawCmd> draws;
        std::vector<TexCmd> textures;
        std::vector<RectCmd> rects;
        std::vector<uint32_t> values; // FreeTexture ids, DropTarget FBPs
        std::vector<GSPresentationRequest> displays; // the flips (patch 0119)

        void clear()
        {
            verts.clear();
            cmds.clear();
            draws.clear();
            textures.clear();
            rects.clear();
            values.clear();
            displays.clear();
        }
    };

    struct TexKey
    {
        uint64_t tex0 = 0;
        uint64_t texa = 0;
        bool operator==(const TexKey &o) const { return tex0 == o.tex0 && texa == o.texa; }
    };
    struct TexKeyHash
    {
        size_t operator()(const TexKey &k) const
        {
            return std::hash<uint64_t>()(k.tex0 * 0x9E3779B97F4A7C15ull ^ k.texa);
        }
    };
    struct TexEntry
    {
        uint32_t id = 0, w = 0, h = 0;
        std::vector<uint32_t> pages;
        uint64_t checkedGen = 0;
        uint64_t hash = 0;
        uint64_t lastUse = 0;
        uint32_t mean[4] = {}; // the decoded picture's mean RGBA (PS2X_NATIVE_TRACE)
        std::shared_ptr<HdImage> hd;
        // MKSM: the pictures it held before, by their data's hash: a game that loads several textures into the same
        // memory in turn (each character's, every frame) gets each back without decoding and uploading it again
        struct Earlier
        {
            uint64_t hash = 0;
            uint32_t id = 0, w = 0, h = 0;
            std::shared_ptr<HdImage> hd;
        };
        std::vector<Earlier> earlier; // the most recent last
    };
    constexpr size_t kTexEarlierMax = 8;

    // A buffer drawn into, as the producer knows it (to send the uploads into it to the GPU copy).
    struct TargetInfo
    {
        uint32_t fbp = 0, fbw = 0, psm = 0, height = 0;
        std::vector<uint32_t> pages;
    };

    bool isColourPsm(uint32_t psm)
    {
        return psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    }

    uint64_t hashBytes(const uint8_t *data, size_t size, uint64_t h)
    {
        const uint64_t k = 0x9E3779B97F4A7C15ull;
        size_t i = 0;
        for (; i + 8 <= size; i += 8)
        {
            uint64_t v;
            std::memcpy(&v, data + i, 8);
            h = (h ^ (v * k)) * 0xBF58476D1CE4E5B9ull;
            h ^= h >> 29;
        }
        for (; i < size; ++i)
            h = (h ^ data[i]) * 0x100000001B3ull;
        return h;
    }

    // A rectangle of a colour buffer as RGBA with the GS's alpha (CT24: 0x80, as the GS blends it).
    void readColourRect(const uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t psm, uint32_t x, uint32_t y,
                        uint32_t w, uint32_t h, std::vector<uint8_t> &out)
    {
        using namespace GSTextureHash;
        out.assign(size_t(w) * h * 4, 0);
        Layout l{};
        if (!vram || !layoutOf(psm, l))
            return;
        Tex0 t{};
        t.tbp0 = bp;
        t.tbw = std::max<uint32_t>(bw, 1u);
        t.psm = psm;
        Texa a{};
        a.ta0 = 0x80;
        a.ta1 = 0x80;
        for (uint32_t row = 0; row < h; ++row)
            for (uint32_t col = 0; col < w; ++col)
            {
                const uint32_t v = readTexel(vram, l, t, a, x + col, y + row);
                uint8_t *d = &out[(size_t(row) * w + col) * 4];
                d[0] = uint8_t(v);
                d[1] = uint8_t(v >> 8);
                d[2] = uint8_t(v >> 16);
                d[3] = psm == GS_PSM_CT24 ? 0x80 : uint8_t(v >> 24);
            }
    }

    // T8H, T4HL, T4HH: palette indices in the top byte (or one of its nibbles) of a 32-bit pixel
    bool isHighPalette(uint32_t psm)
    {
        return psm == GS_PSM_T8H || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool decodeHighPalette(const uint8_t *vram, uint64_t tex0, uint64_t texa, std::vector<uint8_t> &out, uint32_t &width,
                           uint32_t &height)
    {
        using namespace GSTextureHash;
        Tex0 t = Tex0::decode(tex0);
        if (t.tw > 10 || t.th > 10)
            return false;
        const uint32_t psm = t.psm;
        Tex0 indexed = t;
        indexed.psm = psm == GS_PSM_T8H ? PSM_T8 : PSM_T4;
        std::vector<uint32_t> palette;
        if (!paletteFull(vram, t, indexed, Texa::decode(texa), Texclut(), palette))
            return false;
        Layout l{};
        layoutOf(PSM_CT32, l);
        Tex0 pixels = t;
        pixels.psm = PSM_CT32;
        const Texa a = Texa::decode(texa);
        width = 1u << t.tw;
        height = 1u << t.th;
        out.assign(size_t(width) * height * 4, 0);
        for (uint32_t y = 0; y < height; ++y)
            for (uint32_t x = 0; x < width; ++x)
            {
                const uint32_t v = readTexel(vram, l, pixels, a, x, y);
                const uint32_t index = psm == GS_PSM_T8H ? v >> 24 : psm == GS_PSM_T4HL ? (v >> 24) & 0xFu : v >> 28;
                const uint32_t c = index < palette.size() ? palette[index] : 0u;
                uint8_t *d = &out[(size_t(y) * width + x) * 4];
                d[0] = uint8_t(c);
                d[1] = uint8_t(c >> 8);
                d[2] = uint8_t(c >> 16);
                d[3] = uint8_t(c >> 24);
            }
        return true;
    }

    class GSNativeBackend final : public GSRasterBackend
    {
    public:
        GSNativeBackend()
        {
            if (const char *s = std::getenv("PS2X_NATIVE_SCALE"))
            {
                const int v = std::atoi(s);
                if (v >= 1 && v <= 8)
                    m_fixedScale = static_cast<uint32_t>(v);
            }
            if (const char *s = std::getenv("PS2X_GS_RESOLUTION"))
                m_double = std::string(s) == "2";
            if (const char *s = std::getenv("PS2X_NATIVE_FIELD_SHIFT"))
                m_fieldShift = std::atoi(s);
            m_traceDisplay = std::getenv("PS2X_NATIVE_TRACE_DISPLAY") != nullptr;
            m_traceDisplayEvery = m_traceDisplay && std::atoi(std::getenv("PS2X_NATIVE_TRACE_DISPLAY")) >= 2;
            if (const char *s = std::getenv("PS2X_NATIVE_TRACE"))
                m_traceAt = std::strtoull(s, nullptr, 10);
        }

        ~GSNativeBackend() override
        {
            if (m_hd.loader.joinable())
            {
                {
                    std::lock_guard<std::mutex> lock(m_hd.mutex);
                    m_hd.stop = true;
                }
                m_hd.wake.notify_all();
                m_hd.loader.join();
            }
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            m_mem.Initialize(vram, vramSize);
            m_vram = vram;
            m_vramSize = vramSize;
            if (!m_hd.open)
                openHdPack();
        }

        void Reset() override
        {
            m_mem.Reset();
            std::lock_guard<std::mutex> lock(m_recMutex);
            m_textures.clear();
            m_targets.clear();
            m_depths.clear();
            m_haveLastKey = false;
            m_lastTexValid = false;
            m_rec.cmds.push_back({CmdKind::Reset, 0});
        }

        void Submit(const GSPrimitiveBatch &batch) override;

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override { m_mem.LoadClut(tex0, texclut); }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            if (m_traceNow)
                std::cerr << "[gs-native] transfer dir " << command.direction << std::hex << " src " << command.bitbltbuf.sbp
                          << "/" << uint32_t(command.bitbltbuf.sbw) << "/" << uint32_t(command.bitbltbuf.spsm) << " dst "
                          << command.bitbltbuf.dbp << "/" << uint32_t(command.bitbltbuf.dbw) << "/"
                          << uint32_t(command.bitbltbuf.dpsm) << std::dec << " at " << command.trxpos.ssax << ","
                          << command.trxpos.ssay << " -> " << command.trxpos.dsax << "," << command.trxpos.dsay << " size "
                          << command.trxreg.rrw << "x" << command.trxreg.rrh << std::endl;
            m_mem.BeginTransfer(command);
            m_transfer = command;
            m_transferPages.clear();
            const auto &b = command.bitbltbuf;
            GSNative::pagesOfRect(b.dbp, b.dbw, b.dpsm, command.trxpos.dsax, command.trxpos.dsay, command.trxreg.rrw,
                                  command.trxreg.rrh, m_transferPages);
            if (command.direction == 2u) // local to local, done at once
                transferWritten(true);
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            m_mem.UploadImage(data, sizeBytes);
            if (m_transfer.direction != 0u)
                return;
            const GSTransferSnapshot s = m_mem.GetTransferSnapshot();
            transferWritten(s.totalPixels != 0u && s.copiedPixels >= s.totalPixels);
        }

        void SetPictureSettings(uint32_t, bool highResolution) override { m_double = highResolution; }

        void Flush() override {}
        void TextureFlush() override {}
        void Sync(GSSyncReason) override {}
        PresentationFrame Present(const GSPresentationRequest &request) override;
        void DisplayChanged(const GSPresentationRequest &request) override; // patch 0119

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            m_mem.ClearFramebuffer(context, rgba);
            GSPrimitiveBatch batch{};
            batch.state.context = context;
            batch.state.context.test = 0x30000ull; // no alpha test, depth always
            batch.state.context.zbuf.zmask = true;
            batch.state.prim.type = GS_PRIM_SPRITE;
            batch.vertexCount = 2;
            const float ox = float(context.xyoffset.ofx) / 16.0f, oy = float(context.xyoffset.ofy) / 16.0f;
            batch.vertices[0].x = float(context.scissor.x0) + ox;
            batch.vertices[0].y = float(context.scissor.y0) + oy;
            batch.vertices[1].x = float(context.scissor.x1) + 1.0f + ox;
            batch.vertices[1].y = float(context.scissor.y1) + 1.0f + oy;
            batch.vertices[1].r = uint8_t(rgba);
            batch.vertices[1].g = uint8_t(rgba >> 8);
            batch.vertices[1].b = uint8_t(rgba >> 16);
            batch.vertices[1].a = uint8_t(rgba >> 24);
            Submit(batch);
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            return m_mem.ConsumeLocalToHostBytes(dst, maxBytes);
        }
        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            return m_mem.ReadVram(psm, base, bw, x, y);
        }
        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            m_mem.WriteVram(psm, base, bw, x, y, value);
            std::vector<uint32_t> pages;
            GSNative::pagesOfRect(base, bw, psm, x, y, 1, 1, pages);
            markPages(pages);
        }
        void SnapshotVram(std::vector<uint8_t> &out) const override { m_mem.SnapshotVram(out); }
        GSTransferSnapshot GetTransferSnapshot() const override { return m_mem.GetTransferSnapshot(); }

    private:
        // ---- producer side (the thread that calls Submit and the transfers) ----
        void markPages(const std::vector<uint32_t> &pages)
        {
            ++m_gen;
            for (uint32_t p : pages)
                m_pageGen[p % GSNative::kPages] = m_gen;
        }
        void transferWritten(bool complete);
        void resolveTexture(const GSDrawState &state, DrawKey &key);
        void noteTarget(const DrawKey &key);
        static bool overlaps(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b)
        {
            for (uint32_t x : a)
                if (std::find(b.begin(), b.end(), x) != b.end())
                    return true;
            return false;
        }

        // ---- window thread (GL) ----
        struct GlTarget
        {
            uint32_t fbw = 0, w = 0, h = 0; // PS2 pixels
            uint32_t glW = 0, glH = 0;
            float sx = 1, sy = 1;
            GLuint tex = 0;
            bool drawn = false; // drawn into or written by a transfer; else read from memory at each picture
            uint64_t drawGen = 0, shownGen = ~0ull; // draws into it; the draws it had when first shown
            GSNative::FieldVote field;              // the field its pictures are for (the majority of the fields its new pictures were first shown on)
        };
        struct GlDepth
        {
            uint32_t glW = 0, glH = 0;
            GLuint tex = 0;
        };
        bool initGl();
        GlTarget &targetFor(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t lines);
        void dropAllTargets();
        GlDepth &depthFor(uint32_t zbp, uint32_t glW, uint32_t glH);
        GLuint fboFor(GLuint colour, GLuint depth);
        void forgetTexture(GLuint tex);
        void writeRect(const GlTarget &t, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const std::vector<uint8_t> &rgba);
        void replay(const Record &rec);
        void drawOne(const DrawCmd &d);
        GLuint newTexture(uint32_t w, uint32_t h, GLenum internal, GLenum format, GLenum type, const void *pixels);

        GSCpuBackend m_mem;
        uint8_t *m_vram = nullptr;
        uint32_t m_vramSize = 0;
        uint32_t m_fixedScale = 0;       // PS2X_NATIVE_SCALE: n times the PS2's resolution
        std::atomic<bool> m_double{false}; // 2x: twice the shown size

        // producer
        std::mutex m_recMutex;
        Record m_rec;
        GSTransferCommand m_transfer{};
        std::vector<uint32_t> m_transferPages;
        uint64_t m_gen = 1;
        uint64_t m_pageGen[GSNative::kPages] = {};
        std::unordered_map<TexKey, TexEntry, TexKeyHash> m_textures;
        uint32_t m_nextTexId = 1;
        uint64_t m_useClock = 0;
        TexKey m_lastTexKey{};
        uint64_t m_lastTexGen = 0;
        bool m_lastTexValid = false;
        uint32_t m_lastTexId = 0, m_lastTexW = 0, m_lastTexH = 0;
        std::unordered_map<uint32_t, TargetInfo> m_targets;
        std::unordered_map<uint32_t, TargetInfo> m_depths;
        DrawKey m_lastKey{};
        bool m_haveLastKey = false;
        bool m_traceDisplayEvery = false; // =2: every present, with the shown buffer's draws (the shots' frame number)
        bool m_loggedFormat[64] = {};
        bool m_traceDisplay = false; // PS2X_NATIVE_TRACE_DISPLAY: each change of the shown buffer and display
        uint64_t m_lastDispfb = 0, m_lastDisplay = 0, m_lastSmode2 = 0;
        std::atomic<bool> m_traceNow{false}; // PS2X_NATIVE_TRACE=<picture>: the draws of that picture (set by Present, read by Submit)
        uint64_t m_presents = 0;
        uint64_t m_traceAt = 0;
        int m_fieldShift = 1; // PS2X_NATIVE_FIELD_SHIFT: 1 the fields lined up (progressive), 0 not, -1 the other way
        GLuint m_outProgram = 0, m_outVao = 0;
        GLint m_uOutOrigin = -1, m_uOutSrc = -1;

        // window thread
        Record m_replay;
        GSPresentationRequest m_flip{}; // patch 0119: the last flip replayed
        bool m_haveFlip = false;
        GL m_gl;
        bool m_glTried = false, m_glReady = false;
        GLuint m_program = 0, m_vao = 0, m_vbo = 0;
        GLuint m_samplers[8] = {};
        GLint m_uInvSize = -1, m_uTme = -1, m_uTfx = -1, m_uTcc = -1, m_uTexScale = -1, m_uTexAlpha = -1, m_uFge = -1,
              m_uFogColor = -1, m_uAtst = -1, m_uAref = -1, m_uAfailPass = -1, m_uFba = -1, m_uTex = -1, m_uDate = -1,
              m_uDst = -1, m_uWrap = -1, m_uRegion = -1, m_uTexSize = -1;
        std::unordered_map<uint32_t, GlTarget> m_glTargets;
        std::unordered_map<uint32_t, GlDepth> m_glDepths;
        std::unordered_map<uint64_t, GLuint> m_fbos;
        std::unordered_map<uint32_t, GLuint> m_glTextures;

        // MKSM: the HD pack (PS2X_HD_TEXTURES, a pack in PCSX2's format, as the GPU backend reads it): its index and
        // cache, the pictures asked for by name (the producer thread), a loader thread
        struct HdPack
        {
            bool open = false;
            bool trace = false; // PS2X_HD_TRACE
            std::filesystem::path root;
            GSTexturePack::PackIndex index;
            GSTextureCache::Reader cache;
            bool cached = false;
            std::map<GSTexturePack::Key, std::shared_ptr<HdImage>> images; // a null one: no picture in the pack
            std::mutex mutex;
            std::condition_variable wake;
            std::deque<std::shared_ptr<HdImage>> jobs;
            std::thread loader;
            bool stop = false;
        } m_hd;
        std::unordered_map<uint32_t, std::shared_ptr<HdImage>> m_glHd; // the window thread: a texture's picture
        GLuint m_hdSamplers[8] = {};
        bool m_bptc = false;           // the context reads BC7
        bool m_loggedNoBptc = false;
        void openHdPack();
        void hdLoaderLoop();
        std::shared_ptr<HdImage> hdFor(uint64_t tex0, uint64_t texa);
        GLuint hdTexture(HdImage &image);
        GLuint m_readFbo = 0, m_drawFbo = 0;
        GLuint m_scratch = 0;
        uint32_t m_scratchW = 0, m_scratchH = 0;
        GLuint m_output = 0;
        uint32_t m_outputW = 0, m_outputH = 0;
        float m_curSx = 0, m_curSy = 0;
        bool m_rescale = false;
        GLuint m_boundFbo = ~0u;
    };

    // ---------------------------------------------------------------- producer

    void GSNativeBackend::transferWritten(bool complete)
    {
        if (m_transferPages.empty())
            return;
        markPages(m_transferPages);
        m_lastTexValid = false;
        if (!complete)
            return;
        std::lock_guard<std::mutex> lock(m_recMutex);
        const auto &b = m_transfer.bitbltbuf;
        for (auto it = m_targets.begin(); it != m_targets.end();)
        {
            TargetInfo &t = it->second;
            // T8H, T4HL, T4HH write only the top bits of pixels a buffer may share (its RGB stays drawn)
            if (isHighPalette(b.dpsm) || !overlaps(m_transferPages, t.pages))
            {
                ++it;
                continue;
            }
            // a picture written into the buffer (a movie frame, a background): to the GPU copy; anything else (a
            // texture in memory the buffer no longer uses): the copy is dropped, read from memory again when drawn
            const uint32_t base = t.fbp * 32u;
            uint32_t pw = 64, ph = 32;
            GSNative::pageSize(b.dpsm, pw, ph);
            const uint32_t perRow = std::max<uint32_t>(1u, (std::max<uint32_t>(t.fbw, 1u) * 64u) / pw);
            if (isColourPsm(b.dpsm) && b.dbp >= base && (b.dbp - base) % 32u == 0u &&
                std::max<uint32_t>(b.dbw, 1u) == std::max<uint32_t>(t.fbw, 1u))
            {
                const uint32_t pageOffset = (b.dbp - base) / 32u;
                RectCmd r{};
                r.fbp = t.fbp;
                r.fbw = t.fbw;
                r.psm = t.psm;
                r.x = m_transfer.trxpos.dsax + (pageOffset % perRow) * pw;
                r.y = m_transfer.trxpos.dsay + (pageOffset / perRow) * ph;
                r.w = m_transfer.trxreg.rrw;
                r.h = m_transfer.trxreg.rrh;
                readColourRect(m_vram, b.dbp, b.dbw, b.dpsm, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay, r.w, r.h,
                               r.rgba);
                m_rec.cmds.push_back({CmdKind::WriteRect, uint32_t(m_rec.rects.size())});
                m_rec.rects.push_back(std::move(r));
                ++it;
            }
            else
            {
                m_rec.cmds.push_back({CmdKind::DropTarget, uint32_t(m_rec.values.size())});
                m_rec.values.push_back(t.fbp);
                it = m_targets.erase(it);
                m_haveLastKey = false;
            }
        }
    }

    void GSNativeBackend::noteTarget(const DrawKey &key)
    {
        const uint32_t height = std::min<uint32_t>(key.scissor[3] + 1u, 1024u);
        TargetInfo &t = m_targets[key.fbp];
        if (t.fbw != key.fbw || t.psm != key.fpsm || height > t.height)
        {
            t.fbp = key.fbp;
            t.fbw = key.fbw;
            t.psm = key.fpsm;
            t.height = std::max(t.height, height);
            t.pages.clear();
            GSNative::pagesOfRect(key.fbp * 32u, key.fbw, key.fpsm, 0, 0, std::max<uint32_t>(key.fbw, 1u) * 64u,
                                  t.height, t.pages);
        }
    }

    void GSNativeBackend::resolveTexture(const GSDrawState &state, DrawKey &key)
    {
        const GSTex0Reg &t = state.context.tex0;
        // a colour buffer drawn into, read as a texture: the GPU copy
        auto target = m_targets.find(t.tbp0 / 32u);
        if ((t.tbp0 & 31u) == 0u && target != m_targets.end() && isColourPsm(t.psm))
        {
            key.texKind = 2;
            key.texId = target->first;
            key.texW = 1u << std::min<uint32_t>(t.tw, 10u);
            key.texH = 1u << std::min<uint32_t>(t.th, 10u);
            return;
        }

        using namespace GSTextureHash;
        const bool palette = isPalette(t.psm) || isHighPalette(t.psm);
        TexKey k{};
        k.tex0 = uint64_t(t.tbp0) | uint64_t(t.tbw) << 14 | uint64_t(t.psm) << 20 | uint64_t(t.tw) << 26 |
                 uint64_t(t.th) << 30;
        if (palette)
            k.tex0 |= uint64_t(t.cbp) << 37 | uint64_t(t.cpsm) << 51 | uint64_t(t.csm) << 55 | uint64_t(t.csa) << 56;
        const bool texa = usesTexa(t.psm) || (palette && (t.cpsm == GS_PSM_CT16 || t.cpsm == GS_PSM_CT16S));
        if (texa)
            k.texa = uint64_t(state.texa.ta0) | uint64_t(state.texa.aem ? 1u : 0u) << 15 | uint64_t(state.texa.ta1) << 32;

        if (m_lastTexValid && k == m_lastTexKey && m_lastTexGen == m_gen)
        {
            key.texKind = m_lastTexId ? 1u : 0u;
            key.texId = m_lastTexId;
            key.texW = m_lastTexW;
            key.texH = m_lastTexH;
            return;
        }

        TexEntry &e = m_textures[k];
        e.lastUse = ++m_useClock;
        if (e.pages.empty())
        {
            const uint32_t w = 1u << std::min<uint32_t>(t.tw, 10u), h = 1u << std::min<uint32_t>(t.th, 10u);
            GSNative::pagesOfRect(t.tbp0, t.tbw, t.psm, 0, 0, w, h, e.pages);
            if (palette)
                GSNative::pagesOfRect(t.cbp, 1, GS_PSM_CT32, 0, 0, 64, 32, e.pages);
        }
        uint64_t newest = 0;
        for (uint32_t p : e.pages)
            newest = std::max(newest, m_pageGen[p]);
        if (e.id == 0u || newest > e.checkedGen)
        {
            uint64_t h = 0xCBF29CE484222325ull;
            for (uint32_t p : e.pages)
                if (size_t(p + 1u) * 8192u <= m_vramSize)
                    h = hashBytes(m_vram + size_t(p) * 8192u, 8192u, h);
            h ^= k.texa;
            if (h != e.hash || e.id == 0u)
            {
                // the picture it held before is kept; one held earlier with this data comes back
                if (e.id != 0u)
                    e.earlier.push_back({e.hash, e.id, e.w, e.h, e.hd});
                e.id = 0u;
                e.hd = nullptr;
                for (auto it = e.earlier.begin(); it != e.earlier.end(); ++it)
                    if (it->hash == h)
                    {
                        e.id = it->id, e.w = it->w, e.h = it->h, e.hd = it->hd, e.hash = h;
                        e.earlier.erase(it);
                        break;
                    }
                if (e.earlier.size() > kTexEarlierMax)
                {
                    std::lock_guard<std::mutex> lock(m_recMutex);
                    m_rec.cmds.push_back({CmdKind::FreeTexture, uint32_t(m_rec.values.size())});
                    m_rec.values.push_back(e.earlier.front().id);
                    e.earlier.erase(e.earlier.begin());
                }
            }
            if (e.id == 0u || h != e.hash)
            {
                TexCmd cmd{};
                const bool decoded = isHighPalette(t.psm)
                                         ? decodeHighPalette(m_vram, k.tex0, k.texa, cmd.rgba, cmd.w, cmd.h)
                                         : GSTextureOverlay::decodeBase(m_vram, k.tex0, k.texa, k.tex0, cmd.rgba, cmd.w, cmd.h);
                if (!decoded && t.psm < 64u && !m_loggedFormat[t.psm])
                {
                    m_loggedFormat[t.psm] = true;
                    std::cerr << "[gs] native backend: textures of format 0x" << std::hex << uint32_t(t.psm) << std::dec
                              << " are not decoded (drawn untextured)" << std::endl;
                }
                if (decoded)
                {
                    std::lock_guard<std::mutex> lock(m_recMutex);
                    if (e.id != 0u)
                    {
                        m_rec.cmds.push_back({CmdKind::FreeTexture, uint32_t(m_rec.values.size())});
                        m_rec.values.push_back(e.id);
                    }
                    e.id = m_nextTexId++;
                    e.w = cmd.w;
                    e.h = cmd.h;
                    if (m_traceAt)
                    {
                        uint64_t sum[4] = {};
                        for (size_t i = 0; i < cmd.rgba.size(); ++i)
                            sum[i & 3] += cmd.rgba[i];
                        const uint64_t n = std::max<uint64_t>(1u, cmd.rgba.size() / 4u);
                        for (int c = 0; c < 4; ++c)
                            e.mean[c] = uint32_t(sum[c] / n);
                    }
                    cmd.id = e.id;
                    // the pack's key is a hash of the texture's data: made only while the HD pictures are on
                    if (m_hd.open && ps2xTextureReplacementsOn() && !isHighPalette(t.psm))
                        cmd.hd = e.hd = hdFor(k.tex0, k.texa);
                    m_rec.cmds.push_back({CmdKind::Texture, uint32_t(m_rec.textures.size())});
                    m_rec.textures.push_back(std::move(cmd));
                }
                else
                {
                    e.id = 0u;
                }
                e.hash = h;
            }
            e.checkedGen = m_gen;
        }

        // too many textures: the half used longest ago goes
        if (m_textures.size() > 4096u)
        {
            std::vector<uint64_t> uses;
            uses.reserve(m_textures.size());
            for (const auto &kv : m_textures)
                uses.push_back(kv.second.lastUse);
            std::nth_element(uses.begin(), uses.begin() + uses.size() / 2, uses.end());
            const uint64_t cut = uses[uses.size() / 2];
            std::lock_guard<std::mutex> lock(m_recMutex);
            for (auto it = m_textures.begin(); it != m_textures.end();)
            {
                if (it->second.lastUse < cut && !(it->first == k))
                {
                    if (it->second.id)
                    {
                        m_rec.cmds.push_back({CmdKind::FreeTexture, uint32_t(m_rec.values.size())});
                        m_rec.values.push_back(it->second.id);
                    }
                    for (const TexEntry::Earlier &earlier : it->second.earlier)
                    {
                        m_rec.cmds.push_back({CmdKind::FreeTexture, uint32_t(m_rec.values.size())});
                        m_rec.values.push_back(earlier.id);
                    }
                    it = m_textures.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        const TexEntry &cur = m_textures[k];
        m_lastTexKey = k;
        m_lastTexGen = m_gen;
        m_lastTexValid = true;
        m_lastTexId = cur.id;
        m_lastTexW = cur.w;
        m_lastTexH = cur.h;
        key.texKind = cur.id ? 1u : 0u;
        key.texId = cur.id;
        key.texW = cur.w;
        key.texH = cur.h;
    }

    void GSNativeBackend::Submit(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &st = batch.state;
        const GSContext &ctx = st.context;

        DrawKey key;
        std::memset(&key, 0, sizeof(key));
        key.fbp = ctx.frame.fbp;
        key.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        key.fpsm = ctx.frame.psm;
        key.fbmsk = ctx.frame.fbmsk;
        key.zbp = ctx.zbuf.zbp;
        key.zpsm = ctx.zbuf.psm & 0xFu;
        key.zmask = ctx.zbuf.zmask ? 1u : 0u;
        const bool zte = ((ctx.test >> 16) & 1u) != 0u;
        key.ztst = zte ? uint32_t((ctx.test >> 17) & 3u) : 1u;
        if (key.ztst == 0u)
        {
            if (m_traceNow)
                std::cerr << "[gs-native] skip: depth never, fb " << std::hex << key.fbp << " zbp " << key.zbp << std::dec
                          << std::endl;
            return; // the depth test never passes
        }
        key.ate = uint32_t(ctx.test & 1u);
        key.atst = uint32_t((ctx.test >> 1) & 7u);
        key.aref = uint32_t((ctx.test >> 4) & 0xFFu);
        key.afail = uint32_t((ctx.test >> 12) & 3u);
        key.date = uint32_t((ctx.test >> 14) & 1u);
        key.datm = key.date ? uint32_t((ctx.test >> 15) & 1u) : 0u;
        if (!key.ate || key.atst == 1u)
            key.ate = key.atst = key.aref = key.afail = 0u;
        else if (key.atst == 0u && key.afail == 0u)
        {
            if (m_traceNow)
                std::cerr << "[gs-native] skip: alpha never, keep, fb " << std::hex << key.fbp << std::dec << std::endl;
            return; // nothing written
        }
        key.abe = st.prim.abe ? 1u : 0u;
        if (key.abe)
        {
            key.alphaLo = uint32_t(ctx.alpha & 0xFFu);
            key.alphaHi = uint32_t((ctx.alpha >> 32) & 0xFFu);
        }
        key.tme = st.prim.tme ? 1u : 0u;
        if (key.tme)
        {
            key.tfx = ctx.tex0.tfx;
            key.tcc = ctx.tex0.tcc;
            key.linear = st.linearFilter ? 1u : 0u;
            key.wrapU = uint32_t(ctx.clamp & 3u) == 0u ? 0u : 1u; // REPEAT, or a clamp (the region modes as clamps)
            key.wrapV = uint32_t((ctx.clamp >> 2) & 3u) == 0u ? 0u : 1u;
            // MKSM 0121: the region modes in the shader (region repeat keeps the sampler's repeat)
            const uint32_t wms = uint32_t(ctx.clamp & 3u), wmt = uint32_t((ctx.clamp >> 2) & 3u);
            if (wms >= 2u || wmt >= 2u)
            {
                key.regionU = wms >= 2u ? wms : 0u;
                key.regionV = wmt >= 2u ? wmt : 0u;
                key.region[0] = uint32_t((ctx.clamp >> 4) & 0x3FFu);
                key.region[1] = uint32_t((ctx.clamp >> 14) & 0x3FFu);
                key.region[2] = uint32_t((ctx.clamp >> 24) & 0x3FFu);
                key.region[3] = uint32_t((ctx.clamp >> 34) & 0x3FFu);
                if (wms == 3u)
                    key.wrapU = 0u;
                if (wmt == 3u)
                    key.wrapV = 0u;
            }
            resolveTexture(st, key);
            if (key.texKind == 0u)
            {
                key.tme = key.tfx = key.tcc = key.linear = key.wrapU = key.wrapV = 0u;
                key.regionU = key.regionV = 0u;
                std::memset(key.region, 0, sizeof(key.region));
            }
        }
        key.fge = st.prim.fge ? 1u : 0u;
        if (key.fge)
            key.fogColor = uint32_t(st.fogR) | uint32_t(st.fogG) << 8 | uint32_t(st.fogB) << 16;
        key.fba = uint32_t(ctx.fba & 1u);
        key.scissor[0] = ctx.scissor.x0;
        key.scissor[1] = ctx.scissor.y0;
        key.scissor[2] = ctx.scissor.x1;
        key.scissor[3] = ctx.scissor.y1;
        if (key.scissor[0] > key.scissor[2] || key.scissor[1] > key.scissor[3])
        {
            if (m_traceNow)
                std::cerr << "[gs-native] skip: empty scissor, fb " << std::hex << key.fbp << std::dec << std::endl;
            return;
        }

        const float ox = float(ctx.xyoffset.ofx) / 16.0f, oy = float(ctx.xyoffset.ofy) / 16.0f;
        const uint32_t zpsm = key.zpsm;
        const double zmax = zpsm == 0u ? 4294967295.0 : zpsm == 1u ? 16777215.0 : 65535.0;
        const double znorm = zmax + 1.0;
        const float texW = float(std::max<uint32_t>(st.textureWidth, 1u));
        const float texH = float(std::max<uint32_t>(st.textureHeight, 1u));

        auto make = [&](const GSVertex &v, const GSVertex &colour) -> Vtx
        {
            Vtx o{};
            o.x = v.x - ox;
            o.y = v.y - oy;
            o.z = float(std::min(std::max(v.z, 0.0), zmax) / znorm);
            o.c[0] = colour.r;
            o.c[1] = colour.g;
            o.c[2] = colour.b;
            o.c[3] = colour.a;
            if (st.prim.fst)
            {
                o.s = float(v.u) / 16.0f / texW;
                o.t = float(v.v) / 16.0f / texH;
                o.q = 1.0f;
            }
            else
            {
                o.s = v.s;
                o.t = v.t;
                o.q = v.q == 0.0f ? 1.0f : v.q;
            }
            o.fog = v.fog;
            return o;
        };

        Vtx out[6];
        int n = 0;
        const auto &vs = batch.vertices;
        switch (st.prim.type)
        {
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
        {
            if (batch.vertexCount < 3)
                return;
            for (int i = 0; i < 3; ++i)
                out[n++] = make(vs[i], st.prim.iip ? vs[i] : vs[2]);
            break;
        }
        case GS_PRIM_SPRITE:
        case GS_PRIM_POINT:
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP:
        {
            Vtx a{}, b{};
            if (st.prim.type == GS_PRIM_POINT)
            {
                a = make(vs[0], vs[0]);
                b = a;
                b.x += 1.0f;
                b.y += 1.0f;
            }
            else
            {
                if (batch.vertexCount < 2)
                    return;
                const bool sprite = st.prim.type == GS_PRIM_SPRITE;
                a = make(vs[0], sprite || !st.prim.iip ? vs[1] : vs[0]);
                b = make(vs[1], vs[1]);
                if (sprite)
                {
                    a.z = b.z;
                    a.fog = b.fog;
                    // the corners mix the two vertices' coordinates: as S/Q, T/Q
                    a.s /= a.q;
                    a.t /= a.q;
                    a.q = 1.0f;
                    b.s /= b.q;
                    b.t /= b.q;
                    b.q = 1.0f;
                }
                else
                {
                    // a line, one pixel wide: a thin quad along it
                    const float dx = b.x - a.x, dy = b.y - a.y;
                    const float len = std::sqrt(dx * dx + dy * dy);
                    if (len <= 0.0f)
                        return;
                    const float px = -dy / len * 0.5f, py = dx / len * 0.5f;
                    Vtx q[4] = {a, a, b, b};
                    q[0].x += px; q[0].y += py;
                    q[1].x -= px; q[1].y -= py;
                    q[2].x += px; q[2].y += py;
                    q[3].x -= px; q[3].y -= py;
                    out[0] = q[0]; out[1] = q[1]; out[2] = q[2];
                    out[3] = q[1]; out[4] = q[3]; out[5] = q[2];
                    n = 6;
                    break;
                }
            }
            Vtx c0 = a, c1 = a, c2 = b, c3 = b; // (x0,y0) (x1,y0) (x1,y1) (x0,y1)
            c1.x = b.x;
            c1.s = b.s;
            c1.c[0] = b.c[0]; c1.c[1] = b.c[1]; c1.c[2] = b.c[2]; c1.c[3] = b.c[3];
            c3 = b;
            c3.x = a.x;
            c3.s = a.s;
            c0.c[0] = b.c[0]; c0.c[1] = b.c[1]; c0.c[2] = b.c[2]; c0.c[3] = b.c[3];
            out[0] = c0; out[1] = c1; out[2] = c2;
            out[3] = c0; out[4] = c2; out[5] = c3;
            n = 6;
            break;
        }
        default:
            return;
        }

        std::lock_guard<std::mutex> lock(m_recMutex);
        if (!m_haveLastKey || std::memcmp(&key, &m_lastKey, sizeof(key)) != 0 || m_rec.cmds.empty() ||
            m_rec.cmds.back().kind != CmdKind::Draw)
        {
            if (!m_haveLastKey || key.fbp != m_lastKey.fbp || key.fbw != m_lastKey.fbw ||
                key.scissor[3] != m_lastKey.scissor[3] || key.fpsm != m_lastKey.fpsm)
                noteTarget(key);
            if (m_traceNow)
            {
                const GSTex0Reg &tx = ctx.tex0;
                std::cerr << "[gs-native] draw " << m_rec.draws.size() << " prim " << uint32_t(st.prim.type) << " fb "
                          << std::hex << key.fbp << " fbw " << std::dec << key.fbw << " fpsm " << key.fpsm << " fbmsk "
                          << std::hex << key.fbmsk << " zbp " << key.zbp << " ztst " << key.ztst << " zmask "
                          << key.zmask << " test " << ctx.test << " abe " << key.abe << " alpha " << key.alphaLo
                          << "/" << key.alphaHi << " tme " << uint32_t(st.prim.tme) << " tex " << tx.tbp0 << " psm "
                          << uint32_t(tx.psm) << " " << uint32_t(tx.tw) << "x" << uint32_t(tx.th) << " cbp " << tx.cbp
                          << " cpsm " << uint32_t(tx.cpsm) << " tfx " << uint32_t(tx.tfx) << " tcc "
                          << uint32_t(tx.tcc) << " kind " << key.texKind << " clamp " << ctx.clamp << " fge "
                          << key.fge << " fba " << key.fba << " date " << key.date << key.datm << std::dec << " ofs " << ctx.xyoffset.ofx << "," << ctx.xyoffset.ofy << " v0 " << vs[0].x << "," << vs[0].y
                          << " rgba " << uint32_t(vs[0].r) << "," << uint32_t(vs[0].g) << "," << uint32_t(vs[0].b)
                          << "," << uint32_t(vs[0].a) << " fst " << uint32_t(st.prim.fst) << " stq " << vs[0].s
                          << "," << vs[0].t << "," << vs[0].q << " uv " << vs[0].u << "," << vs[0].v << " fog "
                          << uint32_t(vs[0].fog) << " fogcol " << std::hex << key.fogColor << std::dec;
                if (key.texKind == 1u)
                    for (const auto &kv : m_textures)
                        if (kv.second.id == key.texId)
                            std::cerr << " mean " << kv.second.mean[0] << "," << kv.second.mean[1] << ","
                                      << kv.second.mean[2] << "," << kv.second.mean[3];
                std::cerr << std::endl;
            }
            m_rec.cmds.push_back({CmdKind::Draw, uint32_t(m_rec.draws.size())});
            m_rec.draws.push_back({key, uint32_t(m_rec.verts.size()), 0u});
            m_lastKey = key;
            m_haveLastKey = true;
        }
        m_rec.verts.insert(m_rec.verts.end(), out, out + n);
        m_rec.draws.back().count += uint32_t(n);
    }

    // ---------------------------------------------------------------- window thread

    GLuint GSNativeBackend::newTexture(uint32_t w, uint32_t h, GLenum internal, GLenum format, GLenum type,
                                       const void *pixels)
    {
        GLuint tex = 0;
        m_gl.GenTextures(1, &tex);
        m_gl.BindTexture(kTexture2D, tex);
        m_gl.TexParameteri(kTexture2D, kMinFilter, GLint(kNearest));
        m_gl.TexParameteri(kTexture2D, kMagFilter, GLint(kNearest));
        m_gl.TexParameteri(kTexture2D, kWrapS, GLint(kClampToEdge));
        m_gl.TexParameteri(kTexture2D, kWrapT, GLint(kClampToEdge));
        m_gl.TexImage2D(kTexture2D, 0, GLint(internal), GLsizei(w), GLsizei(h), 0, format, type, pixels);
        return tex;
    }

    bool GSNativeBackend::initGl()
    {
        m_glTried = true;
        std::string missing;
        if (!m_gl.load(missing))
        {
            std::cerr << "[gs] native backend: OpenGL functions missing:" << missing << std::endl;
            return false;
        }
        auto compile = [&](GLenum type, const char *source) -> GLuint
        {
            const GLuint s = m_gl.CreateShader(type);
            m_gl.ShaderSource(s, 1, &source, nullptr);
            m_gl.CompileShader(s);
            GLint ok = 0;
            m_gl.GetShaderiv(s, kCompileStatus, &ok);
            if (!ok)
            {
                char log[2048] = {};
                m_gl.GetShaderInfoLog(s, sizeof(log) - 1, nullptr, log);
                std::cerr << "[gs] native backend: shader: " << log << std::endl;
                return 0;
            }
            return s;
        };
        const GLuint vs = compile(kVertexShader, kVertexShaderSource);
        const GLuint fs = compile(kFragmentShader, kFragmentShaderSource);
        if (!vs || !fs)
            return false;
        m_program = m_gl.CreateProgram();
        m_gl.AttachShader(m_program, vs);
        m_gl.AttachShader(m_program, fs);
        m_gl.LinkProgram(m_program);
        GLint linked = 0;
        m_gl.GetProgramiv(m_program, kLinkStatus, &linked);
        m_gl.DeleteShader(vs);
        m_gl.DeleteShader(fs);
        if (!linked)
        {
            char log[2048] = {};
            m_gl.GetProgramInfoLog(m_program, sizeof(log) - 1, nullptr, log);
            std::cerr << "[gs] native backend: program: " << log << std::endl;
            return false;
        }
        {
            const GLuint ovs = compile(kVertexShader, kOutputVertexSource);
            const GLuint ofs = compile(kFragmentShader, kOutputFragmentSource);
            if (!ovs || !ofs)
                return false;
            m_outProgram = m_gl.CreateProgram();
            m_gl.AttachShader(m_outProgram, ovs);
            m_gl.AttachShader(m_outProgram, ofs);
            m_gl.LinkProgram(m_outProgram);
            m_gl.DeleteShader(ovs);
            m_gl.DeleteShader(ofs);
            GLint outLinked = 0;
            m_gl.GetProgramiv(m_outProgram, kLinkStatus, &outLinked);
            if (!outLinked)
            {
                std::cerr << "[gs] native backend: the output program does not link" << std::endl;
                return false;
            }
            m_uOutOrigin = m_gl.GetUniformLocation(m_outProgram, "uOrigin");
            m_uOutSrc = m_gl.GetUniformLocation(m_outProgram, "uSrc");
            m_gl.GenVertexArrays(1, &m_outVao);
        }
        m_uInvSize = m_gl.GetUniformLocation(m_program, "uInvSize");
        m_uTme = m_gl.GetUniformLocation(m_program, "uTme");
        m_uTfx = m_gl.GetUniformLocation(m_program, "uTfx");
        m_uTcc = m_gl.GetUniformLocation(m_program, "uTcc");
        m_uTexScale = m_gl.GetUniformLocation(m_program, "uTexScale");
        m_uTexAlpha = m_gl.GetUniformLocation(m_program, "uTexAlpha");
        m_uFge = m_gl.GetUniformLocation(m_program, "uFge");
        m_uFogColor = m_gl.GetUniformLocation(m_program, "uFogColor");
        m_uAtst = m_gl.GetUniformLocation(m_program, "uAtst");
        m_uAref = m_gl.GetUniformLocation(m_program, "uAref");
        m_uAfailPass = m_gl.GetUniformLocation(m_program, "uAfailPass");
        m_uFba = m_gl.GetUniformLocation(m_program, "uFba");
        m_uTex = m_gl.GetUniformLocation(m_program, "uTex");
        m_uDate = m_gl.GetUniformLocation(m_program, "uDate");
        m_uWrap = m_gl.GetUniformLocation(m_program, "uWrap");
        m_uRegion = m_gl.GetUniformLocation(m_program, "uRegion");
        m_uTexSize = m_gl.GetUniformLocation(m_program, "uTexSize");
        m_uDst = m_gl.GetUniformLocation(m_program, "uDst");

        m_gl.GenVertexArrays(1, &m_vao);
        m_gl.GenBuffers(1, &m_vbo);
        m_gl.BindVertexArray(m_vao);
        m_gl.BindBuffer(kArrayBuffer, m_vbo);
        m_gl.VertexAttribPointer(0, 3, kFloat, 0, sizeof(Vtx), reinterpret_cast<const void *>(offsetof(Vtx, x)));
        m_gl.VertexAttribPointer(1, 4, kUnsignedByte, 1, sizeof(Vtx), reinterpret_cast<const void *>(offsetof(Vtx, c)));
        m_gl.VertexAttribPointer(2, 3, kFloat, 0, sizeof(Vtx), reinterpret_cast<const void *>(offsetof(Vtx, s)));
        m_gl.VertexAttribPointer(3, 1, kUnsignedByte, 1, sizeof(Vtx), reinterpret_cast<const void *>(offsetof(Vtx, fog)));
        for (GLuint i = 0; i < 4; ++i)
            m_gl.EnableVertexAttribArray(i);
        m_gl.BindVertexArray(0);
        m_gl.BindBuffer(kArrayBuffer, 0);

        m_gl.GenSamplers(8, m_samplers);
        for (int i = 0; i < 8; ++i)
        {
            const GLint filter = GLint((i & 4) ? kLinear : kNearest);
            m_gl.SamplerParameteri(m_samplers[i], kMinFilter, filter);
            m_gl.SamplerParameteri(m_samplers[i], kMagFilter, filter);
            m_gl.SamplerParameteri(m_samplers[i], kWrapS, GLint((i & 1) ? kClampToEdge : kRepeat));
            m_gl.SamplerParameteri(m_samplers[i], kWrapT, GLint((i & 2) ? kClampToEdge : kRepeat));
        }
        m_gl.GenFramebuffers(1, &m_readFbo);
        m_gl.GenFramebuffers(1, &m_drawFbo);
        // the HD pictures' samplers: their mipmaps for minification
        m_gl.GenSamplers(8, m_hdSamplers);
        for (int i = 0; i < 8; ++i)
        {
            m_gl.SamplerParameteri(m_hdSamplers[i], kMinFilter, GLint((i & 4) ? kLinearMipmapLinear : kNearestMipmapNearest));
            m_gl.SamplerParameteri(m_hdSamplers[i], kMagFilter, GLint((i & 4) ? kLinear : kNearest));
            m_gl.SamplerParameteri(m_hdSamplers[i], kWrapS, GLint((i & 1) ? kClampToEdge : kRepeat));
            m_gl.SamplerParameteri(m_hdSamplers[i], kWrapT, GLint((i & 2) ? kClampToEdge : kRepeat));
        }
        {
            GLint extensions = 0;
            bool anisotropic = false;
            m_gl.GetIntegerv(kNumExtensions, &extensions);
            for (GLint i = 0; i < extensions; ++i)
                if (const unsigned char *e = m_gl.GetStringi(kExtensions, GLuint(i)))
                {
                    const char *name = reinterpret_cast<const char *>(e);
                    m_bptc = m_bptc || std::strcmp(name, "GL_ARB_texture_compression_bptc") == 0;
                    anisotropic = anisotropic || std::strcmp(name, "GL_EXT_texture_filter_anisotropic") == 0 ||
                                  std::strcmp(name, "GL_ARB_texture_filter_anisotropic") == 0;
                }
            // MKSM 0122: anisotropic filtering on the linear samplers (the HD pictures' with their mipmaps gain the
            // most), PS2X_NATIVE_ANISOTROPY=2|4|8|16, at most what the GPU offers
            const float wanted = GSNative::anisotropyOf(std::getenv("PS2X_NATIVE_ANISOTROPY"));
            if (wanted > 1.0f && anisotropic)
            {
                GLfloat most = 1.0f;
                m_gl.GetFloatv(kMaxTextureMaxAnisotropy, &most);
                const GLfloat level = std::min<GLfloat>(wanted, std::max<GLfloat>(most, 1.0f));
                for (int i = 4; i < 8; ++i)
                {
                    m_gl.SamplerParameterf(m_samplers[i], kTextureMaxAnisotropy, level);
                    m_gl.SamplerParameterf(m_hdSamplers[i], kTextureMaxAnisotropy, level);
                }
                std::cerr << "[gs] native backend: anisotropic filtering " << level << "x" << std::endl;
            }
            else if (wanted > 1.0f)
                std::cerr << "[gs] native backend: no anisotropic filtering on this GPU" << std::endl;
        }
        const unsigned char *version = m_gl.GetString(kVersion);
        std::cerr << "[gs] native backend: OpenGL " << (version ? reinterpret_cast<const char *>(version) : "?")
                  << (m_fixedScale ? ", fixed scale " + std::to_string(m_fixedScale)
                                   : std::string(m_double ? ", at twice the shown size" : ", at the shown size"))
                  << std::endl;
        return true;
    }

    GLuint GSNativeBackend::fboFor(GLuint colour, GLuint depth)
    {
        const uint64_t k = uint64_t(colour) << 32 | depth;
        auto it = m_fbos.find(k);
        if (it != m_fbos.end())
            return it->second;
        GLuint fbo = 0;
        m_gl.GenFramebuffers(1, &fbo);
        m_gl.BindFramebuffer(kFramebuffer, fbo);
        m_gl.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, colour, 0);
        if (depth)
            m_gl.FramebufferTexture2D(kFramebuffer, kDepthAttachment, kTexture2D, depth, 0);
        if (m_gl.CheckFramebufferStatus(kFramebuffer) != kFramebufferComplete)
            std::cerr << "[gs] native backend: incomplete framebuffer" << std::endl;
        m_boundFbo = fbo;
        m_fbos[k] = fbo;
        return fbo;
    }

    void GSNativeBackend::forgetTexture(GLuint tex)
    {
        for (auto it = m_fbos.begin(); it != m_fbos.end();)
        {
            if (GLuint(it->first >> 32) == tex || GLuint(it->first & 0xFFFFFFFFu) == tex)
            {
                if (m_boundFbo == it->second)
                    m_boundFbo = ~0u;
                m_gl.DeleteFramebuffers(1, &it->second);
                it = m_fbos.erase(it);
            }
            else
            {
                ++it;
            }
        }
        m_gl.DeleteTextures(1, &tex);
    }

    void GSNativeBackend::writeRect(const GlTarget &t, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                                    const std::vector<uint8_t> &rgba)
    {
        if (w == 0u || h == 0u || rgba.size() < size_t(w) * h * 4u)
            return;
        // the target keeps alpha / 128
        std::vector<uint8_t> pixels(rgba);
        for (size_t i = 3; i < pixels.size(); i += 4)
            pixels[i] = uint8_t(std::min<uint32_t>(uint32_t(pixels[i]) * 2u, 255u));
        if (!m_scratch)
            m_scratch = newTexture(1, 1, kRgba8, kRgba, kUnsignedByte, nullptr);
        m_gl.BindTexture(kTexture2D, m_scratch);
        m_gl.PixelStorei(kUnpackAlignment, 4);
        m_gl.TexImage2D(kTexture2D, 0, GLint(kRgba8), GLsizei(w), GLsizei(h), 0, kRgba, kUnsignedByte, pixels.data());
        m_scratchW = w;
        m_scratchH = h;
        m_gl.BindFramebuffer(kReadFramebuffer, m_readFbo);
        m_gl.FramebufferTexture2D(kReadFramebuffer, kColorAttachment0, kTexture2D, m_scratch, 0);
        m_gl.BindFramebuffer(kDrawFramebuffer, m_drawFbo);
        m_gl.FramebufferTexture2D(kDrawFramebuffer, kColorAttachment0, kTexture2D, t.tex, 0);
        m_gl.Disable(kScissorTest);
        m_gl.BlitFramebuffer(0, 0, GLint(w), GLint(h), GLint(float(x) * t.sx), GLint(float(y) * t.sy),
                             GLint(float(x + w) * t.sx), GLint(float(y + h) * t.sy), kColorBufferBit, kNearest);
        m_boundFbo = ~0u;
    }

    void GSNativeBackend::dropAllTargets()
    {
        for (auto &kv : m_glTargets)
            forgetTexture(kv.second.tex);
        m_glTargets.clear();
        for (auto &kv : m_glDepths)
            forgetTexture(kv.second.tex);
        m_glDepths.clear();
    }

    // A buffer's GPU copy, `lines` PS2 lines tall at least (as tall as its draws reach: a buffer at 2x of a 4K screen
    // is large); a taller need grows it, its picture kept.
    GSNativeBackend::GlTarget &GSNativeBackend::targetFor(uint32_t fbp, uint32_t fbw, uint32_t psm, uint32_t lines)
    {
        lines = std::min<uint32_t>(std::max<uint32_t>((lines + 31u) & ~31u, 64u), 1024u);
        auto it = m_glTargets.find(fbp);
        if (it != m_glTargets.end() && it->second.fbw == fbw && it->second.h >= lines)
            return it->second;
        GlTarget t{};
        t.fbw = fbw;
        t.w = std::max<uint32_t>(fbw, 1u) * 64u;
        t.h = lines;
        t.sx = m_curSx;
        t.sy = m_curSy;
        t.glW = std::max<uint32_t>(1u, uint32_t(float(t.w) * t.sx + 0.5f));
        t.glH = std::max<uint32_t>(1u, uint32_t(float(t.h) * t.sy + 0.5f));
        t.tex = newTexture(t.glW, t.glH, kRgba8, kRgba, kUnsignedByte, nullptr);
        if (it != m_glTargets.end() && it->second.fbw == fbw && it->second.sx == t.sx && it->second.sy == t.sy)
        {
            // grown: the rows it had, copied
            GlTarget old = it->second;
            m_gl.BindFramebuffer(kReadFramebuffer, m_readFbo);
            m_gl.FramebufferTexture2D(kReadFramebuffer, kColorAttachment0, kTexture2D, old.tex, 0);
            m_gl.BindFramebuffer(kDrawFramebuffer, m_drawFbo);
            m_gl.FramebufferTexture2D(kDrawFramebuffer, kColorAttachment0, kTexture2D, t.tex, 0);
            m_gl.Disable(kScissorTest);
            m_gl.BlitFramebuffer(0, 0, GLint(old.glW), GLint(old.glH), 0, 0, GLint(old.glW), GLint(old.glH),
                                 kColorBufferBit, kNearest);
            m_boundFbo = ~0u;
            t.drawn = old.drawn;
            forgetTexture(old.tex);
            return m_glTargets[fbp] = t;
        }
        if (it != m_glTargets.end())
        {
            forgetTexture(it->second.tex);
            m_glTargets.erase(it);
        }
        GlTarget &stored = m_glTargets[fbp] = t;
        // what memory holds there already (a picture uploaded before any draw)
        std::vector<uint8_t> rgba;
        readColourRect(m_vram, fbp * 32u, fbw, isColourPsm(psm) ? psm : uint32_t(GS_PSM_CT32), 0, 0, t.w, t.h, rgba);
        writeRect(stored, 0, 0, t.w, t.h, rgba);
        return stored;
    }

    GSNativeBackend::GlDepth &GSNativeBackend::depthFor(uint32_t zbp, uint32_t glW, uint32_t glH)
    {
        GlDepth &d = m_glDepths[zbp];
        if (d.tex && d.glW >= glW && d.glH >= glH)
            return d;
        if (d.tex)
            forgetTexture(d.tex);
        d.glW = std::max(d.glW, glW);
        d.glH = std::max(d.glH, glH);
        d.tex = newTexture(d.glW, d.glH, kDepthComponent32F, kDepthComponent, kFloat, nullptr);
        GLuint clearFbo = 0;
        m_gl.GenFramebuffers(1, &clearFbo);
        m_gl.BindFramebuffer(kFramebuffer, clearFbo);
        m_gl.FramebufferTexture2D(kFramebuffer, kDepthAttachment, kTexture2D, d.tex, 0);
        m_gl.Disable(kScissorTest);
        m_gl.DepthMask(1);
        m_gl.ClearDepth(0.0);
        m_gl.Clear(kDepthBufferBit);
        m_gl.BindFramebuffer(kFramebuffer, 0);
        m_gl.DeleteFramebuffers(1, &clearFbo);
        m_boundFbo = ~0u;
        return d;
    }

    GLenum glFactor(GSNative::Factor f, GSNative::Source c)
    {
        switch (GSNative::blendInput(f, c))
        {
        case GSNative::BlendInput::Zero: return kZero;
        case GSNative::BlendInput::One: return kOne;
        case GSNative::BlendInput::Src1Alpha: return kSrc1Alpha;
        case GSNative::BlendInput::DstAlpha: return kDstAlpha;
        case GSNative::BlendInput::ConstantAlpha: return kConstantAlpha;
        case GSNative::BlendInput::OneMinusSrc1Alpha: return kOneMinusSrc1Alpha;
        case GSNative::BlendInput::OneMinusDstAlpha: return kOneMinusDstAlpha;
        case GSNative::BlendInput::OneMinusConstantAlpha: return kOneMinusConstantAlpha;
        }
        return kOne;
    }

    void GSNativeBackend::drawOne(const DrawCmd &d)
    {
        const DrawKey &k = d.key;
        if (d.count == 0u)
            return;
        GlTarget &t = targetFor(k.fbp, k.fbw, k.fpsm, k.scissor[3] + 1u);
        t.drawn = true;
        ++t.drawGen;
        const bool depthUsed = !(k.ztst == 1u && k.zmask);
        const GLuint depthTex = depthUsed ? depthFor(k.zbp, t.glW, t.glH).tex : 0u;

        // a copy of the target as it is before the draw (a texture read from it, the destination alpha test)
        GLuint copy = 0;
        auto copyOfTarget = [&]() -> GLuint
        {
            if (copy)
                return copy;
            if (m_scratchW != t.glW || m_scratchH != t.glH)
            {
                if (m_scratch)
                    m_gl.DeleteTextures(1, &m_scratch);
                m_scratchW = t.glW;
                m_scratchH = t.glH;
                m_scratch = newTexture(m_scratchW, m_scratchH, kRgba8, kRgba, kUnsignedByte, nullptr);
            }
            m_gl.BindFramebuffer(kReadFramebuffer, m_readFbo);
            m_gl.FramebufferTexture2D(kReadFramebuffer, kColorAttachment0, kTexture2D, t.tex, 0);
            m_gl.BindFramebuffer(kDrawFramebuffer, m_drawFbo);
            m_gl.FramebufferTexture2D(kDrawFramebuffer, kColorAttachment0, kTexture2D, m_scratch, 0);
            m_gl.Disable(kScissorTest);
            m_gl.BlitFramebuffer(0, 0, GLint(t.glW), GLint(t.glH), 0, 0, GLint(t.glW), GLint(t.glH), kColorBufferBit,
                                 kNearest);
            m_boundFbo = ~0u;
            copy = m_scratch;
            return copy;
        };
        GLuint texture = 0;
        float texScaleX = 1.0f, texScaleY = 1.0f, texAlpha = 255.0f;
        bool hd = false;
        if (k.texKind == 1u)
        {
            auto it = m_glTextures.find(k.texId);
            texture = it != m_glTextures.end() ? it->second : 0u;
            // the HD pack's picture of it, once loaded (the game's own meanwhile, and with the Textures setting at
            // classic); its alpha is the PS2's own value, 128 opaque, as PCSX2 dumps and loads it (a sample of the
            // pack: 224 of 300 pictures top out at exactly 128), so it is read as the game's texture is
            if (texture && !m_glHd.empty() && ps2xTextureReplacementsOn())
            {
                auto h = m_glHd.find(k.texId);
                if (h != m_glHd.end() && h->second)
                    if (const GLuint replacement = hdTexture(*h->second))
                    {
                        texture = replacement;
                        hd = true;
                    }
            }
        }
        else if (k.texKind == 2u)
        {
            auto it = m_glTargets.find(k.texId);
            if (it != m_glTargets.end())
            {
                const GlTarget &src = it->second;
                texture = src.tex;
                texScaleX = float(k.texW) / float(src.w);
                texScaleY = float(k.texH) / float(src.h);
                texAlpha = 128.0f;
                if (src.tex == t.tex)
                    texture = copyOfTarget();
            }
        }

        if (k.date)
        {
            m_gl.ActiveTexture(kTexture1);
            m_gl.BindTexture(kTexture2D, copyOfTarget());
            m_gl.BindSampler(1, m_samplers[3]);
            m_gl.ActiveTexture(kTexture0);
        }
        m_gl.Uniform1i(m_uDate, k.date ? GLint(k.datm) : -1);

        const GLuint fbo = fboFor(t.tex, depthTex);
        if (m_boundFbo != fbo)
        {
            m_gl.BindFramebuffer(kFramebuffer, fbo);
            m_boundFbo = fbo;
        }
        m_gl.Viewport(0, 0, GLsizei(t.glW), GLsizei(t.glH));
        m_gl.Enable(kScissorTest);
        const GLint sx0 = GLint(float(k.scissor[0]) * t.sx), sy0 = GLint(float(k.scissor[1]) * t.sy);
        const GLint sx1 = GLint(float(k.scissor[2] + 1u) * t.sx), sy1 = GLint(float(k.scissor[3] + 1u) * t.sy);
        m_gl.Scissor(sx0, sy0, std::max(0, sx1 - sx0), std::max(0, sy1 - sy0));

        if (depthUsed)
        {
            m_gl.Enable(kDepthTest);
            m_gl.DepthFunc(k.ztst == 1u ? kAlways : k.ztst == 2u ? kGequal : kGreater);
        }
        else
        {
            m_gl.Disable(kDepthTest);
        }

        if (k.abe)
        {
            const GSNative::Blend b = GSNative::blendOf(uint64_t(k.alphaLo) | uint64_t(k.alphaHi) << 32);
            m_gl.Enable(kBlend);
            const GLenum eq = b.equation == GSNative::Equation::Add        ? kFuncAdd
                              : b.equation == GSNative::Equation::Subtract ? kFuncSubtract
                                                                           : kFuncReverseSubtract;
            m_gl.BlendEquationSeparate(eq, kFuncAdd);
            m_gl.BlendFuncSeparate(glFactor(b.src, b.c), glFactor(b.dst, b.c), kOne, kZero);
            m_gl.BlendColor(0.0f, 0.0f, 0.0f, float(b.fix) / 128.0f);
        }
        else
        {
            m_gl.Disable(kBlend);
        }

        m_gl.Uniform2f(m_uInvSize, 2.0f / float(t.w), 2.0f / float(t.h));
        m_gl.Uniform1i(m_uTme, texture ? 1 : 0);
        m_gl.Uniform1i(m_uTfx, GLint(k.tfx));
        m_gl.Uniform1i(m_uTcc, GLint(k.tcc));
        m_gl.Uniform2f(m_uTexScale, texScaleX, texScaleY);
        m_gl.Uniform2f(m_uWrap, float(k.regionU), float(k.regionV));
        m_gl.Uniform4f(m_uRegion, float(k.region[0]), float(k.region[1]), float(k.region[2]), float(k.region[3]));
        m_gl.Uniform2f(m_uTexSize, float(std::max<uint32_t>(k.texW, 1u)), float(std::max<uint32_t>(k.texH, 1u)));
        m_gl.Uniform1f(m_uTexAlpha, texAlpha);
        m_gl.Uniform1i(m_uFge, GLint(k.fge));
        m_gl.Uniform3f(m_uFogColor, float(k.fogColor & 0xFFu), float((k.fogColor >> 8) & 0xFFu),
                       float((k.fogColor >> 16) & 0xFFu));
        m_gl.Uniform1f(m_uAref, float(k.aref));
        m_gl.Uniform1i(m_uFba, GLint(k.fba));
        if (texture)
        {
            m_gl.BindTexture(kTexture2D, texture);
            // a target read as a texture is clamped (it is larger than the texture's size)
            const int sampler = (k.linear ? 4 : 0) | ((k.wrapU || k.texKind == 2u) ? 1 : 0) |
                                ((k.wrapV || k.texKind == 2u) ? 2 : 0);
            m_gl.BindSampler(0, hd ? m_hdSamplers[sampler] : m_samplers[sampler]);
        }

        const GLboolean r = (k.fbmsk & 0xFFu) != 0xFFu, g = ((k.fbmsk >> 8) & 0xFFu) != 0xFFu,
                        bl = ((k.fbmsk >> 16) & 0xFFu) != 0xFFu;
        const GLboolean a = k.fpsm != GS_PSM_CT24 && ((k.fbmsk >> 24) & 0xFFu) != 0xFFu &&
                            ((k.fbmsk >> 24) & 0x7Fu) != 0x7Fu; // 7F000000 keeps alpha (bit 7 alone is written)
        const GLboolean zWrite = depthUsed && !k.zmask;

        auto pass = [&](int atst, int afailPass, GLboolean cr, GLboolean cg, GLboolean cb, GLboolean ca, GLboolean zw)
        {
            m_gl.Uniform1i(m_uAtst, atst);
            m_gl.Uniform1i(m_uAfailPass, afailPass);
            m_gl.ColorMask(cr, cg, cb, ca);
            m_gl.DepthMask(zw);
            m_gl.DrawArrays(kTriangles, GLint(d.first), GLsizei(d.count));
        };
        if (!k.ate)
        {
            pass(-1, 0, r, g, bl, a, zWrite);
        }
        else
        {
            if (k.atst != 0u)
                pass(int(k.atst), 0, r, g, bl, a, zWrite);
            if (k.afail != 0u)
            {
                const int failing = k.atst == 0u ? -1 : int(k.atst);
                if (k.afail == 1u)
                    pass(failing, 1, r, g, bl, a, 0);
                else if (k.afail == 2u)
                    pass(failing, 1, 0, 0, 0, 0, zWrite);
                else
                    pass(failing, 1, r, g, bl, 0, 0);
            }
        }
    }

    void GSNativeBackend::replay(const Record &rec)
    {
        if (!rec.verts.empty())
        {
            m_gl.BindBuffer(kArrayBuffer, m_vbo);
            m_gl.BufferData(kArrayBuffer, GLsizeiptr(rec.verts.size() * sizeof(Vtx)), rec.verts.data(), kStreamDraw);
        }
        m_gl.UseProgram(m_program);
        m_gl.Uniform1i(m_uTex, 0);
        m_gl.Uniform1i(m_uDst, 1);
        m_gl.BindVertexArray(m_vao);
        m_gl.ActiveTexture(kTexture0);
        m_gl.Disable(kCullFace);
        m_gl.PixelStorei(kUnpackAlignment, 4);
        for (const Cmd &c : rec.cmds)
        {
            switch (c.kind)
            {
            case CmdKind::Draw:
                drawOne(rec.draws[c.index]);
                break;
            case CmdKind::Texture:
            {
                const TexCmd &t = rec.textures[c.index];
                m_glTextures[t.id] = newTexture(t.w, t.h, kRgba8, kRgba, kUnsignedByte, t.rgba.data());
                if (t.hd)
                    m_glHd[t.id] = t.hd;
                else
                    m_glHd.erase(t.id);
                break;
            }
            case CmdKind::FreeTexture:
            {
                auto it = m_glTextures.find(rec.values[c.index]);
                if (it != m_glTextures.end())
                {
                    m_gl.DeleteTextures(1, &it->second);
                    m_glTextures.erase(it);
                }
                m_glHd.erase(rec.values[c.index]);
                break;
            }
            case CmdKind::WriteRect:
            {
                const RectCmd &r = rec.rects[c.index];
                GlTarget &t = targetFor(r.fbp, r.fbw, r.psm, r.y + r.h);
                t.drawn = true;
                writeRect(t, r.x, r.y, r.w, r.h, r.rgba);
                break;
            }
            case CmdKind::DropTarget:
            {
                auto it = m_glTargets.find(rec.values[c.index]);
                if (it != m_glTargets.end())
                {
                    forgetTexture(it->second.tex);
                    m_glTargets.erase(it);
                }
                break;
            }
            case CmdKind::Display: // patch 0119: Present reads the flips before the replay
                break;
            case CmdKind::Reset:
                dropAllTargets();
                for (auto &kv : m_glTextures)
                    m_gl.DeleteTextures(1, &kv.second);
                m_glTextures.clear();
                m_glHd.clear();
                break;
            }
        }
    }

    void GSNativeBackend::DisplayChanged(const GSPresentationRequest &request)
    {
        std::lock_guard<std::mutex> lock(m_recMutex);
        m_rec.cmds.push_back({CmdKind::Display, uint32_t(m_rec.displays.size())});
        m_rec.displays.push_back(request);
    }

    PresentationFrame GSNativeBackend::Present(const GSPresentationRequest &registers)
    {
        PresentationFrame frame{};
        if (!m_glTried)
            m_glReady = initGl();
        {
            std::lock_guard<std::mutex> lock(m_recMutex);
            std::swap(m_replay, m_rec);
            m_rec.clear();
            m_haveLastKey = false;
            ++m_presents;
            m_traceNow = m_traceAt != 0u && (m_presents == m_traceAt || m_presents == m_traceAt + 1u);
        }
        // MKSM: patch 0119. The buffer shown is the one the last flip in the record names: the drawing queued before
        // the flip comes before it in the record, so that buffer is finished, while the registers may already name one
        // whose last passes (the cutscenes' glow and letterbox bars) are still queued on the GS thread. Its field is
        // the one it was flipped in. The registers' own until a flip comes this way.
        for (const Cmd &c : m_replay.cmds)
        {
            if (c.kind == CmdKind::Display)
            {
                m_flip = m_replay.displays[c.index];
                m_haveFlip = true;
            }
        }
        GSPresentationRequest request = registers;
        if (m_haveFlip)
        {
            request.dispfb1 = m_flip.dispfb1;
            request.dispfb2 = m_flip.dispfb2;
            request.field = m_flip.field;
        }
        if (!m_glReady)
            return frame;

        const bool crt1 = (request.pmode & 1u) != 0u, crt2 = (request.pmode & 2u) != 0u;
        const GSNative::DisplayRect shown = GSNative::displayRect(crt1 || !crt2 ? request.dispfb1 : request.dispfb2,
                                                                  crt1 || !crt2 ? request.display1 : request.display2,
                                                                  request.smode2);
        if (m_traceDisplay)
        {
            const uint64_t fb = crt1 || !crt2 ? request.dispfb1 : request.dispfb2;
            const uint64_t dp = crt1 || !crt2 ? request.display1 : request.display2;
            if (fb != m_lastDispfb || dp != m_lastDisplay || request.smode2 != m_lastSmode2)
            {
                std::cerr << "[gs-native] display " << m_presents << " field " << (request.field & 1u) << std::hex
                          << " dispfb " << fb << " display " << dp << " smode2 " << request.smode2 << " pmode "
                          << request.pmode << std::dec << " -> fbp " << shown.fbp << " fbw " << shown.fbw << " y "
                          << shown.y << " " << shown.width << "x" << shown.height << std::endl;
                m_lastDispfb = fb;
                m_lastDisplay = dp;
                m_lastSmode2 = request.smode2;
            }
        }
        // the scale: the shown size (1x) or twice it (2x), per axis; a field buffer's lines count twice
        const float fieldLines = shown.fieldBuffer ? 2.0f : 1.0f;
        float sx = 2.0f, sy = 2.0f * fieldLines;
        const uint32_t pw = g_pictureWidth.load(std::memory_order_relaxed);
        const uint32_t ph = g_pictureHeight.load(std::memory_order_relaxed);
        if (m_fixedScale)
        {
            sx = float(m_fixedScale);
            sy = float(m_fixedScale) * fieldLines;
        }
        else if ((pw < 16u || ph < 16u) && m_curSx != 0.0f)
        {
            sx = m_curSx; // a minimized window: as it was
            sy = m_curSy;
        }
        else if (pw >= 16u && ph >= 16u)
        {
            // the game's own picture, super-sampled: one scale for both axes, from the shown height (a wide window
            // stretches the picture as before; the game's pixels keep their 4:3 proportions)
            const float times = m_double.load(std::memory_order_relaxed) ? 2.0f : 1.0f;
            sx = float(ph) * times / (float(shown.height) * fieldLines);
            sy = sx * fieldLines;
        }
        sx = std::min(std::max(sx, 1.0f), 8.0f); // between the PS2's resolution and 8 times it
        sy = sx * fieldLines;
        if (sx != m_curSx || sy != m_curSy)
        {
            // a new size (the window, the resolution setting): the GPU copies are made again, read from memory
            if (m_glReady && !m_glTargets.empty())
                std::cerr << "[gs] native backend: drawing at " << sx << " x " << sy << " the PS2's pixels" << std::endl;
            m_curSx = sx;
            m_curSy = sy;
            m_rescale = true;
        }

        // raylib's state, given back after
        GLint viewport[4] = {};
        m_gl.GetIntegerv(kViewport, viewport);
        GLint prevFbo = 0, prevProgram = 0, prevVao = 0, prevBuffer = 0, prevTexture = 0, prevActive = 0;
        m_gl.GetIntegerv(kFramebufferBinding, &prevFbo);
        m_gl.GetIntegerv(kCurrentProgram, &prevProgram);
        m_gl.GetIntegerv(kVertexArrayBinding, &prevVao);
        m_gl.GetIntegerv(kArrayBufferBinding, &prevBuffer);
        m_gl.GetIntegerv(kActiveTexture, &prevActive);
        m_gl.ActiveTexture(kTexture0);
        m_gl.GetIntegerv(kTextureBinding2D, &prevTexture);
        const GLboolean blend = m_gl.IsEnabled(kBlend), depth = m_gl.IsEnabled(kDepthTest),
                        cull = m_gl.IsEnabled(kCullFace), scissor = m_gl.IsEnabled(kScissorTest);
        m_boundFbo = ~0u;
        if (m_rescale)
        {
            dropAllTargets();
            m_rescale = false;
        }

        replay(m_replay);
        m_replay.clear();

        // the shown rectangle of the display buffer, into the picture handed to the window
        if (shown.fbw != 0u || m_glTargets.count(shown.fbp))
        {
            const uint32_t fbw = shown.fbw ? shown.fbw : m_glTargets[shown.fbp].fbw;
            GlTarget &t = targetFor(shown.fbp, fbw, shown.psm, shown.y + shown.height);
            if (m_traceDisplayEvery)
                std::cerr << "[gs-native] present " << m_presents << " frame " << ps2_frame_counter::displayedFrames()
                          << " field " << (request.field & 1u) << " fbp " << shown.fbp << " draws " << t.drawGen
                          << std::endl;
            if (!t.drawn)
            {
                // a buffer only the transfers write (a movie): as memory holds it now
                std::vector<uint8_t> rgba;
                readColourRect(m_vram, shown.fbp * 32u, fbw, isColourPsm(shown.psm) ? shown.psm : uint32_t(GS_PSM_CT32),
                               shown.x, shown.y, shown.width, shown.height, rgba);
                writeRect(t, shown.x, shown.y, shown.width, shown.height, rgba);
            }
            const uint32_t outW = uint32_t(float(shown.width) * t.sx + 0.5f), outH = uint32_t(float(shown.height) * t.sy + 0.5f);
            if (outW && outH)
            {
                if (m_outputW != outW || m_outputH != outH)
                {
                    if (m_output)
                        forgetTexture(m_output);
                    m_output = newTexture(outW, outH, kRgba8, kRgba, kUnsignedByte, nullptr);
                    m_gl.BindTexture(kTexture2D, m_output);
                    m_gl.TexParameteri(kTexture2D, kMinFilter, GLint(kLinear));
                    m_gl.TexParameteri(kTexture2D, kMagFilter, GLint(kLinear));
                    m_outputW = outW;
                    m_outputH = outH;
                }
                // A progressive picture: in field mode the game draws each field's picture at full field height, the
                // one for one field half a line off the other's, which a TV puts back in place. Shown as they are, the
                // pictures bob up and down by half a line; each is moved by a quarter line the other way here, so they
                // line up and both are resampled alike. A picture's field is the one it was made for (the field after
                // the one it was begun in), so a frame finished late or shown twice stays where it was.
                float shift = 0.0f;
                if (shown.fieldBuffer && m_fieldShift != 0)
                {
                    // A double-buffering game picks the buffer it draws into by the same field that sets its half-line
                    // offsets, so a buffer's pictures are all for one field. The field a new picture is first shown on
                    // is that one while the game keeps up; a late picture is shown on the other: the majority decides.
                    if (t.shownGen != t.drawGen)
                    {
                        t.shownGen = t.drawGen;
                        t.field.vote(request.field);
                    }
                    shift = (t.field.parity ? -0.25f : 0.25f) * t.sy * float(m_fieldShift);
                }
                m_gl.Disable(kScissorTest);
                m_gl.Disable(kBlend);
                m_gl.Disable(kDepthTest);
                m_gl.Disable(kCullFace);
                m_gl.ColorMask(1, 1, 1, 1);
                m_gl.BindFramebuffer(kFramebuffer, m_drawFbo);
                m_gl.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, m_output, 0);
                m_gl.Viewport(0, 0, GLsizei(outW), GLsizei(outH));
                m_gl.UseProgram(m_outProgram);
                m_gl.BindVertexArray(m_outVao);
                m_gl.ActiveTexture(kTexture0);
                m_gl.BindTexture(kTexture2D, t.tex);
                m_gl.BindSampler(0, m_samplers[shift != 0.0f ? 7 : 3]); // linear when moved, else pixel for pixel
                m_gl.Uniform1i(m_uOutSrc, 0);
                m_gl.Uniform4f(m_uOutOrigin, std::floor(float(shown.x) * t.sx), std::floor(float(shown.y) * t.sy) - shift,
                               1.0f / float(t.glW), 1.0f / float(t.glH));
                m_gl.DrawArrays(kTriangles, 0, 3);
                frame.gpuTexture = m_output;
                frame.gpuWidth = outW;
                frame.gpuHeight = outH;
                frame.width = outW;
                frame.height = outH;
                frame.displayFbp = shown.fbp;
                frame.sourceFbp = shown.fbp;
                frame.deinterlaced = true;
            }
        }

        // raylib's state back
        m_gl.BindFramebuffer(kFramebuffer, GLuint(prevFbo));
        m_gl.Viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        m_gl.UseProgram(GLuint(prevProgram));
        m_gl.BindVertexArray(GLuint(prevVao));
        m_gl.BindBuffer(kArrayBuffer, GLuint(prevBuffer));
        m_gl.BindSampler(0, 0);
        m_gl.BindSampler(1, 0);
        m_gl.BindTexture(kTexture2D, GLuint(prevTexture));
        m_gl.ActiveTexture(GLenum(prevActive));
        m_gl.ColorMask(1, 1, 1, 1);
        m_gl.DepthMask(1);
        m_gl.DepthFunc(kLequal);
        m_gl.BlendEquationSeparate(kFuncAdd, kFuncAdd);
        m_gl.BlendFuncSeparate(kSrcAlpha, kOneMinusSrcAlpha, kSrcAlpha, kOneMinusSrcAlpha);
        m_gl.BlendColor(0.0f, 0.0f, 0.0f, 0.0f);
        blend ? m_gl.Enable(kBlend) : m_gl.Disable(kBlend);
        depth ? m_gl.Enable(kDepthTest) : m_gl.Disable(kDepthTest);
        cull ? m_gl.Enable(kCullFace) : m_gl.Disable(kCullFace);
        scissor ? m_gl.Enable(kScissorTest) : m_gl.Disable(kScissorTest);
        m_boundFbo = ~0u;
        return frame;
    }
}

bool ps2xDecodePngRgba8(const std::string &path, std::vector<uint8_t> &pixels, uint32_t &width, uint32_t &height);

namespace
{
    void GSNativeBackend::openHdPack()
    {
        m_hd.open = false;
        const char *folder = std::getenv("PS2X_HD_TEXTURES");
        if (!folder || !*folder)
            return;
        m_hd.root = std::filesystem::path(folder);
        if (!GSTexturePack::scanFolder(m_hd.root, m_hd.index) || m_hd.index.entries.empty())
        {
            std::cerr << "[gs] native backend: no HD pictures in " << folder << std::endl;
            return;
        }
        const char *cacheFile = std::getenv("PS2X_HD_CACHE");
        if (!(cacheFile && std::strcmp(cacheFile, "0") == 0))
        {
            const std::filesystem::path file = cacheFile && *cacheFile ? std::filesystem::path(cacheFile)
                                                                        : GSTextureCache::pathFor(m_hd.root);
            std::string why;
            m_hd.cached = m_hd.cache.open(file, GSTextureCache::fingerprint(m_hd.index), why);
            if (!m_hd.cached)
                std::cerr << "[gs] native backend: HD cache not used (" << why << "); the pictures are decoded" << std::endl;
        }
        m_hd.trace = std::getenv("PS2X_HD_TRACE") != nullptr;
        m_hd.open = true;
        ps2xNoteTextureReplacementsAvailable(true);
        m_hd.loader = std::thread([this] { hdLoaderLoop(); });
        std::cerr << "[gs] native backend: HD pack of " << m_hd.index.entries.size() << " pictures"
                  << (m_hd.cached ? ", from its cache" : "") << std::endl;
    }

    // the loader: a picture's data, from the cache (one thread reads it) or decoded from its PNG
    void GSNativeBackend::hdLoaderLoop()
    {
        for (;;)
        {
            std::shared_ptr<HdImage> image;
            {
                std::unique_lock<std::mutex> lock(m_hd.mutex);
                m_hd.wake.wait(lock, [this] { return m_hd.stop || !m_hd.jobs.empty(); });
                if (m_hd.stop)
                    return;
                image = std::move(m_hd.jobs.front());
                m_hd.jobs.pop_front();
            }
            bool ok = false;
            if (image->cached && m_hd.cache.read(*image->cached, image->data))
            {
                image->w = image->cached->width;
                image->h = image->cached->height;
                image->levels = std::max<uint32_t>(image->cached->levels, 1u);
                image->bc7 = image->cached->format == GSTextureCache::BC7;
                ok = true;
            }
            else if (!image->path.empty())
            {
                ok = ps2xDecodePngRgba8(image->path, image->data, image->w, image->h) && image->w && image->h;
                image->levels = 1;
                image->bc7 = false;
            }
            image->state.store(ok ? 1 : 2, std::memory_order_release);
        }
    }

    // the pack's picture of a texture (its name as PCSX2 makes it, from GS memory as the texture was decoded), asked
    // for once per name; null when the pack has none
    std::shared_ptr<HdImage> GSNativeBackend::hdFor(uint64_t tex0, uint64_t texa)
    {
        using namespace GSTextureHash;
        const Tex0 t = Tex0::decode(tex0);
        if (!handled(t.psm) || t.tw > 10 || t.th > 10)
            return nullptr;
        const Texa a = Texa::decode(texa);
        GSTexturePack::Key key{};
        if (isPalette(t.psm))
        {
            std::vector<uint32_t> entries;
            if (!paletteFull(m_vram, t, t, a, Texclut(), entries))
                return nullptr;
            key.clutHash = paletteHash(entries);
        }
        key.texHash = textureHash(m_vram, t, a);
        key.bits = bits(t, a);
        const auto known = m_hd.images.find(key);
        if (known != m_hd.images.end())
            return known->second;
        std::shared_ptr<HdImage> image;
        const GSTexturePack::Entry *entry = m_hd.index.find(key);
        if (entry && !entry->dds)
        {
            image = std::make_shared<HdImage>();
            image->path = (m_hd.root / entry->path).string();
            if (m_hd.cached)
                image->cached = m_hd.cache.find(key);
            {
                std::lock_guard<std::mutex> lock(m_hd.mutex);
                m_hd.jobs.push_back(image);
            }
            m_hd.wake.notify_one();
            if (m_hd.trace)
                std::cerr << "[gs-native] hd: " << entry->path << std::endl;
        }
        m_hd.images.emplace(key, image);
        return image;
    }

    // the picture as a GL texture, made on its first use once loaded; 0 while loading or when it cannot be
    GLuint GSNativeBackend::hdTexture(HdImage &image)
    {
        if (image.gl)
            return image.gl;
        if (image.state.load(std::memory_order_acquire) != 1)
            return 0u;
        if (image.bc7 && !m_bptc)
        {
            if (!m_loggedNoBptc)
                std::cerr << "[gs] native backend: the GPU's OpenGL has no BC7 textures: the HD cache cannot be used" << std::endl;
            m_loggedNoBptc = true;
            image.state.store(2, std::memory_order_relaxed);
            return 0u;
        }
        GLuint tex = 0;
        m_gl.GenTextures(1, &tex);
        m_gl.BindTexture(kTexture2D, tex);
        size_t at = 0;
        const GSTextureCache::Format format = image.bc7 ? GSTextureCache::BC7 : GSTextureCache::RGBA8;
        for (uint32_t l = 0; l < image.levels; ++l)
        {
            const uint32_t w = GSTextureCache::levelWidth(image.w, l), h = GSTextureCache::levelHeight(image.h, l);
            const size_t bytes = size_t(GSTextureCache::levelBytes(format, w, h));
            if (at + bytes > image.data.size())
                break;
            if (image.bc7)
                m_gl.CompressedTexImage2D(kTexture2D, GLint(l), kCompressedRgbaBptc, GLsizei(w), GLsizei(h), 0,
                                          GLsizei(bytes), image.data.data() + at);
            else
                m_gl.TexImage2D(kTexture2D, GLint(l), GLint(kRgba8), GLsizei(w), GLsizei(h), 0, kRgba, kUnsignedByte,
                                image.data.data() + at);
            at += bytes;
        }
        if (image.levels <= 1u)
            m_gl.GenerateMipmap(kTexture2D);
        else
            m_gl.TexParameteri(kTexture2D, kTextureMaxLevel, GLint(image.levels - 1u));
        std::vector<uint8_t>().swap(image.data);
        image.gl = tex;
        return tex;
    }
}

namespace
{
    std::atomic<uint32_t> g_resolutionWidth{0}, g_resolutionHeight{0};
    std::once_flag g_resolutionFromEnvironment;
}

void NativeGSSetResolution(uint32_t width, uint32_t height)
{
    std::call_once(g_resolutionFromEnvironment, [] {});
    g_resolutionWidth.store(width, std::memory_order_relaxed);
    g_resolutionHeight.store(height, std::memory_order_relaxed);
}

bool NativeGSResolution(uint32_t &width, uint32_t &height)
{
    std::call_once(g_resolutionFromEnvironment, []
    {
        unsigned w = 0, h = 0;
        if (const char *s = std::getenv("PS2X_NATIVE_RESOLUTION"))
            if (std::sscanf(s, "%ux%u", &w, &h) == 2 && w >= 320u && h >= 240u)
            {
                g_resolutionWidth.store(w, std::memory_order_relaxed);
                g_resolutionHeight.store(h, std::memory_order_relaxed);
            }
    });
    width = g_resolutionWidth.load(std::memory_order_relaxed);
    height = g_resolutionHeight.load(std::memory_order_relaxed);
    return width >= 320u && height >= 240u;
}

void NativeGSSetPictureSize(uint32_t width, uint32_t height)
{
    g_pictureWidth.store(width, std::memory_order_relaxed);
    g_pictureHeight.store(height, std::memory_order_relaxed);
}

std::unique_ptr<GSRasterBackend> CreateNativeGSBackend()
{
    return std::make_unique<GSNativeBackend>();
}
