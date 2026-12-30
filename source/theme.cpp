#include "theme.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <map>

int gThemeId = THEME_GITHUB_DARK;

static const Palette PAL_GITHUB_DARK = {
    {13,  17,  23, 255}, // bg (#0d1117)
    {22,  27,  34, 255}, // headerBg (#161b22)
    {18,  23,  30, 255}, // footerBg
    {48,  54,  61, 255}, // divider (#30363d)
    {22,  27,  34, 255}, // cardBg (#161b22)
    {29,  38,  51, 255}, // cardFocusBg
    {48,  54,  61, 255}, // cardBorder (#30363d)
    {21,  33,  48, 255}, // primaryBg (calm deep GitHub blue-slate)
    {28,  46,  68, 255}, // primaryFocusBg
    {56, 118, 196, 255}, // primaryBorder
    {88, 166, 255, 255}, // focusRing (#58a6ff)
    {17,  22,  29, 255}, // tabBarBg
    {31, 111, 235,  48}, // tabActiveBg
    {88, 166, 255, 255}, // tabActiveBorder
    {230, 237, 243, 255}, // textPrimary (#e6edf3)
    {145, 154, 165, 255}, // textSecondary (#8b949e+)
    {110, 118, 129, 255}, // textMuted (#6e7681)
    {88, 166, 255, 255}, // accent (#58a6ff)
    {56, 139, 253,  38}, // accentSoftBg
    {63, 185,  80, 255}, // green (#3fb950)
    {46, 160,  67,  44}, // greenSoftBg
    {227, 179,  65, 255}, // gold (#e3b341)
    {187, 128,   9,  45}, // goldSoftBg
    {247, 120, 186, 255}, // pink (#f778ba)
    {219,  97, 162,  42}, // pinkSoftBg
    {248,  81,  73, 255}, // red (#f85149)
    {33,  38,  45, 255}, // pillBg (#21262d)
    {22,  27,  34, 255}, // codeBg
    {68,  76,  86, 255}, // quoteBar
    {210, 218, 228, 255}, // keyBg
    {15,  20,  26, 255}  // keyText
};

static const Palette PAL_SWITCH_DARK = {
    {45,  45,  45, 255}, // bg (#2d2d2d Horizon Dark)
    {36,  36,  36, 255}, // headerBg
    {36,  36,  36, 255}, // footerBg
    {82,  82,  82, 255}, // divider
    {58,  58,  58, 255}, // cardBg
    {70,  75,  78, 255}, // cardFocusBg
    {80,  80,  80, 255}, // cardBorder
    {49,  64,  68, 255}, // primaryBg (calm dark Horizon teal-slate)
    {56,  78,  84, 255}, // primaryFocusBg
    { 0, 165, 180, 255}, // primaryBorder
    { 0, 218, 232, 255}, // focusRing (Switch Cyan)
    {40,  40,  40, 255}, // tabBarBg
    { 0, 218, 232,  42}, // tabActiveBg
    { 0, 218, 232, 255}, // tabActiveBorder
    {252, 252, 252, 255}, // textPrimary
    {192, 192, 192, 255}, // textSecondary
    {146, 146, 146, 255}, // textMuted
    { 0, 218, 232, 255}, // accent (Switch Cyan)
    { 0, 200, 220,  40}, // accentSoftBg
    {65, 215, 115, 255}, // green
    {50, 190,  95,  46}, // greenSoftBg
    {255, 208,  50, 255}, // gold
    {230, 175,  20,  46}, // goldSoftBg
    {255, 105, 150, 255}, // pink
    {255,  90, 140,  44}, // pinkSoftBg
    {255,  92,  88, 255}, // red
    {72,  72,  72, 255}, // pillBg
    {31,  31,  31, 255}, // codeBg
    {112, 112, 112, 255}, // quoteBar
    {240, 240, 240, 255}, // keyBg
    {32,  32,  32, 255}  // keyText
};

const Palette& curTheme() {
    return gThemeId == THEME_SWITCH_DARK ? PAL_SWITCH_DARK : PAL_GITHUB_DARK;
}

