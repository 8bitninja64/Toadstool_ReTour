#pragma once

#include <cstdint>
#include <string>

namespace guest {

// Guest memory below the FST owned by the runtime (two OSContexts, the idle thread's 64 KB stack and the
// native Recomp Options page's message strings and 256 extra window-text nodes, native_menu.cpp).
// Mario Golf starts r1 at 0x817CC000 and OSInit puts ArenaLo at _stack_addr = 0x817DC000
// (retail BI2 debug flag < 2), so this must stay between _stack_addr and the FST (0x817F9540).
constexpr uint32_t kReservedSize = 0x19000;

struct BootInfo {
  uint32_t entry = 0;
  uint32_t reservedBase = 0;
  uint32_t reservedTop = 0;
};
extern BootInfo g_boot;

struct BootOptions {
  std::string rememberedDisc;                       // from settings
  std::string (*pickDisc)() = nullptr;              // asks the user; "" = cancelled
  bool findByName = true;  // also try "Mario Golf: Toadstool Tour (USA).iso" in the working directory / next to the exe
  void (*showError)(const std::string&) = nullptr;  // user-facing error
  std::string modulePath;                           // game module; default: next to the executable
  std::string userDir;                              // also looks for (and builds) the module here
  // Compiles the game module from the disc's executable (written to dolPath) into outPath;
  // called when no module matching the disc exists. nullptr: report an error instead.
  bool (*buildModule)(const std::string& dolPath, const std::string& outPath) = nullptr;
  std::string chosenDisc;                           // out: the disc that was opened
  void (*discOpened)(const std::string& path) = nullptr;  // as soon as it opened (before the module)
};
bool bootFromArgs(int argc, char** argv, BootOptions* opts = nullptr);  // disc, memory, devices, DOL
bool loadDol();
bool setupLowMemory();
uint32_t allocReserved(uint32_t size);  // guest stacks etc. for host-created contexts

}  // namespace guest
