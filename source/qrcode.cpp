#include "qrcode.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

// ISO/IEC 18004 ECC Level L parameters for Versions 1..8
struct VerInfo {
    int ver;
    int totalCodewords;
    int eccPerBlock;
    int numBlocks1;
    int dataPerBlock1;
    int numBlocks2;
    int dataPerBlock2;
    int alignCount;
    int align[3];
};

static const VerInfo VERSIONS[] = {
    {1,  26,  7, 1,  19, 0,  0, 0, {0,  0,  0}},
    {2,  44, 10, 1,  34, 0,  0, 2, {6, 18,  0}},
    {3,  70, 15, 1,  55, 0,  0, 2, {6, 22,  0}},
    {4, 100, 20, 1,  80, 0,  0, 2, {6, 26,  0}},
    {5, 134, 26, 1, 108, 0,  0, 2, {6, 30,  0}},
    {6, 172, 18, 2,  68, 0,  0, 2, {6, 34,  0}},
    {7, 196, 20, 2,  78, 0,  0, 3, {6, 22, 38}},
    {8, 242, 24, 2,  97, 0,  0, 3, {6, 24, 42}},
};

static uint8_t gfMul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        bool hi = (a & 0x80) != 0;
        a <<= 1;
        if (hi) a ^= 0x1D; // 0x11D primitive polynomial
        b >>= 1;
    }
    return p;
}

static std::vector<uint8_t> rsGeneratorPoly(int degree) {
    std::vector<uint8_t> g(degree, 0);
    g[degree - 1] = 1;
    uint8_t root = 1;
    for (int i = 0; i < degree; i++) {
        for (int j = 0; j < degree; j++) {
            g[j] = gfMul(g[j], root);
            if (j + 1 < degree) g[j] ^= g[j + 1];
        }
        root = gfMul(root, 0x02);
    }
    return g;
}

static std::vector<uint8_t> rsComputeRemainder(const uint8_t* data, int len, const std::vector<uint8_t>& gen) {
    int deg = (int)gen.size();
    std::vector<uint8_t> rem(deg, 0);
    for (int i = 0; i < len; i++) {
        uint8_t factor = data[i] ^ rem[0];
        memmove(&rem[0], &rem[1], deg - 1);
        rem[deg - 1] = 0;
        for (int j = 0; j < deg; j++) rem[j] ^= gfMul(gen[j], factor);
    }
    return rem;
}

static void appendBits(std::vector<uint8_t>& bitBuf, uint32_t val, int numBits) {
    for (int i = numBits - 1; i >= 0; i--) {
        bitBuf.push_back((val >> i) & 1);
    }
}

static bool maskBit(int mask, int y, int x) {
    switch (mask) {
        case 0: return (y + x) % 2 == 0;
        case 1: return y % 2 == 0;
        case 2: return x % 3 == 0;
        case 3: return (y + x) % 3 == 0;
        case 4: return (y / 2 + x / 3) % 2 == 0;
        case 5: return (y * x) % 2 + (y * x) % 3 == 0;
        case 6: return ((y * x) % 2 + (y * x) % 3) % 2 == 0;
        case 7: return ((y + x) % 2 + (y * x) % 3) % 2 == 0;
    }
    return false;
}

