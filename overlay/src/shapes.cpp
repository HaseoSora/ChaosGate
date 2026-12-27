#include "shapes.h"

#include <xmmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>
#include <vector>

namespace cg::shapes {
namespace {

constexpr int kRounds = 2;
constexpr float kNeighbour = 0.75f;
constexpr size_t kMost = 1024;

// gain undoes what averaging takes off the length of a normal; it is measured in the pose the mesh is first seen in.
struct Net {
    // On one bone a pose only turns the normals. The evened ones are kept, and a few corners tell where the light went.
    bool rigid = false;
    std::vector<float> even;  // x, y, z of four vertices at a time
    int corners = 0;
    uint32_t corner[3] = {}, proof[3] = {};
    float solve[3][3] = {}, proofs[3][3] = {};
    // On several bones: vertices in one place form a group, and four groups are done at a time. Rows of their vertices and
    // of their neighbours, filled up with an empty one.
    struct Rows {
        std::vector<uint16_t> many, item;
    };
    Rows member, near;
    std::vector<uint16_t> group, own;  // own: thin cloth, this side keeps its own angle
    std::vector<float> start, gain[kRounds];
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

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

void Cross(const float* a, const float* b, float* o)
{
    o[0] = a[1] * b[2] - a[2] * b[1];
    o[1] = a[2] * b[0] - a[0] * b[2];
    o[2] = a[0] * b[1] - a[1] * b[0];
}

// The corners whose normals span the most, and what turns their light angles into the light.
void Corners(Net& net, const float* normal, size_t count)
{
    float row[3][3] = {};
    const auto pick = [&](auto size, float least) {
        size_t best = 0;
        float most = least;
        for (size_t i = 0; i < count; i++)
            if (const float s = size(normal + i * 3); s > most) {
                most = s;
                best = i;
            }
        if (!(most > least))
            return false;
        std::memcpy(row[net.corners], normal + best * 3, 12);
        net.corner[net.corners++] = uint32_t(best);
        return true;
    };
    float side[3];
    const bool any = pick([](const float* n) { return Length(n); }, 0.1f) && pick([&](const float* n) { Cross(row[0], n, side); return Length(side); }, 1e-3f) &&
                     (Cross(row[0], row[1], side), pick([&](const float* n) { return std::fabs(Dot(side, n)); }, 1e-3f));
    if (!any) {
        // Flat meshes: nothing lies outside, so any direction there does.
        if (net.corners == 0)
            row[0][0] = 1.0f;
        if (net.corners < 2) {
            const bool x = std::fabs(row[0][0]) < 0.6f * Length(row[0]);
            const float other[3] = {x ? 1.0f : 0.0f, x ? 0.0f : 1.0f, 0.0f};
            Cross(row[0], other, row[1]);
        }
        Cross(row[0], row[1], row[2]);
    }
    float a[3], b[3], c[3];
    Cross(row[1], row[2], a);
    Cross(row[2], row[0], b);
    Cross(row[0], row[1], c);
    const float size = Dot(row[0], a);
    for (int r = 0; r < 3; r++) {
        net.solve[r][0] = a[r] / size;
        net.solve[r][1] = b[r] / size;
        net.solve[r][2] = c[r] / size;
    }
    for (int i = 0; i < 3; i++) {
        net.proof[i] = uint32_t((count - 1) * size_t(i) / 2);
        std::memcpy(net.proofs[i], normal + size_t(net.proof[i]) * 3, 12);
    }
}

// The light in the pose the mesh was first seen in. False when the mesh did more than turn, or is another one.
bool Light(const Net& net, const float* colour, float* light)
{
    light[0] = light[1] = light[2] = 0.0f;
    for (int j = 0; j < net.corners; j++) {
        const float k = colour[size_t(net.corner[j]) * 4];
        for (int r = 0; r < 3; r++)
            light[r] += net.solve[r][j] * k;
    }
    float off = 0.0f;
    for (int i = 0; i < 3; i++)
        off += std::fabs(Dot(net.proofs[i], light) - colour[size_t(net.proof[i]) * 4]);
    return off < 2e-3f;
}

std::shared_ptr<const Net> Build(const Mesh& m, const float* normal, size_t count, bool bends)
{
    const bool skinned = m.skins == count;
    if ((!skinned && m.places != count) || count > 0xFFF0)
        return nullptr;
    auto net = std::make_shared<Net>();
    std::vector<uint32_t> group(count);
    std::unordered_map<uint64_t, uint32_t> known;
    known.reserve(count);
    for (size_t i = 0; i < count; i++)
        group[i] = known.emplace(PlaceOf(m, skinned, i), uint32_t(known.size())).first->second;
    const size_t groups = known.size();

    std::vector<float> now(groups * 3), then;
    for (size_t i = 0; i < count; i++)
        for (int c = 0; c < 3; c++)
            now[group[i] * 3 + c] += normal[i * 3 + c];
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
            const uint64_t a = group[v[j]], b = group[v[(j + 1) % 3]];
            // The other side of thin cloth takes no part.
            if (a == b || Dot(&now[a * 3], &now[b * 3]) < -0.2f)
                continue;
            edges.push_back(a << 32 | b);
            edges.push_back(b << 32 | a);
        }
    }
    std::sort(edges.begin(), edges.end());
    edges.erase(std::unique(edges.begin(), edges.end()), edges.end());
    std::vector<uint32_t> first(groups + 1);
    for (uint64_t e : edges)
        first[(e >> 32) + 1]++;
    for (size_t g = 0; g < groups; g++)
        first[g + 1] += first[g];

