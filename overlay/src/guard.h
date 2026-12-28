#pragma once

namespace cg {
using GuardFn = void (*)(void*);
// Runs fn under SEH; false when this module's code faulted. No destructors run then, so locks taken inside fn stay taken.
// onFault runs before the stack unwinds, so other threads can stop waiting first.
bool RunGuarded(GuardFn fn, void* ctx, unsigned long* code, void** addr, void (*onFault)() = nullptr);
} // namespace cg
