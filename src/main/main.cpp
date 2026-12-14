// Entry point for WWF No Mercy: Recompiled.
// Minimal launcher: sets up SDL + RT64 (via recompui) + the runtime callbacks, registers
// the game, auto-loads the ROM (no UI launcher yet), and calls recomp::start.
// Adapted from Bomberman Hero: Recompiled's src/main/main.cpp.
#include <cstdio>
#include <cstring>
#include <cassert>
#include <vector>
#include <array>
#include <filesystem>
#include <algorithm>
#include <cmath>
#include <atomic>
#include <fstream>
#include <thread>
#include <set>
#include <chrono>

#define SDL_MAIN_HANDLED
#include "SDL.h"
#include "SDL_syswm.h"
#ifdef __APPLE__
#include "SDL_metal.h"
#endif
#include "nfd.h"

#include "ultramodern/ultra64.h"
#include "ultramodern/ultramodern.hpp"
#include "recompui/recompui.h"
#include "recompui/renderer.h"
#include "recompui/config.h"
#include "recompui/program_config.h"
#include "util/file.h"
#include "recompinput/recompinput.h"
#include "recompinput/profiles.h"
#include "recompinput/input_events.h"
#include "recompinput/input_state.h"
#include "recompinput/players.h"
#include "librecomp/conversion.hpp"
#include "librecomp/bundled_packs.hpp"
#include "librecomp/game.hpp"
#include "librecomp/rsp.hpp"
#include "librecomp/helpers.hpp"
#include "librecomp/overlays.hpp"
#include "librecomp/addresses.hpp" // recomp::alloc (conversion codes export)
#include "ovl_patches.hpp"
#include "conversion_music.h"
#include "icon_bytes.h"
#include "logo_bytes.h"
#include "../../lib/RecompFrontend/recompui/src/elements/ui_image.h"
#ifdef _WIN32
#include "renderdoc_app.h" // [wcw] RenderDoc in-app capture API (diagnostic)
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <timeapi.h>
#pragma comment(lib, "winmm.lib") // timeBeginPeriod
#include <io.h>
#include <fcntl.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <dbghelp.h>
#include <exception>
#include <cstdlib>
#pragma comment(lib, "dbghelp.lib")

// DIAGNOSTIC: print one resolved stack frame (module!symbol+off or module+off).
static void wcw_print_frame(HANDLE proc, int i, DWORD64 addr) {
    char symbuf[sizeof(SYMBOL_INFO) + 512];
    SYMBOL_INFO* sym = (SYMBOL_INFO*)symbuf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 511;
    char modname[MAX_PATH] = "?";
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)addr, &mod) && mod) {
        char full[MAX_PATH];
        if (GetModuleFileNameA(mod, full, MAX_PATH)) {
            const char* b = strrchr(full, '\\'); strncpy(modname, b ? b + 1 : full, MAX_PATH - 1);
        }
    }
    DWORD64 disp = 0;
    if (SymFromAddr(proc, addr, &disp, sym)) {
        fprintf(stderr, "  #%2d  %-20s  %s+0x%llX  (0x%llX)\n", i, modname, sym->Name, (unsigned long long)disp, (unsigned long long)addr);
    } else {
        DWORD64 modbase = mod ? (DWORD64)mod : 0;
        fprintf(stderr, "  #%2d  %-20s  +0x%llX  (0x%llX)\n", i, modname, (unsigned long long)(addr - modbase), (unsigned long long)addr);
    }
}

// DIAGNOSTIC: dump a backtrace + in-flight C++ exception when std::terminate fires.
static void wcw_terminate_handler() {
    fprintf(stderr, "\n==== [wcw] std::terminate called ====\n");
    if (auto ep = std::current_exception()) {
        try { std::rethrow_exception(ep); }
        catch (const std::exception& e) { fprintf(stderr, "[wcw] in-flight exception: %s: %s\n", typeid(e).name(), e.what()); }
        catch (...) { fprintf(stderr, "[wcw] in-flight exception: non-std type\n"); }
    } else {
        fprintf(stderr, "[wcw] no in-flight C++ exception (pure-virtual call / explicit abort?)\n");
    }
    void* frames[64];
    USHORT n = RtlCaptureStackBackTrace(0, 64, frames, nullptr);
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, nullptr, TRUE);
    for (USHORT i = 0; i < n; i++) wcw_print_frame(proc, i, (DWORD64)frames[i]);
    fprintf(stderr, "==== [wcw] end backtrace ====\n");
    fflush(stderr);
    _exit(2);
}

// DIAGNOSTIC: walk the faulting thread's stack for hard faults (access violations etc.),
// which don't go through std::terminate.
static LONG WINAPI wcw_unhandled_filter(EXCEPTION_POINTERS* ep) {
    fprintf(stderr, "\n==== [wcw] unhandled exception 0x%08lX at %p ====\n",
        (unsigned long)ep->ExceptionRecord->ExceptionCode, (void*)ep->ExceptionRecord->ExceptionAddress);
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        fprintf(stderr, "[wcw]   access %s address 0x%llX\n",
            ep->ExceptionRecord->ExceptionInformation[0] ? "WRITE" : "READ",
            (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
    }
    HANDLE proc = GetCurrentProcess();
    HANDLE thread = GetCurrentThread();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
    SymInitialize(proc, nullptr, TRUE);
    CONTEXT ctx = *ep->ContextRecord;
    STACKFRAME64 sf{};
    sf.AddrPC.Offset = ctx.Rip;    sf.AddrPC.Mode = AddrModeFlat;
    sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
    sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;
    for (int i = 0; i < 64; i++) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thread, &sf, &ctx, nullptr,
                         SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) break;
        if (sf.AddrPC.Offset == 0) break;
        wcw_print_frame(proc, i, sf.AddrPC.Offset);
    }
    fprintf(stderr, "==== [wcw] end backtrace ====\n");
    fflush(stderr);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

#ifdef _WIN32
#include <tlhelp32.h>
// DIAGNOSTIC: after a delay, suspend every other thread and print its stack, to find where
// the game threads are parked when the boot stalls (no crash, no progress).
static void wcw_sample_all_threads() {
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, nullptr, TRUE);
    DWORD me = GetCurrentThreadId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te{}; te.dwSize = sizeof(te);
    DWORD pid = GetCurrentProcessId();
    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid || te.th32ThreadID == me) continue;
            HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!th) continue;
            SuspendThread(th);
            CONTEXT ctx{}; ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(th, &ctx)) {
                STACKFRAME64 sf{};
                sf.AddrPC.Offset = ctx.Rip;    sf.AddrPC.Mode = AddrModeFlat;
                sf.AddrFrame.Offset = ctx.Rbp; sf.AddrFrame.Mode = AddrModeFlat;
                sf.AddrStack.Offset = ctx.Rsp; sf.AddrStack.Mode = AddrModeFlat;
                fprintf(stderr, "[wcw][sample] thread %lu:\n", (unsigned long)te.th32ThreadID);
                for (int i = 0; i < 16; i++) {
                    if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, th, &sf, &ctx, nullptr,
                                     SymFunctionTableAccess64, SymGetModuleBase64, nullptr)) break;
                    if (sf.AddrPC.Offset == 0) break;
                    wcw_print_frame(proc, i, sf.AddrPC.Offset);
                }
            }
            ResumeThread(th);
            CloseHandle(th);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);
    fprintf(stderr, "[wcw][sample] done\n");
    fflush(stderr);
}
#endif

extern "C" void recomp_entrypoint(uint8_t* rdram, recomp_context* ctx);

static const recomp::Version version { 0, 3, 2, "" };

template <typename... Ts>
[[noreturn]] static void exit_error(const char* str, Ts... args) {
    fprintf(stderr, str, args...);
    assert(false);
    ultramodern::error_handling::quick_exit(__FILE__, __LINE__, __FUNCTION__);
}

// ---------------- gfx / window ----------------
// These globals are referenced by recompui/recompinput, so they must be non-static.
SDL_Window* window = nullptr;
uint8_t* g_ww_rdram = nullptr;   // rdram base for the [nomercy][ww] write-watch diagnostic
std::vector<recomp::GameEntry> supported_games;

ultramodern::gfx_callbacks_t::gfx_data_t create_gfx() {
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_JOYSTICK) > 0) {
        exit_error("Failed to initialize SDL2: %s\n", SDL_GetError());
    }
    fprintf(stdout, "SDL Video Driver: %s\n", SDL_GetCurrentVideoDriver());
    return {};
}

ultramodern::renderer::WindowHandle create_window(ultramodern::gfx_callbacks_t::gfx_data_t) {
    fprintf(stderr, "[wcw] create_window\n");
    uint32_t flags = SDL_WINDOW_RESIZABLE;
#if defined(RT64_SDL_WINDOW_VULKAN)
    flags |= SDL_WINDOW_VULKAN;
#endif
#if defined(__APPLE__)
    flags |= SDL_WINDOW_METAL;
#endif
    window = SDL_CreateWindow("WWF No Mercy: Recompiled",
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 960, flags);
    if (window == nullptr) {
        exit_error("Failed to create window: %s\n", SDL_GetError());
    }
    SDL_SysWMinfo wmInfo;
    SDL_VERSION(&wmInfo.version);
#if defined(__APPLE__)
    if (!SDL_GetWindowWMInfo(window, &wmInfo)) {
        exit_error("Failed to get the Cocoa window handle: %s\n", SDL_GetError());
    }
#else
    SDL_GetWindowWMInfo(window, &wmInfo);
#endif
#if defined(_WIN32)
    return ultramodern::renderer::WindowHandle{ wmInfo.info.win.window, GetCurrentThreadId() };
#elif defined(__APPLE__)
    static SDL_MetalView metal_view = SDL_Metal_CreateView(window);
    if (metal_view == nullptr) {
        exit_error("Failed to create Metal view: %s\n", SDL_GetError());
    }
    void* metal_layer = SDL_Metal_GetLayer(metal_view);
    if (metal_layer == nullptr) {
        exit_error("Failed to get the Metal layer: %s\n", SDL_GetError());
    }
    return ultramodern::renderer::WindowHandle{ wmInfo.info.cocoa.window, metal_layer };
#else
    return ultramodern::renderer::WindowHandle{ window };
#endif
}

// Test aid: WCW_VPADS=<n> attaches n SDL virtual gamepads that each pulse one distinct
// button (pad 1: A/South, pad 2: B/East, pad 3: X/West, pad 4: Y/North) every 2 seconds.
// Combined with WCW_INPUT_LOG=1 (librecomp si.cpp) this verifies per-player input
// separation end to end without physical controllers.
//
// WCW_VPADS_SCRIPT=<file> replaces the pulses with scripted presses, for reproducible multi-player
// runs (e.g. two players into a match). One press per line: `<seconds> <pad 1-4> <button> [hold ms]`,
// seconds counted from the first frame; buttons are SDL game controller names (a, b, x, y, start,
// back, dpup, dpdown, dpleft, dpright, leftshoulder, rightshoulder, ...); `#` starts a comment.
// A line `<seconds> repeat <period seconds>` loops the presses after <seconds> from there on.
// Hot-plug: `<seconds> plug <pad>` / `<seconds> unplug <pad>` attach / detach a pad then (a pad
// whose first such line is a plug starts unplugged), like a player connecting or pulling a controller mid-session.
struct VpadPress { double at; int pad; SDL_GameControllerButton button; uint32_t hold_ms; };
struct VpadPlug { double at; int pad; bool plug; };
static std::vector<VpadPlug> g_vpad_plugs;

