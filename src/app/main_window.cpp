// Windowed runner: Aurora (WebGPU + SDL3) on the main thread; the game runs on its own
// host threads and hands each finished frame over through gx_bridge.
#include "boot.h"
#include "audio_out.h"
#include "gx_bridge.h"
#include "gx_interp.h"
#include "hw.h"
#include "log.h"
#include "first_start.h"
#include "update_check.h"
#include "prepare_step.h"
#include "frame_shot.h"
#include "screenshot.h"
#include "overlay.h"
#include "native_menu.h"
#include "pad_glyphs.h"
#include "discord_presence.h"
#include "test_pad.h"
#include "pad_input.h"
#include "guest_sched.h"
#include "disc.h"
#include "region.h"
#include "settings.h"
#include "widescreen.h"

#include "gx/fifo.hpp"  // Aurora internal: fifo::drain

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <psapi.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <aurora/aurora.h>
#include <aurora/event.h>
#include <aurora/input.hpp>
#include <aurora/main.h>
#include <SDL3/SDL_video.h>
#include <SDL3/SDL_audio.h>
#include <SDL3/SDL_gamepad.h>
#include <SDL3/SDL_init.h>
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_filesystem.h>
#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_mouse.h>
#include <SDL3/SDL_scancode.h>
#include <SDL3/SDL_timer.h>
#include <dolphin/gx.h>
#include <dolphin/pad.h>
#include <dolphin/vi.h>
#include <aurora/texture.hpp>  // after the dolphin headers (uses GX types)

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <cstdlib>
#include <cstring>
#include <filesystem>

#include "shader_fingerprint.h"
#include <string>
#include <thread>
#include <vector>

// Keyboard defaults for port 1 (remappable later): WASD stick, arrows D-pad, IJKL face
// buttons, Q/E triggers, Space Z, Enter Start, numpad C-stick.
static void setDefaultKeys() {
  PADDefaultKeyBindings b{};
  const PADKeyButtonBinding buttons[PAD_BUTTON_COUNT] = {
      {SDL_SCANCODE_LEFT, PAD_BUTTON_LEFT}, {SDL_SCANCODE_RIGHT, PAD_BUTTON_RIGHT}, {SDL_SCANCODE_DOWN, PAD_BUTTON_DOWN},
      {SDL_SCANCODE_UP, PAD_BUTTON_UP},     {SDL_SCANCODE_SPACE, PAD_TRIGGER_Z},    {SDL_SCANCODE_E, PAD_TRIGGER_R},
      {SDL_SCANCODE_Q, PAD_TRIGGER_L},      {SDL_SCANCODE_K, PAD_BUTTON_A},         {SDL_SCANCODE_J, PAD_BUTTON_B},
      {SDL_SCANCODE_L, PAD_BUTTON_X},       {SDL_SCANCODE_I, PAD_BUTTON_Y},         {SDL_SCANCODE_RETURN, PAD_BUTTON_START},
  };
  const PADKeyAxisBinding axes[PAD_AXIS_COUNT] = {
      {SDL_SCANCODE_D, PAD_AXIS_LEFT_X_POS, 100},   {SDL_SCANCODE_A, PAD_AXIS_LEFT_X_NEG, 100},
      {SDL_SCANCODE_W, PAD_AXIS_LEFT_Y_POS, 100},   {SDL_SCANCODE_S, PAD_AXIS_LEFT_Y_NEG, 100},
      {SDL_SCANCODE_KP_6, PAD_AXIS_RIGHT_X_POS, 100}, {SDL_SCANCODE_KP_4, PAD_AXIS_RIGHT_X_NEG, 100},
      {SDL_SCANCODE_KP_8, PAD_AXIS_RIGHT_Y_POS, 100}, {SDL_SCANCODE_KP_2, PAD_AXIS_RIGHT_Y_NEG, 100},
      {SDL_SCANCODE_Q, PAD_AXIS_TRIGGER_L, 100},    {SDL_SCANCODE_E, PAD_AXIS_TRIGGER_R, 100},
  };
  memcpy(b.buttons, buttons, sizeof(buttons));
  memcpy(b.axes, axes, sizeof(axes));
  if (!PADSetDefaultKeyBindings(0, &b)) LOG_WARN("could not set default keyboard bindings");
}

// Game audio (AI DMA output, 32 kHz stereo) to the default playback device. The AI DMA thread keeps
// submitting until the process ends: the lock lets quitting close the stream before SDL shuts down.
static SDL_AudioStream* g_audioStream = nullptr;
static std::mutex g_audioLock;

static void audioSubmit(const int16_t* lr, uint32_t frames) {
  std::lock_guard lk(g_audioLock);
  if (g_audioStream) SDL_PutAudioStreamData(g_audioStream, lr, (int)(frames * 4));
}

static uint32_t audioQueued() {
  std::lock_guard lk(g_audioLock);
  int bytes = g_audioStream ? SDL_GetAudioStreamQueued(g_audioStream) : 0;
  return bytes > 0 ? (uint32_t)bytes / 4 : 0;
}

static void setVolume(float gain) {
  std::lock_guard lk(g_audioLock);
  if (g_audioStream) SDL_SetAudioStreamGain(g_audioStream, gain);
}

static void closeAudio() {
  std::lock_guard lk(g_audioLock);
  if (g_audioStream) SDL_DestroyAudioStream(g_audioStream);
  g_audioStream = nullptr;
}

static void initAudio() {
  if (getenv("MGTT_MUTE")) return;
  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    LOG_WARN("audio unavailable: %s", SDL_GetError());
    return;
  }
  const SDL_AudioSpec spec{SDL_AUDIO_S16, 2, 32000};
  g_audioStream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
  if (!g_audioStream) {
    LOG_WARN("could not open an audio device: %s", SDL_GetError());
    return;
  }
  setVolume(settings::get().mute ? 0.0f : settings::get().volume / 100.0f);
  SDL_ResumeAudioStreamDevice(g_audioStream);
  LOG_INFO("audio: %s driver, device open", SDL_GetCurrentAudioDriver());
  static const audioout::Sink sink{audioSubmit, audioQueued, 32000};
  audioout::setSink(&sink);
}

// Hides the mouse cursor over the window until the mouse is used, and again 2 s after it stops (Aurora's
// AutoHide). Above ImGui's input layer, which otherwise leaves the cursor visible while the F1 menu has the mouse.
static void initCursorAutoHide() {
  aurora::input::register_layer({
      .label = "cursor",
      .priority = aurora::input::kImGuiLayerPriority + 1,
      .onEvent = [](const aurora::input::InputEvent&, void*) { return aurora::input::EventResult::Pass; },
      .pointerMode = [](void*) { return aurora::input::PointerMode::AutoHide; },
  });
}

// Samples host controllers into pad_input and applies the game's rumble requests.
static bool g_padFastForward = false;  // a gamepad's right stick click is held (fast-forward)

