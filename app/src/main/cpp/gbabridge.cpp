// Mini GBA native bridge.
//
// Loads a libretro core (mGBA by default) with dlopen, runs it on its own
// thread, draws frames into an ANativeWindow and forwards audio to the Java
// AudioSink. This file was rewritten from the behaviour of the original
// libgbabridge.so shipped in the 0.0.1-gba APK.

#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "dslayout.h"
#include "screenfx.h"
#include "dsnet.h"
#include "gclan.h"
#include "libretro.h"
#include "midisynth.h"
#include "vulkan_hw.h"

#define LOG_TAG "MiniGBA"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

namespace {

// Button bits sent from Java (see GbaButton.java).
enum : int {
    kButtonA = 1,
    kButtonB = 2,
    kButtonSelect = 4,
    kButtonStart = 8,
    kButtonRight = 16,
    kButtonLeft = 32,
    kButtonUp = 64,
    kButtonDown = 128,
    kButtonR = 256,
    kButtonL = 512,
    kButtonC = 1024,
    kButtonD = 2048,
    kButtonE = 4096,
    kButtonF = 8192,
    // PlayStation pads' second shoulder buttons and stick clicks.
    kButtonL2 = 16384,
    kButtonR2 = 32768,
    kButtonL3 = 65536,
    // 건슈팅 (0.0.373): the light gun's own buttons, app-only bits never read as a pad's.
    kGunTrigger = 1 << 23,
    kGunReload = 1 << 24,
    kGunAuxA = 1 << 25,
    kGunAuxB = 1 << 26,
    kGunAuxC = 1 << 27,
    kGunStart = 1 << 28,
    // (0.0.384) 보정 쏘기: PCSX2's "Calibration Shot" for the GunCon 2, played out by the bridge.
    kGunCalib = 1 << 29,
    kButtonR3 = 131072,
};

// ---- Hardware rendering (OpenGL ES 3 through EGL) ---------------------------
// Only the PSP core renders with OpenGL. EGL and GLES are opened at run time so
// the bridge has no link-time dependency on them (and builds for the host test).
namespace gl {
typedef void* EGLDisplay;
typedef void* EGLConfig;
typedef void* EGLContext;
typedef void* EGLSurface;
typedef int32_t EGLint;
typedef unsigned GLenum;
typedef unsigned GLuint;
typedef int GLint;
typedef int GLsizei;
typedef unsigned GLbitfield;
typedef unsigned char GLboolean;

constexpr EGLint EGL_NONE = 0x3038, EGL_RED_SIZE = 0x3024, EGL_GREEN_SIZE = 0x3023, EGL_BLUE_SIZE = 0x3022,
                 EGL_ALPHA_SIZE = 0x3021, EGL_SURFACE_TYPE = 0x3033, EGL_WINDOW_BIT = 0x0004, EGL_PBUFFER_BIT = 0x0001,
                 EGL_RENDERABLE_TYPE = 0x3040, EGL_OPENGL_ES3_BIT = 0x0040, EGL_CONTEXT_CLIENT_VERSION = 0x3098,
                 EGL_NATIVE_VISUAL_ID = 0x302E, EGL_WIDTH = 0x3057, EGL_HEIGHT = 0x3056;
constexpr GLenum GL_FRAMEBUFFER = 0x8D40, GL_READ_FRAMEBUFFER = 0x8CA8, GL_DRAW_FRAMEBUFFER = 0x8CA9,
                 GL_RENDERBUFFER = 0x8D41, GL_TEXTURE_2D = 0x0DE1, GL_RGBA = 0x1908, GL_RGBA8 = 0x8058,
                 GL_UNSIGNED_BYTE = 0x1401, GL_TEXTURE_MIN_FILTER = 0x2801, GL_TEXTURE_MAG_FILTER = 0x2800,
                 GL_LINEAR = 0x2601, GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_DEPTH24_STENCIL8 = 0x88F0,
                 GL_DEPTH_STENCIL_ATTACHMENT = 0x821A, GL_FRAMEBUFFER_COMPLETE = 0x8CD5, GL_COLOR_BUFFER_BIT = 0x4000,
                 GL_SCISSOR_TEST = 0x0C11, GL_DRAW_FRAMEBUFFER_BINDING = 0x8CA6, GL_READ_FRAMEBUFFER_BINDING = 0x8CAA,
                 GL_FRAGMENT_SHADER = 0x8B30, GL_VERTEX_SHADER = 0x8B31, GL_COMPILE_STATUS = 0x8B81,
                 GL_LINK_STATUS = 0x8B82, GL_CURRENT_PROGRAM = 0x8B8D, GL_VERTEX_ARRAY_BINDING = 0x85B5,
                 GL_ACTIVE_TEXTURE = 0x84E0, GL_TEXTURE0 = 0x84C0, GL_TEXTURE_BINDING_2D = 0x8069, GL_VIEWPORT = 0x0BA2,
                 GL_BLEND = 0x0BE2, GL_DEPTH_TEST = 0x0B71, GL_CULL_FACE = 0x0B44, GL_STENCIL_TEST = 0x0B90,
                 GL_TRIANGLES = 0x0004, GL_COLOR_WRITEMASK = 0x0C23;

struct Api {
    void* egl = nullptr;
    void* gles = nullptr;
    EGLDisplay (*GetDisplay)(void*) = nullptr;
    unsigned (*Initialize)(EGLDisplay, EGLint*, EGLint*) = nullptr;
    unsigned (*ChooseConfig)(EGLDisplay, const EGLint*, EGLConfig*, EGLint, EGLint*) = nullptr;
    unsigned (*GetConfigAttrib)(EGLDisplay, EGLConfig, EGLint, EGLint*) = nullptr;
    EGLContext (*CreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint*) = nullptr;
    EGLSurface (*CreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint*) = nullptr;
    EGLSurface (*CreateWindowSurface)(EGLDisplay, EGLConfig, ANativeWindow*, const EGLint*) = nullptr;
    unsigned (*MakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext) = nullptr;
    unsigned (*SwapBuffers)(EGLDisplay, EGLSurface) = nullptr;
    unsigned (*DestroySurface)(EGLDisplay, EGLSurface) = nullptr;
    unsigned (*DestroyContext)(EGLDisplay, EGLContext) = nullptr;
    unsigned (*QuerySurface)(EGLDisplay, EGLSurface, EGLint, EGLint*) = nullptr;
    unsigned (*SwapInterval)(EGLDisplay, EGLint) = nullptr;
    void* (*GetProcAddress)(const char*) = nullptr;
    void (*GenFramebuffers)(GLsizei, GLuint*) = nullptr;
    void (*BindFramebuffer)(GLenum, GLuint) = nullptr;
    void (*DeleteFramebuffers)(GLsizei, const GLuint*) = nullptr;
    void (*GenTextures)(GLsizei, GLuint*) = nullptr;
    void (*BindTexture)(GLenum, GLuint) = nullptr;
    void (*DeleteTextures)(GLsizei, const GLuint*) = nullptr;
    void (*TexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*) = nullptr;
    void (*TexParameteri)(GLenum, GLenum, GLint) = nullptr;
    void (*FramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint) = nullptr;
    void (*GenRenderbuffers)(GLsizei, GLuint*) = nullptr;
    void (*BindRenderbuffer)(GLenum, GLuint) = nullptr;
    void (*DeleteRenderbuffers)(GLsizei, const GLuint*) = nullptr;
    void (*RenderbufferStorage)(GLenum, GLenum, GLsizei, GLsizei) = nullptr;
    void (*FramebufferRenderbuffer)(GLenum, GLenum, GLenum, GLuint) = nullptr;
    GLenum (*CheckFramebufferStatus)(GLenum) = nullptr;
    void (*BlitFramebuffer)(GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum) = nullptr;
    void (*GetIntegerv)(GLenum, GLint*) = nullptr;
    GLboolean (*IsEnabled)(GLenum) = nullptr;
    void (*Enable)(GLenum) = nullptr;
    void (*Disable)(GLenum) = nullptr;
    // For the FSR pass; when any is missing the picture is blitted as before.
    bool shaders = false;
    GLuint (*CreateShader)(GLenum) = nullptr;
    void (*ShaderSource)(GLuint, GLsizei, const char* const*, const GLint*) = nullptr;
    void (*CompileShader)(GLuint) = nullptr;
    void (*GetShaderiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*DeleteShader)(GLuint) = nullptr;
    GLuint (*CreateProgram)() = nullptr;
    void (*AttachShader)(GLuint, GLuint) = nullptr;
    void (*LinkProgram)(GLuint) = nullptr;
    void (*GetProgramiv)(GLuint, GLenum, GLint*) = nullptr;
    void (*UseProgram)(GLuint) = nullptr;
    void (*DeleteProgram)(GLuint) = nullptr;
    GLint (*GetUniformLocation)(GLuint, const char*) = nullptr;
    void (*Uniform1i)(GLint, GLint) = nullptr;
    void (*Uniform1f)(GLint, float) = nullptr;
    void (*Uniform2f)(GLint, float, float) = nullptr;
    void (*ActiveTexture)(GLenum) = nullptr;
    void (*GenVertexArrays)(GLsizei, GLuint*) = nullptr;
    void (*BindVertexArray)(GLuint) = nullptr;
    void (*DrawArrays)(GLenum, GLint, GLsizei) = nullptr;
    void (*Viewport)(GLint, GLint, GLsizei, GLsizei) = nullptr;
    void (*GetBooleanv)(GLenum, GLboolean*) = nullptr;
    void (*ColorMask)(GLboolean, GLboolean, GLboolean, GLboolean) = nullptr;
};

template <typename T>
bool bind(void* lib, T& fn, const char* name) {
    fn = reinterpret_cast<T>(dlsym(lib, name));
    return fn != nullptr;
}

// Opens libEGL/libGLESv3 once; false when the device has neither.
bool load(Api& a) {
    if (a.egl != nullptr) {
        return true;
    }
    void* egl = dlopen("libEGL.so", RTLD_NOW);
    void* gles = dlopen("libGLESv3.so", RTLD_NOW);
    if (gles == nullptr) {
        gles = dlopen("libGLESv2.so", RTLD_NOW);
    }
    if (egl == nullptr || gles == nullptr) {
        return false;
    }
    bool ok = bind(egl, a.GetDisplay, "eglGetDisplay") && bind(egl, a.Initialize, "eglInitialize") &&
              bind(egl, a.ChooseConfig, "eglChooseConfig") && bind(egl, a.GetConfigAttrib, "eglGetConfigAttrib") &&
              bind(egl, a.CreateContext, "eglCreateContext") && bind(egl, a.CreatePbufferSurface, "eglCreatePbufferSurface") &&
              bind(egl, a.CreateWindowSurface, "eglCreateWindowSurface") && bind(egl, a.MakeCurrent, "eglMakeCurrent") &&
              bind(egl, a.SwapBuffers, "eglSwapBuffers") && bind(egl, a.DestroySurface, "eglDestroySurface") &&
              bind(egl, a.DestroyContext, "eglDestroyContext") && bind(egl, a.QuerySurface, "eglQuerySurface") &&
              bind(egl, a.SwapInterval, "eglSwapInterval") && bind(egl, a.GetProcAddress, "eglGetProcAddress") &&
              bind(gles, a.GenFramebuffers, "glGenFramebuffers") && bind(gles, a.BindFramebuffer, "glBindFramebuffer") &&
              bind(gles, a.DeleteFramebuffers, "glDeleteFramebuffers") && bind(gles, a.GenTextures, "glGenTextures") &&
              bind(gles, a.BindTexture, "glBindTexture") && bind(gles, a.DeleteTextures, "glDeleteTextures") &&
              bind(gles, a.TexImage2D, "glTexImage2D") && bind(gles, a.TexParameteri, "glTexParameteri") &&
              bind(gles, a.FramebufferTexture2D, "glFramebufferTexture2D") && bind(gles, a.GenRenderbuffers, "glGenRenderbuffers") &&
              bind(gles, a.BindRenderbuffer, "glBindRenderbuffer") && bind(gles, a.DeleteRenderbuffers, "glDeleteRenderbuffers") &&
              bind(gles, a.RenderbufferStorage, "glRenderbufferStorage") &&
              bind(gles, a.FramebufferRenderbuffer, "glFramebufferRenderbuffer") &&
              bind(gles, a.CheckFramebufferStatus, "glCheckFramebufferStatus") && bind(gles, a.BlitFramebuffer, "glBlitFramebuffer") &&
              bind(gles, a.GetIntegerv, "glGetIntegerv") && bind(gles, a.IsEnabled, "glIsEnabled") &&
              bind(gles, a.Enable, "glEnable") && bind(gles, a.Disable, "glDisable");
    if (!ok) {
        return false;
    }
    a.shaders = bind(gles, a.CreateShader, "glCreateShader") && bind(gles, a.ShaderSource, "glShaderSource") &&
                bind(gles, a.CompileShader, "glCompileShader") && bind(gles, a.GetShaderiv, "glGetShaderiv") &&
                bind(gles, a.DeleteShader, "glDeleteShader") && bind(gles, a.CreateProgram, "glCreateProgram") &&
                bind(gles, a.AttachShader, "glAttachShader") && bind(gles, a.LinkProgram, "glLinkProgram") &&
                bind(gles, a.GetProgramiv, "glGetProgramiv") && bind(gles, a.UseProgram, "glUseProgram") &&
                bind(gles, a.DeleteProgram, "glDeleteProgram") &&
                bind(gles, a.GetUniformLocation, "glGetUniformLocation") && bind(gles, a.Uniform1i, "glUniform1i") &&
                bind(gles, a.Uniform1f, "glUniform1f") && bind(gles, a.Uniform2f, "glUniform2f") &&
                bind(gles, a.ActiveTexture, "glActiveTexture") && bind(gles, a.GenVertexArrays, "glGenVertexArrays") &&
                bind(gles, a.BindVertexArray, "glBindVertexArray") && bind(gles, a.DrawArrays, "glDrawArrays") &&
                bind(gles, a.Viewport, "glViewport") && bind(gles, a.GetBooleanv, "glGetBooleanv") &&
                bind(gles, a.ColorMask, "glColorMask");
    a.egl = egl;
    a.gles = gles;
    return true;
}
}  // namespace gl

gl::Api gGl;

// ---- 되감기 (rewind) ----
// States are taken every few frames. Only the newest is kept whole ("head"); each older one
// is kept as the XOR from the next newer state, with the long zero runs packed, which
// makes most steps a few KB. Rewinding undoes the newest step into head and loads it.
struct Rewind {
    std::vector<uint8_t> head;
    std::vector<uint8_t> scratch;
    std::vector<uint8_t> work;
    std::deque<std::vector<uint8_t>> deltas;
    size_t bytes = 0;
    unsigned interval = 1;
    unsigned counter = 0;
    size_t maxDeltas = 600;
};

constexpr size_t kRewindBudget = 48u << 20;
constexpr double kRewindSeconds = 10.0;

void put32(std::vector<uint8_t>& out, uint32_t value) {
    uint8_t bytes[4];
    memcpy(bytes, &value, 4);
    out.insert(out.end(), bytes, bytes + 4);
}

// out = records of [u32 equal bytes][u32 differing bytes][a ^ b for those bytes].
void rewindEncode(const uint8_t* a, const uint8_t* b, size_t size, std::vector<uint8_t>& out) {
    out.clear();
    size_t i = 0;
    while (i < size) {
        size_t start = i;
        while (i < size && a[i] == b[i]) {
            ++i;
        }
        size_t equal = i - start;
        size_t literalStart = i;
        size_t run = 0;
        while (i < size) {
            if (a[i] == b[i]) {
                if (++run == 8) {
                    // Eight equal bytes end the literals; they start the next record.
                    i -= 7;
                    break;
                }
            } else {
                run = 0;
            }
            ++i;
        }
        size_t literals = i - literalStart;
        if (literals == 0 && i >= size) {
            break;
        }
        put32(out, static_cast<uint32_t>(equal));
        put32(out, static_cast<uint32_t>(literals));
        for (size_t k = literalStart; k < literalStart + literals; ++k) {
            out.push_back(a[k] ^ b[k]);
        }
    }
}

// XORs a delta from rewindEncode into data (turning one of its two states into the other).
bool rewindApply(std::vector<uint8_t>& data, const std::vector<uint8_t>& delta) {
    size_t pos = 0;
    size_t at = 0;
    while (at + 8 <= delta.size()) {
        uint32_t equal;
        uint32_t literals;
        memcpy(&equal, delta.data() + at, 4);
        memcpy(&literals, delta.data() + at + 4, 4);
        at += 8;
        pos += equal;
        if (pos + literals > data.size() || at + literals > delta.size()) {
            return false;
        }
        for (uint32_t k = 0; k < literals; ++k) {
            data[pos++] ^= delta[at++];
        }
    }
    return true;
}

void rewindReset(Rewind& r) {
    r.head.clear();
    r.deltas.clear();
    r.bytes = 0;
    r.counter = 0;
}

constexpr int kDefaultSampleRate = 32768;
constexpr double kDefaultFps = 59.64;

struct Core {
    JavaVM* vm = nullptr;
    jobject audioSink = nullptr;
    jmethodID audioConfigure = nullptr;
    jmethodID audioWrite = nullptr;
    ANativeWindow* window = nullptr;
    void* library = nullptr;

    void (*retroSetEnvironment)(retro_environment_t) = nullptr;
    void (*retroSetVideoRefresh)(retro_video_refresh_t) = nullptr;
    void (*retroSetAudioSample)(retro_audio_sample_t) = nullptr;
    void (*retroSetAudioSampleBatch)(retro_audio_sample_batch_t) = nullptr;
    void (*retroSetInputPoll)(retro_input_poll_t) = nullptr;
    void (*retroSetInputState)(retro_input_state_t) = nullptr;
    void (*retroInit)() = nullptr;
    void (*retroDeinit)() = nullptr;
    unsigned (*retroApiVersion)() = nullptr;
    bool (*retroLoadGame)(const retro_game_info*) = nullptr;
    // MAME 2010 crashes in its static destructors when unloaded after a failed load.
    bool keepLibraryLoaded = false;
    void (*retroUnloadGame)() = nullptr;
    void (*retroRun)() = nullptr;
    void (*retroReset)() = nullptr;
    // Optional: only PCSX ReARMed needs a controller type (DualShock).
    void (*retroSetControllerPortDevice)(unsigned, unsigned) = nullptr;
    // Optional: cheats (the app offers them only for engines that implement these).
    void (*retroCheatReset)() = nullptr;
    // Flycast's VMU screens (48x32 per VMU, its exported vmu_lcd_data), null elsewhere (0.0.367).
    const uint32_t* vmuScreens = nullptr;
    void (*retroCheatSet)(unsigned, bool, const char*) = nullptr;
    // "Address" cheats (RetroArch's own kind, handler 1): the app writes a value into the
    // engine's system RAM after every frame, for engines whose own cheat call does nothing.
    struct MemoryCheat {
        uint32_t address = 0;
        uint32_t value = 0;
        int bytes = 1;
        // 1 set, 2 add, 3 subtract, 4-7 run the next one only if ==, !=, value <, value >.
        int type = 1;
        uint32_t repeat = 1;
        uint32_t addressStep = 0;
        uint32_t valueStep = 0;
        bool bigEndian = false;
    };
    std::vector<MemoryCheat> memoryCheats;
    void (*retroGetSystemAvInfo)(retro_system_av_info*) = nullptr;
    void* (*retroGetMemoryData)(unsigned) = nullptr;
    size_t (*retroGetMemorySize)(unsigned) = nullptr;
    size_t (*retroSerializeSize)() = nullptr;
    bool (*retroSerialize)(void*, size_t) = nullptr;
    bool (*retroUnserialize)(const void*, size_t) = nullptr;

    pthread_t thread{};
    bool threadStarted = false;
    std::atomic<bool> running{false};
    std::atomic<bool> paused{false};
    // Emulation speed in percent of real time: 50, 100 or 200.
    std::atomic<int> speedPercent{100};
    // How much faster (+) or slower (-) than the game's own rate to run, in parts per
    // million, so the game follows the speaker's clock; the audio sink asks for it.
    std::atomic<int> audioPacePpm{0};
    std::atomic<int> inputMask{0};
    // Buttons pressed since the last frame began (a tap shorter than a frame would otherwise
    // come and go between two of the core's reads), and the ones the running frame sees.
    std::atomic<int> pressLatch{0};
    std::atomic<int> frameLatch{0};
    // The same for players 2-4 (index 1-3).
    std::atomic<int> playerPressLatch[4] = {};
    std::atomic<int> playerFrameLatch[4] = {};
    // Until which frame each pressed button stays down at least (players 1-4, 32 bits each):
    // a tap on the glass is often shorter than a press of a real pad's button, and some
    // games (Tekken 3) don't read the pad on every frame.
    long long holdUntil[4][32] = {};
    // Players 2-4 (ports 1-3): the extra pads' buttons and sticks (left x/y, right x/y).
    std::atomic<int> playerMask[4] = {};
    std::atomic<int> playerAxes[4][4] = {};
    // What the ports were last set to for the extra players (setPlayers).
    int portsPlayers = 1;
    int portsMultitap = 0;
    // Rewind: the buffer exists while the setting is on (guarded by coreMutex); held while
    // the button is down; cleared after a load or reset so it doesn't jump across them.
    std::unique_ptr<Rewind> rewind;
    std::atomic<bool> rewindHeld{false};
    std::atomic<bool> rewindClear{false};
    std::atomic<int> rewoundFrames{0};
    // Guards window, which the UI thread can swap while the core draws.
    std::mutex videoMutex;
    // 화면 필터 presets done on the frame (screenfx), and the last one for the LCD smear.
    std::vector<uint8_t> fxFrame;
    std::vector<uint8_t> fxPrev;
    // Guards every call into the core.
    std::mutex coreMutex;
    // Calls from Java waiting for coreMutex; the emulation thread lets them in
    // between frames instead of re-taking the lock straight away.
    std::atomic<int> coreWaiters{0};

    std::string romPath;
    std::string coreId;
    std::string saveDir;
    std::string systemDir;
    // Wii U graphic packs the app turned on (덧씌우는 한글 패치): Cemu's pack option keys and
    // values, from <system>/Cemu/customGraphicPacks/MiniEmulator/options.txt.
    std::map<std::string, std::string> packOptions;
    bool packOptionsRead = false;
    std::string sramPath;
    std::string statePath;
    std::unordered_map<std::string, std::string> variables;
    std::unordered_map<std::string, std::string> variableChoices;  // "a|b|c" per option
    std::unordered_map<std::string, std::string> variableDescs;    // what the core calls it
    std::vector<std::string> variableOrder;                        // as the core listed them
    std::unordered_map<std::string, std::string> pickedChoices;    // "#n" overrides, resolved
    std::string pickedChoice;

    unsigned pixelFormat = RETRO_PIXEL_FORMAT_RGB565;
    double fps = kDefaultFps;
    int sampleRate = kDefaultSampleRate;
    // Samples the core produced this frame; handed to Java once per frame. Guarded by
    // coreMutex like every call into the core.
    std::vector<int16_t> audioPending;
    bool initialized = false;
    bool gameLoaded = false;
    // Frames run so far; guarded by coreMutex.
    uint64_t framesRun = 0;
    // The quick save to resume from once the first frame has run.
    bool resumePending = false;
    // No automatic quick save for this game (written on leaving, restored on starting):
    // set for boards whose restored states hang (Sega ST-V on MAME).
    bool noAutoState = false;
    // PCEE2 shows nothing until its quick save is back: the PS2 boot it waits through
    // would otherwise flash up before the scene the player left.
    std::atomic<bool> hidePicture{false};
    // The ROM's bytes, for a core that takes the game from memory (kept while it is loaded).
    std::vector<uint8_t> gameData;
    // The next frame a pending quick save is tried again (PCEE2 refuses one while booting).
    uint64_t resumeRetryAt = 0;
    // Frames the core has shown a picture in (software video), counted from the start.
    std::atomic<uint64_t> picturesShown{0};
    // Frames run and pictures put on screen, for the FPS readout.
    std::atomic<uint64_t> framesCounted{0};
    std::atomic<uint64_t> picturesPresented{0};
    // The rate frames are being paced at (the audio clock's where it is used), for the readout.
    std::atomic<double> pacedFps{0};
    // Audio made by the cores paced by their audio (sample frames), for the 성능 표시 speed.
    std::atomic<uint64_t> audioMade{0};
    // PCEE2 (patched): whether its GS has presented a game picture yet.
    bool (*pcee2HasPicture)() = nullptr;
    // The memory regions the core announced (RETRO_ENVIRONMENT_SET_MEMORY_MAPS): Dolphin's
    // MEM1 and, for Wii games, MEM2.
    std::vector<std::pair<uint8_t*, size_t>> memoryRegions;
    // The system RAM parts of the memory map, in its order, the way RetroArch lays out the
    // memory its address cheats count in (DOSBox Pure, FBNeo).
    std::vector<std::pair<uint8_t*, size_t>> cheatRegions;
    std::mutex memoryRegionsMutex;
    // Wii 인터넷 (Wiimmfi): the thread that keeps the game's addresses pointed at Wiimmfi.
    std::thread wiimmfiThread;
    std::atomic<bool> wiimmfiRunning{false};
    // Cemu (cores/patches/cemu-mini-layout.patch): where the TV and GamePad pictures go.
    void (*cemuSetLayout)(int, int, const float*, const float*) = nullptr;
    // Cemu (cores/patches/cemu-mini-amiibo.patch): amiibo from the app's own list.
    void (*cemuAmiiboTap)(const char*, unsigned, int) = nullptr;
    void (*cemuAmiiboRemove)() = nullptr;
    int (*cemuAmiiboState)() = nullptr;
    // PS Vita: text the game asks for (name entry …), typed on the phone (core patch).
    int (*vitaTextRequest)(char*, int, char*, int) = nullptr;
    void (*vitaTextAnswer)(const char*, int) = nullptr;
    // 3DS 통신: a Citra room (core patch citra-zz-mini-net).
    int (*n3dsNetStart)(int, const char*, int, const char*, const char*, int, const char*) = nullptr;
    int (*n3dsNetStatus)(char*, int) = nullptr;
    void (*n3dsNetStop)() = nullptr;
    // A negotiation interface handed over before SET_HW_RENDER made the Vulkan host.
    const retro_hw_render_context_negotiation_interface* pendingNegotiation = nullptr;
    // While a restored quick save is still on trial, the frame its marker comes off at.
    uint64_t resumeTrialEnd = 0;

    // Left analog stick, -32767..32767 (PSP).
    std::atomic<int> analogX{0};
    std::atomic<int> analogY{0};
    // Right analog stick (PS1 DualShock, PS2).
    std::atomic<int> analogRX{0};
    std::atomic<int> analogRY{0};
    // Touch on the game screen (DS), in libretro pointer units across the screen view.
    std::atomic<int> pointerX{0};
    std::atomic<int> pointerY{0};
    std::atomic<bool> pointerPressed{false};

    // Hardware rendering: the core draws with OpenGL ES into fbo on the emulation
    // thread, which then stretches it onto the window.
    bool hwRender = false;
    // Set when the core renders with Vulkan instead of OpenGL ES.
    vkhw::Host* vk = nullptr;
    retro_hw_render_callback hw{};
    bool hwReady = false;
    gl::EGLDisplay eglDisplay = nullptr;
    gl::EGLConfig eglConfig = nullptr;
    gl::EGLContext eglContext = nullptr;
    gl::EGLSurface eglPbuffer = nullptr;
    gl::EGLSurface eglWindowSurface = nullptr;
    ANativeWindow* eglWindow = nullptr;
    gl::GLuint fbo = 0, fboTexture = 0, fboDepth = 0;
    // The OpenGL FSR pass, made on first use in this context; fsrFailed when it can't be.
    gl::GLuint fsrProgram = 0, fsrVao = 0;
    gl::GLint fsrRegion = -1, fsrBottomLeft = -1, fsrFrame = -1, fsrTurn = -1;
    // The turned blit for a game on its side (0.0.366), made on first use; turnFailed when it can't be.
    gl::GLuint turnProgram = 0;
    gl::GLint turnRegion = -1, turnBottomLeft = -1, turnFrame = -1, turnTurn = -1;
    bool turnFailed = false;
    // 3D 다듬기 (0.0.369): FXAA while enlarging, and the last pass (FXAA after FSR,
    // sharpening, colour) from postTexture (the window's size) onto the window.
    gl::GLuint fxaaProgram = 0, postProgram = 0, postTarget = 0, postTexture = 0;
    gl::GLint fxaaRegion = -1, fxaaBottomLeft = -1, fxaaFrame = -1, fxaaTurn = -1;
    gl::GLint postImage = -1, postFxaa = -1, postSharp = -1, postGrade = -1;
    bool fxFailed = false;
    int postWidth = 0, postHeight = 0;
    bool fsrFailed = false;
    // RCAS: EASU draws into fsrTexture (the window's size), RCAS from it onto the window.
    gl::GLuint rcasProgram = 0, fsrTarget = 0, fsrTexture = 0;
    gl::GLint rcasImage = -1;
    int fsrTargetWidth = 0, fsrTargetHeight = 0;
    int fboWidth = 0, fboHeight = 0;
    unsigned maxWidth = 0, maxHeight = 0;
    unsigned lastWidth = 0, lastHeight = 0;
    // Calls from Java that must run on the GL thread (save states and reset).
    std::mutex jobMutex;
    std::condition_variable jobCv;
    std::function<bool()> job;
    bool jobDone = false;
    bool jobResult = false;

    // Software frames are handed to a presenter thread, so waiting for a free window
    // buffer never holds up the emulation. The emulation thread converts each frame into
    // pendingFrame (RGB565, or RGBX8888 for cores that give 32-bit colour); the presenter
    // swaps it with shownFrame and copies that into the window.
    std::mutex frameMutex;
    std::condition_variable frameCv;
    std::vector<uint8_t> pendingFrame, shownFrame;
    std::vector<uint8_t> rotateScratch;
    std::atomic<int> requestedRotation{-1};  // SET_ROTATION from an arcade core, -1 none
    unsigned pendingWidth = 0, pendingHeight = 0, shownWidth = 0, shownHeight = 0;
    int pendingFormat = WINDOW_FORMAT_RGB_565, shownFormat = WINDOW_FORMAT_RGB_565;
    bool frameNew = false;
    // Draw shownFrame again (a new window while paused).
    bool frameRedraw = false;
    bool presenterRunning = false;
    std::thread presenter;

    // Nintendo 64 and Dreamcast: Mupen64Plus-Next and Flycast leave the speed to a frontend
    // that syncs to their audio (Mupen64Plus-Next reports 60 fps whatever the game runs at;
    // Flycast's threaded renderer can show more than one emulated frame a call), so their
    // frames are timed by the audio they produce: samples over the last kAudioClockFrames
    // runs.
    std::vector<uint32_t> audioClockSamples;
    size_t audioClockIndex = 0;
    size_t audioClockFilled = 0;
    uint64_t audioClockSum = 0;

    // Audio goes to Java through one reused array instead of a new one every frame.
    jshortArray audioArray = nullptr;
    jsize audioArrayLength = 0;
};

JavaVM* gVm = nullptr;
// libretro callbacks carry no user pointer, so the running core is global.
Core* gCore = nullptr;

// Gets a JNIEnv for the current thread, attaching it to the VM if needed.
class ScopedEnv {
public:
    explicit ScopedEnv(JavaVM* vm) : vm_(vm) {
        if (vm_->GetEnv(reinterpret_cast<void**>(&env_), JNI_VERSION_1_6) != JNI_OK) {
#ifdef __ANDROID__
            JNIEnv** target = &env_;
#else
            // Desktop JDK headers (used by the host tests) take void**.
            void** target = reinterpret_cast<void**>(&env_);
#endif
            if (vm_->AttachCurrentThread(target, nullptr) == JNI_OK) {
                attached_ = true;
            } else {
                env_ = nullptr;
            }
        }
    }
    ~ScopedEnv() {
        if (attached_) {
            vm_->DetachCurrentThread();
        }
    }
    JNIEnv* get() const { return env_; }

private:
    JavaVM* vm_;
    JNIEnv* env_ = nullptr;
    bool attached_ = false;
};

void configureAudio(Core* core, int sampleRate) {
    ScopedEnv env(core->vm);
    if (env.get() != nullptr) {
        env.get()->CallVoidMethod(core->audioSink, core->audioConfigure, sampleRate);
    }
}

void writeAudio(const int16_t* samples, jsize count) {
    Core* core = gCore;
    if (core == nullptr) {
        return;
    }
    ScopedEnv env(core->vm);
    JNIEnv* e = env.get();
    if (e == nullptr) {
        return;
    }
    if (core->audioArray == nullptr || core->audioArrayLength < count) {
        if (core->audioArray != nullptr) {
            e->DeleteGlobalRef(core->audioArray);
            core->audioArray = nullptr;
            core->audioArrayLength = 0;
        }
        jsize length = count > 8192 ? count : 8192;
        jshortArray local = e->NewShortArray(length);
        if (local == nullptr) {
            e->ExceptionClear();
            return;
        }
        core->audioArray = static_cast<jshortArray>(e->NewGlobalRef(local));
        core->audioArrayLength = length;
        e->DeleteLocalRef(local);
    }
    e->SetShortArrayRegion(core->audioArray, 0, count, samples);
    jint pace = e->CallIntMethod(core->audioSink, core->audioWrite, core->audioArray, count);
    core->audioPacePpm.store(pace);
}

// Replaces characters that are not safe in a file name.
std::string sanitizeFileName(std::string name) {
    for (char& c : name) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || c == '\\' || c == '/') {
            c = '_';
        }
    }
    return name;
}

// Save files are named after the ROM unless Java passes an explicit name.
std::string saveBaseName(const char* requested, const std::string& romPath) {
    std::string name;
    if (requested != nullptr && requested[0] != '\0') {
        name = requested;
    } else {
        size_t slash = romPath.find_last_of("/\\");
        name = slash == std::string::npos ? romPath : romPath.substr(slash + 1);
        size_t dot = name.rfind('.');
        if (dot != std::string::npos) {
            name = name.substr(0, dot);
        }
    }
    name = sanitizeFileName(name);
    return name.empty() ? "game" : name;
}