static std::vector<VpadPress> load_vpad_script(const char* path, double& repeat_from, double& repeat_period) {
    std::vector<VpadPress> presses;
    repeat_from = -1.0;
    repeat_period = 0.0;
    std::ifstream file(path);
    std::string line;
    while (std::getline(file, line)) {
        const size_t hash = line.find('#');
        if (hash != std::string::npos) line.resize(hash);
        char word[64] = {};
        double at = 0.0, period = 0.0;
        int pad = 0;
        unsigned hold = 150;
        if (sscanf(line.c_str(), "%lf repeat %lf", &at, &period) == 2) {
            repeat_from = at;
            repeat_period = period;
            continue;
        }
        char verb[16] = {};
        if ((sscanf(line.c_str(), "%lf %15s %d", &at, verb, &pad) == 3) && (!strcmp(verb, "plug") || !strcmp(verb, "unplug"))) {
            if ((pad >= 1) && (pad <= 4)) g_vpad_plugs.push_back({ at, pad - 1, verb[0] == 'p' });
            continue;
        }
        const int fields = sscanf(line.c_str(), "%lf %d %63s %u", &at, &pad, word, &hold);
        if (fields < 3) continue;
        const SDL_GameControllerButton button = SDL_GameControllerGetButtonFromString(word);
        if ((pad < 1) || (pad > 4) || (button == SDL_CONTROLLER_BUTTON_INVALID)) {
            fprintf(stderr, "[wcw] vpad script: bad line '%s'\n", line.c_str());
            continue;
        }
        presses.push_back({ at, pad - 1, button, hold });
    }
    fprintf(stderr, "[wcw] vpad script %s: %zu presses, repeat from %.1f every %.1f s\n", path, presses.size(), repeat_from, repeat_period);
    return presses;
}

static void update_virtual_pads() {
    static int vpad_count = -1;
    static SDL_Joystick* vpads[4] = {};
    static std::vector<VpadPress> script;
    static bool scripted = false;
    static double repeat_from = -1.0, repeat_period = 0.0;
    static uint32_t start_ticks = 0;
    static size_t next_plug = 0;
    auto attach = [](int i) {
        int dev = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER,
                                            SDL_CONTROLLER_AXIS_MAX, SDL_CONTROLLER_BUTTON_MAX, 0);
        if (dev >= 0) vpads[i] = SDL_JoystickOpen(dev);
        fprintf(stderr, "[wcw] virtual pad %d attached (dev=%d joy=%p)\n", i + 1, dev, (void*)vpads[i]);
    };
    if (vpad_count < 0) {
        const char* env = getenv("WCW_VPADS");
        vpad_count = env ? std::clamp(atoi(env), 0, 4) : 0;
        if (const char* path = getenv("WCW_VPADS_SCRIPT")) {
            script = load_vpad_script(path, repeat_from, repeat_period);
            std::stable_sort(g_vpad_plugs.begin(), g_vpad_plugs.end(), [](const VpadPlug& a, const VpadPlug& b) { return a.at < b.at; });
            scripted = true;
        }
        for (int i = 0; i < vpad_count; i++) {
            // A pad whose first hot-plug event is a plug starts unplugged.
            const auto first = std::find_if(g_vpad_plugs.begin(), g_vpad_plugs.end(), [i](const VpadPlug& p) { return p.pad == i; });
            if ((first == g_vpad_plugs.end()) || !first->plug) attach(i);
        }
        start_ticks = SDL_GetTicks();
    }
    if (vpad_count == 0) return;
    uint32_t t = SDL_GetTicks();
    if (scripted) {
        double now = (t - start_ticks) / 1000.0;
        while ((next_plug < g_vpad_plugs.size()) && (now >= g_vpad_plugs[next_plug].at)) {
            const VpadPlug& p = g_vpad_plugs[next_plug++];
            if (p.pad >= vpad_count) continue;
            if (p.plug && (vpads[p.pad] == nullptr)) {
                attach(p.pad);
            }
            else if (!p.plug && (vpads[p.pad] != nullptr)) {
                const SDL_JoystickID id = SDL_JoystickInstanceID(vpads[p.pad]);
                int device = -1;
                for (int d = 0; d < SDL_NumJoysticks(); d++) {
                    if (SDL_JoystickGetDeviceInstanceID(d) == id) device = d;
                }
                SDL_JoystickClose(vpads[p.pad]);
                vpads[p.pad] = nullptr;
                if (device >= 0) SDL_JoystickDetachVirtual(device);
                fprintf(stderr, "[wcw] virtual pad %d detached (dev=%d)\n", p.pad + 1, device);
            }
        }
        if ((repeat_from >= 0.0) && (repeat_period > 0.0) && (now >= repeat_from + repeat_period)) {
            now = repeat_from + std::fmod(now - repeat_from, repeat_period);
        }
        bool down[4][SDL_CONTROLLER_BUTTON_MAX] = {};
        for (const VpadPress& p : script) {
            if ((now >= p.at) && (now < p.at + p.hold_ms / 1000.0)) down[p.pad][p.button] = true;
        }
        for (int i = 0; i < vpad_count; i++) {
            if (vpads[i] == nullptr) continue;
            for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; b++) {
                SDL_JoystickSetVirtualButton(vpads[i], b, down[i][b] ? SDL_PRESSED : SDL_RELEASED);
            }
        }
        return;
    }
    for (int i = 0; i < vpad_count; i++) {
        if (vpads[i] == nullptr) continue;
        // 2 s period, 500 ms press, staggered 250 ms per pad.
        bool pressed = ((t + i * 250) % 2000) < 500;
        SDL_JoystickSetVirtualButton(vpads[i], SDL_CONTROLLER_BUTTON_A + i, pressed ? SDL_PRESSED : SDL_RELEASED);
    }
}

void update_gfx(void*) {
    update_virtual_pads();
    recompinput::handle_events();
}

ultramodern::input::connected_device_info_t get_connected_device_info(int controller_num) {
    // All four ports report a controller so the game considers every player slot joinable
    // (unassigned players read as neutral input, like an idle plugged-in pad). Only port 1
    // has a pak: the emulated hybrid Controller/Rumble Pak in librecomp si.cpp.
    return { .connected_device = ultramodern::input::Device::Controller,
             .connected_pak = (controller_num == 0) ? ultramodern::input::Pak::RumblePak
                                                    : ultramodern::input::Pak::None };
}

// ---------------- audio (minimal: queue as-is, 16-bit stereo) ----------------
static SDL_AudioDeviceID g_audio_device = 0;
static uint32_t g_sample_rate = 32000;
static uint32_t g_requested_rate = 0;
constexpr uint32_t input_channels = 2;
constexpr uint32_t bytes_per_frame = input_channels * sizeof(int16_t);

// With no audio endpoint (headless/unattended session) queued audio used to vanish:
// get_frames_remaining()==0 forever, so the game's AI-full throttle never engages and the
// audio task loop free-runs (~500/s, bringup-plan session 4). Model a device that drains
// the queue in real time so pacing works endpoint or not.
static uint64_t g_virtual_frames = 0;
static uint64_t g_virtual_last_ms = 0;
static void virtual_drain() {
    uint64_t now = SDL_GetTicks64();
    if (g_virtual_last_ms) {
        uint64_t drained = (now - g_virtual_last_ms) * g_sample_rate / 1000;
        g_virtual_frames = drained >= g_virtual_frames ? 0 : g_virtual_frames - drained;
    }
    g_virtual_last_ms = now;
}

static bool reset_audio(uint32_t freq) {
    // Diagnostic: every open/close drops the whole SDL queue, so frequent calls here
    // zero osAiGetLength and free-run the game's audio generator (bringup-plan session 4).
    { static int n = 0; fprintf(stderr, "[audio] reset_audio #%d freq=%u driver=%s (had_device=%d)\n",
        n++, freq, SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "none", g_audio_device != 0); }
    SDL_AudioSpec want{}, have{};
    want.freq = (int)freq;
    want.format = AUDIO_S16SYS;
    want.channels = (Uint8)input_channels;
    // 512-frame chunks (23ms @ 22050) — with 1024 (46ms) the device drained more per pull
    // than the game's ~25ms audio bursts could cover, guaranteeing periodic underruns.
    want.samples = 512;
    want.callback = nullptr;
    if (g_audio_device) { SDL_CloseAudioDevice(g_audio_device); g_audio_device = 0; }
    g_audio_device = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (g_audio_device == 0) {
        fprintf(stderr, "SDL_OpenAudioDevice failed: %s\n", SDL_GetError());
        g_sample_rate = freq; // keep the virtual-drain model at the game's real rate
        return false;
    }
    g_sample_rate = (uint32_t)have.freq;
    g_virtual_frames = 0;
    fprintf(stderr, "[audio] device opened id=%u have.freq=%d have.samples=%u\n",
        (unsigned)g_audio_device, have.freq, (unsigned)have.samples);
    SDL_PauseAudioDevice(g_audio_device, 0);
    return true;
}

void set_frequency(uint32_t freq) {
    // Reopening the device discards SDL's entire queued buffer, so skip redundant calls
    // (WM2000 re-sets 28800 on menu transitions — each one was an audible drop).
    if (g_audio_device && freq == g_requested_rate) return;
    g_requested_rate = freq;
    reset_audio(freq);
}

size_t get_frames_remaining();

