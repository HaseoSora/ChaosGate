#pragma once
// Descriptor labels are local to a single full HUD clip. Texture replacements
// can split the banner and gauges or reuse a texture for two prompt elements.
struct PanelPattern {
    char keys[32]{};
    unsigned size = 0, matched = 0;

    bool fits(unsigned frame, unsigned digits) const {
        const unsigned prompt = frame + digits;
        if (size > prompt + 5) return false;
        for (unsigned i = 0; i < size; ++i) {
            if (keys[i] == '?') return false;
            if (i < 6 && keys[i] != keys[0]) return false;
            if (i >= frame && i < prompt) {
                if (keys[i] == keys[0] || keys[i] != keys[frame]) return false;
            }
            if (!digits && i >= prompt) {
                if (i == 6 && keys[i] != 'B') return false;
                if ((i == 7 || i == 8) && keys[i] != 'C') return false;
                if (i >= 9 && keys[i] != 'D') return false;
                continue;
            }
            if (i == prompt && keys[i] == keys[i-1]) return false;
            if ((i == prompt+1 || i == prompt+4) && keys[i] != keys[i-1]) return false;
            if (i == prompt+2 && keys[i] == keys[i-1]) return false;
            if (i == prompt+3 && keys[i] == keys[i-1]) return false;
        }
        return true;
    }
    void add(char key) {
        if (size >= 31) return;
        keys[size++] = key;
        if ((size == 11 && fits(6, 0)) || (size >= 27 && fits(10, size-15)))
            matched = size;
    }
    bool possible() const {
        if (fits(6, 0)) return true;
        for (unsigned digits = 12; digits <= 16; ++digits)
            if (fits(10, digits)) return true;
        return false;
    }
};
