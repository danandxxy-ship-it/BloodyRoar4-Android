// GS drawing on the phone's GPU (OpenGL ES 3.2). Used by GSFastBackend, on its GS thread only, with a context of its own.
// One shader does every GS state with the same integer maths as gs_fast_raster.inl: it reads the pixel under it
// (GL_EXT_shader_framebuffer_fetch) and the depth, kept as a second colour attachment, so thousands of state changes are one
// draw call. Textures live in one array texture; frame and depth buffers are textures that own "pages" of GS memory:
// a page is either valid in GS memory or newer in exactly one target.
#if defined(__ANDROID__)
#define GS_GPU 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>

namespace gsgpu
{
    using gsfast::PageSet;
    using gsfast::u16;
    using gsfast::u32;
    using gsfast::u64;
    using gsfast::u8;

    const char *const kHead = "#version 320 es\n#extension GL_EXT_shader_framebuffer_fetch : require\n"
                              "precision highp float; precision highp int; precision highp sampler2DArray; precision highp sampler2D;\n";

    const char *const kVertex = R"(
layout(location=0) in vec3 aPos;
layout(location=1) in vec3 aTex;
layout(location=2) in vec4 aColor;
layout(location=3) in uvec2 aState;
uniform vec4 uView;
out highp vec4 vColor; out highp vec4 vTex; out highp float vZ; flat out highp uint vState;
void main()
{
    gl_Position = vec4(aPos.xy * uView.xy - 1.0, 0.0, 1.0);
    vColor = aColor; vTex = vec4(aTex, float(aState.y)); vZ = aPos.z; vState = aState.x * 4u;
}
)";

    // S[4*i+0]: x | y<<16 in the atlas, layer, (sizeU-1) | (sizeV-1)<<16, flags
    // S[4*i+1]: minU | maxU<<16, minV | maxV<<16, fog colour, blend (a b c d, fix<<8)
    // S[4*i+2]: frame mask, largest depth, atst | aref<<3 | afail<<11, TEXA for targets: ta0 | aem<<8 | 24-bit<<9
    const char *const kFragment = R"(
layout(std140) uniform States { uvec4 S[4096]; };
uniform sampler2DArray uAtlas;
uniform sampler2D uTarget;
uniform ivec4 uTargetSize; // last x, last y, scale
in highp vec4 vColor; in highp vec4 vTex; in highp float vZ; flat in highp uint vState;
layout(location=0) inout highp vec4 oC;
layout(location=1) inout highp uvec4 oZ;