static void drawFormatBits(std::vector<uint8_t>& mod, std::vector<uint8_t>& isFunc, int sz, int mask) {
    // ECC Level L = 01
    int data = (1 << 3) | mask;
    int rem = data;
    for (int i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    int bits = ((data << 10) | rem) ^ 0x5412;

    auto setF = [&](int x, int y, bool dark) {
        mod[y * sz + x] = dark ? 1 : 0;
        isFunc[y * sz + x] = 1;
    };

    // Copy 1: around top-left finder
    for (int i = 0; i <= 5; i++) setF(8, i, ((bits >> i) & 1) != 0);
    setF(8, 7, ((bits >> 6) & 1) != 0);
    setF(8, 8, ((bits >> 7) & 1) != 0);
    setF(7, 8, ((bits >> 8) & 1) != 0);
    for (int i = 9; i < 15; i++) setF(14 - i, 8, ((bits >> i) & 1) != 0);

    // Copy 2: top-right horizontal & bottom-left vertical
    for (int i = 0; i < 8; i++) setF(sz - 1 - i, 8, ((bits >> i) & 1) != 0);
    for (int i = 8; i < 15; i++) setF(8, sz - 15 + i, ((bits >> i) & 1) != 0);
    setF(8, sz - 8, true); // Dark module
}

static void drawVersionBits(std::vector<uint8_t>& mod, std::vector<uint8_t>& isFunc, int sz, int ver) {
    if (ver < 7) return;
    int rem = ver;
    for (int i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    int bits = (ver << 12) | rem;
    for (int i = 0; i < 18; i++) {
        uint8_t b = (bits >> i) & 1;
        int a = sz - 11 + (i % 3);
        int c = i / 3;
        mod[c * sz + a] = b;
        isFunc[c * sz + a] = 1;
        mod[a * sz + c] = b;
        isFunc[a * sz + c] = 1;
    }
}

static int penaltyScore(const std::vector<uint8_t>& mod, int sz) {
    int score = 0;
    // Rule 1: adjacent modules in row/col
    for (int y = 0; y < sz; y++) {
        int run = 1;
        for (int x = 1; x < sz; x++) {
            if (mod[y * sz + x] == mod[y * sz + x - 1]) {
                run++;
                if (run == 5) score += 3;
                else if (run > 5) score += 1;
            } else run = 1;
        }
    }
    for (int x = 0; x < sz; x++) {
        int run = 1;
        for (int y = 1; y < sz; y++) {
            if (mod[y * sz + x] == mod[(y - 1) * sz + x]) {
                run++;
                if (run == 5) score += 3;
                else if (run > 5) score += 1;
            } else run = 1;
        }
    }
    // Rule 2: 2x2 blocks
    for (int y = 0; y < sz - 1; y++) {
        for (int x = 0; x < sz - 1; x++) {
            uint8_t c = mod[y * sz + x];
            if (c == mod[y * sz + x + 1] && c == mod[(y + 1) * sz + x] && c == mod[(y + 1) * sz + x + 1])
                score += 3;
        }
    }
    return score;
}

} // namespace

bool encodeQrCode(const std::string& text, QrMatrix& out) {
    int payloadLen = (int)text.size();
    const VerInfo* vi = nullptr;
    for (const auto& v : VERSIONS) {
        int dataCw = v.numBlocks1 * v.dataPerBlock1 + v.numBlocks2 * v.dataPerBlock2;
        int capBytes = (dataCw * 8 - 12) / 8; // 4-bit mode + 8-bit count
        if (payloadLen <= capBytes) { vi = &v; break; }
    }
    if (!vi) return false;

    int totalDataCw = vi->numBlocks1 * vi->dataPerBlock1 + vi->numBlocks2 * vi->dataPerBlock2;
    std::vector<uint8_t> bits;
    bits.reserve(totalDataCw * 8);
    appendBits(bits, 0x4, 4); // Byte mode
    appendBits(bits, (uint32_t)payloadLen, 8);
    for (unsigned char ch : text) appendBits(bits, ch, 8);

    int maxBits = totalDataCw * 8;
    int term = std::min(4, maxBits - (int)bits.size());
    appendBits(bits, 0, term);
    while (bits.size() % 8 != 0) bits.push_back(0);

    std::vector<uint8_t> dataCw;
    dataCw.reserve(totalDataCw);
    for (size_t i = 0; i < bits.size(); i += 8) {
        uint8_t b = 0;
        for (int k = 0; k < 8; k++) b = (uint8_t)((b << 1) | bits[i + k]);
        dataCw.push_back(b);
    }
    uint8_t padByte = 0xEC;
    while ((int)dataCw.size() < totalDataCw) {
        dataCw.push_back(padByte);
        padByte ^= (0xEC ^ 0x11);
    }

    // Split into blocks & compute ECC
    int numBlocks = vi->numBlocks1 + vi->numBlocks2;
    std::vector<std::vector<uint8_t>> dBlocks(numBlocks), eBlocks(numBlocks);
    std::vector<uint8_t> gen = rsGeneratorPoly(vi->eccPerBlock);
    int pos = 0;
    for (int b = 0; b < numBlocks; b++) {
        int dLen = (b < vi->numBlocks1) ? vi->dataPerBlock1 : vi->dataPerBlock2;
        dBlocks[b].assign(dataCw.begin() + pos, dataCw.begin() + pos + dLen);
        eBlocks[b] = rsComputeRemainder(dBlocks[b].data(), dLen, gen);
        pos += dLen;
    }

    // Interleave blocks
    std::vector<uint8_t> allCw;
    allCw.reserve(vi->totalCodewords);
    int maxDLen = std::max(vi->dataPerBlock1, vi->dataPerBlock2);
    for (int i = 0; i < maxDLen; i++) {
        for (int b = 0; b < numBlocks; b++) {
            if (i < (int)dBlocks[b].size()) allCw.push_back(dBlocks[b][i]);
        }
    }
    for (int i = 0; i < vi->eccPerBlock; i++) {
        for (int b = 0; b < numBlocks; b++) allCw.push_back(eBlocks[b][i]);
    }

    int sz = 17 + 4 * vi->ver;
    std::vector<uint8_t> baseMod(sz * sz, 0);
    std::vector<uint8_t> isFunc(sz * sz, 0);

    auto setFunc = [&](int x, int y, bool dark) {
        if (x < 0 || y < 0 || x >= sz || y >= sz) return;
        baseMod[y * sz + x] = dark ? 1 : 0;
        isFunc[y * sz + x] = 1;
    };

    auto drawFinder = [&](int cx, int cy) {
        for (int dy = -4; dy <= 4; dy++) {
            for (int dx = -4; dx <= 4; dx++) {
                int dist = std::max(std::abs(dx), std::abs(dy));
                setFunc(cx + dx, cy + dy, dist != 2 && dist != 4);
            }
        }
    };
    drawFinder(3, 3);
    drawFinder(sz - 4, 3);
    drawFinder(3, sz - 4);

    // Alignment patterns
    for (int i = 0; i < vi->alignCount; i++) {
        for (int j = 0; j < vi->alignCount; j++) {
            if ((i == 0 && j == 0) || (i == 0 && j == vi->alignCount - 1) || (i == vi->alignCount - 1 && j == 0))
                continue;
            int cx = vi->align[j], cy = vi->align[i];
            for (int dy = -2; dy <= 2; dy++) {
                for (int dx = -2; dx <= 2; dx++) {
                    setFunc(cx + dx, cy + dy, std::max(std::abs(dx), std::abs(dy)) != 1);
                }
            }
        }
    }

    // Timing patterns
    for (int i = 0; i < sz; i++) {
        if (!isFunc[6 * sz + i]) setFunc(i, 6, i % 2 == 0);
        if (!isFunc[i * sz + 6]) setFunc(6, i, i % 2 == 0);
    }

    // Reserve format & version regions
    drawFormatBits(baseMod, isFunc, sz, 0);
    drawVersionBits(baseMod, isFunc, sz, vi->ver);

    // Zigzag placement
    size_t bitIdx = 0;
    size_t totalBits = allCw.size() * 8;
    for (int right = sz - 1; right >= 1; right -= 2) {
        if (right == 6) right = 5;
        for (int vert = 0; vert < sz; vert++) {
            int upward = ((right + 1) & 2) == 0;
            int y = upward ? (sz - 1 - vert) : vert;
            for (int j = 0; j < 2; j++) {
                int x = right - j;
                if (!isFunc[y * sz + x]) {
                    bool dark = false;
                    if (bitIdx < totalBits) {
                        dark = ((allCw[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1) != 0;
                        bitIdx++;
                    }
                    baseMod[y * sz + x] = dark ? 1 : 0;
                }
            }
        }
    }

    // Choose best mask (0..7)
    int bestMask = 0;
    int bestScore = 0x7fffffff;
    std::vector<uint8_t> bestMod;
    for (int m = 0; m < 8; m++) {
        std::vector<uint8_t> cand = baseMod;
        std::vector<uint8_t> fn = isFunc;
        for (int y = 0; y < sz; y++) {
            for (int x = 0; x < sz; x++) {
                if (!fn[y * sz + x] && maskBit(m, y, x)) cand[y * sz + x] ^= 1;
            }
        }
        drawFormatBits(cand, fn, sz, m);
        int sc = penaltyScore(cand, sz);
        if (sc < bestScore) { bestScore = sc; bestMask = m; bestMod.swap(cand); }
    }
    (void)bestMask;

    out.size = sz;
    out.modules.swap(bestMod);
    return true;
}

SDL_Texture* createQrTexture(SDL_Renderer* ren, const std::string& text, int targetPx, int& outPx) {
    QrMatrix qr;
    if (!encodeQrCode(text, qr) || qr.size <= 0) return nullptr;
    int quiet = 3;
    int totalMods = qr.size + quiet * 2;
    int scale = std::max(3, targetPx / totalMods);
    int imgPx = totalMods * scale;
    outPx = imgPx;

    SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, imgPx, imgPx, 32, SDL_PIXELFORMAT_RGBA32);
    if (!sf) return nullptr;
    SDL_FillRect(sf, nullptr, SDL_MapRGBA(sf->format, 255, 255, 255, 255));

    Uint32 dark = SDL_MapRGBA(sf->format, 15, 20, 28, 255);
    for (int y = 0; y < qr.size; y++) {
        for (int x = 0; x < qr.size; x++) {
            if (qr.get(x, y)) {
                SDL_Rect r = {(x + quiet) * scale, (y + quiet) * scale, scale, scale};
                SDL_FillRect(sf, &r, dark);
            }
        }
    }
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, sf);
    SDL_FreeSurface(sf);
    return tex;
}
