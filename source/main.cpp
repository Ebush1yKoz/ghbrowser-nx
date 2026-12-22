#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <map>
#include <set>
#include <dirent.h>
#include <cstring>
#include <algorithm>
#include <memory>
#include <atomic>
#include <cctype>
#include <SDL2/SDL_image.h>
#include <cmath>
#include <switch.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
#include <sstream>
#include <functional>
#include <cstdio>
#include <sys/stat.h>

using json = nlohmann::json;

struct Repo { std::string name, desc, updated, url; int stars; };
struct Asset { std::string name, url; long long size; };
struct Release { std::string tag, name, date, body; std::vector<Asset> assets; };

static std::string S(const json& j, const char* k) {
    if (j.is_object() && j.contains(k) && j[k].is_string()) return j[k].get<std::string>();
    return "";
}

static std::string cut(const std::string& s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (((unsigned char)s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n) + "...";
}

static std::string day(const std::string& iso) { return iso.size() >= 10 ? iso.substr(0, 10) : iso; }

static int gLang = 0;  // 0 = ru, 1 = en
static std::string T(const char* ru, const char* en) { return gLang == 0 ? std::string(ru) : std::string(en); }

static std::vector<Repo> gFavs;
static std::set<std::string> gFavFresh;
static std::vector<std::string> gHistory;
static void addHistory(const std::string& q) {
    if (q.empty()) return;
    gHistory.erase(std::remove(gHistory.begin(), gHistory.end(), q), gHistory.end());
    gHistory.insert(gHistory.begin(), q);
    if (gHistory.size() > 20) gHistory.resize(20);
}

#define APP_VERSION_STR "0.10.8"
static bool gQuitRequest = false;

static bool isFavName(const std::string& n) {
    for (auto& r : gFavs) if (r.name == n) return true;
    return false;
}

struct Settings { std::string dir = "sdmc:/switch"; };
static Settings gSet;
static const char* SETTINGS_FILE = "sdmc:/switch/ghbrowser/settings.json";

static void mkdirs(const std::string& path) {
    size_t start = path.find(":/");
    start = start == std::string::npos ? 0 : start + 2;
    for (size_t i = start; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            std::string sub = path.substr(0, i);
            if (!sub.empty()) mkdir(sub.c_str(), 0777);
        }
    }
}

static std::string joinPath(const std::string& a, const std::string& b) {
    if (!a.empty() && a.back() == '/') return a + b;
    return a + "/" + b;
}

static bool saveSettings() {
    mkdirs("sdmc:/switch/ghbrowser");
    json j;
    j["language"] = gLang == 0 ? "ru" : "en";
    j["download_dir"] = gSet.dir;
    j["history"] = gHistory;
    json fa = json::array();
    for (auto& r : gFavs) {
        json o;
        o["name"] = r.name; o["desc"] = r.desc; o["updated"] = r.updated; o["url"] = r.url; o["stars"] = r.stars;
        fa.push_back(o);
    }
    j["favorites"] = fa;
    FILE* f = fopen(SETTINGS_FILE, "w");
    if (!f) return false;
    std::string d = j.dump(2);
    size_t n = fwrite(d.data(), 1, d.size(), f);
    fclose(f);
    return n == d.size();
}

static bool loadSettings() {
    FILE* f = fopen(SETTINGS_FILE, "r");
    if (!f) return false;
    std::string d;
    char buf[1024];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) d.append(buf, n);
    fclose(f);
    json j = json::parse(d, nullptr, false);
    if (j.is_discarded() || !j.is_object()) return false;
    std::string l = S(j, "language");
    if (l == "ru") gLang = 0;
    else if (l == "en") gLang = 1;
    std::string dir = S(j, "download_dir");
    if (!dir.empty()) gSet.dir = dir;
    if (j.contains("favorites") && j["favorites"].is_array()) {
        gFavs.clear();
        for (auto& o : j["favorites"]) {
            Repo r;
            r.name = S(o, "name"); r.desc = S(o, "desc"); r.updated = S(o, "updated"); r.url = S(o, "url");
            r.stars = (o.contains("stars") && o["stars"].is_number()) ? o["stars"].get<int>() : 0;
            if (!r.name.empty()) gFavs.push_back(r);
        }
    }
    if (j.contains("history") && j["history"].is_array()) {
        gHistory.clear();
        for (auto& h : j["history"]) {
            if (h.is_string() && gHistory.size() < 20) {
                std::string v = h.get<std::string>();
                if (!v.empty()) gHistory.push_back(v);
            }
        }
    }
    return true;
}

static std::string gQuery;
static int gSort = 0;  // 0 = updated, 1 = best match, 2 = stars
static std::string searchUrl(int page) {
    std::string q = "Nintendo Switch";
    if (!gQuery.empty()) q += " " + gQuery;
    CURL* c = curl_easy_init();
    char* e = c ? curl_easy_escape(c, q.c_str(), 0) : nullptr;
    std::string enc = e ? e : "nintendo%20switch";
    if (e) curl_free(e);
    if (c) curl_easy_cleanup(c);
    std::string sortPart = gSort == 0 ? "&sort=updated&order=desc" : (gSort == 2 ? "&sort=stars&order=desc" : "");
    return "https://api.github.com/search/repositories?q=" + enc + sortPart + "&per_page=50&page=" + std::to_string(page);
}

static bool askText(const std::string& header, const std::string& initial, std::string& out) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header.c_str());
    swkbdConfigSetGuideText(&kbd, header.c_str());
    swkbdConfigSetInitialText(&kbd, initial.c_str());
    swkbdConfigSetStringLenMax(&kbd, 60);
    char buf[256] = {0};
    Result rc = swkbdShow(&kbd, buf, sizeof(buf));
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return false;
    out = buf;
    return true;
}

static bool timeOk = false;
static long long daysFromCivil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097LL + (long long)doe - 719468;
}
static int currentYear() {
    if (timeOk) {
        u64 ts = 0;
        TimeCalendarTime cal;
        TimeCalendarAdditionalInfo info;
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &ts)) && R_SUCCEEDED(timeToCalendarTimeWithMyRule(ts, &cal, &info)))
            return (int)cal.year;
    }
    const char* d = __DATE__;
    return atoi(d + 7);
}
static std::string fmtTime(const std::string& iso) {
    int Y, M, D, h, mi, sec;
    if (iso.size() < 19 || sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &sec) != 6) return day(iso);
    char b[40];
    if (timeOk) {
        u64 ts = (u64)(daysFromCivil(Y, (unsigned)M, (unsigned)D) * 86400LL + h * 3600 + mi * 60 + sec);
        TimeCalendarTime cal;
        TimeCalendarAdditionalInfo info;
        if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(ts, &cal, &info))) {
            snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d", (int)cal.year, (int)cal.month, (int)cal.day, (int)cal.hour, (int)cal.minute);
            return b;
        }
    }
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d UTC", Y, M, D, h, mi);
    return b;
}

static std::string minIso(const std::string& iso) {
    if (iso.size() < 16) return iso;
    return iso.substr(0, 16) + ":00Z";
}

static std::string mb(long long b) {
    char t[32];
    snprintf(t, sizeof(t), "%.2f MB", b / 1048576.0);
    return t;
}

// ---------- log ----------
static void logLine(const char* s) {
    FILE* f = fopen("sdmc:/ghbrowser_log.txt", "a");
    if (f) { fprintf(f, "%s\n", s); fclose(f); }
}

// ---------- SDL basics ----------
static const int SW = 1280, SH = 720;
static const int VIEW_TOP = 85, VIEW_BOT = 641, X0 = 40, CW = 1176, BTN_H = 46;
static const SDL_Color WHITE = {255, 255, 255, 255};
static const SDL_Color GRAY = {170, 170, 170, 255};
static const SDL_Color ACCENT = {110, 200, 255, 255};
static const SDL_Color LINK = {88, 166, 255, 255};

static SDL_Window* win = nullptr;
static SDL_Renderer* ren = nullptr;
static PadState pad;
static PlFontData fontData;
static std::map<int, TTF_Font*> fonts;

static TTF_Font* getFont(int size, int style) {
    int key = size * 4 + style;
    auto it = fonts.find(key);
    if (it != fonts.end()) return it->second;
    TTF_Font* f = nullptr;
    if (fontData.address) f = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, (int)fontData.size), 0, size);
    if (f) TTF_SetFontStyle(f, style ? TTF_STYLE_BOLD : TTF_STYLE_NORMAL);
    fonts[key] = f;
    return f;
}

struct Tex { SDL_Texture* t; int w, h; };
static std::map<std::string, Tex> texCache;
static long long texBytes = 0;

static void clearTexCache() {
    for (auto& kv : texCache) if (kv.second.t) SDL_DestroyTexture(kv.second.t);
    texCache.clear();
    texBytes = 0;
}

static Tex getText(const std::string& s, int size, SDL_Color c, int wrap = 0, int style = 0) {
    if (s.empty()) return {nullptr, 0, size + 4};
    char kb[64];
    snprintf(kb, sizeof(kb), "%d|%d|%d|%02x%02x%02x|", size, wrap, style, c.r, c.g, c.b);
    std::string key = std::string(kb) + s;
    auto it = texCache.find(key);
    if (it != texCache.end()) return it->second;
    if (texCache.size() > 500 || texBytes > 40LL * 1024 * 1024) clearTexCache();
    TTF_Font* f = getFont(size, style);
    SDL_Surface* sf = nullptr;
    if (f) sf = wrap > 0 ? TTF_RenderUTF8_Blended_Wrapped(f, s.c_str(), c, wrap) : TTF_RenderUTF8_Blended(f, s.c_str(), c);
    Tex t = {nullptr, 0, size + 4};
    if (sf) {
        t.w = sf->w;
        t.h = sf->h;
        t.t = SDL_CreateTextureFromSurface(ren, sf);
        texBytes += (long long)sf->w * sf->h * 4;
        SDL_FreeSurface(sf);
    }
    texCache[key] = t;
    return t;
}

static int drawText(const std::string& s, int size, SDL_Color c, int x, int y, int wrap = 0, int style = 0) {
    Tex t = getText(s, size, c, wrap, style);
    if (t.t) { SDL_Rect r = {x, y, t.w, t.h}; SDL_RenderCopy(ren, t.t, nullptr, &r); }
    return t.h;
}

static void drawRect(int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect r = {x, y, w, h};
    SDL_RenderFillRect(ren, &r);
}

static void fillRound(int x, int y, int w, int h, int r, SDL_Color c) {
    r = std::max(0, std::min(r, std::min(w, h) / 2));
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    for (int i = 0; i < r; i++) {
        float dy = r - i - 0.5f;
        float dx = sqrtf((float)(r * r) - dy * dy);
        float xl = r - dx;
        int xi = (int)ceilf(xl);
        float cov = xi - xl;
        int rows[2] = {y + i, y + h - 1 - i};
        for (int k = 0; k < 2; k++) {
            SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
            SDL_Rect span = {x + xi, rows[k], w - 2 * xi, 1};
            SDL_RenderFillRect(ren, &span);
            if (cov > 0.02f) {
                SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, (Uint8)(c.a * cov));
                SDL_Rect l = {x + xi - 1, rows[k], 1, 1};
                SDL_Rect rr = {x + w - xi, rows[k], 1, 1};
                SDL_RenderFillRect(ren, &l);
                SDL_RenderFillRect(ren, &rr);
            }
        }
    }
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect mid = {x, y + r, w, h - 2 * r};
    SDL_RenderFillRect(ren, &mid);
}

