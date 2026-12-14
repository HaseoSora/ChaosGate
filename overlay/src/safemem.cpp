#include "safemem.h"

#include <windows.h>

namespace cg::raw {
void Copy(void* dst, const void* src, size_t n);
void CopyRows(uint8_t* dst, const uint8_t* src, uint32_t rows, size_t rowBytes, size_t dstPitch, size_t srcPitch);
void WriteRows(uint8_t* dst, const uint8_t* rgba, uint32_t w, uint32_t h, size_t pitch, bool bgra);
uint32_t CompareExchange32(uint32_t* p, uint32_t value, uint32_t expected);
uint8_t CompareExchange8(uint8_t* p, uint8_t value, uint8_t expected);
uint64_t CompareExchange64(uint64_t* p, uint64_t value, uint64_t expected);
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

bool CompareExchange32(uint32_t* p, uint32_t value, uint32_t expected, uint32_t* observed)
{
    __try
    {
        *observed = raw::CompareExchange32(p, value, expected);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CompareExchange8(uint8_t* p, uint8_t value, uint8_t expected, uint8_t* observed)
{
    __try
    {
        *observed = raw::CompareExchange8(p, value, expected);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

bool CompareExchange64(uint64_t* p, uint64_t value, uint64_t expected, uint64_t* observed)
{
    __try
    {
        *observed = raw::CompareExchange64(p, value, expected);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

} // namespace cg::safemem
