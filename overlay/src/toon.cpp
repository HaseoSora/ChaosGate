#include "toon.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <string_view>

#include "ink.h"

#ifndef CG_INK_STANDALONE
#include <windows.h>

#include "codewrite.h"
#include "log.h"
#include "ultrawide.h"
#endif

namespace cg::toon {
namespace {

constexpr std::string_view kBegin = "@group(0) @binding(0) var tex: texture_2d<f32>;";
constexpr std::string_view kLast = "o.depth = floor(i.pos.z * 4294967296.0) / 4294967296.0;";
constexpr std::string_view kFragment = "@fragment\nfn fs(i: VOut) -> FOut {";
constexpr std::string_view kColour = "let vc = i.colour;";
constexpr std::string_view kColourToon = "let vc = toon(i);";
constexpr size_t kMaxText = 0x4000;

// Params bit 29 is free in the client. Marked vertices carry the light angle in colour.r, the view angle in colour.g, the
// lit colour in region, and the shadow and rim strength in pattern_blend.xy (read by the client only when z > 0).
constexpr uint32_t kMarked = 1u << 29;
constexpr std::string_view kToon = R"(fn toon(i: VOut) -> vec4<f32> {
let k = i.colour.r;
let e = abs(i.colour.g);
let w = fwidth(k) + 0.01;
let v = fwidth(e) + 0.01;
if ((i.params & (1u << 29u)) == 0u) { return i.colour; }
let lit = smoothstep(-w, w, k - 0.08);
let rim = lit * (1.0 - smoothstep(0.3 - v, 0.3 + v, e)) * i.pattern_blend.y;
let shade = vec3<f32>(1.0) - (1.0 - lit) * i.pattern_blend.x * vec3<f32>(1.0, 1.0, 0.9);
return vec4<f32>(unpack4x8unorm(i.region).rgb * 128.0 * (shade + rim), i.colour.a);
}
)";

size_t Count(std::string_view text, std::string_view part)
{
    size_t n = 0;
    for (size_t at = text.find(part); at != std::string_view::npos; at = text.find(part, at + part.size()))
        n++;
    return n;
}

float Bright(const float* c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }

int KeyLight(const Lights& l)
{
    int key = 0;
    for (int i = 1; i < 3; i++)
        if (Bright(l.colour[i]) > Bright(l.colour[key]))
            key = i;
    return key;
}

} // namespace

bool Rewrite(char* text, size_t size, std::string& why)
{
    const std::string_view source(text, size);
    if (source.find("/*") != std::string_view::npos) {
        why = "block comments";
        return false;
    }
    std::string out = ink::Compact(source);
    if (Count(out, kFragment) != 1 || Count(out, kColour) != 1 || Count(out, "toon") != 0 || Count(out, "i.colour") != 1 ||
        Count(out, "29u") != 0 || Count(out, "if (i.pattern_blend.z > 0.0) {") != 1) {
        why = "the shader changed";
        return false;
    }
    out.replace(out.find(kColour), kColour.size(), kColourToon);
    out.insert(out.find(kFragment), kToon);
    if (out.size() > size) {
        why = "no room (" + std::to_string(out.size()) + " of " + std::to_string(size) + " bytes)";
        return false;
    }
    out.resize(size, ' ');
    std::memcpy(text, out.data(), size);
    return true;
}

char* Find(char* data, size_t size, size_t& length)
{
    const std::string_view all(data, size);
    for (size_t at = all.find(kBegin); at != std::string_view::npos; at = all.find(kBegin, at + 1)) {
        const std::string_view text = all.substr(at, kMaxText);
        const size_t last = text.find(kLast);
        const size_t end = last == std::string_view::npos ? last : text.find("\n}", last);
        if (end == std::string_view::npos || text.find('\0') < end)
            continue;
        length = end + 2;
        return data + at;
    }
    return nullptr;
}