static void drawHeart(int cx, int cy, int sz, SDL_Color c) {
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    for (int py = -sz; py <= sz; py++) {
        for (int px = -sz; px <= sz; px++) {
            int cov = 0;
            for (int sy = 0; sy < 2; sy++) for (int sx = 0; sx < 2; sx++) {
                float x = (px + 0.25f + 0.5f * sx) / sz * 1.2f;
                float y = 0.12f - (py + 0.25f + 0.5f * sy) / sz * 1.2f;
                float a = x * x + y * y - 1.0f;
                if (a * a * a - x * x * y * y * y <= 0) cov++;
            }
            if (cov) {
                SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, (Uint8)(c.a * cov / 4));
                SDL_RenderDrawPoint(ren, cx + px, cy + py);
            }
        }
    }
}

static void drawStar(int cx, int cy, int r, SDL_Color c) {
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    float vx[10], vy[10];
    for (int k = 0; k < 10; k++) {
        float ang = -1.5707963f + k * 0.6283185f;
        float rr = (k % 2 == 0) ? (float)r : r * 0.42f;
        vx[k] = cosf(ang) * rr;
        vy[k] = sinf(ang) * rr;
    }
    for (int py = -r - 1; py <= r + 1; py++) {
        for (int px = -r - 1; px <= r + 1; px++) {
            int cov = 0;
            for (int sy = 0; sy < 2; sy++) for (int sx = 0; sx < 2; sx++) {
                float x = px + 0.25f + 0.5f * sx, y = py + 0.25f + 0.5f * sy;
                bool in = false;
                for (int a = 0, b = 9; a < 10; b = a++) {
                    if (((vy[a] > y) != (vy[b] > y)) && (x < (vx[b] - vx[a]) * (y - vy[a]) / (vy[b] - vy[a]) + vx[a])) in = !in;
                }
                if (in) cov++;
            }
            if (cov) {
                SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, (Uint8)(c.a * cov / 4));
                SDL_RenderDrawPoint(ren, cx + px, cy + py);
            }
        }
    }
}

static void drawHintIcon(int id, int cx, int cy, SDL_Color c) {
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    auto px = [&](int x, int y) { SDL_RenderDrawPoint(ren, cx + x, cy + y); };
    if (id == 3) {
        for (int y = -10; y <= 10; y++) for (int x = -10; x <= 10; x++) {
            float d = sqrtf((float)((x + 2) * (x + 2) + (y + 2) * (y + 2)));
            if (d <= 7.0f && d >= 4.6f) px(x, y);
        }
        for (int k = 0; k < 8; k++) { px(3 + k, 3 + k); px(4 + k, 3 + k); px(3 + k, 4 + k); }
    } else if (id == 4) {
        for (int y = -12; y <= 12; y++) for (int x = -12; x <= 12; x++) {
            float dh = sqrtf((float)((x - 5) * (x - 5) + (y + 5) * (y + 5)));
            float u = ((x - 5) - (y + 5)) * 0.7071f, v = ((x - 5) + (y + 5)) * 0.7071f;
            bool head = dh <= 6.4f && !(u > 1.0f && fabsf(v) < 2.4f);
            float lt = ((x + 8) - (y - 8)) * 0.7071f, ld = ((x + 8) + (y - 8)) * 0.7071f;
            bool handle = fabsf(ld) <= 1.9f && lt >= 0.0f && lt <= 14.0f;
            if (head || handle) px(x, y);
        }
    } else if (id == 5) {
        for (int d = -1; d <= 0; d++) {
            for (int y = -9; y <= 7; y++) px(-8 + d, y);
            for (int k = 0; k <= 5; k++) { px(-8 + d - k, 2 + k); px(-8 + d + k, 2 + k); }
        }
        int widths[3] = {16, 11, 6};
        for (int r = 0; r < 3; r++) for (int dy = 0; dy < 3; dy++) for (int x = 0; x < widths[r]; x++) px(-2 + x, -8 + r * 7 + dy);
    } else if (id == 6) {
        for (int d = -1; d <= 1; d++) {
            for (int y = -10; y <= 2; y++) px(d, y);
            for (int k = 0; k <= 7; k++) { px(d - k, -5 + k); px(d + k, -5 + k); }
        }
        for (int x = -10; x <= 10; x++) for (int dy = 0; dy < 3; dy++) px(x, 7 + dy);
    } else if (id == 7) {
        for (int y = -11; y <= 11; y++) for (int x = -11; x <= 11; x++) {
            float d = sqrtf((float)(x * x + y * y));
            float th = atan2f((float)y, (float)x);
            if (d >= 5.4f && d <= 8.0f && !(th >= -1.15f && th <= -0.1f)) px(x, y);
        }
        for (int row = 0; row <= 5; row++) for (int x = 4 + row / 2; x <= 11 - row / 2; x++) px(x, -1 - row);
    }
}

static std::string fit(const std::string& s, int size, int maxW, int style = 0) {
    TTF_Font* f = getFont(size, style);
    if (!f) return s;
    std::string t = s;
    if (t.size() > 200) t = cut(t, 200);
    int w = 0;
    TTF_SizeUTF8(f, t.c_str(), &w, nullptr);
    if (w <= maxW) return t;
    while (t.size() > 1) {
        size_t n = t.size() - 1;
        while (n > 0 && (((unsigned char)t[n]) & 0xC0) == 0x80) n--;
        t = t.substr(0, n);
        std::string tt = t + "...";
        TTF_SizeUTF8(f, tt.c_str(), &w, nullptr);
        if (w <= maxW) return tt;
    }
    return t;
}

static void drawMessage(const std::string& msg) {
    SDL_SetRenderDrawColor(ren, 45, 45, 45, 255);
    SDL_RenderClear(ren);
    Tex t = getText(msg, 30, WHITE);
    drawText(msg, 30, WHITE, (SW - t.w) / 2, (SH - t.h) / 2);
    SDL_RenderPresent(ren);
}

static void drawProgress(const std::string& name, curl_off_t dn, curl_off_t dt) {
    SDL_SetRenderDrawColor(ren, 45, 45, 45, 255);
    SDL_RenderClear(ren);
    drawText(T("Скачивание", "Downloading"), 30, WHITE, 60, 200);
    drawText(fit(name, 22, 1100), 22, ACCENT, 60, 260);
    drawRect(60, 330, 1160, 36, {80, 80, 80, 255});
    double frac = dt > 0 ? (double)dn / (double)dt : 0.0;
    drawRect(60, 330, (int)(1160 * frac), 36, {60, 160, 255, 255});
    char b[96];
    if (dt > 0) snprintf(b, sizeof(b), "%d%%   %.2f / %.2f MB", (int)(frac * 100), dn / 1048576.0, dt / 1048576.0);
    else snprintf(b, sizeof(b), "%.2f MB", dn / 1048576.0);
    drawText(b, 22, WHITE, 60, 385);
    drawText(T("B: отмена", "B: cancel"), 20, GRAY, 60, 440);
    SDL_RenderPresent(ren);
}

struct DlCtx { std::string name; };

static int xfer(void* p, curl_off_t dt, curl_off_t dn, curl_off_t, curl_off_t) {
    static Uint32 last = 0;
    padUpdate(&pad);
    if (padGetButtonsDown(&pad) & HidNpadButton_B) return 1;
    Uint32 now = SDL_GetTicks();
    if (now - last < 120) return 0;
    last = now;
    drawProgress(((DlCtx*)p)->name, dn, dt);
    return 0;
}

// ---------- network ----------
static size_t wcb(char* p, size_t s, size_t n, void* u) {
    ((std::string*)u)->append(p, s * n);
    return s * n;
}

static void setupCurl(CURL* c) {
    curl_easy_setopt(c, CURLOPT_USERAGENT, "switch-gh-browser/0.2");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_DNS_CACHE_TIMEOUT, -1L);
}

static bool httpGet(const std::string& url, std::string& out, std::string& err,
                    const char* accept = "Accept: application/vnd.github+json") {
    for (int attempt = 1; attempt <= 4; attempt++) {
        out.clear();
        CURL* c = curl_easy_init();
        if (!c) { err = "curl init"; return false; }
        curl_slist* h = curl_slist_append(nullptr, accept);
        setupCurl(c);
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, wcb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
        CURLcode rc = curl_easy_perform(c);
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(h);
        curl_easy_cleanup(c);
        if (rc == CURLE_OK && code == 200) return true;
        if (rc == CURLE_OK) { err = "HTTP " + std::to_string(code); return false; }
        err = curl_easy_strerror(rc);
        svcSleepThread(1500000000LL);
    }
    return false;
}

// ---------- binary fetch + image loader ----------
struct BinCtx { std::vector<unsigned char>* out; std::atomic<bool>* cancel; };

static size_t bcb(char* p, size_t s, size_t n, void* u) {
    BinCtx* c = (BinCtx*)u;
    size_t t = s * n;
    if (c->out->size() + t > 4u * 1024 * 1024) return 0;
    c->out->insert(c->out->end(), (unsigned char*)p, (unsigned char*)p + t);
    return t;
}
static int bprog(void* u, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    BinCtx* c = (BinCtx*)u;
    return (c->cancel && c->cancel->load()) ? 1 : 0;
}
static bool fetchBinary(const std::string& url, std::vector<unsigned char>& out, std::atomic<bool>* cancel) {
    CURL* c = curl_easy_init();
    if (!c) return false;
    BinCtx ctx = {&out, cancel};
    setupCurl(c);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, bcb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 25L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, bprog);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    return rc == CURLE_OK && code == 200;
}

struct ImgSlot {
    std::string url;
    std::vector<unsigned char> data;
    std::atomic<int> state{0};   // 0 wait, 1 loading, 2 data ready, 3 failed, 4 texture ready
    SDL_Texture* tex = nullptr;
    int w = 0, h = 0;
};

struct ImgLoader {
    std::vector<std::unique_ptr<ImgSlot>> slots;
    std::atomic<bool> cancel{false};
    Thread th;
    bool started = false;

    static void entry(void* a) { ((ImgLoader*)a)->run(); }
    void run() {
        for (auto& s : slots) {
            if (cancel.load()) break;
            s->state = 1;
            std::vector<unsigned char> d;
            if (fetchBinary(s->url, d, &cancel) && !d.empty()) { s->data.swap(d); s->state = 2; }
            else s->state = 3;
        }
    }
    void start() {
        if (slots.empty()) return;
        if (R_SUCCEEDED(threadCreate(&th, entry, this, NULL, 0x80000, 0x2C, -2))) {
            if (R_SUCCEEDED(threadStart(&th))) started = true;
            else threadClose(&th);
        }
    }
    ~ImgLoader() {
        cancel = true;
        if (started) { threadWaitForExit(&th); threadClose(&th); }
        for (auto& s : slots) if (s->tex) SDL_DestroyTexture(s->tex);
    }
};

