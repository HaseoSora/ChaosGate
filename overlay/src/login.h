#pragma once

namespace cg::login {

// The launcher stores the login in %CHAOSGATE_HOME%\login.dat, DPAPI-protected for the current Windows user.
// Fills the game's login box and sends it as soon as the box takes text, once per game start. All of it happens within one
// step of the game and through the game's own functions, so no key, click or controller button can get in between.
void Arm();

} // namespace cg::login