Draw Describe(const Lights& l, float shadow, float rim)
{
    const int key = KeyLight(l);
    Draw d{};
    uint32_t packed = 0xFF000000u;
    for (int c = 0; c < 3; c++) {
        float v = l.ambient[c];
        for (int i = 0; i < 3; i++)
            v += (i == key ? 0.5f : 0.15f) * l.colour[i][c];
        packed |= uint32_t(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f) << (8 * c);
        d.key[c] = l.dir[key][c];
    }
    // A weak key light casts a weak shadow.
    const float cast = std::clamp(0.5f * Bright(l.colour[key]) / 0.12f, 0.0f, 1.0f);
    d.shadow = shadow * cast;
    d.rim = rim * cast;
    d.lit = packed;
    return d;
}

void Angles(const Lights& l, const float* m, const float* n, float* colour, size_t count)
{
    const float* key = l.dir[KeyLight(l)];
    // The matrix is column major, so w, the distance into the screen, grows along (m3, m7, m11).
    float view[3] = {-m[3], -m[7], -m[11]};
    const float length = std::sqrt(view[0] * view[0] + view[1] * view[1] + view[2] * view[2]);
    for (float& v : view)
        v = length > 1e-6f ? v / length : 0.0f;
    for (size_t i = 0; i < count; i++, n += 3, colour += 4) {
        colour[0] = n[0] * key[0] + n[1] * key[1] + n[2] * key[2];
        colour[1] = n[0] * view[0] + n[1] * view[1] + n[2] * view[2];
        colour[2] = 0.0f;
    }
}

void Mark(const Draw& d, uint8_t* vertex, size_t count)
{
    for (size_t i = 0; i < count; i++, vertex += 0x44) {
        uint32_t params;
        std::memcpy(&params, vertex + 0x28, 4);
        params |= kMarked;
        std::memcpy(vertex + 0x28, &params, 4);
        std::memcpy(vertex + 0x34, &d.lit, 4);
        std::memcpy(vertex + 0x38, &d.shadow, 4);
        std::memcpy(vertex + 0x3C, &d.rim, 4);
    }
}

#ifndef CG_INK_STANDALONE

namespace {

// Client 0.1.825a.
constexpr uint32_t kTextRva = 0x376A00B;
constexpr uint32_t kLight = 0xB57BD0, kLightCall = 0xB2FB48;
constexpr uint32_t kLightMany = 0xB1B480, kLightManyCall = 0xB2FA61;
constexpr uint32_t kConverted = 0xB577E8;
// cmp rdi,-3; mov rbx,[rbp+0F0h]
constexpr uint8_t kConvertedCode[] = {0x48, 0x83, 0xFF, 0xFD, 0x48, 0x8B, 0x9D, 0xF0, 0x00, 0x00, 0x00};
// The region repeat, frame copy and water draws read region or the vertex uv themselves.
constexpr uint32_t kSkip = 1u << 21 | 1u << 22 | 1u << 23;

struct Vec {
    size_t capacity;
    uint8_t* data;
    size_t size;
};
// The lighting stage's context. lights points into the converter's argument slots: matrix at -3, params at +4.
struct Context {
    const Lights** lights;
    const Vec* normals;
    const void* rest[3];
    size_t begin, end;
};
struct Output {
    size_t* size;
    size_t start;
    float* data;
};

std::atomic<bool> g_ready{false}, g_on{false};
std::atomic<float> g_shadow{0.38f}, g_rim{0.3f};
void (*g_light)(const Context*, Output*);
void* (*g_lightMany)(Vec*, const Context*);

bool Wanted(const Lights* lights, uint32_t params)
{
    return lights && !(params & kSkip) && g_on.load(std::memory_order_relaxed);
}

void Shade(const Context& c, float* colour, size_t count)
{
    const auto* slot = reinterpret_cast<const uint64_t*>(c.lights);
    if (!Wanted(*c.lights, uint32_t(slot[4])) || c.begin + count > c.normals->size)
        return;
    Angles(**c.lights, reinterpret_cast<const float*>(slot[-3]), reinterpret_cast<const float*>(c.normals->data) + c.begin * 3,
           colour, count);
}

void Light(const Context* c, Output* out)
{
    const Context context = *c;
    const Output o = *out;
    g_light(c, out);
    if (*context.lights)
        Shade(context, o.data + o.start * 4, *o.size - o.start);
}

void* LightMany(Vec* out, const Context* c)
{
    const Context context = *c;
    void* r = g_lightMany(out, c);
    if (*context.lights)
        Shade(context, reinterpret_cast<float*>(out->data), out->size);
    return r;
}

void Report(const Lights& l, size_t count)
{
    static std::atomic<int> left{12};
    static std::atomic<uint32_t> last{0};
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < sizeof l / 4; i++) {
        uint32_t v;
        std::memcpy(&v, reinterpret_cast<const char*>(&l) + i * 4, 4);
        hash = (hash ^ v) * 16777619u;
    }
    if (left.load(std::memory_order_relaxed) <= 0 || last.exchange(hash) == hash || left.fetch_sub(1) <= 0)
        return;
    const int k = KeyLight(l);
    Log("toon: %zu vertices, key %d dir %.2f %.2f %.2f colour %.2f %.2f %.2f ambient %.2f %.2f %.2f", count, k, l.dir[k][0],
        l.dir[k][1], l.dir[k][2], l.colour[k][0], l.colour[k][1], l.colour[k][2], l.ambient[0], l.ambient[1], l.ambient[2]);
}