static bool downloadToPath(const std::string& url, const std::string& path, std::string& err, DlCtx* ctx) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { err = T("не удалось открыть файл ", "cannot open file ") + path; return false; }
    static char buf[256 * 1024];
    setvbuf(f, buf, _IOFBF, sizeof(buf));
    CURL* c = curl_easy_init();
    setupCurl(c);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, ctx);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    fclose(f);
    if (rc == CURLE_ABORTED_BY_CALLBACK) { err = T("отменено", "cancelled"); remove(path.c_str()); return false; }
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); remove(path.c_str()); return false; }
    if (code != 200) { err = "HTTP " + std::to_string(code); remove(path.c_str()); return false; }
    return true;
}

static bool downloadFile(const std::string& url, const std::string& fname, std::string& err, DlCtx* ctx) {
    mkdirs(gSet.dir);
    return downloadToPath(url, joinPath(gSet.dir, fname), err, ctx);
}

// ---------- markdown -> plain text ----------
static std::string stripInline(const std::string& line) {
    std::string r;
    size_t i = 0, n = line.size();
    while (i < n) {
        unsigned char c = line[i];
        if (c >= 0xF0) { i += 4; continue; }
        if (c == '<') {
            size_t e = line.find('>', i);
            if (e != std::string::npos && e - i < 300) { i = e + 1; continue; }
        }
        if (c == '!' && i + 1 < n && line[i + 1] == '[') {
            size_t cb = line.find("](", i);
            size_t pe = cb == std::string::npos ? cb : line.find(')', cb);
            if (pe != std::string::npos) { i = pe + 1; continue; }
        }
        if (c == '[') {
            size_t cb = line.find("](", i);
            size_t pe = cb == std::string::npos ? cb : line.find(')', cb);
            if (pe != std::string::npos) { r += line.substr(i + 1, cb - i - 1); i = pe + 1; continue; }
        }
        if (c == '*' || c == '`') { i++; continue; }
        r += (char)c;
        i++;
    }
    return r;
}

static std::string cleanMarkdown(const std::string& in) {
    std::istringstream ss(in);
    std::string line, out;
    int blank = 1;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("[![") != std::string::npos) continue;
        if (line.rfind("```", 0) == 0) continue;
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) { if (!blank) out += "\n"; blank = 1; continue; }
        line = line.substr(a);
        if (line.find_first_not_of("-=_ ") == std::string::npos) continue;
        size_t h = 0;
        while (h < line.size() && line[h] == '#') h++;
        if (h > 0) line = line.substr(h);
        a = line.find_first_not_of(" ");
        if (a != std::string::npos) line = line.substr(a);
        if (line.size() > 2 && (line[0] == '-' || line[0] == '*') && line[1] == ' ') line = "\xE2\x80\xA2 " + line.substr(2);
        line = stripInline(line);
        if (line.find_first_not_of(" \t") == std::string::npos) continue;
        out += line + "\n";
        blank = 0;
    }
    return out;
}

static std::vector<std::string> chunks(const std::string& text, size_t maxLen, size_t maxCount) {
    std::vector<std::string> res;
    std::istringstream ss(text);
    std::string line, cur;
    while (std::getline(ss, line)) {
        if (!cur.empty() && cur.size() + line.size() > maxLen) { res.push_back(cur); cur.clear(); if (res.size() >= maxCount) return res; }
        while (line.size() > maxLen) {
            size_t n = maxLen;
            while (n > 0 && (((unsigned char)line[n]) & 0xC0) == 0x80) n--;
            res.push_back(line.substr(0, n));
            line = line.substr(n);
            if (res.size() >= maxCount) return res;
        }
        if (!cur.empty()) cur += "\n";
        cur += line;
    }
    if (!cur.empty() && res.size() < maxCount) res.push_back(cur);
    return res;
}

// ---------- GitHub data ----------
static bool loadRepos(std::vector<Repo>& repos, std::string& err, int page = 1) {
    std::string body;
    if (!httpGet(searchUrl(page), body, err)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.contains("items") || !j["items"].is_array()) { err = "bad JSON"; return false; }
    for (auto& it : j["items"]) {
        Repo r;
        r.name = S(it, "full_name");
        r.desc = S(it, "description");
        r.updated = S(it, "pushed_at");
        r.url = S(it, "html_url");
        r.stars = (it.contains("stargazers_count") && it["stargazers_count"].is_number()) ? it["stargazers_count"].get<int>() : 0;
        repos.push_back(r);
    }
    if (gSort == 0) std::stable_sort(repos.begin(), repos.end(), [](const Repo& a, const Repo& b) { return a.updated > b.updated; });
    return true;
}

static bool loadReleases(const std::string& full, std::vector<Release>& rels, std::string& err) {
    std::string body;
    if (!httpGet("https://api.github.com/repos/" + full + "/releases?per_page=30", body, err)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_array()) { err = "bad JSON"; return false; }
    for (auto& it : j) {
        Release r;
        r.tag = S(it, "tag_name");
        r.name = S(it, "name");
        r.date = S(it, "published_at");
        r.body = S(it, "body");
        if (it.contains("assets") && it["assets"].is_array()) {
            for (auto& a : it["assets"]) {
                Asset as;
                as.name = S(a, "name");
                as.url = S(a, "browser_download_url");
                as.size = (a.contains("size") && a["size"].is_number()) ? a["size"].get<long long>() : 0;
                if (!as.url.empty()) r.assets.push_back(as);
            }
        }
        rels.push_back(r);
    }
    return true;
}

// ---------- pages ----------
enum Kind { K_TEXT, K_BUTTON, K_RULE, K_IMAGE };
struct Item {
    Kind kind = K_TEXT;
    std::string text, right;
    int size = 20;
    SDL_Color col = {255, 255, 255, 255};
    int gap = 10;
    int indent = 0;
    bool bold = false, code = false, bar = false, underline = false, field = false;
    ImgSlot* img = nullptr;
    std::function<void()> action;
    std::function<void()> yAction;
    std::string favName;
    bool mark = false;
    int stars = -1;
    int y = 0, h = 0;
};
struct Page {
    std::string title;
    std::vector<Item> items;
    int scroll = 0, focus = -1, contentH = 0;
    std::function<void()> yAction;
    std::shared_ptr<ImgLoader> loader;
    std::function<bool(struct Page&)> loadMore;
    std::function<std::string()> titleFn;
    std::string bottomNote;
    int favMode = 0;
    bool hasRepo = false;
    Repo repo;
};

static std::vector<Page*> stackPages;
static std::string toastText;
static Uint32 toastUntil = 0;
static SDL_Rect yPill = {0, 0, 0, 0};
static SDL_Rect xHint = {0, 0, 0, 0};
static SDL_Rect minusHint = {0, 0, 0, 0};
static SDL_Rect zrHint = {0, 0, 0, 0};
static SDL_Rect zlHint = {0, 0, 0, 0};
static long long imgBytes = 0;
static void toast(const std::string& s) { toastText = cut(s, 220); toastUntil = SDL_GetTicks() + 4000; }

static Item& pushItem(Page& p, Kind k) {
    p.items.emplace_back();
    p.items.back().kind = k;
    return p.items.back();
}
static void addText(Page& p, const std::string& s, int size = 20, SDL_Color c = WHITE, int gap = 10) {
    Item& it = pushItem(p, K_TEXT);
    it.text = s; it.size = size; it.col = c; it.gap = gap;
}
static Item& addButton(Page& p, const std::string& text, const std::string& right, std::function<void()> act) {
    Item& it = pushItem(p, K_BUTTON);
    it.text = text; it.right = right; it.gap = 8; it.action = act;
    return it;
}

static void clampScroll(Page& p) {
    int mx = std::max(0, p.contentH - (VIEW_BOT - VIEW_TOP));
    p.scroll = std::max(0, std::min(p.scroll, mx));
}

static void computeLayout(Page& p) {
    int y = 0;
    for (auto& it : p.items) {
        it.y = y;
        if (it.kind == K_TEXT) {
            int wrapW = CW - it.indent - (it.code ? 24 : 0) - (it.bar ? 18 : 0);
            Tex t = getText(it.text, it.size, it.col, wrapW, it.bold ? 1 : 0);
            it.h = t.h + it.gap + (it.code ? 16 : 0) + (it.underline ? 12 : 0);
        } else if (it.kind == K_BUTTON) {
            it.h = BTN_H + it.gap;
        } else if (it.kind == K_RULE) {
            it.h = 26;
        } else {
            int st = it.img->state.load();
            it.h = st == 4 ? it.img->h + 14 : (st == 3 ? 0 : 30);
        }
        y += it.h;
    }
    p.contentH = y + 10;
    clampScroll(p);
}

static void layoutPage(Page& p) {
    computeLayout(p);
    p.focus = -1;
    for (size_t i = 0; i < p.items.size(); i++) if (p.items[i].kind == K_BUTTON) { p.focus = (int)i; break; }
    p.scroll = 0;
}

static void pushPage(Page* p) { layoutPage(*p); stackPages.push_back(p); }

static void ensureVisible(Page& p) {
    if (p.focus < 0) return;
    Item& it = p.items[p.focus];
    int vh = VIEW_BOT - VIEW_TOP;
    bool firstBtn = true;
    for (int i = 0; i < p.focus; i++) if (p.items[i].kind == K_BUTTON) firstBtn = false;
    if (firstBtn) p.scroll = 0;
    else {
        int ext = it.y + BTN_H;
        if (p.focus + 1 < (int)p.items.size()) {
            Item& nx = p.items[p.focus + 1];
            if (nx.kind == K_TEXT && nx.h > 0 && nx.h <= 120) ext = nx.y + nx.h - nx.gap;
        }
        if (it.y < p.scroll + 10) p.scroll = it.y - 10;
        else if (ext > p.scroll + vh - 10) p.scroll = ext - vh + 10;
    }
    clampScroll(p);
}

static void moveFocus(Page& p, int dir) {
    bool any = false;
    for (auto& it : p.items) if (it.kind == K_BUTTON) any = true;
    if (!any) { p.scroll += dir * 90; clampScroll(p); return; }
    int i = p.focus + dir;
    while (i >= 0 && i < (int)p.items.size() && p.items[i].kind != K_BUTTON) i += dir;
    if (i >= 0 && i < (int)p.items.size()) { p.focus = i; ensureVisible(p); return; }
    if (dir > 0 && p.loadMore) {
        int old = p.focus;
        if (p.loadMore(p)) {
            int j = old + 1;
            while (j < (int)p.items.size() && p.items[j].kind != K_BUTTON) j++;
            if (j < (int)p.items.size()) { p.focus = j; ensureVisible(p); return; }
        }
    }
    p.scroll += dir * 90;
    clampScroll(p);
}

