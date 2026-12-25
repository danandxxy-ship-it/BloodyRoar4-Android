// Android host pieces: where the game picture goes on the phone's screen and the on-screen controls.
//
// Everything is laid out from the safe area (screen minus notch / rounded corners / system bars, given by the
// activity through nativeSetInsets) and sized from its short side, so the controls sit in the same place and
// have the same physical feel on any phone. The picture keeps the game's aspect ratio (16:9 with the
// widescreen patch, 4:3 without) and is centred in the safe area.
//
// Options (set by the launcher with Os.setenv before the library starts):
//   PS2X_BR4_WIDESCREEN=0       4:3 picture (default 16:9)
//   PS2X_TOUCH=0                no on-screen controls (also hidden while a gamepad is connected)
//   PS2X_TOUCH_SCALE=<50..150>  size of the controls in percent (default 100)
//   PS2X_TOUCH_ALPHA=<10..100>  opacity in percent (default 55)
#if defined(__ANDROID__)

#include "raylib.h"

#include <jni.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>

std::atomic<int> g_ps2xReal{0}; // pictures shown that differ from the one before (ps2_runtime.cpp counts)
static std::atomic<int> g_backPresses{0};

namespace
{
    constexpr uint16_t kSelect = 1u << 0;
    constexpr uint16_t kStart = 1u << 3;
    constexpr uint16_t kUp = 1u << 4;
    constexpr uint16_t kRight = 1u << 5;
    constexpr uint16_t kDown = 1u << 6;
    constexpr uint16_t kLeft = 1u << 7;
    constexpr uint16_t kL2 = 1u << 8;
    constexpr uint16_t kR2 = 1u << 9;
    constexpr uint16_t kL1 = 1u << 10;
    constexpr uint16_t kR1 = 1u << 11;
    constexpr uint16_t kTriangle = 1u << 12;
    constexpr uint16_t kCircle = 1u << 13;
    constexpr uint16_t kCross = 1u << 14;
    constexpr uint16_t kSquare = 1u << 15;

    std::atomic<int> g_insetLeft{0}, g_insetTop{0}, g_insetRight{0}, g_insetBottom{0};
    std::atomic<uint16_t> g_touchButtons{0}; // from this file's plain controls and the Back key
    std::atomic<uint16_t> g_viewButtons{0};  // from the activity's controls (PadView.kt)

    int envPercent(const char *name, int fallback, int lo, int hi)
    {
        const char *v = std::getenv(name);
        return (v && *v) ? std::clamp(std::atoi(v), lo, hi) : fallback;
    }

    bool envOff(const char *name)
    {
        const char *v = std::getenv(name);
        return v && *v == '0';
    }

    struct SafeArea
    {
        float x, y, w, h;
    };

    SafeArea safeArea()
    {
        const float sw = static_cast<float>(GetScreenWidth());
        const float sh = static_cast<float>(GetScreenHeight());
        const float l = static_cast<float>(g_insetLeft.load()), t = static_cast<float>(g_insetTop.load());
        const float r = static_cast<float>(g_insetRight.load()), b = static_cast<float>(g_insetBottom.load());
        SafeArea a{l, t, std::max(1.0f, sw - l - r), std::max(1.0f, sh - t - b)};
        return a;
    }

    enum class Shape
    {
        Square,
        Triangle,
        Circle,
        Cross,
        Text
    };

    struct Button
    {
        float cx, cy, r; // centre and radius in units of the safe area's short side
        int anchorX;     // 0 left edge, 1 centre, 2 right edge of the safe area
        int anchorY;     // 0 top, 2 bottom
        uint16_t mask;
        Shape shape;
        const char *label;
    };

    // Positions are offsets from the anchor, in units of the safe area's short side (its height in landscape).
    constexpr Button kButtons[] = {
        {0.25f, 0.41f, 0.085f, 2, 2, kTriangle, Shape::Triangle, nullptr},
        {0.25f, 0.13f, 0.085f, 2, 2, kCross, Shape::Cross, nullptr},
        {0.39f, 0.27f, 0.085f, 2, 2, kSquare, Shape::Square, nullptr},
        {0.11f, 0.27f, 0.085f, 2, 2, kCircle, Shape::Circle, nullptr},
        {0.10f, 0.08f, 0.065f, 0, 0, kL1, Shape::Text, "L1"},
        {0.25f, 0.08f, 0.065f, 0, 0, kL2, Shape::Text, "L2"},
        {0.10f, 0.08f, 0.065f, 2, 0, kR1, Shape::Text, "R1"},
        {0.25f, 0.08f, 0.065f, 2, 0, kR2, Shape::Text, "R2"},
        {-0.09f, 0.07f, 0.05f, 1, 0, kSelect, Shape::Text, "SEL"},
        {0.09f, 0.07f, 0.05f, 1, 0, kStart, Shape::Text, "START"},
    };
    constexpr float kDpadX = 0.25f, kDpadY = 0.28f, kDpadR = 0.19f; // from the bottom-left corner

