// The picture halfway between two pictures of the game (the game makes 60 a second, phones show 120).
//
// For every place p of the new picture: the movement v for which the old picture at p-v/2 and the new one at p+v/2
// look the same, searched coarse to fine on small brightness pictures. The result is their mix at that movement; each
// pixel picks, among the movements found around it and "not moving" (life bars, texts), the one that fits it best.
// Where nothing fits (something just uncovered, a cut) the new picture is shown.
#pragma once
#include <GLES3/gl3.h>
#include <algorithm>
#include <cstdio>
#include <cstdint>

namespace ps2xinterp
{
    static const char *const kVs = R"(#version 300 es
out highp vec2 vUv;
void main()
{
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    vUv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
    static const char *const kLuma = R"(#version 300 es
precision highp float;
in vec2 vUv; out vec4 o;
uniform sampler2D uT; uniform vec2 uScale;
void main() { o = vec4(dot(texture(uT, vUv * uScale).rgb, vec3(0.35, 0.5, 0.15))); }
)";
    // uP: the coarser level's movements (xy, in brightness pixels; z = how badly it fits)
    static const char *const kFlow = R"(#version 300 es
precision highp float;
in vec2 vUv; out vec4 o;
uniform sampler2D uA, uB, uP;
uniform float uLod; uniform int uFirst; uniform vec2 uCell; uniform vec4 uK;
const vec2 px = 1.0 / vec2(320.0, 224.0);
float st;
float cost(vec2 v)
{
    float s = 0.0;
    int R = uLod < 1.5 ? int(uK.x) : 1;
    for (int y = -R; y <= R; ++y)
        for (int x = -R; x <= R; ++x)
        {
            vec2 q = vec2(x, y) * st * (uLod < 1.5 ? uK.y : 1.25);
            s += abs(textureLod(uA, vUv + (q - v * 0.5) * px, uLod).r - textureLod(uB, vUv + (q + v * 0.5) * px, uLod).r);
        }
    float n = float(2 * R + 1); return s / (n * n);
}
void main()
{
    st = exp2(uLod);
    vec2 best = vec2(0.0);
    float c0 = cost(best), bc = c0 - 0.004;
    if (uFirst == 1)
    {
        for (int y = -3; y <= 3; ++y)
            for (int x = -5; x <= 5; ++x)
            {
                vec2 v = vec2(x, y) * st;
                float c = cost(v) + 0.0004 * length(v);
                if (c < bc) { bc = c; best = v; }
            }
    }
    else
    {
        vec2 mean = vec2(0.0), P0 = textureLod(uP, vUv, 0.0).xy;
        for (int i = 0; i < 5; ++i)
        {
            vec2 d = i == 0 ? vec2(0.0) : i == 1 ? vec2(1.0, 0.0) : i == 2 ? vec2(-1.0, 0.0) : i == 3 ? vec2(0.0, 1.0) : vec2(0.0, -1.0);
            vec2 v = textureLod(uP, vUv + d * uCell, 0.0).xy;
            mean += v * 0.2;
            float c = cost(v) + uK.z * length(v - P0);
            if (c < bc) { bc = c; best = v; }
        }
        vec2 from = best;
        for (int y = -1; y <= 1; ++y)
            for (int x = -1; x <= 1; ++x)
            {
                if (x == 0 && y == 0) continue;
                vec2 v = from + vec2(x, y) * st;
                float c = cost(v) + uK.z * length(v - mean);
                if (c < bc) { bc = c; best = v; }
            }
    }
    o = vec4(best, max(bc, 0.0), c0);
}
)";
    static const char *const kMix = R"(#version 300 es