void queue_samples(int16_t* audio_data, size_t sample_count) {
    // [wcw fullconv] aki-roadmap#322: the conversion's music pack (if it has one) follows the game's track from here.
    {
        static bool music_inited = false;
        extern uint8_t* g_ww_rdram;
        if (!music_inited && g_ww_rdram != nullptr) {
            music_inited = true;
            const std::string id = recomp::mods::session_conversion_id();
            if (!id.empty()) {
                conversion_music::init(recomp::get_config_path() / "music" / std::filesystem::u8path(id));
            }
        }
        conversion_music::on_game_audio(g_ww_rdram);
    }
    // audio_data is interleaved stereo; swap L/R to correct for endianness handling, and apply
    // Settings > Sound > Main Volume (0-100, linear like BMHero's; read per batch so the slider
    // takes effect immediately).
    static std::vector<int16_t> buf;
    buf.resize(sample_count);
    const float volume = std::clamp(static_cast<float>(recompui::config::sound::get_main_volume()) / 100.0f, 0.0f, 1.0f);
    if (volume >= 1.0f) {
        for (size_t i = 0; i + 1 < sample_count; i += 2) {
            buf[i + 0] = audio_data[i + 1];
            buf[i + 1] = audio_data[i + 0];
        }
    }
    else {
        for (size_t i = 0; i + 1 < sample_count; i += 2) {
            buf[i + 0] = static_cast<int16_t>(std::lround(audio_data[i + 1] * volume));
            buf[i + 1] = static_cast<int16_t>(std::lround(audio_data[i + 0] * volume));
        }
    }
    uint32_t queued_frames_before = (uint32_t)get_frames_remaining();
    if (g_audio_device) {
        SDL_QueueAudio(g_audio_device, buf.data(), (Uint32)(sample_count * sizeof(int16_t)));
    } else {
        virtual_drain();
        g_virtual_frames += sample_count / input_channels;
    }
    // Diagnostic (1/s): audio health. queued_frames_before==0 means the device ran dry and
    // SDL fed silence (an audible pop); minlvl is the low-water mark in frames; maxgap the
    // longest interval between batches (starvation if it exceeds the buffered duration).
    static uint64_t last_ms = 0, report_ms = 0; static uint64_t max_gap = 0;
    static uint32_t underruns = 0, batches = 0, min_lvl = UINT32_MAX; static int peak = 0;
    uint64_t now = SDL_GetTicks64();
    if (last_ms && now - last_ms > max_gap) max_gap = now - last_ms;
    last_ms = now;
    if (queued_frames_before == 0) underruns++;
    if (queued_frames_before < min_lvl) min_lvl = queued_frames_before;
    batches++;
    for (size_t i = 0; i < sample_count; i++) { int v = audio_data[i] < 0 ? -audio_data[i] : audio_data[i]; if (v > peak) peak = v; }
    static const bool audio_log = getenv("WCW_AUDIO_LOG") != nullptr;
    if (now - report_ms >= 1000) {
        if (audio_log) {
            fprintf(stderr, "[audio] t=%llus batches=%u minlvl=%u underruns=%u maxgap=%llums peak=%d rate=%u\n",
                (unsigned long long)(now / 1000), batches, min_lvl, underruns, (unsigned long long)max_gap, peak, g_sample_rate);
        }
        report_ms = now; underruns = 0; min_lvl = UINT32_MAX; max_gap = 0; peak = 0; batches = 0;
    }
}

size_t get_frames_remaining() {
    if (!g_audio_device) {
        virtual_drain();
        return (size_t)g_virtual_frames;
    }
    return SDL_GetQueuedAudioSize(g_audio_device) / bytes_per_frame;
}

// ---------------- RSP ucode (audio) ----------------
// The audio ucode (located at runtime via the OSTask log: ucode=0x8002BD10 ->
// ROM 0x2C910, ucode_data=0x8003A5C0 -> ROM 0x3B1C0) is recompiled by RSPRecomp
// (rsp/revenge_audio.toml -> rsp/revenge_audio.cpp). It is NOT WT's aspMain (newer
// revision, text 0xC54); its jump table was extracted from the ucode's own data
// section. Never return nullptr here: that makes recomp::rsp::run_task return false,
// which task_thread_func (events.cpp) treats as FATAL (ULTRAMODERN_QUICK_EXIT). For
// unexpected task types, hand back a no-op ucode that reports a clean RSP break so
// the task "completes" and the game keeps running.
static RspExitReason wcw_null_ucode(uint8_t* rdram, uint32_t ucode_addr) {
    (void)rdram; (void)ucode_addr;
    return RspExitReason::Broke; // pretend the task finished so the runtime continues
}

extern RspUcodeFunc nomercy_audio_ucode;

// Diagnostic wrapper (env WCW_AUDIO_LOG=1): dump the first audio command lists so the
// acmd opcodes/arguments can be compared against the aspMain ABI (silent-audio debug).
static uint32_t dbg_acmd_ptr, dbg_acmd_size;
static RspExitReason nomercy_audio_traced(uint8_t* rdram, uint32_t ucode_addr) {
    static int n = 0;
    if (n++ < 2 && dbg_acmd_ptr >= 0x80000000) {
        uint32_t off = dbg_acmd_ptr - 0x80000000;
        fprintf(stderr, "[rsp][acmd] list @0x%08X size=0x%X:\n", dbg_acmd_ptr, dbg_acmd_size);
        for (uint32_t i = 0; i < dbg_acmd_size && i < 0x140; i += 8) {
            uint32_t w0 = *(uint32_t*)(rdram + off + i);
            uint32_t w1 = *(uint32_t*)(rdram + off + i + 4);
            fprintf(stderr, "  %02X %06X %08X\n", w0 >> 24, w0 & 0xFFFFFF, w1);
        }
    }
    // Opcode histogram across ALL audio tasks (printed every ~256 tasks ≈ 6s):
    // discriminates "voice opcodes never submitted" (game-side silence) from
    // "voice opcodes mis-executed" (ucode bug).
    // TODO(rom): every hardcoded vram probe below (0x80104DB0.., 0x800604xx,
    // 0x80036F54..) is WM2000's audio-pipeline layout — meaningless for No Mercy
    // until re-derived from this ROM's disasm. Env-gated (WCW_AUDIO_LOG), harmless.
    static uint32_t histo[16] = {};
    if (dbg_acmd_ptr >= 0x80000000) {
        uint32_t off = dbg_acmd_ptr - 0x80000000;
        for (uint32_t i = 0; i < dbg_acmd_size; i += 8) {
            histo[(*(uint32_t*)(rdram + off + i)) >> 28 == 0 ? ((*(uint32_t*)(rdram + off + i)) >> 24) & 0xF : 15]++;
        }
    }
    if ((n & 0xFF) == 0) {
        fprintf(stderr, "[rsp][acmd-histo] ");
        for (int i = 0; i < 16; i++) if (histo[i]) fprintf(stderr, "%02X:%u ", i, histo[i]);
        // Probe the mixer's LOADBUFF source DRAM buffers: nonzero = a CPU-side synth
        // (or earlier RSP pass) is producing input; all-zero = the voice path is dead.
        auto probe = [&](uint32_t addr) {
            uint32_t s = 0;
            for (int k = 0; k < 64; k += 4) s |= *(uint32_t*)(rdram + (addr - 0x80000000) + k);
            return s;
        };
        fprintf(stderr, "| in104DB0=%08X in105850=%08X in106610=%08X\n",
            probe(0x80104DB0), probe(0x80105850), probe(0x80106610));
        // Voice-pipeline stage probe (stage map from the 1050.s disasm; this is how
        // the 2026-07-07 silent-audio bug was localized — see rsp/README.md):
        // overlay -> func_8000E55C(track) -> func_8001381C (alloc voices, handle ctr
        // D_800604E8) -> event queue (w=D_80060508 r=D_80060504) -> handler
        // func_80014500 (client D_800604A0 on alGlobals D_80036F54) -> alSyn* ->
        // func_80018C24 event post -> RSP voice opcodes. Game voices at D_800604D0
        // (count D_800604C8, stride 0x158, active = voice+4 != 0). rdram u32 loads at
        // 4-aligned offsets return the BE word's value, so halfwords live in the
        // high/low 16 bits of their containing word.
        auto w32 = [&](uint32_t addr) { return *(uint32_t*)(rdram + (addr - 0x80000000)); };
        uint32_t vcnt = w32(0x800604C8), vbase = w32(0x800604D0);
        uint32_t active = 0, flagged = 0;
        if (vbase >= 0x80000000 && vcnt <= 64) {
            for (uint32_t i = 0; i < vcnt; i++) {
                if (w32(vbase + i * 0x158 + 0x4)) active++;
                if (w32(vbase + i * 0x158) & 1) flagged++;
            }
        }
        uint32_t alg = w32(0x80036F54);
        uint32_t head = alg >= 0x80000000 ? w32(alg) : 0;
        uint32_t handler = head >= 0x80000000 ? w32(head + 0x8) : 0;
        fprintf(stderr, "[voice] qw=%u qr=%u handles=%u track=%u hmus=%08X voices=%u act=%u flag=%u alhead=%08X handler=%08X\n",
            w32(0x80060508), w32(0x80060504), w32(0x800604E8),
            w32(0x80036748) >> 16, w32(0x8002EED0), vcnt, active, flagged, head, handler);
    }
    return nomercy_audio_ucode(rdram, ucode_addr);
}

RspUcodeFunc* get_rsp_microcode(const OSTask* task) {
    static int n = 0;
    if (n++ < 4) {
        fprintf(stderr, "[rsp] task type=%u ucode=0x%08X ucode_data=0x%08X ucode_size=0x%X\n",
            (unsigned)task->t.type, (unsigned)task->t.ucode, (unsigned)task->t.ucode_data,
            (unsigned)task->t.ucode_size);
    }
    // Only non-gfx tasks reach here — gfx tasks go through the renderer path.
    if (task->t.type == M_AUDTASK) {
        // Diagnostic (env WCW_AUDIO_LOG=1, first 8 tasks): acmd list location/size —
        // discriminates "game submits empty lists" from "ucode output wrong".
        static const bool audio_log = getenv("WCW_AUDIO_LOG") != nullptr;
        static int an = 0;
        if (audio_log && an++ < 8) {
            fprintf(stderr, "[rsp][aud] data_ptr=0x%08X data_size=0x%X yield_data_ptr=0x%08X output_buff=0x%08X\n",
                (unsigned)task->t.data_ptr, (unsigned)task->t.data_size,
                (unsigned)task->t.yield_data_ptr, (unsigned)task->t.output_buff);
        }
        if (audio_log) {
            dbg_acmd_ptr = (uint32_t)task->t.data_ptr;
            dbg_acmd_size = (uint32_t)task->t.data_size;
            return &nomercy_audio_traced;
        }
        return &nomercy_audio_ucode;
    }
    fprintf(stderr, "[rsp] unknown task type=%u — running no-op ucode\n", (unsigned)task->t.type);
    return &wcw_null_ucode;
}

#ifdef _WIN32
// [wcw] C4: release builds link as /SUBSYSTEM:WINDOWS (no console window). When launched
// without usable stdio (double-click), route stdout+stderr to a log file in the app folder
// so bug reports have something to attach (the terminate/SEH backtraces land there too).
// --show-console allocates a console instead. If the parent provided std handles (a dev
// console, or cycle.ps1's `> bt.txt` redirection), stdio is left untouched.
static void wcw_setup_logging(bool show_console) {
    if (show_console) {
        if (AllocConsole()) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
            freopen_s(&f, "CONOUT$", "w", stderr);
        }
        return;
    }
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if ((out != nullptr && out != INVALID_HANDLE_VALUE) || (err != nullptr && err != INVALID_HANDLE_VALUE)) {
        return;
    }
    std::filesystem::path app_folder = recompui::file::get_app_folder_path();
    std::error_code ec;
    std::filesystem::create_directories(app_folder, ec);
    std::filesystem::path log_path = app_folder / "NoMercyRecompiled.log";
    // Open with read sharing (freopen would deny it) so the log can be copied/viewed while
    // the game is running; route both streams through dups of the same fd (shared offset).
    HANDLE log_handle = CreateFileW(log_path.c_str(), GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (log_handle == INVALID_HANDLE_VALUE) {
        return;
    }
    int log_fd = _open_osfhandle(reinterpret_cast<intptr_t>(log_handle), _O_WRONLY);
    if (log_fd == -1) {
        CloseHandle(log_handle);
        return;
    }
    // In a handle-less GUI launch the CRT streams have no fd (-2); freopen to NUL first to
    // materialize one, then dup the log fd over it.
    FILE* f = nullptr;
    freopen_s(&f, "NUL", "w", stderr);
    _dup2(log_fd, _fileno(stderr));
    freopen_s(&f, "NUL", "w", stdout);
    _dup2(log_fd, _fileno(stdout));
    _close(log_fd);
}
#endif