    Vector2 place(const SafeArea &a, float u, float ox, float oy, int ax, int ay)
    {
        float x = a.x + ox * u;
        if (ax == 1)
            x = a.x + a.w * 0.5f + ox * u;
        else if (ax == 2)
            x = a.x + a.w - ox * u;
        const float y = ay == 0 ? a.y + oy * u : a.y + a.h - oy * u;
        return Vector2{x, y};
    }

    uint16_t dpadFromVector(float dx, float dy, float deadzone)
    {
        if (std::hypot(dx, dy) < deadzone)
            return 0;
        // 8 directions, 45 degree sectors.
        const float angle = std::atan2(dy, dx); // screen y grows downwards
        const int sector = static_cast<int>(std::lround(angle / (3.14159265f / 4.0f))) & 7;
        static constexpr uint16_t kDirs[8] = {kRight, kRight | kDown, kDown, kDown | kLeft,
                                              kLeft, kLeft | kUp, kUp, kUp | kRight};
        return kDirs[sector];
    }
}

uint16_t ps2xAndroidTouchButtons()
{
    return g_touchButtons.load(std::memory_order_relaxed) | g_viewButtons.load(std::memory_order_relaxed);
}

// Where the game picture goes: the game's aspect ratio, as large as fits in the safe area, centred.
Rectangle ps2xAndroidGameRect()
{
    const SafeArea a = safeArea();
    static const float s_aspect = envOff("PS2X_BR4_WIDESCREEN") ? 4.0f / 3.0f : 16.0f / 9.0f;
    float w = a.w, h = a.w / s_aspect;
    if (h > a.h)
    {
        h = a.h;
        w = a.h * s_aspect;
    }
    return Rectangle{a.x + (a.w - w) * 0.5f, a.y + (a.h - h) * 0.5f, w, h};
}

