#pragma once
#include <cstring>
// Canonical labels within each group, independent of Vulkan handle values.
struct PanelPattern {
    char keys[32]{};
    unsigned size = 0;

    unsigned matched = 0;
    static constexpr const char* chest = "AAAAAABCCDD";
    // Ten frame draws, 12-16 numeric glyphs (including slashes), then
    // the same five prompt draws. Odd counts cover unequal digit widths.
    static bool playerLength(unsigned n) { return n >= 27 && n <= 31; }
    static char playerKey(unsigned i, unsigned n) {
        if (i < 10)
            return 'A';
        if (i < n - 5)
            return 'B';
        return "CCDEE"[i - (n - 5)];
    }
    void add(char key) {
        if (size >= 31)
            return;
        keys[size++] = key;
        if (size == 11 && !std::memcmp(keys, chest, 11))
            matched = 11;
        if (playerLength(size) && key == 'E') {
            unsigned i = 0;
            while (i < size && keys[i] == playerKey(i, size))
                ++i;
            if (i == size)
                matched = size;
        }
    }
    bool possible() const {
        if (size <= 11 && !std::memcmp(keys, chest, size))
            return true;
        for (unsigned n = 27; n <= 31; ++n) {
            if (n < size)
                continue;
            unsigned i = 0;
            while (i < size && keys[i] == playerKey(i, n))
                ++i;
            if (i == size)
                return true;
        }
        return false;
    }
};