void Converted(const Vec* vertices, const Lights* lights, uint32_t params)
{
    if (!vertices->size || !Wanted(lights, params))
        return;
    Mark(Describe(*lights, g_shadow.load(std::memory_order_relaxed), g_rim.load(std::memory_order_relaxed)), vertices->data,
         vertices->size);
    Report(*lights, vertices->size);
}

bool Jump(const char* key, uint64_t target, uint64_t& at)
{
    uint8_t code[14] = {0xFF, 0x25, 0, 0, 0, 0};
    std::memcpy(code + 6, &target, 8);
    at = codewrite::CaveAt(key, sizeof code, 0);
    return at && codewrite::CaveWrite(key, at, sizeof code, code, sizeof code) == codewrite::kDone;
}

int32_t Rel(uint64_t to, uint64_t next) { return int32_t(int64_t(to - next)); }

bool Hook(uint64_t image, std::string& why)
{
    const auto calls = [&](uint32_t site, uint32_t target) {
        int32_t rel;
        std::memcpy(&rel, reinterpret_cast<const void*>(image + site + 1), 4);
        return *reinterpret_cast<const uint8_t*>(image + site) == 0xE8 && rel == int32_t(target) - int32_t(site + 5);
    };
    if (!calls(kLightCall, kLight) || !calls(kLightManyCall, kLightMany) ||
        std::memcmp(reinterpret_cast<const void*>(image + kConverted), kConvertedCode, sizeof kConvertedCode) != 0) {
        why = "the model code is not the one of 0.1.825a";
        return false;
    }
    uint64_t one = 0, many = 0;
    if (!Jump("toon.light", uint64_t(&Light), one) || !Jump("toon.lightmany", uint64_t(&LightMany), many)) {
        why = "no code cave";
        return false;
    }
    // rax holds the converter's result, rsi the lights, [rsp+80h] the params; the call area below rsp+20h is free here.
    uint8_t cave[64] = {0x48, 0x89, 0xC1, 0x48, 0x89, 0xF2, 0x44, 0x8B, 0x84, 0x24, 0x80, 0, 0, 0, 0x48, 0xB8};
    size_t n = 16;
    const uint64_t target = uint64_t(&Converted);
    std::memcpy(cave + n, &target, 8);
    n += 8;
    cave[n++] = 0xFF;
    cave[n++] = 0xD0;
    std::memcpy(cave + n, kConvertedCode, sizeof kConvertedCode);
    n += sizeof kConvertedCode;
    const uint64_t at = codewrite::CaveAt("toon.converted", sizeof cave, 0);
    if (!at) {
        why = "no code cave";
        return false;
    }
    cave[n++] = 0xE9;
    const int32_t back = Rel(image + kConverted + sizeof kConvertedCode, at + n + 4);
    std::memcpy(cave + n, &back, 4);
    n += 4;
    if (codewrite::CaveWrite("toon.converted", at, sizeof cave, cave, uint32_t(n)) != codewrite::kDone) {
        why = "the code cave could not be written";
        return false;
    }
    g_light = reinterpret_cast<decltype(g_light)>(image + kLight);
    g_lightMany = reinterpret_cast<decltype(g_lightMany)>(image + kLightMany);
    struct Edit {
        uint64_t at;
        uint32_t size;
        uint8_t from[8], to[8];
    } edits[3] = {{image + kLightCall + 1, 4}, {image + kLightManyCall + 1, 4}, {image + kConverted, 5}};
    const int32_t rel[2] = {Rel(one, image + kLightCall + 5), Rel(many, image + kLightManyCall + 5)};
    const int32_t jump = Rel(at, image + kConverted + 5);
    for (Edit& e : edits)
        std::memcpy(e.from, reinterpret_cast<const void*>(e.at), e.size);
    std::memcpy(edits[0].to, &rel[0], 4);
    std::memcpy(edits[1].to, &rel[1], 4);
    edits[2].to[0] = 0xE9;
    std::memcpy(edits[2].to + 1, &jump, 4);
    for (int i = 0; i < 3; i++) {
        if (codewrite::Swap(edits[i].at, edits[i].size, edits[i].from, edits[i].to, 0) == codewrite::kDone)
            continue;
        while (i-- > 0)
            codewrite::Swap(edits[i].at, edits[i].size, edits[i].to, edits[i].from, 1);
        why = "the model code could not be written";
        return false;
    }
    return true;
}

} // namespace

