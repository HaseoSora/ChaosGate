#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace cg {

struct Stats {
    std::atomic<uint64_t> presents{0};
    std::atomic<uint64_t> overlayFrames{0};
    std::atomic<uint32_t> swapchainsCreated{0};
    char gpuName[256] = "?";
    uint32_t driverVersion = 0;
    uint32_t deviceApi = 0;
    std::atomic<uint32_t> swapWidth{0};
    std::atomic<uint32_t> swapHeight{0};
    std::atomic<int> swapFormat{0};
    std::atomic<uint32_t> swapImages{0};
    std::atomic<const char*> presentMode{"?"};
};

extern Stats stats;

void Log(const char* fmt, ...);
// True on a thread that is inside Log, or faulted there.
bool InLog();
std::wstring HomeDir();
std::string ToUtf8(const std::wstring& w);
bool RunningUnderWine();
// "Linux" or "Darwin" under Wine, empty on Windows.
std::string HostSysname();

} // namespace cg