const char* coreLibraryFor(const std::string& coreId) {
    if (coreId == "gba") return "libmgba_libretro_android.so";
    if (coreId == "fbneo") return "libfbneo_libretro_android.so";
    if (coreId == "mamearcade") return "libmamearcade_libretro_android.so";
    if (coreId == "mame2003plus") return "libmame2003_plus_libretro_android.so";
    if (coreId == "mame2010") return "libmame2010_libretro_android.so";
    if (coreId == "mame2015") return "libmame2015_libretro_android.so";
    if (coreId == "snes9x") return "libsnes9x_libretro_android.so";
    if (coreId == "fceumm") return "libfceumm_libretro_android.so";
    if (coreId == "genesis_plus_gx") return "libgenesis_plus_gx_libretro_android.so";
    if (coreId == "pce_fast") return "libmednafen_pce_fast_libretro_android.so";
    if (coreId == "ppsspp") return "libppsspp_libretro_android.so";
    if (coreId == "pcsx_rearmed") return "libpcsx_rearmed_libretro_android.so";
    if (coreId == "swanstation") return "libswanstation_libretro_android.so";
    if (coreId == "play") return "libplay_libretro_android.so";
    if (coreId == "pcee2") return "libpcee2_libretro_android.so";
    if (coreId == "melonds") return "libmelondsds_libretro_android.so";
    if (coreId == "citra") return "libcitra_libretro_android.so";
    if (coreId == "cemu") return "libcemu_libretro_android.so";
    if (coreId == "mupen64plus_next") return "libmupen64plus_next_libretro_android.so";
    if (coreId == "flycast") return "libflycast_libretro_android.so";
    if (coreId == "wswan") return "libmednafen_wswan_libretro_android.so";
    if (coreId == "ngp") return "libmednafen_ngp_libretro_android.so";
    if (coreId == "picodrive") return "libpicodrive_libretro_android.so";
    if (coreId == "yabasanshiro") return "libyabasanshiro_libretro_android.so";
    if (coreId == "mednafen_saturn") return "libmednafen_saturn_libretro_android.so";
    if (coreId == "dolphin") return "libdolphin_libretro_android.so";
    if (coreId == "dosbox_pure") return "libdosbox_pure_libretro_android.so";
    if (coreId == "bluemsx") return "libbluemsx_libretro_android.so";
    if (coreId == "vita3k") return "libvita3k_libretro_android.so";
    if (coreId == "np2kai") return "libnp2kai_libretro_android.so";
    return nullptr;
}

template <typename T>
bool loadSymbol(void* library, T& target, const char* name) {
    target = reinterpret_cast<T>(dlsym(library, name));
    if (target == nullptr) {
        LOGE("Missing libretro symbol: %s", name);
        return false;
    }
    return true;
}

void applyWiiuLayout(Core* core);

bool loadCoreSymbols(Core* core) {
    void* lib = core->library;
    if (core->coreId == "pcee2") {
        core->pcee2HasPicture = reinterpret_cast<bool (*)()>(dlsym(lib, "retro_pcee2_has_picture"));
    }
    if (core->coreId == "citra") {
        core->n3dsNetStart = reinterpret_cast<int (*)(int, const char*, int, const char*, const char*, int, const char*)>(dlsym(lib, "citra_mini_net_start"));
        core->n3dsNetStatus = reinterpret_cast<int (*)(char*, int)>(dlsym(lib, "citra_mini_net_status"));
        core->n3dsNetStop = reinterpret_cast<void (*)()>(dlsym(lib, "citra_mini_net_stop"));
    }
    if (core->coreId == "vita3k") {
        core->vitaTextRequest = reinterpret_cast<int (*)(char*, int, char*, int)>(dlsym(lib, "mini_vita_text_request"));
        core->vitaTextAnswer = reinterpret_cast<void (*)(const char*, int)>(dlsym(lib, "mini_vita_text_answer"));
    }
    if (core->coreId == "cemu") {
        core->cemuSetLayout = reinterpret_cast<void (*)(int, int, const float*, const float*)>(dlsym(lib, "retro_mini_set_layout"));
        core->cemuAmiiboTap = reinterpret_cast<void (*)(const char*, unsigned, int)>(dlsym(lib, "retro_mini_amiibo_tap"));
        core->cemuAmiiboRemove = reinterpret_cast<void (*)()>(dlsym(lib, "retro_mini_amiibo_remove"));
        core->cemuAmiiboState = reinterpret_cast<int (*)()>(dlsym(lib, "retro_mini_amiibo_state"));
        applyWiiuLayout(core);
    }
    return loadSymbol(lib, core->retroSetEnvironment, "retro_set_environment") &&
           loadSymbol(lib, core->retroSetVideoRefresh, "retro_set_video_refresh") &&
           loadSymbol(lib, core->retroSetAudioSample, "retro_set_audio_sample") &&
           loadSymbol(lib, core->retroSetAudioSampleBatch, "retro_set_audio_sample_batch") &&
           loadSymbol(lib, core->retroSetInputPoll, "retro_set_input_poll") &&
           loadSymbol(lib, core->retroSetInputState, "retro_set_input_state") &&
           loadSymbol(lib, core->retroInit, "retro_init") &&
           loadSymbol(lib, core->retroDeinit, "retro_deinit") &&
           loadSymbol(lib, core->retroApiVersion, "retro_api_version") &&
           loadSymbol(lib, core->retroLoadGame, "retro_load_game") &&
           loadSymbol(lib, core->retroUnloadGame, "retro_unload_game") &&
           loadSymbol(lib, core->retroRun, "retro_run") &&
           loadSymbol(lib, core->retroReset, "retro_reset") &&
           loadSymbol(lib, core->retroGetSystemAvInfo, "retro_get_system_av_info") &&
           loadSymbol(lib, core->retroGetMemoryData, "retro_get_memory_data") &&
           loadSymbol(lib, core->retroGetMemorySize, "retro_get_memory_size") &&
           loadSymbol(lib, core->retroSerializeSize, "retro_serialize_size") &&
           loadSymbol(lib, core->retroSerialize, "retro_serialize") &&
           loadSymbol(lib, core->retroUnserialize, "retro_unserialize");
}

// ---- Save data -------------------------------------------------------------

// MAME 2010/2015 only build their machine inside the first retro_run, so a state
// restored before that dereferences a machine that does not exist yet; PPSSPP and
// Play! restore through their GL context, which is made on the emulation thread.
bool needsFrameBeforeState(const Core* core) {
    return core->coreId == "mame2010" || core->coreId == "mame2015" || core->coreId == "ppsspp" || core->coreId == "play" ||
           core->coreId == "pcee2" || core->coreId == "mupen64plus_next" || core->coreId == "flycast" ||
           core->coreId == "yabasanshiro" || core->coreId == "citra" || core->coreId == "dolphin" ||
           // NP2kai builds the machine in its first retro_run: a state restored before that
           // reaches its floppy drives uninitialised (a null call, 0.0.319).
           core->coreId == "np2kai";
}

// Play! states saved before 0.0.55 were taken while its VM thread kept running and crash
// the game when restored. States saved since then start with this header, so the old ones
// can be told apart wherever the file has been (backups, renames).
constexpr char kPlayStateHeader[8] = {'M', 'E', 'P', 'S', '2', 'S', 'T', '1'};

size_t stateHeaderSize(const Core* core) {
    return core->coreId == "play" ? sizeof(kPlayStateHeader) : 0;
}

// Whether the quick save is written when a game closes and restored when it starts. Not for
// Play!: its states are slow (40 MB) and not reliable enough to restore on every launch;
// PS2 games keep their progress on the memory card, and the menu's quick save still works.
bool autoState(const Core* core) {
    // Cemu cannot serialize its state at all.
    return core->coreId != "play" && core->coreId != "cemu" && core->coreId != "vita3k" && !core->noAutoState;
}

namespace crash {
void remember(const char* text);
}

// Notes a quick save or restore in the engine log the app can show (PS2 diagnosis).
void noteState(const Core* core, const char* what, const std::string& path, bool ok) {
    char line[200];
    size_t slash = path.find_last_of('/');
    snprintf(line, sizeof(line), "[Mini] %s %s: %s (frame %llu)", what, slash == std::string::npos ? path.c_str() : path.c_str() + slash + 1,
             ok ? "ok" : "failed", static_cast<unsigned long long>(core->framesRun));
    crash::remember(line);
}

bool saveStateTo(Core* core, const std::string& path) {
    // Before the quick save has been restored (or before MAME has a machine), saving
    // would replace the player's state with the bare start of the game.
    if (core->resumePending || (needsFrameBeforeState(core) && core->framesRun == 0)) {
        return false;
    }
    if (core->retroSerializeSize == nullptr || core->retroSerialize == nullptr) {
        return false;
    }
    size_t size = core->retroSerializeSize();
    if (size == 0) {
        return false;
    }
    size_t header = stateHeaderSize(core);
    std::vector<uint8_t> buffer(header + size);
    memcpy(buffer.data(), kPlayStateHeader, header);
    bool serialized = core->retroSerialize(buffer.data() + header, size);
    // MAME 2015 refuses while a temporary timer is pending (cores/patches/
    // mame2015-safe-state.patch): run the machine on, unheard, until it takes the state.
    for (int i = 0; !serialized && core->coreId == "mame2015" && i < 120; i++) {
        core->retroRun();
        core->framesRun++;
        core->audioPending.clear();
        serialized = core->retroSerialize(buffer.data() + header, size);
    }
    if (!serialized) {
        return false;
    }
    size += header;
    if (core->coreId == "pcee2" && size >= 16) {
        // PCEE2 pads its state to a fixed 96 MB; the real length follows its 8-byte
        // magic/reserved words, and it takes the state back without the padding.
        uint64_t zipSize = 0;
        memcpy(&zipSize, buffer.data() + 8, sizeof(zipSize));
        if (zipSize + 16 <= size) {
            size = static_cast<size_t>(zipSize + 16);
        }
    }
    // Written beside the target and renamed over it, so a failed save keeps the old one.
    std::string temp = path + ".tmp";
    FILE* file = fopen(temp.c_str(), "wb");
    if (file == nullptr) {
        LOGE("Could not write state: %s", path.c_str());
        return false;
    }
    size_t written = fwrite(buffer.data(), 1, size, file);
    bool ok = fclose(file) == 0 && written == size;
    if (!ok || rename(temp.c_str(), path.c_str()) != 0) {
        remove(temp.c_str());
        noteState(core, "save", path, false);
        return false;
    }
    noteState(core, "save", path, true);
    return true;
}

// The automatic quick save (on leaving the game), which the game resumes from.
bool saveState(Core* core) {
    return saveStateTo(core, core->statePath);
}

bool loadStateFrom(Core* core, const std::string& path) {
    if (core->retroUnserialize == nullptr) {
        return false;
    }
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) {
        return false;
    }
    FILE* file = fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    fseek(file, 0, SEEK_END);
    long size = ftell(file);
    rewind(file);
    if (size <= 0) {
        fclose(file);
        return false;
    }
    std::vector<uint8_t> buffer(static_cast<size_t>(size));
    size_t read = fread(buffer.data(), 1, buffer.size(), file);
    fclose(file);
    if (read != buffer.size()) {
        return false;
    }
    size_t header = stateHeaderSize(core);
    if (header != 0) {
        if (read <= header || memcmp(buffer.data(), kPlayStateHeader, header) != 0) {
            LOGE("Quick save from an older version; moving it aside: %s", path.c_str());
            rename(path.c_str(), (path + ".failed").c_str());
            return false;
        }
    }
    bool ok = core->retroUnserialize(buffer.data() + header, read - header);
    noteState(core, "load", path, ok);
    if (ok) {
        // The audio clock measured the boot (or the old scene); start it over from here, or
        // the restored game runs fast or slow until the old measurements age out.
        core->audioClockSamples.clear();
    }
    return ok;
}

bool loadState(Core* core) {
    return loadStateFrom(core, core->statePath);
}

// Frames a restored quick save must run before it counts as good. Play! crashes from a bad
// state only after its own thread picks it up, well after retro_unserialize returns.
constexpr uint64_t kResumeTrialFrames = 600;

std::string resumeMarker(const Core* core) {
    return core->statePath + ".resuming";
}

void endResumeTrial(Core* core) {
    if (core->resumeTrialEnd != 0) {
        core->resumeTrialEnd = 0;
        unlink(resumeMarker(core).c_str());
    }
}

// Restores the quick save when a game starts. A marker file is kept while the core
// reads the state and for the first frames after; if it is still there next time, that
// state crashed the core, so it is moved aside instead of crashing every launch.
// Returns false only when a quick save is there but the core would not take it.
bool resumeState(Core* core) {
    std::string marker = resumeMarker(core);
    struct stat st {};
    if (stat(marker.c_str(), &st) == 0) {
        LOGE("Quick save crashed the core last time; moving it aside: %s", core->statePath.c_str());
        rename(core->statePath.c_str(), (core->statePath + ".failed").c_str());
        unlink(marker.c_str());
        return true;
    }
    if (stat(core->statePath.c_str(), &st) != 0) {
        return true;
    }
    FILE* file = fopen(marker.c_str(), "wb");
    if (file != nullptr) {
        fclose(file);
    }
    if (loadState(core)) {
        core->resumeTrialEnd = core->framesRun + kResumeTrialFrames;
        return true;
    }
    unlink(marker.c_str());
    return false;
}

// PCEE2 takes a state only once its virtual machine runs, which can be many frames
// after the first while the PS2 boots; keep trying for about 30 seconds.
// MAME 2015 takes it only while no temporary timer is pending; that clears within frames.
bool retryResume(const Core* core) {
    return ((core->coreId == "pcee2" || core->coreId == "citra") && core->framesRun < 1800) ||
           (core->coreId == "mame2015" && core->framesRun < 600);
}

// PCEE2's VM can be running before its GS has put out a single picture; a state restored
// that early leaves the GS without a picture for the rest of the session - sound, no
// picture - so the restore waits for the GS. Read back, the first frame handed over is a
// real picture. In Vulkan the GS hands over its backbuffer from the first vsync, game
// picture or not, so there it waits about five seconds of frames past that.
bool readyToResume(const Core* core) {
    if (core->coreId == "citra") {
        // Citra restores a state by shutting its system down and starting it again, and the
        // restarted system makes its renderer at once instead of waiting for context_reset.
        // Before the GL context exists that renderer has no GL functions to call (a crash
        // in ReportDriverInfo), so the restore waits for the first picture.
        return core->hwReady && core->picturesShown.load() >= 1;
    }
    if (core->coreId != "pcee2") {
        return true;
    }
    if (core->vk == nullptr) {
        return core->picturesShown.load() >= 1;
    }
    // On Vulkan the GS says when it has a picture (cores/patches/pcee2-has-picture.patch);
    // without that, about five seconds of frames.
    return core->pcee2HasPicture != nullptr ? core->picturesShown.load() >= 1 && core->pcee2HasPicture()
                                            : core->picturesShown.load() >= 300;
}

bool saveSram(Core* core) {
    void* data = core->retroGetMemoryData(RETRO_MEMORY_SAVE_RAM);
    size_t size = core->retroGetMemorySize(RETRO_MEMORY_SAVE_RAM);
    if (data == nullptr || size == 0) {
        return false;
    }
    FILE* file = fopen(core->sramPath.c_str(), "wb");
    if (file == nullptr) {
        LOGE("Could not write save: %s", core->sramPath.c_str());
        return false;
    }
    size_t written = fwrite(data, 1, size, file);
    fclose(file);
    return written == size;
}

void loadSram(Core* core) {
    void* data = core->retroGetMemoryData(RETRO_MEMORY_SAVE_RAM);
    size_t size = core->retroGetMemorySize(RETRO_MEMORY_SAVE_RAM);
    if (data == nullptr || size == 0) {
        return;
    }
    struct stat st {};
    if (stat(core->sramPath.c_str(), &st) != 0) {
        return;
    }
    FILE* file = fopen(core->sramPath.c_str(), "rb");
    if (file == nullptr) {
        return;
    }
    size_t read = fread(data, 1, size, file);
    fclose(file);
    if (read != size) {
        __android_log_print(ANDROID_LOG_WARN, LOG_TAG, "Save file is %zu of %zu bytes: %s", read, size,
                            core->sramPath.c_str());
    }
}

// ---- Crash report ----------------------------------------------------------
//
// A core that crashes takes the game process down with it. To make that
// diagnosable on a phone, the last log lines and the crash location are
// written to files/last_crash.txt, which the game list shows next time.

namespace crash {

constexpr int kLines = 160;
constexpr int kLineLength = 240;
char gLines[kLines][kLineLength];
std::atomic<unsigned> gNextLine{0};
char gPath[512];
char gContext[512];
char gFilesDir[512];
bool gInstalled = false;
struct sigaction gPrevious[NSIG];
const int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP, SIGSYS};
// The same lines in files/game_log.bin (a 4-byte count, then the ring), mapped so
// they survive a process the system kills outright, which no handler sees.
char* gMapped = nullptr;

void remember(const char* text) {
    if (text == nullptr || *text == '\0') {
        return;
    }
    unsigned number = gNextLine.fetch_add(1);
    unsigned slot = number % kLines;
    snprintf(gLines[slot], kLineLength, "%s", text);
    size_t length = strlen(gLines[slot]);
    while (length > 0 && (gLines[slot][length - 1] == '\n' || gLines[slot][length - 1] == '\r')) {
        gLines[slot][--length] = '\0';
    }
    if (gMapped != nullptr) {
        memcpy(gMapped + 4 + slot * kLineLength, gLines[slot], kLineLength);
        uint32_t count = number + 1;
        memcpy(gMapped, &count, 4);
    }
}


void mapLogFile(const std::string& filesDir) {
    std::string path = filesDir + "/game_log.bin";
    size_t size = 4 + static_cast<size_t>(kLines) * kLineLength;
    int fd = open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        return;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) == 0) {
        void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map != MAP_FAILED) {
            memset(map, 0, size);
            gMapped = static_cast<char*>(map);
        }
    }
    close(fd);
}

void writeText(int fd, const char* text) {
    size_t length = strlen(text);
    while (length > 0) {
        ssize_t written = write(fd, text, length);
        if (written <= 0) {
            return;
        }
        text += written;
        length -= static_cast<size_t>(written);
    }
}

void describeAddress(int fd, const char* label, uintptr_t address) {
    char line[512];
    Dl_info info{};
    if (address != 0 && dladdr(reinterpret_cast<void*>(address), &info) != 0 && info.dli_fname != nullptr) {
        const char* file = strrchr(info.dli_fname, '/');
        file = file == nullptr ? info.dli_fname : file + 1;
        uintptr_t base = reinterpret_cast<uintptr_t>(info.dli_fbase);
        if (info.dli_sname != nullptr) {
            snprintf(line, sizeof(line), "%s %s+0x%zx (%s+0x%zx)\n", label, file, static_cast<size_t>(address - base),
                     info.dli_sname, static_cast<size_t>(address - reinterpret_cast<uintptr_t>(info.dli_saddr)));
        } else {
            snprintf(line, sizeof(line), "%s %s+0x%zx\n", label, file, static_cast<size_t>(address - base));
        }
    } else {
        snprintf(line, sizeof(line), "%s 0x%zx\n", label, static_cast<size_t>(address));
    }
    writeText(fd, line);
}

struct Unwind {
    int fd;
    int frames;
};

_Unwind_Reason_Code unwindFrame(struct _Unwind_Context* context, void* arg) {
    auto* state = static_cast<Unwind*>(arg);
    uintptr_t pc = _Unwind_GetIP(context);
    if (pc == 0 || state->frames >= 24) {
        return _URC_END_OF_STACK;
    }
    char label[16];
    snprintf(label, sizeof(label), "  #%02d", state->frames++);
    describeAddress(state->fd, label, pc);
    return _URC_NO_REASON;
}

std::atomic<bool> gReported{false};
// A SIGSEGV handler a core installed over ours (see wrapForeignSegvHandler).
struct sigaction gForeignSegv;

uintptr_t parseHex(const char*& p) {
    uintptr_t value = 0;
    for (;; ++p) {
        char c = *p;
        int digit = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
        if (digit < 0) {
            return value;
        }
        value = value * 16 + static_cast<uintptr_t>(digit);
    }
}

// Writes the /proc/self/maps lines around a fault address (signal safe: no allocation).
void describeMapping(int fd, uintptr_t address) {
    int maps = open("/proc/self/maps", O_RDONLY);
    if (maps < 0) {
        return;
    }
    static char buffer[4096];
    static char line[512];
    static char previous[512];
    size_t used = 0;
    bool found = false;
    int after = 0;
    previous[0] = '\0';
    for (;;) {
        ssize_t count = read(maps, buffer + used, sizeof(buffer) - 1 - used);
        if (count <= 0 && used == 0) {
            break;
        }
        used += count > 0 ? static_cast<size_t>(count) : 0;
        buffer[used] = '\0';
        char* newline = strchr(buffer, '\n');
        if (newline == nullptr) {
            if (count <= 0 || used >= sizeof(buffer) - 1) {
                break;
            }
            continue;
        }
        size_t length = static_cast<size_t>(newline - buffer);
        size_t copy = length < sizeof(line) - 1 ? length : sizeof(line) - 1;
        memcpy(line, buffer, copy);
        line[copy] = '\0';
        memmove(buffer, newline + 1, used - length - 1);
        used -= length + 1;
        if (found) {
            writeText(fd, "  next ");
            writeText(fd, line);
            writeText(fd, "\n");
            if (++after >= 1) {
                break;
            }
            continue;
        }
        const char* p = line;
        uintptr_t start = parseHex(p);
        if (*p == '-') {
            ++p;
        }
        uintptr_t end = parseHex(p);
        if (address >= start && address < end) {
            found = true;
            if (previous[0] != '\0') {
                writeText(fd, "  prev ");
                writeText(fd, previous);
                writeText(fd, "\n");
            }
            writeText(fd, "  map  ");
            writeText(fd, line);
            writeText(fd, "\n");
        } else if (start > address) {
            writeText(fd, "  (no mapping)\n  prev ");
            writeText(fd, previous);
            writeText(fd, "\n  next ");
            writeText(fd, line);
            writeText(fd, "\n");
            break;
        }
        memcpy(previous, line, copy + 1);
    }
    close(maps);
}

void handler(int signal, siginfo_t* info, void* context) {
    // Only the first fault is reported; the abort that often follows would overwrite it.
    int fd = gReported.exchange(true) ? -1 : open(gPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        char line[768];
        snprintf(line, sizeof(line), "signal %d code %d fault addr %p\n%s\n", signal, info != nullptr ? info->si_code : 0,
                 info != nullptr ? info->si_addr : nullptr, gContext);
        writeText(fd, line);
#if defined(__aarch64__)
        auto* uc = static_cast<ucontext_t*>(context);
        describeAddress(fd, "pc", uc->uc_mcontext.pc);
        describeAddress(fd, "lr", uc->uc_mcontext.regs[30]);
#elif defined(__x86_64__)
        auto* uc = static_cast<ucontext_t*>(context);
        describeAddress(fd, "pc", static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]));
#else
        (void) context;
#endif
        if (signal == SIGSEGV || signal == SIGBUS) {
            writeText(fd, "memory:\n");
            describeMapping(fd, info != nullptr ? reinterpret_cast<uintptr_t>(info->si_addr) : 0);
            if (gForeignSegv.sa_sigaction != nullptr) {
                describeAddress(fd, "engine handler", reinterpret_cast<uintptr_t>(gForeignSegv.sa_sigaction));
            }
        }
        writeText(fd, "backtrace:\n");
        Unwind state{fd, 0};
        _Unwind_Backtrace(unwindFrame, &state);
        writeText(fd, "log:\n");
        unsigned next = gNextLine.load();
        unsigned first = next > kLines ? next - kLines : 0;
        for (unsigned i = first; i < next; ++i) {
            writeText(fd, gLines[i % kLines]);
            writeText(fd, "\n");
        }
        close(fd);
    }
    // Hand the signal to the previous handler (the system crash reporter).
    sigaction(signal, &gPrevious[signal], nullptr);
    if (signal == SIGABRT) {
        raise(signal);
    }
}

// Play! installs its own SIGSEGV handler on its emulation thread (for its memory
// protection) without passing faults on; for a fault it cannot use it resets SIGSEGV to
// the default and the process dies silently. Wrap whatever handler a core installed:
// the core's runs first, and if it gave up, the fault is reported like any other.
void foreignSegvWrapper(int signal, siginfo_t* info, void* context) {
    if ((gForeignSegv.sa_flags & SA_SIGINFO) != 0 && gForeignSegv.sa_sigaction != nullptr) {
        gForeignSegv.sa_sigaction(signal, info, context);
    } else if (gForeignSegv.sa_handler != SIG_DFL && gForeignSegv.sa_handler != SIG_IGN && gForeignSegv.sa_handler != nullptr) {
        gForeignSegv.sa_handler(signal);
    }
    struct sigaction now{};
    sigaction(SIGSEGV, nullptr, &now);
    if ((now.sa_flags & SA_SIGINFO) == 0 && now.sa_handler == SIG_DFL) {
        handler(signal, info, context);
    }
}

void wrapForeignSegvHandler() {
    if (!gInstalled) {
        return;
    }
    struct sigaction current{};
    if (sigaction(SIGSEGV, nullptr, &current) != 0) {
        return;
    }
    bool siginfo = (current.sa_flags & SA_SIGINFO) != 0;
    if (siginfo && (current.sa_sigaction == foreignSegvWrapper || current.sa_sigaction == handler)) {
        return;
    }
    if (!siginfo && (current.sa_handler == SIG_DFL || current.sa_handler == SIG_IGN)) {
        return;
    }
    gForeignSegv = current;
    struct sigaction wrapper{};
    wrapper.sa_sigaction = foreignSegvWrapper;
    wrapper.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&wrapper.sa_mask);
    sigaction(SIGSEGV, &wrapper, nullptr);
}

// The handler runs on its own stack so a stack overflow can still be reported.
void useAlternateStack() {
    static thread_local bool done = false;
    if (done) {
        return;
    }
    done = true;
    stack_t stack{};
    stack.ss_size = 64 * 1024;
    stack.ss_sp = malloc(stack.ss_size);
    if (stack.ss_sp != nullptr) {
        sigaltstack(&stack, nullptr);
    }
}

#ifdef __ANDROID__
// Cores also print to stdout/stderr, which Android drops; keep those lines too.
void captureStdio() {
    int fds[2];
    if (pipe(fds) != 0) {
        return;
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    dup2(fds[1], STDOUT_FILENO);
    dup2(fds[1], STDERR_FILENO);
    close(fds[1]);
    std::thread([fd = fds[0]]() {
        char buffer[1024];
        std::string pending;
        ssize_t count;
        while ((count = read(fd, buffer, sizeof(buffer))) > 0) {
            pending.append(buffer, static_cast<size_t>(count));
            size_t newline;
            while ((newline = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, newline);
                remember(line.c_str());
                __android_log_print(ANDROID_LOG_INFO, LOG_TAG, "%s", line.c_str());
                pending.erase(0, newline + 1);
            }
        }
    }).detach();
}
#endif

// Adds to the "core ..., rom ..." line of a crash report (e.g. the renderer in use).
void appendContext(const char* text) {
    size_t used = strlen(gContext);
    snprintf(gContext + used, sizeof(gContext) - used, "%s", text);
}

void install(const std::string& systemDir, const std::string& coreId, const std::string& romPath) {
    // The app's files folder: systemDir is <files>/system, or deeper for a core with a folder
    // of its own there (PS Vita: <files>/system/vita3k).
    std::string filesDir = systemDir;
    size_t files = filesDir.find("/files/system");
    if (files != std::string::npos) {
        filesDir.resize(files + 6);
    } else {
        size_t slash = filesDir.find_last_of('/');
        if (slash != std::string::npos) {
            filesDir.resize(slash);
        }
    }
    snprintf(gPath, sizeof(gPath), "%s/last_crash.txt", filesDir.c_str());
    snprintf(gFilesDir, sizeof(gFilesDir), "%s", filesDir.c_str());
    size_t nameStart = romPath.find_last_of('/');
    snprintf(gContext, sizeof(gContext), "core %s, rom %s", coreId.c_str(),
             nameStart == std::string::npos ? romPath.c_str() : romPath.c_str() + nameStart + 1);
    useAlternateStack();
    if (gInstalled) {
        return;
    }
    gInstalled = true;
    mapLogFile(filesDir);
#ifdef __ANDROID__
    captureStdio();
#else
    // Desktop JVMs use SIGSEGV themselves; the host test opts in explicitly.
    if (getenv("MINIGBA_CRASH_REPORT") == nullptr) {
        return;
    }
#endif
    struct sigaction action{};
    action.sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (int signal : kSignals) {
        sigaction(signal, &action, &gPrevious[signal]);
    }
}

}  // namespace crash

// ---- libretro callbacks ----------------------------------------------------

// The core's last error or warning line, shown with a load failure. Cores log from their
// own threads too, hence the lock.
std::string gLastCoreProblem;
std::mutex gLastCoreProblemMutex;

// PS Vita: the engine's whole log in files/engine_log.txt (a crash report carries its end),
// as its 160-line ring is soon past what led to a stuck screen.
FILE* gEngineLog = nullptr;
size_t gEngineLogBytes = 0;
std::mutex gEngineLogMutex;

void openEngineLog(const std::string& coreId) {
    std::lock_guard<std::mutex> lock(gEngineLogMutex);
    if (gEngineLog != nullptr) {
        fclose(gEngineLog);
        gEngineLog = nullptr;
    }
    gEngineLogBytes = 0;
    if (coreId != "vita3k" || crash::gFilesDir[0] == '\0') {
        return;
    }
    std::string path = std::string(crash::gFilesDir) + "/engine_log.txt";
    gEngineLog = fopen(path.c_str(), "w");
}

void RETRO_CALLCONV logCallback(enum retro_log_level level, const char* fmt, ...) {
    if (fmt == nullptr) {
        return;
    }
    int priority;
    switch (level) {
        case RETRO_LOG_DEBUG: priority = ANDROID_LOG_DEBUG; break;
        case RETRO_LOG_INFO: priority = ANDROID_LOG_INFO; break;
        case RETRO_LOG_WARN: priority = ANDROID_LOG_WARN; break;
        default: priority = ANDROID_LOG_ERROR; break;
    }
    char message[1024];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    // The Vita3K port traces every frame ("[TRACE n] retro_run.tick ..."): left out, or they
    // are all the ring and the log file would hold.
    if (strstr(message, "] retro_run.") != nullptr && strstr(message, "[TRACE ") != nullptr) {
        return;
    }
    crash::remember(message);
    {
        std::lock_guard<std::mutex> lock(gEngineLogMutex);
        if (gEngineLog != nullptr && gEngineLogBytes < (48u << 20)) {
            size_t length = strlen(message);
            fwrite(message, 1, length, gEngineLog);
            if (length == 0 || message[length - 1] != '\n') {
                fputc('\n', gEngineLog);
            }
            fflush(gEngineLog);
            gEngineLogBytes += length + 1;
        }
    }
    if (level >= RETRO_LOG_WARN) {
        // The last two warnings: the line naming the failure is often followed by a generic one.
        std::string line = message;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.pop_back();
        }
        std::lock_guard<std::mutex> lock(gLastCoreProblemMutex);
        size_t previous = gLastCoreProblem.rfind('\n');
        std::string last = previous == std::string::npos ? gLastCoreProblem : gLastCoreProblem.substr(previous + 1);
        gLastCoreProblem = last.empty() ? line : last + "\n" + line;
    }
    __android_log_print(priority, LOG_TAG, "%s", message);
}

// PSP system language, chosen per game ("Korean" unless the player picked another). Only
// changed before the game starts or on the emulation thread, which reads it.
std::string gPspLanguage = "Korean";

// ---- DOS (DOSBox Pure): the keyboard and mouse of the on-screen controls ----
// Keys reach the core two ways: the keyboard callback it registers (run on the emulation
// thread just before each frame) and the RETRO_DEVICE_KEYBOARD state it reads back, which
// must agree or the core lets go of keys it thinks are up. The mouse moves by deltas
// gathered between frames; its buttons are held bits.
namespace dos {
std::mutex mutex;
std::map<std::string, std::string> options;
std::string start;
retro_keyboard_event_t keyboardCallback = nullptr;
std::atomic<uint8_t> keys[RETROK_LAST];
struct KeyEvent {
    bool down;
    unsigned code;
    uint32_t character;
    uint16_t mods;
};
std::deque<KeyEvent> pending;
std::atomic<int> mouseDx{0};
std::atomic<int> mouseDy{0};
std::atomic<int> mouseButtons{0};
int frameDx = 0;
int frameDy = 0;

bool held(unsigned code) {
    return code < RETROK_LAST && keys[code].load() != 0;
}

uint16_t modifiers() {
    uint16_t mods = 0;
    if (held(RETROK_LSHIFT) || held(RETROK_RSHIFT)) mods |= RETROKMOD_SHIFT;
    if (held(RETROK_LCTRL) || held(RETROK_RCTRL)) mods |= RETROKMOD_CTRL;
    if (held(RETROK_LALT) || held(RETROK_RALT)) mods |= RETROKMOD_ALT;
    return mods;
}

void key(unsigned code, bool down, uint32_t character) {
    if (code == 0 || code >= RETROK_LAST) return;
    keys[code].store(down ? 1 : 0);
    // Cores that only read the key state (MAME's menu key) take no events.
    if (keyboardCallback == nullptr) return;
    std::lock_guard<std::mutex> lock(mutex);
    pending.push_back({down, code, character, modifiers()});
}

// Emulation thread, before retro_run.
void deliver() {
    std::deque<KeyEvent> events;
    {
        std::lock_guard<std::mutex> lock(mutex);
        events.swap(pending);
    }
    if (keyboardCallback == nullptr) return;
    for (const KeyEvent& e : events) {
        keyboardCallback(e.down, e.code, e.character, e.mods);
    }
}

void poll() {
    int dx = mouseDx.exchange(0);
    int dy = mouseDy.exchange(0);
    frameDx = dx < -32767 ? -32767 : dx > 32767 ? 32767 : dx;
    frameDy = dy < -32767 ? -32767 : dy > 32767 ? 32767 : dy;
}

void reset() {
    keyboardCallback = nullptr;
    for (auto& k : keys) k.store(0);
    std::lock_guard<std::mutex> lock(mutex);
    pending.clear();
    mouseDx.store(0);
    mouseDy.store(0);
    mouseButtons.store(0);
    frameDx = frameDy = 0;
}

const char* option(const char* key) {
    std::lock_guard<std::mutex> lock(mutex);
    auto it = options.find(key);
    return it == options.end() ? nullptr : it->second.c_str();
}
}  // namespace dos
// PSP rendering scale per game (1x, 2x, 3x the PSP's 480x272), set before the game starts.
std::atomic<int> gPspScale{2};
// VMU 화면: VMU beeps through the game's sound (0.0.367).
std::atomic<bool> gVmuSound{false};

