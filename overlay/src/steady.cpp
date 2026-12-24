#include "steady.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace cg::steady {
namespace {

constexpr uint32_t kMark[3] = {0xA5, 0x5A, 0x3C};

float Dot(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float Bright(const float* c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }
bool Normalize(float* v)
{
    const float n = std::sqrt(Dot(v, v));
    if (!(n > 1e-4f))
        return false;
    for (int i = 0; i < 3; i++)
        v[i] /= n;
    return true;
}

struct Model {
    float at[3], dir[3], glow[3];
    double seen = -1e9;
};
std::mutex g_lock;
Model g_models[96];

// Moves target and glow, what the lights add to the model, on from where they were for the model at this place.
void Glide(const float* at, float* target, float* glow, double now)
{
    // Parts of one character share its place; a character takes less than this in one frame.
    constexpr float kNear = 80.0f;
    constexpr double kForget = 0.5, kTime = 0.3, kFade = 0.2;
    constexpr float kTurn = 2.1f;  // radians a second
    std::lock_guard<std::mutex> lk(g_lock);
    Model *best = nullptr, *oldest = &g_models[0];
    float nearest = kNear * kNear;
    for (Model& m : g_models) {
        if (m.seen < oldest->seen)
            oldest = &m;
        if (now - m.seen > kForget)
            continue;
        const float d[3] = {m.at[0] - at[0], m.at[1] - at[1], m.at[2] - at[2]};
        if (Dot(d, d) < nearest) {
            nearest = Dot(d, d);
            best = &m;
        }
    }
    if (best) {
        const float passed = float(std::max(now - best->seen, 0.0));
        const float angle = std::acos(std::clamp(Dot(best->dir, target), -1.0f, 1.0f));
        // The shading brings a high light down to the side, so a small move near the top turns it a lot.
        const float flat = std::clamp(std::sqrt(best->dir[0] * best->dir[0] + best->dir[1] * best->dir[1]), 0.12f, 1.0f);
        const float step = std::min(angle * float(1.0 - std::exp(-passed / kTime)), kTurn * passed * flat);
        if (angle > 1e-3f) {
            float side[3];
            const float c = Dot(best->dir, target);
            for (int i = 0; i < 3; i++)
                side[i] = target[i] - best->dir[i] * c;
            // Opposite directions have no way between them that is better than another.
            if (!Normalize(side)) {
                const float* d = best->dir;
                const float across[3] = {-d[1], d[0], 0.0f};
                std::memcpy(side, across, sizeof side);
                if (!Normalize(side))
                    side[0] = 1.0f;
            }
            for (int i = 0; i < 3; i++)
                target[i] = best->dir[i] * std::cos(step) + side[i] * std::sin(step);
            Normalize(target);
        }
        const float fade = float(1.0 - std::exp(-passed / kFade));
        for (int i = 0; i < 3; i++)
            glow[i] = best->glow[i] + (glow[i] - best->glow[i]) * fade;
    } else {
        best = oldest;
    }
    std::memcpy(best->at, at, sizeof best->at);
    std::memcpy(best->dir, target, sizeof best->dir);
    std::memcpy(best->glow, glow, sizeof best->glow);
    best->seen = now;
}

} // namespace

void Apply(toon::Lights& b, const inklog::SceneLight* lights, size_t count, const float* m, double seconds)
{
    float axis[3][3];
    for (int r = 0; r < 3; r++) {
        std::memcpy(axis[r], m + r * 4, 12);
        if (!Normalize(axis[r]))
            return;
    }
    const auto toModel = [&](const float* world, float* model) {
        for (int r = 0; r < 3; r++)
            model[r] = Dot(axis[r], world);
    };
    int main = -1;
    for (size_t i = 0; i < count && main < 0; i++) {
        if (lights[i].kind == 2 || lights[i].kind == 4)
            continue;
        float d[3] = {-lights[i].dir[0], -lights[i].dir[1], -lights[i].dir[2]}, model[3];
        if (!Normalize(d))
            continue;
        toModel(d, model);
        for (int s = 0; s < 3; s++) {
            float slot[3];
            std::memcpy(slot, b.dir[s], sizeof slot);
            if (Bright(b.colour[s]) > 0.05f && Normalize(slot) && Dot(slot, model) > 0.9999f) {
                main = s;
                break;
            }
        }
    }
    float model[3] = {};
    if (main >= 0) {
        std::swap(b.dir[0], b.dir[main]);
        std::swap(b.colour[0], b.colour[main]);
        std::memcpy(model, b.dir[0], sizeof model);
    } else {
        int most = 0;
        for (int s = 0; s < 3; s++) {
            const float w = Bright(b.colour[s]) * Bright(b.colour[s]);
            for (int c = 0; c < 3; c++)
                model[c] += w * b.dir[s][c];
            if (Bright(b.colour[s]) > Bright(b.colour[most]))
                most = s;
        }
        if (Bright(b.colour[most]) <= 0.0f)
            return;
        if (!Normalize(model))
            std::memcpy(model, b.dir[most], sizeof model);
    }
    if (!Normalize(model))
        return;
    float world[3];
    for (int c = 0; c < 3; c++)
        world[c] = axis[0][c] * model[0] + axis[1][c] * model[1] + axis[2][c] * model[2];
    // A light from straight above gets a fixed side, or the shading would take it from the lights that flicker.
    const float flat = std::sqrt(world[0] * world[0] + world[1] * world[1]);
    if (flat < 0.12f) {
        world[0] -= (0.12f - flat) * 0.64f;
        world[1] -= (0.12f - flat) * 0.77f;
        Normalize(world);
    }
    // Lamps can outrank the main light, so the client drops it as soon as three of them reach the model.
    const auto weight = [main](int s) { return kFill + kKey * (main < 0 ? kBlendShare : s == 0 ? 1.0f : 0.0f); };
    float glow[3], before[3];
    for (int c = 0; c < 3; c++) {
        glow[c] = 0.0f;
        for (int s = 0; s < 3; s++)
            glow[c] += weight(s) * b.colour[s][c];
        before[c] = glow[c];
    }
    Glide(m + 12, world, glow, seconds);
    for (int c = 0; c < 3; c++) {
        if (glow[c] >= before[c]) {
            b.colour[0][c] += (glow[c] - before[c]) / weight(0);
            continue;
        }
        for (int s = 0; s < 3; s++)
            b.colour[s][c] *= glow[c] / before[c];
    }
    toModel(world, b.dir[0]);
    for (int c = 0; c < 3; c++) {
        uint32_t bits;
        std::memcpy(&bits, &b.dir[0][c], 4);
        bits = (bits & ~0xFFu) | (kMark[c] ^ (main < 0 ? 0xFF : 0));
        std::memcpy(&b.dir[0][c], &bits, 4);
    }
}

Kind KindOf(const toon::Lights& b)
{
    uint32_t bits[3];
    std::memcpy(bits, b.dir[0], sizeof bits);
    bool main = true, blend = true;
    for (int c = 0; c < 3; c++) {
        main &= (bits[c] & 0xFF) == kMark[c];
        blend &= (bits[c] & 0xFF) == (kMark[c] ^ 0xFF);
    }
    return main ? kMain : blend ? kBlend : kNone;
}

} // namespace cg::steady