// Generated from RecompiledFuncs/repaired_functions.txt (CMakeLists.txt).
void wcw_register_repaired_functions();
void wcw_register_entry_prologues();

// Bundled mods (assets/mods/*.nrm, built in the AkiMods repo) ship in every release zip and
// AKI Launcher install, but librecomp only scans <config>/mods. Copy each one there when it's
// missing or differs from the bundled copy, so a new release updates it. librecomp enables a
// newly found mod by default (manifest enabled_by_default; RecompModTool always leaves it true),
// so every bundled mod must do nothing until configured. A deleted one comes back on the next
// launch; disabling it in the Mods menu is the way to turn it off.
static void install_bundled_mods(const std::filesystem::path& app_folder) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path src_dir = recompui::file::get_program_path() / "assets" / "mods";
    if (!fs::is_directory(src_dir, ec)) {
        return;
    }
    const fs::path dst_dir = app_folder / "mods";
    fs::create_directories(dst_dir, ec);
    // The installed copy is current when it has the bundled file's size and time (copy_file keeps the time), or
    // failing that the same bytes; compared in chunks, stopping at the first difference, so the 5 MB starter
    // packs .rtz isn't read whole twice on every start.
    auto same_file = [](const fs::path& a, const fs::path& b) {
        std::error_code e1, e2;
        const uintmax_t size = fs::file_size(a, e1);
        if (e1 || (size != fs::file_size(b, e2)) || e2) {
            return false;
        }
        const auto ta = fs::last_write_time(a, e1);
        const auto tb = fs::last_write_time(b, e2);
        if (!e1 && !e2 && (ta == tb)) {
            return true;
        }
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        std::vector<char> ba(1 << 16), bb(1 << 16);
        while (fa && fb) {
            fa.read(ba.data(), std::streamsize(ba.size()));
            fb.read(bb.data(), std::streamsize(bb.size()));
            if ((fa.gcount() != fb.gcount()) || !std::equal(ba.begin(), ba.begin() + fa.gcount(), bb.begin())) {
                return false;
            }
        }
        return fa.eof() && fb.eof();
    };
    // Every directory walk steps with an error_code: a filesystem error part way through ends that walk instead of
    // throwing out of startup.
    for (fs::directory_iterator it(src_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::directory_entry& entry = *it;
        // Mods and texture packs (the model import starter packs' HD textures are an .rtz, aki-roadmap#145).
        if (entry.path().extension() != ".nrm" && entry.path().extension() != ".rtz") {
            continue;
        }
        const fs::path dst = dst_dir / entry.path().filename();
        std::error_code copy_ec;
        if (fs::exists(dst, copy_ec) && same_file(dst, entry.path())) {
            continue;
        }
        fs::copy_file(entry.path(), dst, fs::copy_options::overwrite_existing, copy_ec);
        fprintf(stderr, "[wcw] bundled mod %s: %s\n", entry.path().filename().string().c_str(),
            copy_ec ? copy_ec.message().c_str() : "installed");
    }

    // [wcw] The aki_modelimport starter packs (aki-roadmap#145, #149): installed once into mods/models, a newer bundled
    // version replaces an older copy the player hasn't edited; the rules are librecomp's (bundled_packs.hpp).
    recomp::mods::bundled_packs::install(src_dir / "models", dst_dir / "models");
}

// Right-stick access for mods (AkiMods camera). The N64 has no right stick; by default it
// drives the C buttons, so a mod that takes it over also suppresses that mapping (the C
// buttons stay on their digital bindings). Player 1's stick, -1..1, deadzone applied.
static void mod_get_right_analog_x(uint8_t* rdram, recomp_context* ctx) {
    float x, y;
    recompinput::get_right_analog(0, &x, &y);
    _return(ctx, x);
}

static void mod_get_right_analog_y(uint8_t* rdram, recomp_context* ctx) {
    float x, y;
    recompinput::get_right_analog(0, &x, &y);
    _return(ctx, y);
}

static void mod_set_right_analog_suppressed(uint8_t* rdram, recomp_context* ctx) {
    recompinput::set_right_analog_suppressed(_arg<0, uint32_t>(rdram, ctx) != 0);
}

// Right stick click (R3), player 1. Note R3 is also bound to C-up by default.
static void mod_get_right_stick_click(uint8_t* rdram, recomp_context* ctx) {
    _return(ctx, uint32_t(recompinput::get_input_digital(0, recompinput::InputField::controller_digital(SDL_CONTROLLER_BUTTON_RIGHTSTICK)) ? 1 : 0));
}

// Camera-relative movement for mods (AkiMods camera): a rotation (radians) applied to the
// players' movement before the game sees it. AKI games move on the N64 d-pad, so the
// d-pad direction is rotated and snapped back to the nearest of its 8 directions. 0 = off.
static std::atomic<float> mod_movement_rotation{0.0f};

static void mod_set_movement_rotation(uint8_t* rdram, recomp_context* ctx) {
    mod_movement_rotation.store(_arg<0, float>(rdram, ctx));
}

static bool get_n64_input_for_mods(int controller_num, uint16_t* buttons, float* x, float* y) {
    const bool ok = recompinput::profiles::get_n64_input(controller_num, buttons, x, y);
    const float rotation = mod_movement_rotation.load();
    if (!ok || rotation == 0.0f) {
        return ok;
    }
    constexpr uint16_t up = 0x0800, down = 0x0400, left = 0x0200, right = 0x0100;
    const int dx = ((*buttons & right) ? 1 : 0) - ((*buttons & left) ? 1 : 0);
    const int dy = ((*buttons & up) ? 1 : 0) - ((*buttons & down) ? 1 : 0);
    if (dx == 0 && dy == 0) {
        return ok;
    }
    // Octant 0 = right, counter-clockwise in 45-degree steps.
    static constexpr int dirs[8][2] = { {1, 0}, {1, 1}, {0, 1}, {-1, 1}, {-1, 0}, {-1, -1}, {0, -1}, {1, -1} };
    const float angle = std::atan2(float(dy), float(dx)) + rotation;
    const int octant = int(std::lround(angle / 0.785398163f)) & 7;
    *buttons &= ~(up | down | left | right);
    *buttons |= dirs[octant][0] > 0 ? right : dirs[octant][0] < 0 ? left : 0;
    *buttons |= dirs[octant][1] > 0 ? up : dirs[octant][1] < 0 ? down : 0;
    return ok;
}

// Keyboard and mouse for mods (AkiMods camera free-fly mode). Keys are read straight from SDL,
// so a mod still sees them while recomp_set_keyboard_suppressed keeps the game's keyboard
// bindings quiet. Mouse motion and wheel are raw (unscaled) and only collected while game input
// is enabled (not while a menu is open); recomp_take_mouse_motion latches what accumulated since
// the last call for the three getters.
static float mod_mouse_dx = 0.0f;
static float mod_mouse_dy = 0.0f;
static int32_t mod_mouse_wheel = 0;

static void mod_get_key_down(uint8_t* rdram, recomp_context* ctx) {
    const uint32_t scancode = _arg<0, uint32_t>(rdram, ctx);
    int count = 0;
    const Uint8* keys = SDL_GetKeyboardState(&count);
    // Nothing while a menu has the input, so typing in it doesn't drive the mod.
    const bool down = !recompinput::game_input_disabled() && (keys != nullptr) && (scancode < uint32_t(count)) && keys[scancode];
    _return(ctx, uint32_t(down ? 1 : 0));
}

static void mod_take_mouse_motion(uint8_t* rdram, recomp_context* ctx) {
    recompinput::take_raw_mouse_motion(&mod_mouse_dx, &mod_mouse_dy, &mod_mouse_wheel);
}

static void mod_get_mouse_dx(uint8_t* rdram, recomp_context* ctx) {
    _return(ctx, mod_mouse_dx);
}

static void mod_get_mouse_dy(uint8_t* rdram, recomp_context* ctx) {
    _return(ctx, mod_mouse_dy);
}

static void mod_get_mouse_wheel(uint8_t* rdram, recomp_context* ctx) {
    _return(ctx, int32_t(mod_mouse_wheel));
}

static void mod_set_mouse_captured(uint8_t* rdram, recomp_context* ctx) {
    recompinput::set_mouse_capture_requested(_arg<0, uint32_t>(rdram, ctx) != 0);
}

static void mod_set_keyboard_suppressed(uint8_t* rdram, recomp_context* ctx) {
    recompinput::set_keyboard_suppressed(_arg<0, uint32_t>(rdram, ctx) != 0);
}

// [aki] Model packs (aki-roadmap#130, the aki_modelimport mod). Everything is read from <mods folder>/models/ only:
// "models.txt" (the player's assignments) or "<pack>.akimodel/<file>" (one folder level, the folder must end in
// .akimodel). No absolute paths, drive letters, backslashes or "..".
//   aki_log(str, len)                  -> prints "[mod] <str>" to stderr
//   aki_models_read(path, dest, max)   -> bytes copied into RDRAM at dest; -1 missing, -2 bigger than max, -3 bad path,
//                                         -4 dest..dest+size not inside RDRAM
//   aki_models_list(index, out, max)   -> the index-th pack id (folder name without .akimodel, sorted) NUL-terminated
//                                         into out, its length; -1 past the end, -2 longer than max - 1

// True when [addr, addr + size) lies in KSEG0 RDRAM (8 MB, Expansion Pak): a mod's pointer must not make the host
// write outside the game's memory.
static bool mod_rdram_range_ok(gpr addr, uint64_t size) {
    constexpr uint64_t kseg0 = 0xFFFFFFFF80000000ULL;
    constexpr uint64_t rdram_size = 0x800000;
    const uint64_t a = uint64_t(addr);
    return (a >= kseg0) && (a - kseg0 <= rdram_size) && (size <= rdram_size - (a - kseg0));
}

static std::string mod_read_string(uint8_t* rdram, gpr ptr, uint32_t limit) {
    std::string out;
    for (uint32_t i = 0; i < limit; i++) {
        const char c = char(MEM_B(i, ptr));
        if (c == '\0') {
            break;
        }

        out.push_back(c);
    }

    return out;
}