static void pollPads() {
  testpad::poll();
  glyphs::pollGamepads();  // the device used last picks the menu's button prompts
  PADStatus st[PAD_MAX_CONTROLLERS] = {};
  PADRead(st);
  padinput::Pad pads[padinput::kPorts];
  unsigned short buttons[4];
  signed char sx[4], sy[4];
  for (int i = 0; i < 4; i++) {
    bool ok = i < PAD_MAX_CONTROLLERS && st[i].err == PAD_ERR_NONE;
    buttons[i] = ok ? st[i].button : 0;
    sx[i] = ok ? st[i].stickX : 0;
    sy[i] = ok ? st[i].stickY : 0;
  }
  // The Back/View/Select button of a PC gamepad also opens the menu (GameCube pads: Z+Start).
  static bool backWas = false;
  bool back = false, rstick = false;
  int nGamepads = 0;
  if (SDL_JoystickID* ids = SDL_GetGamepads(&nGamepads)) {
    for (int i = 0; i < nGamepads; i++)
      if (SDL_Gamepad* gp = SDL_GetGamepadFromID(ids[i])) {
        back |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_BACK);
        rstick |= SDL_GetGamepadButton(gp, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
      }
    SDL_free(ids);
  }
  if (back && !backWas && !overlay::isCapturingKey()) overlay::toggle();
  backWas = back;
  g_padFastForward = rstick;
  overlay::padInput(buttons, sx, sy);
  for (int i = 0; i < padinput::kPorts; i++) {
    pads[i] = {st[i].button, st[i].stickX, st[i].stickY, st[i].substickX, st[i].substickY, st[i].triggerLeft,
               st[i].triggerRight, st[i].analogA, st[i].analogB, st[i].err};
    if (overlay::ownsPads()) pads[i] = {0, 0, 0, 0, 0, 0, 0, 0, 0, st[i].err};  // the menu has the input
    uint32_t cmd;
    if (padinput::takeMotor(i, &cmd)) PADControlMotor((u32)i, cmd);
  }
  padinput::publish(pads);
}

// Window at ~85% of the usable display height (16:9 with widescreen, else 4:3), centered.
static void fitWindowToDisplay(SDL_Window* win, bool widescreen) {
  SDL_Rect usable;
  if (!win || !SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(win), &usable)) return;
  const int aw = widescreen ? 16 : 4, ah = widescreen ? 9 : 3;
  int h = usable.h * 85 / 100;
  int w = h * aw / ah;
  if (w > usable.w * 9 / 10) {
    w = usable.w * 9 / 10;
    h = w * ah / aw;
  }
  SDL_SetWindowSize(win, w, h);
  SDL_SetWindowPosition(win, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
  int pw = 0, ph = 0;
  SDL_GetWindowSizeInPixels(win, &pw, &ph);
  LOG_INFO("window: usable %dx%d, size %dx%d, pixels %dx%d, display scale %.2f", usable.w, usable.h, w, h, pw, ph,
           SDL_GetWindowDisplayScale(win));
}

static void auroraLog(AuroraLogLevel level, const char* module, const char* message, unsigned int len) {
  LogLevel l = level == LOG_DEBUG ? LogLevel::Debug
               : level == LOG_INFO ? LogLevel::Info
               : level == LOG_WARNING ? LogLevel::Warn
               : level == LOG_ERROR ? LogLevel::Error
                                    : LogLevel::Fatal;
  logf(l, "[aurora:%s] %.*s", module, (int)len, message);
  if (level == LOG_FATAL) abort();
}

static std::string userDataDir() {
  // RecompLauncher's data folder for the game ({install}/recompdata): everything goes there when it is set.
#ifdef _WIN32
  std::string data;  // UTF-8 (getenv would give the ANSI code page)
  if (const wchar_t* w = _wgetenv(L"RECOMPLAUNCHER_DATA"); w && *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    data.resize(n > 1 ? n - 1 : 0);
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, data.data(), n, nullptr, nullptr);
  }
#else
  const char* env = getenv("RECOMPLAUNCHER_DATA");
  const std::string data = env ? env : "";
#endif
  if (!data.empty()) {
    std::string dir = data;
    while (dir.size() > 1 && (dir.back() == '/' || dir.back() == '\\')) dir.pop_back();
    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::u8path(dir), ec);
    return dir;
  }
#ifdef _WIN32
  const char* base = getenv("APPDATA");
  std::string dir = std::string(base ? base : ".") + "/Toadstool ReTour";
#else
  // SDL's rule ($XDG_DATA_HOME, else ~/.local/share), which Aurora's memory card and caches follow too.
  std::string dir;
  if (char* pref = SDL_GetPrefPath(nullptr, "Toadstool ReTour")) {
    dir = pref;
    SDL_free(pref);
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
  } else {
    const char* home = getenv("HOME");
    dir = std::string(home ? home : ".") + "/.local/share/Toadstool ReTour";
  }
#endif
  std::error_code ec;
  std::filesystem::create_directories(std::filesystem::u8path(dir), ec);
  return dir;
}

// The game's folder (UTF-8): the remembered disc belongs to one copy of the game.
static std::string programFolder() {
  std::error_code ec;
#ifdef _WIN32
  wchar_t buf[MAX_PATH];
  DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::filesystem::path dir = std::filesystem::path(std::wstring(buf, n)).parent_path();
#else
  std::filesystem::path dir = std::filesystem::read_symlink("/proc/self/exe", ec).parent_path();
#endif
  auto u8 = dir.u8string();
  return std::string(reinterpret_cast<const char*>(u8.c_str()), u8.size());
}

// The folder of the last disc image chosen (by any copy of the game), where the picker opens.
static std::string lastDiscFolder() {
  const std::string& disc = settings::get().disc;
  if (disc.empty()) return {};
  std::error_code ec;
  auto dir = std::filesystem::u8path(disc).parent_path();
  if (!std::filesystem::is_directory(dir, ec)) return {};
  auto u8 = dir.u8string();
  return std::string(reinterpret_cast<const char*>(u8.c_str()), u8.size());
}

static AuroraBackend backendFromSettings(const std::string& name) {
  if (name == "vulkan") return BACKEND_VULKAN;
  if (name == "d3d12") return BACKEND_D3D12;
  if (name == "d3d11") return BACKEND_D3D11;
#ifdef _WIN32
  // Dawn's D3D12 and Vulkan presents ran at ~20 fps even for empty frames on the dev
  // laptop (NVIDIA Optimus); D3D11 presents in ~4 ms.
  return BACKEND_D3D11;
#else
  return BACKEND_AUTO;
#endif
}

static void setFullscreen(bool on) {
  VISetWindowFullscreen(on);
  settings::get().fullscreen = on;
  settings::save();
}

// The frame buffer scale: resolution_scale, or with "Match window" plus supersampling, N x the
// window's height (re-evaluated when the window size changes; Aurora clamps to the GPU's limit).
static float effectiveScale(const settings::Settings& st, uint32_t windowHeight) {
  if (st.resolutionScale > 0.0f || st.ssaa <= 1 || windowHeight == 0) return st.resolutionScale;
  return (float)(st.ssaa * windowHeight) / 480.0f;
}

static const auto g_appStart = std::chrono::steady_clock::now();  // test hooks (MGTT_POST_AT)

// Post-processing and the resampler (live; the game image only, never the menu).
static void applyGraphics() {
  const settings::Settings& st = settings::get();
  AuroraPostProcess pp{};
  pp.aa = st.postAA == settings::PostAA::Fxaa ? AURORA_POST_AA_FXAA : AURORA_POST_AA_NONE;
  pp.sharpness = st.sharpen / 100.0f;
  pp.brightness = st.brightness / 100.0f;
  pp.contrast = st.contrast / 100.0f;
  pp.gamma = st.gamma / 100.0f;
  pp.saturation = st.saturation / 100.0f;
  pp.colorblind = (uint32_t)st.colorblind;  // same order as AuroraColorblind
  pp.colorblindStrength = st.colorblindStrength / 100.0f;
  // Test hook: MGTT_POST_AT=<s> keeps the image neutral until s seconds after start (A/B captures of
  // one held frame under the menu; main loop re-applies at that time).
  static const char* postAt = getenv("MGTT_POST_AT");
  if (postAt && std::chrono::steady_clock::now() - g_appStart < std::chrono::seconds(atoi(postAt))) pp = AuroraPostProcess{0, 0, 0, 1, 1, 1, 0, 1};
  aurora_set_post_process(&pp);
  LOG_INFO("post-processing: aa %u, sharpen %.2f, brightness %.2f, contrast %.2f, gamma %.2f, saturation %.2f, colour-blind %u (%.2f)",
           pp.aa, pp.sharpness, pp.brightness, pp.contrast, pp.gamma, pp.saturation, pp.colorblind, pp.colorblindStrength);
}