// 건슈팅 (0.0.373): a light gun the touch screen aims. Java says where it is plugged in
// (port, and the port's device; 0 leaves the port as it is), whether it took the pad's place
// there (then START, SELECT/COIN and the D-pad of the keypad reach the gun's own), and where
// it points (-0x7fff..0x7fff over the picture, as libretro's light gun screen coordinates).
namespace gun {
std::atomic<bool> on{false};
std::atomic<int> port{0};
std::atomic<unsigned> device{0};
std::atomic<bool> replacesPad{false};
std::atomic<int> x{0};
std::atomic<int> y{0};
std::atomic<bool> aimed{false};
// 보정 쏘기 (0.0.384): Time Crisis games (and a few more GunCon 2 ones) calibrate on a shot
// that sees the trigger at the aim and then, during the black frame they draw, the gun's
// "no light" (0, 0). PCSX2 does that with its Calibration Shot bind, which the libretro core
// leaves unbound; the bridge plays the same sequence out instead: the trigger at the aim for
// kCalibAim frames, then an off-screen shot (the core reports (0, 0) with the trigger) for
// kCalibDark frames, as PCSX2's own 12 / 5 reports.
constexpr int kCalibAim = 7;
constexpr int kCalibDark = 5;
int calibLeft = 0;    // frames of the sequence still to run (emulation thread)
bool calibHeld = false;
// (0.0.387) 2P 총: a second gun on its own port, its buttons from 2P's input (player 1 here).
std::atomic<bool> on2{false};
std::atomic<int> port2{1};
std::atomic<unsigned> device2{0};
std::atomic<int> x2{0};
std::atomic<int> y2{0};
std::atomic<bool> aimed2{false};
int calibLeft2 = 0;
bool calibHeld2 = false;
}  // namespace gun
// PSP 텍스처 다듬기 (0.0.367), per game, as indices into the values below: texture shader,
// upscale level, upscale type, deposterize, texture filter, smart 2D filter, anisotropic.
// 0 everywhere is PPSSPP's own default.
std::atomic<int> gPspTexture[7] = {};
// "와이파이 멀티": PSP ad-hoc over the LAN. 0 off, 1 host (runs the built-in PRO ad-hoc
// server), 2 guest; gPspAdhocServer is the server's address (the host's own LAN address
// when hosting, so peers learn a reachable address). Set before the game starts.
std::atomic<int> gPspAdhocMode{0};
// "DS 통신": 0 off, 1 local host, 2 local guest, 3 Wiimmfi, 4 Kaeru WFC (internet). The local
// modes run the relay in dsnet.cpp; the internet ones point the emulated access point's DNS at
// the replacement Nintendo Wi-Fi Connection server.
std::atomic<int> gDsNetMode{0};
std::string gPspAdhocServer = "127.0.0.1";
// "속도 우선" per game (PSP, PS2 on PCSX2): speed hacks that can drop some effects.
std::atomic<bool> gSpeedFirst{false};
// "속도 우선 · 강하게" (PS2 only): the EE down to 60% with moderate cycle skipping.
std::atomic<bool> gSpeedFirstStrong{false};
// "속도 우선 · 그림만 가볍게" (PS2): only the drawing side, the EE left at full speed.
std::atomic<bool> gSpeedFirstLight{false};
// "전원 모드" per game: 0 성능 (fast cores and performance hints), 1 균형 (the system picks
// clocks and cores), 2 절전 (as 균형, and every other software-drawn picture is left out;
// PPSSPP's own frame skipping is not used, as it halves the speed under the bridge's pacing).
std::atomic<int> gPowerMode{0};
// For the next game created: no automatic quick save (Core::noAutoState).
std::atomic<bool> gNoAutoState{false};
// Wii U (Cemu): where the TV and GamePad pictures go in the output, as fractions of it
// (x, y, width, height; a zero width hides one), and whether the output is two TV heights
// tall (portrait, the screens one above the other). Kept for the next game and applied to
// the running one at once.
std::mutex gWiiuLayoutMutex;
// 3DS screen layout of Mini Emulator's own (0.0.352): "W,H,top l,t,r,b,bottom l,t,r,b" in
// pixels of the view the frame is shown in (empty: the engine's stacked / side layouts),
// and the ⇅ swap. Read as core options; a change is passed on at once.
std::mutex gN3dsLayoutMutex;
std::string gN3dsLayoutSpec;
std::atomic<bool> gN3dsSwap{false};
int gWiiuStack = 1;
float gWiiuTv[4] = {0.0f, 0.0f, 1.0f, 1.0f};
float gWiiuPad[4] = {0.70f, 0.0f, 0.30f, 0.30f};
// Internal resolution option value ("0.5x", "0.75x", "native", "1.5x").
std::string gWiiuResolution = "native";
// DS microphone (melonDS DS): what the emulated mic hears (0 the phone's mic, 1 the
// built-in blowing sound, 2 silence) and how its button (L3) works (0 hold, 1 toggle,
// 2 always on). Read as core options; a change is passed on at once.
std::atomic<int> gDsMicInput{0};
std::atomic<int> gDsMicButton{0};
// PSP, Dreamcast and PS2 (PCSX2) draw with Vulkan where the device has it, unless Java
// turned it off for the core (after a crash on it).
std::atomic<bool> gVulkanAllowed{true};

std::atomic<bool> gCitraVulkan{false};
// Vulkan only: build new shaders in the background (true) or wait for them (0.0.355).
std::atomic<bool> gCitraAsync{true};
// PS2 (PCSX2): the widescreen and no-interlacing patches of resources/patches.zip (0.0.364).
std::atomic<bool> gPs2Widescreen{false};
std::atomic<bool> gPs2NoInterlacing{false};
bool vulkanFor(const std::string& coreId) {
    // Cemu has no OpenGL ES renderer, so it takes Vulkan whatever the setting.
    if (coreId == "cemu") return vkhw::available();
    // Vita3K's libretro port draws with Vulkan (its OpenGL path wants desktop GL).
    if (coreId == "vita3k") return vkhw::available();
    // 3DS: Vulkan only when the game is set to it (experimental, 0.0.347).
    if (coreId == "citra") return gCitraVulkan.load() && gVulkanAllowed.load() && vkhw::available();
    return (coreId == "ppsspp" || coreId == "flycast" || coreId == "pcee2" || coreId == "swanstation") && gVulkanAllowed.load() && vkhw::available();
}
// Set when an option changed while the game runs; the core asks for it every frame.
std::atomic<bool> gVariablesUpdated{false};
// Options the app sets by name, answered before anything else (FBNeo's .ini cheats, which
// the core lists as options "fbneo-cheat-..."). Kept across games; set before a game starts.
std::mutex gOptionOverridesMutex;
std::unordered_map<std::string, std::string> gOptionOverrides;
// DS screen layout: 0 stacked 4 rows apart (portrait), 1 stacked and touching
// (landscape), 2 side by side (landscape with a physical controller, no touch buttons).
std::atomic<int> gNdsLayout{0};
// 3DS rendering scale (1-3) for the next game created; Citra sizes its buffers when the
// game starts, so a change takes a restart.
std::atomic<int> gN3dsScale{1};
// WonderSwan games made to be held upright: the core turns the picture (and the pad) for
// them. Set per game before it starts.
std::atomic<bool> gWsTall{false};
// Vertical arcade games (FBNeo / MAME ask the frontend to turn the picture with
// SET_ROTATION): 0 upright as the cabinet showed it, 1 as the core draws it (on its side),
// 2 upright the other way round. The rotation itself is done on the copied frame.
std::atomic<int> gRotationMode{0};

// The turn a frame needs (counter-clockwise quarters), from the core's request and the
// player's choice.
int frameTurn(Core* core) {
    int requested = core->requestedRotation.load();
    if (requested <= 0) {
        return 0;
    }
    int mode = gRotationMode.load();
    return mode == 1 ? 0 : (requested + (mode == 2 ? 2 : 0)) & 3;
}
// 연사: these button bits are let through only on the "on" frames, `rate` presses a second.
std::atomic<int> gTurboMask{0};
std::atomic<bool> gFixedTurbo{true};
std::atomic<int> gTurboRate{12};
// N64 games built from small 2D tiles that GLideN64 leaves thin black lines between when
// it draws them above native resolution (StarCraft 64); they run at the N64's own
// 320x240, with texture reads kept inside each tile. Set from the ROM header before the game starts.
std::atomic<bool> gN64NativeTiles{false};
// N64 rendering scale for the next game created: 1 = the console's 320x240, 2 = 640x480.
std::atomic<int> gN64Scale{2};

// The internal name in an N64 ROM header (0x20, 20 bytes), whatever byte order the dump
// uses: .z64 big-endian, .v64 byte-swapped, .n64 word-swapped.
std::string n64RomName(const std::string& path) {
    unsigned char h[0x40];
    FILE* f = fopen(path.c_str(), "rb");
    if (f == nullptr) return "";
    size_t got = fread(h, 1, sizeof h, f);
    fclose(f);
    if (got != sizeof h) return "";
    if (h[0] == 0x37 && h[1] == 0x80) {
        for (size_t i = 0; i < sizeof h; i += 2) std::swap(h[i], h[i + 1]);
    } else if (h[0] == 0x40 && h[1] == 0x12) {
        for (size_t i = 0; i < sizeof h; i += 4) {
            std::swap(h[i], h[i + 3]);
            std::swap(h[i + 1], h[i + 2]);
        }
    } else if (h[0] != 0x80 || h[1] != 0x37) {
        return "";
    }
    return std::string(reinterpret_cast<char*>(h + 0x20), 20);
}
// Dolphin's port 1 device for Wii games: remote + nunchuk (3<<8 | joypad), remote held
// sideways (2<<8) or classic controller (4<<8). Set per game before it starts.
std::atomic<int> gWiiDevice{(3 << 8) | RETRO_DEVICE_JOYPAD};
// 멀티탭 for the next game and the running one: 0 off, 1 on (Super Famicom, PS1),
// 2 Sega Team Player, 3 EA 4-Way Play (Mega Drive).
std::atomic<int> gMultitap{0};
// WiiLink WFC for the next game: Dolphin's internal cheats on (the app puts WiiLink's code
// in the game's settings file).
std::atomic<bool> gWiiLink{false};
// GameCube / Wii resolution (1-3) and picture shape (0 the game's, 1 4:3, 2 stretched 16:9,
// 3 widescreen hack) for the next game.
std::atomic<int> gDolphinScale{1};
// 새턴 호환 설정 (0.0.403), per game: SH-2 interpreter, the engine's own BIOS, polygon mode.
std::atomic<bool> gSsInterpreter{false};
std::atomic<bool> gSsHleBios{false};
std::atomic<int> gSsPolygon{0};
std::atomic<bool> gWiiPointerStick{false};
std::atomic<int> gDolphinAspect{0};

// Disk swapping (libretro disk control): the app asks for the next disk; the emulation
// thread opens the drive, moves to it and closes it between frames.
namespace disk {
retro_disk_control_callback callbacks{};
bool available = false;
std::atomic<int> nextRequested{0};
std::atomic<int> index{0};
std::atomic<int> count{0};
// A disk asked for by number (-1 none): from the game menu, or the disk the game was left on
// (set before the game starts, taken at its first frame, before its scene is restored).
std::atomic<int> target{-1};
std::atomic<int> initial{-1};
// The game menu asked for that disk: put it in even when the core says it is the current one
// (PC-98 has two drives; NP2kai's count follows one, and a disk can be put back in).
std::atomic<bool> force{false};

void reset() {
    callbacks = retro_disk_control_callback{};
    available = false;
    nextRequested.store(0);
    index.store(0);
    count.store(0);
    target.store(initial.exchange(-1));
}

// Emulation thread, before retro_run.
void tick() {
    if (!available || callbacks.get_num_images == nullptr || callbacks.get_image_index == nullptr) return;
    unsigned n = callbacks.get_num_images();
    int wanted = target.exchange(-1);
    bool again = force.exchange(false) && wanted >= 0;
    if (nextRequested.exchange(0) != 0 && n > 1) {
        wanted = static_cast<int>((callbacks.get_image_index() + 1) % n);
    }
    if (wanted >= 0 && static_cast<unsigned>(wanted) < n && (again || static_cast<unsigned>(wanted) != callbacks.get_image_index()) &&
        callbacks.set_eject_state != nullptr && callbacks.set_image_index != nullptr) {
        callbacks.set_eject_state(true);
        callbacks.set_image_index(static_cast<unsigned>(wanted));
        callbacks.set_eject_state(false);
    }
    count.store(static_cast<int>(n));
    index.store(static_cast<int>(callbacks.get_image_index()));
}
}  // namespace disk

// Core options the app pins regardless of what the core reports as default.
namespace motion {
extern std::atomic<bool> enabled;
}

void applyWiiuLayout(Core* core) {
    if (core == nullptr || core->cemuSetLayout == nullptr) return;
    std::lock_guard<std::mutex> lock(gWiiuLayoutMutex);
    core->cemuSetLayout(1, gWiiuStack, gWiiuTv, gWiiuPad);
}

const char* fixedVariable(const char* key) {
    // 건슈팅 (0.0.373): the cores read the light gun (not a touchscreen or mouse mode), and
    // the app draws the crosshair itself.
    if (gun::on.load()) {
        if (strcmp(key, "fceumm_zapper_mode") == 0) return "clightgun";
        if (strcmp(key, "fceumm_show_crosshair") == 0) return "disabled";
        if (strcmp(key, "snes9x_lightgun_mode") == 0) return "Lightgun";
        if (strcmp(key, "genesis_plus_gx_gun_input") == 0) return "lightgun";
        if (strcmp(key, "genesis_plus_gx_gun_cursor") == 0) return "disabled";
        if (strcmp(key, "pcsx2_lightgun") == 0) return gun::on2.load() ? "both" : "usb1";
        if (strcmp(key, "mame2003-plus_xy_device") == 0) return "lightgun";
        if (strcmp(key, "mame2003-plus_crosshair_enabled") == 0) return "disabled";
        if (strcmp(key, "fbneo-lightgun-crosshair-emulation") == 0) return "always hide";
        // (0.0.378) SwanStation drew its own white crosshair beside the app's.
        if (strcmp(key, "swanstation_Controller_ShowCrosshair") == 0) return "false";
        if (strcmp(key, "pcsx_rearmed_crosshair1") == 0) return "disabled";
        if (strcmp(key, "pcsx_rearmed_crosshair2") == 0) return "disabled";
        if (strcmp(key, "reicast_lightgun1_crosshair") == 0) return "disabled";
    }
    if (strncmp(key, "dosbox_pure_", 12) == 0) {
        return dos::option(key);
    }
    // MSX (blueMSX): the machine type the player picked, through the same option store.
    if (strncmp(key, "bluemsx_", 8) == 0) {
        return dos::option(key);
    }
    // FBNeo IPS patches (아케이드 한글패치): every patch the game has in <system>/fbneo/ips/<set>
    // on or off together, as the app set it for this game.
    if (strncmp(key, "fbneo-ips-", 10) == 0) {
        return dos::option("fbneo-ips");
    }
    // PS Vita (Vita3K): renderer, resolution and the rest, set by the app per game.
    if (strncmp(key, "vita3k_", 7) == 0) {
        return dos::option(key);
    }
    // Wii U (Cemu): Vulkan; the app places both screens itself (the layout patch), so the
    // core's own layout is one that draws both and its switching combination is off.
    if (strcmp(key, "cemu_gpu_api") == 0) return "Vulkan";
    if (strcmp(key, "cemu_gamepad_motion") == 0) return motion::enabled.load() ? "enabled" : "disabled";
    if (strcmp(key, "cemu_number_of_screen_layouts") == 0) return "1";
    if (strcmp(key, "cemu_screen_layout1") == 0) return "Picture in Picture";
    if (strcmp(key, "cemu_next_screen_layout_button") == 0) return "Disabled";
    if (strcmp(key, "cemu_drc_position") == 0) return "normal";
    if (strcmp(key, "cemu_async_shader_compile") == 0) return "enabled";
    if (strcmp(key, "cemu_show_game_fps") == 0) return "disabled";
    if (strcmp(key, "cemu_internal_resolution") == 0) {
        static std::string value;
        std::lock_guard<std::mutex> lock(gWiiuLayoutMutex);
        value = gWiiuResolution;
        return value.c_str();
    }
    // PS1 멀티탭 in the first port: players 1-4 are its four pads.
    if (strcmp(key, "dolphin_cheats_enabled") == 0) return gWiiLink.load() ? "enabled" : "disabled";
    if (strcmp(key, "pcsx_rearmed_multitap") == 0) return gMultitap.load() == 1 ? "port 1" : "disabled";
    if (strcmp(key, "swanstation_ControllerPorts_MultitapMode") == 0) return gMultitap.load() == 1 ? "Port1Only" : "Disabled";
    if (strcmp(key, "mgba_use_bios") == 0) return "ON";
    if (strcmp(key, "mgba_skip_bios") == 0) return "OFF";
    if (strcmp(key, "mgba_idle_optimization") == 0) return "Remove Known";
    // 절전 already skips every other picture in the bridge; the core draws them all.
    if (strcmp(key, "mgba_frameskip") == 0) return "disabled";
    // The Famicom pad's TA/TB buttons are FCEUmm's turbo A/B (the X/Y inputs).
    // (0.0.365: the app fires them at the 연사 speed instead; the core's own turbo is off.)
    if (strcmp(key, "fceumm_turbo_enable") == 0) return "None";
    // PSP: Vulkan where available, else OpenGL ES; render at the scale picked per game (2x by default).
    if (strcmp(key, "ppsspp_backend") == 0) return vulkanFor("ppsspp") ? "vulkan" : "opengl";
    if (strcmp(key, "ppsspp_internal_resolution") == 0) {
        int scale = gPspScale.load();
        return scale == 1 ? "480x272" : scale == 3 ? "1440x816" : "960x544";
    }
    // PSP system language, Korean by default: Korean games (and Korean patches) pick their
    // text and the kr0.pgf system font from it. Games without Korean that still follow it
    // (Call of Duty: Roads to Victory's name keyboard) are set to English per game.
    if (strcmp(key, "ppsspp_language") == 0) return gPspLanguage.c_str();
    // PSP ad-hoc multiplayer over the LAN ("와이파이 멀티").
    if (strcmp(key, "ppsspp_enable_wlan") == 0) return gPspAdhocMode.load() != 0 ? "enabled" : "disabled";
    if (strcmp(key, "ppsspp_enable_builtin_pro_ad_hoc_server") == 0) return gPspAdhocMode.load() == 1 ? "enabled" : "disabled";
    if (strcmp(key, "ppsspp_change_pro_ad_hoc_server_address") == 0) return gPspAdhocServer.c_str();
    if (strcmp(key, "ppsspp_enable_upnp") == 0) return "disabled";
    if (strcmp(key, "ppsspp_port_offset") == 0) return "0";
    if (strncmp(key, "ppsspp_texture_", 15) == 0 || strcmp(key, "ppsspp_smart_2d_texture_filtering") == 0) {
        static const char* const kShader[] = {"disabled", "2xBRZ", "4xBRZ", "MMPX"};
        static const char* const kLevel[] = {"disabled", "2x", "3x", "4x", "5x"};
        static const char* const kType[] = {"xbrz", "hybrid", "bicubic", "hybrid_bicubic"};
        static const char* const kFilter[] = {"Auto", "Nearest", "Linear", "Auto max quality"};
        static const char* const kAniso[] = {"16x", "disabled", "2x", "4x", "8x"};
        auto pick = [](int slot, const char* const* names, int count) {
            int i = gPspTexture[slot].load();
            return names[i >= 0 && i < count ? i : 0];
        };
        bool speed = gSpeedFirst.load();
        if (strcmp(key, "ppsspp_texture_shader") == 0) return pick(0, kShader, 4);
        // 속도 우선 leaves out the CPU upscaling and the anisotropic filtering.
        if (strcmp(key, "ppsspp_texture_scaling_level") == 0) return speed ? "disabled" : pick(1, kLevel, 5);
        if (strcmp(key, "ppsspp_texture_scaling_type") == 0) return pick(2, kType, 4);
        if (strcmp(key, "ppsspp_texture_deposterize") == 0) return gPspTexture[3].load() == 1 ? "enabled" : "disabled";
        if (strcmp(key, "ppsspp_texture_filtering") == 0) return pick(4, kFilter, 4);
        if (strcmp(key, "ppsspp_smart_2d_texture_filtering") == 0) return gPspTexture[5].load() == 1 ? "enabled" : "disabled";
        if (strcmp(key, "ppsspp_texture_anisotropic_filtering") == 0) return speed ? "disabled" : pick(6, kAniso, 5);
    }
    if (gSpeedFirst.load()) {
        // PSP: no GPU readbacks. No frame skipping: the core's
        // skipping fought the bridge's pacing and held Monster Hunter at exactly half speed.
        if (strcmp(key, "ppsspp_skip_gpu_readbacks") == 0) return "enabled";
        // Effects (blur, bloom; heavy in Monster Hunter) at a lower resolution. (PPSSPP 2.0 dropped the
        // lazy texture caching and spline quality options that were set here too.)
        if (strcmp(key, "ppsspp_lower_resolution_for_effects") == 0) return "Balanced";
        // (No anisotropic filtering, 16x by default: answered with PSP 텍스처 다듬기 above.)
        // PS2: the EE at 75% with mild cycle skipping (not in 그림만 가볍게), the cheapest
        // blending, and GPU read-backs that don't wait (0.0.288): accurate ones stall the
        // whole pipeline on a phone's tiler GPU, at the cost of effects (and the quick save's
        // picture) using the frame before.
        bool strong = gSpeedFirstStrong.load();
        if (!gSpeedFirstLight.load()) {
            if (strcmp(key, "pcsx2_ee_cycle_rate") == 0) return strong ? "-2" : "-1";
            if (strcmp(key, "pcsx2_ee_cycle_skip") == 0) return strong ? "2" : "1";
        }
        if (strcmp(key, "pcsx2_blending_accuracy") == 0) return "minimum";
        if (strcmp(key, "pcsx2_hw_download_mode") == 0) return "unsynchronized";
        // No dithering or hardware mipmapping (anisotropic filtering is already off).
        if (strcmp(key, "pcsx2_dithering") == 0) return "0";
        if (strcmp(key, "pcsx2_mipmapping") == 0) return "disabled";
        // N64 (GLideN64): no copying the frame and depth buffers back to the console's
        // memory (Async and Software by default; a few effects such as in-game photos or
        // pictures in pictures need them), and repeated frames not drawn again.
        if (strcmp(key, "mupen64plus-EnableCopyColorToRDRAM") == 0) return "Off";
        if (strcmp(key, "mupen64plus-EnableCopyDepthToRDRAM") == 0) return "Off";
        if (strcmp(key, "mupen64plus-FrameDuping") == 0) return "True";
        // GameCube / Wii: the console's CPU at 80%, the cheapest texture cache checks and
        // no waiting for the disc drive.
        if (strcmp(key, "dolphin_cpu_clock_rate") == 0) return "0.80";
        if (strcmp(key, "dolphin_texture_cache_accuracy") == 0) return "128";
        if (strcmp(key, "dolphin_fast_disc_speed") == 0) return "enabled";
        // Dreamcast / Naomi: no audio DSP (reverb and echo; on by default), and frames
        // skipped only while the game runs late (threaded rendering is on).
        if (strcmp(key, "reicast_enable_dsp") == 0) return "disabled";
        if (strcmp(key, "reicast_auto_skip_frame") == 0) return "some";
    }
    // PS2: VU1 on a thread of its own (the core's default, stated so it stays that way).
    if (strcmp(key, "pcsx2_mtvu") == 0) return "enabled";
    if (strcmp(key, "pcsx2_widescreen_patches") == 0) return gPs2Widescreen.load() ? "enabled" : "disabled";
    if (strcmp(key, "pcsx2_no_interlacing_patches") == 0) return gPs2NoInterlacing.load() ? "enabled" : "disabled";
    // PS2: native resolution; Play! is heavy enough on phones as it is.
    if (strcmp(key, "play_res_multi") == 0) return "1x";
    // "Fit Screen" letterboxes games whose picture is smaller than the output (GTA San
    // Andreas showed in a box); fill the 4:3 output instead.
    if (strcmp(key, "play_presentation_mode") == 0) return "Fill Screen";
    // PCSX2 skips presenting frames the GS did not redraw (a 30 fps game such as GTA San
    // Andreas) and runs that time as extra emulated frames inside one retro_run, counting on
    // the frontend blocking on audio to hold the speed. Audio here does not block, so the
    // game ran up to twice as fast; present every frame and let the bridge pace them.
    if (strcmp(key, "pcsx2_skip_duplicate_frames") == 0) return "disabled";
    // DS: both screens stacked (4 rows apart in portrait, touching in landscape) or side
    // by side, touched with a finger (no cursor drawn).
    if (strcmp(key, "melonds_number_of_screen_layouts") == 0) return "1";
    if (strcmp(key, "melonds_screen_layout1") == 0) return gNdsLayout.load() == 2 ? "left-right" : "top-bottom";
    if (strcmp(key, "melonds_screen_gap") == 0) return gNdsLayout.load() == 0 ? "4" : "0";
    if (strcmp(key, "melonds_touch_mode") == 0) return "touch";
    // The app shows its own "듣는 중" badge.
    if (strcmp(key, "melonds_show_mic_state") == 0) return "disabled";
    if (strcmp(key, "melonds_mic_input") == 0) {
        int input = gDsMicInput.load();
        return input == 1 ? "blow" : input == 2 ? "silence" : "microphone";
    }
    if (strcmp(key, "melonds_mic_input_active") == 0) {
        int button = gDsMicButton.load();
        return button == 1 ? "toggle" : button == 2 ? "always" : "hold";
    }
    // 3DS (Citra): OpenGL ES with hardware shaders, both screens stacked or side by side
    // (the same choice as the DS), touched with a finger (no pointer drawn, the right
    // stick is only the C stick), saves under <save dir>/Citra/, Korean system language.
    if (strcmp(key, "citra_resolution_factor") == 0) {
        int scale = gN3dsScale.load();
        return scale >= 3 ? "3x" : scale == 2 ? "2x" : "1x (Native)";
    }
    if (strcmp(key, "citra_layout_option") == 0) {
        // As the DS: stacked (portrait, and landscape with touch buttons), side by side in
        // landscape with a controller.
        return gNdsLayout.load() == 2 ? "Side by Side" : "Default Top-Bottom Screen";
    }
    if (strcmp(key, "citra_swap_screen") == 0) return gN3dsSwap.load() ? "Bottom" : "Top";
    if (strcmp(key, "citra_mini_layout") == 0) {
        static std::string value;
        std::lock_guard<std::mutex> lock(gN3dsLayoutMutex);
        value = gN3dsLayoutSpec;
        return value.c_str();
    }
    if (strcmp(key, "citra_graphics_api") == 0) return vulkanFor("citra") ? "Vulkan" : "OpenGL";
    if (strcmp(key, "citra_async_shader_compilation") == 0) return vulkanFor("citra") && gCitraAsync.load() ? "enabled" : "disabled";
    if (strcmp(key, "citra_use_hw_shaders") == 0) return "enabled";
    if (strcmp(key, "citra_use_shader_jit") == 0) return "enabled";
    if (strcmp(key, "citra_use_hw_shader_cache") == 0) return "enabled";
    if (strcmp(key, "citra_touch_touchscreen") == 0) return "enabled";
    if (strcmp(key, "citra_mouse_touchscreen") == 0) return "disabled";
    if (strcmp(key, "citra_render_touchscreen") == 0) return "disabled";
    if (strcmp(key, "citra_analog_function") == 0) return "C-Stick";
    if (strcmp(key, "citra_use_libretro_save_path") == 0) return "LibRetro Default";
    if (strcmp(key, "citra_use_virtual_sd") == 0) return "enabled";
    if (strcmp(key, "citra_is_new_3ds") == 0) return "Old 3DS";
    if (strcmp(key, "citra_language") == 0) return "Korean";
    if (strcmp(key, "citra_dump_textures") == 0) return "disabled";
    if (strcmp(key, "citra_custom_textures") == 0) return "disabled";
    // Nintendo 64: GLideN64 on OpenGL ES at 640x480 with the HLE RSP and the dynarec, and
    // the C buttons as buttons of their own (A=B, B=Y, C-up/down/left/right = X/A/L/R,
    // Z=L2, R=R2, L=SELECT), which the touch pad and controllers press directly.
    if (strcmp(key, "mupen64plus-rdp-plugin") == 0) return "gliden64";
    if (strcmp(key, "mupen64plus-rsp-plugin") == 0) return "hle";
    if (strcmp(key, "mupen64plus-cpucore") == 0) return "dynamic_recompiler";
    if (strcmp(key, "mupen64plus-43screensize") == 0) return gN64NativeTiles.load() || gN64Scale.load() == 1 ? "320x240" : "640x480";
    if (strcmp(key, "mupen64plus-alt-map") == 0) return "True";
    // Continuous coordinates between 2D rectangles keeps most upscaled 2D seamless.
    if (strcmp(key, "mupen64plus-CorrectTexrectCoords") == 0) return gN64NativeTiles.load() ? "Force" : "Auto";
    if (strcmp(key, "mupen64plus-EnableNativeResTexrects") == 0) return gN64NativeTiles.load() ? "Optimized" : "Disabled";
    if (strcmp(key, "mupen64plus-EnableTexCoordBounds") == 0) return gN64NativeTiles.load() ? "True" : "False";
    // Dreamcast: the real BIOS (system/dc/dc_boot.bin) when the player added one, otherwise
    // Flycast's own high-level BIOS, which runs most games.
    if (strcmp(key, "reicast_hle_bios") == 0) {
        struct stat st {};
        Core* core = gCore;
        bool bios = core != nullptr && stat((core->systemDir + "/dc/dc_boot.bin").c_str(), &st) == 0;
        return bios ? "disabled" : "enabled";
    }
    // Naomi / Atomiswave: the TEST and SERVICE keys (L3 / R3) reach the board, so the
    // arcade test menu (free play, difficulty) can be used from the touch buttons.
    if (strcmp(key, "reicast_allow_service_buttons") == 0) return "enabled";
    // VMU 화면 (0.0.367): the app draws VMU A1's screen itself, so Flycast keeps it off the
    // picture and colours it black where the LCD is clear and blue where a dot is lit; the
    // app reads which is which.
    if (strcmp(key, "reicast_vmu1_screen_display") == 0) return "disabled";
    if (strcmp(key, "reicast_vmu1_pixel_on_color") == 0) return "BLACK 02";
    if (strcmp(key, "reicast_vmu1_pixel_off_color") == 0) return "BLUE 03";
    if (strcmp(key, "reicast_vmu_sound") == 0) return gVmuSound.load() ? "enabled" : "disabled";
    if (strcmp(key, "melonds_show_cursor") == 0) return "disabled";
    // DS online play through a replacement Nintendo Wi-Fi Connection server.
    if (strcmp(key, "melonds_network_mode") == 0) return "indirect";
    if (strcmp(key, "melonds_firmware_wfc_dns") == 0) {
        int mode = gDsNetMode.load();
        return mode == 3 ? "95.217.77.181" : mode == 4 ? "178.62.43.212" : "0.0.0.0";
    }
    // WonderSwan: upright or sideways as the player chose for the game; the pad follows.
    if (strcmp(key, "wswan_rotate_display") == 0) return gWsTall.load() ? "portrait" : "landscape";
    if (strcmp(key, "wswan_rotate_keymap") == 0) return "auto";
    // Mega CD / 32X: the six-button pad the touch layout shows (A B C / X Y Z, MODE).
    if (strcmp(key, "picodrive_input1") == 0) return "6 button pad";
    // Saturn: the real BIOS (the app asks for one), native resolution and the dynarec.
    if (strcmp(key, "yabasanshiro_force_hle_bios") == 0) return gSsHleBios.load() ? "enabled" : "disabled";
    if (strcmp(key, "yabasanshiro_polygon_mode") == 0) {
        int mode = gSsPolygon.load();
        return mode == 1 ? "gpu_tesselation" : mode == 2 ? "cpu_tesselation" : "perspective_correction";
    }
    // GameCube / Wii: hardware renderer at native resolution; shaders compiled in the
    // background (a missing effect for a moment instead of a stutter); the Wii remote's
    // pointer follows a finger on the screen; no on-screen messages.
    if (strcmp(key, "dolphin_renderer") == 0) return "Hardware";
    // 게임큐브 LAN 대전: the broadband adapter in TAP server mode, talking to the app's relay.
    if (strcmp(key, "dolphin_gc_sp1") == 0 && gclan::mode() != 0) return "11";
    // Resolution (1-3x of 640x528) and picture shape, per game.
    if (strcmp(key, "dolphin_efb_scale") == 0) {
        static const char* scales[] = {"1", "2", "3"};
        int scale = gDolphinScale.load();
        return scales[scale >= 1 && scale <= 3 ? scale - 1 : 0];
    }
    if (strcmp(key, "dolphin_aspect_ratio") == 0) {
        // 0 as the game says, 1 4:3, 2 stretched to 16:9, 3 drawn wide (the hack below).
        int aspect = gDolphinAspect.load();
        return aspect == 1 ? "2" : aspect >= 2 ? "1" : "0";
    }
    if (strcmp(key, "dolphin_widescreen_hack") == 0) return gDolphinAspect.load() == 3 ? "enabled" : "disabled";
    if (strcmp(key, "dolphin_shader_compilation_mode") == 0) return "3";
    // The Wii remote's pointer: a finger on the screen (2), or the right stick (1, absolute).
    if (strcmp(key, "dolphin_ir_mode") == 0) return gWiiPointerStick.load() ? "1" : "2";
    if (strcmp(key, "dolphin_osd_enabled") == 0) return "disabled";
    // Wii games in 16:9, the shape the app gives their screen.
    if (strcmp(key, "dolphin_widescreen") == 0) return "enabled";
    if (strcmp(key, "yabasanshiro_resolution_mode") == 0) return "original";
    if (strcmp(key, "yabasanshiro_sh2coretype") == 0) return gSsInterpreter.load() ? "interpreter" : "dynarec";
    // Super Game Boy borders would turn the 160x144 Game Boy picture into 256x224.
    if (strcmp(key, "mgba_sgb_borders") == 0) return "OFF";
    // MAME 2010 otherwise stops on info/warning screens that wait for a key press.
    if (strcmp(key, "mame_current_skip_warnings") == 0) return "enabled";
    if (strcmp(key, "mame_current_skip_gameinfo") == 0) return "enabled";
    if (strcmp(key, "mame_current_skip_nagscreen") == 0) return "enabled";
    if (strcmp(key, "mame2015_hide_nagscreen") == 0) return "enabled";
    if (strcmp(key, "mame2015_hide_infoscreen") == 0) return "enabled";
    if (strcmp(key, "mame2015_hide_warnings") == 0) return "enabled";
    return nullptr;
}