// aki-roadmap#226: while a conversion with a models component runs, its own models folder instead (models.txt and packs
// included); empty when its models were refused (librecomp conversion::models_refusal), and then nothing is read.
static std::filesystem::path models_directory() {
    if (const recomp::mods::conversion::Conversion* conversion = recomp::mods::active_conversion(); conversion && conversion->has_models) {
        return recomp::mods::active_conversion_models_dir();
    }
    return recomp::mods::get_mods_directory() / "models";
}

static bool models_path_ok(const std::string& path) {
    if (path.empty() || (path.size() > 200) || (path.find_first_of("\\:") != std::string::npos) ||
        (path.find("..") != std::string::npos) || (path.front() == '/')) {
        return false;
    }

    // Printable ASCII only: no codepage conversions (they throw on Windows), no control characters.
    for (const char c : path) {
        if ((c < 0x20) || (c > 0x7E)) {
            return false;
        }
    }

    const size_t slash = path.find('/');
    if (slash == std::string::npos) {
        return true;
    }

    const std::string folder = path.substr(0, slash);
    const std::string file = path.substr(slash + 1);
    const std::string ext = ".akimodel";
    return (folder.size() > ext.size()) && (folder.compare(folder.size() - ext.size(), ext.size(), ext) == 0) &&
        !file.empty() && (file.find('/') == std::string::npos);
}

static void aki_log(uint8_t* rdram, recomp_context* ctx) {
    const gpr str = gpr(int32_t(_arg<0, uint32_t>(rdram, ctx)));
    const uint32_t length = _arg<1, uint32_t>(rdram, ctx);
    std::string text;
    for (uint32_t i = 0; (i < length) && (i < 4096); i++) {
        text.push_back(char(MEM_B(i, str)));
    }

    fprintf(stderr, "[mod] %s\n", text.c_str());
}

static void aki_models_read(uint8_t* rdram, recomp_context* ctx) {
    const std::string path = mod_read_string(rdram, gpr(int32_t(_arg<0, uint32_t>(rdram, ctx))), 256);
    const gpr dest = gpr(int32_t(_arg<1, uint32_t>(rdram, ctx)));
    const uint32_t max = _arg<2, uint32_t>(rdram, ctx);
    if (!models_path_ok(path)) {
        _return(ctx, int32_t(-3));
        return;
    }

    // aki-roadmap#226: a conversion's aki.json slots, served as its models.txt.
    std::string slots_text;
    if ((path == "models.txt") && recomp::mods::active_conversion_models_txt(slots_text)) {
        if (slots_text.size() > max) {
            _return(ctx, int32_t(-2));
            return;
        }
        for (size_t i = 0; i < slots_text.size(); i++) {
            MEM_B(i, dest) = int8_t(slots_text[i]);
        }
        _return(ctx, int32_t(slots_text.size()));
        return;
    }

    std::error_code ec;
    std::filesystem::path file_path;
    const std::filesystem::path directory = models_directory();
    if (directory.empty()) {
        _return(ctx, int32_t(-1));
        return;
    }
    try {
        file_path = directory / std::filesystem::u8path(path);
    } catch (...) {
        _return(ctx, int32_t(-3));
        return;
    }

    const uintmax_t size = std::filesystem::file_size(file_path, ec);
    if (ec || !std::filesystem::is_regular_file(file_path, ec)) {
        _return(ctx, int32_t(-1));
        return;
    }

    if (size > max) {
        fprintf(stderr, "[mod] aki_models_read %s: %llu bytes, more than %u\n", path.c_str(), (unsigned long long)size, max);
        _return(ctx, int32_t(-2));
        return;
    }

    if (!mod_rdram_range_ok(dest, size)) {
        fprintf(stderr, "[mod] aki_models_read %s: destination 0x%08X + %llu bytes is outside RDRAM\n", path.c_str(),
            uint32_t(dest), (unsigned long long)size);
        _return(ctx, int32_t(-4));
        return;
    }

    std::ifstream file(file_path, std::ios::binary);
    std::vector<char> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (bytes.size() != size) {
        _return(ctx, int32_t(-1));
        return;
    }

    for (size_t i = 0; i < bytes.size(); i++) {
        MEM_B(i, dest) = int8_t(bytes[i]);
    }

    _return(ctx, int32_t(bytes.size()));
}

static void aki_models_list(uint8_t* rdram, recomp_context* ctx) {
    const uint32_t index = _arg<0, uint32_t>(rdram, ctx);
    const gpr out = gpr(int32_t(_arg<1, uint32_t>(rdram, ctx)));
    const uint32_t max = _arg<2, uint32_t>(rdram, ctx);
    std::vector<std::string> packs;
    const std::filesystem::path directory = models_directory();
    if (directory.empty()) {
        _return(ctx, int32_t(-1));
        return;
    }
    try {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(directory, ec)) {
            // Names outside ASCII can't be pack ids: skip them without converting (that throws on Windows).
            const std::wstring wide = entry.path().filename().wstring();
            if (std::any_of(wide.begin(), wide.end(), [](wchar_t c) { return (c < 0x20) || (c > 0x7E); })) {
                continue;
            }

            const std::string name(wide.begin(), wide.end());
            const std::string ext = ".akimodel";
            std::error_code dir_ec;
            if (entry.is_directory(dir_ec) && (name.size() > ext.size()) && (name.compare(name.size() - ext.size(), ext.size(), ext) == 0)) {
                packs.push_back(name.substr(0, name.size() - ext.size()));
            }
        }
    } catch (...) {
        _return(ctx, int32_t(-1));
        return;
    }

    std::sort(packs.begin(), packs.end());
    if (index >= packs.size()) {
        _return(ctx, int32_t(-1));
        return;
    }

    const std::string& name = packs[index];
    if ((max == 0) || (name.size() > max - 1)) {
        _return(ctx, int32_t(-2));
        return;
    }

    if (!mod_rdram_range_ok(out, name.size() + 1)) {
        _return(ctx, int32_t(-2));
        return;
    }

    for (size_t i = 0; i < name.size(); i++) {
        MEM_B(i, out) = int8_t(name[i]);
    }

    MEM_B(name.size(), out) = 0;
    _return(ctx, int32_t(name.size()));
}

static void register_mod_input_exports() {
    recomp::overlays::register_base_export("aki_log", aki_log);
    recomp::overlays::register_base_export("aki_models_read", aki_models_read);
    recomp::overlays::register_base_export("aki_models_list", aki_models_list);
    recomp::overlays::register_base_export("recomp_get_key_down", mod_get_key_down);
    recomp::overlays::register_base_export("recomp_take_mouse_motion", mod_take_mouse_motion);
    recomp::overlays::register_base_export("recomp_get_mouse_dx", mod_get_mouse_dx);
    recomp::overlays::register_base_export("recomp_get_mouse_dy", mod_get_mouse_dy);
    recomp::overlays::register_base_export("recomp_get_mouse_wheel", mod_get_mouse_wheel);
    recomp::overlays::register_base_export("recomp_set_mouse_captured", mod_set_mouse_captured);
    recomp::overlays::register_base_export("recomp_set_keyboard_suppressed", mod_set_keyboard_suppressed);
    recomp::overlays::register_base_export("recomp_get_right_analog_x", mod_get_right_analog_x);
    recomp::overlays::register_base_export("recomp_get_right_analog_y", mod_get_right_analog_y);
    recomp::overlays::register_base_export("recomp_set_right_analog_suppressed", mod_set_right_analog_suppressed);
    recomp::overlays::register_base_export("recomp_get_right_stick_click", mod_get_right_stick_click);
    recomp::overlays::register_base_export("recomp_set_movement_rotation", mod_set_movement_rotation);
}

// [wcw fullconv] Conversion codes. AKI_CONVERSION=<id> (set by AKI Launcher) names an installed conversion,
// <app folder>/conversions/<id>/conversion.json. When its components.codes.file names a GameShark codes file, the
// file's text goes to the AkiMods cheats engine (aki_cheats, built with AKI_HOST_CONVERSION), which applies it every
// frame. Grammar and contract: AkiMods mods/cheats/README.md, "Codes files". Without AKI_CONVERSION, or without a
// codes component, aki_conversion_codes returns NULL and the cheats mod behaves as before.
static std::string conversion_codes_text;
static bool conversion_has_codes = false;

// [fullconv] The runtime's loader (librecomp conversion.cpp) owns aki.json: AKI_CONVERSION, the id rules and the
// codes file path. The codes are fetched from it the first time the cheats mod asks (after the mod scan has loaded
// the conversion), so there's one manifest reader.

static void fetch_conversion_codes() {
    static bool fetched = false;
    if (fetched) {
        return;
    }
    fetched = true;
    if (recomp::mods::active_native_codes_ready()) {
        return; // the runtime runs these itself, every frame (aki_conversion_apply)
    }
    std::string text = recomp::mods::active_conversion_codes();
    if (text.empty()) {
        return;
    }
    constexpr size_t max_codes_bytes = 1024 * 1024;
    if (text.size() > max_codes_bytes) {
        fprintf(stderr, "[conversion] codes file is over 1 MB; ignored\n");
        return;
    }
    text.erase(std::remove(text.begin(), text.end(), '\0'), text.end()); // the mod reads a C string
    conversion_codes_text = std::move(text);
    conversion_has_codes = true;
    fprintf(stderr, "[conversion] codes (%zu bytes) handed to the cheats engine\n", conversion_codes_text.size());
}

// char* aki_conversion_codes(void): the codes text as a NUL-terminated string in the recomp heap (the mod frees it
// with recomp_free), or NULL.
static void mod_conversion_codes(uint8_t* rdram, recomp_context* ctx) {
    fetch_conversion_codes();
    if (!conversion_has_codes) {
        ctx->r2 = 0;
        return;
    }
    const std::string& s = conversion_codes_text;
    const size_t alloc_size = (s.size() + 1 + 15) & ~size_t(15);
    void* mem = recomp::alloc(rdram, alloc_size);
    if (mem == nullptr) {
        fprintf(stderr, "[conversion] recomp heap has no room for the codes (%zu bytes); codes off\n", alloc_size);
        ctx->r2 = 0;
        return;
    }
    const gpr offset = reinterpret_cast<uint8_t*>(mem) - rdram;
    const gpr addr = offset + 0xFFFFFFFF80000000ULL;
    for (size_t i = 0; i < s.size(); i++) {
        MEM_B(i, addr) = s[i];
    }
    MEM_B(s.size(), addr) = 0;
    ctx->r2 = addr;
}

// void aki_conversion_apply(void): runs the conversion's native codes table once (librecomp conversion_codes.hpp:
// codes written for this port's revision, any number of them). The cheats mod calls it from its frame hook.
static void mod_conversion_apply(uint8_t* rdram, recomp_context* ctx) {
    constexpr uint32_t rdram_size = 0x800000; // 8 MB (Expansion Pak), the cheats engine's range
    recomp::mods::apply_active_native_codes(rdram, rdram_size);
}