namespace {

// Cached 2*r x 2*r white circle/ring textures for 9-slice rounded corners
static std::map<int, SDL_Texture*> sFillCornerCache;
static std::map<int, SDL_Texture*> sStrokeCornerCache;
static std::map<int, SDL_Texture*> sIconCache;

static SDL_Texture* getFillCircleTex(SDL_Renderer* ren, int r) {
    if (r <= 0) return nullptr;
    auto it = sFillCornerCache.find(r);
    if (it != sFillCornerCache.end()) return it->second;

    int d = r * 2;
    SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, d, d, 32, SDL_PIXELFORMAT_RGBA32);
    if (!sf) return nullptr;
    Uint32* px = (Uint32*)sf->pixels;
    int pitch = sf->pitch / 4;
    float cx = (float)r, cy = (float)r;
    float rr = (float)r;

    for (int y = 0; y < d; y++) {
        for (int x = 0; x < d; x++) {
            int cov = 0;
            for (int sy = 0; sy < 4; sy++) {
                float fy = y + (sy + 0.5f) * 0.25f - cy;
                for (int sx = 0; sx < 4; sx++) {
                    float fx = x + (sx + 0.5f) * 0.25f - cx;
                    if (fx * fx + fy * fy <= rr * rr) cov++;
                }
            }
            Uint8 a = (Uint8)((cov * 255 + 8) / 16);
            px[y * pitch + x] = SDL_MapRGBA(sf->format, 255, 255, 255, a);
        }
    }
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, sf);
    SDL_FreeSurface(sf);
    if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    sFillCornerCache[r] = tex;
    return tex;
}

static SDL_Texture* getStrokeCircleTex(SDL_Renderer* ren, int r, int thick) {
    if (r <= 0 || thick <= 0) return nullptr;
    int key = r * 64 + thick;
    auto it = sStrokeCornerCache.find(key);
    if (it != sStrokeCornerCache.end()) return it->second;

    int d = r * 2;
    SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, d, d, 32, SDL_PIXELFORMAT_RGBA32);
    if (!sf) return nullptr;
    Uint32* px = (Uint32*)sf->pixels;
    int pitch = sf->pitch / 4;
    float cx = (float)r, cy = (float)r;
    float rOut2 = (float)(r * r);
    float rIn = std::max(0.0f, (float)(r - thick));
    float rIn2 = rIn * rIn;

    for (int y = 0; y < d; y++) {
        for (int x = 0; x < d; x++) {
            int cov = 0;
            for (int sy = 0; sy < 4; sy++) {
                float fy = y + (sy + 0.5f) * 0.25f - cy;
                for (int sx = 0; sx < 4; sx++) {
                    float fx = x + (sx + 0.5f) * 0.25f - cx;
                    float d2 = fx * fx + fy * fy;
                    if (d2 <= rOut2 && d2 >= rIn2) cov++;
                }
            }
            Uint8 a = (Uint8)((cov * 255 + 8) / 16);
            px[y * pitch + x] = SDL_MapRGBA(sf->format, 255, 255, 255, a);
        }
    }
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, sf);
    SDL_FreeSurface(sf);
    if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    sStrokeCornerCache[key] = tex;
    return tex;
}

static float segDist(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay;
    float wx = px - ax, wy = py - ay;
    float len2 = vx * vx + vy * vy;
    float t = len2 > 1e-6f ? std::max(0.0f, std::min(1.0f, (wx * vx + wy * vy) / len2)) : 0.0f;
    float dx = px - (ax + t * vx), dy = py - (ay + t * vy);
    return std::sqrt(dx * dx + dy * dy);
}