precision highp float;
in vec2 vUv; out vec4 o;
uniform sampler2D uA, uB, uF;
uniform vec4 uK; uniform vec2 uScaleA, uScaleB, uCell; uniform float uTopLod;
const vec2 px = 1.0 / vec2(320.0, 224.0);
vec3 A(vec2 p) { return textureLod(uA, clamp(p, 0.001, 0.999) * uScaleA, 0.0).rgb; }
vec3 B(vec2 p) { return textureLod(uB, clamp(p, 0.001, 0.999) * uScaleB, 0.0).rgb; }
float fit(vec2 v)
{
    vec2 h = v * 0.5 * px, e = px * 0.75;
    vec3 s = abs(A(vUv - h) - B(vUv + h)) * 2.0;
    s += abs(A(vUv - h + e) - B(vUv + h + e));
    s += abs(A(vUv - h - e) - B(vUv + h - e));
    s += abs(A(vUv - h + vec2(e.x, -e.y)) - B(vUv + h + vec2(e.x, -e.y)));
    s += abs(A(vUv - h + vec2(-e.x, e.y)) - B(vUv + h + vec2(-e.x, e.y)));
    return dot(s, vec3(1.0 / 18.0));
}
void main()
{
    vec3 cur = B(vUv);
    if (textureLod(uF, vec2(0.5), uTopLod).z > 0.11) { o = vec4(cur, 1.0); return; } // another scene
    vec2 best = vec2(0.0);
    float bc = fit(best) - 0.006;
    if (bc > 0.0)
        for (int i = 0; i < 5; ++i)
        {
            vec2 d = i == 0 ? vec2(0.0) : vec2(i < 3 ? -0.8 : 0.8, (i & 1) == 0 ? -0.8 : 0.8);
            vec2 v = textureLod(uF, vUv + d * uCell, 0.0).xy;
            float c = fit(v) + (i == 0 ? 0.0 : 0.002);
            if (c < bc) { bc = c; best = v; }
        }
    vec2 h = best * 0.5 * px;
    vec3 a = A(vUv - h), b = B(vUv + h);
    b = mix(b, uK.w > 0.5 ? cur : b, smoothstep(0.07, 0.2, bc));
    o = vec4(mix((a + b) * 0.5, b, smoothstep(0.07, 0.2, bc)), 1.0);
}
)";

    struct Interp
    {
        bool tried = false, ok = false;
        GLuint luma = 0, flow = 0, mixer = 0, vao = 0, lumaTex[2]{}, lumaFbo[2]{}, flowTex[4]{}, flowFbo[4]{}, out[2]{}, outFbo[2]{};
        int outW = 0, outH = 0, turn = 0, lumaOf = 0;
        uint64_t lumaKey[2]{};
        float k[4] = {1.0f, 1.25f, 0.003f, 1.0f};

        static GLuint program(const char *fs)
        {
            GLuint p = glCreateProgram();
            for (int i = 0; i < 2; ++i)
            {
                const GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
                const char *src = i ? fs : kVs;
                glShaderSource(s, 1, &src, nullptr);
                glCompileShader(s);
                GLint good = 0;
                glGetShaderiv(s, GL_COMPILE_STATUS, &good);
                if (!good)
                {
                    char log[1024]{};
                    glGetShaderInfoLog(s, sizeof log, nullptr, log);
                    std::fprintf(stderr, "[interp] shader: %s\n", log);
                }
                glAttachShader(p, s);
                glDeleteShader(s);
            }
            glLinkProgram(p);
            GLint good = 0;
            glGetProgramiv(p, GL_LINK_STATUS, &good);
            return good ? p : 0u;
        }
        static void target(GLuint &tex, GLuint &fbo, GLenum format, int w, int h, int levels, GLenum filter)
        {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexStorage2D(GL_TEXTURE_2D, levels, format, w, h);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, levels > 1 ? (filter == GL_LINEAR ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST) : filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        }
        static constexpr int kW[4] = {40, 80, 160, 160}, kH[4] = {28, 56, 112, 112};
        void start()
        {
            tried = true;
            const char *v = reinterpret_cast<const char *>(glGetString(GL_VERSION));
            if (!v || std::sscanf(v, "OpenGL ES %d", &turn) != 1 || turn < 3)
            {
                std::fprintf(stderr, "[interp] off: %s\n", v ? v : "no GL");
                return;
            }
            turn = 0;
            luma = program(kLuma);
            flow = program(kFlow);
            mixer = program(kMix);
            glGenVertexArrays(1, &vao);
            for (int i = 0; i < 2; ++i)
                target(lumaTex[i], lumaFbo[i], GL_R8, 320, 224, 4, GL_LINEAR);
            for (int i = 0; i < 4; ++i)
                target(flowTex[i], flowFbo[i], GL_RGBA16F, kW[i], kH[i], i == 3 ? 8 : 1, GL_NEAREST);
            ok = luma && flow && mixer && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
            std::fprintf(stderr, "[interp] %s (%s)\n", ok ? "ready" : "off", v);
        }
        static void bind(int unit, GLuint tex)
        {
            glActiveTexture(GL_TEXTURE0 + static_cast<GLenum>(unit));
            glBindTexture(GL_TEXTURE_2D, tex);
        }
        static void fill(GLuint fbo, int w, int h)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glViewport(0, 0, w, h);
            const GLenum all = GL_COLOR_ATTACHMENT0;
            glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &all);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
        // Brightness picture of the picture `key`; kept for when it becomes the old one
        int brightness(GLuint tex, uint64_t key, float sx, float sy, int keep)
        {
            for (int i = 0; i < 2; ++i)
                if (lumaKey[i] == key)
                    return i;
            const int i = keep == 0 ? 1 : 0;
            glUseProgram(luma);
            glUniform1i(glGetUniformLocation(luma, "uT"), 0);
            glUniform2f(glGetUniformLocation(luma, "uScale"), sx, sy);
            bind(0, tex);
            fill(lumaFbo[i], 320, 224);
            bind(0, lumaTex[i]);
            glGenerateMipmap(GL_TEXTURE_2D);
            lumaKey[i] = key;
            return i;
        }
        // keys: numbers that name the two pictures. w,h: the part of the textures (texW x texH) the picture fills.
        GLuint run(GLuint oldTex, uint64_t oldKey, GLuint newTex, uint64_t newKey, int w, int h, int texW, int texH)
        {
            if (!tried)
                start();
            if (!ok)
                return 0;
            if (outW != w || outH != h)
            {
                glDeleteTextures(2, out);
                glDeleteFramebuffers(2, outFbo);
                for (int i = 0; i < 2; ++i)
                    target(out[i], outFbo[i], GL_RGBA8, w, h, 1, GL_LINEAR);
                outW = w;
                outH = h;
            }
            // raylib sets these once, when the window opens
            GLint view[4];
            glGetIntegerv(GL_VIEWPORT, view);
            const GLboolean blend = glIsEnabled(GL_BLEND);
            glDisable(GL_BLEND);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_SCISSOR_TEST);
            glBindVertexArray(vao);
            const float sx = static_cast<float>(w) / static_cast<float>(texW), sy = static_cast<float>(h) / static_cast<float>(texH);
            const int a = brightness(oldTex, oldKey, sx, sy, -1), b = brightness(newTex, newKey, sx, sy, a);
            glUseProgram(flow);
            glUniform1i(glGetUniformLocation(flow, "uA"), 0);
            glUniform1i(glGetUniformLocation(flow, "uB"), 1);
            glUniform1i(glGetUniformLocation(flow, "uP"), 2);
            glUniform4fv(glGetUniformLocation(flow, "uK"), 1, k);
            bind(0, lumaTex[a]);
            bind(1, lumaTex[b]);
            for (int i = 0; i < 4; ++i)
            {
                glUniform1f(glGetUniformLocation(flow, "uLod"), static_cast<float>(3 - i));
                glUniform1i(glGetUniformLocation(flow, "uFirst"), i == 0);
                if (i)
                    glUniform2f(glGetUniformLocation(flow, "uCell"), 1.0f / static_cast<float>(kW[i - 1]), 1.0f / static_cast<float>(kH[i - 1]));
                bind(2, i ? flowTex[i - 1] : 0u);
                fill(flowFbo[i], kW[i], kH[i]);
            }
            bind(2, flowTex[3]);
            glGenerateMipmap(GL_TEXTURE_2D);
            turn ^= 1;
            glUseProgram(mixer);
            glUniform1i(glGetUniformLocation(mixer, "uA"), 0);
            glUniform1i(glGetUniformLocation(mixer, "uB"), 1);
            glUniform1i(glGetUniformLocation(mixer, "uF"), 2);
            glUniform2f(glGetUniformLocation(mixer, "uScaleA"), sx, sy);
            glUniform2f(glGetUniformLocation(mixer, "uScaleB"), sx, sy);
            glUniform2f(glGetUniformLocation(mixer, "uCell"), 1.0f / 160.0f, 1.0f / 112.0f);
            glUniform1f(glGetUniformLocation(mixer, "uTopLod"), 7.0f);
            glUniform4fv(glGetUniformLocation(mixer, "uK"), 1, k);
            bind(0, oldTex);
            bind(1, newTex);
            fill(outFbo[turn], w, h);
            for (int i = 2; i >= 0; --i)
                bind(i, 0);
            glBindVertexArray(0);
            glUseProgram(0);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(view[0], view[1], view[2], view[3]);
            if (blend)
                glEnable(GL_BLEND);
            return out[turn];
        }
    };
}