// void aki_conversion_log(const char* msg): one line in the game's log.
static void mod_conversion_log(uint8_t* rdram, recomp_context* ctx) {
    fprintf(stderr, "[conversion] %s\n", _arg_string<0>(rdram, ctx).c_str());
}

static void register_conversion_exports(const std::filesystem::path& /*app_folder*/) {
    recomp::overlays::register_base_export("aki_conversion_codes", mod_conversion_codes);
    recomp::overlays::register_base_export("aki_conversion_log", mod_conversion_log);
    recomp::overlays::register_base_export("aki_conversion_apply", mod_conversion_apply);
}

// [wcw] Texture packs (aki-roadmap#48). A pack is a folder or an .rtz (a zip) with rt64.json at its root, in the mods
// folder or installed from the Mods menu; it shows up there and can be switched on and off while playing (the
// Zelda64Recomp registration). --dump-textures (or WCW_TEX_DUMP=<folder>) saves every texture the game draws as
// <rt64 hash>.png in <app folder>/texture_dump/pack: edit the PNGs you want to change, delete the rest, and copy the
// pack folder (any name) into mods.
static void register_texture_packs(const std::filesystem::path& app_folder, bool dump_textures) {
    recomp::mods::ModContentType texture_pack_content_type{
        .content_filename = "rt64.json",
        .allow_runtime_toggle = true,
        .on_enabled = [](recomp::mods::ModContext& context, const recomp::mods::ModHandle& mod) { recompui::renderer::enable_texture_pack(context, mod); },
        .on_disabled = [](recomp::mods::ModContext&, const recomp::mods::ModHandle& mod) { recompui::renderer::disable_texture_pack(mod); },
        .on_reordered = [](recomp::mods::ModContext&) { recompui::renderer::trigger_texture_pack_update(); },
    };
    const recomp::mods::ModContentTypeId texture_pack_type = recomp::mods::register_mod_content_type(texture_pack_content_type);
    recomp::mods::register_mod_container_type("rtz", std::vector{ texture_pack_type }, false);

    if (dump_textures && (getenv("WCW_TEX_DUMP") == nullptr)) {
        // Read by RT64 (getenv) when the renderer starts.
        const std::filesystem::path dump_folder = app_folder / "texture_dump";
        const std::string dump_folder_u8 = reinterpret_cast<const char*>(dump_folder.u8string().c_str());
#ifdef _WIN32
        _putenv_s("WCW_TEX_DUMP", dump_folder_u8.c_str());
#else
        setenv("WCW_TEX_DUMP", dump_folder_u8.c_str(), 1);
#endif
    }
}

int main(int argc, char** argv) {
    bool show_console = false;
    bool dump_textures = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--show-console") == 0) {
            show_console = true;
        }
        else if (strcmp(argv[i], "--dump-textures") == 0) {
            dump_textures = true;
        }
    }
    (void)show_console;

    // Program identity. The program id names the config/save folder
    // (%LOCALAPPDATA%\NoMercyRecompiled on Windows) — keep it matched to the exe name.
    // Set before anything that resolves the app folder (logging below, config path later).
    recompui::programconfig::set_program_name("WWF No Mercy: Recompiled");
    recompui::programconfig::set_program_id(u8"NoMercyRecompiled");
    // [wcw hfr] 60fps frame interpolation: hooks in the camera multiply (readd_hand_edits) give camera-independent object matrices.
    recompui::programconfig::FrameInterpolation frame_interpolation{};
    frame_interpolation.smooth_rate = 60;
    recompui::programconfig::set_frame_interpolation(frame_interpolation);

#ifdef _WIN32
    wcw_setup_logging(show_console);
#endif
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    fprintf(stderr, "[wcw] main start\n");
#ifdef _WIN32
    std::set_terminate(wcw_terminate_handler);
    SetUnhandledExceptionFilter(wcw_unhandled_filter);

    // [wcw] ultramodern paces VI/timer events with raw Sleep() (timer.cpp), whose
    // granularity is the PER-PROCESS timer resolution on Win10 2004+/Win11. Nothing
    // in-process holds 1ms otherwise, so retrace delivery can quantize to 15.6ms and
    // burst — the >=pri-80 event relay then never drains and starves the game loop
    // (frozen video, live audio, from boot). Hold 1ms for the process lifetime.
    timeBeginPeriod(1);

    // [wcw] DIAGNOSTIC: when running under RenderDoc (renderdoc.dll injected), trigger a
    // one-frame capture ~8s in (title screen rendering steadily by then). The capture is the
    // ground truth for why game draws rasterize nothing (see disasm/libultra.md deep dive).
    {
        HMODULE rdoc = GetModuleHandleA("renderdoc.dll");
        if (rdoc != nullptr) {
            pRENDERDOC_GetAPI getApi = (pRENDERDOC_GetAPI)GetProcAddress(rdoc, "RENDERDOC_GetAPI");
            static RENDERDOC_API_1_1_2* rdocApi = nullptr;
            if (getApi != nullptr && getApi(eRENDERDOC_API_Version_1_1_2, (void**)&rdocApi) == 1) {
                int rdocDelay = 8;
                if (const char* d = getenv("WCW_RDC_T")) { int v = atoi(d); if (v > 0) rdocDelay = v; }
                fprintf(stderr, "[wcw][renderdoc] in-app API active; capture will trigger at t+%ds\n", rdocDelay);
                std::thread([rdocDelay]() {
                    std::this_thread::sleep_for(std::chrono::seconds(rdocDelay));
                    fprintf(stderr, "[wcw][renderdoc] triggering capture NOW\n");
                    // Multi-frame: game workloads land in ~27 of 60 present intervals, so a
                    // single-frame capture can contain only the VI blit. 12 frames guarantees
                    // several captures with real game draws.
                    rdocApi->TriggerMultiFrameCapture(12);
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    fprintf(stderr, "[wcw][renderdoc] captures so far: %u\n", rdocApi->GetNumCaptures());
                }).detach();
            }
        }
    }
#endif
#ifdef _WIN32
    // WORKAROUND: the first DXGI factory + D3D12 device creation must happen on the main
    // thread, or they fast-fail (0xC0000409) when RT64 first touches them on the game
    // thread. (BMHero avoids this because its launcher UI creates a render context on the
    // main thread first.) Prime DXGI + D3D12 here so RT64's later calls on the game thread
    // succeed.
    {
        IDXGIFactory4* tf = nullptr;
        fprintf(stderr, "[wcw] priming DXGI + D3D12 on main thread...\n");
        if (SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&tf))) && tf) {
            IDXGIAdapter1* ad = nullptr;
            for (UINT i = 0; tf->EnumAdapters1(i, &ad) != DXGI_ERROR_NOT_FOUND; i++) {
                ID3D12Device8* dev = nullptr;  // match RT64/plume: it requests ID3D12Device8
                bool ok = SUCCEEDED(D3D12CreateDevice(ad, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)));
                fprintf(stderr, "[wcw]   prime adapter %u D3D12CreateDevice(Device8) ok=%d\n", i, (int)ok);
                if (dev) dev->Release();
                ad->Release();
                if (ok) break;
            }
            tf->Release();
        }
        fprintf(stderr, "[wcw] priming done\n");
    }
#endif
#ifdef _WIN32
    timeBeginPeriod(1);
    SDL_setenv("SDL_AUDIODRIVER", "wasapi", true);