// Evaluates normalized icon shape in [-1, 1] x [-1, 1]
static bool evalIconSample(IconId id, float x, float y) {
    switch (id) {
        case ICON_STAR: {
            float vx[10], vy[10];
            for (int k = 0; k < 10; k++) {
                float ang = -1.5707963f + k * 0.6283185f;
                float rad = (k % 2 == 0) ? 0.92f : 0.39f;
                vx[k] = std::cos(ang) * rad;
                vy[k] = std::sin(ang) * rad + 0.04f;
            }
            bool inside = false;
            for (int a = 0, b = 9; a < 10; b = a++) {
                if (((vy[a] > y) != (vy[b] > y)) &&
                    (x < (vx[b] - vx[a]) * (y - vy[a]) / (vy[b] - vy[a]) + vx[a]))
                    inside = !inside;
            }
            return inside;
        }
        case ICON_HEART_FILL: {
            float hx = x * 1.18f;
            float hy = 0.14f - y * 1.18f;
            float a = hx * hx + hy * hy - 1.0f;
            return (a * a * a - hx * hx * hy * hy * hy) <= 0.0f;
        }
        case ICON_HEART_LINE: {
            float hx = x * 1.18f, hy = 0.14f - y * 1.18f;
            float a = hx * hx + hy * hy - 1.0f;
            bool outer = (a * a * a - hx * hx * hy * hy * hy) <= 0.0f;
            if (!outer) return false;
            float hx2 = x * 1.54f, hy2 = 0.15f - y * 1.54f;
            float a2 = hx2 * hx2 + hy2 * hy2 - 1.0f;
            bool inner = (a2 * a2 * a2 - hx2 * hx2 * hy2 * hy2 * hy2) <= 0.0f;
            return !inner;
        }
        case ICON_SEARCH: {
            float d = std::sqrt((x + 0.16f) * (x + 0.16f) + (y + 0.16f) * (y + 0.16f));
            bool ring = (d <= 0.62f && d >= 0.42f);
            bool handle = segDist(x, y, 0.28f, 0.28f, 0.82f, 0.82f) <= 0.12f;
            return ring || handle;
        }
        case ICON_DOWNLOAD: {
            bool shaft = segDist(x, y, 0.0f, -0.78f, 0.0f, 0.26f) <= 0.11f;
            bool arrowL = segDist(x, y, -0.42f, -0.14f, 0.0f, 0.30f) <= 0.11f;
            bool arrowR = segDist(x, y, 0.42f, -0.14f, 0.0f, 0.30f) <= 0.11f;
            bool trayB = segDist(x, y, -0.68f, 0.72f, 0.68f, 0.72f) <= 0.10f;
            bool trayL = segDist(x, y, -0.68f, 0.38f, -0.68f, 0.72f) <= 0.10f;
            bool trayR = segDist(x, y, 0.68f, 0.38f, 0.68f, 0.72f) <= 0.10f;
            return shaft || arrowL || arrowR || trayB || trayL || trayR;
        }
        case ICON_TAG: {
            // Crisp price/release tag rotated 45 deg
            float u = (x + y) * 0.7071f;
            float v = (y - x) * 0.7071f;
            bool body = (u >= -0.35f && u <= 0.78f && std::fabs(v) <= 0.46f);
            bool tip = (u >= -0.82f && u < -0.35f && std::fabs(v) <= (u + 0.82f));
            float hd = std::sqrt((x + 0.34f) * (x + 0.34f) + (y + 0.34f) * (y + 0.34f));
            return (body || tip) && hd > 0.15f;
        }
        case ICON_CHECK: {
            bool s1 = segDist(x, y, -0.62f, 0.04f, -0.16f, 0.52f) <= 0.14f;
            bool s2 = segDist(x, y, -0.16f, 0.52f, 0.68f, -0.46f) <= 0.14f;
            return s1 || s2;
        }
        case ICON_REFRESH: {
            float d = std::sqrt(x * x + y * y);
            float ang = std::atan2(y, x);
            bool arc = (d >= 0.48f && d <= 0.70f) && !(ang > -0.85f && ang < 0.15f);
            bool h1 = segDist(x, y, 0.60f, -0.48f, 0.68f, -0.08f) <= 0.10f;
            bool h2 = segDist(x, y, 0.28f, -0.16f, 0.68f, -0.08f) <= 0.10f;
            return arc || h1 || h2;
        }
        case ICON_SETTINGS: {
            float d = std::sqrt(x * x + y * y);
            if (d < 0.28f) return false;
            if (d <= 0.56f) return true;
            if (d <= 0.84f) {
                float ang = std::atan2(y, x);
                float c6 = std::cos(ang * 6.0f);
                return c6 > 0.25f;
            }
            return false;
        }
        case ICON_SORT: {
            bool arrow = segDist(x, y, -0.52f, -0.68f, -0.52f, 0.64f) <= 0.09f ||
                         segDist(x, y, -0.78f, 0.36f, -0.52f, 0.66f) <= 0.09f ||
                         segDist(x, y, -0.26f, 0.36f, -0.52f, 0.66f) <= 0.09f;
            bool b1 = (x >= -0.05f && x <= 0.82f && std::fabs(y + 0.52f) <= 0.10f);
            bool b2 = (x >= -0.05f && x <= 0.56f && std::fabs(y) <= 0.10f);
            bool b3 = (x >= -0.05f && x <= 0.30f && std::fabs(y - 0.52f) <= 0.10f);
            return arrow || b1 || b2 || b3;
        }
        case ICON_FOLDER: {
            bool mainBox = (x >= -0.82f && x <= 0.82f && y >= -0.36f && y <= 0.68f);
            bool tab = (x >= -0.82f && x <= -0.12f && y >= -0.64f && y <= -0.34f);
            return mainBox || tab;
        }
        case ICON_ZIP: {
            bool box = (std::fabs(x) <= 0.74f && std::fabs(y) <= 0.74f);
            if (!box) return false;
            bool inner = (std::fabs(x) <= 0.56f && std::fabs(y) <= 0.56f);
            if (!inner) return true;
            // Zipper teeth down the middle
            if (std::fabs(x) <= 0.16f && y >= -0.50f && y <= 0.32f) {
                int step = (int)std::floor((y + 0.55f) * 6.0f);
                return (step % 2 == 0) ? (x <= 0.02f) : (x >= -0.02f);
            }
            return false;
        }
        case ICON_USER: {
            float hd = std::sqrt(x * x + (y + 0.34f) * (y + 0.34f));
            if (hd <= 0.34f) return true;
            float bd = std::sqrt((x * 0.82f) * (x * 0.82f) + (y - 0.78f) * (y - 0.78f));
            return (y >= 0.14f && y <= 0.78f && bd <= 0.64f);
        }
        case ICON_FORK: {
            float cTopL = std::sqrt((x + 0.42f) * (x + 0.42f) + (y + 0.56f) * (y + 0.56f));
            float cTopR = std::sqrt((x - 0.42f) * (x - 0.42f) + (y + 0.56f) * (y + 0.56f));
            float cBot  = std::sqrt(x * x + (y - 0.60f) * (y - 0.60f));
            bool nodes = (cTopL <= 0.22f && cTopL >= 0.09f) ||
                         (cTopR <= 0.22f && cTopR >= 0.09f) ||
                         (cBot  <= 0.22f && cBot  >= 0.09f);
            bool lines = segDist(x, y, -0.42f, -0.34f, -0.42f, -0.05f) <= 0.08f ||
                         segDist(x, y,  0.42f, -0.34f,  0.42f, -0.05f) <= 0.08f ||
                         segDist(x, y, -0.42f, -0.05f,  0.42f, -0.05f) <= 0.08f ||
                         segDist(x, y,  0.0f,  -0.05f,  0.0f,   0.38f) <= 0.08f;
            return nodes || lines;
        }
        case ICON_GLOBE: {
            float d = std::sqrt(x * x + y * y);
            bool outer = (d <= 0.80f && d >= 0.64f);
            bool eq = (d <= 0.76f && std::fabs(y) <= 0.07f);
            float ed = std::sqrt((x * 1.85f) * (x * 1.85f) + y * y);
            bool mer = (ed <= 0.80f && ed >= 0.62f);
            return outer || eq || mer;
        }
        default:
            return false;
    }
}

