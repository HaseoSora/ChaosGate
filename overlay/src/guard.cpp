#include "guard.h"

#include <windows.h>

namespace cg {
namespace {
// C++ exceptions raised by this module's code (llvm-mingw's SEH-based unwinder).
constexpr DWORD kCxxException = 0x20474343;

HMODULE ModuleAt(const void* addr)
{
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)addr, &m);
    return m;
}

// Only faults in this module are handled. One inside D3D12Core or the driver may hold their internal locks, so the
// process keeps its normal crash handling for those.
int Filter(EXCEPTION_POINTERS* ep, unsigned long* code, void** addr, void (*onFault)())
{
    const EXCEPTION_RECORD* r = ep->ExceptionRecord;
    if (r->ExceptionCode != kCxxException && ModuleAt(r->ExceptionAddress) != ModuleAt((const void*)&Filter))
        return EXCEPTION_CONTINUE_SEARCH;
    if (code)
        *code = r->ExceptionCode;
    if (addr)
        *addr = r->ExceptionAddress;
    if (onFault)
        onFault();
    return EXCEPTION_EXECUTE_HANDLER;
}
} // namespace

// No C++ objects in this frame: __try needs a frame without unwinding.
bool RunGuarded(GuardFn fn, void* ctx, unsigned long* code, void** addr, void (*onFault)())
{
    __try
    {
        fn(ctx);
        return true;
    }
    __except (Filter(GetExceptionInformation(), code, addr, onFault))
    {
        return false;
    }
}

} // namespace cg