void Install()
{
    static std::atomic<bool> done{false};
    if (done.exchange(true))
        return;
    const std::wstring ini = HomeDir() + L"\\overlay.ini";
    if (GetPrivateProfileIntW(L"toon", L"enabled", 0, ini.c_str()) != 1)
        return;
    // Ultrawide's world patch matches the hash of the untouched shader.
    if (ultrawide::Enabled()) {
        Log("toon: off, Fragment Ultrawide is on");
        return;
    }
    char *data = nullptr, *image = nullptr, *text = nullptr;
    size_t size = 0, length = 0;
    if (!ink::ReadOnlyData(data, size, image)) {
        Log("toon: off, the client has no .rdata");
        return;
    }
    const size_t hint = size_t(image + kTextRva - data);
    if (image + kTextRva >= data && hint < size && size - hint > kMaxText)
        text = Find(data + hint, kMaxText, length);
    if (!text)
        text = Find(data, size, length);
    if (!text) {
        Log("toon: off, the scene shader was not found");
        return;
    }
    std::string copy(text, length), why;
    if (!Rewrite(copy.data(), length, why) || !Hook(uint64_t(image), why)) {
        Log("toon: off, %s", why.c_str());
        return;
    }
    DWORD old = 0;
    if (!VirtualProtect(text, length, PAGE_READWRITE, &old)) {
        // The hooks stay idle: g_on is never set without the shader.
        Log("toon: off, the shader text could not be written (%lu)", GetLastError());
        return;
    }
    std::memcpy(text, copy.data(), length);
    VirtualProtect(text, length, old, &old);
    Log("toon: cel shading added to the scene shader at +0x%llX", (unsigned long long)(text - image));
    g_ready = true;
}

#endif

} // namespace cg::toon

#ifndef CG_INK_STANDALONE
// Returns 0 when cel shading is not in this session.
extern "C" int CgToonSet(int on, float shadow, float rim)
{
    using namespace cg::toon;
    if (!g_ready)
        return 0;
    g_shadow = std::clamp(shadow, 0.0f, 1.0f);
    g_rim = std::clamp(rim, 0.0f, 1.0f);
    g_on = on != 0;
    return 1;
}
#endif