static void pageMove(Page& p, int dir) {
    int vh = VIEW_BOT - VIEW_TOP;
    int step = vh - 50;
    bool any = false;
    for (auto& it : p.items) if (it.kind == K_BUTTON) any = true;
    int mx = std::max(0, p.contentH - vh);
    if (!any) {
        if (dir > 0 && p.scroll >= mx && p.loadMore) p.loadMore(p);
        p.scroll += dir * step;
        clampScroll(p);
        return;
    }
    auto visibleRange = [&](int& first, int& last) {
        first = -1; last = -1;
        for (int i = 0; i < (int)p.items.size(); i++) {
            if (p.items[i].kind != K_BUTTON) continue;
            int top = p.items[i].y - p.scroll;
            if (top >= -2 && top + BTN_H <= vh + 2) { if (first < 0) first = i; last = i; }
        }
    };
    int first, last;
    visibleRange(first, last);
    if (dir < 0) {
        if (first >= 0 && p.focus != first) { p.focus = first; return; }
        p.scroll -= step;
        clampScroll(p);
        visibleRange(first, last);
        if (first >= 0) p.focus = first;
    } else {
        if (last >= 0 && p.focus != last) { p.focus = last; return; }
        if (p.scroll >= mx && p.loadMore) p.loadMore(p);
        p.scroll += step;
        clampScroll(p);
        visibleRange(first, last);
        if (last >= 0) p.focus = last;
    }
}

static std::function<void()> currentYAction(Page& p) {
    if (p.focus >= 0 && p.items[p.focus].yAction) return p.items[p.focus].yAction;
    return p.yAction;
}

static void pollImages(Page& p) {
    if (!p.loader) return;
    for (auto& it : p.items) {
        if (it.kind != K_IMAGE) continue;
        ImgSlot* s = it.img;
        if (s->state.load() != 2) continue;
        SDL_Surface* sf = nullptr;
        if (imgBytes < 40LL * 1024 * 1024) {
            SDL_RWops* rw = SDL_RWFromConstMem(s->data.data(), (int)s->data.size());
            sf = IMG_Load_RW(rw, 1);
        }
        s->data.clear();
        s->data.shrink_to_fit();
        if (!sf || (long long)sf->w * sf->h > 12000000) {
            if (sf) SDL_FreeSurface(sf);
            s->state = 3;
            computeLayout(p);
            return;
        }
        double sc = std::min(1.0, std::min((double)CW / sf->w, 1400.0 / sf->h));
        int nw = std::max(1, (int)(sf->w * sc)), nh = std::max(1, (int)(sf->h * sc));
        SDL_Surface* use = sf;
        if (nw != sf->w || nh != sf->h) {
            SDL_Surface* dst = SDL_CreateRGBSurfaceWithFormat(0, nw, nh, 32, SDL_PIXELFORMAT_RGBA32);
            if (dst) {
                SDL_SetSurfaceBlendMode(sf, SDL_BLENDMODE_NONE);
                SDL_BlitScaled(sf, nullptr, dst, nullptr);
                use = dst;
            }
        }
        s->tex = SDL_CreateTextureFromSurface(ren, use);
        s->w = use->w;
        s->h = use->h;
        imgBytes += (long long)use->w * use->h * 4;
        if (use != sf) SDL_FreeSurface(use);
        SDL_FreeSurface(sf);
        s->state = s->tex ? 4 : 3;
        computeLayout(p);
        return;
    }
}

static void drawPage(Page& p) {
    SDL_SetRenderDrawColor(ren, 45, 45, 45, 255);
    SDL_RenderClear(ren);

    SDL_Rect clip = {0, VIEW_TOP, SW, VIEW_BOT - VIEW_TOP};
    SDL_Rect wide = {0, VIEW_TOP - 8, SW, VIEW_BOT - VIEW_TOP + 16};
    SDL_RenderSetClipRect(ren, &clip);
    for (size_t i = 0; i < p.items.size(); i++) {
        Item& it = p.items[i];
        int y = VIEW_TOP + it.y - p.scroll;
        if (it.h == 0 || y + it.h < VIEW_TOP || y > VIEW_BOT) continue;
        if (it.kind == K_TEXT && i > 0 && p.items[i - 1].kind == K_BUTTON && y + it.h - it.gap > VIEW_BOT) continue;
        if (it.kind == K_TEXT) {
            int wrapW = CW - it.indent - (it.code ? 24 : 0) - (it.bar ? 18 : 0);
            int style = it.bold ? 1 : 0;
            Tex t = getText(it.text, it.size, it.col, wrapW, style);
            int tx = X0 + it.indent;
            if (it.code) {
                fillRound(tx, y, CW - it.indent, t.h + 16, 8, {26, 26, 26, 255});
                drawText(it.text, it.size, it.col, tx + 12, y + 8, wrapW, style);
            } else if (it.bar) {
                drawRect(tx, y, 4, t.h, {110, 110, 110, 255});
                drawText(it.text, it.size, it.col, tx + 18, y, wrapW, style);
            } else {
                drawText(it.text, it.size, it.col, tx, y, wrapW, style);
            }
            if (it.underline) drawRect(X0, y + t.h + 4, CW, 2, {90, 90, 90, 255});
        } else if (it.kind == K_RULE) {
            drawRect(X0, y + 11, CW, 2, {90, 90, 90, 255});
        } else if (it.kind == K_IMAGE) {
            ImgSlot* s = it.img;
            if (s->state.load() == 4 && s->tex) {
                SDL_Rect r = {X0 + (CW - s->w) / 2, y + 6, s->w, s->h};
                SDL_RenderCopy(ren, s->tex, nullptr, &r);
            } else {
                drawText(T("загрузка изображения...", "loading image..."), 16, GRAY, X0, y + 4);
            }
        } else {
            bool foc = (int)i == p.focus;
            if (foc) {
                SDL_RenderSetClipRect(ren, &wide);
                fillRound(X0 - 4, y - 4, CW + 8, BTN_H + 8, 16, {60, 160, 255, 255});
                SDL_RenderSetClipRect(ren, &clip);
            }
            fillRound(X0, y, CW, BTN_H, 12, foc ? SDL_Color{90, 90, 90, 255} : SDL_Color{70, 70, 70, 255});
            if (it.field) {
                std::string left = "Nintendo Switch + ";
                Tex lt = getText(left, 24, GRAY);
                drawText(left, 24, GRAY, X0 + 20, y + (BTN_H - lt.h) / 2);
                int fx = X0 + 20 + lt.w + 10, fw = X0 + CW - 20 - fx;
                fillRound(fx, y + 7, fw, BTN_H - 14, 9, {150, 150, 150, 255});
                fillRound(fx + 2, y + 9, fw - 4, BTN_H - 18, 7, {30, 30, 30, 255});
                bool empty = it.text.empty();
                std::string val = fit(empty ? T("нажми A и введи текст", "press A and type") : it.text, 24, fw - 24);
                Tex vt = getText(val, 24, empty ? GRAY : WHITE);
                drawText(val, 24, empty ? GRAY : WHITE, fx + 12, y + (BTN_H - vt.h) / 2);
                continue;
            }
            int rw = 0;
            if (!it.right.empty()) {
                Tex t = getText(it.right, 20, ACCENT);
                rw = t.w + 30;
                drawText(it.right, 20, ACCENT, X0 + CW - 20 - t.w, y + (BTN_H - t.h) / 2);
            }
            int lx = X0 + 20, mw = 0;
            if (it.mark) {
                int bs = 28, bx = X0 + 18, by = y + (BTN_H - bs) / 2, cx = bx + bs / 2, cy = by + bs / 2;
                fillRound(bx, by, bs, bs, bs / 2, {60, 200, 90, 255});
                SDL_SetRenderDrawColor(ren, 255, 255, 255, 255);
                for (int d = -1; d <= 0; d++) {
                    SDL_RenderDrawLine(ren, cx + d, cy + 8, cx + d, cy - 7);
                    SDL_RenderDrawLine(ren, cx + d, cy - 8, cx - 7 + d, cy);
                    SDL_RenderDrawLine(ren, cx + d, cy - 8, cx + 7 + d, cy);
                }
                mw = bs + 10;
                lx += mw;
            }
            std::string label = fit(it.text, 24, CW - 40 - rw - mw - (it.stars >= 0 ? 130 : 0));
            Tex t = getText(label, 24, WHITE);
            drawText(label, 24, WHITE, lx, y + (BTN_H - t.h) / 2);
            if (it.stars >= 0) {
                int scx = lx + t.w + 22;
                drawStar(scx, y + BTN_H / 2, 10, {255, 210, 50, 255});
                std::string ns = std::to_string(it.stars);
                Tex nt = getText(ns, 20, {255, 210, 50, 255});
                drawText(ns, 20, {255, 210, 50, 255}, scx + 10 + 8, y + (BTN_H - nt.h) / 2);
            }
        }
    }
    SDL_RenderSetClipRect(ren, nullptr);
    if (!p.bottomNote.empty()) drawText(fit(p.bottomNote, 16, CW), 16, GRAY, X0, VIEW_BOT - 26);

    drawRect(0, 0, SW, VIEW_TOP - 8, {45, 45, 45, 255});
    std::string verLabel = std::string("v") + APP_VERSION_STR;
    std::string exitLabel = T("+  Выход", "+  Exit");
    Tex et = getText(exitLabel, 20, WHITE);
    int ew = et.w + 32;
    fillRound(SW - 40 - ew, 17, ew, 38, 19, {70, 70, 70, 255});
    drawText(exitLabel, 20, WHITE, SW - 40 - ew + 16, 17 + (38 - et.h) / 2);
    int vw = 0;
    if (stackPages.size() == 1) {
        Tex vt = getText(verLabel, 16, GRAY);
        vw = vt.w + 16;
        drawText(verLabel, 16, GRAY, SW - 40 - ew - vw + 4, 17 + (38 - vt.h) / 2);
    }
    int sbw = 0;
    if (p.hasRepo) {
        std::string ns = std::to_string(p.repo.stars);
        Tex nt = getText(ns, 22, WHITE);
        int sr = 11, rightEdge = SW - 40 - ew - 18;
        sbw = nt.w + 8 + 2 * sr + 24;
        drawStar(rightEdge - sr, 17 + 19, sr, {255, 210, 50, 255});
        drawText(ns, 22, WHITE, rightEdge - 2 * sr - 8 - nt.w, 17 + (38 - nt.h) / 2);
    }
    drawText(fit(p.titleFn ? p.titleFn() : p.title, 30, SW - 60 - ew - vw - 60 - sbw), 30, WHITE, 60, 17);
    drawRect(30, 70, SW - 60, 2, {220, 220, 220, 255});
    drawRect(0, VIEW_BOT + 8, SW, SH - VIEW_BOT, {45, 45, 45, 255});
    drawRect(30, VIEW_BOT + 13, SW - 60, 2, {220, 220, 220, 255});

    int hx = 40;
    xHint = {0, 0, 0, 0};
    minusHint = {0, 0, 0, 0};
    zrHint = {0, 0, 0, 0};
    zlHint = {0, 0, 0, 0};
    bool mainPg = stackPages.size() == 1;
    struct Hint { std::string key, label; int heart; };
    std::vector<Hint> hints;
    if (mainPg) {
        hints.push_back({"-", T("Настройки", "Settings"), 4});
        hints.push_back({"ZL", T("Сортировка", "Sort"), 5});
        hints.push_back({"ZR", T("Избранное", "Favorites"), 2});
        hints.push_back({"X", T("Поиск", "Search"), 3});
        hints.push_back({"L/R", T("Страница", "Page"), -1});
        hints.push_back({"B", T("Обновить", "Refresh"), 7});
    } else {
        hints.push_back({"A", T("Открыть", "Open"), -1});
        hints.push_back({p.favMode == 2 ? "B/ZL" : "B", T("Назад", "Back"), -1});
        hints.push_back({"L/R", T("Страница", "Page"), -1});
    }
    if (mainPg) {
    } else if (p.favMode == 1) {
        bool fv = isFavName(p.repo.name);
        hints.push_back({"X", fv ? T("Из избранного", "Unfavorite") : T("В избранное", "Favorite"), fv ? 1 : 0});
    } else if (p.favMode == 2) {
        hints.push_back({"X", T("Убрать из избранного", "Remove from favorites"), 1});
    }
    for (auto& h : hints) {
        int startX = hx;
        int hf = mainPg ? 18 : 20, hg = mainPg ? 16 : 26;
        Tex kt = getText(h.key, hf, WHITE);
        drawText(h.key, hf, WHITE, hx, 678 + (20 - hf));
        hx += kt.w + 8;
        Tex lt = getText(h.label, hf, WHITE);
        drawText(h.label, hf, WHITE, hx, 678 + (20 - hf));
        hx += lt.w;
        if (h.heart >= 0) {
            hx += 8;
            if (h.heart <= 2) drawHeart(hx + 10, 690, 10, h.heart != 0 ? SDL_Color{255, 210, 50, 255} : SDL_Color{235, 235, 235, 255});
            else drawHintIcon(h.heart, hx + 11, 690, {235, 235, 235, 255});
            hx += 22;
        }
        SDL_Rect r = {startX - 8, 668, hx - startX + 16, 36};
        if (h.key == "X") xHint = r;
        if (h.key == "-") minusHint = r;
        if (h.key == "ZR") zrHint = r;
        if (h.key == "ZL" && mainPg) zlHint = r;
        hx += hg;
    }
    yPill = {0, 0, 0, 0};
    if (currentYAction(p)) {
        std::string label = mainPg ? T("Релизы", "Releases") : T("Скачать (релизы)", "Download (releases)");
        Tex t = getText(label, 22, WHITE);
        Tex yk = getText("Y", 22, WHITE);
        int w = yk.w + 8 + t.w + 8 + 22 + 36;
        yPill = {SW - 40 - w, 664, w, 44};
        fillRound(yPill.x, yPill.y, yPill.w, yPill.h, 12, {80, 80, 80, 255});
        int tx = yPill.x + 18;
        drawText("Y", 22, WHITE, tx, yPill.y + (yPill.h - yk.h) / 2);
        tx += yk.w + 8;
        drawText(label, 22, WHITE, tx, yPill.y + (yPill.h - t.h) / 2);
        tx += t.w + 8;
        drawHintIcon(6, tx + 11, yPill.y + yPill.h / 2, {235, 235, 235, 255});
    }

    int vh = VIEW_BOT - VIEW_TOP;
    if (p.contentH > vh) {
        fillRound(1232, VIEW_TOP, 8, vh, 4, {70, 70, 70, 255});
        int th = std::max(40, vh * vh / p.contentH);
        int mx = p.contentH - vh;
        int ty = VIEW_TOP + (int)((long long)(vh - th) * p.scroll / mx);
        fillRound(1232, ty, 8, th, 4, {200, 200, 200, 255});
    }

    if (SDL_GetTicks() < toastUntil) {
        Tex t = getText(toastText, 35, WHITE, 1100);
        int bw = t.w + 44, bh = t.h + 26;
        int bx = (SW - bw) / 2, by = VIEW_BOT - bh - 70;
        fillRound(bx, by, bw, bh, 18, {20, 20, 20, 192});
        drawText(toastText, 35, WHITE, bx + 22, by + 13, 1100);
    }
    SDL_RenderPresent(ren);
}

