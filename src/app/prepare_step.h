// --prepare: the first-start compile without a window, for RecompLauncher's setup step.
#pragma once

#include <string>

namespace prepare {

// True when the command line asks for the setup step (--prepare).
bool requested(int argc, char** argv);

// Checks the disc given with --disc <path>, then compiles the game code from it into userDir like the
// first start does, printing "progress <0..1> <text>" lines and the build's output. Never asks anything
// and opens no window. A disc that is not Mario Golf: Toadstool Tour (USA or Europe) prints "wrong-input game
// <reason>". Already compiled for this release: "progress 1 Already built". Returns the exit code.
// Writes userDir/game_code.ready once the game code is ready (the launcher's prepare.done).
int run(int argc, char** argv, const std::string& userDir);

}  // namespace prepare