#endif
    SDL_SetMainReady();
    NFD_Init();

    SDL_InitSubSystem(SDL_INIT_AUDIO);
    reset_audio(32000);

    // Source controller mappings file (SDL_GameControllerDB), same as BMHero: lets SDL
    // recognize third-party pads that lack built-in mappings. Missing file is non-fatal.
    std::u8string controller_db_path = (recompui::file::get_program_path() / "recompcontrollerdb.txt").u8string();
    if (SDL_GameControllerAddMappingsFromFile(reinterpret_cast<const char *>(controller_db_path.c_str())) < 0) {
        fprintf(stderr, "Failed to load controller mappings: %s\n", SDL_GetError());
    }

    // Register the game. The entry is stored in the global `supported_games` vector because
    // recompui's launcher reads supported_games[0] (e.g. default_launcher_init_callback) to
    // build the game-options menu; leaving it empty access-violates during boot.
    // No Mercy is documented as a FLASH-cart game (everything saves on-cart; no
    // Controller Pak save support), so the pak emulation should never touch the cart
    // save — keep the separate pak backing regardless (saves/<game id>.pak.bin,
    // [wcw2k] in librecomp si.cpp): if a pak probe does happen it can't corrupt the
    // flash image. VERIFY during bring-up (WM2000 lesson: the shared buffer would
    // have let pak writes corrupt the cart save).
    extern bool wcw_pak_separate_backing;
    wcw_pak_separate_backing = true;

    // Hardware-accurate osAiSetFrequency return (28800 -> 28805 via DAC quantization).
    // WM2000 sizes its audio-heap allocations from the return value; the unquantized
    // return shifted the audio heap onto thread 6's stack ([wcw2k] in librecomp ai.cpp).
    extern bool wcw_ai_accurate_freq;
    wcw_ai_accurate_freq = true;

    recomp::GameEntry game{};
    game.rom_hash = 0x0455F72A0F9FF778ULL;          // XXH3_64bits of the NTSC-U Rev 1 ROM
    game.internal_name = "WWF No Mercy";            // 20-byte header name, trailing spaces trimmed
    game.display_name = "WWF No Mercy";
    game.game_id = u8"wwf.nomercy.us";
    game.mod_game_id = "wwfnomercy";
    game.thumbnail_bytes = std::span<const char>(icon_bytes);
    // No Mercy (NW4E) is documented as FLASH RAM 1Mbit (128 KB) — one of the few
    // flash-cart N64 games, and the reason Rev 0 had its famous save-erasure bug.
    // librecomp supports Flashram (routes the flash command protocol; see
    // librecomp pi.cpp/recomp.cpp). VERIFY during bring-up from the game's save
    // driver: find its PI handle init (WM2000 built an SRAM OSPiHandle in
    // func_80000A88, baseAddress 0xA8000000, device type 3; a flash driver instead
    // issues the 0x78xxxxxx command writes librecomp's flashram path expects).
    game.save_type = recomp::SaveType::Flashram;
    game.is_enabled = true;
    // Must be SIGN-EXTENDED: entrypoint_address is a gpr (int64) and librecomp's MEM_*
    // macros compute `rdram + (addr - 0xFFFFFFFF80000000)`. The bare literal 0x80000400 is
    // unsigned and zero-extends to 0x0000000080000400, which yields a bogus +4GB rdram offset
    // in the initial boot DMA. Cast through int32_t so it sign-extends to 0xFFFFFFFF80000400.
    game.entrypoint_address = (gpr)(int32_t)0x80000400;
    game.entrypoint = recomp_entrypoint;
    supported_games.push_back(game);
    recomp::register_game(supported_games[0]);

    // Config/saves/stored-ROM location: %LOCALAPPDATA%\WCWRecompiled (or next to the exe
    // if a portable.txt file exists in the working dir — handled by get_app_folder_path).
    // librecomp doesn't create the folder itself, and select_rom's stored-ROM write plus
    // the json config writes all assume it exists.
    std::filesystem::path app_folder = recompui::file::get_app_folder_path();
    std::error_code app_folder_ec;
    std::filesystem::create_directories(app_folder, app_folder_ec);
    recomp::register_config_path(app_folder);
    install_bundled_mods(app_folder);
    // [wcw fullconv] Codes in a conversion (AKI_CONVERSION) only run when written for this ROM revision.
    recomp::mods::set_port_rom_revision("nomercy-rev1");
    register_texture_packs(app_folder, dump_textures);
    register_mod_input_exports();
    register_conversion_exports(app_folder);
    wcw::register_wcw_overlays();
    // [wcw romhack] The runtime warns when a ROM-patch mod changes a function the post-recompile pipeline repaired
    // (generated from RecompiledFuncs/repaired_functions.txt; see CMakeLists).
    wcw_register_repaired_functions();
    // [wcw fullconv] Hand-edits that survive a live recompile of their function (src/game/entry_prologues.cpp, aki-roadmap#76).
    wcw_register_entry_prologues();
    // wcw::register_wcw_patches();  // bootstrap: no patches pipeline yet (see CMakeLists)

    // Register UI fonts (loaded from ./assets during render-context init). Without a primary
    // font, recompui throws during boot. Matches BMHero's font registration.
    recompui::register_primary_font("InterVariable.ttf", "Inter Variable");

    // Local multiplayer (WCW is a 4-player game). recompinput's multiplayer mode normally
    // requires every pad to be claimed through the player-assignment modal before it produces
    // any input; our recompinput fork adds auto-assignment ([wcw fix]) so pads claim player
    // slots in plug-in order (pad 1 -> P1, pad 2 -> P2, ...). The keyboard always drives P1
    // via the default player-0 profiles, so solo keyboard/pad play needs no ceremony. The
    // "Assign players" flow in the Controls tab remains for custom arrangements (e.g. making
    // the keyboard P2). Must run before create_controls_tab (the tab snapshots the mode).
    recompinput::players::set_single_player_mode(false);
    recompinput::players::set_player_count_range(1, 4);

    // WCW-specific default bindings (must run before the config tabs load / any profile is
    // created — recompinput forbids changing defaults after first use). WCW's in-ring scheme
    // (manual): D-PAD moves, ANALOG STICK taunts, L = duck/dodge, R = block/guard, C-Down =
    // run, C-Up = climb/flip, C-Left/Right = switch focus, Z = unused. The generic recomp
    // defaults fit badly (movement not on left stick; duck on LB while block is on RT).
    // Layout here: move = left stick + d-pad; taunt = right stick; duck = LEFT trigger and
    // block = RIGHT trigger (mirrored defensive pair); grapple = A, attack = X, run = B,
    // climb/flip = Y, focus = LB/RB, Z parked on left-stick click.
    {
        using recompinput::GameInput;
        using recompinput::InputField;
        auto pad_digital = [](SDL_GameControllerButton b) { return InputField::controller_digital(b); };
        auto pad_analog = [](SDL_GameControllerAxis a, bool positive) { return InputField::controller_analog(a, positive); };

        recompinput::set_default_mapping_for_controller(GameInput::DPAD_LEFT,  { pad_digital(SDL_CONTROLLER_BUTTON_DPAD_LEFT),  pad_analog(SDL_CONTROLLER_AXIS_LEFTX, false) });
        recompinput::set_default_mapping_for_controller(GameInput::DPAD_RIGHT, { pad_digital(SDL_CONTROLLER_BUTTON_DPAD_RIGHT), pad_analog(SDL_CONTROLLER_AXIS_LEFTX, true) });
        recompinput::set_default_mapping_for_controller(GameInput::DPAD_UP,    { pad_digital(SDL_CONTROLLER_BUTTON_DPAD_UP),    pad_analog(SDL_CONTROLLER_AXIS_LEFTY, false) });
        recompinput::set_default_mapping_for_controller(GameInput::DPAD_DOWN,  { pad_digital(SDL_CONTROLLER_BUTTON_DPAD_DOWN),  pad_analog(SDL_CONTROLLER_AXIS_LEFTY, true) });
        recompinput::set_default_mapping_for_controller(GameInput::X_AXIS_NEG, { pad_analog(SDL_CONTROLLER_AXIS_RIGHTX, false) });
        recompinput::set_default_mapping_for_controller(GameInput::X_AXIS_POS, { pad_analog(SDL_CONTROLLER_AXIS_RIGHTX, true) });
        recompinput::set_default_mapping_for_controller(GameInput::Y_AXIS_POS, { pad_analog(SDL_CONTROLLER_AXIS_RIGHTY, false) });
        recompinput::set_default_mapping_for_controller(GameInput::Y_AXIS_NEG, { pad_analog(SDL_CONTROLLER_AXIS_RIGHTY, true) });
        recompinput::set_default_mapping_for_controller(GameInput::L,          { pad_analog(SDL_CONTROLLER_AXIS_TRIGGERLEFT, true) });
        recompinput::set_default_mapping_for_controller(GameInput::R,          { pad_analog(SDL_CONTROLLER_AXIS_TRIGGERRIGHT, true) });
        recompinput::set_default_mapping_for_controller(GameInput::Z,          { pad_digital(SDL_CONTROLLER_BUTTON_LEFTSTICK) });
        recompinput::set_default_mapping_for_controller(GameInput::C_UP,       { pad_digital(recompinput::SDL_CONTROLLER_BUTTON_NORTH) });
        recompinput::set_default_mapping_for_controller(GameInput::C_DOWN,     { pad_digital(recompinput::SDL_CONTROLLER_BUTTON_EAST) });
        recompinput::set_default_mapping_for_controller(GameInput::C_LEFT,     { pad_digital(SDL_CONTROLLER_BUTTON_LEFTSHOULDER) });
        recompinput::set_default_mapping_for_controller(GameInput::C_RIGHT,    { pad_digital(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER) });

        // Keyboard: same semantics — WASD = move (d-pad), IJKL = taunt (analog stick).
        // The generic default had these reversed for WCW (WASD was the stick = taunt).
        recompinput::set_default_mapping_for_keyboard(GameInput::DPAD_LEFT,  { InputField::keyboard(SDL_SCANCODE_A) });
        recompinput::set_default_mapping_for_keyboard(GameInput::DPAD_RIGHT, { InputField::keyboard(SDL_SCANCODE_D) });
        recompinput::set_default_mapping_for_keyboard(GameInput::DPAD_UP,    { InputField::keyboard(SDL_SCANCODE_W) });
        recompinput::set_default_mapping_for_keyboard(GameInput::DPAD_DOWN,  { InputField::keyboard(SDL_SCANCODE_S) });
        recompinput::set_default_mapping_for_keyboard(GameInput::X_AXIS_NEG, { InputField::keyboard(SDL_SCANCODE_J) });
        recompinput::set_default_mapping_for_keyboard(GameInput::X_AXIS_POS, { InputField::keyboard(SDL_SCANCODE_L) });
        recompinput::set_default_mapping_for_keyboard(GameInput::Y_AXIS_POS, { InputField::keyboard(SDL_SCANCODE_I) });
        recompinput::set_default_mapping_for_keyboard(GameInput::Y_AXIS_NEG, { InputField::keyboard(SDL_SCANCODE_K) });
    }

    // Create the standard config tabs (general/graphics/controls/sound) and load them from
    // disk. The input/render/audio paths read these configs during boot; without the tabs,
    // the gfx thread throws "General config has not been created yet" -> std::terminate.
    // (We skip the launcher UI but still need the config state. Mirrors BMHero init_config.)
    recompui::config::GeneralTabOptions general_options{};
    // Rumble works: the game's raw-SI Rumble Pak probe/motor commands are handled by the
    // hybrid pak emulation in librecomp si.cpp (answer the title-screen "Insert a Rumble Pak
    // now" prompt to enable it in-game). The slider must be on — recompinput::update_rumble
    // is a no-op when has_rumble_strength is false.
    general_options.has_rumble_strength = true;
    recompui::config::create_general_tab(general_options);
    recompui::config::create_graphics_tab();
    recompui::config::create_controls_tab();
    recompui::config::create_sound_tab();
    // The Mods tab must be created here, not just selected. The launcher's Mods entry
    // (add_mods_option) only calls config::set_tab(config::mods::id); without this the
    // tab doesn't exist, set_tab is a no-op and the config UI opens on General instead.
    recompui::config::create_mods_tab();
    recompui::config::finalize();

    // ROM intake. Default: the recompui launcher menu — first run shows "Load ROM" (nfd
    // file dialog, validated against the registered hash, then stored/remembered in the
    // config path); later runs show "Start Game" (librecomp's check_all_stored_roms, run
    // inside recomp::start, revalidates the stored copy). WCW_AUTOBOOT=<path|1> bypasses
    // the launcher for dev iteration (tools/cycle.ps1, capture scripts): loads the given
    // ROM path ("1" = wcw.z64 in the working dir) and boots immediately.
    std::u8string game_id = u8"wwf.nomercy.us";
    const char* autoboot = getenv("WCW_AUTOBOOT");
    if (autoboot != nullptr) {
        std::filesystem::path autoboot_rom = (autoboot[0] != '\0' && strcmp(autoboot, "1") != 0)
            ? std::filesystem::path(autoboot) : std::filesystem::path("nomercy.z64");
        auto rom_err = recomp::select_rom(autoboot_rom, game_id);
        if (rom_err != recomp::RomValidationError::Good) {
            exit_error("WCW_AUTOBOOT ROM validation failed (err=%d) for %ls.\n", (int)rom_err, autoboot_rom.c_str());
        }
    }
    else {
        // Launcher menu options. The Mods entry is live: librecomp already calls
        // initialize_mods() + scan_mods() unconditionally from recomp::start
        // (recomp.cpp), so the live recompiler, the mods/ folder under the config path
        // and .nrm scanning were all running before this option existed — only the UI
        // entry point was missing.
        recompui::register_launcher_init_callback([](recompui::LauncherMenu* menu) {
            // Game logo in place of the default program-name text title (mirrors World
            // Tour). The image must be queued before the Image element referencing its
            // src is created.
            menu->remove_default_title();
            static const std::string logo_src = "?/game/wwf.nomercy.us/logo";
            recompui::queue_image_from_bytes_file(logo_src,
                std::vector<char>(logo_bytes, logo_bytes + logo_bytes_size));
            auto context = recompui::get_current_context();
            recompui::Image* logo = context.create_element<recompui::Image>(menu, logo_src);
            logo->set_position(recompui::Position::Absolute);
            logo->set_top(25.0f, recompui::Unit::Percent);
            logo->set_left(50.0f, recompui::Unit::Percent);
            logo->set_translate_2D(-50.0f, -50.0f, recompui::Unit::Percent);
            logo->set_width(520.0f);
            logo->set_height(520.0f * 497.0f / 1200.0f);  // icons/logo.png aspect

            auto* game_options_menu = menu->init_game_options_menu(
                supported_games[0].game_id,
                supported_games[0].mod_game_id,
                supported_games[0].display_name,
                supported_games[0].thumbnail_bytes,
                recompui::GameOptionsMenuLayout::Center);
            game_options_menu->add_start_game_or_load_rom_option();
            game_options_menu->add_setup_controls_option();
            game_options_menu->add_settings_option();
            game_options_menu->add_mods_option();
            game_options_menu->add_exit_option();
        });
    }

    // Callbacks.
    recomp::rsp::callbacks_t rsp_callbacks{ .get_rsp_microcode = get_rsp_microcode };
    ultramodern::renderer::callbacks_t renderer_callbacks{
        .create_render_context = [](uint8_t* rdram, ultramodern::renderer::WindowHandle window_handle, bool developer_mode)
            -> std::unique_ptr<ultramodern::renderer::RendererContext> {
            fprintf(stderr, "[wcw] create_render_context (RT64)...\n");
            extern uint8_t* g_ww_rdram;          // write-watch diag ([nomercy][ww] block below)
            g_ww_rdram = rdram;
            try {
                // Console presentation mode, NOT PresentEarly (which BMHero uses). PresentEarly
                // fires a present the moment a workload writes any previously-displayed
                // framebuffer — correct for one-gfx-task-per-frame games, but WCW builds each
                // frame from MULTIPLE tasks and the last task of a frame PRE-CLEARS the next
                // buffer (fbPair1). PresentEarly presented that freshly-cleared buffer -> one
                // pure black frame per game frame (verified by swapchain readback: a steady
                // [content, content, BLACK] present pattern = constant visible flicker).
                auto ctx = recompui::renderer::create_render_context(rdram, window_handle,
                    ultramodern::renderer::PresentationMode::Console, developer_mode);
                fprintf(stderr, "[wcw] create_render_context done (ctx=%p)\n", (void*)ctx.get());
                return ctx;
            } catch (const std::exception& e) {
                fprintf(stderr, "[wcw] render context EXCEPTION: %s\n", e.what());
                throw;
            } catch (...) {
                fprintf(stderr, "[wcw] render context UNKNOWN exception\n");
                throw;
            }
        },
    };
    ultramodern::gfx_callbacks_t gfx_callbacks{ .create_gfx = create_gfx, .create_window = create_window, .update_gfx = update_gfx };
    ultramodern::audio_callbacks_t audio_callbacks{ .queue_samples = queue_samples, .get_frames_remaining = get_frames_remaining, .set_frequency = set_frequency };
    ultramodern::input::callbacks_t input_callbacks{
        .poll_input = recompinput::poll_inputs,
        .get_input = get_n64_input_for_mods,
        .set_rumble = recompinput::set_rumble,
        .get_connected_device_info = get_connected_device_info,
    };
    // update_rumble runs every VI to ramp/decay the host controller's rumble motor toward the
    // state last set via set_rumble (BMHero registers it the same way).
    ultramodern::events::callbacks_t events_callbacks{ .vi_callback = recompinput::update_rumble, .gfx_init_callback = nullptr };
    ultramodern::error_handling::callbacks_t error_callbacks{ .message_box = recompui::message_box };
    ultramodern::threads::callbacks_t threads_callbacks{ .get_game_thread_name = [](const OSThread*) -> std::string { return "game"; } };

    // Dev auto-boot only: kick off the game once the runtime is up. In the normal flow the
    // launcher's Start Game option calls recomp::start_game from its click handler.
    if (autoboot != nullptr) {
        std::thread starter([game_id]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            std::u8string gid = game_id;
            recomp::start_game(gid, "");
        });
        starter.detach();
    }