int wrap(int c, int last, uint mode, int mn, int mx)
{
    if (mode == 0u) return c & last;
    if (mode == 1u) return clamp(c, 0, last);
    if (mode == 2u) return clamp(c, mn, mx);
    return (c & mn) | mx;
}
ivec4 texel(int u, int v, uvec4 a, uint fl, uint texa)
{
    if ((fl & 128u) == 0u)
        return ivec4(texelFetch(uAtlas, ivec3(int(a.x & 65535u) + u, int(a.x >> 16) + v, int(a.y)), 0) * 255.0 + 0.5);
    ivec4 t = ivec4(texelFetch(uTarget, min(ivec2(u, v), uTargetSize.xy) * uTargetSize.z, 0) * 255.0 + 0.5);
    if ((texa & 512u) != 0u)
        t.a = ((texa & 256u) != 0u && (t.r | t.g | t.b) == 0) ? 0 : int(texa & 255u);
    return t;
}
void main()
{
#if T == 1
    oC = vColor / 255.0; return;
#endif
#if T == 2
    if (uint(vZ) < oZ.r) return; oC = vColor / 255.0; oZ.r = uint(vZ); return;
#endif
#if T == 5
    if (vZ < 1e9) discard;
#endif
    uvec4 a = S[vState], b = S[vState + 1u], m = S[vState + 2u];
    uint fl = a.w, ztst = (fl >> 16) & 3u, zOld = oZ.r;
    uint zi = min(uint(clamp(floor(vZ + 0.5), 0.0, 4294967040.0)), m.y);
    uint zd = zOld & m.y;
    if (ztst == 2u && zi < zd || ztst == 3u && zi <= zd) return;

    ivec4 c = ivec4(clamp(vColor + 0.005, 0.0, 255.0));
    if ((fl & 1u) != 0u)
    {
        // Vertices sit 1/128 of a pixel early (so that a pixel on the top or left edge counts): take that back here.
        vec3 st = vTex.xyz - (dFdx(vTex.xyz) + dFdy(vTex.xyz)) * (1.0 / 128.0);
        vec2 uv = ((fl & 2u) != 0u ? st.xy / st.z : st.xy) + 1.0 / 2048.0;
        ivec2 last = ivec2(a.z & 65535u, a.z >> 16);
        ivec2 mu = ivec2(b.x & 65535u, b.x >> 16), mv = ivec2(b.y & 65535u, b.y >> 16);
        uint wu = (fl >> 24) & 3u, wv = (fl >> 26) & 3u;
        ivec4 t;
#if T == 3
        fl &= ~4u;
#endif
#if T == 4
        t = ivec4(128); fl |= 4u; if (false)
#else
        if ((fl & 4u) != 0u)
#endif
        {
            ivec2 f = ivec2(floor(uv * 16.0 - 8.0)), p = f >> 4;
            f &= 15;
            int u0 = wrap(p.x, last.x, wu, mu.x, mu.y), u1 = wrap(p.x + 1, last.x, wu, mu.x, mu.y);
            int v0 = wrap(p.y, last.y, wv, mv.x, mv.y), v1 = wrap(p.y + 1, last.y, wv, mv.x, mv.y);
            int w11 = f.x * f.y, w10 = (f.x << 4) - w11, w01 = (f.y << 4) - w11, w00 = 256 - w11 - w10 - w01;
            t = (texel(u0, v0, a, fl, m.w) * w00 + texel(u1, v0, a, fl, m.w) * w10 + texel(u0, v1, a, fl, m.w) * w01 + texel(u1, v1, a, fl, m.w) * w11) >> 8;
        }
        else
        {
            ivec2 p = ivec2(floor(uv * 16.0)) >> 4;
            t = texel(wrap(p.x, last.x, wu, mu.x, mu.y), wrap(p.y, last.y, wv, mv.x, mv.y), a, fl, m.w);
        }
        uint tfx = (fl >> 4) & 3u;
        bool tcc = (fl & 8u) != 0u;
        if (tfx == 0u)
            c = ivec4(min((t.rgb * c.rgb) >> 7, 255), tcc ? min((t.a * c.a) >> 7, 255) : c.a);
        else if (tfx == 1u)
            c = ivec4(t.rgb, tcc ? t.a : c.a);
        else
            c = ivec4(min(((t.rgb * c.rgb) >> 7) + c.a, 255), tcc ? (tfx == 2u ? min(t.a + c.a, 255) : t.a) : c.a);
    }
    if ((fl & 64u) != 0u)
    {
        int f = int(clamp(vTex.w, 0.0, 255.0));
        c.rgb = ((c.rgb * f) >> 8) + ((ivec3(b.z & 255u, (b.z >> 8) & 255u, (b.z >> 16) & 255u) * (255 - f)) >> 8);
    }

    bool pass = true;
    uint atst = m.z & 7u, afail = (m.z >> 11) & 3u;
    if (atst != 1u)
    {
        int r = int((m.z >> 3) & 255u);
        pass = atst == 0u ? false : atst == 2u ? c.a < r : atst == 3u ? c.a <= r : atst == 4u ? c.a == r : atst == 5u ? c.a >= r : atst == 6u ? c.a > r : c.a != r;
        if (!pass && afail == 0u) return;
    }
    bool colour = (fl & (1u << 19)) != 0u && (pass || afail != 2u);
    bool depth = (fl & (1u << 15)) != 0u && (pass || afail == 2u);
    ivec4 d = ivec4(oC * 255.0 + 0.5);
    if ((fl & 1024u) != 0u && (d.a >= 128) != ((fl & 2048u) != 0u)) return;
    if (depth)
        oZ.r = (zOld & ~m.y) | zi;
    if (!colour) return;
    if ((fl & 4096u) != 0u && ((fl & 8192u) == 0u || c.a >= 128))
    {
        uint al = b.w;
        ivec3 A = (al & 3u) == 0u ? c.rgb : (al & 3u) == 1u ? d.rgb : ivec3(0);
        ivec3 B = ((al >> 2) & 3u) == 0u ? c.rgb : ((al >> 2) & 3u) == 1u ? d.rgb : ivec3(0);
        ivec3 D = ((al >> 6) & 3u) == 0u ? c.rgb : ((al >> 6) & 3u) == 1u ? d.rgb : ivec3(0);
        uint cc = (al >> 4) & 3u;
        int C = cc == 0u ? c.a : cc == 1u ? ((fl & 512u) != 0u ? 128 : d.a) : int((al >> 8) & 255u);
        ivec3 o = (((A - B) * C) >> 7) + D;
        c.rgb = (fl & 16384u) != 0u ? (o & 255) : clamp(o, 0, 255);
    }
    if ((fl & (1u << 18)) != 0u) c.a |= 128;
    uint k = m.x;
    if (!pass && afail == 3u && (fl & (1u << 20)) != 0u) k |= 0xFF000000u;
    if (k != 0u)
    {
        ivec4 K = ivec4(k & 255u, (k >> 8) & 255u, (k >> 16) & 255u, k >> 24);
        c = (c & ~K) | (d & K);
    }
    if ((fl & 256u) != 0u)
        c &= ivec4(248, 248, 248, 128);
    oC = vec4(c) / 255.0;
}
)";

    const char *const kPresentVertex = R"(
