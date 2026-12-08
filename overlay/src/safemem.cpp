#include "safemem.h"

#include <windows.h>

namespace cg::raw {
void Copy(void* dst, const void* src, size_t n);
void CopyRows(uint8_t* dst, const uint8_t* src, uint32_t rows, size_t rowBytes, size_t dstPitch, size_t srcPitch);
void WriteRows(uint8_t* dst, const uint8_t* rgba, uint32_t w, uint32_t h, size_t pitch, bool bgra);
} // namespace cg::raw

namespace cg::safemem {

bool Copy(void* dst, const void* src, size_t n)
{
    __try
    {
        raw::Copy(dst, src, n);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CopyRows(uint8_t* dst, const uint8_t* src, uint32_t rows, size_t rowBytes, size_t dstPitch, size_t srcPitch)
{
    __try
    {
        raw::CopyRows(dst, src, rows, rowBytes, dstPitch, srcPitch);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool WriteRows(uint8_t* dst, const uint8_t* rgba, uint32_t w, uint32_t h, size_t pitch, bool bgra)
{
    __try
    {
        raw::WriteRows(dst, rgba, w, h, pitch, bgra);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

} // namespace cg::safemem