    for (auto& gain : net->gain) {
        then = now;
        for (size_t g = 0; g < groups; g++)
            for (uint32_t k = first[g]; k < first[g + 1]; k++)
                for (int c = 0; c < 3; c++)
                    then[g * 3 + c] += kNeighbour * now[uint32_t(edges[k]) * 3 + c];
        even(then, gain);
        now.swap(then);
    }
    const auto own = [&](size_t i) { return Dot(&now[group[i] * 3], normal + i * 3) < 0.1f; };
    net->rigid = !skinned && !bends;
    if (net->rigid) {
        net->even.resize((count + 3) / 4 * 12);
        for (size_t i = 0; i < count; i++) {
            const float* n = own(i) ? normal + i * 3 : &now[group[i] * 3];
            for (size_t c = 0; c < 3; c++)
                net->even[i / 4 * 12 + c * 4 + i % 4] = n[c];
        }
        for (auto* gone : {&net->start, &net->gain[0], &net->gain[1]})
            std::vector<float>().swap(*gone);
        Corners(*net, normal, count);
        return net;
    }
    for (size_t i = 0; i < count; i++)
        if (own(i))
            net->own.push_back(uint16_t(i));

    std::vector<uint32_t> members(groups + 1), member(count);
    for (uint32_t g : group)
        members[g + 1]++;
    for (size_t g = 0; g < groups; g++)
        members[g + 1] += members[g];
    for (size_t i = 0; i < count; i++)
        member[members[group[i]]++] = uint32_t(i);
    members.insert(members.begin(), 0);

    // Groups with about as many neighbours go together.
    std::vector<uint32_t> order(groups), place(groups);
    for (uint32_t g = 0; g < groups; g++)
        order[g] = g;
    const auto much = [&](uint32_t g) { return (first[g + 1] - first[g]) << 8 | std::min(members[g + 1] - members[g], 255u); };
    std::stable_sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) { return much(a) > much(b); });
    for (uint32_t g = 0; g < groups; g++)
        place[order[g]] = g;
    const size_t fours = (groups + 3) / 4;
    net->group.resize(count);
    for (size_t i = 0; i < count; i++)
        net->group[i] = uint16_t(place[group[i]]);
    for (auto* v : {&net->start, &net->gain[0], &net->gain[1]}) {
        std::vector<float> sorted(fours * 4);
        for (size_t g = 0; g < groups; g++)
            sorted[place[g]] = (*v)[g];
        v->swap(sorted);
    }
    const auto rows = [&](Net::Rows& to, const std::vector<uint32_t>& from, auto item, size_t none) {
        for (size_t f = 0; f < fours; f++) {
            uint32_t most = 0;
            for (size_t g = f * 4; g < std::min(f * 4 + 4, groups); g++)
                most = std::max(most, from[order[g] + 1] - from[order[g]]);
            to.many.push_back(uint16_t(most));
            for (uint32_t r = 0; r < most; r++)
                for (size_t g = f * 4; g < f * 4 + 4; g++)
                    to.item.push_back(uint16_t(g < groups && from[order[g]] + r < from[order[g] + 1] ? item(from[order[g]] + r) : none));
        }
    };
    rows(net->near, first, [&](uint32_t k) { return place[uint32_t(edges[k])]; }, fours * 4);
    rows(net->member, members, [&](uint32_t k) { return member[k]; }, count);
    return net;
}

std::shared_mutex g_lock;
std::unordered_map<uint64_t, std::shared_ptr<const Net>> g_nets;

