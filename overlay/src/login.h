#pragma once

namespace cg::login {

// Fills the game's login box from login.dat (DPAPI) and sends it, once per game start.
// All within one step of the game and through its own functions, so no key, click or button can get in between.
void Arm();

} // namespace cg::login