// ---------- markdown ----------
static std::string trimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t");
    return s.substr(a, b - a + 1);
}

static std::string decodeEntities(std::string s) {
    static const char* from[] = {"&nbsp;", "&amp;", "&lt;", "&gt;", "&quot;", "&#39;"};
    static const char* to[] = {" ", "&", "<", ">", "\"", "'"};
    for (int k = 0; k < 6; k++) {
        size_t pos = 0;
        std::string f = from[k];
        while ((pos = s.find(f, pos)) != std::string::npos) { s.replace(pos, f.size(), to[k]); pos += 1; }
    }
    return s;
}

static std::string inl(const std::string& s) { return trimStr(decodeEntities(stripInline(s))); }

static void extractImages(std::string& line, std::vector<std::string>& urls) {
    std::string out;
    size_t i = 0;
    while (i < line.size()) {
        if (line.compare(i, 2, "![") == 0) {
            size_t cb = line.find("](", i);
            size_t pe = cb == std::string::npos ? cb : line.find(')', cb);
            if (pe != std::string::npos) {
                std::string u = line.substr(cb + 2, pe - cb - 2);
                size_t sp = u.find(' ');
                if (sp != std::string::npos) u = u.substr(0, sp);
                urls.push_back(u);
                i = pe + 1;
                continue;
            }
        }
        if (line.compare(i, 4, "<img") == 0) {
            size_t e = line.find('>', i);
            if (e != std::string::npos) {
                std::string tag = line.substr(i, e - i);
                size_t s = tag.find("src=");
                if (s != std::string::npos && s + 5 < tag.size()) {
                    char q = tag[s + 4];
                    if (q == '"' || q == '\'') {
                        size_t e2 = tag.find(q, s + 5);
                        if (e2 != std::string::npos) urls.push_back(tag.substr(s + 5, e2 - s - 5));
                    }
                }
                i = e + 1;
                continue;
            }
        }
        out += line[i++];
    }
    line = out;
}

static std::string resolveUrl(const std::string& repoFull, std::string u) {
    if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) return u;
    if (u.rfind("//", 0) == 0) return "https:" + u;
    while (u.rfind("./", 0) == 0) u = u.substr(2);
    while (!u.empty() && u[0] == '/') u = u.substr(1);
    return "https://raw.githubusercontent.com/" + repoFull + "/HEAD/" + u;
}

static bool skipImage(const std::string& url) {
    std::string l = url;
    for (auto& c : l) c = (char)tolower((unsigned char)c);
    size_t q = l.find('?');
    std::string path = q == std::string::npos ? l : l.substr(0, q);
    if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".svg") == 0) return true;
    if (l.find("shields.io") != std::string::npos || l.find("badge") != std::string::npos) return true;
    return false;
}

static void addImage(Page& p, ImgLoader* L, const std::string& repoFull, const std::string& rawUrl) {
    if (!L || L->slots.size() >= 12 || rawUrl.empty()) return;
    std::string url = resolveUrl(repoFull, rawUrl);
    if (skipImage(url)) return;
    L->slots.emplace_back(new ImgSlot());
    L->slots.back()->url = url;
    Item& it = pushItem(p, K_IMAGE);
    it.img = L->slots.back().get();
}

static void buildMarkdown(Page& p, const std::string& md, const std::string& repoFull, ImgLoader* L) {
    std::istringstream ss(md);
    std::string line, para, code;
    bool inCode = false;
    int codeLines = 0;
    auto flushPara = [&]() {
        if (!para.empty()) { addText(p, para, 20, WHITE, 14); para.clear(); }
    };
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string tl = trimStr(line);
        if (tl.rfind("```", 0) == 0 || tl.rfind("~~~", 0) == 0) {
            if (inCode) {
                if (!code.empty()) {
                    Item& it = pushItem(p, K_TEXT);
                    it.text = code; it.size = 17; it.col = {220, 220, 220, 255}; it.code = true; it.gap = 12;
                }
                code.clear(); codeLines = 0; inCode = false;
            } else { flushPara(); inCode = true; }
            continue;
        }
        if (inCode) {
            if (codeLines < 80) { if (!code.empty()) code += "\n"; code += line; codeLines++; }
            continue;
        }
        std::vector<std::string> imgs;
        extractImages(line, imgs);
        if (!imgs.empty()) { flushPara(); for (auto& u : imgs) addImage(p, L, repoFull, u); }
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) { flushPara(); continue; }
        int lead = 0;
        for (size_t k = 0; k < a; k++) lead += line[k] == '\t' ? 4 : 1;
        std::string t = line.substr(a);

        if (t.size() >= 3 && t.find_first_not_of("-*_ ") == std::string::npos) {
            flushPara();
            pushItem(p, K_RULE);
            continue;
        }
        int hl = 0;
        if (t[0] == '#') {
            while (hl < (int)t.size() && t[hl] == '#') hl++;
            if (hl > 6 || hl >= (int)t.size() || t[hl] != ' ') hl = 0;
        } else if (t.size() > 3 && t[0] == '<' && (t[1] == 'h' || t[1] == 'H') && t[2] >= '1' && t[2] <= '6') {
            hl = t[2] - '0';
        }
        if (hl > 0) {
            flushPara();
            std::string text = inl(t[0] == '#' ? t.substr(hl + 1) : t);
            if (!text.empty()) {
                static const int sizes[7] = {20, 36, 31, 27, 24, 22, 20};
                Item& it = pushItem(p, K_TEXT);
                it.text = text; it.size = sizes[hl]; it.bold = true; it.gap = 14; it.underline = hl <= 2;
                it.col = WHITE;
            }
            continue;
        }
        if (t[0] == '>') {
            flushPara();
            std::string q = inl(t.substr(1));
            if (!q.empty()) {
                Item& it = pushItem(p, K_TEXT);
                it.text = q; it.size = 19; it.col = GRAY; it.bar = true; it.gap = 6;
            }
            continue;
        }
        bool bullet = t.size() > 2 && (t[0] == '-' || t[0] == '*' || t[0] == '+') && t[1] == ' ';
        size_t d = 0;
        while (d < t.size() && isdigit((unsigned char)t[d])) d++;
        bool num = d > 0 && d + 1 < t.size() && t[d] == '.' && t[d + 1] == ' ';
        if (bullet || num) {
            flushPara();
            std::string body = inl(t.substr(bullet ? 2 : d + 2));
            if (!body.empty()) {
                Item& it = pushItem(p, K_TEXT);
                it.text = (bullet ? std::string("\xE2\x80\xA2 ") : t.substr(0, d + 1) + " ") + body;
                it.size = 20; it.indent = 24 + (lead / 2) * 24; it.gap = 5;
            }
            continue;
        }
        if (t[0] == '|') {
            flushPara();
            if (t.find_first_not_of("|-: \t") == std::string::npos) continue;
            std::string row, cell;
            std::istringstream cs(t);
            while (std::getline(cs, cell, '|')) {
                std::string c = inl(cell);
                if (c.empty()) continue;
                if (!row.empty()) row += "   |   ";
                row += c;
            }
            if (!row.empty()) {
                Item& it = pushItem(p, K_TEXT);
                it.text = row; it.size = 18; it.gap = 4; it.col = {225, 225, 225, 255};
            }
            continue;
        }
        std::string c = inl(t);
        if (c.empty()) continue;
        if (!para.empty()) para += " ";
        para += c;
    }
    if (inCode && !code.empty()) {
        Item& it = pushItem(p, K_TEXT);
        it.text = code; it.size = 17; it.code = true; it.gap = 12;
    }
    flushPara();
}