// Records the default value of each option from "Description; default|other|...".
void storeDefaultVariables(Core* core, const retro_variable* vars) {
    for (; vars->key != nullptr; ++vars) {
        if (vars->value == nullptr) {
            continue;
        }
        const char* semicolon = strchr(vars->value, ';');
        if (semicolon == nullptr) {
            continue;
        }
        const char* start = semicolon + 1;
        while (*start == ' ') {
            ++start;
        }
        const char* bar = strchr(start, '|');
        std::string value = bar != nullptr ? std::string(start, bar - start) : std::string(start);
        core->variables[vars->key] = value;
        if (core->variableChoices.find(vars->key) == core->variableChoices.end()) {
            core->variableOrder.push_back(vars->key);
        }
        core->variableChoices[vars->key] = start;   // "a|b|c", to pick one by its start
        core->variableDescs[vars->key] = std::string(vars->value, semicolon - vars->value);
    }
}

uintptr_t RETRO_CALLCONV hwCurrentFramebuffer() {
    Core* core = gCore;
    return core != nullptr ? core->fbo : 0;
}

retro_proc_address_t RETRO_CALLCONV hwProcAddress(const char* sym) {
    void* fn = gGl.gles != nullptr ? dlsym(gGl.gles, sym) : nullptr;
    if (fn == nullptr && gGl.GetProcAddress != nullptr) {
        fn = gGl.GetProcAddress(sym);
    }
    return reinterpret_cast<retro_proc_address_t>(fn);
}

// ---- The microphone (libretro's microphone interface, for melonDS DS and Citra) ----
// The app records the phone's microphone itself (MicCapture.java, only while the game's
// mic is on) and pushes 16-bit mono samples here; the core reads them back each frame.
}  // namespace

struct retro_microphone {
    bool active = false;
};

namespace {

// 모션 (자이로): the phone's accelerometer (g) and gyroscope (rad/s) as libretro sensors,
// in the screen's axes as the app hands them over. Only offered while the game has motion
// on, so the cores (Dolphin, Cemu, mGBA) keep their button controls otherwise.
namespace motion {
std::atomic<bool> enabled{false};
std::atomic<float> value[6] = {{0.0f}, {0.0f}, {1.0f}, {0.0f}, {0.0f}, {0.0f}};

bool RETRO_CALLCONV setState(unsigned port, enum retro_sensor_action action, unsigned /*rate*/) {
    if (port != 0) return false;
    switch (action) {
        case RETRO_SENSOR_ACCELEROMETER_ENABLE:
        case RETRO_SENSOR_GYROSCOPE_ENABLE:
            return enabled.load();
        case RETRO_SENSOR_ACCELEROMETER_DISABLE:
        case RETRO_SENSOR_GYROSCOPE_DISABLE:
            return true;
        default:
            return false;
    }
}

float RETRO_CALLCONV getInput(unsigned port, unsigned id) {
    if (port != 0 || !enabled.load()) return 0.0f;
    switch (id) {
        case RETRO_SENSOR_ACCELEROMETER_X: return value[0].load();
        case RETRO_SENSOR_ACCELEROMETER_Y: return value[1].load();
        case RETRO_SENSOR_ACCELEROMETER_Z: return value[2].load();
        case RETRO_SENSOR_GYROSCOPE_X: return value[3].load();
        case RETRO_SENSOR_GYROSCOPE_Y: return value[4].load();
        case RETRO_SENSOR_GYROSCOPE_Z: return value[5].load();
        default: return 0.0f;
    }
}
}  // namespace motion

namespace mic {
constexpr unsigned kRate = 44100;
// About a quarter of a second; older samples are dropped so the game hears the voice now.
constexpr size_t kMaxQueued = kRate / 4;
std::mutex mutex;
std::deque<int16_t> queue;
retro_microphone* opened = nullptr;

retro_microphone_t* RETRO_CALLCONV open(const retro_microphone_params_t* /*params*/) {
    std::lock_guard<std::mutex> lock(mutex);
    if (opened != nullptr) {
        return nullptr;
    }
    opened = new retro_microphone();
    queue.clear();
    return opened;
}

void RETRO_CALLCONV close(retro_microphone_t* microphone) {
    std::lock_guard<std::mutex> lock(mutex);
    if (microphone != nullptr && microphone == opened) {
        delete opened;
        opened = nullptr;
        queue.clear();
    }
}

bool RETRO_CALLCONV params(const retro_microphone_t* microphone, retro_microphone_params_t* out) {
    if (microphone == nullptr || out == nullptr) {
        return false;
    }
    out->rate = kRate;
    return true;
}

bool RETRO_CALLCONV setState(retro_microphone_t* microphone, bool state) {
    std::lock_guard<std::mutex> lock(mutex);
    if (microphone == nullptr || microphone != opened) {
        return false;
    }
    if (state && !microphone->active) {
        queue.clear();
    }
    microphone->active = state;
    return true;
}

bool RETRO_CALLCONV getState(const retro_microphone_t* microphone) {
    std::lock_guard<std::mutex> lock(mutex);
    return microphone != nullptr && microphone == opened && microphone->active;
}

// Hands over what has come in; the rest of the frame's samples are silence (the phone's
// recording runs on its own clock), so the core never waits.
int RETRO_CALLCONV read(retro_microphone_t* microphone, int16_t* samples, size_t count) {
    std::lock_guard<std::mutex> lock(mutex);
    if (microphone == nullptr || microphone != opened || samples == nullptr) {
        return -1;
    }
    if (!microphone->active) {
        return -1;
    }
    size_t take = std::min(count, queue.size());
    for (size_t k = 0; k < take; ++k) {
        samples[k] = queue.front();
        queue.pop_front();
    }
    std::fill(samples + take, samples + count, static_cast<int16_t>(0));
    return static_cast<int>(count);
}

void push(const int16_t* samples, size_t count) {
    std::lock_guard<std::mutex> lock(mutex);
    if (opened == nullptr || !opened->active) {
        return;
    }
    queue.insert(queue.end(), samples, samples + count);
    while (queue.size() > kMaxQueued) {
        queue.pop_front();
    }
}
}  // namespace mic

bool RETRO_CALLCONV environmentCallback(unsigned cmd, void* data) {
    Core* core = gCore;
    if (core == nullptr) {
        return false;
    }
    switch (cmd) {
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
            if (data == nullptr) return false;
            *static_cast<const char**>(data) = core->systemDir.c_str();
            return true;
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            if (data == nullptr) return false;
            *static_cast<const char**>(data) = core->saveDir.c_str();
            return true;
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
            if (data == nullptr) return false;
            unsigned format = *static_cast<const unsigned*>(data);
            if (format > RETRO_PIXEL_FORMAT_RGB565) return false;
            core->pixelFormat = format;
            return true;
        }
        // FBNeo turns an IPS patch's option back off once it has taken the patch; it gives up
        // when the frontend refuses. The app's own setting stays (fixedVariable answers it).
        case RETRO_ENVIRONMENT_SET_VARIABLE:
            return core != nullptr && core->coreId == "fbneo";
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            auto* var = static_cast<retro_variable*>(data);
            if (var == nullptr || var->key == nullptr) return false;
            {
                std::lock_guard<std::mutex> lock(gOptionOverridesMutex);
                auto it = gOptionOverrides.find(var->key);
                if (it != gOptionOverrides.end()) {
                    // "#n": the core's n-th choice (from 0), so the app needn't send its text.
                    if (!it->second.empty() && it->second[0] == '#') {
                        auto all = core->variableChoices.find(var->key);
                        if (all == core->variableChoices.end()) return false;
                        int want = atoi(it->second.c_str() + 1);
                        size_t at = 0;
                        for (int n = 0; n < want && at != std::string::npos; ++n) {
                            at = all->second.find('|', at);
                            if (at != std::string::npos) ++at;
                        }
                        if (at == std::string::npos) return false;
                        size_t end = all->second.find('|', at);
                        core->pickedChoices[var->key] = all->second.substr(at, end == std::string::npos ? std::string::npos : end - at);
                        var->value = core->pickedChoices[var->key].c_str();
                        return true;
                    }
                    var->value = it->second.c_str();
                    return true;
                }
            }
            // Dreamcast 그래픽 (0.0.311): transparency sorted per pixel for this game, as the
            // core names that choice ("per-pixel (...)").
            if (strcmp(var->key, "reicast_alpha_sorting") == 0 && dos::option("dc-alpha") != nullptr && strcmp(dos::option("dc-alpha"), "per-pixel") == 0) {
                auto it = core->variableChoices.find(var->key);
                if (it != core->variableChoices.end()) {
                    size_t at = 0;
                    const std::string& all = it->second;
                    while (at <= all.size()) {
                        size_t end = all.find('|', at);
                        std::string choice = all.substr(at, end == std::string::npos ? std::string::npos : end - at);
                        if (strncasecmp(choice.c_str(), "per-pixel", 9) == 0) {
                            core->pickedChoice = choice;
                            var->value = core->pickedChoice.c_str();
                            return true;
                        }
                        if (end == std::string::npos) break;
                        at = end + 1;
                    }
                }
            }
            if (const char* fixed = fixedVariable(var->key)) {
                var->value = fixed;
                return true;
            }
            if (strncmp(var->key, "cemu_zgp_", 9) == 0) {
                if (!core->packOptionsRead) {
                    core->packOptionsRead = true;
                    // The player's packs (MiniEmulator) and the cheat packs turned on (MiniCheats).
                    for (const char* folder : {"MiniEmulator", "MiniCheats"}) {
                        std::ifstream in(core->systemDir + "/Cemu/customGraphicPacks/" + folder + "/options.txt");
                        std::string line;
                        while (std::getline(in, line)) {
                            size_t eq = line.find('=');
                            if (eq != std::string::npos) {
                                core->packOptions[line.substr(0, eq)] = line.substr(eq + 1);
                            }
                        }
                    }
                }
                auto pack = core->packOptions.find(var->key);
                if (pack != core->packOptions.end()) {
                    var->value = pack->second.c_str();
                    return true;
                }
            }
            auto it = core->variables.find(var->key);
            if (it == core->variables.end()) return false;
            var->value = it->second.c_str();
            return true;
        }
        case RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE:
        case RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE: {
            // The extended interface starts with the same callbacks as the plain one.
            if (data == nullptr) return false;
            disk::callbacks = *static_cast<const retro_disk_control_callback*>(data);
            disk::available = true;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK: {
            auto* callback = static_cast<const retro_keyboard_callback*>(data);
            dos::keyboardCallback = callback != nullptr ? callback->callback : nullptr;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_VARIABLES:
            if (data == nullptr) return true;
            storeDefaultVariables(core, static_cast<const retro_variable*>(data));
            return true;
        case RETRO_ENVIRONMENT_GET_MIDI_INTERFACE: {
            // Only when the app loaded a SoundFont for this game (PC-98 MIDI, 0.0.318).
            if (!midisynth::active()) return false;
            if (data == nullptr) return true;
            auto* midi = static_cast<retro_midi_interface*>(data);
            midi->input_enabled = []() -> bool { return false; };
            midi->output_enabled = []() -> bool { return midisynth::active(); };
            midi->read = [](uint8_t*) -> bool { return false; };
            midi->write = [](uint8_t byte, uint32_t) -> bool { return midisynth::write(byte); };
            midi->flush = []() -> bool { return true; };
            return true;
        }
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
            if (data == nullptr) return false;
            *static_cast<bool*>(data) = gVariablesUpdated.exchange(false);
            return true;
        case RETRO_ENVIRONMENT_SET_NETPACKET_INTERFACE:
            // DS local wireless between phones; only taken up when the player turned it on.
            if (dsnet::mode() == 0) return false;
            dsnet::setCallback(static_cast<const retro_netpacket_callback*>(data));
            return true;
        case RETRO_ENVIRONMENT_SET_MEMORY_MAPS: {
            auto* map = static_cast<const retro_memory_map*>(data);
            if (map == nullptr || map->descriptors == nullptr) return false;
            std::lock_guard<std::mutex> regionsLock(core->memoryRegionsMutex);
            core->memoryRegions.clear();
            core->cheatRegions.clear();
            for (unsigned k = 0; k < map->num_descriptors; k++) {
                const retro_memory_descriptor& desc = map->descriptors[k];
                if (desc.ptr != nullptr && desc.len > 0) {
                    core->memoryRegions.emplace_back(static_cast<uint8_t*>(desc.ptr) + desc.offset, desc.len);
                    if ((desc.flags & RETRO_MEMDESC_SYSTEM_RAM) != 0) {
                        core->cheatRegions.emplace_back(static_cast<uint8_t*>(desc.ptr), desc.len);
                    }
                }
            }
            return true;
        }
        case RETRO_ENVIRONMENT_GET_SENSOR_INTERFACE: {
            if (data == nullptr || !motion::enabled.load()) return false;
            auto* sensors = static_cast<retro_sensor_interface*>(data);
            sensors->set_sensor_state = motion::setState;
            sensors->get_sensor_input = motion::getInput;
            return true;
        }
        case RETRO_ENVIRONMENT_GET_MICROPHONE_INTERFACE: {
            // melonDS DS, and Citra (its microphone input from the frontend, 0.0.370).
            if (data == nullptr || (core->coreId != "melonds" && core->coreId != "citra")) return false;
            auto* interface = static_cast<retro_microphone_interface*>(data);
            if (interface->interface_version != RETRO_MICROPHONE_INTERFACE_VERSION) return false;
            interface->open_mic = mic::open;
            interface->close_mic = mic::close;
            interface->get_params = mic::params;
            interface->set_mic_state = mic::setState;
            interface->get_mic_state = mic::getState;
            interface->read_mic = mic::read;
            return true;
        }
        case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
            if (data == nullptr) return false;
            static_cast<retro_log_callback*>(data)->log = logCallback;
            return true;
        case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
        // Plain 51 without the experimental flag, as accepted by the original build.
        case 51:
            return true;
        case RETRO_ENVIRONMENT_SET_ROTATION: {
            // Arcade cores (software frames): the app turns the frame itself. Flycast asks for
            // Naomi · Atomiswave games on their side and leaves the turn to the frontend; the
            // app turns its picture when showing it (0.0.366). Others keep drawing as before
            // (they are told the frontend can't).
            bool arcade = core->coreId == "fbneo" || core->coreId == "mame2003plus" || core->coreId == "mame2010" || core->coreId == "mame2015" ||
                          core->coreId == "flycast";
            if (!arcade || data == nullptr) return false;
            core->requestedRotation.store(static_cast<int>(*static_cast<const unsigned*>(data) & 3u));
            return true;
        }
        case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER: {
            // SwanStation tries desktop OpenGL first unless told the frontend prefers ES (it
            // would take the compatibility context we accept and load desktop GL on an ES one).
            if (core->coreId != "swanstation" || data == nullptr) return false;
            *static_cast<unsigned*>(data) = vulkanFor(core->coreId) ? RETRO_HW_CONTEXT_VULKAN : RETRO_HW_CONTEXT_OPENGLES_VERSION;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_HW_RENDER: {
            // OpenGL ES, or Vulkan for PSP; the context itself is made on the emulation thread.
            auto* hw = static_cast<retro_hw_render_callback*>(data);
            if (hw == nullptr) return false;
            if (hw->context_type == RETRO_HW_CONTEXT_VULKAN) {
                if (!vulkanFor(core->coreId)) {
                    return false;
                }
                core->vk = vkhw::create(*hw);
                if (core->vk == nullptr) {
                    return false;
                }
                vkhw::setFullDevice(core->vk, core->coreId == "vita3k");
                if (core->pendingNegotiation != nullptr) {
                    vkhw::setNegotiation(core->vk, core->pendingNegotiation);
                    core->pendingNegotiation = nullptr;
                }
                core->hw = *hw;
                core->hwRender = true;
                return true;
            }
            if (hw->context_type != RETRO_HW_CONTEXT_OPENGLES2 && hw->context_type != RETRO_HW_CONTEXT_OPENGLES3 &&
                hw->context_type != RETRO_HW_CONTEXT_OPENGLES_VERSION && hw->context_type != RETRO_HW_CONTEXT_OPENGL) {
                return false;
            }
            if (!gl::load(gGl)) {
                LOGE("OpenGL ES is not available");
                return false;
            }
            hw->get_current_framebuffer = hwCurrentFramebuffer;
            hw->get_proc_address = hwProcAddress;
            core->hw = *hw;
            core->hwRender = true;
            return true;
        }
        case RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE: {
            auto* iface = static_cast<const retro_hw_render_context_negotiation_interface*>(data);
            if (iface != nullptr && core->vk == nullptr && vulkanFor(core->coreId) &&
                iface->interface_type == RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
                // Cemu hands it over before asking for Vulkan; it is used once the host exists.
                core->pendingNegotiation = iface;
                return true;
            }
            if (iface == nullptr || core->vk == nullptr || iface->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) {
                return false;
            }
            vkhw::setNegotiation(core->vk, iface);
            return true;
        }
        case RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE: {
            if (data == nullptr || core->vk == nullptr || !core->hwReady) return false;
            *static_cast<const retro_hw_render_interface**>(data) = vkhw::renderInterface(core->vk);
            return true;
        }
        case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO: {
            auto* info = static_cast<const retro_system_av_info*>(data);
            if (info == nullptr) return false;
            core->maxWidth = info->geometry.max_width;
            core->maxHeight = info->geometry.max_height;
            if (info->timing.fps > 1.0) {
                core->fps = info->timing.fps;
            }
            return true;
        }
        case RETRO_ENVIRONMENT_SET_GEOMETRY:
            return true;
        default:
            return false;
    }
}

// Takes coreMutex for a call from Java, ahead of the emulation thread's next frame.
class CoreLock {
public:
    explicit CoreLock(Core* core) : core_(core) {
        core_->coreWaiters.fetch_add(1);
        core_->coreMutex.lock();
        core_->coreWaiters.fetch_sub(1);
    }
    ~CoreLock() { core_->coreMutex.unlock(); }
    CoreLock(const CoreLock&) = delete;
    CoreLock& operator=(const CoreLock&) = delete;

private:
    Core* core_;
};

// "FSR 업스케일" (screen filter 4) for the 3D cores: Vulkan's presentation pipeline (vkhw)
// and the OpenGL pass below enlarge the picture with AMD FSR 1.0's EASU.
std::atomic<bool> gFsr{false};
// 3D 다듬기 (0.0.369): FXAA, sharpening 0..100 (0 off), colour 0..2 (as drawn, 자연스러운, 또렷한).
std::atomic<bool> gFxaa3d{false};
std::atomic<int> gSharp3d{0};
std::atomic<int> gGrade3d{0};

// uTurn turns the picture by quarters counter-clockwise (a Naomi game on its side,
// SET_ROTATION; 0.0.366).
const char* const kFsrVertex = R"GLSL(#version 300 es
uniform int uTurn;
out vec2 vUv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vec2 s = vec2(p.x, 1.0 - p.y);  // 0 at the top of the window
    if (uTurn == 1) {
        vUv = vec2(1.0 - s.y, s.x);
    } else if (uTurn == 2) {
        vUv = vec2(1.0 - s.x, 1.0 - s.y);
    } else if (uTurn == 3) {
        vUv = vec2(s.y, 1.0 - s.x);
    } else {
        vUv = s;
    }
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

// The frame turned onto the window without FSR (a blit can't turn it).
const char* const kTurnFragment = R"GLSL(#version 300 es
precision highp float;
in vec2 vUv;
out vec4 outColor;
uniform sampler2D uFrame;
uniform vec2 uRegion;       // the picture's size inside the frame texture
uniform float uBottomLeft;  // 1 when the texture's first row is the picture's bottom
void main() {
    vec2 t = vUv;
    if (uBottomLeft > 0.5) t.y = 1.0 - t.y;
    // Kept half a texel inside the picture: the frame texture is bigger, and filtering at
    // its edge would mix in what lies beyond it.
    vec2 texel = clamp(t * uRegion, vec2(0.5), uRegion - 0.5);
    outColor = vec4(texture(uFrame, texel / vec2(textureSize(uFrame, 0))).rgb, 1.0);
}
)GLSL";

// 3D 다듬기 (0.0.369): FXAA while enlarging the frame (in place of the plain blit) and the last
// pass from the window-sized image, with the body in fx3d.glsl.inc (as Vulkan's shaders).
const char* const kFx3dBody =
#include "fx3d.glsl.inc"
    ;

const char* const kFxaaFragmentHead = R"GLSL(#version 300 es
precision highp float;
precision highp int;
in vec2 vUv;
out vec4 outColor;
uniform sampler2D uFrame;
uniform vec2 uRegion;       // the picture's size inside the frame texture
uniform float uBottomLeft;  // 1 when the texture's first row is the picture's bottom
vec2 lo;
vec2 hi;
vec3 fxSample(vec2 q) { return texture(uFrame, clamp(q, lo, hi)).rgb; }
vec3 fxTexel(ivec2 p) { return texelFetch(uFrame, clamp(p, ivec2(0), ivec2(uRegion) - 1), 0).rgb; }
)GLSL";

const char* const kFxaaFragmentMain = R"GLSL(
void main() {
    vec2 r = 1.0 / vec2(textureSize(uFrame, 0));
    lo = 0.5 * r;
    hi = (uRegion - 0.5) * r;
    vec2 t = vUv;
    if (uBottomLeft > 0.5) t.y = 1.0 - t.y;
    outColor = vec4(fxaa(t * uRegion * r, r), 1.0);
}
)GLSL";

const char* const kPostFragmentHead = R"GLSL(#version 300 es
precision highp float;
precision highp int;
out vec4 outColor;
uniform sampler2D uImage;
uniform int uFxaa;
uniform float uSharp;
uniform int uGrade;
vec2 lo;
vec2 hi;
vec3 fxSample(vec2 q) { return texture(uImage, clamp(q, lo, hi)).rgb; }
vec3 fxTexel(ivec2 p) { return texelFetch(uImage, clamp(p, ivec2(0), textureSize(uImage, 0) - 1), 0).rgb; }
)GLSL";

const char* const kPostFragmentMain = R"GLSL(
void main() {
    vec2 r = 1.0 / vec2(textureSize(uImage, 0));
    lo = 0.5 * r;
    hi = 1.0 - 0.5 * r;
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec3 c = uFxaa != 0 ? fxaa((vec2(p) + 0.5) * r, r) : fxTexel(p);
    if (uSharp > 0.0) {
        c = cas(c, p, uSharp);
    }
    outColor = vec4(grade(c, uGrade), 1.0);
}
)GLSL";

const char* const kFsrFragmentHead = R"GLSL(#version 300 es
precision highp float;
precision highp int;
in vec2 vUv;
out vec4 outColor;
uniform sampler2D uFrame;
uniform vec2 uRegion;       // the picture's size inside the frame texture
uniform float uBottomLeft;  // 1 when the texture's first row is the picture's bottom
ivec2 regionSize;
vec3 fetch(ivec2 p) {
    p = clamp(p, ivec2(0), regionSize - 1);
    if (uBottomLeft > 0.5) p.y = regionSize.y - 1 - p.y;
    return texelFetch(uFrame, p, 0).rgb;
}
)GLSL";

const char* const kFsrBody =
#include "fsr_easu.glsl.inc"
    ;

const char* const kRcasFragmentHead = R"GLSL(#version 300 es
precision highp float;
precision highp int;
out vec4 outColor;
uniform sampler2D uImage;
ivec2 size;
vec3 at(ivec2 p) { return texelFetch(uImage, clamp(p, ivec2(0), size - 1), 0).rgb; }
)GLSL";

const char* const kRcasBody =
#include "fsr_rcas.glsl.inc"
    ;

const char* const kRcasFragmentMain = R"GLSL(
void main() {
    size = textureSize(uImage, 0);
    outColor = vec4(rcas(ivec2(gl_FragCoord.xy)), 1.0);
}
)GLSL";

const char* const kFsrFragmentMain = R"GLSL(
void main() {
    regionSize = ivec2(uRegion);
    outColor = vec4(easu(vUv * uRegion), 1.0);
}
)GLSL";

gl::GLuint compileShader(gl::GLenum type, const char* const* parts, int count) {
    gl::GLuint shader = gGl.CreateShader(type);
    gGl.ShaderSource(shader, count, parts, nullptr);
    gGl.CompileShader(shader);
    gl::GLint ok = 0;
    gGl.GetShaderiv(shader, gl::GL_COMPILE_STATUS, &ok);
    if (!ok) {
        gGl.DeleteShader(shader);
        return 0;
    }
    return shader;
}

bool makeFsrProgram(Core* core) {
    if (core->fsrProgram != 0) {
        return true;
    }
    if (core->fsrFailed || !gGl.shaders) {
        return false;
    }
    core->fsrFailed = true;
    const char* vertexParts[] = {kFsrVertex};
    const char* fragmentParts[] = {kFsrFragmentHead, kFsrBody, kFsrFragmentMain};
    gl::GLuint vertex = compileShader(gl::GL_VERTEX_SHADER, vertexParts, 1);
    gl::GLuint fragment = compileShader(gl::GL_FRAGMENT_SHADER, fragmentParts, 3);
    if (vertex == 0 || fragment == 0) {
        LOGE("FSR shaders did not compile");
        return false;
    }
    gl::GLuint program = gGl.CreateProgram();
    gGl.AttachShader(program, vertex);
    gGl.AttachShader(program, fragment);
    gGl.LinkProgram(program);
    gGl.DeleteShader(vertex);
    gGl.DeleteShader(fragment);
    gl::GLint linked = 0;
    gGl.GetProgramiv(program, gl::GL_LINK_STATUS, &linked);
    if (!linked) {
        LOGE("FSR program did not link");
        return false;
    }
    core->fsrProgram = program;
    core->fsrRegion = gGl.GetUniformLocation(program, "uRegion");
    core->fsrBottomLeft = gGl.GetUniformLocation(program, "uBottomLeft");
    core->fsrFrame = gGl.GetUniformLocation(program, "uFrame");
    core->fsrTurn = gGl.GetUniformLocation(program, "uTurn");
    gGl.GenVertexArrays(1, &core->fsrVao);
    core->fsrFailed = false;
    // The sharpening pass; without it EASU draws straight onto the window.
    const char* rcasParts[] = {kRcasFragmentHead, kRcasBody, kRcasFragmentMain};
    gl::GLuint rcasVertex = compileShader(gl::GL_VERTEX_SHADER, vertexParts, 1);
    gl::GLuint rcasFragment = compileShader(gl::GL_FRAGMENT_SHADER, rcasParts, 3);
    if (rcasVertex != 0 && rcasFragment != 0) {
        gl::GLuint rcas = gGl.CreateProgram();
        gGl.AttachShader(rcas, rcasVertex);
        gGl.AttachShader(rcas, rcasFragment);
        gGl.LinkProgram(rcas);
        gl::GLint rcasLinked = 0;
        gGl.GetProgramiv(rcas, gl::GL_LINK_STATUS, &rcasLinked);
        if (rcasLinked) {
            core->rcasProgram = rcas;
            core->rcasImage = gGl.GetUniformLocation(rcas, "uImage");
        } else {
            LOGE("RCAS program did not link");
        }
    }
    if (rcasVertex != 0) gGl.DeleteShader(rcasVertex);
    if (rcasFragment != 0) gGl.DeleteShader(rcasFragment);
    return true;
}

// The texture EASU draws into for RCAS, kept at the window's size; false if it can't be.
bool fsrTargetFor(Core* core, int width, int height) {
    if (core->rcasProgram == 0) {
        return false;
    }
    if (core->fsrTarget != 0 && core->fsrTargetWidth == width && core->fsrTargetHeight == height) {
        return true;
    }
    if (core->fsrTexture == 0) {
        gGl.GenTextures(1, &core->fsrTexture);
        gGl.GenFramebuffers(1, &core->fsrTarget);
    }
    gGl.BindTexture(gl::GL_TEXTURE_2D, core->fsrTexture);
    gGl.TexParameteri(gl::GL_TEXTURE_2D, gl::GL_TEXTURE_MIN_FILTER, gl::GL_LINEAR);
    gGl.TexParameteri(gl::GL_TEXTURE_2D, gl::GL_TEXTURE_MAG_FILTER, gl::GL_LINEAR);
    gGl.TexImage2D(gl::GL_TEXTURE_2D, 0, gl::GL_RGBA8, width, height, 0, gl::GL_RGBA, gl::GL_UNSIGNED_BYTE, nullptr);
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, core->fsrTarget);
    gGl.FramebufferTexture2D(gl::GL_DRAW_FRAMEBUFFER, gl::GL_COLOR_ATTACHMENT0, gl::GL_TEXTURE_2D, core->fsrTexture, 0);
    bool complete = gGl.CheckFramebufferStatus(gl::GL_DRAW_FRAMEBUFFER) == gl::GL_FRAMEBUFFER_COMPLETE;
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, 0);
    if (!complete) {
        gGl.DeleteFramebuffers(1, &core->fsrTarget);
        gGl.DeleteTextures(1, &core->fsrTexture);
        core->fsrTarget = core->fsrTexture = 0;
        gGl.DeleteProgram(core->rcasProgram);
        core->rcasProgram = 0;
        return false;
    }
    core->fsrTargetWidth = width;
    core->fsrTargetHeight = height;
    return true;
}

// The plain turned blit; false when it can't be made (the frame is then blitted unturned).
bool makeTurnProgram(Core* core) {
    if (core->turnProgram != 0) {
        return true;
    }
    if (core->turnFailed || !gGl.shaders) {
        return false;
    }
    core->turnFailed = true;
    const char* vertexParts[] = {kFsrVertex};
    const char* fragmentParts[] = {kTurnFragment};
    gl::GLuint vertex = compileShader(gl::GL_VERTEX_SHADER, vertexParts, 1);
    gl::GLuint fragment = compileShader(gl::GL_FRAGMENT_SHADER, fragmentParts, 1);
    if (vertex == 0 || fragment == 0) {
        if (vertex != 0) gGl.DeleteShader(vertex);
        if (fragment != 0) gGl.DeleteShader(fragment);
        LOGE("turn shaders did not compile");
        return false;
    }
    gl::GLuint program = gGl.CreateProgram();
    gGl.AttachShader(program, vertex);
    gGl.AttachShader(program, fragment);
    gGl.LinkProgram(program);
    gGl.DeleteShader(vertex);
    gGl.DeleteShader(fragment);
    gl::GLint linked = 0;
    gGl.GetProgramiv(program, gl::GL_LINK_STATUS, &linked);
    if (!linked) {
        LOGE("turn program did not link");
        return false;
    }
    core->turnProgram = program;
    core->turnRegion = gGl.GetUniformLocation(program, "uRegion");
    core->turnBottomLeft = gGl.GetUniformLocation(program, "uBottomLeft");
    core->turnFrame = gGl.GetUniformLocation(program, "uFrame");
    core->turnTurn = gGl.GetUniformLocation(program, "uTurn");
    if (core->fsrVao == 0) gGl.GenVertexArrays(1, &core->fsrVao);
    core->turnFailed = false;
    return true;
}

// Links a program from kFsrVertex and the fragment parts; 0 when it can't be made.
gl::GLuint linkFxProgram(const char* const* fragmentParts, int count, const char* what) {
    const char* vertexParts[] = {kFsrVertex};
    gl::GLuint vertex = compileShader(gl::GL_VERTEX_SHADER, vertexParts, 1);
    gl::GLuint fragment = compileShader(gl::GL_FRAGMENT_SHADER, fragmentParts, count);
    if (vertex == 0 || fragment == 0) {
        if (vertex != 0) gGl.DeleteShader(vertex);
        if (fragment != 0) gGl.DeleteShader(fragment);
        LOGE("%s shaders did not compile", what);
        return 0;
    }
    gl::GLuint program = gGl.CreateProgram();
    gGl.AttachShader(program, vertex);
    gGl.AttachShader(program, fragment);
    gGl.LinkProgram(program);
    gGl.DeleteShader(vertex);
    gGl.DeleteShader(fragment);
    gl::GLint linked = 0;
    gGl.GetProgramiv(program, gl::GL_LINK_STATUS, &linked);
    if (!linked) {
        LOGE("%s program did not link", what);
        gGl.DeleteProgram(program);
        return 0;
    }
    return program;
}

// 3D 다듬기's two programs, made on first use; false (and the effects left out) if they can't be.
bool makeFxPrograms(Core* core) {
    if (core->fxaaProgram != 0 && core->postProgram != 0) {
        return true;
    }
    if (core->fxFailed || !gGl.shaders) {
        return false;
    }
    core->fxFailed = true;
    const char* fxaaParts[] = {kFxaaFragmentHead, kFx3dBody, kFxaaFragmentMain};
    const char* postParts[] = {kPostFragmentHead, kFx3dBody, kPostFragmentMain};
    gl::GLuint fxaa = linkFxProgram(fxaaParts, 3, "FXAA");
    gl::GLuint post = fxaa != 0 ? linkFxProgram(postParts, 3, "3D post") : 0;
    if (post == 0) {
        if (fxaa != 0) gGl.DeleteProgram(fxaa);
        return false;
    }
    core->fxaaProgram = fxaa;
    core->fxaaRegion = gGl.GetUniformLocation(fxaa, "uRegion");
    core->fxaaBottomLeft = gGl.GetUniformLocation(fxaa, "uBottomLeft");
    core->fxaaFrame = gGl.GetUniformLocation(fxaa, "uFrame");
    core->fxaaTurn = gGl.GetUniformLocation(fxaa, "uTurn");
    core->postProgram = post;
    core->postImage = gGl.GetUniformLocation(post, "uImage");
    core->postFxaa = gGl.GetUniformLocation(post, "uFxaa");
    core->postSharp = gGl.GetUniformLocation(post, "uSharp");
    core->postGrade = gGl.GetUniformLocation(post, "uGrade");
    if (core->fsrVao == 0) gGl.GenVertexArrays(1, &core->fsrVao);
    core->fxFailed = false;
    return true;
}

