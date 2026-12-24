#pragma once
// The native interface: display lists another process publishes into a shared region (RtxWire.h),
// drawn at present time over the game's frame. Inactive until that region exists for this process.
#include <windows.h>

namespace rtx::present { struct Backend; }

namespace rtx::rtxui {

// Before the frame's drawing begins: opens the region when it appears, closes it when its writer is gone,
// takes the newest frame. True when there is something to draw. Present thread.
bool Prepare(const rtx::present::Backend& b, int fbw, int fbh);
// Between the backend's Begin and End: uploads new glyph texels and draws the frame. Present thread.
void Draw(const rtx::present::Backend& b, HWND hwnd, int fbw, int fbh);
// Window thread: hands a pointer or key message to the native interface. True when the interface took it.
bool Input(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
// Window thread: the RTX_CURSOR_* shape for the pointer, or -1 when it is over the game.
int Cursor(HWND hwnd);

}  // namespace rtx::rtxui
