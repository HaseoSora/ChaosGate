// Loaded in place of the DirectX 9 runtime's D3DX9_43.dll only when it is missing: librashader.dll imports this one
// function for its D3D9 runtime, which the overlay never uses.
#include <windows.h>

__declspec(dllexport) HRESULT WINAPI D3DXGetShaderConstantTable(const DWORD* function, void** table)
{
    (void)function;
    if (table)
        *table = NULL;
    return E_NOTIMPL;
}