static SDL_Texture* getIconTex(SDL_Renderer* ren, IconId id, int size) {
    if (id == ICON_NONE || size <= 0) return nullptr;
    int key = ((int)id << 10) | size;
    auto it = sIconCache.find(key);
    if (it != sIconCache.end()) return it->second;

    SDL_Surface* sf = SDL_CreateRGBSurfaceWithFormat(0, size, size, 32, SDL_PIXELFORMAT_RGBA32);
    if (!sf) return nullptr;
    Uint32* px = (Uint32*)sf->pixels;
    int pitch = sf->pitch / 4;
    float half = size * 0.5f;

    for (int y = 0; y < size; y++) {
        for (int x = 0; x < size; x++) {
            int cov = 0;
            for (int sy = 0; sy < 4; sy++) {
                float ny = ((y + (sy + 0.5f) * 0.25f) - half) / half;
                for (int sx = 0; sx < 4; sx++) {
                    float nx = ((x + (sx + 0.5f) * 0.25f) - half) / half;
                    if (evalIconSample(id, nx, ny)) cov++;
                }
            }
            Uint8 a = (Uint8)((cov * 255 + 8) / 16);
            px[y * pitch + x] = SDL_MapRGBA(sf->format, 255, 255, 255, a);
        }
    }
    SDL_Texture* tex = SDL_CreateTextureFromSurface(ren, sf);
    SDL_FreeSurface(sf);
    if (tex) SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    sIconCache[key] = tex;
    return tex;
}

} // namespace

