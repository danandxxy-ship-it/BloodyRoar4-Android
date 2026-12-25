// Headless raylib for the WebAssembly build: the subset of raylib the runtime uses, with no
// window or input (the page reads those), and audio handed to the platform. The main loop still runs at the target FPS
// (EndDrawing paces it) and PS2X_WASM_SECONDS makes WindowShouldClose() end the run.

#include "raylib.h"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <thread>

namespace
{
    using Clock = std::chrono::steady_clock;
    int s_targetFps = 60;
    Clock::time_point s_start = Clock::now();
    Clock::time_point s_nextFrame = Clock::now();
    double s_runSeconds = []
    {
        const char* value = std::getenv("PS2X_WASM_SECONDS");
        return value && *value ? std::atof(value) : 0.0;
    }();
} // namespace

void InitWindow(int, int, const char*) { s_start = s_nextFrame = Clock::now(); }
void CloseWindow(void) {}
void SetConfigFlags(unsigned int) {}
bool IsWindowReady(void) { return false; } // no input backend: the pad code skips raylib
bool WindowShouldClose(void)
{
    return s_runSeconds > 0.0 && std::chrono::duration<double>(Clock::now() - s_start).count() >= s_runSeconds;
}
void SetTargetFPS(int fps) { s_targetFps = fps > 0 ? fps : 60; }
int GetScreenWidth(void) { return 640; }
int GetScreenHeight(void) { return 448; }

void BeginDrawing(void) {}
void EndDrawing(void)
{
    s_nextFrame += std::chrono::microseconds(1000000 / s_targetFps);
    const Clock::time_point now = Clock::now();
    if (s_nextFrame < now)
        s_nextFrame = now;
    std::this_thread::sleep_until(s_nextFrame);
}
void ClearBackground(Color) {}
void DrawTexturePro(Texture2D, Rectangle, Rectangle, Vector2, float, Color) {}

Image GenImageColor(int width, int height, Color)
{
    Image image{};
    image.width = width;
    image.height = height;
    image.mipmaps = 1;
    image.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
    return image; // no pixel data: textures are never drawn
}
void UnloadImage(Image) {}
Texture2D LoadTextureFromImage(Image image)
{
    Texture2D texture{};
    texture.width = image.width;
    texture.height = image.height;
    texture.mipmaps = 1;
    texture.format = image.format;
    return texture;
}
void UpdateTexture(Texture2D, const void*) {}
void UnloadTexture(Texture2D) {}

bool IsKeyDown(int) { return false; }
bool IsKeyPressed(int) { return false; }
bool IsGamepadAvailable(int) { return false; }
bool IsGamepadButtonDown(int, int) { return false; }
float GetGamepadAxisMovement(int, int) { return 0.0f; }

// Audio goes to the platform (web_platform.cpp: a ring buffer read by an AudioWorklet;
// node_platform.cpp: none). Only the runtime's 48 kHz 16-bit stereo stream is supported.
bool ps2xHostAudioInit();
bool ps2xHostAudioWantsFrames(int frames);
void ps2xHostAudioWrite(const int16_t* samples, int frames);

namespace
{
    bool s_audioReady = false;
}

void InitAudioDevice(void) { s_audioReady = ps2xHostAudioInit(); }
void CloseAudioDevice(void) { s_audioReady = false; }
bool IsAudioDeviceReady(void) { return s_audioReady; }
void SetAudioStreamBufferSizeDefault(int) {}
AudioStream LoadAudioStream(unsigned int sampleRate, unsigned int sampleSize, unsigned int channels)
{
    AudioStream stream{};
    stream.sampleRate = sampleRate;
    stream.sampleSize = sampleSize;
    stream.channels = channels;
    return stream;
}
void UnloadAudioStream(AudioStream) {}
void UpdateAudioStream(AudioStream, const void* data, int frames)
{
    ps2xHostAudioWrite(static_cast<const int16_t*>(data), frames);
}
void PlayAudioStream(AudioStream) {}
bool IsAudioStreamProcessed(AudioStream) { return s_audioReady && ps2xHostAudioWantsFrames(1024); }
bool IsAudioStreamValid(AudioStream stream)
{
    return s_audioReady && stream.sampleRate == 48000 && stream.sampleSize == 16 && stream.channels == 2;
}
void StopAudioStream(AudioStream) {}

Wave LoadWaveFromMemory(const char*, const unsigned char*, int) { return Wave{}; }
void UnloadWave(Wave) {}
Sound LoadSoundFromWave(Wave) { return Sound{}; }
void UnloadSound(Sound) {}
void PlaySound(Sound) {}
void StopSound(Sound) {}
bool IsSoundPlaying(Sound) { return false; }
void SetSoundVolume(Sound, float) {}
void SetSoundPitch(Sound, float) {}
