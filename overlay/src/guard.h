#pragma once

namespace cg {
using GuardFn = void (*)(void*);
// Runs fn under SEH. False with the exception code and address when this module's code faulted; faults in other
// modules are not caught. No destructors run on a fault, so locks taken inside fn stay taken: the caller must stop
// using them. onFault runs in the exception filter, before the stack unwinds, so other threads can stop waiting first.
bool RunGuarded(GuardFn fn, void* ctx, unsigned long* code, void** addr, void (*onFault)() = nullptr);
} // namespace cg