// The window-sized texture the picture goes into before 3D 다듬기's last pass; false if it can't be.
bool postTargetFor(Core* core, int width, int height) {
    if (core->postTarget != 0 && core->postWidth == width && core->postHeight == height) {
        return true;
    }
    if (core->postTexture == 0) {
        gGl.GenTextures(1, &core->postTexture);
        gGl.GenFramebuffers(1, &core->postTarget);
    }
    gGl.BindTexture(gl::GL_TEXTURE_2D, core->postTexture);
    gGl.TexParameteri(gl::GL_TEXTURE_2D, gl::GL_TEXTURE_MIN_FILTER, gl::GL_LINEAR);
    gGl.TexParameteri(gl::GL_TEXTURE_2D, gl::GL_TEXTURE_MAG_FILTER, gl::GL_LINEAR);
    gGl.TexImage2D(gl::GL_TEXTURE_2D, 0, gl::GL_RGBA8, width, height, 0, gl::GL_RGBA, gl::GL_UNSIGNED_BYTE, nullptr);
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, core->postTarget);
    gGl.FramebufferTexture2D(gl::GL_DRAW_FRAMEBUFFER, gl::GL_COLOR_ATTACHMENT0, gl::GL_TEXTURE_2D, core->postTexture, 0);
    bool complete = gGl.CheckFramebufferStatus(gl::GL_DRAW_FRAMEBUFFER) == gl::GL_FRAMEBUFFER_COMPLETE;
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, 0);
    if (!complete) {
        gGl.DeleteFramebuffers(1, &core->postTarget);
        gGl.DeleteTextures(1, &core->postTexture);
        core->postTarget = core->postTexture = 0;
        core->fxFailed = true;
        return false;
    }
    core->postWidth = width;
    core->postHeight = height;
    return true;
}

// How drawPicture enlarges the frame onto the window.
enum class Enlarge { Fsr, Plain, Fxaa };

// Draws the frame onto the window (bound): enlarged by FSR (EASU, then RCAS when it can),
// plainly or with FXAA, turned by turn quarters, then through 3D 다듬기's last pass when post
// is set (FXAA after FSR, sharpening, colour). Leaves the core's GL state as it was; false
// when the program for the enlarging can't be made.
bool drawPicture(Core* core, int width, int height, int turn, Enlarge enlarge, bool post) {
    bool fsr = enlarge == Enlarge::Fsr;
    bool fx = enlarge == Enlarge::Fxaa || post;
    if (fx && !makeFxPrograms(core)) {
        if (enlarge == Enlarge::Fxaa) return false;
        post = false;
    }
    if (fsr ? !makeFsrProgram(core) : !makeTurnProgram(core)) {
        return false;
    }
    gl::GLint program = 0, vao = 0, active = 0, texture = 0, viewport[4] = {0, 0, 0, 0};
    gl::GLboolean mask[4] = {1, 1, 1, 1};
    gGl.GetIntegerv(gl::GL_CURRENT_PROGRAM, &program);
    gGl.GetIntegerv(gl::GL_VERTEX_ARRAY_BINDING, &vao);
    gGl.GetIntegerv(gl::GL_ACTIVE_TEXTURE, &active);
    gGl.ActiveTexture(gl::GL_TEXTURE0);
    gGl.GetIntegerv(gl::GL_TEXTURE_BINDING_2D, &texture);
    gGl.GetIntegerv(gl::GL_VIEWPORT, viewport);
    gGl.GetBooleanv(gl::GL_COLOR_WRITEMASK, mask);
    const gl::GLenum caps[] = {gl::GL_BLEND, gl::GL_DEPTH_TEST, gl::GL_CULL_FACE, gl::GL_STENCIL_TEST};
    bool enabled[4];
    for (int k = 0; k < 4; ++k) {
        enabled[k] = gGl.IsEnabled(caps[k]) != 0;
        if (enabled[k]) gGl.Disable(caps[k]);
    }
    gGl.ColorMask(1, 1, 1, 1);
    gGl.Viewport(0, 0, width, height);
    if (post && !postTargetFor(core, width, height)) {
        post = false;
    }
    gl::GLuint out = post ? core->postTarget : 0;
    bool sharpen = fsr && fsrTargetFor(core, width, height);
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, sharpen ? core->fsrTarget : out);
    gl::GLuint enlarging = fsr ? core->fsrProgram : enlarge == Enlarge::Fxaa ? core->fxaaProgram : core->turnProgram;
    gGl.UseProgram(enlarging);
    gGl.BindTexture(gl::GL_TEXTURE_2D, core->fboTexture);
    gGl.Uniform1i(fsr ? core->fsrFrame : enlarge == Enlarge::Fxaa ? core->fxaaFrame : core->turnFrame, 0);
    gGl.Uniform2f(fsr ? core->fsrRegion : enlarge == Enlarge::Fxaa ? core->fxaaRegion : core->turnRegion,
                  static_cast<float>(core->lastWidth), static_cast<float>(core->lastHeight));
    gGl.Uniform1f(fsr ? core->fsrBottomLeft : enlarge == Enlarge::Fxaa ? core->fxaaBottomLeft : core->turnBottomLeft,
                  core->hw.bottom_left_origin ? 1.0f : 0.0f);
    gGl.Uniform1i(fsr ? core->fsrTurn : enlarge == Enlarge::Fxaa ? core->fxaaTurn : core->turnTurn, turn & 3);
    gGl.BindVertexArray(core->fsrVao);
    gGl.DrawArrays(gl::GL_TRIANGLES, 0, 3);
    if (sharpen) {
        gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, out);
        gGl.UseProgram(core->rcasProgram);
        gGl.BindTexture(gl::GL_TEXTURE_2D, core->fsrTexture);
        gGl.Uniform1i(core->rcasImage, 0);
        gGl.DrawArrays(gl::GL_TRIANGLES, 0, 3);
    }
    if (post) {
        gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, 0);
        gGl.UseProgram(core->postProgram);
        gGl.BindTexture(gl::GL_TEXTURE_2D, core->postTexture);
        gGl.Uniform1i(core->postImage, 0);
        gGl.Uniform1i(core->postFxaa, gFxaa3d.load() && fsr ? 1 : 0);
        gGl.Uniform1f(core->postSharp, static_cast<float>(gSharp3d.load()) / 100.0f);
        gGl.Uniform1i(core->postGrade, gGrade3d.load());
        gGl.DrawArrays(gl::GL_TRIANGLES, 0, 3);
    }
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, 0);
    gGl.BindVertexArray(static_cast<gl::GLuint>(vao));
    gGl.UseProgram(static_cast<gl::GLuint>(program));
    gGl.BindTexture(gl::GL_TEXTURE_2D, static_cast<gl::GLuint>(texture));
    gGl.ActiveTexture(static_cast<gl::GLenum>(active));
    gGl.Viewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    gGl.ColorMask(mask[0], mask[1], mask[2], mask[3]);
    for (int k = 0; k < 4; ++k) {
        if (enabled[k]) gGl.Enable(caps[k]);
    }
    return true;
}

// Stretches the core's last frame from fbo onto the window, turned as the core asked
// (frameTurn), and shows it. Runs on the emulation thread with the context current.
void presentHwFrame(Core* core) {
    int turn = frameTurn(core);
    if (core->vk != nullptr) {
        vkhw::present(core->vk, turn);
        return;
    }
    if (core->eglWindowSurface == nullptr || core->lastWidth == 0 || core->lastHeight == 0) {
        return;
    }
    gl::EGLint width = 0, height = 0;
    gGl.QuerySurface(core->eglDisplay, core->eglWindowSurface, gl::EGL_WIDTH, &width);
    gGl.QuerySurface(core->eglDisplay, core->eglWindowSurface, gl::EGL_HEIGHT, &height);
    if (width <= 0 || height <= 0) {
        return;
    }
    // The core keeps its own GL state; put back what the blit touches.
    gl::GLint readBinding = 0, drawBinding = 0;
    gGl.GetIntegerv(gl::GL_READ_FRAMEBUFFER_BINDING, &readBinding);
    gGl.GetIntegerv(gl::GL_DRAW_FRAMEBUFFER_BINDING, &drawBinding);
    bool scissor = gGl.IsEnabled(gl::GL_SCISSOR_TEST) != 0;
    if (scissor) gGl.Disable(gl::GL_SCISSOR_TEST);
    gGl.BindFramebuffer(gl::GL_READ_FRAMEBUFFER, core->fbo);
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, 0);
    int w = static_cast<int>(core->lastWidth), h = static_cast<int>(core->lastHeight);
    // The picture's size on the window: on its side when turned a quarter.
    int shownW = (turn & 1) != 0 ? h : w, shownH = (turn & 1) != 0 ? w : h;
    // FSR only when the picture is made bigger; the same size or smaller is blitted.
    bool useFsr = gFsr.load() && (width * 20 > shownW * 21 || height * 20 > shownH * 21);
    // 3D 다듬기 (0.0.369): FXAA while enlarging (or in the last pass after FSR), and a last
    // pass for sharpening and colour.
    bool fxaa = gFxaa3d.load();
    bool post = gSharp3d.load() > 0 || gGrade3d.load() != 0 || (fxaa && useFsr);
    bool fsr = useFsr && drawPicture(core, width, height, turn, Enlarge::Fsr, post);
    if (!fsr && fxaa) {
        fsr = drawPicture(core, width, height, turn, Enlarge::Fxaa, post);
    }
    // A turned picture (or one going through the last pass) is drawn with a shader (a blit
    // can't turn it); unturned and plain if that fails.
    if (!fsr && (turn != 0 || post)) {
        fsr = drawPicture(core, width, height, turn, Enlarge::Plain, post);
    }
    // Without bottom_left_origin the frame's first row is its top, so it is flipped
    // onto the window, whose first row is the bottom.
    if (!fsr && core->hw.bottom_left_origin) {
        gGl.BlitFramebuffer(0, 0, w, h, 0, 0, width, height, gl::GL_COLOR_BUFFER_BIT, gl::GL_LINEAR);
    } else if (!fsr) {
        gGl.BlitFramebuffer(0, 0, w, h, 0, height, width, 0, gl::GL_COLOR_BUFFER_BIT, gl::GL_LINEAR);
    }
    gGl.SwapBuffers(core->eglDisplay, core->eglWindowSurface);
    gGl.BindFramebuffer(gl::GL_READ_FRAMEBUFFER, static_cast<gl::GLuint>(readBinding));
    gGl.BindFramebuffer(gl::GL_DRAW_FRAMEBUFFER, static_cast<gl::GLuint>(drawBinding));
    if (scissor) gGl.Enable(gl::GL_SCISSOR_TEST);
}

// "선명하게" screen filter: software frames are blown up by a whole number with nearest
// neighbour before Android scales them the rest of the way, so the pixels stay crisp
// instead of being smoothed over.
std::atomic<bool> gSharpScaling{false};
// 화면 필터 presets on the frame (screenfx::Mode) and their strength (0..100), 0.0.360.
std::atomic<int> gScreenFx{0};
std::atomic<int> gScreenFxStrength{70};

// DS 화면 배치 (0.0.359): where the app put the two screens, in pixels of the view
// (canvas W x H); empty when melonDS DS's own layout is shown as it is.
std::mutex gDsLayoutMutex;
unsigned gDsCanvasW = 0;
unsigned gDsCanvasH = 0;
std::vector<dslayout::Blit> gDsBlits;

// The DS frame (both screens, top-bottom, no gap) spread over the canvas; false when the
// layout is off or the frame isn't that shape (yet), and the frame is shown as usual.
bool presentDsLayout(Core* core) {
    unsigned viewW;
    unsigned viewH;
    std::vector<dslayout::Blit> blits;
    {
        std::lock_guard<std::mutex> lock(gDsLayoutMutex);
        if (gDsBlits.empty() || gDsCanvasW < 16 || gDsCanvasH < 16) return false;
        viewW = gDsCanvasW;
        viewH = gDsCanvasH;
        blits = gDsBlits;
    }
    if (core->shownWidth != 256 || core->shownHeight != 384) return false;
    unsigned k = dslayout::canvasDivisor(viewW, viewH);
    unsigned cw = viewW / k;
    unsigned ch = viewH / k;
    for (dslayout::Blit& b : blits) {
        b.left /= static_cast<int>(k);
        b.top /= static_cast<int>(k);
        b.right /= static_cast<int>(k);
        b.bottom /= static_cast<int>(k);
    }
    ANativeWindow_setBuffersGeometry(core->window, static_cast<int32_t>(cw), static_cast<int32_t>(ch), core->shownFormat);
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(core->window, &buffer, nullptr) != 0) return true;
    size_t bpp = core->shownFormat == WINDOW_FORMAT_RGB_565 ? 2 : 4;
    unsigned outW = static_cast<unsigned>(buffer.width) < cw ? static_cast<unsigned>(buffer.width) : cw;
    unsigned outH = static_cast<unsigned>(buffer.height) < ch ? static_cast<unsigned>(buffer.height) : ch;
    dslayout::compose(core->shownFrame.data(), core->shownWidth, core->shownHeight, core->shownWidth * bpp, bpp,
                      static_cast<uint8_t*>(buffer.bits), outW, outH, static_cast<size_t>(buffer.stride) * bpp, blits);
    ANativeWindow_unlockAndPost(core->window);
    return true;
}

// Copies the frame the presenter holds into the window and shows it.
void presentShownFrame(Core* core) {
    std::lock_guard<std::mutex> lock(core->videoMutex);
    if (core->window == nullptr || core->shownWidth == 0 || core->shownHeight == 0) {
        return;
    }
    if (core->coreId == "melonds" && presentDsLayout(core)) {
        return;
    }
    const uint8_t* frame = core->shownFrame.data();
    unsigned frameW = core->shownWidth;
    unsigned frameH = core->shownHeight;
    int fxMode = gScreenFx.load();
    if (fxMode != screenfx::NONE) {
        unsigned outW = 0;
        unsigned outH = 0;
        screenfx::apply(fxMode, gScreenFxStrength.load(), frame, frameW, frameH, core->shownFormat != WINDOW_FORMAT_RGB_565,
                        core->fxFrame, outW, outH, core->fxPrev);
        frame = core->fxFrame.data();
        frameW = outW;
        frameH = outH;
    }
    unsigned scale = 1;
    if (gSharpScaling.load()) {
        scale = 1280 / frameW;
        scale = scale < 1 ? 1 : scale > 4 ? 4 : scale;
        // Keep the copy cheap: about a million pixels at most (DS's two screens get 3x).
        while (scale > 1 && frameW * frameH * scale * scale > 1100000u) {
            --scale;
        }
    }
    unsigned width = frameW * scale;
    unsigned height = frameH * scale;
    ANativeWindow_setBuffersGeometry(core->window, static_cast<int32_t>(width), static_cast<int32_t>(height),
                                     core->shownFormat);
    ANativeWindow_Buffer buffer;
    if (ANativeWindow_lock(core->window, &buffer, nullptr) != 0) {
        return;
    }
    size_t bytesPerPixel = core->shownFormat == WINDOW_FORMAT_RGB_565 ? 2 : 4;
    size_t rowBytes = frameW * bytesPerPixel;
    size_t dstPitch = static_cast<size_t>(buffer.stride) * bytesPerPixel;
    const uint8_t* src = frame;
    auto* dst = static_cast<uint8_t*>(buffer.bits);
    if (scale == 1) {
        for (unsigned y = 0; y < frameH; ++y, src += rowBytes, dst += dstPitch) {
            memcpy(dst, src, rowBytes < dstPitch ? rowBytes : dstPitch);
        }
    } else {
        size_t outRow = static_cast<size_t>(width) * bytesPerPixel;
        size_t copy = outRow < dstPitch ? outRow : dstPitch;
        for (unsigned y = 0; y < frameH; ++y, src += rowBytes) {
            uint8_t* line = dst;
            // Widen the row in place in the first output line, then repeat that line.
            if (bytesPerPixel == 2) {
                const auto* in = reinterpret_cast<const uint16_t*>(src);
                auto* out = reinterpret_cast<uint16_t*>(line);
                for (unsigned x = 0; x < frameW; ++x) {
                    for (unsigned k = 0; k < scale; ++k) *out++ = in[x];
                }
            } else {
                const auto* in = reinterpret_cast<const uint32_t*>(src);
                auto* out = reinterpret_cast<uint32_t*>(line);
                for (unsigned x = 0; x < frameW; ++x) {
                    for (unsigned k = 0; k < scale; ++k) *out++ = in[x];
                }
            }
            dst += dstPitch;
            for (unsigned k = 1; k < scale; ++k, dst += dstPitch) {
                memcpy(dst, line, copy);
            }
        }
    }
    ANativeWindow_unlockAndPost(core->window);
}

void presenterLoop(Core* core) {
    std::unique_lock<std::mutex> lock(core->frameMutex);
    while (true) {
        core->frameCv.wait(lock, [core] { return !core->presenterRunning || core->frameNew || core->frameRedraw; });
        if (!core->presenterRunning) {
            return;
        }
        if (core->frameNew) {
            std::swap(core->pendingFrame, core->shownFrame);
            core->shownWidth = core->pendingWidth;
            core->shownHeight = core->pendingHeight;
            core->shownFormat = core->pendingFormat;
            core->frameNew = false;
        }
        core->frameRedraw = false;
        lock.unlock();
        presentShownFrame(core);
        lock.lock();
    }
}

void stopPresenter(Core* core) {
    {
        std::lock_guard<std::mutex> lock(core->frameMutex);
        if (!core->presenterRunning) {
            return;
        }
        core->presenterRunning = false;
    }
    core->frameCv.notify_all();
    core->presenter.join();
}

// Converts one frame for the presenter: 16-bit cores stay RGB565, 32-bit cores (the DS)
// keep their full colour instead of being cut down to 16 bits.
// Turns a w×h frame by turn quarters counter-clockwise (1: 90°, 2: 180°, 3: 270°).
template <typename Pixel>
void rotateFrame(const Pixel* in, Pixel* out, unsigned w, unsigned h, int turn) {
    if (turn == 2) {
        size_t n = static_cast<size_t>(w) * h;
        for (size_t i = 0; i < n; ++i) out[n - 1 - i] = in[i];
        return;
    }
    // The result is h wide and w tall.
    for (unsigned y = 0; y < h; ++y) {
        const Pixel* row = in + static_cast<size_t>(y) * w;
        for (unsigned x = 0; x < w; ++x) {
            unsigned nx = turn == 1 ? y : h - 1 - y;
            unsigned ny = turn == 1 ? w - 1 - x : x;
            out[static_cast<size_t>(ny) * h + nx] = row[x];
        }
    }
}

void RETRO_CALLCONV videoRefreshCallback(const void* data, unsigned width, unsigned height, size_t pitch) {
    Core* core = gCore;
    if (core != nullptr && core->hwRender) {
        if (!core->hwReady) {
            return;
        }
        if (data == RETRO_HW_FRAME_BUFFER_VALID) {
            core->lastWidth = width;
            core->lastHeight = height;
            core->picturesShown.fetch_add(1);
        }
        if (core->hidePicture.load()) {
            return;
        }
        presentHwFrame(core);
        core->picturesPresented.fetch_add(1);
        return;
    }
    if (data == nullptr || data == RETRO_HW_FRAME_BUFFER_VALID || core == nullptr || width == 0 || height == 0) {
        return;
    }
    core->picturesShown.fetch_add(1);
    if (core->hidePicture.load()) {
        return;
    }
    // 절전: the picture of every other frame is not copied or shown; the game runs the same.
    if (gPowerMode.load() == 2 && (core->framesCounted.load() & 1) != 0) {
        return;
    }
    core->picturesPresented.fetch_add(1);
    bool wide = core->pixelFormat == RETRO_PIXEL_FORMAT_XRGB8888;
    int format = wide ? WINDOW_FORMAT_RGBX_8888 : WINDOW_FORMAT_RGB_565;
    size_t rowBytes = static_cast<size_t>(width) * (wide ? 4 : 2);
    {
        std::lock_guard<std::mutex> lock(core->frameMutex);
        if (!core->presenterRunning) {
            core->presenterRunning = true;
            core->presenter = std::thread(presenterLoop, core);
        }
        int turn = frameTurn(core);
        std::vector<uint8_t>& target = turn == 0 ? core->pendingFrame : core->rotateScratch;
        target.resize(rowBytes * height);
        const auto* src = static_cast<const uint8_t*>(data);
        uint8_t* dst = target.data();
        for (unsigned y = 0; y < height; ++y, src += pitch, dst += rowBytes) {
            if (core->pixelFormat == RETRO_PIXEL_FORMAT_RGB565) {
                memcpy(dst, src, rowBytes);
            } else if (wide) {
                // 0x00RRGGBB to the bytes R, G, B, X.
                const auto* in = reinterpret_cast<const uint32_t*>(src);
                auto* out = reinterpret_cast<uint32_t*>(dst);
                for (unsigned x = 0; x < width; ++x) {
                    uint32_t p = in[x];
                    out[x] = 0xFF000000u | ((p & 0xFFu) << 16) | (p & 0xFF00u) | ((p >> 16) & 0xFFu);
                }
            } else {  // RETRO_PIXEL_FORMAT_0RGB1555
                const auto* in = reinterpret_cast<const uint16_t*>(src);
                auto* out = reinterpret_cast<uint16_t*>(dst);
                for (unsigned x = 0; x < width; ++x) {
                    uint16_t p = in[x];
                    out[x] = static_cast<uint16_t>(((p << 1) & 0xFFC0) | (p & 0x001F));
                }
            }
        }
        if (turn != 0) {
            core->pendingFrame.resize(rowBytes * height);
            if (wide) {
                rotateFrame(reinterpret_cast<const uint32_t*>(core->rotateScratch.data()), reinterpret_cast<uint32_t*>(core->pendingFrame.data()), width, height, turn);
            } else {
                rotateFrame(reinterpret_cast<const uint16_t*>(core->rotateScratch.data()), reinterpret_cast<uint16_t*>(core->pendingFrame.data()), width, height, turn);
            }
            if (turn != 2) {
                std::swap(width, height);
            }
        }
        core->pendingWidth = width;
        core->pendingHeight = height;
        core->pendingFormat = format;
        core->frameNew = true;
    }
    core->frameCv.notify_one();
}

void RETRO_CALLCONV audioSampleCallback(int16_t left, int16_t right) {
    Core* core = gCore;
    if (core != nullptr) {
        core->audioPending.push_back(left);
        core->audioPending.push_back(right);
    }
}

size_t RETRO_CALLCONV audioSampleBatchCallback(const int16_t* data, size_t frames) {
    Core* core = gCore;
    if (core != nullptr && data != nullptr && frames != 0) {
        core->audioPending.insert(core->audioPending.end(), data, data + frames * 2);
    }
    return frames;
}

// One JNI call per frame instead of one per callback (some cores send a few samples
// at a time, which cost a JNI round trip each).
void flushAudio(Core* core) {
    if (core->audioPending.empty()) {
        return;
    }
    // MIDI music the core sent this frame (PC-98), on the SoundFont, over its own sound.
    midisynth::mix(core->audioPending.data(), core->audioPending.size() / 2);
    writeAudio(core->audioPending.data(), static_cast<jsize>(core->audioPending.size()));
    core->audioPending.clear();
}

void RETRO_CALLCONV inputPollCallback() {
    dos::poll();
}

// Maps a libretro joypad id to the app's button bit. Arcade cores use a
// different face-button layout from the GBA core.
int buttonBitFor(unsigned id, bool arcade) {
    switch (id) {
        case RETRO_DEVICE_ID_JOYPAD_B: return arcade ? kButtonA : kButtonB;
        case RETRO_DEVICE_ID_JOYPAD_Y: return arcade ? kButtonC : kButtonD;
        case RETRO_DEVICE_ID_JOYPAD_SELECT: return kButtonSelect;
        case RETRO_DEVICE_ID_JOYPAD_START: return kButtonStart;
        case RETRO_DEVICE_ID_JOYPAD_UP: return kButtonUp;
        case RETRO_DEVICE_ID_JOYPAD_DOWN: return kButtonDown;
        case RETRO_DEVICE_ID_JOYPAD_LEFT: return kButtonLeft;
        case RETRO_DEVICE_ID_JOYPAD_RIGHT: return kButtonRight;
        case RETRO_DEVICE_ID_JOYPAD_A: return arcade ? kButtonB : kButtonA;
        case RETRO_DEVICE_ID_JOYPAD_X: return arcade ? kButtonD : kButtonC;
        case RETRO_DEVICE_ID_JOYPAD_L: return arcade ? kButtonE : kButtonL;
        case RETRO_DEVICE_ID_JOYPAD_R: return arcade ? kButtonF : kButtonR;
        case RETRO_DEVICE_ID_JOYPAD_L2: return kButtonL2;
        case RETRO_DEVICE_ID_JOYPAD_R2: return kButtonR2;
        case RETRO_DEVICE_ID_JOYPAD_L3: return kButtonL3;
        case RETRO_DEVICE_ID_JOYPAD_R3: return kButtonR3;
        default: return 0;
    }
}

// MAME 2010 and 2015 read buttons 1-4 from A/B/X/Y rather than B/A/Y/X.
int mame2010ButtonBitFor(unsigned id) {
    switch (id) {
        case RETRO_DEVICE_ID_JOYPAD_A: return kButtonA;
        case RETRO_DEVICE_ID_JOYPAD_B: return kButtonB;
        case RETRO_DEVICE_ID_JOYPAD_X: return kButtonC;
        case RETRO_DEVICE_ID_JOYPAD_Y: return kButtonD;
        default: return buttonBitFor(id, true);
    }
}

int16_t joypadPressed(Core* core, int mask, unsigned id);

// The light gun's answers (건슈팅): where it points, and its buttons from the app's bits; the
// reload button is a shot off the screen (offscreen, with the trigger, for the cores that
// only know that).
int16_t gunState(Core* core, unsigned id, int which) {
    int mask = which == 0 ? core->inputMask.load() | core->frameLatch.load() : core->playerMask[1].load() | core->playerFrameLatch[1].load();
    int calibLeft = which == 0 ? gun::calibLeft : gun::calibLeft2;
    if (calibLeft > 0) {
        // 보정 쏘기 in progress: the trigger, at the aim and then off the screen.
        mask = (mask & ~(kGunTrigger | kGunReload)) | (calibLeft > gun::kCalibDark ? kGunTrigger : kGunReload);
    }
    bool reload = (mask & kGunReload) != 0;
    bool pad = gun::replacesPad.load();
    switch (id) {
        case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X:
            return reload ? -0x8000 : static_cast<int16_t>(which == 0 ? gun::x.load() : gun::x2.load());
        case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y:
            return reload ? -0x8000 : static_cast<int16_t>(which == 0 ? gun::y.load() : gun::y2.load());
        case RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN:
            return reload || !(which == 0 ? gun::aimed.load() : gun::aimed2.load()) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_TRIGGER:
            return (mask & kGunTrigger) != 0 || reload ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_RELOAD:
            return reload ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_A:
            return (mask & kGunAuxA) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_B:
            return (mask & kGunAuxB) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_C:
            return (mask & kGunAuxC) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_START:
            return (mask & kGunStart) != 0 || (pad && (mask & kButtonStart) != 0) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_SELECT:
            return pad && (mask & kButtonSelect) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP:
            return pad && (mask & kButtonUp) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN:
            return pad && (mask & kButtonDown) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT:
            return pad && (mask & kButtonLeft) != 0 ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT:
            return pad && (mask & kButtonRight) != 0 ? 1 : 0;
        default:
            return 0;
    }
}

int16_t RETRO_CALLCONV inputStateCallback(unsigned port, unsigned device, unsigned index, unsigned id) {
    Core* core = gCore;
    if ((device & RETRO_DEVICE_MASK) == RETRO_DEVICE_LIGHTGUN) {
        if (core != nullptr && gun::on.load() && static_cast<int>(port) == gun::port.load()) return gunState(core, id, 0);
        if (core != nullptr && gun::on.load() && gun::on2.load() && static_cast<int>(port) == gun::port2.load()) return gunState(core, id, 1);
        return 0;
    }
    if (device == RETRO_DEVICE_KEYBOARD) {
        return port == 0 && dos::held(id) ? 1 : 0;
    }
    if (device == RETRO_DEVICE_MOUSE) {
        if (port != 0) return 0;
        int buttons = dos::mouseButtons.load();
        switch (id) {
            case RETRO_DEVICE_ID_MOUSE_X: return static_cast<int16_t>(dos::frameDx);
            case RETRO_DEVICE_ID_MOUSE_Y: return static_cast<int16_t>(dos::frameDy);
            case RETRO_DEVICE_ID_MOUSE_LEFT: return (buttons & 1) != 0 ? 1 : 0;
            case RETRO_DEVICE_ID_MOUSE_RIGHT: return (buttons & 2) != 0 ? 1 : 0;
            case RETRO_DEVICE_ID_MOUSE_MIDDLE: return (buttons & 4) != 0 ? 1 : 0;
            case RETRO_DEVICE_ID_MOUSE_WHEELUP: return (buttons & 8) != 0 ? 1 : 0;
            case RETRO_DEVICE_ID_MOUSE_WHEELDOWN: return (buttons & 16) != 0 ? 1 : 0;
            default: return 0;
        }
    }
    if (port > 0 && port < 4 && core != nullptr) {
        // Players 2-4: their own pad's buttons and sticks, read like player 1's.
        if (device == RETRO_DEVICE_ANALOG && (index == RETRO_DEVICE_INDEX_ANALOG_LEFT || index == RETRO_DEVICE_INDEX_ANALOG_RIGHT)) {
            int axis = (index == RETRO_DEVICE_INDEX_ANALOG_RIGHT ? 2 : 0) + (id == RETRO_DEVICE_ID_ANALOG_X ? 0 : 1);
            return static_cast<int16_t>(core->playerAxes[port][axis].load());
        }
        if (device != RETRO_DEVICE_JOYPAD) {
            return 0;
        }
        if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
            int16_t buttons = 0;
            for (unsigned button = 0; button < 16; ++button) {
                if (inputStateCallback(port, device, index, button) != 0) {
                    buttons = static_cast<int16_t>(buttons | (1 << button));
                }
            }
            return buttons;
        }
        return joypadPressed(core, core->playerMask[port].load() | core->playerFrameLatch[port].load(), id);
    }
    if (port == 0 && device == RETRO_DEVICE_ANALOG && core != nullptr && index == RETRO_DEVICE_INDEX_ANALOG_LEFT) {
        return static_cast<int16_t>(id == RETRO_DEVICE_ID_ANALOG_X ? core->analogX.load() : core->analogY.load());
    }
    if (port == 0 && device == RETRO_DEVICE_ANALOG && core != nullptr && index == RETRO_DEVICE_INDEX_ANALOG_RIGHT) {
        return static_cast<int16_t>(id == RETRO_DEVICE_ID_ANALOG_X ? core->analogRX.load() : core->analogRY.load());
    }
    if (port == 0 && device == RETRO_DEVICE_POINTER && core != nullptr && index == 0) {
        switch (id) {
            case RETRO_DEVICE_ID_POINTER_X: return static_cast<int16_t>(core->pointerX.load());
            case RETRO_DEVICE_ID_POINTER_Y: return static_cast<int16_t>(core->pointerY.load());
            case RETRO_DEVICE_ID_POINTER_PRESSED: return core->pointerPressed.load() ? 1 : 0;
            case RETRO_DEVICE_ID_POINTER_COUNT: return core->pointerPressed.load() ? 1 : 0;
            default: return 0;
        }
    }
    if (port != 0 || device != RETRO_DEVICE_JOYPAD || core == nullptr) {
        return 0;
    }
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) {
        // Cores told the frontend takes bitmasks (Flycast, Mupen64Plus-Next) ask for all
        // buttons at once.
        int16_t buttons = 0;
        for (unsigned button = 0; button < 16; ++button) {
            if (inputStateCallback(port, device, index, button) != 0) {
                buttons = static_cast<int16_t>(buttons | (1 << button));
            }
        }
        return buttons;
    }
    return joypadPressed(core, core->inputMask.load() | core->frameLatch.load(), id);
}

// Every press reaches the game as held for at least this many frames (about 67 ms at 60 fps,
// a quick press of a real pad's button), however short the tap.
constexpr int kMinHoldFrames = 4;

// Whether a joypad id is down for a player's button bits.
int16_t joypadPressed(Core* core, int mask, unsigned id) {
    int turbo = gTurboMask.load();
    if (turbo != 0 && (mask & turbo) != 0) {
        // Off for the second half of each press period (60 frames a second).
        uint64_t rate = static_cast<uint64_t>(gTurboRate.load());
        if (((core->framesRun * rate * 2) / 60) & 1) {
            mask &= ~turbo;
        }
    }
    int bit;
    if (core->coreId == "mame2010" || core->coreId == "mame2015") {
        bit = mame2010ButtonBitFor(id);
    } else if (core->coreId == "pce_fast" || core->coreId == "fceumm") {
        // TI/TII · TA/TB (the C and D bits) fire I/II · A/B at the 연사 speed while held
        // (0.0.365; 15 a second, 2 frames on and 2 off, before), or press them plainly while
        // 연사 is switched off. The cores' own turbo stays unused (X/Y unpressed).
        uint64_t rate = static_cast<uint64_t>(gTurboRate.load());
        bool turbo = !gFixedTurbo.load() || (((core->framesRun * rate * 2) / 60) & 1) == 0;
        if (id == RETRO_DEVICE_ID_JOYPAD_A) {
            return ((mask & kButtonA) != 0 || (turbo && (mask & kButtonC) != 0)) ? 1 : 0;
        }
        if (id == RETRO_DEVICE_ID_JOYPAD_B) {
            return ((mask & kButtonB) != 0 || (turbo && (mask & kButtonD) != 0)) ? 1 : 0;
        }
        if (id == RETRO_DEVICE_ID_JOYPAD_X || id == RETRO_DEVICE_ID_JOYPAD_Y) {
            return 0;
        }
        bit = buttonBitFor(id, false);
    } else {
        // Handheld/console pads map A/B/X/Y/L/R one to one (X and Y use the C and D bits).
        bool console = core->coreId == "gba" || core->coreId == "snes9x" || core->coreId == "fceumm" ||
                       core->coreId == "genesis_plus_gx" || core->coreId == "ppsspp" ||
                       core->coreId == "pcsx_rearmed" || core->coreId == "swanstation" || core->coreId == "play" || core->coreId == "pcee2" ||
                       core->coreId == "melonds" || core->coreId == "mupen64plus_next" || core->coreId == "flycast" ||
                       core->coreId == "wswan" || core->coreId == "ngp" || core->coreId == "picodrive" ||
                       core->coreId == "yabasanshiro" || core->coreId == "citra" || core->coreId == "cemu" || core->coreId == "dolphin" ||
                       core->coreId == "dosbox_pure" || core->coreId == "bluemsx" || core->coreId == "vita3k" ||
                       core->coreId == "mednafen_saturn";
        // Beetle Saturn reads C from R and Z from L, YabaSanshiro the other way round: the
        // pad's C and Z keep their places on either engine (0.0.404).
        if (core->coreId == "mednafen_saturn") {
            if (id == RETRO_DEVICE_ID_JOYPAD_L) id = RETRO_DEVICE_ID_JOYPAD_R;
            else if (id == RETRO_DEVICE_ID_JOYPAD_R) id = RETRO_DEVICE_ID_JOYPAD_L;
        }
        bit = buttonBitFor(id, !console);
    }
    return (mask & bit) != 0 ? 1 : 0;
}