// Called once per frame on the render thread, between BeginDrawing and EndDrawing: reads the touches and
// draws the controls.
void ps2xAndroidOverlayDraw()
{
    static const bool s_enabled = !envOff("PS2X_TOUCH");
    static const float s_scale = envPercent("PS2X_TOUCH_SCALE", 100, 50, 150) / 100.0f;
    static const float s_alpha = envPercent("PS2X_TOUCH_ALPHA", 55, 10, 100) / 100.0f;
    // The phone's Back key / gesture opens the app's own menu (GameActivity.kt asks with nativeCounter).
    // (The queue, not IsKeyPressed: the gesture presses and lets go between two frames.)
    for (int key = GetKeyPressed(); key != 0; key = GetKeyPressed())
        if (key == KEY_BACK) g_backPresses.fetch_add(1, std::memory_order_relaxed);
    const uint16_t backKey = 0;
    if (!s_enabled || IsGamepadAvailable(0))
    {
        g_touchButtons.store(backKey, std::memory_order_relaxed);
        return;
    }

    const SafeArea a = safeArea();
    const float u = std::min(a.w, a.h);
    const int touches = GetTouchPointCount();
    uint16_t held = backKey;

    // D-pad: a touch anywhere in the left third below the shoulder buttons steers relative to the pad's centre,
    // so a thumb that drifts off the drawn circle still works.
    const Vector2 dpad = place(a, u, kDpadX, kDpadY, 0, 2);
    const float dpadR = kDpadR * u * s_scale;
    for (int i = 0; i < touches; ++i)
    {
        const Vector2 p = GetTouchPosition(i);
        if (p.x < a.x + a.w * 0.38f && p.y > a.y + 0.20f * u)
            held |= dpadFromVector(p.x - dpad.x, p.y - dpad.y, dpadR * 0.22f);
    }

    for (const Button &b : kButtons)
    {
        const Vector2 c = place(a, u, b.cx * (b.anchorX == 1 ? 1.0f : s_scale), b.cy * s_scale, b.anchorX, b.anchorY);
        const float hit = b.r * u * s_scale * 1.3f;
        for (int i = 0; i < touches; ++i)
        {
            const Vector2 p = GetTouchPosition(i);
            if ((p.x - c.x) * (p.x - c.x) + (p.y - c.y) * (p.y - c.y) <= hit * hit)
                held |= b.mask;
        }
    }
    g_touchButtons.store(held, std::memory_order_relaxed);

    // Drawing.
    const auto tint = [&](bool on) { return Fade(on ? Color{255, 210, 120, 255} : WHITE, s_alpha * (on ? 1.0f : 0.8f)); };
    const auto fill = [&](bool on) { return Fade(BLACK, s_alpha * (on ? 0.55f : 0.35f)); };
    const float lineW = std::max(2.0f, u * 0.006f);

    DrawCircleV(dpad, dpadR, fill(false));
    DrawRing(dpad, dpadR - lineW, dpadR, 0.0f, 360.0f, 48, tint(false));
    const float arm = dpadR * 0.62f, aw = dpadR * 0.22f;
    const struct
    {
        float dx, dy;
        uint16_t mask;
    } arrows[] = {{0, -1, kUp}, {0, 1, kDown}, {-1, 0, kLeft}, {1, 0, kRight}};
    for (const auto &ar : arrows)
    {
        const Vector2 tip{dpad.x + ar.dx * arm, dpad.y + ar.dy * arm};
        const Vector2 b1{dpad.x + ar.dx * arm * 0.45f - ar.dy * aw, dpad.y + ar.dy * arm * 0.45f + ar.dx * aw};
        const Vector2 b2{dpad.x + ar.dx * arm * 0.45f + ar.dy * aw, dpad.y + ar.dy * arm * 0.45f - ar.dx * aw};
        // raylib wants counter-clockwise vertices
        const Color c = tint((held & ar.mask) != 0);
        DrawTriangle(tip, b1, b2, c);
        DrawTriangle(tip, b2, b1, c);
    }

    for (const Button &b : kButtons)
    {
        const Vector2 c = place(a, u, b.cx * (b.anchorX == 1 ? 1.0f : s_scale), b.cy * s_scale, b.anchorX, b.anchorY);
        const float r = b.r * u * s_scale;
        const bool on = (held & b.mask) != 0;
        const Color col = tint(on);
        DrawCircleV(c, r, fill(on));
        DrawRing(c, r - lineW, r, 0.0f, 360.0f, 40, col);
        const float s = r * 0.42f;
        switch (b.shape)
        {
        case Shape::Square:
            DrawRectangleLinesEx(Rectangle{c.x - s, c.y - s, 2 * s, 2 * s}, lineW, col);
            break;
        case Shape::Triangle:
            DrawLineEx({c.x, c.y - s * 1.1f}, {c.x - s * 1.1f, c.y + s * 0.75f}, lineW, col);
            DrawLineEx({c.x - s * 1.1f, c.y + s * 0.75f}, {c.x + s * 1.1f, c.y + s * 0.75f}, lineW, col);
            DrawLineEx({c.x + s * 1.1f, c.y + s * 0.75f}, {c.x, c.y - s * 1.1f}, lineW, col);
            break;
        case Shape::Circle:
            DrawRing(c, s - lineW * 0.5f, s + lineW * 0.5f, 0.0f, 360.0f, 32, col);
            break;
        case Shape::Cross:
            DrawLineEx({c.x - s, c.y - s}, {c.x + s, c.y + s}, lineW, col);
            DrawLineEx({c.x - s, c.y + s}, {c.x + s, c.y - s}, lineW, col);
            break;
        case Shape::Text:
        {
            const int size = static_cast<int>(r * (b.label[2] == 0 ? 0.8f : (b.label[3] == 0 ? 0.6f : 0.45f)));
            const int w = MeasureText(b.label, size);
            DrawText(b.label, static_cast<int>(c.x - w * 0.5f), static_cast<int>(c.y - size * 0.5f), size, col);
            break;
        }
        }
    }
}

// From the activity (WindowInsets: display cutout + system bars), in pixels.
extern "C" JNIEXPORT void JNICALL Java_com_br4_port_GameActivity_nativeSetInsets(JNIEnv *, jclass, jint l, jint t, jint r, jint b)
{
    g_insetLeft.store(std::max(0, static_cast<int>(l)));
    g_insetTop.store(std::max(0, static_cast<int>(t)));
    g_insetRight.store(std::max(0, static_cast<int>(r)));
    g_insetBottom.store(std::max(0, static_cast<int>(b)));
}

extern "C" JNIEXPORT jint JNICALL Java_com_br4_port_GameActivity_nativeCounter(JNIEnv *, jclass, jint which)
{
    return which == 0 ? g_ps2xReal.load(std::memory_order_relaxed) : g_backPresses.load(std::memory_order_relaxed);
}

extern "C" JNIEXPORT void JNICALL Java_com_br4_port_GameActivity_nativeSetButtons(JNIEnv *, jclass, jint mask)
{
    g_viewButtons.store(static_cast<uint16_t>(mask), std::memory_order_relaxed);
}

#endif // __ANDROID__