void uiClearCaches() {
    for (auto& kv : sFillCornerCache) if (kv.second) SDL_DestroyTexture(kv.second);
    for (auto& kv : sStrokeCornerCache) if (kv.second) SDL_DestroyTexture(kv.second);
    for (auto& kv : sIconCache) if (kv.second) SDL_DestroyTexture(kv.second);
    sFillCornerCache.clear();
    sStrokeCornerCache.clear();
    sIconCache.clear();
}

void uiFillRect(SDL_Renderer* ren, int x, int y, int w, int h, SDL_Color c) {
    if (w <= 0 || h <= 0) return;
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect r = {x, y, w, h};
    SDL_RenderFillRect(ren, &r);
}

void uiFillRound(SDL_Renderer* ren, int x, int y, int w, int h, int r, SDL_Color c) {
    if (w <= 0 || h <= 0) return;
    r = std::max(0, std::min(r, std::min(w, h) / 2));
    if (r == 0) { uiFillRect(ren, x, y, w, h, c); return; }

    SDL_Texture* ct = getFillCircleTex(ren, r);
    if (!ct) { uiFillRect(ren, x, y, w, h, c); return; }

    SDL_SetTextureColorMod(ct, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(ct, c.a);

    SDL_Rect sTL = {0, 0, r, r},         dTL = {x, y, r, r};
    SDL_Rect sTR = {r, 0, r, r},         dTR = {x + w - r, y, r, r};
    SDL_Rect sBL = {0, r, r, r},         dBL = {x, y + h - r, r, r};
    SDL_Rect sBR = {r, r, r, r},         dBR = {x + w - r, y + h - r, r, r};
    SDL_RenderCopy(ren, ct, &sTL, &dTL);
    SDL_RenderCopy(ren, ct, &sTR, &dTR);
    SDL_RenderCopy(ren, ct, &sBL, &dBL);
    SDL_RenderCopy(ren, ct, &sBR, &dBR);

    uiFillRect(ren, x + r, y, w - 2 * r, r, c);
    uiFillRect(ren, x, y + r, w, h - 2 * r, c);
    uiFillRect(ren, x + r, y + h - r, w - 2 * r, r, c);
}

void uiStrokeRound(SDL_Renderer* ren, int x, int y, int w, int h, int r, int thick, SDL_Color c) {
    if (w <= 0 || h <= 0 || thick <= 0) return;
    r = std::max(thick, std::min(r, std::min(w, h) / 2));
    SDL_Texture* ct = getStrokeCircleTex(ren, r, thick);
    if (!ct) return;

    SDL_SetTextureColorMod(ct, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(ct, c.a);

    SDL_Rect sTL = {0, 0, r, r}, dTL = {x, y, r, r};
    SDL_Rect sTR = {r, 0, r, r}, dTR = {x + w - r, y, r, r};
    SDL_Rect sBL = {0, r, r, r}, dBL = {x, y + h - r, r, r};
    SDL_Rect sBR = {r, r, r, r}, dBR = {x + w - r, y + h - r, r, r};
    SDL_RenderCopy(ren, ct, &sTL, &dTL);
    SDL_RenderCopy(ren, ct, &sTR, &dTR);
    SDL_RenderCopy(ren, ct, &sBL, &dBL);
    SDL_RenderCopy(ren, ct, &sBR, &dBR);

    uiFillRect(ren, x + r, y, w - 2 * r, thick, c);
    uiFillRect(ren, x + r, y + h - thick, w - 2 * r, thick, c);
    uiFillRect(ren, x, y + r, thick, h - 2 * r, c);
    uiFillRect(ren, x + w - thick, y + r, thick, h - 2 * r, c);
}

void uiDrawIcon(SDL_Renderer* ren, IconId id, int cx, int cy, int size, SDL_Color c) {
    SDL_Texture* tex = getIconTex(ren, id, size);
    if (!tex) return;
    SDL_SetTextureColorMod(tex, c.r, c.g, c.b);
    SDL_SetTextureAlphaMod(tex, c.a);
    SDL_Rect dst = {cx - size / 2, cy - size / 2, size, size};
    SDL_RenderCopy(ren, tex, nullptr, &dst);
}

SDL_Color languageColor(const std::string& lang) {
    if (lang == "C++")        return {243,  75, 125, 255};
    if (lang == "C")          return {168, 185, 204, 255};
    if (lang == "Rust")       return {222, 165, 132, 255};
    if (lang == "Python")     return { 75, 139, 190, 255};
    if (lang == "C#")         return { 46, 180,  46, 255};
    if (lang == "JavaScript") return {241, 224,  90, 255};
    if (lang == "TypeScript") return { 49, 120, 198, 255};
    if (lang == "Lua")        return { 85, 140, 255, 255};
    if (lang == "Go")         return {  0, 173, 216, 255};
    if (lang == "Shell")      return {137, 224,  81, 255};
    if (lang == "Makefile")   return {108, 198,  68, 255};
    if (lang == "Java")       return {205, 133,  42, 255};
    if (lang == "Kotlin")     return {169, 123, 255, 255};
    if (lang == "Swift")      return {240,  81,  56, 255};
    if (lang == "Zig")        return {236, 145,  92, 255};
    if (lang == "HTML")       return {227,  76,  38, 255};
    return curTheme().accent;
}

std::string sanitizeUtf8(const std::string& input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0, n = input.size();
    bool prevSpace = false;

    while (i < n) {
        unsigned char c0 = (unsigned char)input[i];
        if (c0 < 0x80) {
            if (c0 == '\r') { i++; continue; }
            out.push_back((char)c0);
            prevSpace = (c0 == ' ');
            i++;
            continue;
        }

        uint32_t cp = 0;
        size_t len = 1;
        if ((c0 & 0xE0) == 0xC0 && i + 1 < n) {
            cp = ((c0 & 0x1F) << 6) | ((unsigned char)input[i + 1] & 0x3F);
            len = 2;
        } else if ((c0 & 0xF0) == 0xE0 && i + 2 < n) {
            cp = ((c0 & 0x0F) << 12) | (((unsigned char)input[i + 1] & 0x3F) << 6) | ((unsigned char)input[i + 2] & 0x3F);
            len = 3;
        } else if ((c0 & 0xF8) == 0xF0 && i + 3 < n) {
            cp = ((c0 & 0x07) << 18) | (((unsigned char)input[i + 1] & 0x3F) << 12) |
                 (((unsigned char)input[i + 2] & 0x3F) << 6) | ((unsigned char)input[i + 3] & 0x3F);
            len = 4;
        } else {
            i++;
            continue;
        }

        // Strip emoji blocks, variation selectors, ZWJ, dingbats & private use glyphs missing from Standard font
        bool drop = false;
        if (cp >= 0x1F000 && cp <= 0x1FAFF) drop = true;
        else if (cp >= 0xFE00 && cp <= 0xFE0F) drop = true; // Variation selectors
        else if (cp == 0x200D || cp == 0x200B || cp == 0xFEFF) drop = true;
        else if (cp >= 0x2600 && cp <= 0x27BF) drop = true; // Misc symbols & dingbats
        else if (cp >= 0x2300 && cp <= 0x23FF) drop = true; // Misc technical emojis (watches, keyboards)
        else if (cp >= 0x2B00 && cp <= 0x2BFF) drop = true; // Stars/squares emojis (⭐ U+2B50)
        else if (cp >= 0xE000 && cp <= 0xF8FF) drop = true; // Private use area (NerdFont icons -> tofu)
        else if (cp >= 0xE0000) drop = true;

        if (drop) {
            i += len;
            // Avoid leaving double spaces after removed leading emoji
            if (prevSpace && i < n && input[i] == ' ') i++;
            continue;
        }

        out.append(input, i, len);
        prevSpace = false;
        i += len;
    }
    return out;
}