// ---- Emulation thread ------------------------------------------------------

// Makes the context the core draws with, plus an offscreen surface to keep it current
// while no window is attached, and the framebuffer it renders into.
bool setUpHwContext(Core* core) {
    if (core->vk != nullptr) {
        if (!vkhw::init(core->vk)) {
            LOGE("Could not set up Vulkan");
            return false;
        }
        crash::appendContext(", renderer vulkan");
        core->hwReady = true;
        if (core->hw.context_reset != nullptr) {
            core->hw.context_reset();
        }
        return true;
    }
    core->eglDisplay = gGl.GetDisplay(nullptr);
    if (core->eglDisplay == nullptr || !gGl.Initialize(core->eglDisplay, nullptr, nullptr)) {
        LOGE("eglInitialize failed");
        return false;
    }
    const gl::EGLint configAttribs[] = {gl::EGL_RED_SIZE, 8, gl::EGL_GREEN_SIZE, 8, gl::EGL_BLUE_SIZE, 8,
                                        gl::EGL_ALPHA_SIZE, 8, gl::EGL_SURFACE_TYPE, gl::EGL_WINDOW_BIT | gl::EGL_PBUFFER_BIT,
                                        gl::EGL_RENDERABLE_TYPE, gl::EGL_OPENGL_ES3_BIT, gl::EGL_NONE};
    gl::EGLint count = 0;
    if (!gGl.ChooseConfig(core->eglDisplay, configAttribs, &core->eglConfig, 1, &count) || count < 1) {
        LOGE("No OpenGL ES 3 config");
        return false;
    }
    const gl::EGLint contextAttribs[] = {gl::EGL_CONTEXT_CLIENT_VERSION, 3, gl::EGL_NONE};
    core->eglContext = gGl.CreateContext(core->eglDisplay, core->eglConfig, nullptr, contextAttribs);
    const gl::EGLint pbufferAttribs[] = {gl::EGL_WIDTH, 16, gl::EGL_HEIGHT, 16, gl::EGL_NONE};
    core->eglPbuffer = gGl.CreatePbufferSurface(core->eglDisplay, core->eglConfig, pbufferAttribs);
    if (core->eglContext == nullptr || core->eglPbuffer == nullptr ||
        !gGl.MakeCurrent(core->eglDisplay, core->eglPbuffer, core->eglPbuffer, core->eglContext)) {
        LOGE("Could not create the OpenGL ES context");
        return false;
    }
    int width = static_cast<int>(core->maxWidth > 0 ? core->maxWidth : 1024);
    int height = static_cast<int>(core->maxHeight > 0 ? core->maxHeight : 1024);
    // Play! reports room for 8x its 640x448 output, far more than the 1x it renders.
    int cap = core->coreId == "play" ? 2048 : 4096;
    width = width > cap ? cap : width;
    height = height > cap ? cap : height;
    gGl.GenTextures(1, &core->fboTexture);
    gGl.BindTexture(gl::GL_TEXTURE_2D, core->fboTexture);
    gGl.TexParameteri(gl::GL_TEXTURE_2D, gl::GL_TEXTURE_MIN_FILTER, gl::GL_LINEAR);
    gGl.TexParameteri(gl::GL_TEXTURE_2D, gl::GL_TEXTURE_MAG_FILTER, gl::GL_LINEAR);
    gGl.TexImage2D(gl::GL_TEXTURE_2D, 0, gl::GL_RGBA8, width, height, 0, gl::GL_RGBA, gl::GL_UNSIGNED_BYTE, nullptr);
    gGl.GenFramebuffers(1, &core->fbo);
    gGl.BindFramebuffer(gl::GL_FRAMEBUFFER, core->fbo);
    gGl.FramebufferTexture2D(gl::GL_FRAMEBUFFER, gl::GL_COLOR_ATTACHMENT0, gl::GL_TEXTURE_2D, core->fboTexture, 0);
    if (core->hw.depth || core->hw.stencil) {
        gGl.GenRenderbuffers(1, &core->fboDepth);
        gGl.BindRenderbuffer(gl::GL_RENDERBUFFER, core->fboDepth);
        gGl.RenderbufferStorage(gl::GL_RENDERBUFFER, gl::GL_DEPTH24_STENCIL8, width, height);
        gGl.FramebufferRenderbuffer(gl::GL_FRAMEBUFFER, gl::GL_DEPTH_STENCIL_ATTACHMENT, gl::GL_RENDERBUFFER, core->fboDepth);
    }
    if (gGl.CheckFramebufferStatus(gl::GL_FRAMEBUFFER) != gl::GL_FRAMEBUFFER_COMPLETE) {
        LOGE("Framebuffer incomplete");
        return false;
    }
    core->fboWidth = width;
    core->fboHeight = height;
    core->hwReady = true;
    if (core->hw.context_reset != nullptr) {
        core->hw.context_reset();
    }
    return true;
}

// Follows the window Java hands over: a new EGL surface for a new window, the
// offscreen one while there is none. The bridge holds its own reference to the
// window it draws into, so Java releasing its one does not pull it away mid-frame.
void bindHwWindow(Core* core) {
    ANativeWindow* wanted;
    {
        std::lock_guard<std::mutex> lock(core->videoMutex);
        wanted = core->window;
        if (wanted != nullptr) {
            ANativeWindow_acquire(wanted);
        }
    }
    if (core->vk != nullptr) {
        vkhw::setWindow(core->vk, wanted);
        if (wanted != nullptr) {
            ANativeWindow_release(wanted);
        }
        return;
    }
    if (wanted == core->eglWindow) {
        if (wanted != nullptr) {
            ANativeWindow_release(wanted);
        }
        return;
    }
    if (core->eglWindowSurface != nullptr) {
        gGl.MakeCurrent(core->eglDisplay, core->eglPbuffer, core->eglPbuffer, core->eglContext);
        gGl.DestroySurface(core->eglDisplay, core->eglWindowSurface);
        core->eglWindowSurface = nullptr;
    }
    if (core->eglWindow != nullptr) {
        ANativeWindow_release(core->eglWindow);
    }
    core->eglWindow = wanted;
    if (wanted == nullptr) {
        return;
    }
    gl::EGLint format = 0;
    gGl.GetConfigAttrib(core->eglDisplay, core->eglConfig, gl::EGL_NATIVE_VISUAL_ID, &format);
    ANativeWindow_setBuffersGeometry(wanted, 0, 0, format);
    core->eglWindowSurface = gGl.CreateWindowSurface(core->eglDisplay, core->eglConfig, wanted, nullptr);
    if (core->eglWindowSurface == nullptr ||
        !gGl.MakeCurrent(core->eglDisplay, core->eglWindowSurface, core->eglWindowSurface, core->eglContext)) {
        LOGE("Could not draw into the window");
        if (core->eglWindowSurface != nullptr) {
            gGl.DestroySurface(core->eglDisplay, core->eglWindowSurface);
            core->eglWindowSurface = nullptr;
        }
        gGl.MakeCurrent(core->eglDisplay, core->eglPbuffer, core->eglPbuffer, core->eglContext);
        return;
    }
    // The emulation thread paces frames itself.
    gGl.SwapInterval(core->eglDisplay, 0);
    // Show the last frame straight away, e.g. while paused after a rotation.
    presentHwFrame(core);
}

// Runs a call Java queued for the GL thread.
void runPendingJob(Core* core) {
    std::function<bool()> job;
    {
        std::lock_guard<std::mutex> lock(core->jobMutex);
        if (!core->job) {
            return;
        }
        job = core->job;
        core->job = nullptr;
    }
    bool result;
    {
        std::lock_guard<std::mutex> lock(core->coreMutex);
        result = job();
    }
    {
        std::lock_guard<std::mutex> lock(core->jobMutex);
        core->jobResult = result;
        core->jobDone = true;
    }
    core->jobCv.notify_all();
}

// On the way out a hardware-rendered core saves, lets go of its GL objects and
// unloads while the context is still current. context_destroy comes before
// unload, as in RetroArch: PPSSPP frees the object context_destroy uses when it
// unloads the game.
void tearDownHw(Core* core) {
    if (!core->hwReady) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(core->coreMutex);
        if (core->gameLoaded) {
            if (autoState(core)) {
                saveState(core);
            }
            saveSram(core);
            if (core->hw.context_destroy != nullptr) {
                core->hw.context_destroy();
            }
            core->retroUnloadGame();
            core->gameLoaded = false;
        }
    }
    if (core->vk != nullptr) {
        vkhw::shutdown(core->vk);
        core->hwReady = false;
        return;
    }
    if (core->fbo != 0) gGl.DeleteFramebuffers(1, &core->fbo);
    if (core->fboTexture != 0) gGl.DeleteTextures(1, &core->fboTexture);
    if (core->fboDepth != 0) gGl.DeleteRenderbuffers(1, &core->fboDepth);
    core->fbo = core->fboTexture = core->fboDepth = 0;
    gGl.MakeCurrent(core->eglDisplay, nullptr, nullptr, nullptr);
    if (core->eglWindowSurface != nullptr) gGl.DestroySurface(core->eglDisplay, core->eglWindowSurface);
    if (core->eglPbuffer != nullptr) gGl.DestroySurface(core->eglDisplay, core->eglPbuffer);
    if (core->eglContext != nullptr) gGl.DestroyContext(core->eglDisplay, core->eglContext);
    core->eglWindowSurface = core->eglPbuffer = core->eglContext = nullptr;
    if (core->eglWindow != nullptr) {
        ANativeWindow_release(core->eglWindow);
        core->eglWindow = nullptr;
    }
    core->hwReady = false;
}


// Keeps the calling thread on the phone's fast cores (those clocked within 70% of the
// fastest, or 55% where that is a single core): the scheduler otherwise moves it to a
// little core now and then, and that frame runs late. Threads the core starts from it
// later (PPSSPP's renderer) inherit the set, so it is never one core. Phones whose cores
// all run alike are left alone.
void pinToFastCores() {
    long cpus = sysconf(_SC_NPROCESSORS_CONF);
    if (cpus <= 1 || cpus > CPU_SETSIZE) {
        return;
    }
    std::vector<long> maxFreq(static_cast<size_t>(cpus), 0);
    long fastest = 0;
    for (long cpu = 0; cpu < cpus; ++cpu) {
        char path[96];
        snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%ld/cpufreq/cpuinfo_max_freq", cpu);
        FILE* file = fopen(path, "r");
        if (file == nullptr) {
            continue;
        }
        long khz = 0;
        if (fscanf(file, "%ld", &khz) == 1) {
            maxFreq[static_cast<size_t>(cpu)] = khz;
            fastest = khz > fastest ? khz : fastest;
        }
        fclose(file);
    }
    if (fastest <= 0) {
        return;
    }
    cpu_set_t set;
    int chosen = 0;
    for (long percent : {70L, 55L}) {
        CPU_ZERO(&set);
        chosen = 0;
        for (long cpu = 0; cpu < cpus; ++cpu) {
            if (maxFreq[static_cast<size_t>(cpu)] * 100 >= fastest * percent) {
                CPU_SET(static_cast<int>(cpu), &set);
                ++chosen;
            }
        }
        if (chosen >= 2) {
            break;
        }
    }
    if (chosen < 2 || chosen == cpus) {
        return;
    }
    if (sched_setaffinity(0, sizeof(set), &set) == 0) {
        LOGI("emulation thread on %d of %ld cores", chosen, cpus);
    }
}

// Back to every core, for the system to place (균형 · 절전 after 성능).
void unpinCores() {
    long cpus = sysconf(_SC_NPROCESSORS_CONF);
    if (cpus <= 1 || cpus > CPU_SETSIZE) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    for (long cpu = 0; cpu < cpus; ++cpu) {
        CPU_SET(static_cast<int>(cpu), &set);
    }
    sched_setaffinity(0, sizeof(set), &set);
}

// Android's performance hints (API 33+): the emulation thread reports how long each frame
// took against the time it has, and the system raises the CPU clocks before frames run
// late instead of after. Looked up at run time, as the app also runs on older Android.
struct PerformanceHint {
    using GetManager = void* (*)();
    using CreateSession = void* (*)(void*, const int32_t*, size_t, int64_t);
    using UpdateTarget = int (*)(void*, int64_t);
    using ReportActual = int (*)(void*, int64_t);
    using CloseSession = void (*)(void*);
    CreateSession createSession = nullptr;
    UpdateTarget updateTarget = nullptr;
    ReportActual reportActual = nullptr;
    CloseSession closeSession = nullptr;
    void* session = nullptr;
    int64_t targetNs = 0;

    void open(int64_t frameNs) {
        void* android = dlopen("libandroid.so", RTLD_NOW);
        if (android == nullptr) {
            return;
        }
        auto getManager = reinterpret_cast<GetManager>(dlsym(android, "APerformanceHint_getManager"));
        createSession = reinterpret_cast<CreateSession>(dlsym(android, "APerformanceHint_createSession"));
        updateTarget = reinterpret_cast<UpdateTarget>(dlsym(android, "APerformanceHint_updateTargetWorkDuration"));
        reportActual = reinterpret_cast<ReportActual>(dlsym(android, "APerformanceHint_reportActualWorkDuration"));
        closeSession = reinterpret_cast<CloseSession>(dlsym(android, "APerformanceHint_closeSession"));
        void* manager = getManager != nullptr ? getManager() : nullptr;
        if (manager == nullptr || createSession == nullptr || updateTarget == nullptr || reportActual == nullptr ||
            closeSession == nullptr) {
            return;
        }
        int32_t tid = gettid();
        session = createSession(manager, &tid, 1, frameNs);
        targetNs = frameNs;
    }

    void report(int64_t workNs, int64_t frameNs) {
        if (session == nullptr || workNs <= 0) {
            return;
        }
        // Retarget only on a real change (the speed button), not the audio pacing's nudges.
        if (frameNs < targetNs * 9 / 10 || frameNs > targetNs * 11 / 10) {
            updateTarget(session, frameNs);
            targetNs = frameNs;
        }
        reportActual(session, workNs);
    }

    void close() {
        if (session != nullptr) {
            closeSession(session);
            session = nullptr;
        }
    }
};

constexpr size_t kAudioClockFrames = 120;

// The frame rate the core's audio says it runs at, once a couple of seconds of it have
// come out; until then, or while the game is silent with its audio off, the reported one.
double audioClockFps(Core* core, size_t samples) {
    if (core->audioClockSamples.size() != kAudioClockFrames) {
        core->audioClockSamples.assign(kAudioClockFrames, 0);
        core->audioClockIndex = 0;
        core->audioClockSum = 0;
        core->audioClockFilled = 0;
    }
    uint32_t& slot = core->audioClockSamples[core->audioClockIndex];
    core->audioClockSum -= slot;
    slot = static_cast<uint32_t>(samples);
    core->audioClockSum += slot;
    core->audioClockIndex = (core->audioClockIndex + 1) % kAudioClockFrames;
    if (core->audioClockFilled < kAudioClockFrames) {
        core->audioClockFilled++;
    }
    // Until a few frames are in (at the start, or just after a quick save was restored) the
    // last measured rate holds, else the reported one; then the average of what is there.
    double held = core->pacedFps.load() > 0 ? core->pacedFps.load() : core->fps;
    if (core->audioClockFilled < 8 || core->audioClockSum == 0 || core->sampleRate <= 0) {
        return held;
    }
    double measured = static_cast<double>(core->sampleRate) * static_cast<double>(core->audioClockFilled) /
                      static_cast<double>(core->audioClockSum);
    // Anything above 65 is gaps in the audio, not the game's rate; as low as 25 can be a
    // core running more than one video frame per call.
    if (measured < 25.0 || measured > 65.0) {
        return held;
    }
    return measured;
}

// Takes this frame's state into the rewind buffer (every interval frames).
void rewindCapture(Core* core) {
    Rewind& r = *core->rewind;
    if (core->retroSerializeSize == nullptr || core->retroSerialize == nullptr) {
        return;
    }
    if (!r.head.empty() && ++r.counter < r.interval) {
        return;
    }
    r.counter = 0;
    size_t size = core->retroSerializeSize();
    if (size == 0) {
        return;
    }
    r.scratch.resize(size);
    if (!core->retroSerialize(r.scratch.data(), size)) {
        return;
    }
    if (r.head.size() != size) {
        rewindReset(r);
        // Big states are taken less often so the copying stays cheap.
        r.interval = size <= (1u << 20) ? 1 : size <= (4u << 20) ? 2 : size <= (12u << 20) ? 4 : size <= (24u << 20) ? 8 : 15;
        r.maxDeltas = static_cast<size_t>(core->fps * kRewindSeconds / r.interval) + 1;
        r.head.swap(r.scratch);
        return;
    }
    rewindEncode(r.scratch.data(), r.head.data(), size, r.work);
    r.deltas.emplace_back(r.work.begin(), r.work.end());
    r.bytes += r.deltas.back().size();
    r.head.swap(r.scratch);
    while (!r.deltas.empty() && (r.bytes > kRewindBudget || r.deltas.size() > r.maxDeltas)) {
        r.bytes -= r.deltas.front().size();
        r.deltas.pop_front();
    }
}

// Goes one step back (or stays at the oldest state) and loads it.
bool rewindStep(Core* core) {
    Rewind& r = *core->rewind;
    if (r.head.empty() || core->retroUnserialize == nullptr) {
        return false;
    }
    if (!r.deltas.empty()) {
        if (!rewindApply(r.head, r.deltas.back())) {
            rewindReset(r);
            return false;
        }
        r.bytes -= r.deltas.back().size();
        r.deltas.pop_back();
        core->rewoundFrames.fetch_add(static_cast<int>(r.interval));
    }
    r.counter = 0;
    return core->retroUnserialize(r.head.data(), r.head.size());
}

// "@ADDR:VALUE:BYTES[:TYPE[:REPEAT:ADDRESS_STEP:VALUE_STEP[:B]]]" (address in hex, the
// rest in decimal; Cheats.java writes these from RetroArch's address cheats).
static bool parseMemoryCheat(const std::string& code, Core::MemoryCheat& out) {
    if (code.size() < 2 || code[0] != '@') {
        return false;
    }
    std::vector<std::string> parts;
    size_t start = 1;
    while (true) {
        size_t colon = code.find(':', start);
        parts.push_back(code.substr(start, colon == std::string::npos ? std::string::npos : colon - start));
        if (colon == std::string::npos) break;
        start = colon + 1;
    }
    if (parts.size() < 3) {
        return false;
    }
    char* end = nullptr;
    out.address = static_cast<uint32_t>(strtoul(parts[0].c_str(), &end, 16));
    if (end == parts[0].c_str()) return false;
    out.value = static_cast<uint32_t>(strtoul(parts[1].c_str(), &end, 10));
    if (end == parts[1].c_str()) return false;
    out.bytes = atoi(parts[2].c_str());
    if (out.bytes != 1 && out.bytes != 2 && out.bytes != 4) return false;
    if (parts.size() > 3) out.type = atoi(parts[3].c_str());
    if (out.type < 1 || out.type > 7) return false;
    if (parts.size() > 6) {
        out.repeat = static_cast<uint32_t>(strtoul(parts[4].c_str(), nullptr, 10));
        out.addressStep = static_cast<uint32_t>(strtoul(parts[5].c_str(), nullptr, 10));
        out.valueStep = static_cast<uint32_t>(strtoul(parts[6].c_str(), nullptr, 10));
        if (out.repeat < 1) out.repeat = 1;
        if (out.repeat > 4096) out.repeat = 4096;
    }
    if (parts.size() > 7) out.bigEndian = parts[7] == "B";
    return true;
}

// The same steps as RetroArch's cheat_manager_apply_retro_cheats, on RETRO_MEMORY_SYSTEM_RAM.
// Wii 인터넷 (Wiimmfi): the Wiimmfi patcher's string changes (Wiimm's ISO Tools, --wiimmfi),
// made in the Wii's main memory instead of the disc. Every URL or host naming
// nintendowifi.net or sake.gamespy.com is rewritten in place, never longer than it was:
// https:// becomes http:// ("https://naswii." becomes "http://nas."), the domain wiimmfi.de.
std::atomic<bool> gWiimmfi{false};

namespace wiimmfi {
// One C string, rewritten as Wiimm's ISO Tools' --wiimmfi does (patch.c, PatchDomain):
//  - "https" at the start of a string, or followed by "://", loses its "s"; "https://naswii."
//    becomes "http://nas.". A bare "https" counts: some games put the address together from
//    "%s://%s/..." with the scheme in a string of its own.
//  - "<x>.nintendowifi.net" (then the end, '/' or ':') becomes "<x>.wiimmfi.de".
//  - "sake.gamespy.com" becomes "sake.wiimmfi.de".
// Never longer than it was.
bool rewrite(std::string& text) {
    std::string out = text;
    size_t at = 0;
    while ((at = out.find("https", at)) != std::string::npos) {
        bool scheme = out.compare(at + 5, 3, "://") == 0;
        if (at == 0 || scheme) {
            if (scheme && out.compare(at + 8, 7, "naswii.") == 0) {
                out.replace(at, 15, "http://nas.");
            } else {
                out.erase(at + 4, 1);
            }
        }
        at += 4;
    }
    auto domain = [&out](const char* from, size_t keep) {
        size_t pos = 0;
        size_t len = strlen(from);
        while ((pos = out.find(from, pos)) != std::string::npos) {
            size_t after = pos + len;
            if (after == out.size() || out[after] == '/' || out[after] == ':') {
                out.replace(pos + keep, len - keep, "wiimmfi.de");
                pos += keep + 10;
            } else {
                pos += len;
            }
        }
    };
    domain(".nintendowifi.net", 1);
    domain("sake.gamespy.com", 5);
    if (out == text || out.size() > text.size()) return false;
    text = out;
    return true;
}

namespace crash_log {
// What the Wiimmfi patch changed, in the engine log (the first 40 each run).
void note(const std::string& before, const std::string& after) {
    static std::atomic<int> count{0};
    if (count.fetch_add(1) >= 40) return;
    std::string line = "[Mini] Wiimmfi: " + before.substr(0, 80) + " -> " + after.substr(0, 80);
    crash::remember(line.c_str());
}

// Addresses found but left as they are (already Wiimmfi, or not a whole string), each
// once per run, so the log shows what the game holds. Only the scanning thread calls this.
void seen(const std::string& text, bool whole) {
    static std::set<std::string> shown;
    if (shown.size() >= 40 || !shown.insert(text).second) return;
    std::string line = std::string("[Mini] Wiimmfi: ") + (whole ? "found " : "found (not a whole string) ") + text.substr(0, 100);
    crash::remember(line.c_str());
}
}  // namespace crash_log

// Finds the strings around each mention in the memory and rewrites them, padding with NULs.
int patch(uint8_t* ram, size_t size) {
    int changed = 0;
    for (const char* needle : {"nintendowifi.net", "sake.gamespy.com", "https", "wiimmfi.de"}) {
        size_t needleLen = strlen(needle);
        size_t offset = 0;
        while (offset + needleLen <= size) {
            void* hit = memmem(ram + offset, size - offset, needle, needleLen);
            if (hit == nullptr) break;
            size_t at = static_cast<uint8_t*>(hit) - ram;
            size_t start = at;
            while (start > 0 && at - start < 200 && ram[start - 1] >= 0x21 && ram[start - 1] < 0x7F) start--;
            size_t end = at + needleLen;
            while (end < size && end - at < 200 && ram[end] >= 0x21 && ram[end] < 0x7F) end++;
            // A string that ends in a NUL (so it can be shortened). What comes before it only
            // has to be something that is not text: a NUL, or the end of other data.
            bool whole = end < size && ram[end] == 0;
            std::string text(reinterpret_cast<char*>(ram + start), end - start);
            bool address = text.find("nintendowifi") != std::string::npos || text.find("wiimmfi") != std::string::npos ||
                           text.find("gamespy") != std::string::npos;
            std::string before = text;
            size_t length = text.size();
            if (whole && rewrite(text)) {
                memcpy(ram + start, text.data(), text.size());
                memset(ram + start + text.size(), 0, length - text.size());
                changed++;
                crash_log::note(before, text);
            } else if (address) {
                crash_log::seen(before, whole);
            }
            offset = end > at ? end : at + 1;
        }
    }
    return changed;
}
}  // namespace wiimmfi

static void applyMemoryCheats(Core* core) {
    if (core->memoryCheats.empty() || core->retroGetMemoryData == nullptr || core->retroGetMemorySize == nullptr) {
        return;
    }
    // The memory the addresses count in: system RAM, or for DOSBox Pure and FBNeo (whose
    // cheat files were made in RetroArch against their memory maps) the map's system RAM
    // parts one after another.
    std::vector<std::pair<uint8_t*, size_t>> regions;
    if (core->coreId == "dosbox_pure" || core->coreId == "fbneo") {
        std::lock_guard<std::mutex> regionsLock(core->memoryRegionsMutex);
        regions = core->cheatRegions;
    }
    if (regions.empty()) {
        auto* ram = static_cast<uint8_t*>(core->retroGetMemoryData(RETRO_MEMORY_SYSTEM_RAM));
        size_t ramSize = core->retroGetMemorySize(RETRO_MEMORY_SYSTEM_RAM);
        if (ram != nullptr && ramSize > 0) {
            regions.emplace_back(ram, ramSize);
        }
    }
    size_t size = 0;
    for (const auto& region : regions) size += region.second;
    if (size < 4) {
        return;
    }
    auto byteAt = [&regions](size_t at) -> uint8_t* {
        for (const auto& region : regions) {
            if (at < region.second) return region.first + at;
            at -= region.second;
        }
        return nullptr;
    };
    auto read = [&byteAt](size_t at, int bytes, bool big) {
        uint32_t v = 0;
        for (int b = 0; b < bytes; ++b) {
            uint8_t* p = byteAt(at + b);
            v |= static_cast<uint32_t>(p != nullptr ? *p : 0) << (8 * (big ? bytes - 1 - b : b));
        }
        return v;
    };
    bool runNext = true;
    for (const Core::MemoryCheat& cheat : core->memoryCheats) {
        if (!runNext) {
            runNext = true;
            continue;
        }
        size_t at = cheat.address;
        if (at + cheat.bytes > size) {
            if (cheat.type >= 4) runNext = false;
            continue;
        }
        uint32_t current = read(at, cheat.bytes, cheat.bigEndian);
        uint32_t target;
        switch (cheat.type) {
            case 1: target = cheat.value; break;
            case 2: target = current + cheat.value; break;
            case 3: target = current - cheat.value; break;
            case 4: runNext = current == cheat.value; continue;
            case 5: runNext = current != cheat.value; continue;
            case 6: runNext = cheat.value < current; continue;
            case 7: runNext = cheat.value > current; continue;
            default: continue;
        }
        // RetroArch wraps with % mask (0xFF, 0xFFFF, 0xFFFFFFFF), not mask + 1; kept as is.
        uint32_t mask = cheat.bytes == 4 ? 0xFFFFFFFFu : (1u << (8 * cheat.bytes)) - 1;
        for (uint32_t k = 0; k < cheat.repeat; ++k) {
            if (at + cheat.bytes > size) break;
            for (int b = 0; b < cheat.bytes; ++b) {
                uint8_t* p = byteAt(at + b);
                if (p != nullptr) *p = static_cast<uint8_t>(target >> (8 * (cheat.bigEndian ? cheat.bytes - 1 - b : b)));
            }
            target += cheat.valueStep;
            if (mask != 0) target %= mask;
            at = (at + static_cast<size_t>(cheat.addressStep) * cheat.bytes) % size;
        }
    }
}

void runLoop(Core* core) {
    // Stay attached to Java for the whole session: audio goes to Java every frame and
    // attaching for each call is expensive.
    JNIEnv* threadEnv = nullptr;
#ifdef __ANDROID__
    bool attached = core->vm != nullptr && core->vm->AttachCurrentThread(&threadEnv, nullptr) == JNI_OK;
#else
    bool attached = core->vm != nullptr && core->vm->AttachCurrentThread(reinterpret_cast<void**>(&threadEnv), nullptr) == JNI_OK;
#endif
    core->audioPending.reserve(8192);
    if (core->hwRender && !setUpHwContext(core)) {
        // Nothing can be drawn; keep answering Java until the game is closed.
        core->hwRender = false;
        LOGE("Hardware rendering unavailable");
    }
    // Frames run against fixed deadlines, so a long frame or a late wake-up is made up by
    // the frames after it. Sleeping "what is left of this frame" lost that time for good,
    // and the game ran a few percent slow (the audio queue drained, the music dragged).
    // Above the app's other threads, as audio and video depend on this one keeping time.
    setpriority(PRIO_PROCESS, 0, -10);
    // 성능 pins the fast cores; 균형 and 절전 leave the cores to the system. All three tell
    // the system how long each frame took against the time it has (performance hints),
    // which in 균형 lets it pick the lowest clocks that keep the game on time. The mode can
    // change while the game runs (the pause menu, the heat notice): it is checked each frame.
    int powerMode = gPowerMode.load();
    if (powerMode == 0) {
        pinToFastCores();
    }
    PerformanceHint hint;
    hint.open(static_cast<int64_t>(1e9 / core->fps));
    auto deadline = std::chrono::steady_clock::now();
    while (core->running.load()) {
        int nowMode = gPowerMode.load();
        if (nowMode != powerMode) {
            if (nowMode == 0) {
                pinToFastCores();
            } else if (powerMode == 0) {
                unpinCores();
            }
            if ((nowMode == 2) != (powerMode == 2) && core->coreId == "gba") {
                // mGBA's own frame skipping follows 절전 (other cores have nothing to re-read;
                // Vita3K would rebuild its screen filter and stop).
                gVariablesUpdated.store(true);
            }
            powerMode = nowMode;
        }
        auto workStart = std::chrono::steady_clock::now();
        bool ran = false;
        if (core->hwReady) {
            bindHwWindow(core);
            runPendingJob(core);
        }
        double speed = core->speedPercent.load() / 100.0;
        double fps = core->fps;
        if (!core->paused.load()) {
            while (core->coreWaiters.load() > 0 && core->running.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            std::lock_guard<std::mutex> lock(core->coreMutex);
            if (core->coreId == "play" || core->coreId == "pcee2" || core->coreId == "melonds" || core->coreId == "flycast" ||
                core->coreId == "citra" || core->coreId == "dolphin") {
                crash::wrapForeignSegvHandler();
            }
            bool canRewind = core->rewind && !core->resumePending && core->framesRun > 0;
            if (core->rewind && core->rewindClear.exchange(false)) {
                rewindReset(*core->rewind);
            }
            bool held = canRewind && core->rewindHeld.load();
            bool rewound = held && rewindStep(core);
            if (core->coreId == "melonds") dsnet::tick();
            if (core->coreId == "dosbox_pure") dos::deliver();
            disk::tick();
            // Every press is seen for at least this one frame, however short the tap.
            for (int p = 0; p < 4; ++p) {
                unsigned pressed = static_cast<unsigned>((p == 0 ? core->pressLatch : core->playerPressLatch[p]).exchange(0));
                unsigned held = 0;
                for (int bit = 0; bit < 32; ++bit) {
                    if (pressed & (1u << bit)) core->holdUntil[p][bit] = static_cast<long long>(core->framesRun) + kMinHoldFrames;
                    if (core->holdUntil[p][bit] > static_cast<long long>(core->framesRun)) held |= 1u << bit;
                }
                (p == 0 ? core->frameLatch : core->playerFrameLatch[p]).store(static_cast<int>(held));
            }
            if (gun::on.load()) {
                // 보정 쏘기: one sequence per press, counted in frames.
                if (gun::calibLeft > 0) gun::calibLeft--;
                bool calib = ((core->inputMask.load() | core->frameLatch.load()) & kGunCalib) != 0;
                if (calib && !gun::calibHeld && gun::calibLeft == 0) gun::calibLeft = gun::kCalibAim + gun::kCalibDark;
                gun::calibHeld = calib;
                if (gun::calibLeft2 > 0) gun::calibLeft2--;
                bool calib2 = gun::on2.load() && ((core->playerMask[1].load() | core->playerFrameLatch[1].load()) & kGunCalib) != 0;
                if (calib2 && !gun::calibHeld2 && gun::calibLeft2 == 0) gun::calibLeft2 = gun::kCalibAim + gun::kCalibDark;
                gun::calibHeld2 = calib2;
            }
            core->retroRun();
            applyMemoryCheats(core);
            core->framesRun++;
            core->framesCounted.fetch_add(1);
            if (rewound) {
                // Backwards sound is noise; and the frame shouldn't count toward the audio clock.
                core->audioPending.clear();
            } else {
                // These can hand over more (or less) than a frame's audio per call - PPSSPP in
                // some screens, such as Monster Hunter's character creation, which then ran
                // fast with its sound breaking up - so they are paced by the audio they make.
                if (core->coreId == "mupen64plus_next" || core->coreId == "flycast" || core->coreId == "ppsspp" || core->coreId == "dolphin") {
                    fps = audioClockFps(core, core->audioPending.size() / 2);
                    core->pacedFps.store(fps);
                    core->audioMade.fetch_add(core->audioPending.size() / 2);
                }
                if (core->hidePicture.load()) {
                    // The boot behind a hidden picture is not heard either.
                    core->audioPending.clear();
                }
                flushAudio(core);
            }
            if (canRewind && !held) {
                rewindCapture(core);
            }
            ran = true;
            if (core->resumePending) {
                if (core->framesRun >= core->resumeRetryAt && !readyToResume(core) && retryResume(core)) {
                    core->resumeRetryAt = core->framesRun + 10;
                } else if (core->framesRun >= core->resumeRetryAt) {
                    if (resumeState(core) || !retryResume(core)) {
                        core->resumePending = false;
                        core->hidePicture.store(false);
                    } else {
                        core->resumeRetryAt = core->framesRun + (core->coreId == "mame2015" ? 2 : 30);
                    }
                }
            } else if (core->resumeTrialEnd != 0 && core->framesRun >= core->resumeTrialEnd) {
                endResumeTrial(core);
            }
        }
        double pace = 1.0 + core->audioPacePpm.load() / 1e6;
        double frameNs = 1.0 / (fps * speed * pace) * 1e9;
        deadline += std::chrono::nanoseconds(static_cast<int64_t>(frameNs));
        auto now = std::chrono::steady_clock::now();
        if (ran) {
            hint.report(std::chrono::duration_cast<std::chrono::nanoseconds>(now - workStart).count(),
                        static_cast<int64_t>(frameNs));
        }
        if (deadline > now) {
            std::this_thread::sleep_until(deadline);
        } else if (now - deadline > std::chrono::milliseconds(100)) {
            // Too far behind (a game slower than real time, a pause, a save): carry on from
            // here instead of racing through frames to catch up.
            deadline = now;
        }
    }
    {
        std::lock_guard<std::mutex> lock(core->coreMutex);
        endResumeTrial(core);
    }
    hint.close();
    tearDownHw(core);
    if (attached) {
        core->vm->DetachCurrentThread();
    }
    // Wake a Java call still waiting for a job that will not run now.
    {
        std::lock_guard<std::mutex> lock(core->jobMutex);
        if (core->job) {
            core->job = nullptr;
            core->jobResult = false;
            core->jobDone = true;
        }
    }
    core->jobCv.notify_all();
}

// Runs fn with the core locked: directly for software cores, on the emulation
// thread (where the GL context lives) for hardware-rendered ones.
bool callCore(Core* core, const std::function<bool()>& fn) {
    if (!core->hwReady || !core->threadStarted || !core->running.load()) {
        CoreLock lock(core);
        return fn();
    }
    std::unique_lock<std::mutex> lock(core->jobMutex);
    core->jobCv.wait_for(lock, std::chrono::seconds(5), [core] { return !core->job; });
    if (core->job) {
        return false;
    }
    core->job = fn;
    core->jobDone = false;
    if (!core->jobCv.wait_for(lock, std::chrono::seconds(10), [core] { return core->jobDone; })) {
        core->job = nullptr;
        return false;
    }
    return core->jobResult;
}

void* emulationThread(void* arg) {
    crash::useAlternateStack();
    runLoop(static_cast<Core*>(arg));
    return nullptr;
}

void destroyCore(Core* core) {
    // A std::thread still joinable when the Core is deleted would end the process.
    if (core->wiimmfiThread.joinable()) {
        core->wiimmfiRunning.store(false);
        core->wiimmfiThread.join();
    }
    if (core == nullptr) {
        return;
    }
    core->running.store(false);
    if (core->threadStarted) {
        pthread_join(core->thread, nullptr);
        core->threadStarted = false;
    }
    if (core->coreId == "melonds") {
        dsnet::end();
    }
    if (core->coreId == "dolphin") {
        gclan::end();
    }
    if (core->wiimmfiThread.joinable()) {
        core->wiimmfiRunning.store(false);
        core->wiimmfiThread.join();
    }
    stopPresenter(core);
    if (core->window != nullptr) {
        ANativeWindow_release(core->window);
        core->window = nullptr;
    }
    if (core->gameLoaded) {
        if (autoState(core)) {
            saveState(core);
        }
        saveSram(core);
        core->retroUnloadGame();
        core->gameLoaded = false;
    }
    if (core->initialized) {
        core->retroDeinit();
        core->initialized = false;
    }
    if (gCore == core) {
        gCore = nullptr;
    }
    if (core->audioSink != nullptr) {
        ScopedEnv env(core->vm);
        if (env.get() != nullptr) {
            env.get()->DeleteGlobalRef(core->audioSink);
            if (core->audioArray != nullptr) {
                env.get()->DeleteGlobalRef(core->audioArray);
            }
        }
        core->audioSink = nullptr;
        core->audioArray = nullptr;
    }
    // Dolphin's static destructors crash when it is unloaded, so it stays loaded until the
    // game process exits.
    if (core->library != nullptr && !core->keepLibraryLoaded && core->coreId != "dolphin") {
        dlclose(core->library);
        core->library = nullptr;
    }
    delete core;
}

void throwIllegalState(JNIEnv* env, const char* message) {
    jclass cls = env->FindClass("java/lang/IllegalStateException");
    if (cls != nullptr) {
        env->ThrowNew(cls, message);
    }
}

std::string jstringToString(JNIEnv* env, jstring value) {
    if (value == nullptr) {
        return std::string();
    }
    const char* chars = env->GetStringUTFChars(value, nullptr);
    std::string result = chars != nullptr ? chars : "";
    env->ReleaseStringUTFChars(value, chars);
    return result;
}

Core* fromHandle(jlong handle) {
    return reinterpret_cast<Core*>(handle);
}

}  // namespace