// Auto picks the resampler from the render target vs the window: area to scale down (supersampling
// otherwise only reads 2x2 texels of each footprint), bicubic to scale up, a plain copy at 1:1.
static void updateResampler(const AuroraWindowSize& ws) {
  const settings::Settings& st = settings::get();
  AuroraSampler want = SAMPLER_BILINEAR;
  switch (st.downscale) {
  case settings::Downscale::Bilinear: want = SAMPLER_BILINEAR; break;
  case settings::Downscale::Area: want = SAMPLER_AREA; break;
  case settings::Downscale::Bicubic: want = SAMPLER_BICUBIC; break;
  case settings::Downscale::Auto:
    if (ws.fb_height > ws.native_fb_height || ws.fb_width > ws.native_fb_width) want = SAMPLER_AREA;
    else if (ws.fb_height < ws.native_fb_height && ws.fb_width < ws.native_fb_width) want = SAMPLER_BICUBIC;
    break;
  }
  static const char* postAt = getenv("MGTT_POST_AT");  // test hook: the plain bilinear copy until then
  if (postAt && std::chrono::steady_clock::now() - g_appStart < std::chrono::seconds(atoi(postAt))) want = SAMPLER_BILINEAR;
  // Foliage AA (Aurora patch 0014): alpha-tested draws cover MSAA samples by alpha instead of a hard cut.
  // Only with MSAA at start (msaa is a next-start setting), so msaa = 1 keeps the original pipelines.
  static const uint32_t startMsaa = st.msaa;
  static const char* foliageEnv = getenv("MGTT_FOLIAGE_AA");
  static const char* foliageAt = getenv("MGTT_FOLIAGE_AA_AT");  // test hook: off until then, on after (A/B)
  bool foliage = startMsaa > 1 && (foliageEnv ? *foliageEnv == '1' : st.foliageAa);
  if (foliageAt) foliage = startMsaa > 1 && std::chrono::steady_clock::now() - g_appStart >= std::chrono::seconds(atoi(foliageAt));
  static int lastFoliage = -1;
  if ((int)foliage != lastFoliage) {
    lastFoliage = (int)foliage;
    aurora_set_alpha_coverage(foliage);
    LOG_INFO("foliage anti-aliasing (alpha to coverage): %s", foliage ? "on" : "off");
  }
  static int last = -1;
  if ((int)want != last) {
    last = (int)want;
    aurora_set_resampler(want);
    LOG_INFO("present resampler: %s", want == SAMPLER_AREA ? "area" : want == SAMPLER_BICUBIC ? "bicubic" : "bilinear");
  }
}

static void applyDisplay() {
  const settings::Settings& st = settings::get();
  AuroraSetViewportPolicy(st.widescreen ? AURORA_VIEWPORT_STRETCH : AURORA_VIEWPORT_FIT);
  // 0 = window size, N = N x 480 lines
  VISetFrameBufferScale(effectiveScale(st, aurora_get_window_size().native_fb_height));
  applyGraphics();
}

static size_t processMemory() {
#ifdef _WIN32
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) return pmc.PrivateUsage;
#endif
  return 0;
}

static bool g_quit = false;
static void requestQuit() { g_quit = true; }

// Menu > Update / Disc > Restart now: the game starts again with this one's arguments (without a
// --disc, which would override a newly chosen disc).
static int g_argc = 0;
static char** g_argv = nullptr;
static void restartGame() {
  if (update::restart(g_argc, g_argv)) requestQuit();
  else LOG_ERROR("could not start the game again");
}

// Alt+Enter / F11: fullscreen. F1 or Esc: opens and closes the settings menu (pauses), unless a key
// binding or a popup in the menu is waiting for the key. Tab (or a gamepad's right stick click):
// fast-forward while held (or toggled, per settings).
// Frame interpolation: presents per game frame (1 = off). frame_interpolation auto follows the display's
// refresh rate (120 Hz -> 2, 240 Hz -> 4); MGTT_INTERP=<n> overrides the setting (tests). Fast-forward
// turns it off, and a dynamic cap lowers K when the sub-frames do not fit into a game frame.
static int g_interpCap = 4;
static int displayRefreshFactor() {
  static int cached = 1;
  static auto lastQuery = std::chrono::steady_clock::time_point{};
  const auto now = std::chrono::steady_clock::now();
  if (now - lastQuery < std::chrono::seconds(2)) return cached;
  lastQuery = now;
  cached = 1;
  if (SDL_Window* win = aurora_get_window())
    if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win)))
      if (mode->refresh_rate > 0) cached = (int)std::floor(mode->refresh_rate / 59.94f + 0.05f);
  return cached < 1 ? 1 : cached > 4 ? 4 : cached;
}
static int interpFactor() {
  static const int env = getenv("MGTT_INTERP") ? atoi(getenv("MGTT_INTERP")) : -1;
  int f = env >= 0 ? env : (int)settings::get().frameInterp;
  if (f == 1) f = displayRefreshFactor();
  if (f < 2 || hw::g_fastForward.load(std::memory_order_relaxed) != 1) return 1;
  return std::min(f > 4 ? 4 : f, g_interpCap);
}
static bool interpObjects() {
  static const char* env = getenv("MGTT_INTERP_OBJECTS");
  return env ? atoi(env) != 0 : settings::get().interpObjects;
}
// After each game frame: when its K presents took more than 80% of a game frame of work (begin/process/end
// without the pacing waits) for 30 frames in a row, K drops by one for 15 s.
static void noteInterpWork(int k, double ms) {
  static int slow = 0;
  static auto lowered = std::chrono::steady_clock::time_point{};
  // A heavy scene passes: after 15 s the full K is tried again (and lowered again within 30 frames).
  if (g_interpCap < 4 && std::chrono::steady_clock::now() - lowered > std::chrono::seconds(15)) g_interpCap = 4;
  static const bool guard = !getenv("MGTT_INTERP_GUARD") || atoi(getenv("MGTT_INTERP_GUARD")) != 0;  // 0: tests
  if (k < 2 || !guard) return;
  slow = ms > 0.8 * 1001.0 / 60.0 ? slow + 1 : 0;
  if (slow >= 30 && g_interpCap > 1) {
    g_interpCap = k - 1;
    slow = 0;
    lowered = std::chrono::steady_clock::now();
    LOG_WARN("frame interpolation: %d presents per frame take %.1f ms; lowered to %d", k, ms, g_interpCap);
  }
}
static uint64_t hashBytes(const uint8_t* p, uint32_t n) {  // MGTT_INTERP_VERIFY (debug only)
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
  return h;
}

static void handleHotkeys() {
  static bool wasDown = false, escWasDown = false, ffWas = false, ffOn = false;
  const bool* keys = SDL_GetKeyboardState(nullptr);
  bool esc = keys[SDL_SCANCODE_ESCAPE] || keys[SDL_SCANCODE_F1];
  if (esc && !escWasDown && !overlay::wantsEscape()) overlay::toggle();
  escWasDown = esc;
  const settings::Settings& st = settings::get();
  bool ff = (keys[SDL_SCANCODE_TAB] && !overlay::isCapturingKey()) || g_padFastForward;
  if (st.fastForwardToggle) {
    if (ff && !ffWas) ffOn = !ffOn;
  } else {
    ffOn = ff;
  }
  ffWas = ff;
  if (overlay::isOpen()) ffOn = st.fastForwardToggle && ffOn;  // the menu pauses; a toggle stays set
  hw::g_fastForward.store(ffOn && !overlay::isOpen() ? st.fastForward : 1);
  bool alt = keys[SDL_SCANCODE_LALT] || keys[SDL_SCANCODE_RALT];
  bool down = keys[SDL_SCANCODE_F11] || (alt && keys[SDL_SCANCODE_RETURN]);
  if (down && !wasDown) setFullscreen(!VIGetWindowFullscreen());
  wasDown = down;
}

