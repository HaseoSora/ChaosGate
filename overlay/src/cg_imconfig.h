#pragma once

// An assert inside the game process must never abort it.
namespace cg { void AssertFailed(const char* expr, const char* file, int line); }
#define IM_ASSERT(_EXPR) ((_EXPR) ? (void)0 : cg::AssertFailed(#_EXPR, __FILE__, __LINE__))

// The default IME hook calls Imm* on the render thread, which can send messages to the game window.
#define IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS
// The default clipboard code sends synchronous messages to the clipboard owner, which may be the game window.
#define IMGUI_DISABLE_WIN32_DEFAULT_CLIPBOARD_FUNCTIONS
#define IMGUI_DISABLE_OBSOLETE_FUNCTIONS