// ---------- favorites ----------
static void saveFavs(const std::string& msg) {
    bool ok = saveSettings();
    toast(msg + "\n" + (ok ? T("Настройки сохранены", "Settings saved") : T("Не удалось сохранить настройки", "Failed to save settings")));
}

static void toggleFav(const Repo& r) {
    if (isFavName(r.name)) {
        gFavs.erase(std::remove_if(gFavs.begin(), gFavs.end(), [&](const Repo& x) { return x.name == r.name; }), gFavs.end());
        saveFavs(T("Удалено из избранного", "Removed from favorites"));
    } else {
        Repo nr = r;
        nr.updated = minIso(nr.updated);
        gFavs.insert(gFavs.begin(), nr);
        saveFavs(T("Добавлено в избранное", "Added to favorites"));
    }
}

// ---------- screens ----------
static void doDownload(const Asset& a) {
    DlCtx ctx = {a.name};
    drawProgress(a.name, 0, 0);
    std::string err;
    if (downloadFile(a.url, a.name, err, &ctx)) toast(T("Готово: ", "Done: ") + joinPath(gSet.dir, a.name));
    else toast(T("Ошибка: ", "Error: ") + err);
}

static void openRelease(const Release& rel, const Repo& repo) {
    Page* p = new Page();
    p->hasRepo = true; p->repo = repo; p->favMode = 1;
    p->title = rel.tag + (rel.name.empty() || rel.name == rel.tag ? "" : " - " + rel.name);
    addText(*p, T("Файлы (A или касание: скачать в ", "Files (A or tap: download to ") + gSet.dir + ")", 20, ACCENT, 10);
    for (auto& as : rel.assets) {
        Asset copy = as;
        addButton(*p, as.name + "  (" + mb(as.size) + ")", T("Скачать", "Download"), [copy]() { doDownload(copy); });
    }
    if (rel.assets.empty()) addText(*p, T("Файлов в релизе нет", "No files in this release"), 20, WHITE, 10);
    addText(*p, T("Что нового", "What's new") + "  (" + day(rel.date) + ")", 24, ACCENT, 10);
    buildMarkdown(*p, rel.body.empty() ? T("Описание релиза отсутствует", "No release notes") : rel.body, "", nullptr);
    pushPage(p);
}

static void openReleases(const Repo& repo) {
    drawMessage(T("Загрузка релизов...", "Loading releases..."));
    std::vector<Release> rels;
    std::string err;
    if (!loadReleases(repo.name, rels, err)) { toast(T("Ошибка загрузки релизов: ", "Failed to load releases: ") + err); return; }
    if (rels.empty()) { toast(T("У проекта нет релизов", "This project has no releases")); return; }
    Page* p = new Page();
    p->hasRepo = true; p->repo = repo; p->favMode = 1;
    p->title = T("Релизы: ", "Releases: ") + repo.name;
    for (auto& r : rels) {
        Release copy = r;
        addButton(*p, r.tag + (r.name.empty() || r.name == r.tag ? "" : "   " + r.name), day(r.date), [copy, repo]() { openRelease(copy, repo); });
        std::string info = T("Файлов: ", "Files: ") + std::to_string(r.assets.size());
        std::string notes = cut(cleanMarkdown(r.body), 160);
        if (!notes.empty()) info += "  |  " + notes;
        addText(*p, info, 17, GRAY, 12);
    }
    pushPage(p);
}

static void openReadme(const Repo& repo) {
    drawMessage(T("Загрузка README...", "Loading README..."));
    Page* p = new Page();
    p->title = repo.name;
    p->hasRepo = true; p->repo = repo; p->favMode = 1;
    Repo copy = repo;
    p->yAction = [copy]() { openReleases(copy); };
    std::string md, err;
    if (httpGet("https://api.github.com/repos/" + repo.name + "/readme", md, err, "Accept: application/vnd.github.raw+json")) {
        p->loader = std::make_shared<ImgLoader>();
        buildMarkdown(*p, cut(md, 60000), repo.name, p->loader.get());
        if (p->items.empty()) addText(*p, T("README пустой", "README is empty"), 22, WHITE, 10);
        p->loader->start();
    } else {
        addText(*p, T("README не загружен: ", "README not loaded: ") + err, 22, WHITE, 10);
        addText(*p, T("Нажми Y, чтобы открыть релизы проекта.", "Press Y to open this project's releases."), 20, ACCENT, 10);
    }
    pushPage(p);
}

struct RepoState {
    int nextPage = 2;
    bool more = true;
    std::set<std::string> seen;
};

static void appendRepos(Page& p, const std::vector<Repo>& repos, RepoState& st) {
    for (auto& r : repos) {
        if (!st.seen.insert(r.name).second) continue;
        Repo copy = r;
        Item& b = addButton(p, r.name, fmtTime(r.updated), [copy]() { openReadme(copy); });
        b.yAction = [copy]() { openReleases(copy); };
        if (r.stars > 0) b.stars = r.stars;
        if (!r.desc.empty()) addText(p, cut(r.desc, 200), 20, GRAY, 12);
    }
}

static Page* buildRepoPage() {
    drawMessage(T("Поиск на GitHub...", "Searching GitHub..."));
    Page* p = new Page();
    p->titleFn = []() {
        std::string base = "Nintendo Switch";
        if (!gQuery.empty()) base += " " + gQuery;
        std::string sn = gSort == 0 ? T(" (по дате обновления)", " (by last update)")
                       : (gSort == 1 ? T(" (по лучшему совпадению)", " (best match)") : T(" (по звёздам)", " (by stars)"));
        return "GitHub: " + base + sn;
    };
    auto st = std::make_shared<RepoState>();
    std::vector<Repo> repos;
    std::string err;
    if (!loadRepos(repos, err, 1)) {
        st->more = false;
        addText(*p, T("Не удалось загрузить список: ", "Failed to load list: ") + err + T("\nНажми B, чтобы повторить", "\nPress B to retry"), 22, WHITE, 10);
    } else if (repos.size() < 50) {
        st->more = false;
    }
    appendRepos(*p, repos, *st);
    p->loadMore = [st](Page& pg) -> bool {
        if (!st->more) { toast(T("Больше репозиториев нет", "No more repositories")); return false; }
        drawMessage(T("Загрузка списка репозиториев...", "Loading more repositories..."));
        std::vector<Repo> more;
        std::string e;
        if (!loadRepos(more, e, st->nextPage)) { toast(T("Ошибка загрузки: ", "Load error: ") + e); return false; }
        st->nextPage++;
        if (more.size() < 50 || st->nextPage > 20) st->more = false;
        size_t before = pg.items.size();
        appendRepos(pg, more, *st);
        computeLayout(pg);
        return pg.items.size() > before;
    };
    layoutPage(*p);
    return p;
}

static void cycleSort() {
    gSort = (gSort + 1) % 3;
    drawMessage(T("Сортировка...", "Sorting..."));
    Page* np = buildRepoPage();
    delete stackPages[0];
    stackPages[0] = np;
}

static std::function<void()> deferred;

static void persist() {
    if (saveSettings()) toast(T("Настройки сохранены", "Settings saved"));
    else toast(T("Не удалось сохранить настройки", "Failed to save settings"));
}

static void replaceTop(Page* np) {
    delete stackPages.back();
    stackPages.back() = np;
}

static std::string parentPath(const std::string& path) {
    std::string p = path;
    while (p.size() > 6 && p.back() == '/') p.pop_back();
    size_t i = p.find_last_of('/');
    if (i == std::string::npos || i < 6) return "sdmc:/";
    return p.substr(0, i);
}

// ---------- self update ----------
static std::vector<int> parseVer(const std::string& v) {
    std::vector<int> r;
    std::string t = v;
    if (!t.empty() && (t[0] == 'v' || t[0] == 'V')) t = t.substr(1);
    int cur = 0;
    bool has = false;
    for (char c : t) {
        if (c >= '0' && c <= '9') { cur = cur * 10 + (c - '0'); has = true; }
        else if (c == '.') { r.push_back(cur); cur = 0; has = false; }
        else break;
    }
    if (has) r.push_back(cur);
    return r;
}

static bool isNewer(const std::string& a, const std::string& b) {
    std::vector<int> x = parseVer(a), y = parseVer(b);
    size_t n = std::max(x.size(), y.size());
    for (size_t i = 0; i < n; i++) {
        int xi = i < x.size() ? x[i] : 0, yi = i < y.size() ? y[i] : 0;
        if (xi != yi) return xi > yi;
    }
    return false;
}

struct UpdInfo { std::string tag, url, body; };

static bool fetchLatest(UpdInfo& u, std::string& err) {
    std::string body;
    if (!httpGet("https://api.github.com/repos/Ebush1yKoz/ghbrowser-nx/releases/latest", body, err)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = "bad JSON"; return false; }
    u.tag = S(j, "tag_name");
    u.body = S(j, "body");
    if (j.contains("assets") && j["assets"].is_array()) {
        for (auto& a : j["assets"]) if (S(a, "name") == "ghbrowser.nro") u.url = S(a, "browser_download_url");
    }
    if (u.tag.empty()) { err = "no tag"; return false; }
    return true;
}

static void installUpdate(const UpdInfo& u) {
    const std::string target = "sdmc:/switch/ghbrowser.nro";
    const std::string tmp = target + ".new";
    DlCtx ctx = {"ghbrowser.nro"};
    drawProgress("ghbrowser.nro", 0, 0);
    std::string err;
    mkdirs("sdmc:/switch");
    if (!downloadToPath(u.url, tmp, err, &ctx)) { toast(T("Ошибка обновления: ", "Update failed: ") + err); return; }
    bool ok = false;
    FILE* f = fopen(tmp.c_str(), "rb");
    if (f) {
        char hdr[0x14] = {0};
        size_t n = fread(hdr, 1, sizeof(hdr), f);
        fclose(f);
        ok = n == sizeof(hdr) && memcmp(hdr + 0x10, "NRO0", 4) == 0;
    }
    if (!ok) { remove(tmp.c_str()); toast(T("Скачанный файл повреждён", "Downloaded file is invalid")); return; }
    remove(target.c_str());
    if (rename(tmp.c_str(), target.c_str()) != 0) {
        toast(T("Не удалось заменить файл. Новая версия сохранена: ", "Could not replace the file. New version saved as: ") + tmp);
        return;
    }
    drawMessage(T("Обновлено до ", "Updated to ") + u.tag + T(". Перезапусти приложение.", ". Please restart the app."));
    SDL_Delay(2500);
    gQuitRequest = true;
}

