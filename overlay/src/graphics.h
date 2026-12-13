#pragma once
#include <cstdint>

#include <windows.h>

namespace cg::graphics {

// Display settings through the client's own console command handler, the path its hidden
// graphics panel uses. Only the commands in graphics.cpp's allow list are accepted.

// Queues one command such as "ssao 0.5". 1 when it was accepted.
uint8_t Command(const char* cmd);
// 0 not started, 1 locating the client, 2 ready, 3 unavailable on this client build.
uint8_t State();
// 1 while the client's own UI is hidden (F12); 0 when shown or unknown.
uint8_t UiHidden();

// Render thread, once per frame.
void Tick();
// Window thread. True when msg was the overlay's own run request.
bool OnMessage(UINT msg, bool inFrame);

} // namespace cg::graphics
