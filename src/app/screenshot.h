// F12 screenshots of the game image at render resolution (see screenshot.cpp).
#pragma once

namespace screenshot {

void request();  // F12: the next presented frame
// MGTT_PRESENT_SHOT=<frame>[,<frame>...] or <first>-<last>[/<step>] (debugging): the presented image (widescreen,
// overscan crop and all) of those game frames, as screenshots named frame_<N>.png. One is in flight at a time,
// so frames close together may be skipped; the log names the ones saved.
void presentShot(unsigned long long frame);
void poll();     // main thread, every frame: saves arrived pixels (worker thread) and shows a notice

}  // namespace screenshot