static Page* buildUpdatePage(const UpdInfo& u) {
    Page* p = new Page();
    p->titleFn = []() { return T("Доступно обновление", "Update available"); };
    addText(*p, T("Новая версия: ", "New version: ") + u.tag + "\n" + T("Текущая версия: ", "Current version: ") + "v" + APP_VERSION_STR, 24, WHITE, 14);
    std::string notes = cut(cleanMarkdown(u.body), 600);
    if (!notes.empty()) addText(*p, notes, 18, GRAY, 14);
    addText(*p, T("Файл sdmc:/switch/ghbrowser.nro будет заменён, после чего приложение закроется.", "The file sdmc:/switch/ghbrowser.nro will be replaced and the app will close."), 18, ACCENT, 14);
    addButton(*p, T("Обновить сейчас", "Update now"), "", [u]() { installUpdate(u); });
    addButton(*p, T("Не сейчас", "Not now"), "", []() {
        deferred = []() {
            delete stackPages.back();
            stackPages.pop_back();
        };
    });
    layoutPage(*p);
    return p;
}

static void checkUpdate(bool manual) {
    drawMessage(T("Проверка обновлений...", "Checking for updates..."));
    UpdInfo u;
    std::string err;
    if (!fetchLatest(u, err)) { if (manual) toast(T("Не удалось проверить обновления: ", "Update check failed: ") + err); return; }
    if (!isNewer(u.tag, std::string("v") + APP_VERSION_STR)) { if (manual) toast(T("У вас последняя версия", "You have the latest version")); return; }
    if (u.url.empty()) { if (manual) toast(T("В релизе нет файла ghbrowser.nro", "The release has no ghbrowser.nro")); return; }
    pushPage(buildUpdatePage(u));
}

static Page* buildSettingsPage();

static std::string trimQ(const std::string& q) {
    size_t a = q.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = q.find_last_not_of(" \t\r\n");
    return q.substr(a, b - a + 1);
}

static void doSearch(const std::string& q) {
    gQuery = q;
    addHistory(q);
    delete stackPages.back();
    stackPages.pop_back();
    replaceTop(buildRepoPage());
    persist();
}

static Page* buildSearchPage(const std::string& query, bool focusSearch) {
    (void)focusSearch;
    Page* p = new Page();
    p->titleFn = []() { return T("Поиск репозиториев", "Search repositories"); };
    addText(*p, T("Запрос всегда начинается с «Nintendo Switch». Допиши справа, что искать.", "The query always starts with \"Nintendo Switch\". Type what to search for on the right."), 19, GRAY, 12);
    Item& f = addButton(*p, "", "", [query]() {
        deferred = [query]() {
            std::string out;
            if (askText(T("Что искать", "Search for"), query, out)) doSearch(trimQ(out));
        };
    });
    f.field = true;
    f.text = query;
    if (!gHistory.empty()) {
        addText(*p, T("История поиска", "Search history"), 20, ACCENT, 8);
        for (auto& h : gHistory) {
            std::string hq = h;
            addButton(*p, hq, "", [hq]() { deferred = [hq]() { doSearch(hq); }; });
        }
    }
    layoutPage(*p);
    return p;
}

static Page* buildDirPage(const std::string& cur) {
    Page* p = new Page();
    p->title = T("Выбор папки: ", "Choose folder: ") + cur;
    addButton(*p, T("[ Выбрать эту папку ]", "[ Select this folder ]"), "", [cur]() {
        deferred = [cur]() {
            gSet.dir = cur;
            persist();
            delete stackPages.back();
            stackPages.pop_back();
            replaceTop(buildSettingsPage());
        };
    });
    if (cur != "sdmc:/") {
        addButton(*p, T(".. (на уровень выше)", ".. (up one level)"), "", [cur]() {
            std::string par = parentPath(cur);
            deferred = [par]() { replaceTop(buildDirPage(par)); };
        });
    }
    std::vector<std::string> names;
    DIR* d = opendir(cur.c_str());
    if (d) {
        struct dirent* e;
        while ((e = readdir(d)) != nullptr) {
            std::string n = e->d_name;
            if (n == "." || n == "..") continue;
            if (e->d_type == DT_DIR) names.push_back(n);
        }
        closedir(d);
    }
    std::sort(names.begin(), names.end(), [](const std::string& a, const std::string& b) {
        std::string x = a, y = b;
        for (auto& c : x) c = (char)tolower((unsigned char)c);
        for (auto& c : y) c = (char)tolower((unsigned char)c);
        return x < y;
    });
    for (auto& n : names) {
        std::string nx = joinPath(cur, n);
        addButton(*p, n + "/", "", [nx]() { deferred = [nx]() { replaceTop(buildDirPage(nx)); }; });
    }
    if (names.empty()) addText(*p, T("(нет вложенных папок)", "(no subfolders)"), 20, GRAY, 10);
    layoutPage(*p);
    return p;
}

static Page* buildSettingsPage() {
    Page* p = new Page();
    p->titleFn = []() { return T("Настройки", "Settings"); };
    addText(*p, T("Язык приложения", "Application language"), 20, ACCENT, 8);
    addButton(*p, T("Язык: ", "Language: ") + std::string(gLang == 0 ? "Русский" : "English"), T("Изменить", "Change"), []() {
        deferred = []() {
            gLang = gLang == 0 ? 1 : 0;
            persist();
            replaceTop(buildSettingsPage());
        };
    });
    addText(*p, T("Каталог для сохранения файлов", "Download directory"), 20, ACCENT, 8);
    addButton(*p, gSet.dir, T("Изменить", "Change"), []() {
        deferred = []() { pushPage(buildDirPage(gSet.dir)); };
    });
    addButton(*p, T("Проверить обновления", "Check for updates"), T("Проверить", "Check"), []() {
        deferred = []() { checkUpdate(true); };
    });
    pushItem(*p, K_RULE);
    {
        Item& t = pushItem(*p, K_TEXT);
        t.text = "GitHub browser for Nintendo Switch";
        t.size = 28; t.bold = true; t.gap = 6;
    }
    addText(*p, std::string("v") + APP_VERSION_STR, 18, GRAY, 10);
    addText(*p, T("Репозиторий на GitHub:", "GitHub repository:"), 18, GRAY, 2);
    addText(*p, "https://github.com/Ebush1yKoz/ghbrowser-nx", 22, {110, 175, 255, 255}, 10);
    p->bottomNote = T("Автор: ", "Author: ") + std::string("Max Jansen, ") + std::to_string(currentYear()) + ", email: jansen.max.dev@gmail.com";
    layoutPage(*p);
    return p;
}

static std::string urlEnc(const std::string& v) {
    CURL* c = curl_easy_init();
    char* e = c ? curl_easy_escape(c, v.c_str(), 0) : nullptr;
    std::string r = e ? e : v;
    if (e) curl_free(e);
    if (c) curl_easy_cleanup(c);
    return r;
}

static std::string lowerStr(std::string x) {
    for (auto& c : x) c = (char)tolower((unsigned char)c);
    return x;
}

static void refreshFavDates() {
    bool changed = false;
    gFavFresh.clear();
    size_t i = 0;
    int req = 0;
    while (i < gFavs.size() && req < 8) {
        std::string q;
        size_t j = i;
        while (j < gFavs.size()) {
            std::string part = (q.empty() ? "" : " ") + std::string("repo:") + gFavs[j].name;
            if (q.size() + part.size() > 240 && j > i) break;
            q += part;
            j++;
        }
        std::string body, err;
        if (httpGet("https://api.github.com/search/repositories?q=" + urlEnc(q) + "&per_page=100", body, err)) {
            json js = json::parse(body, nullptr, false);
            if (!js.is_discarded() && js.contains("items") && js["items"].is_array()) {
                for (auto& it : js["items"]) {
                    std::string nm = lowerStr(S(it, "full_name"));
                    for (auto& f : gFavs) {
                        if (lowerStr(f.name) == nm) {
                            std::string u = S(it, "pushed_at");
                            if (!u.empty()) {
                                std::string n16 = u.substr(0, 16), o16 = f.updated.substr(0, 16);
                                if (n16 != o16) {
                                    if (n16 > o16) gFavFresh.insert(lowerStr(f.name));
                                    f.updated = minIso(u);
                                    changed = true;
                                }
                            }
                            if (it.contains("stargazers_count") && it["stargazers_count"].is_number()) {
                                int ns = it["stargazers_count"].get<int>();
                                if (ns != f.stars) { f.stars = ns; changed = true; }
                            }
                            std::string d = S(it, "description");
                            if (d != f.desc) { f.desc = d; changed = true; }
                        }
                    }
                }
            }
        }
        i = j;
        req++;
    }
    if (changed) saveSettings();
}

static Page* buildFavPage() {
    Page* p = new Page();
    p->favMode = 2;
    p->titleFn = []() { return T("Избранное", "Favorites"); };
    std::vector<Repo> list = gFavs;
    std::stable_sort(list.begin(), list.end(), [](const Repo& a, const Repo& b) { return a.updated > b.updated; });
    for (auto& r : list) {
        Repo copy = r;
        Item& b = addButton(*p, r.name, fmtTime(r.updated), [copy]() { openReadme(copy); });
        b.yAction = [copy]() { openReleases(copy); };
        b.favName = r.name;
        if (r.stars > 0) b.stars = r.stars;
        b.mark = gFavFresh.count(lowerStr(r.name)) > 0;
        if (!r.desc.empty()) addText(*p, cut(r.desc, 200), 20, GRAY, 12);
    }
    if (list.empty()) addText(*p, T("Список избранного пуст. Открой репозиторий и нажми X.", "Favorites are empty. Open a repository and press X."), 22, WHITE, 10);
    layoutPage(*p);
    return p;
}

static void openFavorites() {
    drawMessage(T("Обновление избранного...", "Updating favorites..."));
    refreshFavDates();
    pushPage(buildFavPage());
}

static void favAction(Page& p) {
    if (p.favMode == 1 && p.hasRepo) {
        toggleFav(p.repo);
    } else if (p.favMode == 2 && p.focus >= 0 && p.focus < (int)p.items.size() && !p.items[p.focus].favName.empty()) {
        std::string nm = p.items[p.focus].favName;
        int ord = 0;
        for (int i = 0; i < p.focus; i++) if (p.items[i].kind == K_BUTTON) ord++;
        int sc = p.scroll;
        gFavs.erase(std::remove_if(gFavs.begin(), gFavs.end(), [&](const Repo& x) { return x.name == nm; }), gFavs.end());
        saveFavs(T("Убрано из избранного", "Removed from favorites"));
        Page* np = buildFavPage();
        np->scroll = sc;
        clampScroll(*np);
        int k = 0, last = -1;
        for (int i = 0; i < (int)np->items.size(); i++) {
            if (np->items[i].kind != K_BUTTON) continue;
            last = i;
            if (k == ord) { np->focus = i; break; }
            k++;
        }
        if (np->focus < 0 || k < ord) np->focus = last;
        if (np->focus >= 0) ensureVisible(*np);
        replaceTop(np);
    }
}

