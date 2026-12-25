#pragma once
#include <bit>
#include <cstdint>
#include <vector>

namespace cg::ultrawide {
// WGSL is rewritten before swapchain creation. Distinct, near-identity f32 pairs
// identify our own edits without depending on Naga's instruction offsets or IDs.
struct WideInk {
    enum Kind { None, World, Scene, Present } kind = None;
    size_t slots[10]{};

    bool Find(const uint32_t* w, size_t count) {
        constexpr float tags[] = {1.000017f, .000017f, -.490013f, -.630013f, -.222013f,
                                  -.565013f, 1.000019f, .000019f, 1.000013f, .000013f};
        if (count < 5 || w[0] != 0x07230203) return false;
        int stage = -1;
        unsigned mask = 0;
        for (size_t i = 5; i < count;) {
            const size_t n = w[i] >> 16;
            if (!n || n > count - i) return false;
            if ((w[i] & 65535) == 15 && n >= 4) {
                if (stage != -1) return false;
                stage = int(w[i+1]);
            }
            if (w[i] == 0x4002b) { // OpConstant
                for (unsigned j = 0; j < 10; ++j) {
                    if (w[i+3] != std::bit_cast<uint32_t>(tags[j])) continue;
                    if (slots[j]) return false;
                    slots[j] = i+3;
                    mask |= 1u << j;
                }
            }
            i += n;
        }
        if (stage == 0 && mask == 63) kind = World;
        if (stage == 4 && mask == 192) kind = Scene;
        if (stage == 4 && mask == 768) kind = Present;
        return kind != None;
    }

    void Set(std::vector<uint32_t>& code, float k, float offset, float right, float bottom, float top) const {
        const float values[] = {k, k-1, right, bottom, top, right-.075f, k, (1-k)/2, k, offset};
        for (unsigned j = 0; j < 10; ++j)
            if (slots[j]) code[slots[j]] = std::bit_cast<uint32_t>(values[j]);
    }
};
}