#ifdef _WIN32
    // DIAGNOSTIC watchdog (opt-in): set WCW_SAMPLE=<seconds> to dump all thread stacks that
    // many seconds in (WCW_SAMPLE=1 keeps the old ~4s default), to locate a stall.
    if (const char *wcwSampleEnv = getenv("WCW_SAMPLE")) {
        int wcwSampleDelay = atoi(wcwSampleEnv);
        if (wcwSampleDelay <= 1) wcwSampleDelay = 4;
        std::thread([wcwSampleDelay]() {
            std::this_thread::sleep_for(std::chrono::seconds(wcwSampleDelay));
            wcw_sample_all_threads();
        }).detach();
    }
#endif

    // DIAGNOSTIC (opt-in): WCW_QUIT_AFTER=<seconds> requests a graceful quit (the same
    // ultramodern::quit() the quit prompt's "Quit" button calls), so scripted test runs can
    // end without the confirm dialog or a hard kill.
    if (const char *wcwQuitEnv = getenv("WCW_QUIT_AFTER")) {
        const int wcwQuitDelay = atoi(wcwQuitEnv);
        if (wcwQuitDelay > 0) {
            std::thread([wcwQuitDelay]() {
                std::this_thread::sleep_for(std::chrono::seconds(wcwQuitDelay));
                fprintf(stderr, "[wcw] WCW_QUIT_AFTER=%d: quitting\n", wcwQuitDelay);
                ultramodern::quit();
            }).detach();
        }
    }

#ifdef _WIN32
    // [nomercy diag] WCW2K_WRITEWATCH=<vram hex>: hardware watchpoint (DR0, 4-byte write) on an
    // rdram word, applied to every thread in the process by a poller. Catches the exact host
    // RIP of whoever writes the word — built for the deterministic post-attract crash where
    // func_800E2704's saved-s0 stack slot (0x80083900) is stomped with 1 by an actor every
    // indirect probe (mesg sends, RSP tasks, scheduler clients, fb clears) has acquitted.
    // Symbolize logged RIPs offline: rip - base == the NoMercyRecompiled+0x... offset used by
    // tools/annotate_stacks.py.
    if (const char* ww = getenv("WCW2K_WRITEWATCH")) {
        fprintf(stderr, "[nomercy][ww] armed, target vram %s\n", ww);
        static uint32_t ww_vram = (uint32_t)strtoul(ww, nullptr, 16);
        static volatile uint32_t* ww_word = nullptr;
        AddVectoredExceptionHandler(1, [](EXCEPTION_POINTERS* ep) -> LONG {
            if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_SINGLE_STEP) {
                uint64_t base = (uint64_t)GetModuleHandleA(nullptr);
                uint64_t rip = ep->ContextRecord->Rip;
                fprintf(stderr, "[nomercy][ww] watch hit: rip=NoMercyRecompiled+0x%llX tid=%lu value_now=%08X\n",
                    (unsigned long long)(rip - base), GetCurrentThreadId(), ww_word ? *ww_word : 0);
                // [nomercy diag] host backtrace for the first hits: recomp functions are real
                // host functions, so the return-address chain IS the game call chain
                // (symbolize each NoMercyRecompiled+0x offset against the .map). Needed for
                // the rope-matrix hunt: the RIP alone landed in guMtxF2L (a leaf converter);
                // the culprit is the caller that hands it an identity float matrix.
                static volatile long ww_bt_n = 0;
                // [nomercy diag] WCW2K_WW_BT=<n> raises the backtrace cap (default 12) —
                // needed when the interesting hits come late (registry-freeze hunt).
                static long ww_bt_max = [] { const char* v = getenv("WCW2K_WW_BT"); return v ? atol(v) : 12L; }();
                if (InterlockedIncrement(&ww_bt_n) <= ww_bt_max) {
                    CONTEXT c = *ep->ContextRecord;
                    for (int i = 0; i < 14 && c.Rip; i++) {
                        if (c.Rip >= base && c.Rip < base + 0x10000000ull)
                            fprintf(stderr, "[nomercy][ww]   bt[%d]=NoMercyRecompiled+0x%llX\n", i, (unsigned long long)(c.Rip - base));
                        DWORD64 imgBase = 0;
                        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &imgBase, nullptr);
                        if (fe == nullptr) { // leaf frame: return address sits at Rsp
                            c.Rip = *(DWORD64*)c.Rsp;
                            c.Rsp += 8;
                            continue;
                        }
                        PVOID handlerData = nullptr;
                        DWORD64 establisher = 0;
                        RtlVirtualUnwind(UNW_FLAG_NHANDLER, imgBase, c.Rip, fe, &c, &handlerData, &establisher, nullptr);
                    }
                }
                return EXCEPTION_CONTINUE_EXECUTION;
            }
            return EXCEPTION_CONTINUE_SEARCH;
        });
        std::thread([]() {
            // rdram pointer is stashed by the create_render_context callback.
            extern uint8_t* g_ww_rdram;
            while (g_ww_rdram == nullptr) { Sleep(100); }
            uint8_t* rdram_base = g_ww_rdram;
            uint64_t watch_addr = (uint64_t)(rdram_base + (ww_vram - 0x80000000u));
            ww_word = (volatile uint32_t*)watch_addr;
            fprintf(stderr, "[nomercy][ww] watching vram 0x%08X at host %p\n", ww_vram, (void*)watch_addr);
            std::set<DWORD> armed;
            const DWORD self = GetCurrentThreadId();
            while (true) {
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
                if (snap != INVALID_HANDLE_VALUE) {
                    THREADENTRY32 te{ sizeof(te) };
                    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == self) continue;
                        if (armed.count(te.th32ThreadID)) continue;
                        HANDLE th = OpenThread(THREAD_ALL_ACCESS, FALSE, te.th32ThreadID);
                        if (!th) continue;
                        if (SuspendThread(th) != (DWORD)-1) {
                            CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
                            if (GetThreadContext(th, &c)) {
                                c.Dr0 = watch_addr;
                                c.Dr7 = (c.Dr7 & ~0xF0003ull) | 0x1 | (0b01ull << 16) | (0b11ull << 18); // local DR0, write, 4 bytes
                                if (SetThreadContext(th, &c)) armed.insert(te.th32ThreadID);
                            }
                            ResumeThread(th);
                        }
                        CloseHandle(th);
                    }
                    CloseHandle(snap);
                }
                Sleep(300);
            }
        }).detach();
    }
#endif

    // NOTE: graphics-API init (both D3D12 and Vulkan) aborts in a headless/virtual-display
    // session even with a GPU present; it should initialize on a normal local desktop.
    // Leave api_option at its default (Auto -> D3D12 on Windows). To override for testing:
    //   auto gcfg = ultramodern::renderer::get_graphics_config();
    //   gcfg.api_option = ultramodern::renderer::GraphicsApi::Vulkan;  // or D3D12
    //   ultramodern::renderer::set_graphics_config(gcfg);

    fprintf(stderr, "[wcw] calling recomp::start...\n");
    recomp::start(version, {}, rsp_callbacks, renderer_callbacks, audio_callbacks,
        input_callbacks, gfx_callbacks, events_callbacks, error_callbacks, threads_callbacks);
    fprintf(stderr, "[wcw] recomp::start returned\n");

    NFD_Quit();
    return 0;
}