// Aspect ratio of the content framebuffer, which the bridge's projection patch targets.
static void updateAspect() {
  AuroraWindowSize ws = aurora_get_window_size();
  float aspect = 4.0f / 3.0f;
  if (settings::get().widescreen && ws.fb_width && ws.fb_height) aspect = (float)ws.fb_width / (float)ws.fb_height;
  // Overscan crop: the game's frame is built wider in proportion, so its shown part fills the window undistorted.
  const settings::Crop crop = settings::presentCrop();
  if (settings::get().widescreen) aspect *= settings::cropAspectFactor();
  aurora_set_present_crop(crop.x0, crop.y0, crop.x1, crop.y1);
  settings::g_displayAspect.store(aspect);
  // Supersampling follows the window's size.
  static uint32_t lastNativeH = 0;
  if (ws.native_fb_height != lastNativeH) {
    lastNativeH = ws.native_fb_height;
    const settings::Settings& st = settings::get();
    if (st.resolutionScale <= 0.0f && st.ssaa > 1) {
      VISetFrameBufferScale(effectiveScale(st, ws.native_fb_height));
      ws = aurora_get_window_size();
    }
  }
  updateResampler(ws);
  static uint32_t lastW = 0, lastH = 0;
  if (ws.fb_width != lastW || ws.fb_height != lastH) {
    lastW = ws.fb_width;
    lastH = ws.fb_height;
    LOG_INFO("render target %ux%u (window %ux%u)", ws.fb_width, ws.fb_height, ws.native_fb_width, ws.native_fb_height);
  }
}

#ifdef _WIN32
static std::wstring widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  std::wstring w(n > 0 ? n - 1 : 0, L'\0');
  if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
  return w;
}

static std::string narrow(const wchar_t* w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n - 1 : 0, '\0');
  if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
  return s;
}

static std::string pickDisc() {
  wchar_t file[MAX_PATH] = L"";
  OPENFILENAMEW ofn{};
  ofn.lStructSize = sizeof(ofn);
  ofn.lpstrTitle = L"Select your Mario Golf: Toadstool Tour (USA or Europe) GameCube disc image";
  ofn.lpstrFilter = L"GameCube disc image (*.iso;*.gcm;*.rvz;*.wia;*.ciso;*.gcz;*.nfs)\0"
                    L"*.iso;*.gcm;*.rvz;*.wia;*.ciso;*.gcz;*.nfs\0All files\0*.*\0";
  ofn.lpstrFile = file;
  ofn.nMaxFile = MAX_PATH;
  // Opens where the last disc image was (another copy of the game, or before it moved).
  std::wstring startDir = widen(lastDiscFolder());
  if (!startDir.empty()) ofn.lpstrInitialDir = startDir.c_str();
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  return GetOpenFileNameW(&ofn) ? narrow(file) : std::string();
}

static void showError(const std::string& msg) {
  MessageBoxW(nullptr, widen(msg).c_str(), L"Toadstool ReTour", MB_OK | MB_ICONERROR);
}

// First run: compile the game code from the player's disc with tools/make_module.ps1 (next to
// the executable), in a console window that shows the progress.
static bool buildModule(const std::string& dolPath, const std::string& outPath) {
  wchar_t exe[MAX_PATH];
  GetModuleFileNameW(nullptr, exe, MAX_PATH);
  std::filesystem::path root = std::filesystem::path(exe).parent_path();
  std::filesystem::path script = root / "tools" / "make_module.ps1";
  if (!std::filesystem::exists(script)) {
    showError("The game code has not been compiled yet, and the setup files (tools/make_module.ps1) are missing "
              "next to ToadstoolReTour.exe.");
    return false;
  }
  // A release carries its own Python and compiler (tools/bundled-tools.txt): nothing to install.
  const bool standalone = std::filesystem::exists(root / "tools" / "bundled-tools.txt");
  const std::wstring ask =
      std::wstring(L"Before the first game, Toadstool ReTour compiles the game code from your disc. This is done once "
                   L"and takes a few minutes; a window shows the progress.\n\n") +
      (standalone ? L"Everything it needs comes with the game: nothing to install, no internet needed.\n\n"
                  : L"Requirements (development build): Python 3 and Visual Studio 2022 or newer (or its Build Tools) "
                    L"with the C++ and Clang components.\n\n") +
      L"Compile now?";
  if (!getenv("MGTT_AUTO_BUILD") &&
      MessageBoxW(nullptr, ask.c_str(), L"Toadstool ReTour - first start", MB_YESNO | MB_ICONINFORMATION) != IDYES)
    return false;
  std::filesystem::path work = std::filesystem::u8path(dolPath).parent_path();
  std::wstring cmd = L"powershell -NoProfile -ExecutionPolicy Bypass -Command \"& '" + script.wstring() +
                     L"' -Dol '" + widen(dolPath) + L"' -Out '" + widen(outPath) + L"' -Work '" + work.wstring() +
                     L"'; $c = $LASTEXITCODE; if ($c) { Read-Host 'Compiling failed. Press Enter to close' }; exit $c\"";
  STARTUPINFOW si{};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi{};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr,
                      root.wstring().c_str(), &si, &pi)) {
    showError("Cannot start PowerShell to compile the game code.");
    return false;
  }
  // Meanwhile the shaders (a small window with its own progress bar): the game then starts without
  // first-time shader compiles. Not fatal if it cannot start: the game warms them at startup instead.
  std::wstring shaderCmd = L"\"" + std::wstring(exe) + L"\" --precompile-shaders";
  STARTUPINFOW ssi{};
  ssi.cb = sizeof(ssi);
  PROCESS_INFORMATION spi{};
  const bool shaders = !getenv("MGTT_NO_SHADER_WARMUP") &&
                       CreateProcessW(nullptr, shaderCmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                                      root.wstring().c_str(), &ssi, &spi);
  WaitForSingleObject(pi.hProcess, INFINITE);
  if (shaders) {
    WaitForSingleObject(spi.hProcess, INFINITE);
    CloseHandle(spi.hThread);
    CloseHandle(spi.hProcess);
  }
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if (code != 0)
    showError("Compiling the game code failed: the console window shows why (copy its last lines into a report).");
  return code == 0;
}
#else
static std::string exeDir() {
  std::error_code ec;
  return std::filesystem::read_symlink("/proc/self/exe", ec).parent_path().string();
}

// The desktop's file chooser (zenity on GNOME, SteamOS and most others; kdialog on KDE).
static bool g_noChooser = false;

// Single-quoted for /bin/sh.
static std::string shellQuote(const std::string& s) {
  std::string q = "'";
  for (char c : s) q += c == '\'' ? std::string("'\\''") : std::string(1, c);
  return q + "'";
}

static std::string pickDisc() {
  // Opens where the last disc image was (another copy of the game, or before it moved).
  const std::string dir = lastDiscFolder().empty() ? std::string(".") : lastDiscFolder();
  const std::string cmds[] = {
      "zenity --file-selection --title='Select your Mario Golf: Toadstool Tour (USA or Europe) GameCube disc image' "
      "--file-filter='GameCube disc image | *.[iI][sS][oO] *.[gG][cC][mM] *.[rR][vV][zZ] *.[wW][iI][aA] "
      "*.[cC][iI][sS][oO] *.[gG][cC][zZ] *.[nN][fF][sS]' --file-filter='All files | *' --filename=" +
          shellQuote(dir + "/") + " 2>/dev/null",
      "kdialog --title 'Select your Mario Golf: Toadstool Tour (USA or Europe) GameCube disc image' --getopenfilename " + shellQuote(dir) +
          " 'GameCube disc image (*.iso *.gcm *.rvz *.wia *.ciso *.gcz *.nfs)' 2>/dev/null"};
  for (const std::string& cmd : cmds) {
    FILE* p = popen(cmd.c_str(), "r");
    if (!p) continue;
    std::string out;
    char buf[512];
    while (size_t n = fread(buf, 1, sizeof(buf), p)) out.append(buf, n);
    int status = pclose(p);
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    if (status == 0 && !out.empty()) return out;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 1) return {};  // cancelled
    // 127: not installed (sh: command not found); anything else: it could not show itself.
  }
  g_noChooser = true;
  LOG_ERROR("no file chooser (zenity or kdialog) could be shown: start the game with --disc <path to your disc image>");
  return {};
}