static void tapAt(Page& p, int x, int y) {
    if (xHint.w > 0 && x >= xHint.x && x < xHint.x + xHint.w && y >= xHint.y && y < xHint.y + xHint.h) {
        if (stackPages.size() == 1) deferred = []() { pushPage(buildSearchPage(gQuery, false)); };
        else if (p.favMode) deferred = []() { favAction(*stackPages.back()); };
        return;
    }
    if (zlHint.w > 0 && stackPages.size() == 1 && x >= zlHint.x && x < zlHint.x + zlHint.w && y >= zlHint.y && y < zlHint.y + zlHint.h) {
        deferred = []() { cycleSort(); };
        return;
    }
    if (zrHint.w > 0 && stackPages.size() == 1 && x >= zrHint.x && x < zrHint.x + zrHint.w && y >= zrHint.y && y < zrHint.y + zrHint.h) {
        deferred = []() { openFavorites(); };
        return;
    }
    if (minusHint.w > 0 && stackPages.size() == 1 && x >= minusHint.x && x < minusHint.x + minusHint.w && y >= minusHint.y && y < minusHint.y + minusHint.h) {
        deferred = []() { pushPage(buildSettingsPage()); };
        return;
    }
    if (yPill.w > 0 && x >= yPill.x && x < yPill.x + yPill.w && y >= yPill.y && y < yPill.y + yPill.h) {
        auto act = currentYAction(p);
        if (act) act();
        return;
    }
    if (y < VIEW_TOP || y >= VIEW_BOT || x > 1228) return;
    for (size_t i = 0; i < p.items.size(); i++) {
        Item& it = p.items[i];
        if (it.kind != K_BUTTON) continue;
        int iy = VIEW_TOP + it.y - p.scroll;
        if (y >= iy && y < iy + BTN_H) {
            p.focus = (int)i;
            if (it.action) it.action();
            return;
        }
    }
}

static int runApp() {
    logLine("start");
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    logLine("net ok");
    plInitialize(PlServiceType_User);
    timeOk = R_SUCCEEDED(timeInitialize());
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    logLine("pl/pad ok");
    gLang = 1;
    if (R_SUCCEEDED(setInitialize())) {
        u64 code = 0;
        if (R_SUCCEEDED(setGetSystemLanguage(&code))) {
            char lb[9] = {0};
            memcpy(lb, &code, 8);
            if (strncmp(lb, "ru", 2) == 0) gLang = 0;
        }
        setExit();
    }
    loadSettings();
    logLine("settings ok");

    if (SDL_Init(SDL_INIT_VIDEO) != 0) { logLine("SDL_Init failed"); return 1; }
    logLine("sdl ok");
    TTF_Init();
    win = SDL_CreateWindow("GH Browser", 0, 0, SW, SH, 0);
    if (!win) { logLine("window failed"); return 1; }
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    if (!ren) { logLine("renderer failed"); return 1; }
    logLine("renderer ok");
    SDL_RenderSetLogicalSize(ren, SW, SH);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    Result frc = plGetSharedFontByType(&fontData, PlSharedFontType_Standard);
    if (R_FAILED(frc)) logLine("font failed");
    IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
    logLine("font/img ok");

    stackPages.push_back(buildRepoPage());
    logLine("first page ok");
    checkUpdate(false);
    logLine("update check ok");

    bool running = true;
    bool touching = false, dragged = false, sbDrag = false;
    float startY = 0, lastY = 0;
    Uint32 holdStart = 0, lastRep = 0, holdStart2 = 0, lastRep2 = 0;
    float vel = 0, accum = 0;
    int overscroll = 0;
    bool overFired = false;
    Uint32 lastFrame = SDL_GetTicks(), lastMoveT = 0;
    Page* lastPg = nullptr;
    const u64 LM = HidNpadButton_Left | HidNpadButton_StickLLeft | HidNpadButton_L;
    const u64 RM = HidNpadButton_Right | HidNpadButton_StickLRight | HidNpadButton_R;

    while (running && !gQuitRequest && appletMainLoop()) {
        if (deferred) {
            auto f = deferred;
            deferred = nullptr;
            f();
            continue;
        }
        padUpdate(&pad);
        u64 down = padGetButtonsDown(&pad);
        u64 held = padGetButtons(&pad);
        Page& p = *stackPages.back();
        Uint32 now = SDL_GetTicks();

        if (down & HidNpadButton_Plus) running = false;
        if ((down & HidNpadButton_B) && stackPages.size() > 1) {
            delete stackPages.back();
            stackPages.pop_back();
            continue;
        }
        if ((down & HidNpadButton_ZL) && p.favMode == 2 && stackPages.size() > 1) {
            delete stackPages.back();
            stackPages.pop_back();
            continue;
        }
        if ((down & HidNpadButton_ZL) && stackPages.size() == 1) {
            cycleSort();
            vel = 0;
            continue;
        }
        if ((down & HidNpadButton_ZR) && stackPages.size() == 1) {
            openFavorites();
            continue;
        }
        if ((down & HidNpadButton_X) && stackPages.size() > 1 && p.favMode) {
            favAction(p);
            continue;
        }
        if ((down & HidNpadButton_B) && stackPages.size() == 1) {
            drawMessage(T("Обновление списка...", "Refreshing list..."));
            gQuery.clear();
            Page* np = buildRepoPage();
            delete stackPages[0];
            stackPages[0] = np;
            vel = 0;
            continue;
        }
        if ((down & HidNpadButton_Minus) && stackPages.size() == 1) {
            pushPage(buildSettingsPage());
            continue;
        }
        if ((down & HidNpadButton_X) && stackPages.size() == 1) {
            pushPage(buildSearchPage(gQuery, false));
            continue;
        }
        if (down & HidNpadButton_Y) {
            auto act = currentYAction(p);
            if (act) { act(); continue; }
        }

        int dir = 0;
        if (down & HidNpadButton_AnyUp) { dir = -1; holdStart = lastRep = now; }
        else if (down & HidNpadButton_AnyDown) { dir = 1; holdStart = lastRep = now; }
        else if ((held & HidNpadButton_AnyUp) && now - holdStart > 350 && now - lastRep > 90) { dir = -1; lastRep = now; }
        else if ((held & HidNpadButton_AnyDown) && now - holdStart > 350 && now - lastRep > 90) { dir = 1; lastRep = now; }
        if (dir) moveFocus(p, dir);

        int pdir = 0;
        if (down & LM) { pdir = -1; holdStart2 = lastRep2 = now; }
        else if (down & RM) { pdir = 1; holdStart2 = lastRep2 = now; }
        else if ((held & LM) && now - holdStart2 > 400 && now - lastRep2 > 180) { pdir = -1; lastRep2 = now; }
        else if ((held & RM) && now - holdStart2 > 400 && now - lastRep2 > 180) { pdir = 1; lastRep2 = now; }
        if (pdir) pageMove(p, pdir);
        HidAnalogStickState rs = padGetStickPos(&pad, 1);
        if (std::abs(rs.y) > 6000) { p.scroll -= (int)(rs.y / 32767.0 * 22); clampScroll(p); }

        if ((down & HidNpadButton_A) && p.focus >= 0 && p.items[p.focus].action) {
            p.items[p.focus].action();
            continue;
        }

        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            else if (e.type == SDL_FINGERDOWN) {
                touching = true; dragged = false;
                float x = e.tfinger.x * SW, y = e.tfinger.y * SH;
                startY = lastY = y;
                vel = 0; accum = 0; lastMoveT = SDL_GetTicks(); overscroll = 0; overFired = false;
                sbDrag = x > 1225 && y > VIEW_TOP && y < VIEW_BOT;
            } else if (e.type == SDL_FINGERMOTION && touching) {
                float y = e.tfinger.y * SH;
                if (sbDrag) {
                    int mx = std::max(0, p.contentH - (VIEW_BOT - VIEW_TOP));
                    float frac = (y - VIEW_TOP) / (float)(VIEW_BOT - VIEW_TOP);
                    p.scroll = (int)(frac * mx);
                    clampScroll(p);
                } else {
                    if (!dragged && std::fabs(y - startY) > 14) dragged = true;
                    if (dragged) {
                        int mxs = std::max(0, p.contentH - (VIEW_BOT - VIEW_TOP));
                        int want = p.scroll - (int)(y - lastY);
                        if (want > mxs && p.loadMore) {
                            overscroll += want - mxs;
                            if (overscroll > 70 && !overFired) { overFired = true; p.loadMore(p); }
                        } else if (want < mxs) {
                            overscroll = 0;
                        }
                        p.scroll = want;
                        clampScroll(p);
                        Uint32 tn = SDL_GetTicks();
                        float inst = (y - lastY) / (float)std::max<Uint32>(1, tn - lastMoveT);
                        vel = 0.5f * vel + 0.5f * inst;
                        if (vel > 6.0f) vel = 6.0f;
                        if (vel < -6.0f) vel = -6.0f;
                        lastMoveT = tn;
                    }
                    lastY = y;
                }
            } else if (e.type == SDL_FINGERUP && touching) {
                touching = false;
                if (sbDrag || !dragged || SDL_GetTicks() - lastMoveT > 100) vel = 0;
                if (!dragged && !sbDrag) tapAt(p, (int)(e.tfinger.x * SW), (int)(e.tfinger.y * SH));
                break;
            }
        }
        if (stackPages.empty()) break;
        {
            Uint32 nf = SDL_GetTicks();
            float dt = (float)(nf - lastFrame);
            lastFrame = nf;
            if (dt > 50) dt = 50;
            Page* cur = stackPages.back();
            if (cur != lastPg) { vel = 0; accum = 0; lastPg = cur; }
            if (!touching && std::fabs(vel) > 0.03f) {
                accum -= vel * dt;
                int whole = (int)accum;
                if (whole != 0) {
                    accum -= whole;
                    int old = cur->scroll;
                    cur->scroll += whole;
                    clampScroll(*cur);
                    if (cur->scroll == old) vel = 0;
                }
                vel *= expf(-dt / 350.0f);
            } else if (!touching) {
                vel = 0;
            }
        }
        pollImages(*stackPages.back());
        drawPage(*stackPages.back());
        SDL_Delay(4);
    }

    for (auto* pg : stackPages) delete pg;
    stackPages.clear();
    clearTexCache();
    for (auto& kv : fonts) if (kv.second) TTF_CloseFont(kv.second);
    IMG_Quit();
    TTF_Quit();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    plExit();
    if (timeOk) timeExit();
    curl_global_cleanup();
    socketExit();
    logLine("exit ok");
    return 0;
}

int main(int argc, char* argv[]) {
    try {
        return runApp();
    } catch (const std::exception& ex) {
        logLine((std::string("exception: ") + ex.what()).c_str());
    } catch (...) {
        logLine("unknown exception");
    }
    return 1;
}