void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }
)";
    // Two display circuits, like gsBlendRow.
    const char *const kPresentFragment = R"(
uniform sampler2D uOne, uTwo;
uniform ivec4 uA, uB; // origin x, y, scale, 24-bit
uniform ivec4 uSize;  // size 1, size 2 (pixels of the target)
uniform ivec4 uMode;  // fixed alpha or -1, background, one circuit only, background instead of circuit 2
layout(location=0) out highp vec4 oC;
ivec4 get(sampler2D s, ivec2 p, ivec4 o)
{
    ivec2 q = min(p + o.xy * o.z, textureSize(s, 0) - 1);
    return ivec4(texelFetch(s, q, 0) * 255.0 + 0.5);
}
void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    if (uMode.z != 0) { oC = vec4(vec3(get(uOne, p, uA).rgb) / 255.0, 1.0); return; }
    ivec3 d = ivec3(uMode.y & 255, (uMode.y >> 8) & 255, (uMode.y >> 16) & 255);
    if (uMode.w == 0 && p.x < uSize.z && p.y < uSize.w) d = get(uTwo, p, uB).rgb;
    if (p.x < uSize.x && p.y < uSize.y)
    {
        ivec4 c = get(uOne, p, uA);
        int f = uMode.x >= 0 ? uMode.x : uA.w != 0 ? 255 : min(c.a * 2, 255);
        d = d + ((c.rgb - d) * f) / 255;
    }
    oC = vec4(vec3(d) / 255.0, 1.0);
}
)";

    // Finished pictures, handed to the thread that owns the window without copying them: textures shared as EGL images.
    struct Pictures
    {
        struct Slot
        {
            GLuint tex = 0, fbo = 0;
            EGLImageKHR image = EGL_NO_IMAGE_KHR;
            EGLSyncKHR sync = EGL_NO_SYNC_KHR;
            int w = 0, h = 0, realW = 0, realH = 0;
            bool changed = true; // the game drew or sent something since the picture before
            u32 made = 0; // grows every time the image is created again
        } slot[6];
        std::mutex m;
        int ready = -1, shown = -1, before = -1; // before: still needed for the picture in between (frame_interp.inl)
        bool active = false;
        u64 serial = 0;
        EGLDisplay display = EGL_NO_DISPLAY;
        PFNEGLCREATEIMAGEKHRPROC createImage = nullptr;
        PFNEGLDESTROYIMAGEKHRPROC destroyImage = nullptr;
        PFNEGLCREATESYNCKHRPROC createSync = nullptr;
        PFNEGLDESTROYSYNCKHRPROC destroySync = nullptr;
        PFNEGLWAITSYNCKHRPROC waitSync = nullptr;
    };
    Pictures &pictures()
    {
        static Pictures p;
        return p;
    }

    struct Vertex
    {
        float x, y, z, s, t, q;
        u8 c[4];
        u16 state, fog;
    };
    static_assert(sizeof(Vertex) == 32);

    struct Target
    {
        bool depth = false;
        u32 bp = 0, bw = 1, psm = 0; // bp in pages
        int w = 0, h = 0;            // GS pixels
        GLuint tex = 0;
        PageSet valid; // pages of GS memory this texture holds correctly
        u64 lastUse = 0;
    };
}
#endif
