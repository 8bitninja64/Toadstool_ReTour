// Which disc is running. The USA disc (GFTE01) and the European one (GFTP01: English, French, German, Spanish,
// Italian) are two builds of one program: the same functions and data at other addresses. Everything that names a
// game address gives both (region::Addr); tools/port finds the European one.
#pragma once

#include <cstdint>
#include <string>

namespace region {

inline bool g_europe = false;  // set once, before the game code is loaded
inline bool europe() { return g_europe; }

// Selects the region of a disc by its game ID; false when it is not a supported disc.
inline bool select(const std::string& gameId) {
  if (gameId != "GFTE01" && gameId != "GFTP01") return false;
  g_europe = gameId == "GFTP01";
  return true;
}
inline bool supported(const std::string& gameId) { return gameId == "GFTE01" || gameId == "GFTP01"; }

// "the game ID of the disc is ..., expected ...", for messages.
inline std::string wrongDisc(const std::string& gameId) {
  return "is not Mario Golf: Toadstool Tour for the USA or Europe (game ID " + gameId + ", expected GFTE01 or GFTP01).";
}

struct Addr {
  uint32_t usa, eur;
  operator uint32_t() const { return g_europe ? eur : usa; }
};

}  // namespace region
