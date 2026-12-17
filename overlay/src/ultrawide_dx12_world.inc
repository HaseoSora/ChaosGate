// World VS splice: x' = k*x, plus a left-anchor offset k-1 for one HUD quad drawn in the world pass.
constexpr size_t worldStockSize = 1188;
constexpr uint64_t worldStockHash = 0x5017cd8729162358ULL;
constexpr size_t worldInsertOffset = 848;
constexpr size_t worldInsertDwords = 113;
constexpr size_t worldWideSize = worldStockSize + worldInsertDwords * 4;

inline uint32_t DxbcRead(const unsigned char* p)
{
    uint32_t value;
    std::memcpy(&value, p, 4);
    return value;
}

inline void DxbcWrite(unsigned char* p, uint32_t value)
{
    std::memcpy(p, &value, 4);
}

// DXBC uses MD5 rounds with its own length/padding layout over bytes 20..size.
inline void DxbcMd5Block(uint32_t* state, const unsigned char* block)
{
    static constexpr uint8_t shift[64] = {
        7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
        5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
        4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
        6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
    static constexpr uint32_t sine[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    for (int i = 0; i < 64; ++i) {
        uint32_t f;
        int g;
        if (i < 16) { f = (b & c) | (~b & d); g = i; }
        else if (i < 32) { f = (d & b) | (~d & c); g = (5 * i + 1) & 15; }
        else if (i < 48) { f = b ^ c ^ d; g = (3 * i + 5) & 15; }
        else { f = c ^ (b | ~d); g = (7 * i) & 15; }
        f += a + sine[i] + DxbcRead(block + g * 4);
        a = d;
        d = c;
        c = b;
        b += (f << shift[i]) | (f >> (32 - shift[i]));
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void DxbcFixChecksum(unsigned char* blob, size_t size)
{
    const unsigned char* data = blob + 20;
    const size_t length = size - 20;
    const uint32_t bits = static_cast<uint32_t>(length * 8);
    const uint32_t tail = (bits >> 2) | 1;
    uint32_t state[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    const size_t full = length & ~size_t(63);
    for (size_t offset = 0; offset < full; offset += 64)
        DxbcMd5Block(state, data + offset);
    const size_t left = length - full;
    unsigned char block[64]{};
    if (left >= 56) {
        std::memcpy(block, data + full, left);
        block[left] = 0x80;
        DxbcMd5Block(state, block);
        std::memset(block, 0, sizeof(block));
        DxbcWrite(block, bits);
    } else {
        DxbcWrite(block, bits);
        std::memcpy(block + 4, data + full, left);
        block[4 + left] = 0x80;
    }
    DxbcWrite(block + 60, tail);
    DxbcMd5Block(state, block);
    std::memcpy(blob + 4, state, sizeof(state));
}

bool PatchWorldShader(const void* stock, unsigned char* out, float k)
{
    static constexpr uint32_t insert[worldInsertDwords] = {
    0x02000068, 0x00000001,  // dcl_temps 1
    0x07000018, 0x00100012, 0x00000000, 0x0010103a, 0x00000000, 0x00004001, 0x3f800000,  // eq r0.x, v0.w, 1.0
    0x0a000018, 0x00100062, 0x00000000, 0x00101106, 0x00000001, 0x00004002, 0x00000000, 0x3b000000, 0x3b000000, 0x00000000,  // eq r0.yz, v1.xxyx, (0, 1/512, 1/512, 0)
    0x07000001, 0x00100022, 0x00000000, 0x0010002a, 0x00000000, 0x0010001a, 0x00000000,  // and r0.y, r0.z, r0.y
    0x07000001, 0x00100012, 0x00000000, 0x0010001a, 0x00000000, 0x0010000a, 0x00000000,  // and r0.x, r0.y, r0.x
    0x07000020, 0x00100022, 0x00000000, 0x0010100a, 0x00000003, 0x00004001, 0x00000000,  // ieq r0.y, v3.x, 0
    0x07000001, 0x00100012, 0x00000000, 0x0010001a, 0x00000000, 0x0010000a, 0x00000000,  // and r0.x, r0.y, r0.x
    0x0a000031, 0x00100062, 0x00000000, 0x00004002, 0x00000000, 0xbf800347, 0xbf2147ae, 0x00000000, 0x00101106, 0x00000000,  // lt r0.yz, (0, -1.0001, -0.63, 0), v0.xxyx
    0x07000001, 0x00100012, 0x00000000, 0x0010001a, 0x00000000, 0x0010000a, 0x00000000,  // and r0.x, r0.y, r0.x
    0x0a000031, 0x001000a2, 0x00000000, 0x00101406, 0x00000000, 0x00004002, 0x00000000, 0xbefae148, 0x00000000, 0xbe6353f8,  // lt r0.yw, v0.xxxy, (0, -0.49, 0, -0.222)
    0x07000001, 0x00100012, 0x00000000, 0x0010001a, 0x00000000, 0x0010000a, 0x00000000,  // and r0.x, r0.y, r0.x
    0x07000001, 0x00100012, 0x00000000, 0x0010003a, 0x00000000, 0x0010000a, 0x00000000,  // and r0.x, r0.w, r0.x
    0x07000001, 0x00100012, 0x00000000, 0x0010002a, 0x00000000, 0x0010000a, 0x00000000,  // and r0.x, r0.z, r0.x
    0x09000037, 0x00100012, 0x00000000, 0x0010000a, 0x00000000, 0x00004001, 0x00000000, 0x00004001, 0x80000000,  // movc r0.x, r0.x, k - 1, -0.0
    0x09000032, 0x00102012, 0x00000005, 0x0010100a, 0x00000000, 0x00004001, 0x00000000, 0x0010000a, 0x00000000,  // mad o5.x, v0.x, k, r0.x
    };
    constexpr size_t movcOffsetSlot = 101;
    constexpr size_t madScaleSlot = 110;
    // Stock tokens: SHEX length 101 dwords, then mov o1, v2 and mov o5.xyzw, v0.xyzw at the splice point.
    const auto* bytes = static_cast<const unsigned char*>(stock);
    if (DxbcRead(bytes) != 0x43425844 || DxbcRead(bytes + 24) != worldStockSize || DxbcRead(bytes + 48) != 1032
        || DxbcRead(bytes + 624) != 404 || DxbcRead(bytes + 632) != 101
        || DxbcRead(bytes + 848) != 0x05000036 || DxbcRead(bytes + 852) != 0x001020f2 || DxbcRead(bytes + 856) != 1
        || DxbcRead(bytes + 868) != 0x05000036 || DxbcRead(bytes + 872) != 0x001020f2 || DxbcRead(bytes + 876) != 5
        || DxbcRead(bytes + 880) != 0x00101e46 || DxbcRead(bytes + 884) != 0
        || std::memcmp(bytes + 1032, "STAT", 4) != 0)
        return false;

    uint32_t tokens[worldInsertDwords];
    std::memcpy(tokens, insert, sizeof(tokens));
    const float offset = k - 1.0f;
    std::memcpy(&tokens[movcOffsetSlot], &offset, 4);
    std::memcpy(&tokens[madScaleSlot], &k, 4);

    constexpr size_t grow = worldInsertDwords * 4;
    std::memcpy(out, bytes, worldInsertOffset);
    std::memcpy(out + worldInsertOffset, tokens, grow);
    std::memcpy(out + worldInsertOffset + grow, bytes + worldInsertOffset, worldStockSize - worldInsertOffset);

    DxbcWrite(out + 24, worldWideSize);
    DxbcWrite(out + 48, 1032 + grow);
    DxbcWrite(out + 624, 404 + grow);
    DxbcWrite(out + 632, 101 + worldInsertDwords);
    // mov o5.xyzw, v0.xyzw becomes mov o5.yzw, v0.yyzw.
    DxbcWrite(out + 872 + grow, 0x001020e2);
    DxbcWrite(out + 880 + grow, 0x00101e56);
    // STAT: instructions, temps, float, int, uint, movc.
    unsigned char* stat = out + 1032 + grow + 8;
    DxbcWrite(stat + 0 * 4, 24);
    DxbcWrite(stat + 1 * 4, 1);
    DxbcWrite(stat + 4 * 4, 5);
    DxbcWrite(stat + 5 * 4, 1);
    DxbcWrite(stat + 6 * 4, 7);
    DxbcWrite(stat + 20 * 4, 1);
    DxbcFixChecksum(out, worldWideSize);
    return true;
}