static void showError(const std::string& msg) {
  std::string text = msg;
  if (g_noChooser)
    text += "\n\nNo file chooser (zenity or kdialog) could be shown to pick it. Start the game with "
            "--disc \"/path/to/Mario Golf: Toadstool Tour (USA).iso\" (in Steam: Properties > Launch Options).";
  if (!SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Toadstool ReTour", text.c_str(), nullptr))
    LOG_ERROR("cannot show the error message (%s)", SDL_GetError());
}

// First run: compile the game code from the player's disc with tools/make_module.sh (next to the
// executable), in a window that shows the progress (first_start.cpp).
static bool buildModule(const std::string& dolPath, const std::string& outPath) {
  std::filesystem::path script = std::filesystem::path(exeDir()) / "tools" / "make_module.sh";
  if (!std::filesystem::exists(script)) {
    showError("The game code has not been compiled yet, and the setup files (tools/make_module.sh) are missing "
              "next to ToadstoolReTour.");
    return false;
  }
  // Meanwhile the shaders, in their own small window (see the Windows version).
  pid_t shaders = -1;
  if (!getenv("MGTT_NO_SHADER_WARMUP")) {
    std::error_code ec;
    const std::string self = std::filesystem::read_symlink("/proc/self/exe", ec).string();
    shaders = fork();
    if (shaders == 0) {
      execl(self.c_str(), self.c_str(), "--precompile-shaders", (char*)nullptr);
      _exit(127);
    }
  }
  const bool ok = firststart::build(script.string(), dolPath, outPath, !getenv("MGTT_AUTO_BUILD"));
  if (shaders > 0) waitpid(shaders, nullptr, 0);
  return ok;
}
#endif

// Menu > Disc: the player picks another disc image; it must be Mario Golf: Toadstool Tour (USA or Europe). Saved for the
// next start (the running game keeps its disc).
static bool chooseDisc(std::string* message) {
  std::string path = pickDisc();
  if (path.empty()) {
#ifndef _WIN32
    if (g_noChooser) *message = "No file chooser (zenity or kdialog) could be shown: set disc = in " + settings::path() + ".";
#endif
    return false;
  }
  Disc disc;
  if (!disc.open(path)) {
    *message = "Cannot open " + path + ".";
    return false;
  }
  if (!region::supported(disc.gameId())) {
    *message = "That " + region::wrongDisc(disc.gameId());
    return false;
  }
  std::error_code ec;
  auto u8 = std::filesystem::absolute(std::filesystem::u8path(path), ec).u8string();
  settings::get().disc = ec ? path : std::string(reinterpret_cast<const char*>(u8.c_str()), u8.size());
  settings::get().discFor = programFolder();
  settings::save();
  LOG_INFO("disc for the next start: %s", settings::get().disc.c_str());
  return true;
}

// The disc that opened is remembered for this game folder right away (a first start that stops at
// the compile prompt must not ask again). Not a MGTT_DISC override.
static void rememberDisc(const std::string& path) {
  if (getenv("MGTT_DISC")) return;
  settings::Settings& st = settings::get();
  std::error_code ec;
  auto u8 = std::filesystem::absolute(std::filesystem::u8path(path), ec).u8string();
  std::string abs(reinterpret_cast<const char*>(u8.c_str()), u8.size());
  if (!ec && (abs != st.disc || st.discFor != programFolder())) {
    st.disc = abs;
    st.discFor = programFolder();
    settings::save();
  }
}

// Aurora's persistent shader caches (pipeline_cache.db, dawn_cache.db) do not notice when the
// shader generator changes, so a new build could keep using shaders from an older one. They are
// cleared when Aurora's shader/pipeline sources change (MGTT_SHADER_FINGERPRINT, an MD5 of lib/gx,
// lib/gfx and lib/webgpu made at build time), not on every rebuild: each clear costs the player a
// session of first-time shader compiles (50-170 ms each on D3D11, the stutter in fly-bys and shots).
static void invalidateShaderCachesOnUpdate(const std::string& dir) {
  namespace fs = std::filesystem;
  std::error_code ec;
  std::string stamp = "shaders:" MGTT_SHADER_FINGERPRINT;
  fs::path stampFile = fs::u8path(dir) / "shader_cache.stamp";
  std::string old;
  if (FILE* f = fopen(stampFile.string().c_str(), "rb")) {
    char buf[64] = {};
    old.assign(buf, fread(buf, 1, sizeof(buf) - 1, f));
    fclose(f);
  }
  if (old == stamp) return;
  for (const char* name : {"pipeline_cache.db", "pipeline_cache.db-shm", "pipeline_cache.db-wal", "dawn_cache.db",
                           "dawn_cache.db-shm", "dawn_cache.db-wal"})
    fs::remove(fs::u8path(dir) / name, ec);
  if (FILE* f = fopen(stampFile.string().c_str(), "wb")) {
    fwrite(stamp.data(), 1, stamp.size(), f);
    fclose(f);
  }
  LOG_INFO("new build: cleared the shader caches");
}

// Builds every shader the game is known to need before it starts: the pipeline cache (pipeline_cache.db,
// seeded from initial_pipeline_cache.db next to the executable: the shaders of whole play-throughs) is
// compiled by Aurora's workers right after aurora_initialize. Waiting for it here, behind a progress screen,
// means no first-time compile in play (a hitch of 50-170 ms each on D3D11). With Dawn's blob cache
// (dawn_cache.db) warm this takes about a second; cold (first start, a new GPU driver) longer, which is why
// the first start runs it (--precompile-shaders) while the game code compiles.
// Returns false when the window was closed.
static bool warmShaders(bool precompileOnly) {
  if (getenv("MGTT_NO_SHADER_WARMUP")) return true;
  const auto t0 = std::chrono::steady_clock::now();
  size_t total = aurora_get_pending_pipelines(), lastPending = total;
  if (total == 0) return true;
  LOG_INFO("preparing %zu shaders", total);
  auto lastProgress = t0;
  bool open = true;
  while (open) {
    const size_t pending = aurora_get_pending_pipelines();
    if (pending == 0) break;
    if (pending > total) total = pending;
    const auto now = std::chrono::steady_clock::now();
    if (pending != lastPending) lastPending = pending, lastProgress = now;
    if (now - lastProgress > std::chrono::seconds(30)) {  // a stuck compile: start anyway
      LOG_WARN("shader warmup: no progress for 30 s (%zu left)", pending);
      break;
    }
    const AuroraEvent* event = aurora_update();
    while (event && event->type != AURORA_NONE) {
      if (event->type == AURORA_EXIT) open = false;
      ++event;
    }
    if (aurora_begin_frame()) {
      char detail[160];
      snprintf(detail, sizeof detail, "%s%zu of %zu", precompileOnly ? "While the game code compiles: " : "",
               total - pending, total);
      overlay::drawProgress("Preparing shaders", detail, float(total - pending) / float(total));
      aurora_end_frame();
    } else {
      SDL_Delay(5);
    }
  }
  LOG_INFO("shaders ready in %.1f s",
           std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
  return open;
}

int main(int argc, char** argv) {
#ifdef _WIN32
  // Arguments as UTF-8, like every other path here (a disc image in a folder with non-ASCII characters): the
  // C runtime's argv is in the ANSI code page.
  static std::vector<std::string> utf8Args;
  static std::vector<char*> utf8Argv;
  int wideCount = 0;
  if (LPWSTR* wide = CommandLineToArgvW(GetCommandLineW(), &wideCount)) {
    for (int i = 0; i < wideCount; i++) utf8Args.push_back(narrow(wide[i]));
    LocalFree(wide);
    for (std::string& a : utf8Args) utf8Argv.push_back(a.data());
    utf8Argv.push_back(nullptr);
    argc = wideCount;
    argv = utf8Argv.data();
  }
#endif
  g_argc = argc;
  g_argv = argv;
  // --prepare: RecompLauncher's setup step compiles the game code without a window, then quits.
  if (prepare::requested(argc, argv)) {
    const int code = prepare::run(argc, argv, userDataDir());
    fflush(nullptr);
    std::_Exit(code);
  }
  update::cleanup();  // the files the last update replaced
  invalidateShaderCachesOnUpdate(userDataDir());
  settings::load(userDataDir() + "/settings.ini");
  settings::Settings& st = settings::get();
  guest::BootOptions boot;
  // The remembered disc counts only for the game folder it was chosen for: settings.ini is shared by
  // every copy of the game, and a new copy should ask (its picker opens at the last disc's folder).
  // No guessing a disc by its file name either: the player picks it.
  boot.rememberedDisc = st.discFor == programFolder() ? st.disc : std::string();
  boot.findByName = false;
  boot.pickDisc = pickDisc;
  boot.discOpened = rememberDisc;
  boot.showError = showError;
  boot.buildModule = buildModule;
  boot.userDir = userDataDir();
  // --precompile-shaders: only build the shader cache (started by the first-start compile, next to it).
  bool precompileOnly = false;
  for (int i = 1; i < argc; i++) precompileOnly |= strcmp(argv[i], "--precompile-shaders") == 0;
  if (!precompileOnly && !guest::bootFromArgs(argc, argv, &boot)) return 1;

  AuroraConfig config{};
  config.appName = "Toadstool ReTour";
  // One user data folder for everything (memory card, caches, settings, texture packs): Aurora would
  // otherwise ask SDL for its own (the same folder for players, but it ignores an APPDATA override).
  const std::string auroraUserDir = boot.userDir + "/";
  config.userPath = auroraUserDir.c_str();
  config.cachePath = auroraUserDir.c_str();
  config.logCallback = auroraLog;
  config.logLevel = getenv("MGTT_AURORA_DEBUG") ? LOG_DEBUG : LOG_INFO;
  config.windowWidth = st.windowWidth > 0 ? (uint32_t)st.windowWidth : 1280;
  config.windowHeight = st.windowHeight > 0 ? (uint32_t)st.windowHeight : 720;
  config.vsync = st.vsync || getenv("MGTT_VSYNC");  // the game paces itself on the VI retrace
  config.msaa = st.msaa;
  config.maxTextureAnisotropy = (uint16_t)st.anisotropy;
  // Started from RecompLauncher's Big Picture mode (a controller on the couch): full screen.
  const char* launcherMode = getenv("RECOMPLAUNCHER_MODE");
  const bool bigPicture = launcherMode && !strcmp(launcherMode, "bigpicture");
  config.startFullscreen = (st.fullscreen || bigPicture) && !precompileOnly;
  if (precompileOnly) config.windowWidth = 640, config.windowHeight = 360;
  config.desiredBackend = backendFromSettings(getenv("MGTT_BACKEND") ? getenv("MGTT_BACKEND") : st.backend);
  config.allowCpuAdapter = getenv("MGTT_CPU_GPU") != nullptr;  // software renderers (lavapipe): tests only
  config.allowTextureDumps = st.dumpTextures;
  config.mem1Size = 0;  // guest memory is owned by the runtime
  config.mem2Size = 0;
  aurora_initialize(argc, argv, &config);
  // Aurora falls back to its Null backend when no graphics adapter works: the game would run with
  // sound and no picture. Say why instead (MGTT_ALLOW_NULL_GPU=1 keeps running, for tests).
  if (aurora_get_backend() == BACKEND_NULL && !getenv("MGTT_ALLOW_NULL_GPU")) {
    showError("No usable graphics driver was found. Toadstool ReTour needs Vulkan"
#ifdef _WIN32
              " or Direct3D 11/12"
#endif
              " (update or install your GPU driver; on Linux, Mesa's Vulkan drivers or NVIDIA's). The log "
              "names the adapters that were tried.");
    aurora_shutdown();
    fflush(nullptr);
    std::_Exit(1);
  }
  if (st.windowWidth <= 0 || st.windowHeight <= 0) fitWindowToDisplay(aurora_get_window(), st.widescreen);
  applyDisplay();
  if (st.texturePacks) {
    // Dolphin-format packs (tex1_WxH_hash_fmt.dds/.png ...) from the mods folder next to the program (created
    // here). Everything under it is read (recursively, keyed by file name), so the Dolphin layouts all work:
    // mods/GFTE01/... (GFTP01 for Europe), mods/GFT/... (3-letter id, e.g. NickPancakes' 4x UI pack) or an unzipped resource pack
    // (mods/<pack>/textures/GFT/...). The older place, <user data>/Textures, is still read when it exists;
    // mods is loaded last, so its files win.
    std::error_code texEc;
    const auto oldRoot = std::filesystem::u8path(userDataDir()) / "Textures";
    if (std::filesystem::is_directory(oldRoot, texEc)) (void)aurora::texture::load_replacement_directory(oldRoot);
    (void)aurora::texture::load_replacement_directory(std::filesystem::u8path(update::modsFolder()));
  }
  initCursorAutoHide();
  overlay::init({setFullscreen, applyDisplay, applyGraphics, setVolume, requestQuit, restartGame, chooseDisc});
  if (precompileOnly) {
    SDL_SetWindowTitle(aurora_get_window(), "Toadstool ReTour - preparing shaders");
    warmShaders(true);
    aurora_shutdown();
    return 0;
  }
  if (st.updateCheck && !getenv("MGTT_NO_UPDATE_CHECK") && !update::managedByLauncher()) update::checkStart();
  discord::start();  // idle unless discord_presence is on with an application id
  if (getenv("MGTT_TOPMOST")) SDL_SetWindowAlwaysOnTop(aurora_get_window(), true);  // for screenshots
  // Aurora's GX state defaults; the game's own GXInit stream then sets everything it uses.
  static uint8_t auroraFifo[0x40000];
  GXInit(auroraFifo, sizeof(auroraFifo));
  setDefaultKeys();
  PADInit();
  PADSetKeyboardActive(0, TRUE);
  testpad::init();

  if (getenv("MGTT_AURORA_BENCH")) {  // bare Aurora loop timing, no game
    auto t0 = std::chrono::steady_clock::now();
    int n = 0;
    while (n < 300) {
      aurora_update();
      if (aurora_begin_frame()) {
        aurora_end_frame();
        n++;
      }
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    LOG_INFO("aurora bench: %.2f ms per frame", ms / n);
    aurora_shutdown();
    return 0;
  }

  if (!warmShaders(false)) {
    aurora_shutdown();
    return 0;
  }
  gxbridge::init();
  frameshot::init();
  initAudio();
  hw::start();
  std::thread([] { sched::runMainThread(guest::g_boot.entry); }).detach();

  std::vector<uint8_t> frame;
  gxinterp::FrameMeta prevMeta, curMeta;  // frame interpolation records of frames N-1 and N
  uint64_t frames = 0;
  bool exiting = false;
  bool holding = false;  // a guest frame kept (not consumed) while paused
  unsigned long long consumedFrames = 0;
  float fps = 0.0f;
  uint64_t fpsFrames = 0;
  auto fpsStart = std::chrono::steady_clock::now();
  while (!exiting && !g_quit) {
    const AuroraEvent* event = aurora_update();
    while (event && event->type != AURORA_NONE) {
      if (event->type == AURORA_EXIT) exiting = true;
      if (event->type == AURORA_SDL_EVENT && event->sdl.type == SDL_EVENT_KEY_DOWN) glyphs::noteKeyboard();
      // F12: screenshot of the game image (screenshot.cpp). From the key event, so a short press is
      // not missed while a frame takes long (the keyboard state only shows keys held at poll time).
      if (event->type == AURORA_SDL_EVENT && event->sdl.type == SDL_EVENT_KEY_DOWN && !event->sdl.key.repeat &&
          event->sdl.key.scancode == SDL_SCANCODE_F12 && !overlay::isCapturingKey())
        screenshot::request();
      // F9: hide or show the in-match HUD (photo mode; the GX bridge moves the HUD draws off screen).
      if (event->type == AURORA_SDL_EVENT && event->sdl.type == SDL_EVENT_KEY_DOWN && !event->sdl.key.repeat &&
          event->sdl.key.scancode == SDL_SCANCODE_F9 && !overlay::isCapturingKey()) {
        settings::Settings& st = settings::get();
        st.hideHud = !st.hideHud;
        settings::save();
        overlay::notify(st.hideHud ? "HUD hidden (F9 shows it)" : "HUD shown");
      }
      ++event;
    }
    if (exiting) break;
    handleHotkeys();
    // Test hook (with MGTT_UPDATE_API): install a found update and restart into it, no clicks.
    if (static const bool autoUpdate = getenv("MGTT_UPDATE_AUTOINSTALL") != nullptr; autoUpdate) {
      static bool started = false, restarted = false;
      if (!started && update::checkStatus().state == update::Release::Available) {
        started = true;
        update::installStart(update::checkStatus());
      }
      if (!restarted && update::installStatus().state == update::Install::Done) {
        restarted = true;
        restartGame();
      }
    }
    if (const char* at = getenv("MGTT_POST_AT")) {  // test hook (applyGraphics)
      static bool applied = false;
      if (!applied && std::chrono::steady_clock::now() - g_appStart >= std::chrono::seconds(atoi(at))) {
        applied = true;
        applyGraphics();
      }
    }
    if (const char* at = getenv("MGTT_MENU_AT")) {  // test hook: open the menu after N seconds
      static bool opened = false;
      static const auto start = std::chrono::steady_clock::now();
      if (!opened && std::chrono::steady_clock::now() - start > std::chrono::seconds(atoi(at))) {
        opened = true;
        if (!overlay::isOpen()) overlay::toggle();
      }
    }
    if (static const bool cursorLog = getenv("MGTT_CURSOR_LOG") != nullptr; cursorLog) {  // test hook
      static int was = -1;
      if (const int now = SDL_CursorVisible(); now != was) LOG_INFO("mouse cursor: %s", (was = now) ? "shown" : "hidden");
    }
    updateAspect();
    pollPads();
    const bool paused = overlay::isOpen();

    // Frame interpolation (experimental, gx_interp.h): K presents per game frame in a match. The bridge
    // records matrix loads while it is wanted; sub-frames are only made for frames prepare() accepts.
    const int kWanted = paused ? 1 : interpFactor();
    gxbridge::setInterpolation(kWanted > 1);

    // While paused the last frame is shown again (its data stays valid: the guest waits at
    // the next handoff), so the menu has something to draw over.
    const bool fresh = !holding && gxbridge::takeFrame(frame, &curMeta, 8);
    bool haveFrame = holding || fresh;
    if (!haveFrame && !paused) continue;
    if (paused) std::this_thread::sleep_for(std::chrono::milliseconds(12));

    using clk = std::chrono::steady_clock;
    // MGTT_PERF hitch breakdown: when the game frame arrived after the last present ended.
    static clk::time_point lastPresentEnd{};
    const double gameWaitMs =
        fresh && lastPresentEnd.time_since_epoch().count() ? std::chrono::duration<double, std::milli>(clk::now() - lastPresentEnd).count() : 0;
    static double tBegin = 0, tProc = 0, tEnd = 0;
    const int K = fresh && !paused && kWanted > 1 ? kWanted : 1;
    bool interp = false;
    static const bool interpStats = getenv("MGTT_INTERP_STATS") != nullptr;
    static const bool interpCheck = getenv("MGTT_INTERP_CHECK") != nullptr;
    static const bool interpVerify = getenv("MGTT_INTERP_VERIFY") != nullptr;
    static gxinterp::Stats istats;
    static uint64_t offsetErrors = 0, bufferChanges = 0, buffersChecked = 0;
    std::vector<uint64_t> bufHashes;
    if (fresh) {
      if (K > 1) interp = gxinterp::prepare(prevMeta, curMeta, interpObjects(), interpStats ? &istats : nullptr);
      if (interpCheck && curMeta.eligible) offsetErrors += gxinterp::checkOffsets(frame, curMeta);
      if (interpVerify && interp)
        for (auto& [ptr, size] : curMeta.buffers) bufHashes.push_back(hashBytes(ptr, size));
    }
    const int n = interp ? K : 1;
    static const float forceAlpha = getenv("MGTT_INTERP_FORCE_ALPHA") ? (float)atof(getenv("MGTT_INTERP_FORCE_ALPHA")) : -1.0f;
    // A frame that is not interpolated (camera cut) while interpolation runs is shown when the real
    // frame would have been, so the cadence does not jump.
    const int64_t P = 1001000000ll / 60;
    const int64_t lateBy = !interp && K > 1 && curMeta.eligible ? (int64_t)(K - 1) * P / K : 0;
    int64_t base = 0;
    double work = 0;  // ms of begin + process + end over the sub-frames (dynamic K guard)
    const unsigned long long frameId = consumedFrames;  // shots of every sub-frame carry the game frame's number
    for (int j = 0; j < n; j++) {
      const bool last = j == n - 1;
      const float alpha = forceAlpha >= 0.0f ? forceAlpha : (float)(j + 1) / n;
      auto t0 = clk::now();
      bool began = aurora_begin_frame();
      auto t1 = clk::now();
      if (began) {
        static const bool empty = getenv("MGTT_EMPTY_FRAMES") != nullptr;  // pacing diagnostics
        static const bool memWatch = getenv("MGTT_MEMWATCH") != nullptr;  // leak hunting
        size_t before = memWatch ? processMemory() : 0;
        if (!last) gxinterp::apply(frame, curMeta, alpha);
        if (haveFrame && !empty) GXCallDisplayList(frame.data(), (u32)frame.size());
        // After a sub-frame, the XF state the next submission starts from is the real frame's.
        if (!last && !curMeta.restoreTail.empty())
          GXCallDisplayList(curMeta.restoreTail.data(), (u32)curMeta.restoreTail.size());
        if (haveFrame && !holding) {
          if (last) frameshot::capture(frameId);
          else frameshot::captureSub(frameId, j);
        }
        frameshot::poll();
        if (haveFrame && !holding && last) screenshot::presentShot(frameId);
        screenshot::poll();
        overlay::draw(fps, consumedFrames);
        // Changes made in the game's own Options screen (Recomp Options): applied here like the F1 menu's.
        if (uint32_t todo = nativemenu::takePending()) {
          const settings::Settings& st = settings::get();
          if (todo & nativemenu::kApplyFullscreen) VISetWindowFullscreen(st.fullscreen);
          if (todo & nativemenu::kApplyDisplay) applyDisplay();
          else if (todo & nativemenu::kApplyGraphics) applyGraphics();
          if (todo & nativemenu::kApplyVolume) setVolume(st.mute ? 0.0f : st.volume / 100.0f);
          if (todo & nativemenu::kSave) settings::save();
          if (todo & nativemenu::kOpenMods) update::openFolder(update::modsFolder());
        }
        // Once the FIFO is processed Aurora holds its own copies of everything it read from
        // guest memory: let the game build its next frame while this one is presented.
        aurora::gx::fifo::drain();
        if (!last) gxinterp::restore(frame, curMeta);
        if (memWatch) {
          size_t after = processMemory();
          if (after > before + (256u << 20)) {
            LOG_ERROR("frame %llu grew the process by %zu MB (%zu bytes of commands); saved build/leakframe.bin",
                      (unsigned long long)frames, (after - before) >> 20, frame.size());
            if (FILE* f = fopen("build/leakframe.bin", "wb")) {
              fwrite(frame.data(), 1, frame.size(), f);
              fclose(f);
            }
          }
        }
      }
      if (j == 0) {
        if (haveFrame && !paused) {
          gxbridge::frameConsumed();
          holding = false;
          fpsFrames++;
          consumedFrames++;
        } else if (haveFrame) {
          holding = true;
        }
        // Devices stop only once a frame is held: the game needs retraces to finish that frame.
        hw::g_paused.store(paused && holding);
      }
      if (began) {
        // Present game frames on the VI retrace tick (the game has already been released to build the
        // next one): frames finished early or late in a period no longer shift the presentation, which
        // otherwise swung between ~9 and ~27 ms apart around the 60 Hz average. With vsync the display
        // paces instead. Interpolated sub-frames go out on sub-ticks: alpha 1/K at the tick, the real
        // frame (K-1)/K of a period later.
        static const bool tickPacing = !getenv("MGTT_NO_TICK_PACING");
        const bool shown = haveFrame && !paused;  // a new game frame (not the held one under the menu)
        const auto tp = clk::now();
        if (tickPacing && shown && !settings::get().vsync) {
          if (j == 0) base = hw::nextRetraceNs();
          const int64_t tick = base + (int64_t)j * P / n + lateBy;
          const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now().time_since_epoch()).count();
          if (tick > now && tick - now < 40'000'000) {
            // Sleep to ~1 ms before, then spin: sleeps alone are 1 ms coarse.
            if (tick - now > 1'500'000) std::this_thread::sleep_for(std::chrono::nanoseconds(tick - now - 1'200'000));
            while (std::chrono::duration_cast<std::chrono::nanoseconds>(clk::now().time_since_epoch()).count() < tick) {}
          }
        }
        auto t2 = clk::now();
        aurora_end_frame();
        auto t3 = clk::now();
        work += std::chrono::duration<double, std::milli>((tp - t0) + (t3 - t2)).count();
        // MGTT_PERF: frame pacing once per second, measured at presentation: game frames shown, the
        // longest gap between two and how many gaps exceeded 20 ms (a missed 60 Hz frame), and with
        // frame interpolation all presents and the longest gap between any two.
        static const bool pacing = getenv("MGTT_PERF") != nullptr;
        if (pacing && shown) {
          static clk::time_point last_{}, lastAny{}, secStart = clk::now();
          static int nf = 0, np = 0, hitches = 0;
          static double worst = 0, worstAny = 0;
          auto now = clk::now();
          if (lastAny.time_since_epoch().count())
            worstAny = std::max(worstAny, std::chrono::duration<double, std::milli>(now - lastAny).count());
          lastAny = now;
          np++;
          if (last) {
            if (last_.time_since_epoch().count()) {
              double gap = std::chrono::duration<double, std::milli>(now - last_).count();
              worst = std::max(worst, gap);
              hitches += gap > 20.0;
              if (gap > 30.0)  // which side was late: the game (its frame) or Aurora (begin/process/end)
                LOG_INFO("hitch %.1f ms: game frame came %.1f ms after the last present; begin %.1f, process %.1f, end %.1f ms (%zu KB)",
                         gap, gameWaitMs, std::chrono::duration<double, std::milli>(t1 - t0).count(),
                         std::chrono::duration<double, std::milli>(t2 - t1).count(),
                         std::chrono::duration<double, std::milli>(t3 - t2).count(), frame.size() >> 10);
            }
            last_ = now;
            nf++;
          }
          if (now - secStart >= std::chrono::seconds(1)) {
            static double lastCpu = 0;
            const double cpu = mainGuestThreadCpuMs();
            LOG_INFO("pacing: %d frames/s, longest gap %.1f ms, %d over 20 ms, %d presents/s (longest %.1f ms), game CPU %.2f ms/frame%s",
                     nf, worst, hitches, np, worstAny, nf ? (cpu - lastCpu) / nf : 0.0, widescreen::inMatch() ? " (match)" : "");
            lastCpu = cpu;
            nf = np = hitches = 0;
            worst = worstAny = 0;
            secStart = now;
          }
        }
        if (last) lastPresentEnd = clk::now();
        tBegin += std::chrono::duration<double, std::milli>(t1 - t0).count();
        tProc += std::chrono::duration<double, std::milli>(t2 - t1).count();
        tEnd += std::chrono::duration<double, std::milli>(t3 - t2).count();
        static const bool perf = getenv("MGTT_PERF") != nullptr;
        if (perf && last && frames % 100 == 99) {
          LOG_INFO("aurora: begin %.1f ms, process %.1f ms, end %.1f ms per frame", tBegin / 100, tProc / 100, tEnd / 100);
          tBegin = tProc = tEnd = 0;
        }
      }
    }
    if (fresh) {
      if (interpVerify && interp) {  // the buffers frame N points at must not change while it is shown again
        for (size_t k = 0; k < bufHashes.size(); k++)
          bufferChanges += hashBytes(curMeta.buffers[k].first, curMeta.buffers[k].second) != bufHashes[k];
        buffersChecked += bufHashes.size();
      }
      noteInterpWork(interp ? n : 0, work);
      if (interpStats) {
        static auto statStart = clk::now();
        if (clk::now() - statStart >= std::chrono::seconds(1)) {
          const gxinterp::Stats& s = istats;
          LOG_INFO("interp: K %d, %u frames, %u interpolated, %u cuts, %u no consensus, %u ineligible; per frame %.0f matched, "
                   "%.0f camera, %.0f untouched loads, %.1f unkeyed 3D draws; prepare %.2f ms; offset errors %llu; "
                   "buffers changed %llu of %llu",
                   K, s.frames, s.interpolated, s.cuts, s.noConsensus, s.ineligible,
                   s.interpolated ? (double)s.matched / s.interpolated : 0.0, s.interpolated ? (double)s.camera / s.interpolated : 0.0,
                   s.interpolated ? (double)s.untouched / s.interpolated : 0.0,
                   s.interpolated ? (double)s.unkeyed / s.interpolated : 0.0, s.frames ? s.prepareMs / s.frames : 0.0,
                   (unsigned long long)offsetErrors, (unsigned long long)bufferChanges, (unsigned long long)buffersChecked);
          istats = {};
          statStart = clk::now();
        }
      }
      prevMeta.swap(curMeta);  // N's records pair with N+1's
    }
    auto now = clk::now();
    double span = std::chrono::duration<double>(now - fpsStart).count();
    if (span >= 0.5) {
      fps = (float)(fpsFrames / span);
      fpsFrames = 0;
      fpsStart = now;
    }
    if (++frames % 600 == 0) LOG_INFO("presented %llu frames", (unsigned long long)frames);
    // Match start/end in the log (test runs check that scripted input reached live play).
    discord::update(widescreen::inMatch());
    static bool wasInMatch = false;
    if (bool m = widescreen::inMatch(); m != wasInMatch) {
      wasInMatch = m;
      LOG_INFO("match %s at frame %llu", m ? "on" : "off", (unsigned long long)frames);
    }
  }
  hw::g_paused.store(false);
  gxbridge::shutdown();
  closeAudio();
  aurora_shutdown();
  discord::shutdown();
  update::execPendingRestart();
  // The game's threads are still running: returning would destroy the runtime's globals (the guest
  // thread list ...) under them, and a thread that then looks itself up aborts the process.
  fflush(nullptr);
  std::_Exit(0);
}