// The net of a mesh, and its light when it is rigid.
const Net* Find(const uint8_t* mesh, const float* normal, const float* colour, size_t count, float* light)
{
    struct Slot {
        const uint8_t* mesh;
        Mesh parts;
        size_t count;
        uint64_t key;
        std::shared_ptr<const Net> net;
        uint32_t uses;
    };
    // Two places for each, the one used last in front.
    thread_local std::vector<Slot> slots(1024);
    Slot* const pair = &slots[((uint64_t(mesh) >> 4) * 0x9E3779B97F4A7C15 >> 55) * 2];
    if (pair[0].mesh != mesh)
        std::swap(pair[0], pair[1]);
    Slot& s = pair[0];
    // Memory is used again for other meshes. A rigid one notices by its angles, the others look more often.
    const bool here = s.mesh == mesh && s.count == count, rigid = here && s.net && s.net->rigid;
    if (rigid) {
        _mm_prefetch(reinterpret_cast<const char*>(s.net->even.data()), _MM_HINT_T0);
        if (++s.uses % 16 != 0 && Light(*s.net, colour, light))
            return s.net.get();
    }
    const Mesh m = Read(mesh);
    const bool same = here && std::memcmp(&s.parts, &m, sizeof m) == 0;
    if (same && s.net && (rigid ? Light(*s.net, colour, light) : ++s.uses % 4 != 0))
        return s.net.get();
    const uint64_t key = KeyOf(mesh, m, count);
    std::shared_ptr<const Net> net;
    bool known = same && s.key == key;
    if (known) {
        net = s.net;
    } else {
        std::shared_lock<std::shared_mutex> lk(g_lock);
        const auto at = g_nets.find(key);
        known = at != g_nets.end();
        if (known)
            net = at->second;
    }
    const bool bends = known && net && net->rigid && !Light(*net, colour, light);
    if (!known || bends) {
        net = Build(m, normal, count, bends);
        if (net && net->rigid)
            Light(*net, colour, light);
        std::unique_lock<std::shared_mutex> lk(g_lock);
        if (g_nets.size() >= kMost)
            g_nets.clear();
        g_nets[key] = net;
    }
    s = {mesh, m, count, key, std::move(net), 0};
    return s.net.get();
}

void Turn(const Net& net, const float* light, float* colour, size_t count)
{
    const __m128 x = _mm_set1_ps(light[0]), y = _mm_set1_ps(light[1]), z = _mm_set1_ps(light[2]), one = _mm_set1_ps(1.0f), low = _mm_set1_ps(-1.0f);
    const float* e = net.even.data();
    for (size_t i = 0; i < count; i += 4, e += 12) {
        const __m128 k = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_loadu_ps(e), x), _mm_mul_ps(_mm_loadu_ps(e + 4), y)), _mm_mul_ps(_mm_loadu_ps(e + 8), z));
        alignas(16) float four[4];
        _mm_store_ps(four, _mm_min_ps(_mm_max_ps(k, low), one));
        for (size_t j = 0; j < 4 && i + j < count; j++)
            colour[(i + j) * 4] = four[j];
    }
}

// The sums of each row of four.
template <typename Then>
void Add(const Net::Rows& rows, const float* from, Then then)
{
    const uint16_t* at = rows.item.data();
    size_t g = 0;
    for (const uint16_t many : rows.many) {
        __m128 sum = _mm_setzero_ps();
        for (uint32_t r = many; r; r--, at += 4)
            sum = _mm_add_ps(sum, _mm_setr_ps(from[at[0]], from[at[1]], from[at[2]], from[at[3]]));
        then(g, sum);
        g += 4;
    }
}

void Even(const Net& net, float* colour, size_t count)
{
    const size_t all = net.start.size();
    thread_local std::vector<float> room;
    room.resize((all + 1) * 2 + count + 1);
    float *now = room.data(), *then = now + all + 1, *kept = then + all + 1;
    now[all] = then[all] = kept[count] = 0.0f;
    for (size_t i = 0; i < count; i++)
        kept[i] = colour[i * 4];
    Add(net.member, kept, [&](size_t g, __m128 sum) { _mm_storeu_ps(now + g, _mm_mul_ps(sum, _mm_loadu_ps(&net.start[g]))); });
    const __m128 part = _mm_set1_ps(kNeighbour), one = _mm_set1_ps(1.0f), low = _mm_set1_ps(-1.0f);
    for (const auto& gain : net.gain) {
        Add(net.near, now, [&](size_t g, __m128 sum) {
            _mm_storeu_ps(then + g, _mm_mul_ps(_mm_add_ps(_mm_loadu_ps(now + g), _mm_mul_ps(part, sum)), _mm_loadu_ps(&gain[g])));
        });
        std::swap(now, then);
    }
    for (size_t g = 0; g < all; g += 4)
        _mm_storeu_ps(now + g, _mm_min_ps(_mm_max_ps(_mm_loadu_ps(now + g), low), one));
    for (size_t i = 0; i < count; i++)
        colour[i * 4] = now[net.group[i]];
    for (const uint16_t i : net.own)
        colour[size_t(i) * 4] = kept[i];
}

} // namespace

void Smooth(const uint8_t* mesh, const float* normal, float* colour, size_t count)
{
    if (count < 8)
        return;
    float light[3];
    const Net* net = Find(mesh, normal, colour, count, light);
    if (net && net->rigid)
        Turn(*net, light, colour, count);
    else if (net)
        Even(*net, colour, count);
}

} // namespace cg::shapes