extern "C" {

JNIEXPORT jint JNI_OnLoad(JavaVM* vm, void* /*reserved*/) {
    gVm = vm;
    return JNI_VERSION_1_6;
}

JNIEXPORT jlong JNICALL Java_com_example_minigba_NativeGba_create(
        JNIEnv* env, jclass /*cls*/, jobject surface, jstring romPath, jstring saveDir, jstring systemDir,
        jstring saveName, jstring coreId, jobject audioSink) {
    auto* core = new Core();
    core->vm = gVm;
    core->romPath = jstringToString(env, romPath);
    core->saveDir = jstringToString(env, saveDir);
    core->systemDir = jstringToString(env, systemDir);
    core->coreId = jstringToString(env, coreId);
    core->noAutoState = gNoAutoState.load();
    crash::install(core->systemDir, core->coreId, core->romPath);
    openEngineLog(core->coreId);
    gN64NativeTiles = core->coreId == "mupen64plus_next" &&
                      n64RomName(core->romPath).find("STARCRAFT") != std::string::npos;
    std::string requestedName = jstringToString(env, saveName);
    std::string baseName = saveBaseName(requestedName.c_str(), core->romPath);
    core->sramPath = core->saveDir + "/" + baseName + ".sav";
    core->statePath = core->saveDir + "/" + baseName + ".state";

    core->window = ANativeWindow_fromSurface(env, surface);
    if (core->window == nullptr) {
        delete core;
        throwIllegalState(env, "ROM load failure: invalid render surface");
        return 0;
    }

    jclass sinkClass = env->GetObjectClass(audioSink);
    core->audioSink = env->NewGlobalRef(audioSink);
    core->audioConfigure = env->GetMethodID(sinkClass, "configure", "(I)V");
    core->audioWrite = env->GetMethodID(sinkClass, "write", "([SI)I");
    if (core->audioConfigure == nullptr || core->audioWrite == nullptr) {
        env->ExceptionClear();
        destroyCore(core);
        throwIllegalState(env, "Audio initialization failure");
        return 0;
    }

    const char* library = coreLibraryFor(core->coreId);
    if (library == nullptr) {
        LOGE("Unsupported core id: %s", core->coreId.c_str());
    } else {
        core->library = dlopen(library, RTLD_NOW);
        if (core->library == nullptr) {
            LOGE("dlopen core failed: %s", dlerror());
        }
    }
    if (core->library == nullptr || !loadCoreSymbols(core)) {
        destroyCore(core);
        throwIllegalState(env, "Core load failure: selected libretro core was not found or is incomplete");
        return 0;
    }
    if (core->retroApiVersion() != RETRO_API_VERSION) {
        destroyCore(core);
        throwIllegalState(env, "Core load failure: incompatible libretro API version");
        return 0;
    }

    gCore = core;
    dos::reset();
    disk::reset();
    core->retroSetEnvironment(environmentCallback);
    core->retroSetVideoRefresh(videoRefreshCallback);
    core->retroSetAudioSample(audioSampleCallback);
    core->retroSetAudioSampleBatch(audioSampleBatchCallback);
    core->retroSetInputPoll(inputPollCallback);
    core->retroSetInputState(inputStateCallback);
    if (core->coreId == "play") {
        // Play! keeps its data ("Play Data Files": memory cards, settings) under
        // $EXTERNAL_STORAGE, which the app may not write to; give it the save folder.
        std::string dataDir = core->saveDir + "/play";
        mkdir(dataDir.c_str(), 0700);
        setenv("EXTERNAL_STORAGE", dataDir.c_str(), 1);
        // Its emulation thread attaches to Java through a VM pointer its own app sets in
        // JNI_OnLoad, which a dlopen'd core never gets; hand it ours.
        auto setJavaVm = reinterpret_cast<void (*)(JavaVM*)>(
                dlsym(core->library, "_ZN9Framework7CJavaVM9SetJavaVMEP7_JavaVM"));
        if (setJavaVm != nullptr) {
            setJavaVm(gVm);
        } else {
            LOGE("Play! has no CJavaVM::SetJavaVM; its emulation thread cannot start");
        }
    }
    core->retroInit();
    core->initialized = true;

    retro_game_info game{};
    game.path = core->romPath.c_str();
    // DOS: "GAME.ZIP#MINIRUN.BAT" starts that file (one the app puts on C: through the
    // game's save overlay) instead of the core's own start menu.
    std::string dosPath;
    if (core->coreId == "dosbox_pure") {
        std::lock_guard<std::mutex> lock(dos::mutex);
        if (!dos::start.empty()) {
            dosPath = core->romPath + "#" + dos::start;
            game.path = dosPath.c_str();
        }
    }
    if (core->coreId == "melonds" || core->coreId == "mupen64plus_next" || core->coreId == "wswan" || core->coreId == "ngp") {
        // melonDS DS, Mupen64Plus-Next and the Beetle WonderSwan/NeoPop builds report
        // need_fullpath = false and read the game only from data/size (the other cores here
        // open the path themselves), so hand them the file's bytes.
        FILE* rom = fopen(core->romPath.c_str(), "rb");
        if (rom != nullptr) {
            fseek(rom, 0, SEEK_END);
            long size = ftell(rom);
            rewind(rom);
            if (size > 0) {
                core->gameData.resize(static_cast<size_t>(size));
                if (fread(core->gameData.data(), 1, core->gameData.size(), rom) != core->gameData.size()) {
                    core->gameData.clear();
                }
            }
            fclose(rom);
        }
        game.data = core->gameData.empty() ? nullptr : core->gameData.data();
        game.size = core->gameData.size();
    }
    {
        std::lock_guard<std::mutex> lock(gLastCoreProblemMutex);
        gLastCoreProblem.clear();
    }
    if (core->coreId == "dolphin") {
        // 게임큐브 LAN 대전: Dolphin's broadband adapter connects to the relay as it boots.
        const char* tap = gclan::mode() != 0 ? gclan::begin() : "";
        if (*tap != '\0') {
            setenv("MINI_EMULATOR_BBA_TAP", tap, 1);
        } else {
            unsetenv("MINI_EMULATOR_BBA_TAP");
        }
    }
    if (!core->retroLoadGame(&game)) {
        core->keepLibraryLoaded = core->coreId == "mame2010" || core->coreId == "mame2015";
        destroyCore(core);
        std::string message = "ROM load failure: selected file could not be loaded by the core";
        {
            std::lock_guard<std::mutex> lock(gLastCoreProblemMutex);
            if (!gLastCoreProblem.empty()) {
                message += "\n\n" + gLastCoreProblem.substr(0, 800);
            }
        }
        throwIllegalState(env, message.c_str());
        return 0;
    }
    core->gameLoaded = true;
    // FBNeo starts every game with its IPS patches off and lays them on only at a reset
    // (it then loads the game again with them): with the app's Korean patch on, reset once
    // now, before anything else (an automatic save is restored after this).
    if (core->coreId == "fbneo" && core->retroReset != nullptr) {
        const char* ips = dos::option("fbneo-ips");
        if (ips != nullptr && strcmp(ips, "enabled") == 0) {
            core->retroReset();
        }
    }
    core->retroCheatReset = reinterpret_cast<void (*)()>(dlsym(core->library, "retro_cheat_reset"));
    if (core->coreId == "flycast") {
        core->vmuScreens = static_cast<const uint32_t*>(dlsym(core->library, "vmu_lcd_data"));
    }
    core->retroCheatSet = reinterpret_cast<void (*)(unsigned, bool, const char*)>(dlsym(core->library, "retro_cheat_set"));
    // PCSX ReARMed starts with a digital pad; the app shows a DualShock.
    core->retroSetControllerPortDevice =
            reinterpret_cast<void (*)(unsigned, unsigned)>(dlsym(core->library, "retro_set_controller_port_device"));
    if (core->coreId == "pcsx_rearmed" && core->retroSetControllerPortDevice != nullptr) {
        core->retroSetControllerPortDevice(0, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1));
    }
    // SwanStation: a DualShock (its analog pad is subclass 0).
    if (core->coreId == "swanstation" && core->retroSetControllerPortDevice != nullptr) {
        core->retroSetControllerPortDevice(0, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0));
    }
    // Flycast connects nothing until the frontend names each port: a pad (with its VMU) in
    // the first, the others empty. Without it games say the controller was removed and
    // find no VMU to save to.
    // Dolphin: the Wii remote set-up picked for the game (a GameCube disc takes any of
    // them as a GameCube pad).
    if (core->coreId == "dolphin" && core->retroSetControllerPortDevice != nullptr) {
        core->retroSetControllerPortDevice(0, static_cast<unsigned>(gWiiDevice.load()));
    }
    if (core->coreId == "flycast" && core->retroSetControllerPortDevice != nullptr) {
        core->retroSetControllerPortDevice(0, RETRO_DEVICE_JOYPAD);
        for (unsigned port = 1; port < 4; ++port) {
            core->retroSetControllerPortDevice(port, RETRO_DEVICE_NONE);
        }
    }
    // 건슈팅 (0.0.373): the light gun plugged into its port (after the pads above).
    if (gun::on.load() && gun::device.load() != 0 && core->retroSetControllerPortDevice != nullptr) {
        core->retroSetControllerPortDevice(static_cast<unsigned>(gun::port.load()), gun::device.load());
    }
    if (gun::on.load() && gun::on2.load() && gun::device2.load() != 0 && core->retroSetControllerPortDevice != nullptr) {
        core->retroSetControllerPortDevice(static_cast<unsigned>(gun::port2.load()), gun::device2.load());
    }

    retro_system_av_info info{};
    core->retroGetSystemAvInfo(&info);
    if (info.timing.fps > 1.0) {
        core->fps = info.timing.fps;
    }
    if (core->maxWidth == 0 || core->maxHeight == 0) {
        core->maxWidth = info.geometry.max_width;
        core->maxHeight = info.geometry.max_height;
    }
    core->sampleRate = info.timing.sample_rate > 1.0 ? static_cast<int>(info.timing.sample_rate)
                                                      : kDefaultSampleRate;
    configureAudio(core, core->sampleRate);
    midisynth::setRate(core->sampleRate);

    // A game on several discs starts with the disc it was left on in the drive, before its
    // scene comes back (that scene was saved with that disc). Dolphin changes discs on its CPU
    // thread, which isn't running yet: there it happens at the first frame (still before the
    // scene, which waits for frames).
    if (core->coreId != "dolphin") {
        disk::tick();
    }

    // Resume where the player left off: in-game save first, then the quick save.
    loadSram(core);
    if (!autoState(core)) {
        // Nothing to restore.
    } else if (needsFrameBeforeState(core)) {
        core->resumePending = true;
        struct stat st {};
        core->hidePicture.store(core->coreId == "pcee2" && stat(core->statePath.c_str(), &st) == 0);
    } else {
        resumeState(core);
    }

    core->running.store(true);
    // Arcade cores recurse deeply; give the emulation thread far more than the default 1 MB.
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 16 * 1024 * 1024);
    core->threadStarted = pthread_create(&core->thread, &attributes, emulationThread, core) == 0;
    pthread_attr_destroy(&attributes);
    if (!core->threadStarted) {
        core->running.store(false);
        destroyCore(core);
        throwIllegalState(env, "ROM load failure: could not start the emulation thread");
        return 0;
    }
    if (core->coreId == "melonds") dsnet::begin();
    if (core->coreId == "dolphin" && gWiimmfi.load()) {
        // Every two seconds, off the emulation thread (MEM1 and MEM2 are 88 MB), so code loaded
        // later (Mario Kart Wii's StaticR.rel) and the login address the game assembles in its
        // heap are caught before it goes online. Dolphin announces its memory only once the game
        // runs, so the regions are looked up again on every pass.
        core->wiimmfiRunning.store(true);
        core->wiimmfiThread = std::thread([core]() {
            size_t lastTotal = 0;
            while (core->wiimmfiRunning.load()) {
                std::vector<std::pair<uint8_t*, size_t>> regions;
                {
                    std::lock_guard<std::mutex> regionsLock(core->memoryRegionsMutex);
                    regions = core->memoryRegions;
                }
                if (regions.empty()) {
                    void* ram = core->retroGetMemoryData(RETRO_MEMORY_SYSTEM_RAM);
                    size_t ramSize = core->retroGetMemorySize(RETRO_MEMORY_SYSTEM_RAM);
                    if (ram != nullptr && ramSize > 0) regions.emplace_back(static_cast<uint8_t*>(ram), ramSize);
                }
                size_t total = 0;
                for (const auto& region : regions) total += region.second;
                if (total != lastTotal) {
                    lastTotal = total;
                    char line[120];
                    snprintf(line, sizeof line, "[Mini] Wiimmfi: scanning %zu memory regions, %zu MB", regions.size(), total >> 20);
                    crash::remember(line);
                }
                int changed = 0;
                for (const auto& region : regions) changed += wiimmfi::patch(region.first, region.second);
                if (changed > 0) LOGI("Wiimmfi: %d strings pointed at wiimmfi.de", changed);
                for (int k = 0; k < 20 && core->wiimmfiRunning.load(); k++) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
        });
    }
    return reinterpret_cast<jlong>(core);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSurface(
        JNIEnv* env, jclass /*cls*/, jlong handle, jobject surface) {
    Core* core = fromHandle(handle);
    if (core == nullptr || surface == nullptr) {
        return;
    }
    ANativeWindow* window = ANativeWindow_fromSurface(env, surface);
    if (window == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(core->videoMutex);
        ANativeWindow* old = core->window;
        core->window = window;
        if (old != nullptr) {
            ANativeWindow_release(old);
        }
    }
    // Show the last frame in the new window straight away, e.g. while paused after a rotation.
    {
        std::lock_guard<std::mutex> lock(core->frameMutex);
        if (core->presenterRunning && core->shownWidth != 0) {
            core->frameRedraw = true;
        }
    }
    core->frameCv.notify_one();
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_clearSurface(JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(core->videoMutex);
    if (core->window != nullptr) {
        ANativeWindow_release(core->window);
        core->window = nullptr;
    }
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setInput(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint mask) {
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        int old = core->inputMask.exchange(mask);
        core->pressLatch.fetch_or(mask & ~old);
    }
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_pause(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jboolean paused) {
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        core->paused.store(paused == JNI_TRUE);
    }
}

// Speed is 0.5x, 1x or 2x (50, 100 or 200 percent). Audio is re-opened at the scaled rate,
// so the samples play out at that speed (and pitch).
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSpeedPercent(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint percent) {
    Core* core = fromHandle(handle);
    if (core == nullptr) {
        return;
    }
    int speed = percent >= 200 ? 200 : percent <= 50 ? 50 : 100;
    if (core->speedPercent.exchange(speed) == speed) {
        return;
    }
    configureAudio(core, core->sampleRate * speed / 100);
}

JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_saveNow(JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded) {
        return JNI_FALSE;
    }
    return callCore(core, [core] {
        bool state = autoState(core) && saveState(core);
        bool sram = saveSram(core);
        return state || sram;
    }) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_saveStateNow(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded) {
        return JNI_FALSE;
    }
    return callCore(core, [core] { return saveState(core); }) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_loadStateNow(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded) {
        return JNI_FALSE;
    }
    return callCore(core, [core] {
        if ((needsFrameBeforeState(core) && core->framesRun == 0) || !readyToResume(core)) {
            return false;
        }
        core->resumePending = false;
        core->hidePicture.store(false);
        core->rewindClear.store(true);
        return loadState(core);
    }) ? JNI_TRUE : JNI_FALSE;
}

// Quick save slots the app keeps in files of its own (the list in the pause menu).
JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_saveStateFile(
        JNIEnv* env, jclass /*cls*/, jlong handle, jstring path) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded || path == nullptr) {
        return JNI_FALSE;
    }
    std::string target = jstringToString(env, path);
    return callCore(core, [core, target] { return saveStateTo(core, target); }) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_loadStateFile(
        JNIEnv* env, jclass /*cls*/, jlong handle, jstring path) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded || path == nullptr) {
        return JNI_FALSE;
    }
    std::string source = jstringToString(env, path);
    return callCore(core, [core, source] {
        if ((needsFrameBeforeState(core) && core->framesRun == 0) || !readyToResume(core)) {
            return false;
        }
        core->resumePending = false;
        core->hidePicture.store(false);
        core->rewindClear.store(true);
        return loadStateFrom(core, source);
    }) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_saveSramNow(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded) {
        return JNI_FALSE;
    }
    return callCore(core, [core] { return saveSram(core); }) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_reset(JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded || core->retroReset == nullptr) {
        return;
    }
    callCore(core, [core] {
        core->retroReset();
        core->rewindClear.store(true);
        return true;
    });
}

// The 되감기 setting: keeps (or drops) the rewind buffer.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setRewindEnabled(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jboolean enabled) {
    Core* core = fromHandle(handle);
    if (core == nullptr) {
        return;
    }
    CoreLock lock(core);
    if (enabled == JNI_TRUE) {
        if (!core->rewind) {
            core->rewind.reset(new Rewind());
        }
    } else {
        core->rewind.reset();
        core->rewindHeld.store(false);
    }
}

// While held the game runs backwards, one stored step per frame.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setRewinding(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jboolean held) {
    Core* core = fromHandle(handle);
    if (core == nullptr) {
        return;
    }
    if (held == JNI_TRUE && !core->rewindHeld.load()) {
        core->rewoundFrames.store(0);
    }
    core->rewindHeld.store(held == JNI_TRUE);
}

// Seconds gone back since the button went down.
JNIEXPORT jfloat JNICALL Java_com_example_minigba_NativeGba_rewoundSeconds(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || core->fps <= 0) {
        return 0.0f;
    }
    return static_cast<jfloat>(core->rewoundFrames.load() / core->fps);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPspLanguage(
        JNIEnv* env, jclass /*cls*/, jlong handle, jstring language) {
    std::string value = jstringToString(env, language);
    if (value != "Korean" && value != "English" && value != "Japanese") {
        return;
    }
    Core* core = fromHandle(handle);
    if (core == nullptr) {
        gPspLanguage = value;
        return;
    }
    if (!core->gameLoaded || core->retroReset == nullptr) {
        return;
    }
    // The PSP game reads the language while it runs, so restart it; the next frame's
    // retro_run picks up the new value before any game code runs.
    callCore(core, [core, value] {
        gPspLanguage = value;
        gVariablesUpdated.store(true);
        core->retroReset();
        return true;
    });
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setNdsLayout(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint layout) {
    int value = layout >= 0 && layout <= 2 ? layout : 0;
    if (gNdsLayout.exchange(value) != value && fromHandle(handle) != nullptr) {
        // melonDS DS lays its screens out again when it sees the option change.
        gVariablesUpdated.store(true);
    }
}

// PSP rendering scale (1-3) for the next game created; the window's buffers are sized
// when the game starts, so a change takes a restart.
// The cheats that are on, replacing the ones set before (an empty array turns them all off).
// Some engines (mGBA) ignore the enabled flag and keep every code they are given, so only
// the codes that are on are passed, after a reset.
JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_setCheats(
        JNIEnv* env, jclass /*cls*/, jlong handle, jobjectArray codes) {
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded || core->retroCheatReset == nullptr || core->retroCheatSet == nullptr) {
        return JNI_FALSE;
    }
    std::vector<std::string> list;
    jsize count = codes == nullptr ? 0 : env->GetArrayLength(codes);
    for (jsize k = 0; k < count; ++k) {
        auto code = static_cast<jstring>(env->GetObjectArrayElement(codes, k));
        if (code != nullptr) {
            list.push_back(jstringToString(env, code));
            env->DeleteLocalRef(code);
        }
    }
    return callCore(core, [core, list] {
        core->retroCheatReset();
        core->memoryCheats.clear();
        unsigned index = 0;
        for (const std::string& code : list) {
            Core::MemoryCheat memory;
            if (parseMemoryCheat(code, memory)) {
                core->memoryCheats.push_back(memory);
            } else if (!code.empty() && code[0] != '@') {
                core->retroCheatSet(index++, true, code.c_str());
            }
        }
        return true;
    }) ? JNI_TRUE : JNI_FALSE;
}

// 모션: on for the next game created (the cores ask for the sensors as they start).
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setMotionEnabled(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    motion::enabled.store(on == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setMotion(JNIEnv* /*env*/, jclass /*cls*/, jfloat ax, jfloat ay, jfloat az, jfloat gx, jfloat gy, jfloat gz) {
    motion::value[0].store(ax);
    motion::value[1].store(ay);
    motion::value[2].store(az);
    motion::value[3].store(gx);
    motion::value[4].store(gy);
    motion::value[5].store(gz);
}

// 게임큐브 LAN 대전 for the next game: 0 off, 1 host, 2 guest of host.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setGcLan(JNIEnv* env, jclass /*cls*/, jint mode, jstring host) {
    const char* text = host ? env->GetStringUTFChars(host, nullptr) : nullptr;
    gclan::configure(mode, text);
    if (text) env->ReleaseStringUTFChars(host, text);
}

// Phones in the LAN room besides this one.
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_gcLanPeers(JNIEnv* /*env*/, jclass /*cls*/) {
    return gclan::peers();
}

// Wii 인터넷 (Wiimmfi) for the next game.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiiLink(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gWiiLink.store(on == JNI_TRUE);
}

