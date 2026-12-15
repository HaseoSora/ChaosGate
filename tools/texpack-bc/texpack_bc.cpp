// Converts a texture pack (FGATLAS1 stream-atlases.bin + stream-pixels.bin, RGBA8 art) to FGATLAS2: opaque art becomes
// BC1, art with alpha BC3, and art whose sides are not multiples of 4 stays RGBA8. Art identical to the game's texture
// stays RGBA8 unless --bc-identical or --drop-identical. Prints sizes and the decode error.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../../third_party/rgbcx/rgbcx.h"
#include "../../overlay/src/texswap_bc.h"

namespace bc = cg::texswap::bc;

namespace {

constexpr uint32_t kMaxRows = 20000, kMaxSide = 2048, kWindow = 48;

struct InRow {
    uint64_t hash;
    int32_t width, height;
    uint32_t artWidth, artHeight;
    uint64_t offset;
};
static_assert(sizeof(InRow) == 32);

struct OutRow {
    uint64_t hash;
    int32_t width, height;
    uint32_t artWidth, artHeight;
    uint64_t offset;
    uint32_t format, reserved;
};
static_assert(sizeof(OutRow) == 40);

struct Error {
    uint64_t rgbSum = 0, rgbCount = 0, alphaSum = 0, alphaCount = 0, sq = 0, over16 = 0, over48 = 0;
    uint32_t rgbMax = 0, alphaMax = 0;
    void Add(const Error& o)
    {
        rgbSum += o.rgbSum;
        rgbCount += o.rgbCount;
        alphaSum += o.alphaSum;
        alphaCount += o.alphaCount;
        sq += o.sq;
        over16 += o.over16;
        over48 += o.over48;
        rgbMax = std::max(rgbMax, o.rgbMax);
        alphaMax = std::max(alphaMax, o.alphaMax);
    }
};

struct Result {
    bool ready = false, dropped = false, identical = false;
    uint32_t format = bc::kRgba8;
    std::vector<uint8_t> bytes;
    Error err;
};

uint64_t Fnv(const uint8_t* p, size_t n)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

bool ReadAt(HANDLE f, uint64_t offset, void* dst, size_t n)
{
    auto* p = static_cast<uint8_t*>(dst);
    while (n) {
        OVERLAPPED o{};
        o.Offset = DWORD(offset);
        o.OffsetHigh = DWORD(offset >> 32);
        DWORD got = 0;
        const DWORD want = DWORD(std::min<size_t>(n, 1u << 30));
        if (!ReadFile(f, p, want, &got, &o) || !got)
            return false;
        p += got;
        offset += got;
        n -= got;
    }
    return true;
}

bool WriteAll(HANDLE f, const void* src, size_t n)
{
    auto* p = static_cast<const uint8_t*>(src);
    while (n) {
        DWORD put = 0;
        if (!WriteFile(f, p, DWORD(std::min<size_t>(n, 1u << 30)), &put, nullptr) || !put)
            return false;
        p += put;
        n -= put;
    }
    return true;
}

std::wstring Wide(const char* s)
{
    const int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
    std::wstring w(size_t(n > 0 ? n : 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w.data(), n);
    w.resize(wcslen(w.c_str()));
    return w;
}

// Encodes w x h RGBA8 art into blocks; edge blocks are whole since w and h are multiples of 4.
void Encode(uint32_t format, uint32_t level, const uint8_t* rgba, uint32_t w, uint32_t h, uint8_t* out)
{
    const uint32_t blockBytes = bc::BlockBytes(format);
    uint8_t block[64];
    for (uint32_t by = 0; by < h / 4; ++by)
        for (uint32_t bx = 0; bx < w / 4; ++bx) {
            for (uint32_t y = 0; y < 4; ++y)
                memcpy(block + y * 16, rgba + (size_t(by * 4 + y) * w + bx * 4) * 4, 16);
            if (format == bc::kBc1)
                rgbcx::encode_bc1(level, out, block, true, false);
            else
                rgbcx::encode_bc3(level, out, block);
            out += blockBytes;
        }
}

Error Measure(const uint8_t* src, const uint8_t* got, size_t texels)
{
    Error e;
    for (size_t i = 0; i < texels; ++i) {
        const uint8_t* a = src + i * 4;
        const uint8_t* b = got + i * 4;
        if (a[3]) {
            for (int c = 0; c < 3; ++c) {
                const uint32_t d = uint32_t(std::abs(int(a[c]) - int(b[c])));
                e.rgbSum += d;
                e.sq += uint64_t(d) * d;
                e.rgbMax = std::max(e.rgbMax, d);
                e.over16 += d > 16;
                e.over48 += d > 48;
            }
            e.rgbCount += 3;
        }
        const uint32_t d = uint32_t(std::abs(int(a[3]) - int(b[3])));
        e.alphaSum += d;
        e.alphaMax = std::max(e.alphaMax, d);
        e.alphaCount++;
    }
    return e;
}

const char* Mb(uint64_t bytes, char* buf, size_t n)
{
    snprintf(buf, n, "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    return buf;
}

} // namespace

int main(int argc, char** argv)
{
    uint32_t level = 18, threads = std::max(1u, std::thread::hardware_concurrency());
    bool dropIdentical = false, bcIdentical = false;
    std::vector<const char*> paths;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--level") && i + 1 < argc)
            level = uint32_t(atoi(argv[++i]));
        else if (!strcmp(argv[i], "--threads") && i + 1 < argc)
            threads = uint32_t(std::max(1, atoi(argv[++i])));
        else if (!strcmp(argv[i], "--drop-identical"))
            dropIdentical = true;
        else if (!strcmp(argv[i], "--bc-identical"))
            bcIdentical = true;
        else
            paths.push_back(argv[i]);
    }
    if (paths.size() != 2 || level > rgbcx::MAX_LEVEL) {
        fprintf(stderr, "usage: texpack-bc <pack folder> <new folder> [--level 0..18] [--threads N] [--bc-identical | --drop-identical]\n");
        return 2;
    }
    const std::wstring inDir = Wide(paths[0]), outDir = Wide(paths[1]);
    if (!CreateDirectoryW(outDir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        fprintf(stderr, "cannot create %s\n", paths[1]);
        return 1;
    }

    HANDLE idx = CreateFileW((inDir + L"\\stream-atlases.bin").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    HANDLE pix = CreateFileW((inDir + L"\\stream-pixels.bin").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (idx == INVALID_HANDLE_VALUE || pix == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "cannot open stream-atlases.bin and stream-pixels.bin in %s\n", paths[0]);
        return 1;
    }
    LARGE_INTEGER idxLen{}, pixLen{};
    GetFileSizeEx(idx, &idxLen);
    GetFileSizeEx(pix, &pixLen);
    char head[12];
    if (idxLen.QuadPart < 12 || !ReadAt(idx, 0, head, 12) || memcmp(head, "FGATLAS1", 8)) {
        fprintf(stderr, "not an FGATLAS1 index\n");
        return 1;
    }
    uint32_t count;
    memcpy(&count, head + 8, 4);
    if (!count || count > kMaxRows || uint64_t(idxLen.QuadPart) != 12 + uint64_t(count) * sizeof(InRow)) {
        fprintf(stderr, "index size does not match its count\n");
        return 1;
    }
    std::vector<InRow> rows(count);
    if (!ReadAt(idx, 12, rows.data(), count * sizeof(InRow))) {
        fprintf(stderr, "index cannot be read\n");
        return 1;
    }
    CloseHandle(idx);
    for (uint32_t i = 0; i < count; ++i) {
        const InRow& r = rows[i];
        if (r.width <= 0 || r.height <= 0 || r.width > int32_t(kMaxSide) || r.height > int32_t(kMaxSide) || !r.artWidth || !r.artHeight ||
            r.artWidth > kMaxSide || r.artHeight > kMaxSide ||
            uint64_t(r.artWidth) * r.artHeight * 4 > uint64_t(pixLen.QuadPart) ||
            r.offset > uint64_t(pixLen.QuadPart) - uint64_t(r.artWidth) * r.artHeight * 4) {
            fprintf(stderr, "texture %u does not fit the pixel file\n", i);
            return 1;
        }
    }

    rgbcx::init(rgbcx::bc1_approx_mode::cBC1Ideal);
    std::vector<Result> results(count);
    std::mutex lock;
    std::condition_variable cv;
    std::atomic<uint32_t> next{0};
    uint32_t written = 0;
    bool failed = false;
    const auto t0 = std::chrono::steady_clock::now();

    auto work = [&] {
        HANDLE f = CreateFileW((inDir + L"\\stream-pixels.bin").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        std::vector<uint8_t> src, dec;
        for (;;) {
            const uint32_t i = next.fetch_add(1);
            if (i >= count)
                break;
            {
                std::unique_lock<std::mutex> lk(lock);
                cv.wait(lk, [&] { return failed || i < written + kWindow; });
                if (failed)
                    break;
            }
            const InRow& r = rows[i];
            const size_t texels = size_t(r.artWidth) * r.artHeight;
            Result res;
            src.resize(texels * 4);
            if (f == INVALID_HANDLE_VALUE || !ReadAt(f, r.offset, src.data(), src.size())) {
                std::lock_guard<std::mutex> lk(lock);
                fprintf(stderr, "texture %u cannot be read\n", i);
                failed = true;
                cv.notify_all();
                break;
            }
            const bool sameSize = r.artWidth == uint32_t(r.width) && r.artHeight == uint32_t(r.height);
            res.identical = sameSize && Fnv(src.data(), src.size()) == r.hash;
            res.dropped = res.identical && dropIdentical;
            if (!res.dropped) {
                bool alpha = false;
                for (size_t t = 0; t < texels && !alpha; ++t)
                    alpha = src[t * 4 + 3] != 255;
                const bool raw = (r.artWidth % 4 || r.artHeight % 4) || (res.identical && !bcIdentical);
                res.format = raw ? bc::kRgba8 : alpha ? bc::kBc3 : bc::kBc1;
                if (res.format == bc::kRgba8) {
                    res.bytes = src;
                } else {
                    res.bytes.resize(bc::ArtBytes(res.format, r.artWidth, r.artHeight));
                    Encode(res.format, level, src.data(), r.artWidth, r.artHeight, res.bytes.data());
                    dec.resize(texels * 4);
                    bc::Decode(res.format, res.bytes.data(), r.artWidth, r.artHeight, dec.data());
                    res.err = Measure(src.data(), dec.data(), texels);
                }
            }
            res.ready = true;
            std::lock_guard<std::mutex> lk(lock);
            results[i] = std::move(res);
            cv.notify_all();
        }
        if (f != INVALID_HANDLE_VALUE)
            CloseHandle(f);
    };
    std::vector<std::thread> pool;
    for (uint32_t t = 0; t < threads; ++t)
        pool.emplace_back(work);

    HANDLE out = CreateFileW((outDir + L"\\stream-pixels.bin").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (out == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "cannot create stream-pixels.bin in %s (it must not exist yet)\n", paths[1]);
        std::lock_guard<std::mutex> lk(lock);
        failed = true;
        cv.notify_all();
    }
    std::vector<OutRow> outRows;
    outRows.reserve(count);
    uint64_t at = 0;
    uint32_t perFormat[3] = {}, identical = 0, sameSize = 0, scaled4 = 0, otherScale = 0;
    uint64_t bytesPerFormat[3] = {}, srcPerFormat[3] = {};
    Error errBc1, errBc3;
    static const uint8_t kZero[16] = {};
    for (uint32_t i = 0; i < count && out != INVALID_HANDLE_VALUE; ++i) {
        Result res;
        {
            std::unique_lock<std::mutex> lk(lock);
            cv.wait(lk, [&] { return failed || results[i].ready; });
            if (failed)
                break;
            res = std::move(results[i]);
            results[i] = Result{};
        }
        const InRow& r = rows[i];
        const bool same = r.artWidth == uint32_t(r.width) && r.artHeight == uint32_t(r.height);
        sameSize += same;
        scaled4 += r.artWidth == uint32_t(r.width) * 4 && r.artHeight == uint32_t(r.height) * 4;
        otherScale += !same && !(r.artWidth == uint32_t(r.width) * 4 && r.artHeight == uint32_t(r.height) * 4);
        identical += res.identical;
        if (!res.dropped) {
            if (const uint64_t pad = (16 - at % 16) % 16) {
                if (!WriteAll(out, kZero, size_t(pad))) {
                    failed = true;
                    break;
                }
                at += pad;
            }
            outRows.push_back({r.hash, r.width, r.height, r.artWidth, r.artHeight, at, res.format, 0});
            if (!WriteAll(out, res.bytes.data(), res.bytes.size())) {
                failed = true;
                break;
            }
            at += res.bytes.size();
            perFormat[res.format]++;
            bytesPerFormat[res.format] += res.bytes.size();
            srcPerFormat[res.format] += uint64_t(r.artWidth) * r.artHeight * 4;
            (res.format == bc::kBc1 ? errBc1 : errBc3).Add(res.err);
        }
        {
            std::lock_guard<std::mutex> lk(lock);
            written = i + 1;
            cv.notify_all();
        }
        if ((i + 1) % 500 == 0)
            fprintf(stderr, "%u of %u\n", i + 1, count);
    }
    {
        std::lock_guard<std::mutex> lk(lock);
        if (failed)
            cv.notify_all();
    }
    for (auto& t : pool)
        t.join();
    if (out != INVALID_HANDLE_VALUE)
        CloseHandle(out);
    if (failed || out == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "conversion failed; stream-atlases.bin was not written\n");
        return 1;
    }

    HANDLE oi = CreateFileW((outDir + L"\\stream-atlases.bin").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
    const uint32_t outCount = uint32_t(outRows.size());
    if (oi == INVALID_HANDLE_VALUE || !WriteAll(oi, "FGATLAS2", 8) || !WriteAll(oi, &outCount, 4) ||
        !WriteAll(oi, outRows.data(), outRows.size() * sizeof(OutRow))) {
        fprintf(stderr, "cannot write stream-atlases.bin\n");
        return 1;
    }
    CloseHandle(oi);
    CloseHandle(pix);

    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    char a[32], b[32];
    printf("textures: %u in, %u out; %u at the game's size (%u identical to the game's%s), %u at 4x, %u at other scales\n", count,
           outCount, sameSize, identical, dropIdentical ? ", dropped" : bcIdentical ? ", as BC" : ", kept as RGBA8", scaled4, otherScale);
    printf("pixels: %s in, %s out (%.1f%%)\n", Mb(uint64_t(pixLen.QuadPart), a, sizeof a), Mb(at, b, sizeof b),
           100.0 * double(at) / double(pixLen.QuadPart));
    static const char* names[3] = {"RGBA8", "BC1", "BC3"};
    for (int f = 0; f < 3; ++f)
        printf("  %s: %u textures, %s from %s\n", names[f], perFormat[f], Mb(bytesPerFormat[f], a, sizeof a), Mb(srcPerFormat[f], b, sizeof b));
    auto report = [](const char* name, const Error& e) {
        if (!e.alphaCount)
            return;
        const double mse = e.rgbCount ? double(e.sq) / double(e.rgbCount) : 0.0;
        const double n = e.rgbCount ? double(e.rgbCount) : 1.0;
        printf("  %s error on visible texels: RGB mean %.3f, max %u, PSNR %.2f dB, %.3f%% over 16, %.4f%% over 48; alpha mean %.3f, max %u\n",
               name, double(e.rgbSum) / n, e.rgbMax, mse > 0 ? 10.0 * log10(255.0 * 255.0 / mse) : 99.0, 100.0 * double(e.over16) / n,
               100.0 * double(e.over48) / n, double(e.alphaSum) / double(e.alphaCount), e.alphaMax);
    };
    report("BC1", errBc1);
    report("BC3", errBc3);
    Error all = errBc1;
    all.Add(errBc3);
    report("all BC", all);
    printf("level %u, %u threads, %.1f s\n", level, threads, secs);
    return 0;
}
