#pragma once
#include "vkcommon.h"

namespace cg::login {

// The launcher stores the login in %CHAOSGATE_HOME%\login.dat, DPAPI-protected for the current Windows user.
// False once a login has been typed in this process, or while the saved name ends in _C.
bool Available();

// Types the saved username, Enter, waits delayMs, then the password and Enter, into hwnd while it stays in front.
// Refused once the client log shows a town or field load, so a password never lands in chat.
bool Start(HWND hwnd, unsigned delayMs, UINT hotkey);

} // namespace cg::login
