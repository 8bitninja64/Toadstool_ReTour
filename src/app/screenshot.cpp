// F12 screenshots: Aurora reads back the game image at render resolution (post-processing applied,
// no menu or FPS counter); it is written as a PNG into <user data>/Screenshots on a worker thread.
#include "screenshot.h"

#include "log.h"
#include "overlay.h"
#include "settings.h"

#include <aurora/aurora.h>
#include <png.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <set>
#include <string>
#include <thread>

namespace screenshot {
namespace {

bool g_requested = false;  // waiting for Aurora's pixels
std::chrono::steady_clock::time_point g_requestedAt;
std::mutex g_doneMutex;
std::string g_done;  // the notice for a finished (or failed) save, shown by the main thread
std::atomic_int g_saving{0};
std::string g_tag;  // a presentShot frame: the file name

bool writePng(const std::filesystem::path& path, const uint8_t* rgba, uint32_t w, uint32_t h) {
#ifdef _WIN32
  FILE* f = _wfopen(path.c_str(), L"wb");
#else
  FILE* f = fopen(path.c_str(), "wb");
#endif
  if (!f) return false;
  png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
  png_infop info = png ? png_create_info_struct(png) : nullptr;
  if (!png || !info || setjmp(png_jmpbuf(png))) {
    png_destroy_write_struct(&png, &info);
    fclose(f);
    return false;
  }
  png_init_io(png, f);
  png_set_compression_level(png, 6);
  png_set_IHDR(png, info, w, h, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
               PNG_FILTER_TYPE_DEFAULT);
  png_write_info(png, info);
  png_set_filler(png, 0, PNG_FILLER_AFTER);  // rows are RGBA; the alpha byte is dropped
  for (uint32_t y = 0; y < h; y++) png_write_row(png, const_cast<png_bytep>(rgba + (size_t)y * w * 4));
  png_write_end(png, nullptr);
  png_destroy_write_struct(&png, &info);
  return fclose(f) == 0;
}

std::string timestamp() {
  std::time_t t = std::time(nullptr);
  std::tm tm{};
#ifdef _WIN32
  localtime_s(&tm, &t);
#else
  localtime_r(&t, &tm);
#endif
  char buf[32];
  std::strftime(buf, sizeof(buf), "%Y-%m-%d_%H-%M-%S", &tm);
  return buf;
}

}  // namespace

void request() {
  if (g_requested || g_saving.load() > 2) return;  // one at a time (a few may still be writing)
  g_requested = true;
  g_requestedAt = std::chrono::steady_clock::now();
  aurora_request_screenshot();
}

void presentShot(unsigned long long frame) {
  static std::set<unsigned long long> wanted = [] {
    std::set<unsigned long long> s;
    const char* env = getenv("MGTT_PRESENT_SHOT");
    for (const char* q = env; q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : nullptr) {
      unsigned long long a = 0, b = 0, step = 1;
      const int n = sscanf(q, "%llu-%llu/%llu", &a, &b, &step);
      if (n >= 2)
        for (unsigned long long f = a; f <= b; f += step ? step : 1) s.insert(f);
      else if (n == 1)
        s.insert(a);
    }
    return s;
  }();
  if (wanted.empty() || !wanted.count(frame) || g_requested) return;
  request();
  if (g_requested) g_tag = "frame_" + std::to_string(frame);
}

void poll() {
  {
    std::lock_guard lock(g_doneMutex);
    if (!g_done.empty()) {
      overlay::notify(g_done, 3.0);
      g_done.clear();
    }
  }
  if (!g_requested) return;
  uint8_t* pixels = nullptr;
  uint32_t w = 0, h = 0;
  if (!aurora_take_screenshot(&pixels, &w, &h)) {
    // A readback that never arrives (failed map, no frame presented) must not block later F12 presses.
    if (std::chrono::steady_clock::now() - g_requestedAt > std::chrono::seconds(5)) {
      g_requested = false;
      LOG_WARN("screenshot: no image from the renderer after 5 s");
      overlay::notify("Could not take the screenshot", 3.0);
    }
    return;
  }
  g_requested = false;
  // The overscan crop the window shows (settings::presentCrop), cut out in place.
  if (const settings::Crop c = settings::presentCrop(); c.x0 > 0.0f || c.y0 > 0.0f || c.x1 < 1.0f || c.y1 < 1.0f) {
    const uint32_t x0 = (uint32_t)(c.x0 * w + 0.5f), y0 = (uint32_t)(c.y0 * h + 0.5f);
    const uint32_t x1 = (uint32_t)(c.x1 * w + 0.5f), y1 = (uint32_t)(c.y1 * h + 0.5f);
    if (x1 > x0 && y1 > y0 && x1 <= w && y1 <= h) {
      for (uint32_t y = y0; y < y1; y++)
        std::memmove(pixels + (size_t)(y - y0) * (x1 - x0) * 4, pixels + ((size_t)y * w + x0) * 4, (size_t)(x1 - x0) * 4);
      w = x1 - x0;
      h = y1 - y0;
    }
  }
  namespace fs = std::filesystem;
  const fs::path dir = fs::u8path(overlay::screenshotFolder());
  std::string name = g_tag.empty() ? "ToadstoolReTour_" + timestamp() : g_tag;
  g_tag.clear();
  std::error_code ec;
  fs::create_directories(dir, ec);
  fs::path path = dir / fs::u8path(name + ".png");
  for (int i = 2; fs::exists(path, ec) && i < 100; i++) path = dir / fs::u8path(name + "_" + std::to_string(i) + ".png");
  g_saving++;
  std::thread([pixels, w, h, path] {
    const bool ok = writePng(path, pixels, w, h);
    std::free(pixels);
    auto u8 = path.filename().u8string();
    std::string file(reinterpret_cast<const char*>(u8.c_str()), u8.size());
    if (ok) LOG_INFO("screenshot %ux%u saved: %s", w, h, file.c_str());
    else LOG_WARN("screenshot: cannot write %s", file.c_str());
    std::lock_guard lock(g_doneMutex);
    g_done = ok ? "Screenshot saved: " + file + " (" + std::to_string(w) + "x" + std::to_string(h) + ")"
                : "Could not save the screenshot";
    g_saving--;
  }).detach();
}

}  // namespace screenshot