// Wii 친구끼리: the room Dolphin points the Wi-Fi Connection at (cores/patches/dolphin-mini-wfc.patch
// reads MINI_EMULATOR_WFC), or none.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiiRoom(JNIEnv* env, jclass /*cls*/, jstring address) {
    std::string value = address == nullptr ? "" : jstringToString(env, address);
    if (value.empty()) {
        unsetenv("MINI_EMULATOR_WFC");
    } else {
        setenv("MINI_EMULATOR_WFC", value.c_str(), 1);
    }
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiimmfi(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gWiimmfi.store(on == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSaturnOptions(JNIEnv* /*env*/, jclass /*cls*/, jboolean interpreter, jboolean hleBios, jint polygon) {
    gSsInterpreter.store(interpreter == JNI_TRUE);
    gSsHleBios.store(hleBios == JNI_TRUE);
    gSsPolygon.store(polygon >= 0 && polygon <= 2 ? polygon : 0);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiiPointer(JNIEnv* /*env*/, jclass /*cls*/, jboolean stick) {
    gWiiPointerStick.store(stick == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setDolphinVideo(JNIEnv* /*env*/, jclass /*cls*/, jint scale, jint aspect) {
    gDolphinScale.store(scale >= 1 && scale <= 3 ? scale : 1);
    gDolphinAspect.store(aspect >= 0 && aspect <= 3 ? aspect : 0);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiiControl(JNIEnv* /*env*/, jclass /*cls*/, jint type) {
    // 0 remote + nunchuk, 1 remote sideways, 2 classic controller
    int device = type == 1 ? ((2 << 8) | RETRO_DEVICE_JOYPAD) : type == 2 ? ((4 << 8) | RETRO_DEVICE_JOYPAD) : ((3 << 8) | RETRO_DEVICE_JOYPAD);
    gWiiDevice.store(device);
}

// [W, H, n, then n times source, left, top, right, bottom]; null or empty: off.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setScreenFx(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint mode, jint strength) {
    gScreenFx.store(mode >= 0 && mode <= 4 ? mode : 0);
    gScreenFxStrength.store(strength < 0 ? 0 : strength > 100 ? 100 : strength);
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        {
            std::lock_guard<std::mutex> lock(core->frameMutex);
            core->frameRedraw = true;
        }
        core->frameCv.notify_all();
    }
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setDsLayout(
        JNIEnv* env, jclass /*cls*/, jlong handle, jintArray spec) {
    std::vector<dslayout::Blit> blits;
    unsigned w = 0;
    unsigned h = 0;
    jsize length = spec == nullptr ? 0 : env->GetArrayLength(spec);
    if (length >= 3) {
        std::vector<jint> v(static_cast<size_t>(length));
        env->GetIntArrayRegion(spec, 0, length, v.data());
        int n = v[2];
        if (v[0] > 0 && v[1] > 0 && n > 0 && n <= 8 && length >= 3 + n * 5) {
            w = static_cast<unsigned>(v[0]);
            h = static_cast<unsigned>(v[1]);
            for (int k = 0; k < n; ++k) {
                const jint* b = &v[static_cast<size_t>(3 + k * 5)];
                blits.push_back({b[0], b[1], b[2], b[3], b[4]});
            }
        }
    }
    {
        std::lock_guard<std::mutex> lock(gDsLayoutMutex);
        gDsBlits = blits;
        gDsCanvasW = blits.empty() ? 0 : w;
        gDsCanvasH = blits.empty() ? 0 : h;
    }
    // Shown again at once (also while paused).
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        {
            std::lock_guard<std::mutex> lock(core->frameMutex);
            core->frameRedraw = true;
        }
        core->frameCv.notify_all();
    }
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setN3dsLayout(
        JNIEnv* env, jclass /*cls*/, jlong handle, jstring spec, jboolean swap) {
    std::string value;
    if (spec != nullptr) {
        const char* chars = env->GetStringUTFChars(spec, nullptr);
        if (chars != nullptr) {
            value = chars;
            env->ReleaseStringUTFChars(spec, chars);
        }
    }
    bool changed;
    {
        std::lock_guard<std::mutex> lock(gN3dsLayoutMutex);
        changed = gN3dsLayoutSpec != value;
        gN3dsLayoutSpec = value;
    }
    changed |= gN3dsSwap.exchange(swap == JNI_TRUE) != (swap == JNI_TRUE);
    if (changed && fromHandle(handle) != nullptr) {
        gVariablesUpdated.store(true);
    }
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPs2Patches(JNIEnv* /*env*/, jclass /*cls*/, jboolean widescreen, jboolean noInterlacing) {
    gPs2Widescreen.store(widescreen == JNI_TRUE);
    gPs2NoInterlacing.store(noInterlacing == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setCitraAsync(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gCitraAsync.store(on == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setCitraVulkan(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gCitraVulkan.store(on == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setFixedTurbo(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gFixedTurbo.store(on == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setTurbo(JNIEnv* /*env*/, jclass /*cls*/, jint mask, jint rate) {
    gTurboMask.store(mask);
    gTurboRate.store(rate < 1 ? 1 : rate > 30 ? 30 : rate);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setRotationMode(JNIEnv* /*env*/, jclass /*cls*/, jint mode) {
    gRotationMode.store(mode >= 0 && mode <= 2 ? mode : 0);
}

// The quarter turn the running arcade core asked for (SET_ROTATION), -1 when none.
// VMU 화면 (0.0.367): VMU A1's 48x32 screen into dots (48*32 bytes, 1 where a dot is lit,
// rows from the top). Returns how many dots are lit, or -1 when there is no VMU screen.
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_vmuScreen(JNIEnv* env, jclass /*cls*/, jlong handle, jbyteArray dots) {
    Core* core = fromHandle(handle);
    if (core == nullptr || core->vmuScreens == nullptr || dots == nullptr || env->GetArrayLength(dots) < 48 * 32) {
        return -1;
    }
    jbyte out[48 * 32];
    int lit = 0;
    for (int i = 0; i < 48 * 32; ++i) {
        // Black (0) where Flycast's decoded LCD is clear, blue where a dot is lit; still all
        // zero before the game first writes the screen.
        bool on = (core->vmuScreens[i] & 0xFFFFFFu) != 0;
        // Flycast keeps the rows bottom first (its own overlay draws them as a texture that
        // way up), so they are turned over here (0.0.368).
        out[(31 - i / 48) * 48 + i % 48] = on ? 1 : 0;
        lit += on ? 1 : 0;
    }
    env->SetByteArrayRegion(dots, 0, 48 * 32, out);
    return lit;
}

// 건슈팅 (0.0.373): before the game starts, the gun's port, that port's device (0 leaves it)
// and whether it took the pad's place there.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setGun(JNIEnv* /*env*/, jclass /*cls*/, jboolean on, jint port, jint device, jboolean replacesPad) {
    gun::on.store(on == JNI_TRUE);
    gun::port.store(port >= 0 && port < 4 ? port : 0);
    gun::device.store(static_cast<unsigned>(device));
    gun::replacesPad.store(replacesPad == JNI_TRUE);
    gun::aimed.store(false);
}

// Where the gun points, -0x7fff..0x7fff across and down the picture.
// (0.0.387) 2P 총: on / off, its port and device (set before the game starts).
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setGun2(JNIEnv* /*env*/, jclass /*cls*/, jboolean on, jint port, jint device) {
    gun::on2.store(on == JNI_TRUE);
    gun::port2.store(port >= 0 && port < 4 ? port : 1);
    gun::device2.store(static_cast<unsigned>(device));
    gun::aimed2.store(false);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setGunAim2(JNIEnv* /*env*/, jclass /*cls*/, jint x, jint y) {
    gun::x2.store(x < -0x7fff ? -0x7fff : x > 0x7fff ? 0x7fff : x);
    gun::y2.store(y < -0x7fff ? -0x7fff : y > 0x7fff ? 0x7fff : y);
    gun::aimed2.store(true);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setGunAim(JNIEnv* /*env*/, jclass /*cls*/, jint x, jint y) {
    gun::x.store(x < -0x7fff ? -0x7fff : x > 0x7fff ? 0x7fff : x);
    gun::y.store(y < -0x7fff ? -0x7fff : y > 0x7fff ? 0x7fff : y);
    gun::aimed.store(true);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setVmuSound(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gVmuSound.store(on == JNI_TRUE);
}

JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_arcadeRotation(JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    return core == nullptr ? -1 : core->requestedRotation.load();
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWonderSwanTall(JNIEnv* /*env*/, jclass /*cls*/, jboolean tall) {
    gWsTall.store(tall == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPspScale(JNIEnv* /*env*/, jclass /*cls*/, jint scale) {
    gPspScale.store(scale >= 1 && scale <= 3 ? scale : 2);
}

// PSP 텍스처 다듬기 (0.0.367): the seven choices of gPspTexture; missing ones are 0.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPspTexture(JNIEnv* env, jclass /*cls*/, jintArray choices) {
    jint values[7] = {};
    if (choices != nullptr) {
        jsize n = env->GetArrayLength(choices);
        env->GetIntArrayRegion(choices, 0, n < 7 ? n : 7, values);
    }
    for (int k = 0; k < 7; ++k) gPspTexture[k].store(values[k]);
}

// 3DS: install a CIA through the Citra core's own installer (a function the core build
// exports for this app), reporting bytes done to the Java callback on this thread. The
// core stays loaded in this process afterwards. Returns Citra's InstallStatus: 0 success,
// 1 cannot open, 2 not found, 3 aborted, 4 invalid, 5 encrypted without a key; -1 when
// the core or its installer is missing.
namespace {
struct CiaProgressContext {
    JNIEnv* env;
    jobject callback;
    jmethodID method;
};

void ciaProgress(void* user, uint64_t done, uint64_t total) {
    auto* ctx = static_cast<CiaProgressContext*>(user);
    if (ctx != nullptr && ctx->callback != nullptr && ctx->method != nullptr) {
        ctx->env->CallVoidMethod(ctx->callback, ctx->method, static_cast<jlong>(done), static_cast<jlong>(total));
        if (ctx->env->ExceptionCheck()) {
            ctx->env->ExceptionClear();
        }
    }
}
}  // namespace

JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_installCia(
        JNIEnv* env, jclass /*cls*/, jstring userDir, jstring ciaPath, jobject callback) {
    static void* library = nullptr;
    if (library == nullptr) {
        library = dlopen("libcitra_libretro_android.so", RTLD_NOW);
        if (library == nullptr) {
            LOGE("dlopen citra failed: %s", dlerror());
            return -1;
        }
    }
    using InstallFn = int (*)(const char*, const char*, void (*)(void*, uint64_t, uint64_t), void*);
    auto install = reinterpret_cast<InstallFn>(dlsym(library, "citra_install_cia"));
    if (install == nullptr) {
        LOGE("citra_install_cia missing from the core");
        return -1;
    }
    CiaProgressContext ctx{env, callback, nullptr};
    if (callback != nullptr) {
        jclass cls = env->GetObjectClass(callback);
        ctx.method = env->GetMethodID(cls, "onProgress", "(JJ)V");
        env->DeleteLocalRef(cls);
    }
    std::string dir = jstringToString(env, userDir);
    std::string path = jstringToString(env, ciaPath);
    // Citra builds its sub paths by plain concatenation ("<user dir>" + "sdmc/"), so the
    // user directory must end with a slash; without it the titles land in a sibling folder
    // named "Citrasdmc" that neither the running core nor the game list ever looks at.
    if (!dir.empty() && dir.back() != '/') {
        dir += '/';
    }
    return install(dir.c_str(), path.c_str(), ciaProgress, &ctx);
}

namespace {
struct WiiUpdateContext {
    JNIEnv* env;
    jobject callback;
    jmethodID method;
};

int wiiUpdateProgress(unsigned long done, unsigned long total, unsigned long long titleId, void* user) {
    auto* ctx = static_cast<WiiUpdateContext*>(user);
    if (ctx == nullptr || ctx->callback == nullptr || ctx->method == nullptr) {
        return 1;
    }
    jboolean go = ctx->env->CallBooleanMethod(ctx->callback, ctx->method, static_cast<jint>(done), static_cast<jint>(total),
                                              static_cast<jlong>(titleId));
    if (ctx->env->ExceptionCheck()) {
        ctx->env->ExceptionClear();
        return 1;
    }
    return go == JNI_TRUE ? 1 : 0;
}
}  // namespace

// Wii 시스템 업데이트 through the Dolphin core (cores/patches/dolphin-mini-wii-update.patch):
// the system titles from Nintendo's servers into <userDir>/Wii, then the SSL certificates
// out of IOS13. Blocking; run it off the main thread, in the app's main process (games run
// in their own). Returns Dolphin's update result (0 updated, 1 already up to date, 5 server,
// 6 download, 7 import failed, 8 cancelled), 100 + that when the certificates were not
// found, -1 when the core or the function is missing.
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_wiiSystemUpdate(
        JNIEnv* env, jclass /*cls*/, jstring userDir, jstring sysDir, jstring region, jobject callback) {
    static void* library = nullptr;
    static std::mutex updateMutex;
    std::lock_guard<std::mutex> lock(updateMutex);
    if (library == nullptr) {
        library = dlopen("libdolphin_libretro_android.so", RTLD_NOW);
        if (library == nullptr) {
            LOGE("dlopen dolphin failed: %s", dlerror());
            return -1;
        }
    }
    using UpdateFn = int (*)(const char*, const char*, const char*, int (*)(unsigned long, unsigned long, unsigned long long, void*), void*);
    auto update = reinterpret_cast<UpdateFn>(dlsym(library, "retro_mini_wii_update"));
    if (update == nullptr) {
        LOGE("retro_mini_wii_update missing from the core");
        return -1;
    }
    WiiUpdateContext ctx{env, callback, nullptr};
    if (callback != nullptr) {
        jclass cls = env->GetObjectClass(callback);
        ctx.method = env->GetMethodID(cls, "onProgress", "(IIJ)Z");
        env->DeleteLocalRef(cls);
    }
    std::string user = jstringToString(env, userDir);
    std::string sys = jstringToString(env, sysDir);
    std::string area = jstringToString(env, region);
    return update(user.c_str(), sys.c_str(), area.c_str(), wiiUpdateProgress, &ctx);
}

namespace {
struct NandImportContext {
    JNIEnv* env;
    jobject callback;
    jmethodID method;
};

int nandImportProgress(int step, int done, int total, void* opaque) {
    auto* ctx = static_cast<NandImportContext*>(opaque);
    if (ctx == nullptr || ctx->callback == nullptr || ctx->method == nullptr) {
        return 1;
    }
    jboolean go = ctx->env->CallBooleanMethod(ctx->callback, ctx->method, static_cast<jint>(step), static_cast<jint>(done), static_cast<jint>(total));
    if (ctx->env->ExceptionCheck()) {
        ctx->env->ExceptionClear();
        return 1;
    }
    return go == JNI_TRUE ? 1 : 0;
}
}  // namespace

// 내 Wii NAND 가져오기 through the Dolphin core (cores/patches/dolphin-mini-wiinand.patch): a
// BootMii nand.bin (keys inside, or keysPath) into <userDir>/Wii. Blocking, off the main
// thread, with no game running. Returns 0 done, 1 not a BootMii backup, 2 keys missing,
// 3 nothing extracted, 4 stopped, -1 the core or the function is missing.
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_wiiImportNand(
        JNIEnv* env, jclass /*cls*/, jstring userDir, jstring sysDir, jstring nandPath, jstring keysPath, jobject callback) {
    static void* library = nullptr;
    static std::mutex importMutex;
    std::lock_guard<std::mutex> lock(importMutex);
    if (library == nullptr) {
        library = dlopen("libdolphin_libretro_android.so", RTLD_NOW);
        if (library == nullptr) {
            LOGE("dlopen dolphin failed: %s", dlerror());
            return -1;
        }
    }
    using ImportFn = int (*)(const char*, const char*, const char*, const char*, int (*)(int, int, int, void*), void*);
    auto import = reinterpret_cast<ImportFn>(dlsym(library, "retro_mini_import_nand"));
    if (import == nullptr) {
        LOGE("retro_mini_import_nand missing from the core");
        return -1;
    }
    NandImportContext ctx{env, callback, nullptr};
    if (callback != nullptr) {
        jclass cls = env->GetObjectClass(callback);
        ctx.method = env->GetMethodID(cls, "onProgress", "(III)Z");
        env->DeleteLocalRef(cls);
    }
    std::string user = jstringToString(env, userDir);
    std::string sys = jstringToString(env, sysDir);
    std::string nand = jstringToString(env, nandPath);
    std::string keys = keysPath == nullptr ? "" : jstringToString(env, keysPath);
    return import(user.c_str(), sys.c_str(), nand.c_str(), keys.c_str(), nandImportProgress, &ctx);
}

namespace {
void* dolphinToolLibrary() {
    static void* library = nullptr;
    static std::mutex libraryMutex;
    std::lock_guard<std::mutex> lock(libraryMutex);
    if (library == nullptr) {
        library = dlopen("libdolphin_libretro_android.so", RTLD_NOW);
        if (library == nullptr) LOGE("dlopen dolphin failed: %s", dlerror());
    }
    return library;
}

struct DiscProgressContext {
    JNIEnv* env;
    jobject callback;
    jmethodID method;
};

int discProgress(long long done, long long total, void* opaque) {
    auto* ctx = static_cast<DiscProgressContext*>(opaque);
    if (ctx == nullptr || ctx->callback == nullptr || ctx->method == nullptr) return 1;
    jboolean go = ctx->env->CallBooleanMethod(ctx->callback, ctx->method, static_cast<jlong>(done), static_cast<jlong>(total));
    if (ctx->env->ExceptionCheck()) {
        ctx->env->ExceptionClear();
        return 1;
    }
    return go == JNI_TRUE ? 1 : 0;
}
}  // namespace

// ISO로 풀기 (cores/patches/dolphin-mini-toiso.patch): the size the plain .iso will have.
JNIEXPORT jlong JNICALL Java_com_example_minigba_NativeGba_dolphinPlainSize(JNIEnv* env, jclass /*cls*/, jstring inPath) {
    void* library = dolphinToolLibrary();
    if (library == nullptr) return -1;
    using SizeFn = long long (*)(const char*);
    auto size = reinterpret_cast<SizeFn>(dlsym(library, "retro_mini_disc_plain_size"));
    if (size == nullptr) {
        LOGE("retro_mini_disc_plain_size missing from the core");
        return -1;
    }
    std::string in = jstringToString(env, inPath);
    return static_cast<jlong>(size(in.c_str()));
}

// The disc unpacked to outPath, blocking (off the main thread).
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_dolphinToPlain(JNIEnv* env, jclass /*cls*/, jstring inPath, jstring outPath, jobject callback) {
    void* library = dolphinToolLibrary();
    if (library == nullptr) return -1;
    using UnpackFn = int (*)(const char*, const char*, int (*)(long long, long long, void*), void*);
    auto unpack = reinterpret_cast<UnpackFn>(dlsym(library, "retro_mini_disc_to_plain"));
    if (unpack == nullptr) {
        LOGE("retro_mini_disc_to_plain missing from the core");
        return -1;
    }
    DiscProgressContext ctx{env, callback, nullptr};
    if (callback != nullptr) {
        jclass cls = env->GetObjectClass(callback);
        ctx.method = env->GetMethodID(cls, "onProgress", "(JJ)Z");
        env->DeleteLocalRef(cls);
    }
    std::string in = jstringToString(env, inPath);
    std::string out = jstringToString(env, outPath);
    return unpack(in.c_str(), out.c_str(), discProgress, &ctx);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setN3dsScale(JNIEnv* /*env*/, jclass /*cls*/, jint scale) {
    gN3dsScale.store(scale >= 1 && scale <= 3 ? scale : 1);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setDsNet(JNIEnv* env, jclass /*cls*/, jint mode, jstring host) {
    gDsNetMode.store(mode >= 0 && mode <= 4 ? mode : 0);
    const char* text = host ? env->GetStringUTFChars(host, nullptr) : nullptr;
    dsnet::configure(mode == 1 || mode == 2 ? mode : 0, text);
    if (text) env->ReleaseStringUTFChars(host, text);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPspAdhoc(JNIEnv* env, jclass /*cls*/, jint mode, jstring server) {
    gPspAdhocMode.store(mode >= 0 && mode <= 2 ? mode : 0);
    const char* text = server ? env->GetStringUTFChars(server, nullptr) : nullptr;
    gPspAdhocServer = text && *text ? text : "127.0.0.1";
    if (text) env->ReleaseStringUTFChars(server, text);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSpeedFirst(JNIEnv* /*env*/, jclass /*cls*/, jboolean fast) {
    gSpeedFirst.store(fast == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSpeedFirstLight(JNIEnv* /*env*/, jclass /*cls*/, jboolean light) {
    gSpeedFirstLight.store(light == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSpeedFirstStrong(JNIEnv* /*env*/, jclass /*cls*/, jboolean strong) {
    gSpeedFirstStrong.store(strong == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setFsr(JNIEnv* /*env*/, jclass /*cls*/, jboolean on) {
    gFsr.store(on == JNI_TRUE);
    vkhw::setFsr(on == JNI_TRUE);
}

// 3D 다듬기 (0.0.369): FXAA, sharpening 0..100 (0 off) and colour (0 as drawn, 1 자연스러운,
// 2 또렷한) for the 3D cores, through OpenGL or Vulkan.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setFx3d(JNIEnv* /*env*/, jclass /*cls*/, jboolean fxaa, jint sharp, jint grade) {
    int s = sharp < 0 ? 0 : sharp > 100 ? 100 : sharp;
    int g = grade >= 0 && grade <= 2 ? grade : 0;
    gFxaa3d.store(fxaa == JNI_TRUE);
    gSharp3d.store(s);
    gGrade3d.store(g);
    vkhw::setFx(fxaa == JNI_TRUE, s, g);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPowerMode(JNIEnv* /*env*/, jclass /*cls*/, jint mode) {
    gPowerMode.store(mode < 0 || mode > 2 ? 0 : mode);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setDsMic(JNIEnv* /*env*/, jclass /*cls*/, jint input, jint button) {
    int newInput = input >= 0 && input <= 2 ? input : 0;
    int newButton = button >= 0 && button <= 2 ? button : 0;
    if (gDsMicInput.exchange(newInput) != newInput | gDsMicButton.exchange(newButton) != newButton) {
        gVariablesUpdated.store(true);
    }
}

JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_isDsMicOn(JNIEnv* /*env*/, jclass /*cls*/) {
    std::lock_guard<std::mutex> lock(mic::mutex);
    return mic::opened != nullptr && mic::opened->active ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_pushMic(JNIEnv* env, jclass /*cls*/, jshortArray samples, jint count) {
    if (samples == nullptr || count <= 0) {
        return;
    }
    jsize length = env->GetArrayLength(samples);
    size_t n = static_cast<size_t>(std::min<jint>(count, length));
    jshort* data = env->GetShortArrayElements(samples, nullptr);
    if (data == nullptr) {
        return;
    }
    mic::push(reinterpret_cast<const int16_t*>(data), n);
    env->ReleaseShortArrayElements(samples, data, JNI_ABORT);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setN64Scale(JNIEnv* /*env*/, jclass /*cls*/, jint scale) {
    gN64Scale.store(scale == 1 ? 1 : 2);
}

// Wii U: where the TV and GamePad pictures go (fractions of the output) and whether the
// output is two TV heights tall; takes effect at once in the running game.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiiuLayout(JNIEnv* env, jclass /*cls*/, jint stack, jfloatArray tv, jfloatArray pad) {
    {
        std::lock_guard<std::mutex> lock(gWiiuLayoutMutex);
        gWiiuStack = stack == 2 ? 2 : 1;
        if (tv != nullptr && env->GetArrayLength(tv) >= 4) env->GetFloatArrayRegion(tv, 0, 4, gWiiuTv);
        if (pad != nullptr && env->GetArrayLength(pad) >= 4) env->GetFloatArrayRegion(pad, 0, 4, gWiiuPad);
    }
    applyWiiuLayout(gCore);
}

// Wii U amiibo: holds the dump at path to the GamePad once the game looks for one (holdMs 0:
// until removed). False when the core has no such call.
JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_wiiuAmiiboTap(JNIEnv* env, jclass /*cls*/, jstring path, jint holdMs, jboolean owner) {
    Core* core = gCore;
    if (core == nullptr || core->cemuAmiiboTap == nullptr || path == nullptr) return JNI_FALSE;
    const char* text = env->GetStringUTFChars(path, nullptr);
    if (text == nullptr) return JNI_FALSE;
    core->cemuAmiiboTap(text, static_cast<unsigned>(holdMs < 0 ? 0 : holdMs), owner == JNI_TRUE ? 1 : 0);
    env->ReleaseStringUTFChars(path, text);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_wiiuAmiiboRemove(JNIEnv* /*env*/, jclass /*cls*/) {
    Core* core = gCore;
    if (core != nullptr && core->cemuAmiiboRemove != nullptr) core->cemuAmiiboRemove();
}

// 0 none, 1 waiting for the game, 2 on the GamePad, 3 its time is over, 4 not a readable
// amiibo, 5 removed, 6 the game never looked for one.
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_wiiuAmiiboState(JNIEnv* /*env*/, jclass /*cls*/) {
    Core* core = gCore;
    return core != nullptr && core->cemuAmiiboState != nullptr ? core->cemuAmiiboState() : 0;
}

// Wii U internal resolution for the next game ("0.5x", "0.75x", "native", "1.5x").
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setWiiuResolution(JNIEnv* env, jclass /*cls*/, jstring value) {
    const char* text = value ? env->GetStringUTFChars(value, nullptr) : nullptr;
    {
        std::lock_guard<std::mutex> lock(gWiiuLayoutMutex);
        gWiiuResolution = text && *text ? text : "native";
    }
    if (text) env->ReleaseStringUTFChars(value, text);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setNoAutoState(JNIEnv* /*env*/, jclass /*cls*/, jboolean off) {
    gNoAutoState.store(off == JNI_TRUE);
}

// {frames run, pictures shown, the frame rate the game is paced at, audio made so far and
// its sample rate (0 for cores not paced by their audio)}.
JNIEXPORT jdoubleArray JNICALL Java_com_example_minigba_NativeGba_frameStats(JNIEnv* env, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    jdouble values[5] = {0, 0, 60, 0, 0};
    if (core != nullptr) {
        values[0] = static_cast<jdouble>(core->framesCounted.load());
        values[1] = static_cast<jdouble>(core->picturesPresented.load());
        double paced = core->pacedFps.load();
        values[2] = paced > 0 ? paced : core->fps;
        values[3] = static_cast<jdouble>(core->audioMade.load());
        values[4] = paced > 0 ? static_cast<jdouble>(core->sampleRate) : 0;
    }
    jdoubleArray out = env->NewDoubleArray(5);
    if (out != nullptr) {
        env->SetDoubleArrayRegion(out, 0, 5, values);
    }
    return out;
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setVulkan(JNIEnv* /*env*/, jclass /*cls*/, jboolean allowed) {
    gVulkanAllowed.store(allowed == JNI_TRUE);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setSharpScaling(JNIEnv* /*env*/, jclass /*cls*/, jboolean sharp) {
    gSharpScaling.store(sharp == JNI_TRUE);
    Core* core = gCore;
    if (core != nullptr) {
        // Show the current frame the new way at once (also while paused).
        {
            std::lock_guard<std::mutex> lock(core->frameMutex);
            if (core->presenterRunning && core->shownWidth != 0) {
                core->frameRedraw = true;
            }
        }
        core->frameCv.notify_one();
    }
}

// Width and height of the game's picture (0 before the first frame), for the screen filters
// that draw one line per game line.
JNIEXPORT jintArray JNICALL Java_com_example_minigba_NativeGba_frameSize(JNIEnv* env, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    jint size[2] = {0, 0};
    if (core != nullptr) {
        if (core->hwRender) {
            size[0] = static_cast<jint>(core->lastWidth);
            size[1] = static_cast<jint>(core->lastHeight);
        } else {
            std::lock_guard<std::mutex> lock(core->frameMutex);
            size[0] = static_cast<jint>(core->shownWidth);
            size[1] = static_cast<jint>(core->shownHeight);
        }
    }
    jintArray result = env->NewIntArray(2);
    if (result != nullptr) {
        env->SetIntArrayRegion(result, 0, 2, size);
    }
    return result;
}

// PSP left stick, each axis -32767..32767.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setAnalog(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint x, jint y) {
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        core->analogX.store(x);
        core->analogY.store(y);
    }
}

// Right stick (PS1 DualShock, PS2), each axis -32767..32767.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setAnalogRight(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint x, jint y) {
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        core->analogRX.store(x);
        core->analogRY.store(y);
    }
}

// Players 2-4 (player 1-3 here, the core's ports): buttons from that player's pad.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPlayerInput(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint player, jint mask) {
    Core* core = fromHandle(handle);
    if (core != nullptr && player > 0 && player < 4) {
        int old = core->playerMask[player].exchange(mask);
        core->playerPressLatch[player].fetch_or(mask & ~old);
    }
}

// Players 2-4: both sticks, -32767..32767.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPlayerAnalog(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint player, jint lx, jint ly, jint rx, jint ry) {
    Core* core = fromHandle(handle);
    if (core != nullptr && player > 0 && player < 4) {
        core->playerAxes[player][0].store(lx);
        core->playerAxes[player][1].store(ly);
        core->playerAxes[player][2].store(rx);
        core->playerAxes[player][3].store(ry);
    }
}

// Connects what the consoles need for players 2-4: pads in the empty ports (GameCube / Wii,
// Dreamcast), DualShocks (PS1), or the 멀티탭 (Super Famicom, Mega Drive; PS1 through its
// core option). Ports already right are left alone, so nothing changes for one player.
void applyPlayerPorts(Core* core, int players, int multitap) {
    auto set = core->retroSetControllerPortDevice;
    const std::string& id = core->coreId;
    if (set != nullptr && (id == "dolphin" || id == "flycast")) {
        unsigned device = id == "dolphin" ? static_cast<unsigned>(gWiiDevice.load()) : RETRO_DEVICE_JOYPAD;
        for (int port = 1; port < 4; ++port) {
            bool want = port < players;
            if (want != (port < core->portsPlayers)) {
                set(port, want ? device : RETRO_DEVICE_NONE);
            }
        }
    } else if (set != nullptr && id == "pcsx_rearmed") {
        for (int port = 1; port < 4; ++port) {
            if (port < players && port >= core->portsPlayers) {
                set(port, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1));
            }
        }
    } else if (set != nullptr && id == "swanstation") {
        for (int port = 1; port < 4; ++port) {
            if (port < players && port >= core->portsPlayers) {
                set(port, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0));
            }
        }
    } else if (set != nullptr && id == "snes9x" && multitap != core->portsMultitap) {
        // Snes9x's multitap in the second port reads ports 1-4 as players 2-5.
        set(1, multitap == 1 ? ((1u << 8) | RETRO_DEVICE_JOYPAD) : RETRO_DEVICE_JOYPAD);
    } else if (set != nullptr && id == "genesis_plus_gx" && multitap != core->portsMultitap) {
        // Team Player in the second port (players 2-5 after the first pad), or EA's 4-Way
        // Play across both (players 1-4); three-button pads, which every such game takes.
        if (multitap == 2) {
            set(0, RETRO_DEVICE_JOYPAD);
            set(1, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 5));
        } else if (multitap == 3) {
            set(0, RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 3));
        } else {
            set(0, RETRO_DEVICE_JOYPAD);
            set(1, RETRO_DEVICE_JOYPAD);
        }
    }
    core->portsPlayers = players;
    core->portsMultitap = multitap;
}

// How many players have a pad and which 멀티탭; handle 0 sets the 멀티탭 for the next game.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPlayers(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint players, jint multitap) {
    if (gMultitap.exchange(multitap) != multitap && handle != 0) {
        gVariablesUpdated.store(true);
    }
    Core* core = fromHandle(handle);
    if (core == nullptr || !core->gameLoaded) {
        return;
    }
    int count = players < 1 ? 1 : players > 4 ? 4 : players;
    for (int player = count; player < 4; ++player) {
        if (player > 0) {
            core->playerMask[player].store(0);
            core->playerPressLatch[player].store(0);
            core->playerFrameLatch[player].store(0);
            for (auto& axis : core->playerAxes[player]) axis.store(0);
        }
    }
    if (count == core->portsPlayers && multitap == core->portsMultitap) {
        return;
    }
    callCore(core, [core, count, multitap] {
        applyPlayerPorts(core, count, multitap);
        return true;
    });
}

// Touch on the game screen: x and y in -32767..32767 across the screen view.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setPointer(
        JNIEnv* /*env*/, jclass /*cls*/, jlong handle, jint x, jint y, jboolean pressed) {
    Core* core = fromHandle(handle);
    if (core != nullptr) {
        core->pointerX.store(x);
        core->pointerY.store(y);
        core->pointerPressed.store(pressed == JNI_TRUE);
    }
}

// DOS: the core options picked for the game and the file to start, before create().
// Options set by name (key, value pairs); clear drops the earlier ones first. The core is
// told options changed, so a running game picks them up (FBNeo applies cheats then).
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setCoreOptions(
        JNIEnv* env, jclass /*cls*/, jobjectArray keys, jobjectArray values, jboolean clear) {
    std::lock_guard<std::mutex> lock(gOptionOverridesMutex);
    std::unordered_map<std::string, std::string> before = gOptionOverrides;
    if (clear == JNI_TRUE) {
        gOptionOverrides.clear();
    }
    jsize n = keys == nullptr ? 0 : env->GetArrayLength(keys);
    for (jsize i = 0; i < n; ++i) {
        auto key = static_cast<jstring>(env->GetObjectArrayElement(keys, i));
        auto value = static_cast<jstring>(env->GetObjectArrayElement(values, i));
        if (key != nullptr && value != nullptr) {
            gOptionOverrides[jstringToString(env, key)] = jstringToString(env, value);
        }
        if (key != nullptr) env->DeleteLocalRef(key);
        if (value != nullptr) env->DeleteLocalRef(value);
    }
    // Only a real change tells the core to read its options again: Vita3K rebuilds its
    // screen filter then, which in the libretro build (no swapchain) made a buffer of size 0
    // and stopped every PS Vita game at start (0.0.316-0.0.326, from the empty reset each
    // game start does).
    if (gOptionOverrides != before) {
        gVariablesUpdated.store(true);
    }
}

// The options the running core listed whose key starts with prefix, as {key, description,
// "a|b|c" choices, value now} for each, one after another.
JNIEXPORT jobjectArray JNICALL Java_com_example_minigba_NativeGba_coreOptions(
        JNIEnv* env, jclass /*cls*/, jlong handle, jstring prefix) {
    Core* core = fromHandle(handle);
    std::vector<std::string> out;
    if (core != nullptr) {
        std::string want = jstringToString(env, prefix);
        std::lock_guard<std::mutex> lock(core->coreMutex);
        for (const std::string& key : core->variableOrder) {
            if (key.compare(0, want.size(), want) != 0) continue;
            std::string now = core->variables[key];
            {
                std::lock_guard<std::mutex> overrides(gOptionOverridesMutex);
                auto it = gOptionOverrides.find(key);
                if (it != gOptionOverrides.end()) now = it->second;
            }
            out.push_back(key);
            out.push_back(core->variableDescs[key]);
            out.push_back(core->variableChoices[key]);
            out.push_back(now);
        }
    }
    jobjectArray array = env->NewObjectArray(static_cast<jsize>(out.size()), env->FindClass("java/lang/String"), nullptr);
    for (size_t i = 0; i < out.size(); ++i) {
        // Cheat files are not always UTF-8 (old Japanese ones): anything else shows as '?'.
        std::string text;
        const std::string& in = out[i];
        for (size_t k = 0; k < in.size();) {
            unsigned char c = static_cast<unsigned char>(in[k]);
            size_t len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : 0;
            bool ok = len > 0 && k + len <= in.size() && c != 0;
            for (size_t m = 1; ok && m < len; ++m) ok = (static_cast<unsigned char>(in[k + m]) & 0xC0) == 0x80;
            if (ok) {
                text.append(in, k, len);
                k += len;
            } else {
                text.push_back('?');
                k += 1;
            }
        }
        jstring s = env->NewStringUTF(text.c_str());
        env->SetObjectArrayElement(array, static_cast<jsize>(i), s);
        env->DeleteLocalRef(s);
    }
    return array;
}

// 3DS 통신: open (host) or join a room; blocks while connecting, so not on the UI thread.
// -1 when this core can't, 0 when the room could not be opened, 1 when joining.
JNIEXPORT jint JNICALL Java_com_example_minigba_NativeGba_n3dsNetStart(JNIEnv* env, jclass /*cls*/, jlong handle, jboolean host,
                                                                       jstring address, jint port, jstring nickname, jstring console,
                                                                       jint maxMembers, jstring game) {
    Core* core = fromHandle(handle);
    if (core == nullptr || core->n3dsNetStart == nullptr) {
        return -1;
    }
    std::string a = address == nullptr ? "" : jstringToString(env, address);
    std::string n = nickname == nullptr ? "" : jstringToString(env, nickname);
    std::string c = console == nullptr ? "" : jstringToString(env, console);
    std::string g = game == nullptr ? "" : jstringToString(env, game);
    return core->n3dsNetStart(host ? 1 : 0, a.c_str(), port, n.c_str(), c.c_str(), maxMembers, g.c_str());
}

// 3DS 통신: {state | (error + 1) << 8, member names one per line}, or null.
JNIEXPORT jobjectArray JNICALL Java_com_example_minigba_NativeGba_n3dsNetStatus(JNIEnv* env, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || core->n3dsNetStatus == nullptr) {
        return nullptr;
    }
    std::vector<char> names(2048, 0);
    int code = core->n3dsNetStatus(names.data(), (int) names.size());
    jobjectArray array = env->NewObjectArray(2, env->FindClass("java/lang/String"), nullptr);
    std::string head = std::to_string(code);
    env->SetObjectArrayElement(array, 0, env->NewStringUTF(head.c_str()));
    env->SetObjectArrayElement(array, 1, env->NewStringUTF(names.data()));
    return array;
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_n3dsNetStop(JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core != nullptr && core->n3dsNetStop != nullptr) {
        core->n3dsNetStop();
    }
}

// PS Vita: what the game asks to be typed, {kind | max << 8, title, text}, or null.
JNIEXPORT jobjectArray JNICALL Java_com_example_minigba_NativeGba_vitaTextRequest(JNIEnv* env, jclass /*cls*/, jlong handle) {
    Core* core = fromHandle(handle);
    if (core == nullptr || core->vitaTextRequest == nullptr) {
        return nullptr;
    }
    std::vector<char> title(512, 0);
    std::vector<char> text(4096, 0);
    int kind = core->vitaTextRequest(title.data(), (int) title.size(), text.data(), (int) text.size());
    if (kind == 0) {
        return nullptr;
    }
    jobjectArray array = env->NewObjectArray(3, env->FindClass("java/lang/String"), nullptr);
    std::string head = std::to_string(kind);
    env->SetObjectArrayElement(array, 0, env->NewStringUTF(head.c_str()));
    env->SetObjectArrayElement(array, 1, env->NewStringUTF(title.data()));
    env->SetObjectArrayElement(array, 2, env->NewStringUTF(text.data()));
    return array;
}

// PS Vita: the typed text (ok) or a cancel, for the request above.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_vitaTextAnswer(JNIEnv* env, jclass /*cls*/, jlong handle, jstring text, jboolean ok) {
    Core* core = fromHandle(handle);
    if (core == nullptr || core->vitaTextAnswer == nullptr) {
        return;
    }
    std::string value = text == nullptr ? "" : jstringToString(env, text);
    core->vitaTextAnswer(value.c_str(), ok ? 1 : 0);
}

// PC-98 MIDI: the SoundFont to play the game's MIDI music on (empty: none), before create().
JNIEXPORT jboolean JNICALL Java_com_example_minigba_NativeGba_setMidiSoundfont(JNIEnv* env, jclass /*cls*/, jstring path) {
    std::string file = path == nullptr ? "" : jstringToString(env, path);
    return midisynth::load(file.c_str()) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setDosOptions(
        JNIEnv* env, jclass /*cls*/, jobjectArray keys, jobjectArray values, jstring start) {
    std::map<std::string, std::string> options;
    jsize count = keys == nullptr || values == nullptr ? 0 : std::min(env->GetArrayLength(keys), env->GetArrayLength(values));
    for (jsize i = 0; i < count; ++i) {
        auto key = static_cast<jstring>(env->GetObjectArrayElement(keys, i));
        auto value = static_cast<jstring>(env->GetObjectArrayElement(values, i));
        if (key != nullptr && value != nullptr) {
            options[jstringToString(env, key)] = jstringToString(env, value);
        }
        if (key != nullptr) env->DeleteLocalRef(key);
        if (value != nullptr) env->DeleteLocalRef(value);
    }
    std::string first = start == nullptr ? "" : jstringToString(env, start);
    std::lock_guard<std::mutex> lock(dos::mutex);
    dos::options.swap(options);
    dos::start = first;
}

// Disk swapping: move to the next disk of a multi-disk game (an .m3u) at the next frame.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_diskNext(JNIEnv* /*env*/, jclass /*cls*/, jlong /*handle*/) {
    disk::nextRequested.store(1);
}

// A disk by number (from 0), at the next frame.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_diskSet(JNIEnv* /*env*/, jclass /*cls*/, jlong /*handle*/, jint which) {
    disk::force.store(true);
    disk::target.store(which);
}

// The disk the next game starts on (from 0; -1 its first), before NativeGba.create.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_setInitialDisk(JNIEnv* /*env*/, jclass /*cls*/, jint which) {
    disk::initial.store(which);
}

// {current disk (from 0), number of disks}; {0, 0} when the game has no disk control.
JNIEXPORT jintArray JNICALL Java_com_example_minigba_NativeGba_diskInfo(JNIEnv* env, jclass /*cls*/, jlong /*handle*/) {
    jint values[2] = {disk::index.load(), disk::available ? disk::count.load() : 0};
    jintArray out = env->NewIntArray(2);
    if (out != nullptr) env->SetIntArrayRegion(out, 0, 2, values);
    return out;
}

// DOS: a key of the on-screen keyboard (a libretro RETROK_ code) going down or up.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_dosKey(
        JNIEnv* /*env*/, jclass /*cls*/, jlong /*handle*/, jint code, jboolean down, jint character) {
    dos::key(static_cast<unsigned>(code), down == JNI_TRUE, static_cast<uint32_t>(character));
}

// DOS: mouse movement since the last call, in mouse units.
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_dosMouseMove(
        JNIEnv* /*env*/, jclass /*cls*/, jlong /*handle*/, jint dx, jint dy) {
    dos::mouseDx.fetch_add(dx);
    dos::mouseDy.fetch_add(dy);
}

// DOS: held mouse buttons (1 left, 2 right, 4 middle, 8 wheel up, 16 wheel down).
JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_dosMouseButtons(
        JNIEnv* /*env*/, jclass /*cls*/, jlong /*handle*/, jint buttons) {
    dos::mouseButtons.store(buttons);
}

JNIEXPORT void JNICALL Java_com_example_minigba_NativeGba_destroy(JNIEnv* /*env*/, jclass /*cls*/, jlong handle) {
    destroyCore(fromHandle(handle));
}

}  // extern "C"
