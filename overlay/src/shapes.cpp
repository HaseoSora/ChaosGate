#include "shapes.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

namespace cg::shapes {
namespace {

constexpr int kRounds = 2;
constexpr float kNeighbour = 0.75f;
constexpr size_t kMost = 1024;

// Vertices in one place form a group. gain undoes what averaging takes off the length of a normal; it is measured in the
// pose the mesh is first seen in.
struct Net {
    std::vector<uint32_t> group, first, next;
    std::vector<float> start, gain[kRounds];
    std::vector<uint8_t> own;  // thin cloth: this side keeps its own angle
};

struct Mesh {
    const uint8_t *place, *skin, *triangle;
    size_t places, skins, triangles;
};

Mesh Read(const uint8_t* mesh)
{
    Mesh m{};
    const auto get = [&](size_t at, const uint8_t*& data, size_t& size) {
        std::memcpy(&data, mesh + at, 8);
        std::memcpy(&size, mesh + at + 8, 8);
        if (!data)
            size = 0;
    };
    get(0x08, m.place, m.places);
    get(0x80, m.skin, m.skins);
    get(0x98, m.triangle, m.triangles);
    return m;
}

uint64_t Mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * 0xFF51AFD7ED558CCD;
    return h ^ h >> 32;
}

uint64_t KeyOf(const uint8_t* mesh, const Mesh& m, size_t count)
{
    uint64_t h = 0x9E3779B97F4A7C15;
    for (uint64_t v : {uint64_t(mesh), uint64_t(m.place), uint64_t(m.skin), uint64_t(m.triangle), uint64_t(m.triangles), uint64_t(count)})
        h = Mix(h, v);
    // Memory is used again for other meshes.
    for (size_t i = 0; i < m.triangles; i += 1 + m.triangles / 8) {
        uint64_t v;
        std::memcpy(&v, m.triangle + i * 12, 8);
        h = Mix(h, v);
    }
    return h;
}

// A skin record is a list of 12-byte influences: weight u16, position s16 x 3, bone u8, normal s8 x 3.
uint64_t PlaceOf(const Mesh& m, bool skinned, size_t i)
{
    uint64_t h = 1, v = 0;
    if (!skinned) {
        std::memcpy(&v, m.place + i * 6, 6);
        return Mix(h, v);
    }
    const uint8_t* data;
    size_t size;
    std::memcpy(&data, m.skin + i * 24 + 8, 8);
    std::memcpy(&size, m.skin + i * 24 + 16, 8);
    for (size_t k = 0; k < size && k < 8; k++) {
        std::memcpy(&v, data + k * 12, 8);
        h = Mix(Mix(h, v), data[k * 12 + 8]);
    }
    return h;
}

float Length(const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }

std::shared_ptr<const Net> Build(const Mesh& m, const float* normal, size_t count)
{
    const bool skinned = m.skins == count;
    if (!skinned && m.places != count)
        return nullptr;
    auto net = std::make_shared<Net>();
    net->group.resize(count);
    std::unordered_map<uint64_t, uint32_t> known;
    known.reserve(count);
    for (size_t i = 0; i < count; i++)
        net->group[i] = known.emplace(PlaceOf(m, skinned, i), uint32_t(known.size())).first->second;
    const size_t groups = known.size();

    std::vector<float> now(groups * 3), then;
    for (size_t i = 0; i < count; i++)
        for (int c = 0; c < 3; c++)
            now[net->group[i] * 3 + c] += normal[i * 3 + c];
    const auto even = [&](std::vector<float>& v, std::vector<float>& gain) {
        gain.resize(groups);
        for (size_t g = 0; g < groups; g++) {
            const float length = Length(&v[g * 3]);
            gain[g] = length > 1e-3f ? 1.0f / length : 0.0f;
            for (int c = 0; c < 3; c++)
                v[g * 3 + c] *= gain[g];
        }
    };
    even(now, net->start);

    std::vector<uint64_t> edges;
    edges.reserve(m.triangles * 6);
    for (size_t t = 0; t < m.triangles; t++) {
        uint32_t v[3];
        std::memcpy(v, m.triangle + t * 12, 12);
        if (v[0] >= count || v[1] >= count || v[2] >= count)
            return nullptr;
        for (int j = 0; j < 3; j++) {
            const uint64_t a = net->group[v[j]], b = net->group[v[(j + 1) % 3]];
            // The other side of thin cloth takes no part.
            const float *x = &now[a * 3], *y = &now[b * 3];
            if (a == b || x[0] * y[0] + x[1] * y[1] + x[2] * y[2] < -0.2f)
                continue;
            edges.push_back(a << 32 | b);
            edges.push_back(b << 32 | a);
        }
    }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    net->first.assign(groups + 1, 0);
    for (uint64_t e : edges)
        net->first[(e >> 32) + 1]++;
    for (size_t g = 0; g < groups; g++)
        net->first[g + 1] += net->first[g];
    net->next.reserve(edges.size());
    for (uint64_t e : edges)
        net->next.push_back(uint32_t(e));

    for (auto& gain : net->gain) {
        then = now;
        for (size_t g = 0; g < groups; g++)
            for (uint32_t k = net->first[g]; k < net->first[g + 1]; k++)
                for (int c = 0; c < 3; c++)
                    then[g * 3 + c] += kNeighbour * now[net->next[k] * 3 + c];
        even(then, gain);
        now.swap(then);
    }
    net->own.resize(count);
    for (size_t i = 0; i < count; i++) {
        const float *a = &now[net->group[i] * 3], *b = normal + i * 3;
        net->own[i] = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] < 0.1f;
    }
    return net;
}

std::shared_mutex g_lock;
std::unordered_map<uint64_t, std::shared_ptr<const Net>> g_nets;

std::shared_ptr<const Net> Find(const uint8_t* mesh, const float* normal, size_t count)
{
    const Mesh m = Read(mesh);
    const uint64_t key = KeyOf(mesh, m, count);
    {
        std::shared_lock<std::shared_mutex> lk(g_lock);
        const auto at = g_nets.find(key);
        if (at != g_nets.end())
            return at->second;
    }
    auto net = Build(m, normal, count);
    std::unique_lock<std::shared_mutex> lk(g_lock);
    if (g_nets.size() >= kMost)
        g_nets.clear();
    g_nets[key] = net;
    return net;
}

} // namespace

void Smooth(const uint8_t* mesh, const float* normal, float* colour, size_t count)
{
    if (count < 8)
        return;
    const auto net = Find(mesh, normal, count);
    if (!net)
        return;
    const size_t groups = net->start.size();
    thread_local std::vector<float> now, then;
    now.assign(groups, 0.0f);
    then.resize(groups);
    for (size_t i = 0; i < count; i++)
        now[net->group[i]] += colour[i * 4];
    for (size_t g = 0; g < groups; g++)
        now[g] *= net->start[g];
    for (const auto& gain : net->gain) {
        for (size_t g = 0; g < groups; g++) {
            float sum = 0.0f;
            for (uint32_t k = net->first[g]; k < net->first[g + 1]; k++)
                sum += now[net->next[k]];
            then[g] = (now[g] + kNeighbour * sum) * gain[g];
        }
        now.swap(then);
    }
    for (size_t i = 0; i < count; i++)
        if (!net->own[i])
            colour[i * 4] = std::clamp(now[net->group[i]], -1.0f, 1.0f);
}

} // namespace cg::shapes
