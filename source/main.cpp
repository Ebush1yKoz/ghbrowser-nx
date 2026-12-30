#include "app_icon_data.h"
#include "net_auth.hpp"
#include "qrcode.hpp"
#include "theme.hpp"
#include "zip_util.hpp"

#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <SDL2/SDL_ttf.h>
#include <nlohmann/json.hpp>
#include <switch.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <vector>

using json = nlohmann::json;

#define APP_VERSION_STR "0.11.3"

// ---------- Data Models ----------

struct Repo {
    std::string name;          // owner/repo
    std::string desc;
    std::string updated;       // ISO timestamp
    std::string seenUpdated;   // For favorites: last viewed pushed_at
    std::string url;
    std::string lang;
    std::string license;
    std::string defaultBranch = "HEAD";
    std::string latestTag;
    std::string seenTag;       // For favorites: last viewed release tag
    std::vector<std::string> topics;
    int stars = 0;
    int forks = 0;
    int releaseCount = -1;     // -1 = unknown, >=0 = known via GraphQL/REST
    bool archived = false;
    bool isFork = false;
};

struct Asset {
    std::string name;
    std::string url;
    long long size = 0;
};

struct Release {
    std::string tag;
    std::string name;
    std::string date;
    std::string body;
    bool prerelease = false;
    std::vector<Asset> assets;
};

struct InstalledInfo {
    std::string tag;
    std::string asset;
    std::string path;
    std::string date;
};

// ---------- Helpers ----------

static std::string jStr(const json& j, const char* k) {
    if (j.is_object() && j.contains(k) && j[k].is_string()) return j[k].get<std::string>();
    return "";
}

static std::string lowerStr(std::string x) {
    for (auto& c : x) c = (char)std::tolower((unsigned char)c);
    return x;
}

static std::string trimStr(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string cutUtf8(const std::string& s, size_t maxBytes) {
    if (s.size() <= maxBytes) return s;
    size_t n = maxBytes;
    while (n > 0 && (((unsigned char)s[n]) & 0xC0) == 0x80) n--;
    return s.substr(0, n) + "...";
}

static std::string dayPart(const std::string& iso) {
    return iso.size() >= 10 ? iso.substr(0, 10) : iso;
}

static std::string minIso(const std::string& iso) {
    if (iso.size() < 16) return iso;
    return iso.substr(0, 16) + ":00Z";
}

static std::string repoShortOf(const std::string& fullName) {
    size_t sl = fullName.find('/');
    return sl == std::string::npos ? fullName : fullName.substr(sl + 1);
}

static std::string repoOwnerOf(const std::string& fullName) {
    size_t sl = fullName.find('/');
    return sl == std::string::npos ? "" : fullName.substr(0, sl);
}

static bool endsWithCI(const std::string& s, const char* suf) {
    size_t n = std::strlen(suf);
    if (s.size() < n) return false;
    return lowerStr(s.substr(s.size() - n)) == lowerStr(suf);
}

static std::string stripExt(const std::string& fname) {
    size_t dot = fname.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return fname;
    return fname.substr(0, dot);
}

static std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

static std::string parentPath(const std::string& path) {
    std::string p = path;
    while (p.size() > 6 && p.back() == '/') p.pop_back();
    size_t i = p.find_last_of('/');
    if (i == std::string::npos || i < 6) return "sdmc:/";
    return p.substr(0, i);
}

static std::string fmtSize(long long b) {
    char t[48];
    if (b < 1024 * 1024) snprintf(t, sizeof(t), "%.1f KB", b / 1024.0);
    else snprintf(t, sizeof(t), "%.2f MB", b / 1048576.0);
    return t;
}

// ---------- App Globals ----------

static int gLang = 0; // 0 = ru, 1 = en
static std::string T(const char* ru, const char* en) {
    return gLang == 0 ? std::string(ru) : std::string(en);
}

static bool gQuitRequest = false;
static bool gHasVsync = false;
static std::string gSelfNroPath = "sdmc:/switch/ghbrowser.nro";

struct Settings {
    std::string dir = "sdmc:/switch";
    bool globalSearch = false;
};
static Settings gSet;
static const char* SETTINGS_FILE = "sdmc:/switch/ghbrowser/settings.json";

static std::vector<Repo> gFavs;
static std::vector<std::string> gHistory;
static std::map<std::string, InstalledInfo> gInstalled; // key = lowerStr(owner/repo)

static std::string gQuery;
static int gSort = 0;     // 0 = updated, 1 = stars, 2 = relevance
static int gCategory = 0; // 0..5 category tabs

static std::string sortLabel(int idx) {
    switch (idx) {
        case 0: return T("По дате", "By date");
        case 1: return T("По звёздам", "By stars");
        case 2: return T("По совпадению", "Relevance");
    }
    return T("По дате", "By date");
}

enum CategoryId {
    CAT_ALL        = 0,
    CAT_RELEASES   = 1,
    CAT_PORTS      = 2,
    CAT_HOMEBREW   = 3,
    NUM_CATEGORIES = 4
};

static std::string categoryLabel(int idx) {
    switch (idx) {
        case CAT_ALL:      return T("Все Switch", "All Switch");
        case CAT_RELEASES: return T("С релизами", "With Releases");
        case CAT_PORTS:    return T("Игры / Порты", "Games / Ports");
        case CAT_HOMEBREW: return "Homebrew";
    }
    return "Switch";
}

static std::string categoryBaseQuery(int idx) {
    switch (idx) {
        case CAT_ALL:      return "Nintendo Switch";
        case CAT_RELEASES: return "Nintendo Switch nro";
        case CAT_PORTS:    return "Nintendo Switch port";
        case CAT_HOMEBREW: return "Nintendo Switch homebrew";
    }
    return "Nintendo Switch";
}

static bool hasWordCI(const std::string& hayLower, const char* word) {
    size_t wlen = std::strlen(word);
    size_t pos = 0;
    while ((pos = hayLower.find(word, pos)) != std::string::npos) {
        bool leftOk = (pos == 0) || !std::isalnum((unsigned char)hayLower[pos - 1]);
        bool rightOk = (pos + wlen >= hayLower.size()) || !std::isalnum((unsigned char)hayLower[pos + wlen]);
        if (leftOk && rightOk) return true;
        pos += wlen;
    }
    return false;
}

static bool isLikelyGamePort(const Repo& r) {
    std::string blob = lowerStr(r.name + " " + r.desc);
    for (const auto& tp : r.topics) blob += " " + lowerStr(tp);
    if (hasWordCI(blob, "port") || hasWordCI(blob, "ports") || hasWordCI(blob, "ported")) return true;
    if (blob.find("recompil") != std::string::npos || blob.find("decomp") != std::string::npos) return true;
    if (hasWordCI(blob, "remake")) return true;
    return false;
}

// ---------- Version Comparison ----------

static std::vector<int> parseVer(const std::string& v) {
    std::vector<int> r;
    size_t i = 0;
    while (i < v.size() && !(v[i] >= '0' && v[i] <= '9')) i++;
    int cur = 0;
    bool has = false;
    for (; i < v.size(); i++) {
        char c = v[i];
        if (c >= '0' && c <= '9') { cur = cur * 10 + (c - '0'); has = true; }
        else if (c == '.' || c == '-' || c == '_') {
            if (has) { r.push_back(cur); cur = 0; has = false; }
            if (c != '.') break;
        } else break;
    }
    if (has) r.push_back(cur);
    return r;
}

static bool isNewerVer(const std::string& candidate, const std::string& current) {
    if (candidate.empty() || current.empty() || candidate == current) return false;
    std::vector<int> x = parseVer(candidate), y = parseVer(current);
    if (x.empty() || y.empty()) return candidate != current;
    size_t n = std::max(x.size(), y.size());
    for (size_t i = 0; i < n; i++) {
        int xi = i < x.size() ? x[i] : 0;
        int yi = i < y.size() ? y[i] : 0;
        if (xi != yi) return xi > yi;
    }
    return false;
}

// ---------- Time Formatting ----------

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
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &ts)) &&
            R_SUCCEEDED(timeToCalendarTimeWithMyRule(ts, &cal, &info)))
            return (int)cal.year;
    }
    const char* d = __DATE__;
    return std::atoi(d + 7);
}

static std::string todayIsoDate() {
    if (timeOk) {
        u64 ts = 0;
        TimeCalendarTime cal;
        TimeCalendarAdditionalInfo info;
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &ts)) &&
            R_SUCCEEDED(timeToCalendarTimeWithMyRule(ts, &cal, &info))) {
            char b[16];
            snprintf(b, sizeof(b), "%04d-%02d-%02d", (int)cal.year, (int)cal.month, (int)cal.day);
            return b;
        }
    }
    return "";
}

static std::string fmtTime(const std::string& iso) {
    int Y, M, D, h, mi, sec;
    if (iso.size() < 19 || sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &mi, &sec) != 6)
        return dayPart(iso);
    char b[48];
    if (timeOk) {
        u64 ts = (u64)(daysFromCivil(Y, (unsigned)M, (unsigned)D) * 86400LL + h * 3600 + mi * 60 + sec);
        TimeCalendarTime cal;
        TimeCalendarAdditionalInfo info;
        if (R_SUCCEEDED(timeToCalendarTimeWithMyRule(ts, &cal, &info))) {
            u64 nowTs = 0;
            TimeCalendarTime nowCal{};
            TimeCalendarAdditionalInfo nowInfo{};
            if (R_SUCCEEDED(timeGetCurrentTime(TimeType_UserSystemClock, &nowTs)) &&
                R_SUCCEEDED(timeToCalendarTimeWithMyRule(nowTs, &nowCal, &nowInfo))) {
                if (cal.year == nowCal.year && cal.month == nowCal.month && cal.day == nowCal.day) {
                    snprintf(b, sizeof(b), "%s %02d:%02d", gLang == 0 ? "Сегодня" : "Today", (int)cal.hour, (int)cal.minute);
                    return b;
                }
            }
            snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d", (int)cal.year, (int)cal.month, (int)cal.day, (int)cal.hour, (int)cal.minute);
            return b;
        }
    }
    snprintf(b, sizeof(b), "%04d-%02d-%02d %02d:%02d", Y, M, D, h, mi);
    return b;
}

// ---------- Logging & Settings ----------

static void logLine(const char* s) {
    FILE* f = fopen("sdmc:/ghbrowser_log.txt", "a");
    if (f) { fprintf(f, "%s\n", s); fclose(f); }
}

static void addHistory(const std::string& q) {
    if (q.empty()) return;
    gHistory.erase(std::remove(gHistory.begin(), gHistory.end(), q), gHistory.end());
    gHistory.insert(gHistory.begin(), q);
    if (gHistory.size() > 20) gHistory.resize(20);
}

static Repo* findFav(const std::string& fullName) {
    std::string key = lowerStr(fullName);
    for (auto& r : gFavs) if (lowerStr(r.name) == key) return &r;
    return nullptr;
}

static bool isFavName(const std::string& fullName) {
    return findFav(fullName) != nullptr;
}

static bool isFavUnread(const Repo& f) {
    bool updUnread = !f.updated.empty() && !f.seenUpdated.empty() &&
                     f.updated.substr(0, 16) > f.seenUpdated.substr(0, 16);
    bool tagUnread = !f.latestTag.empty() && f.latestTag != f.seenTag && !f.seenTag.empty();
    return updUnread || tagUnread;
}

static int countUnreadFavs() {
    int cnt = 0;
    for (const auto& f : gFavs) if (isFavUnread(f)) cnt++;
    return cnt;
}

static const InstalledInfo* findInstalled(const std::string& fullName) {
    auto it = gInstalled.find(lowerStr(fullName));
    return it == gInstalled.end() ? nullptr : &it->second;
}

static bool saveSettings() {
    ensureDirs("sdmc:/switch/ghbrowser");
    json j;
    j["language"] = gLang == 0 ? "ru" : "en";
    j["theme"] = gThemeId == THEME_SWITCH_DARK ? "switch_dark" : "github_dark";
    j["download_dir"] = gSet.dir;
    j["global_search"] = gSet.globalSearch;
    j["github_token"] = gGithubToken;
    j["github_user"] = gGithubUser;
    if (!gOauthClientId.empty()) j["oauth_client_id"] = gOauthClientId;
    j["history"] = gHistory;

    json fa = json::array();
    for (const auto& r : gFavs) {
        json o;
        o["name"] = r.name;
        o["desc"] = r.desc;
        o["updated"] = r.updated;
        o["seen_updated"] = r.seenUpdated.empty() ? r.updated : r.seenUpdated;
        o["url"] = r.url;
        o["stars"] = r.stars;
        o["lang"] = r.lang;
        o["latest_tag"] = r.latestTag;
        o["seen_tag"] = r.seenTag;
        fa.push_back(o);
    }
    j["favorites"] = fa;

    json inst = json::object();
    for (const auto& kv : gInstalled) {
        json io;
        io["tag"] = kv.second.tag;
        io["asset"] = kv.second.asset;
        io["path"] = kv.second.path;
        io["date"] = kv.second.date;
        inst[kv.first] = io;
    }
    j["installed"] = inst;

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

    std::string l = jStr(j, "language");
    if (l == "ru") gLang = 0;
    else if (l == "en") gLang = 1;

    std::string th = jStr(j, "theme");
    if (th == "switch_dark") gThemeId = THEME_SWITCH_DARK;
    else if (th == "github_dark") gThemeId = THEME_GITHUB_DARK;

    std::string dir = jStr(j, "download_dir");
    if (!dir.empty()) gSet.dir = dir;
    if (j.contains("global_search") && j["global_search"].is_boolean())
        gSet.globalSearch = j["global_search"].get<bool>();

    gGithubToken = trimStr(jStr(j, "github_token"));
    setGithubTokenSnapshot(gGithubToken);
    gGithubUser = trimStr(jStr(j, "github_user"));
    gOauthClientId = trimStr(jStr(j, "oauth_client_id"));

    if (j.contains("favorites") && j["favorites"].is_array()) {
        gFavs.clear();
        for (auto& o : j["favorites"]) {
            Repo r;
            r.name = jStr(o, "name");
            r.desc = sanitizeUtf8(jStr(o, "desc"));
            r.updated = jStr(o, "updated");
            r.seenUpdated = jStr(o, "seen_updated");
            if (r.seenUpdated.empty()) r.seenUpdated = r.updated;
            r.url = jStr(o, "url");
            r.lang = jStr(o, "lang");
            r.latestTag = jStr(o, "latest_tag");
            r.seenTag = jStr(o, "seen_tag");
            if (r.seenTag.empty()) r.seenTag = r.latestTag;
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
    if (j.contains("installed") && j["installed"].is_object()) {
        gInstalled.clear();
        for (auto it = j["installed"].begin(); it != j["installed"].end(); ++it) {
            if (!it.value().is_object()) continue;
            InstalledInfo ii;
            ii.tag = jStr(it.value(), "tag");
            ii.asset = jStr(it.value(), "asset");
            ii.path = jStr(it.value(), "path");
            ii.date = jStr(it.value(), "date");
            if (!ii.tag.empty()) gInstalled[lowerStr(it.key())] = ii;
        }
    }
    return true;
}

static void recordInstalled(const Repo& repo, const std::string& tag, const std::string& assetName, const std::string& dstPath) {
    if (repo.name.empty() || tag.empty()) return;
    InstalledInfo ii;
    ii.tag = tag;
    ii.asset = assetName;
    ii.path = dstPath;
    ii.date = todayIsoDate();
    gInstalled[lowerStr(repo.name)] = ii;
    saveSettings();
}

static void markFavSeen(const std::string& repoName, const std::string& latestTag = "") {
    Repo* f = findFav(repoName);
    if (!f) return;
    bool changed = false;
    if (!f->updated.empty() && f->seenUpdated != f->updated) {
        f->seenUpdated = f->updated;
        changed = true;
    }
    if (!latestTag.empty() && f->latestTag != latestTag) {
        f->latestTag = latestTag;
        changed = true;
    }
    if (!f->latestTag.empty() && f->seenTag != f->latestTag) {
        f->seenTag = f->latestTag;
        changed = true;
    }
    if (changed) saveSettings();
}

static bool askText(const std::string& header, const std::string& initial, std::string& out, int maxLen = 100) {
    SwkbdConfig kbd;
    if (R_FAILED(swkbdCreate(&kbd, 0))) return false;
    swkbdConfigMakePresetDefault(&kbd);
    swkbdConfigSetHeaderText(&kbd, header.c_str());
    swkbdConfigSetGuideText(&kbd, header.c_str());
    swkbdConfigSetInitialText(&kbd, initial.c_str());
    swkbdConfigSetStringLenMax(&kbd, std::min(500, std::max(16, maxLen)));
    char buf[512] = {0};
    Result rc = swkbdShow(&kbd, buf, sizeof(buf));
    swkbdClose(&kbd);
    if (R_FAILED(rc)) return false;
    out = buf;
    return true;
}

// ---------- SDL Typography & Layout Constants ----------

static const int SW = 1280, SH = 720;
static const int HEADER_H = 56;
static const int TABBAR_H = 44;
static const int FOOTER_H = 58;
static const int X0 = 36, CW = 1192;
static const int BTN_H = 50;

static SDL_Window* win = nullptr;
static SDL_Renderer* ren = nullptr;
static SDL_Texture* gAppIconSmallTex = nullptr;
static SDL_Texture* gAppIconLargeTex = nullptr;
static PadState pad;
static PlFontData fontData;
static std::map<int, TTF_Font*> fonts;

static TTF_Font* getFont(int size, int style = 0) {
    int key = size * 4 + style;
    auto it = fonts.find(key);
    if (it != fonts.end()) return it->second;
    TTF_Font* f = nullptr;
    if (fontData.address)
        f = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, (int)fontData.size), 1, size);
    if (f) TTF_SetFontStyle(f, style ? TTF_STYLE_BOLD : TTF_STYLE_NORMAL);
    fonts[key] = f;
    return f;
}

struct Tex { SDL_Texture* t = nullptr; int w = 0, h = 0; };
static std::map<std::string, Tex> texCache;
static long long texBytes = 0;

static void clearTexCache() {
    for (auto& kv : texCache) if (kv.second.t) SDL_DestroyTexture(kv.second.t);
    texCache.clear();
    texBytes = 0;
}

static Tex getText(const std::string& s, int size, SDL_Color c, int wrap = 0, int style = 0) {
    if (s.empty()) return {nullptr, 0, size + 4};
    char kb[72];
    snprintf(kb, sizeof(kb), "%d|%d|%d|%02x%02x%02x|", size, wrap, style, c.r, c.g, c.b);
    std::string key = std::string(kb) + s;
    auto it = texCache.find(key);
    if (it != texCache.end()) return it->second;
    if (texCache.size() > 650 || texBytes > 48LL * 1024 * 1024) clearTexCache();

    TTF_Font* f = getFont(size, style);
    SDL_Surface* sf = nullptr;
    if (f) {
        sf = wrap > 0 ? TTF_RenderUTF8_Blended_Wrapped(f, s.c_str(), c, wrap)
                      : TTF_RenderUTF8_Blended(f, s.c_str(), c);
    }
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
    if (s.empty()) return 0;
    Tex t = getText(s, size, c, wrap, style);
    if (t.t) {
        SDL_Rect r = {x, y, t.w, t.h};
        SDL_RenderCopy(ren, t.t, nullptr, &r);
    }
    return t.h;
}

static std::string fitText(const std::string& s, int size, int maxW, int style = 0) {
    if (s.empty() || maxW <= 10) return "";
    TTF_Font* f = getFont(size, style);
    if (!f) return s;
    std::string t = s.size() > 240 ? cutUtf8(s, 240) : s;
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
    return "";
}

// Draws a small pill badge and returns its total width
static int drawBadgePill(const std::string& label, int x, int y, int h, SDL_Color bg, SDL_Color fg,
                         IconId icon = ICON_NONE, int fontSize = 15) {
    Tex tt = getText(label, fontSize, fg, 0, 1);
    int iconW = (icon != ICON_NONE) ? 18 : 0;
    int padX = 10;
    int w = padX * 2 + iconW + tt.w;
    uiFillRound(ren, x, y, w, h, h / 2, bg);
    int cx = x + padX;
    if (icon != ICON_NONE) {
        uiDrawIcon(ren, icon, cx + 6, y + h / 2, 14, fg);
        cx += iconW;
    }
    drawText(label, fontSize, fg, cx, y + (h - tt.h) / 2, 0, 1);
    return w;
}

// Draws a Nintendo Switch controller key prompt badge (e.g. (A), [ZL], (-)) and returns width
static int drawKeyPrompt(const std::string& key, const std::string& label, IconId icon, int x, int cy) {
    const Palette& pal = curTheme();
    bool roundBtn = (key.size() == 1);
    Tex kt = getText(key, 15, pal.keyText, 0, 1);
    int kw = roundBtn ? 26 : std::max(32, kt.w + 14);
    int kh = 26;
    uiFillRound(ren, x, cy - kh / 2, kw, kh, roundBtn ? 13 : 8, pal.keyBg);
    drawText(key, 15, pal.keyText, x + (kw - kt.w) / 2, cy - kt.h / 2, 0, 1);
    int curX = x + kw + 7;
    if (icon != ICON_NONE) {
        uiDrawIcon(ren, icon, curX + 8, cy, 17, pal.textSecondary);
        curX += 20;
    }
    Tex lt = getText(label, 17, pal.textPrimary);
    drawText(label, 17, pal.textPrimary, curX, cy - lt.h / 2);
    return (curX + lt.w) - x;
}

// ---------- Full-Screen Status & Progress Screens ----------

static void drawLoadingOverlay(const std::string& msg, const std::string& sub = "") {
    const Palette& pal = curTheme();
    SDL_SetRenderDrawColor(ren, pal.bg.r, pal.bg.g, pal.bg.b, 255);
    SDL_RenderClear(ren);

    int cw = 640, ch = sub.empty() ? 130 : 164;
    int cx = (SW - cw) / 2, cy = (SH - ch) / 2;
    uiFillRound(ren, cx, cy, cw, ch, 16, pal.cardBg);
    uiStrokeRound(ren, cx, cy, cw, ch, 16, 2, pal.cardBorder);

    std::string m = fitText(msg, 26, cw - 48, 1);
    Tex t = getText(m, 26, pal.textPrimary, 0, 1);
    drawText(m, 26, pal.textPrimary, cx + (cw - t.w) / 2, cy + (sub.empty() ? (ch - t.h) / 2 : 34), 0, 1);
    if (!sub.empty()) {
        std::string s = fitText(sub, 18, cw - 48);
        Tex st = getText(s, 18, pal.textSecondary);
        drawText(s, 18, pal.textSecondary, cx + (cw - st.w) / 2, cy + 94);
    }
    SDL_RenderPresent(ren);
}

static void drawProgressScreen(const std::string& title, const std::string& itemName, double frac, const std::string& stats) {
    const Palette& pal = curTheme();
    SDL_SetRenderDrawColor(ren, pal.bg.r, pal.bg.g, pal.bg.b, 255);
    SDL_RenderClear(ren);

    int cw = 920, ch = 280;
    int cx = (SW - cw) / 2, cy = (SH - ch) / 2;
    uiFillRound(ren, cx, cy, cw, ch, 18, pal.cardBg);
    uiStrokeRound(ren, cx, cy, cw, ch, 18, 2, pal.cardBorder);

    drawText(title, 28, pal.textPrimary, cx + 36, cy + 32, 0, 1);
    drawText(fitText(itemName, 20, cw - 72), 20, pal.accent, cx + 36, cy + 78);

    int bx = cx + 36, by = cy + 126, bw = cw - 72, bh = 26;
    uiFillRound(ren, bx, by, bw, bh, 13, pal.pillBg);
    frac = std::max(0.0, std::min(1.0, frac));
    int fillW = (int)(bw * frac);
    if (fillW > 0) uiFillRound(ren, bx, by, std::max(26, fillW), bh, 13, pal.accent);

    drawText(stats, 20, pal.textPrimary, bx, by + 44);
    drawKeyPrompt("B", T("Отмена", "Cancel"), ICON_NONE, bx, cy + ch - 34);
    SDL_RenderPresent(ren);
}

struct DlCtx { std::string title, name; };

static int dlProgressCb(void* p, curl_off_t dt, curl_off_t dn, curl_off_t, curl_off_t) {
    static Uint32 last = 0;
    padUpdate(&pad);
    if (padGetButtonsDown(&pad) & HidNpadButton_B) return 1;
    Uint32 now = SDL_GetTicks();
    if (now - last < 80) return 0;
    last = now;
    DlCtx* ctx = (DlCtx*)p;
    double frac = dt > 0 ? (double)dn / (double)dt : 0.0;
    char stats[96];
    if (dt > 0) snprintf(stats, sizeof(stats), "%d%%   •   %.2f / %.2f MB", (int)(frac * 100), dn / 1048576.0, dt / 1048576.0);
    else snprintf(stats, sizeof(stats), "%.2f MB", dn / 1048576.0);
    drawProgressScreen(ctx->title, ctx->name, frac, stats);
    return 0;
}

// ---------- Markdown Processing ----------

static std::string decodeEntities(std::string s) {
    static const char* from[] = {"&nbsp;", "&amp;", "&lt;", "&gt;", "&quot;", "&#39;", "&mdash;", "&ndash;"};
    static const char* to[]   = {" ",      "&",     "<",    ">",    "\"",     "'",     "—",       "–"};
    for (int k = 0; k < 8; k++) {
        size_t pos = 0;
        std::string f = from[k];
        while ((pos = s.find(f, pos)) != std::string::npos) {
            s.replace(pos, f.size(), to[k]);
            pos += std::strlen(to[k]);
        }
    }
    return s;
}

// Fixed stripInline: preserves `<tags>` and `*` inside inline backticks `...`, and only strips real HTML tags!
static std::string stripInline(const std::string& rawLine) {
    std::string line = sanitizeUtf8(rawLine);
    std::string r;
    size_t i = 0, n = line.size();
    while (i < n) {
        char c = line[i];
        // Inline code `...`: preserve contents verbatim!
        if (c == '`') {
            size_t endTick = line.find('`', i + 1);
            if (endTick != std::string::npos) {
                r += line.substr(i + 1, endTick - i - 1);
                i = endTick + 1;
                continue;
            }
            i++;
            continue;
        }
        // Only strip `<...>` if it looks like an actual HTML tag (`<a...`, `</p>`, `<!--...-->`, `<br/>`)
        if (c == '<' && i + 1 < n) {
            char next = line[i + 1];
            if (std::isalpha((unsigned char)next) || next == '/' || next == '!') {
                size_t e = line.find('>', i + 1);
                if (e != std::string::npos && e - i < 320 && line.find('`', i + 1) > e) {
                    i = e + 1;
                    continue;
                }
            }
        }
        // Image syntax ![alt](url)
        if (c == '!' && i + 1 < n && line[i + 1] == '[') {
            size_t cb = line.find("](", i);
            size_t pe = (cb == std::string::npos) ? std::string::npos : line.find(')', cb + 2);
            if (pe != std::string::npos) { i = pe + 1; continue; }
        }
        // Link syntax [label](url) -> label
        if (c == '[') {
            size_t cb = line.find("](", i);
            size_t pe = (cb == std::string::npos) ? std::string::npos : line.find(')', cb + 2);
            if (pe != std::string::npos && cb - i < 200) {
                r += stripInline(line.substr(i + 1, cb - i - 1));
                i = pe + 1;
                continue;
            }
        }
        if (c == '*') { i++; continue; }
        r += c;
        i++;
    }
    return trimStr(decodeEntities(r));
}

static std::string cleanMarkdownPreview(const std::string& in) {
    std::istringstream ss(in);
    std::string line, out;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find("[![") != std::string::npos) continue;
        if (line.rfind("```", 0) == 0) continue;
        std::string t = trimStr(line);
        if (t.empty() || t.find_first_not_of("-=_* ") == std::string::npos) continue;
        while (!t.empty() && (t[0] == '#' || t[0] == '>')) t = trimStr(t.substr(1));
        if (t.rfind("[!", 0) == 0) continue;
        t = stripInline(t);
        if (t.empty()) continue;
        if (!out.empty()) out += " • ";
        out += t;
        if (out.size() > 260) break;
    }
    return out;
}

static void extractImages(std::string& line, std::vector<std::string>& urls) {
    std::string out;
    size_t i = 0;
    while (i < line.size()) {
        // Handle linked image [![alt](img)](href) and plain ![alt](img)
        if (line.compare(i, 3, "[![") == 0) {
            size_t cb = line.find("](", i + 2);
            size_t pe = cb == std::string::npos ? std::string::npos : line.find(')', cb + 2);
            if (pe != std::string::npos) {
                std::string u = line.substr(cb + 2, pe - cb - 2);
                size_t sp = u.find(' ');
                if (sp != std::string::npos) u = u.substr(0, sp);
                urls.push_back(u);
                size_t linkMid = line.find("](", pe + 1);
                size_t linkEnd = (linkMid == pe + 1) ? line.find(')', linkMid + 2) : std::string::npos;
                i = (linkEnd != std::string::npos) ? linkEnd + 1 : pe + 1;
                continue;
            }
        }
        if (line.compare(i, 2, "![") == 0) {
            size_t cb = line.find("](", i);
            size_t pe = cb == std::string::npos ? std::string::npos : line.find(')', cb + 2);
            if (pe != std::string::npos) {
                std::string u = line.substr(cb + 2, pe - cb - 2);
                size_t sp = u.find(' ');
                if (sp != std::string::npos) u = u.substr(0, sp);
                urls.push_back(u);
                i = pe + 1;
                continue;
            }
        }
        // Case-insensitive <img ... src="...">
        if (i + 4 < line.size() && line[i] == '<' &&
            std::tolower((unsigned char)line[i + 1]) == 'i' &&
            std::tolower((unsigned char)line[i + 2]) == 'm' &&
            std::tolower((unsigned char)line[i + 3]) == 'g' &&
            std::isspace((unsigned char)line[i + 4])) {
            size_t e = line.find('>', i);
            if (e != std::string::npos) {
                std::string tag = line.substr(i, e - i);
                std::string ltag = lowerStr(tag);
                size_t s = ltag.find("src=");
                if (s != std::string::npos && s + 5 < tag.size()) {
                    char q = tag[s + 4];
                    if (q == '"' || q == '\'') {
                        size_t e2 = tag.find(q, s + 5);
                        if (e2 != std::string::npos) urls.push_back(tag.substr(s + 5, e2 - s - 5));
                    } else {
                        size_t e2 = tag.find_first_of(" \t/>", s + 4);
                        urls.push_back(tag.substr(s + 4, e2 == std::string::npos ? std::string::npos : e2 - (s + 4)));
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

// ---------- GitHub Search (GraphQL Turbo + REST Fallback) & Releases ----------

struct FeedQueryParams {
    int category = 0;
    int sort = 0;
    bool globalSearch = false;
    std::string query;
    std::string token;
};

static std::string buildEffectiveQueryFor(const FeedQueryParams& qp) {
    if (qp.globalSearch && !qp.query.empty()) return qp.query;
    std::string base = categoryBaseQuery(qp.category);
    if (!qp.query.empty()) base += " " + qp.query;
    return base;
}

static Repo parseRestRepo(const json& it) {
    Repo r;
    r.name = jStr(it, "full_name");
    r.desc = sanitizeUtf8(jStr(it, "description"));
    r.updated = jStr(it, "pushed_at");
    if (r.updated.empty()) r.updated = jStr(it, "updated_at");
    r.url = jStr(it, "html_url");
    r.lang = jStr(it, "language");
    r.defaultBranch = jStr(it, "default_branch");
    if (r.defaultBranch.empty()) r.defaultBranch = "HEAD";
    if (it.contains("license") && it["license"].is_object()) {
        std::string spdx = jStr(it["license"], "spdx_id");
        if (!spdx.empty() && spdx != "NOASSERTION") r.license = spdx;
    }
    if (it.contains("topics") && it["topics"].is_array()) {
        for (const auto& tp : it["topics"]) {
            if (tp.is_string() && r.topics.size() < 6) r.topics.push_back(tp.get<std::string>());
        }
    }
    r.stars = (it.contains("stargazers_count") && it["stargazers_count"].is_number()) ? it["stargazers_count"].get<int>() : 0;
    r.forks = (it.contains("forks_count") && it["forks_count"].is_number()) ? it["forks_count"].get<int>() : 0;
    r.archived = (it.contains("archived") && it["archived"].is_boolean()) ? it["archived"].get<bool>() : false;
    r.isFork = (it.contains("fork") && it["fork"].is_boolean()) ? it["fork"].get<bool>() : false;
    return r;
}

static std::mutex gGqlCacheMtx;
static std::map<std::string, std::pair<std::string, Uint32>> gGqlCache;

static void clearGqlCache() {
    std::lock_guard<std::mutex> lk(gGqlCacheMtx);
    gGqlCache.clear();
}

static bool fetchReposGraphQL(const FeedQueryParams& qp, std::vector<Repo>& repos,
                              std::string& cursor, bool& hasMore, bool forceRefresh,
                              std::string& err, std::atomic<bool>* cancelFlag) {
    if (qp.token.empty()) return false;
    if (forceRefresh) clearGqlCache();

    std::string q = buildEffectiveQueryFor(qp);
    if (qp.category == CAT_RELEASES && !qp.globalSearch) {
        // On "With Releases" tab with GraphQL, search broader Switch repos and filter to actual releases > 0!
        q = "Nintendo Switch";
        if (!qp.query.empty()) q += " " + qp.query;
    }
    if (qp.sort == 0) q += " sort:updated-desc";
    else if (qp.sort == 1) q += " sort:stars-desc";

    int pageSz = (!qp.globalSearch && (qp.category == CAT_RELEASES || qp.category == CAT_HOMEBREW)) ? 45 : 30;
    std::string gql =
        "query($q:String!, $after:String, $n:Int!) {"
        "  rateLimit { limit remaining resetAt }"
        "  search(query:$q, type:REPOSITORY, first:$n, after:$after) {"
        "    pageInfo { hasNextPage endCursor }"
        "    nodes {"
        "      ... on Repository {"
        "        nameWithOwner description pushedAt updatedAt url isArchived isFork"
        "        stargazerCount forkCount"
        "        defaultBranchRef { name }"
        "        primaryLanguage { name }"
        "        licenseInfo { spdxId }"
        "        repositoryTopics(first:6) { nodes { topic { name } } }"
        "        latestRelease { tagName }"
        "        releases { totalCount }"
        "      }"
        "    }"
        "  }"
        "}";

    json payload;
    payload["query"] = gql;
    json vars;
    vars["q"] = q;
    vars["n"] = pageSz;
    if (!cursor.empty()) vars["after"] = cursor;
    else vars["after"] = nullptr;
    payload["variables"] = vars;

    std::string cacheKey = payload.dump();
    std::string resp;

    if (!forceRefresh) {
        std::lock_guard<std::mutex> lk(gGqlCacheMtx);
        auto it = gGqlCache.find(cacheKey);
        if (it != gGqlCache.end() && (SDL_GetTicks() - it->second.second) < 5 * 60 * 1000) {
            resp = it->second.first;
        }
    }
    if (resp.empty()) {
        if (!httpPostJson("https://api.github.com/graphql", cacheKey, resp, err, qp.token, nullptr, cancelFlag))
            return false;
        std::lock_guard<std::mutex> lk(gGqlCacheMtx);
        if (gGqlCache.size() > 32) gGqlCache.clear();
        gGqlCache[cacheKey] = {resp, SDL_GetTicks()};
    }

    json j = json::parse(resp, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("data") || !j["data"].is_object() ||
        !j["data"].contains("search") || !j["data"]["search"].is_object()) {
        return false;
    }

    if (j["data"].contains("rateLimit") && j["data"]["rateLimit"].is_object()) {
        const auto& rl = j["data"]["rateLimit"];
        if (rl.contains("limit") && rl["limit"].is_number()) gRateLimit.store(rl["limit"].get<int>());
        if (rl.contains("remaining") && rl["remaining"].is_number()) gRateRemaining.store(rl["remaining"].get<int>());
    }

    const auto& sr = j["data"]["search"];
    hasMore = false;
    if (sr.contains("pageInfo") && sr["pageInfo"].is_object()) {
        const auto& pi = sr["pageInfo"];
        hasMore = (pi.contains("hasNextPage") && pi["hasNextPage"].is_boolean()) ? pi["hasNextPage"].get<bool>() : false;
        cursor = jStr(pi, "endCursor");
    }

    if (sr.contains("nodes") && sr["nodes"].is_array()) {
        for (const auto& n : sr["nodes"]) {
            if (!n.is_object()) continue;
            Repo r;
            r.name = jStr(n, "nameWithOwner");
            if (r.name.empty()) continue;
            r.desc = sanitizeUtf8(jStr(n, "description"));
            r.updated = jStr(n, "pushedAt");
            if (r.updated.empty()) r.updated = jStr(n, "updatedAt");
            r.url = jStr(n, "url");
            r.stars = (n.contains("stargazerCount") && n["stargazerCount"].is_number()) ? n["stargazerCount"].get<int>() : 0;
            r.forks = (n.contains("forkCount") && n["forkCount"].is_number()) ? n["forkCount"].get<int>() : 0;
            r.archived = (n.contains("isArchived") && n["isArchived"].is_boolean()) ? n["isArchived"].get<bool>() : false;
            r.isFork = (n.contains("isFork") && n["isFork"].is_boolean()) ? n["isFork"].get<bool>() : false;
            if (n.contains("defaultBranchRef") && n["defaultBranchRef"].is_object())
                r.defaultBranch = jStr(n["defaultBranchRef"], "name");
            if (r.defaultBranch.empty()) r.defaultBranch = "HEAD";
            if (n.contains("primaryLanguage") && n["primaryLanguage"].is_object())
                r.lang = jStr(n["primaryLanguage"], "name");
            if (n.contains("licenseInfo") && n["licenseInfo"].is_object()) {
                std::string spdx = jStr(n["licenseInfo"], "spdxId");
                if (!spdx.empty() && spdx != "NOASSERTION") r.license = spdx;
            }
            if (n.contains("repositoryTopics") && n["repositoryTopics"].is_object() &&
                n["repositoryTopics"].contains("nodes") && n["repositoryTopics"]["nodes"].is_array()) {
                for (const auto& tn : n["repositoryTopics"]["nodes"]) {
                    if (tn.is_object() && tn.contains("topic") && tn["topic"].is_object()) {
                        std::string tname = jStr(tn["topic"], "name");
                        if (!tname.empty() && r.topics.size() < 6) r.topics.push_back(tname);
                    }
                }
            }
            if (n.contains("latestRelease") && n["latestRelease"].is_object())
                r.latestTag = jStr(n["latestRelease"], "tagName");
            if (n.contains("releases") && n["releases"].is_object() &&
                n["releases"].contains("totalCount") && n["releases"]["totalCount"].is_number())
                r.releaseCount = n["releases"]["totalCount"].get<int>();

            if (qp.category == CAT_RELEASES && !qp.globalSearch && r.releaseCount == 0) continue;
            if (qp.category == CAT_HOMEBREW && !qp.globalSearch && isLikelyGamePort(r)) continue;
            repos.push_back(r);
        }
    }
    if (qp.sort == 0) {
        std::stable_sort(repos.begin(), repos.end(), [](const Repo& a, const Repo& b) { return a.updated > b.updated; });
    }
    return true;
}

static bool fetchReposRest(const FeedQueryParams& qp, std::vector<Repo>& repos,
                           int page, bool forceRefresh, std::string& err,
                           std::atomic<bool>* cancelFlag, int* outRawCount = nullptr) {
    int perPage = (!qp.globalSearch && qp.category == CAT_HOMEBREW) ? 45 : 30;
    std::string q = buildEffectiveQueryFor(qp);
    std::string sortPart = qp.sort == 0 ? "&sort=updated&order=desc"
                         : (qp.sort == 1 ? "&sort=stars&order=desc" : "");
    std::string url = "https://api.github.com/search/repositories?q=" + urlEncode(q) +
                      sortPart + "&per_page=" + std::to_string(perPage) + "&page=" + std::to_string(page);

    std::string body;
    if (!httpGet(url, body, err, "Accept: application/vnd.github+json", !forceRefresh, nullptr, cancelFlag))
        return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.contains("items") || !j["items"].is_array()) {
        err = "bad JSON";
        return false;
    }
    int rawCnt = 0;
    for (const auto& it : j["items"]) {
        rawCnt++;
        Repo r = parseRestRepo(it);
        if (r.name.empty()) continue;
        if (qp.category == CAT_HOMEBREW && !qp.globalSearch && isLikelyGamePort(r)) continue;
        repos.push_back(r);
    }
    if (outRawCount) *outRawCount = rawCnt;
    if (qp.sort == 0) {
        std::stable_sort(repos.begin(), repos.end(), [](const Repo& a, const Repo& b) { return a.updated > b.updated; });
    }
    return true;
}

static bool loadReleases(const std::string& full, std::vector<Release>& rels, std::string& err,
                         bool useCache = true, PadState* cancelPad = &pad, std::atomic<bool>* cancelFlag = nullptr) {
    std::string body;
    if (!httpGet("https://api.github.com/repos/" + full + "/releases?per_page=30", body, err,
                 "Accept: application/vnd.github+json", useCache, cancelPad, cancelFlag)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_array()) { err = "bad JSON"; return false; }
    for (const auto& it : j) {
        Release r;
        r.tag = jStr(it, "tag_name");
        r.name = sanitizeUtf8(jStr(it, "name"));
        r.date = jStr(it, "published_at");
        r.body = jStr(it, "body");
        r.prerelease = (it.contains("prerelease") && it["prerelease"].is_boolean()) ? it["prerelease"].get<bool>() : false;
        if (it.contains("assets") && it["assets"].is_array()) {
            for (const auto& a : it["assets"]) {
                Asset as;
                as.name = jStr(a, "name");
                as.url = jStr(a, "browser_download_url");
                as.size = (a.contains("size") && a["size"].is_number()) ? a["size"].get<long long>() : 0;
                if (!as.url.empty()) r.assets.push_back(as);
            }
        }
        rels.push_back(r);
    }
    return true;
}

// ---------- Page & UI Item System ----------

enum Kind {
    K_TEXT = 0,
    K_BUTTON,
    K_REPO_CARD,
    K_REPO_HEADER,
    K_APP_BANNER,
    K_SKELETON,
    K_RULE,
    K_IMAGE
};

struct Item {
    Kind kind = K_TEXT;
    std::string text, right;
    int size = 20;
    SDL_Color col = {255, 255, 255, 255};
    SDL_Color quoteCol = {0, 0, 0, 0};
    int gap = 10;
    int indent = 0;
    bool bold = false, code = false, bar = false, underline = false, field = false;
    bool primaryBtn = false;
    IconId icon = ICON_NONE;
    ImgSlot* img = nullptr;
    Repo cardRepo;
    bool favFresh = false;
    std::function<void()> action;
    std::function<void()> yAction;
    int y = 0, h = 0;
};

struct RepoAsyncJob;
struct ReleasesAsyncJob;

struct Page {
    std::string title;
    std::vector<Item> items;
    int scroll = 0, focus = -1, contentH = 0;
    bool showTabs = false;
    bool feedLoading = false;
    bool feedLoadingMore = false;
    bool isRepoPage = false;
    bool isReleasesPage = false;
    std::shared_ptr<RepoAsyncJob> repoJob;
    std::shared_ptr<ReleasesAsyncJob> releasesJob;
    std::function<void()> yAction;
    std::shared_ptr<ImgLoader> loader;
    std::function<bool(struct Page&)> loadMore;
    std::function<std::string()> titleFn;
    std::string bottomNote;
    int favMode = 0; // 1 = repo page, 2 = favorites list
    bool hasRepo = false;
    Repo repo;
};

static std::vector<Page*> stackPages;
static std::function<void()> deferred;
static std::string toastText;
static Uint32 toastUntil = 0;

// Interactive touch hitboxes in header, tab bar, and footer
static std::vector<SDL_Rect> tabRects;
static SDL_Rect exitBtnRect = {0, 0, 0, 0};
static SDL_Rect sortHeaderRect = {0, 0, 0, 0};
static SDL_Rect authChipRect = {0, 0, 0, 0};
static SDL_Rect yPillRect = {0, 0, 0, 0};
static SDL_Rect xHintRect = {0, 0, 0, 0};
static SDL_Rect bHintRect = {0, 0, 0, 0};
static SDL_Rect minusHintRect = {0, 0, 0, 0};
static SDL_Rect zrHintRect = {0, 0, 0, 0};
static SDL_Rect zlHintRect = {0, 0, 0, 0};

static void toast(const std::string& s, Uint32 ms = 3800) {
    toastText = cutUtf8(sanitizeUtf8(s), 240);
    toastUntil = SDL_GetTicks() + ms;
}

static int viewTop(const Page& p) {
    return p.showTabs ? (HEADER_H + TABBAR_H + 8) : (HEADER_H + 10);
}

static int viewBot() {
    return SH - FOOTER_H - 6;
}

static bool isFocusable(const Item& it) {
    return it.kind == K_BUTTON || it.kind == K_REPO_CARD;
}

static Item& pushItem(Page& p, Kind k) {
    p.items.emplace_back();
    p.items.back().kind = k;
    p.items.back().col = curTheme().textPrimary;
    return p.items.back();
}

static void addText(Page& p, const std::string& s, int size = 20, SDL_Color c = {0, 0, 0, 0}, int gap = 10, bool bold = false) {
    Item& it = pushItem(p, K_TEXT);
    it.text = sanitizeUtf8(s);
    it.size = size;
    it.col = (c.a == 0) ? curTheme().textPrimary : c;
    it.gap = gap;
    it.bold = bold;
}

static Item& addButton(Page& p, const std::string& text, const std::string& right, std::function<void()> act, IconId ic = ICON_NONE) {
    Item& it = pushItem(p, K_BUTTON);
    it.text = sanitizeUtf8(text);
    it.right = sanitizeUtf8(right);
    it.icon = ic;
    it.gap = 10;
    it.action = act;
    return it;
}

static void clampScroll(Page& p) {
    int vh = viewBot() - viewTop(p);
    int mx = std::max(0, p.contentH - vh);
    p.scroll = std::max(0, std::min(p.scroll, mx));
}

static void computeLayout(Page& p) {
    const Palette& pal = curTheme();
    int y = 4;
    for (auto& it : p.items) {
        it.y = y;
        if (it.kind == K_TEXT) {
            int wrapW = CW - it.indent - (it.code ? 28 : 0) - (it.bar ? 22 : 0);
            Tex t = getText(it.text, it.size, it.col, wrapW, it.bold ? 1 : 0);
            it.h = t.h + it.gap + (it.code ? 18 : 0) + (it.underline ? 14 : 0);
        } else if (it.kind == K_BUTTON) {
            it.h = BTN_H + it.gap;
        } else if (it.kind == K_REPO_CARD) {
            std::string d = cutUtf8(it.cardRepo.desc, 190);
            int cardH = 50;
            if (!d.empty()) {
                Tex dt = getText(d, 18, pal.textSecondary, CW - 36);
                cardH += std::min(dt.h, 54) + 12;
            }
            it.h = cardH + it.gap;
        } else if (it.kind == K_REPO_HEADER) {
            int hh = 56; // Title + stats row
            if (!it.cardRepo.desc.empty()) {
                Tex dt = getText(it.cardRepo.desc, 20, pal.textPrimary, CW - 44);
                hh += dt.h + 14;
            }
            if (!it.cardRepo.topics.empty()) hh += 34;
            if (findInstalled(it.cardRepo.name) != nullptr) hh += 32;
            it.h = hh + 18 + it.gap;
        } else if (it.kind == K_APP_BANNER) {
            it.h = 128 + it.gap;
        } else if (it.kind == K_SKELETON) {
            it.h = 210 + it.gap;
        } else if (it.kind == K_RULE) {
            it.h = 22;
        } else if (it.kind == K_IMAGE) {
            int st = it.img->state.load();
            it.h = (st == 4) ? (it.img->h + 16) : (st == 3 ? 0 : 32);
        }
        y += it.h;
    }
    p.contentH = y + 12;
    clampScroll(p);
}

static void layoutPage(Page& p) {
    computeLayout(p);
    p.focus = -1;
    for (size_t i = 0; i < p.items.size(); i++) {
        if (isFocusable(p.items[i])) { p.focus = (int)i; break; }
    }
    p.scroll = 0;
}

static void pushPage(Page* p) {
    layoutPage(*p);
    stackPages.push_back(p);
}

static void replaceTop(Page* np) {
    delete stackPages.back();
    stackPages.back() = np;
}

static void ensureVisible(Page& p) {
    if (p.focus < 0 || p.focus >= (int)p.items.size()) return;
    Item& it = p.items[p.focus];
    int vh = viewBot() - viewTop(p);
    int itemH = it.h - it.gap;
    bool firstBtn = true;
    for (int i = 0; i < p.focus; i++) if (isFocusable(p.items[i])) { firstBtn = false; break; }
    if (firstBtn && it.y < vh / 2) {
        p.scroll = 0;
    } else {
        if (it.y < p.scroll + 8) p.scroll = it.y - 8;
        else if (it.y + itemH > p.scroll + vh - 8) p.scroll = it.y + itemH - vh + 8;
    }
    clampScroll(p);
}

static void moveFocus(Page& p, int dir) {
    bool any = false;
    for (const auto& it : p.items) if (isFocusable(it)) { any = true; break; }
    if (!any) {
        p.scroll += dir * 95;
        clampScroll(p);
        return;
    }
    int i = p.focus + dir;
    while (i >= 0 && i < (int)p.items.size() && !isFocusable(p.items[i])) i += dir;
    if (i >= 0 && i < (int)p.items.size()) {
        p.focus = i;
        ensureVisible(p);
        return;
    }
    if (dir > 0 && p.loadMore) {
        int old = p.focus;
        if (p.loadMore(p)) {
            int j = old + 1;
            while (j < (int)p.items.size() && !isFocusable(p.items[j])) j++;
            if (j < (int)p.items.size()) { p.focus = j; ensureVisible(p); return; }
        }
    }
    p.scroll += dir * 95;
    clampScroll(p);
}

static void pageMove(Page& p, int dir) {
    int vh = viewBot() - viewTop(p);
    int step = vh - 56;
    bool any = false;
    for (const auto& it : p.items) if (isFocusable(it)) { any = true; break; }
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
            if (!isFocusable(p.items[i])) continue;
            int top = p.items[i].y - p.scroll;
            int ih = p.items[i].h - p.items[i].gap;
            if (top >= -4 && top + ih <= vh + 4) { if (first < 0) first = i; last = i; }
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
    if (p.focus >= 0 && p.focus < (int)p.items.size() && p.items[p.focus].yAction)
        return p.items[p.focus].yAction;
    return p.yAction;
}

// Decodes downloaded image bytes into SDL_Texture and preserves scroll position without jumping!
static void pollImages(Page& p) {
    if (!p.loader) return;
    for (auto& it : p.items) {
        if (it.kind != K_IMAGE || !it.img) continue;
        ImgSlot* s = it.img;
        if (s->state.load() != 2) continue;

        int oldH = it.h;
        int itemY = it.y;

        SDL_Surface* sf = nullptr;
        if (gImgBytes.load() < 48LL * 1024 * 1024 && !s->data.empty()) {
            SDL_RWops* rw = SDL_RWFromConstMem(s->data.data(), (int)s->data.size());
            sf = IMG_Load_RW(rw, 1);
        }
        s->data.clear();
        s->data.shrink_to_fit();

        if (!sf || (long long)sf->w * sf->h > 14000000) {
            if (sf) SDL_FreeSurface(sf);
            s->state.store(3);
            computeLayout(p);
            if (itemY < p.scroll && p.scroll > 0) {
                p.scroll = std::max(0, p.scroll + (it.h - oldH));
                clampScroll(p);
            }
            return;
        }

        double sc = std::min(1.0, std::min((double)(CW - 24) / sf->w, 1300.0 / sf->h));
        int nw = std::max(1, (int)(sf->w * sc));
        int nh = std::max(1, (int)(sf->h * sc));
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
        if (s->tex) {
            s->texMem = (long long)use->w * use->h * 4;
            gImgBytes.fetch_add(s->texMem);
        }
        if (use != sf) SDL_FreeSurface(use);
        SDL_FreeSurface(sf);

        s->state.store(s->tex ? 4 : 3);
        computeLayout(p);
        if (itemY < p.scroll && p.scroll > 0) {
            p.scroll = std::max(0, p.scroll + (it.h - oldH));
            clampScroll(p);
        }
        return; // Decode at most 1 texture per frame to keep 60 FPS silky smooth
    }
}

// ---------- Markdown Builder (with GitHub Callouts & Fixed Inline Code) ----------

static void addMarkdownImage(Page& p, ImgLoader* L, const std::string& repoFull, const std::string& branch, const std::string& rawUrl) {
    if (!L || L->slots.size() >= 20 || rawUrl.empty()) return;
    std::string url = resolveGitHubImageUrl(repoFull, branch, rawUrl);
    if (url.empty() || shouldSkipBadgeImage(url)) return;
    L->slots.emplace_back(new ImgSlot());
    L->slots.back()->url = url;
    Item& it = pushItem(p, K_IMAGE);
    it.img = L->slots.back().get();
}

static void buildMarkdown(Page& p, const std::string& md, const std::string& repoFull, const std::string& branch, ImgLoader* L) {
    const Palette& pal = curTheme();
    std::istringstream ss(md);
    std::string line, para, code;
    bool inCode = false;
    int codeLines = 0;
    SDL_Color activeAlertCol = {0, 0, 0, 0};

    auto flushPara = [&]() {
        if (!para.empty()) {
            addText(p, para, 20, pal.textPrimary, 13);
            para.clear();
        }
    };

    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string tl = trimStr(line);
        if (tl.rfind("```", 0) == 0 || tl.rfind("~~~", 0) == 0) {
            if (inCode) {
                if (!code.empty()) {
                    Item& it = pushItem(p, K_TEXT);
                    it.text = sanitizeUtf8(code);
                    it.size = 17;
                    it.col = pal.textPrimary;
                    it.code = true;
                    it.gap = 14;
                }
                code.clear(); codeLines = 0; inCode = false;
            } else {
                flushPara();
                inCode = true;
            }
            continue;
        }
        if (inCode) {
            if (codeLines < 90) {
                if (!code.empty()) code += "\n";
                code += line;
                codeLines++;
            }
            continue;
        }

        std::vector<std::string> imgs;
        extractImages(line, imgs);
        if (!imgs.empty()) {
            flushPara();
            for (const auto& u : imgs) addMarkdownImage(p, L, repoFull, branch, u);
        }

        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) {
            flushPara();
            activeAlertCol = {0, 0, 0, 0};
            continue;
        }
        int lead = 0;
        for (size_t k = 0; k < a; k++) lead += line[k] == '\t' ? 4 : 1;
        std::string t = line.substr(a);

        if (t[0] != '>') activeAlertCol = {0, 0, 0, 0};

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
            std::string text = stripInline(t[0] == '#' ? t.substr(hl + 1) : t);
            if (!text.empty()) {
                static const int sizes[7] = {20, 32, 28, 24, 22, 20, 19};
                Item& it = pushItem(p, K_TEXT);
                it.text = text;
                it.size = sizes[hl];
                it.bold = true;
                it.gap = 12;
                it.underline = (hl <= 2);
                it.col = pal.textPrimary;
            }
            continue;
        }

        if (t[0] == '>') {
            flushPara();
            std::string rawQ = trimStr(t.substr(1));
            if (rawQ.rfind("[!", 0) == 0) {
                std::string upper = rawQ;
                for (char& ch : upper) ch = (char)std::toupper((unsigned char)ch);
                std::string label;
                if (upper.rfind("[!NOTE]", 0) == 0) { activeAlertCol = pal.accent; label = T("Примечание", "Note"); }
                else if (upper.rfind("[!TIP]", 0) == 0) { activeAlertCol = pal.green; label = T("Совет", "Tip"); }
                else if (upper.rfind("[!IMPORTANT]", 0) == 0) { activeAlertCol = pal.pink; label = T("Важно", "Important"); }
                else if (upper.rfind("[!WARNING]", 0) == 0) { activeAlertCol = pal.gold; label = T("Внимание", "Warning"); }
                else if (upper.rfind("[!CAUTION]", 0) == 0) { activeAlertCol = pal.red; label = T("Осторожно", "Caution"); }
                if (!label.empty()) {
                    Item& it = pushItem(p, K_TEXT);
                    it.text = label;
                    it.size = 19;
                    it.bold = true;
                    it.col = activeAlertCol;
                    it.quoteCol = activeAlertCol;
                    it.bar = true;
                    it.gap = 4;
                    continue;
                }
            }
            std::string q = stripInline(rawQ);
            if (!q.empty()) {
                Item& it = pushItem(p, K_TEXT);
                it.text = q;
                it.size = 19;
                it.col = (activeAlertCol.a != 0) ? pal.textPrimary : pal.textSecondary;
                it.quoteCol = activeAlertCol;
                it.bar = true;
                it.gap = 6;
            }
            continue;
        }

        bool bullet = t.size() > 2 && (t[0] == '-' || t[0] == '*' || t[0] == '+') && t[1] == ' ';
        size_t d = 0;
        while (d < t.size() && std::isdigit((unsigned char)t[d])) d++;
        bool num = d > 0 && d + 1 < t.size() && t[d] == '.' && t[d + 1] == ' ';
        if (bullet || num) {
            flushPara();
            std::string body = stripInline(t.substr(bullet ? 2 : d + 2));
            if (!body.empty()) {
                Item& it = pushItem(p, K_TEXT);
                it.text = (bullet ? std::string("\xE2\x80\xA2 ") : t.substr(0, d + 1) + " ") + body;
                it.size = 20;
                it.col = pal.textPrimary;
                it.indent = 20 + (lead / 2) * 22;
                it.gap = 6;
            }
            continue;
        }

        if (t[0] == '|') {
            flushPara();
            if (t.find_first_not_of("|-: \t") == std::string::npos) continue;
            std::string row, cell;
            std::istringstream cs(t);
            while (std::getline(cs, cell, '|')) {
                std::string c = stripInline(cell);
                if (c.empty()) continue;
                if (!row.empty()) row += "   |   ";
                row += c;
            }
            if (!row.empty()) {
                Item& it = pushItem(p, K_TEXT);
                it.text = row;
                it.size = 18;
                it.gap = 5;
                it.col = pal.textSecondary;
            }
            continue;
        }

        std::string c = stripInline(t);
        if (c.empty()) continue;
        if (!para.empty()) para += " ";
        para += c;
    }
    if (inCode && !code.empty()) {
        Item& it = pushItem(p, K_TEXT);
        it.text = sanitizeUtf8(code);
        it.size = 17;
        it.col = pal.textPrimary;
        it.code = true;
        it.gap = 14;
    }
    flushPara();
}

// ---------- Page Renderer (Header, Tabs, Cards, Repo Header, Footer) ----------

static void drawRepoCardItem(const Item& it, int y, bool focused) {
    const Palette& pal = curTheme();
    int ch = it.h - it.gap;
    const Repo& r = it.cardRepo;

    uiFillRound(ren, X0, y, CW, ch, 12, focused ? pal.cardFocusBg : pal.cardBg);
    if (focused) {
        uiStrokeRound(ren, X0 - 2, y - 2, CW + 4, ch + 4, 14, 3, pal.focusRing);
    } else {
        uiStrokeRound(ren, X0, y, CW, ch, 12, 1, pal.cardBorder);
    }

    // Right side metadata: [● Lang] [★ Stars] [Timestamp]
    int rightX = X0 + CW - 18;
    std::string dtStr = fmtTime(r.updated);
    Tex dtTex = getText(dtStr, 17, pal.textMuted);
    rightX -= dtTex.w;
    drawText(dtStr, 17, pal.textMuted, rightX, y + 15);
    rightX -= 16;

    if (r.stars > 0) {
        std::string stStr = std::to_string(r.stars);
        Tex stTex = getText(stStr, 17, pal.gold, 0, 1);
        rightX -= stTex.w;
        drawText(stStr, 17, pal.gold, rightX, y + 15, 0, 1);
        rightX -= 18;
        uiDrawIcon(ren, ICON_STAR, rightX + 6, y + 24, 15, pal.gold);
        rightX -= 14;
    }

    if (!r.lang.empty()) {
        std::string lg = fitText(r.lang, 16, 110);
        Tex lgTex = getText(lg, 16, pal.textSecondary);
        rightX -= lgTex.w;
        drawText(lg, 16, pal.textSecondary, rightX, y + 16);
        rightX -= 14;
        SDL_Color lc = languageColor(r.lang);
        uiFillRound(ren, rightX, y + 20, 10, 10, 5, lc);
        rightX -= 14;
    }

    // Left side: owner / repo-name + badges
    int lx = X0 + 18;
    std::string owner = repoOwnerOf(r.name);
    std::string shortName = repoShortOf(r.name);
    int maxTitleW = std::max(160, rightX - lx - 170);

    if (!owner.empty()) {
        std::string ow = fitText(owner + " / ", 21, maxTitleW / 2);
        Tex owT = getText(ow, 21, pal.textSecondary);
        drawText(ow, 21, pal.textSecondary, lx, y + 12);
        lx += owT.w;
        maxTitleW = std::max(80, maxTitleW - owT.w);
    }
    std::string rn = fitText(shortName, 22, maxTitleW, 1);
    Tex rnT = getText(rn, 22, pal.textPrimary, 0, 1);
    drawText(rn, 22, pal.textPrimary, lx, y + 11, 0, 1);
    lx += rnT.w + 12;

    if (isFavName(r.name)) {
        uiDrawIcon(ren, ICON_HEART_FILL, lx + 8, y + 24, 16, pal.pink);
        lx += 24;
    }

    if (it.favFresh && lx + 85 < rightX) {
        lx += drawBadgePill(T("НОВОЕ", "NEW"), lx, y + 12, 24, pal.greenSoftBg, pal.green) + 8;
    }

    const InstalledInfo* inst = findInstalled(r.name);
    if (inst && !r.latestTag.empty() && isNewerVer(r.latestTag, inst->tag)) {
        if (lx + 120 < rightX) {
            std::string b = inst->tag + " -> " + r.latestTag;
            lx += drawBadgePill(fitText(b, 14, rightX - lx - 28, 1), lx, y + 12, 24, pal.goldSoftBg, pal.gold, ICON_REFRESH, 14) + 8;
        }
    } else if (inst) {
        if (lx + 90 < rightX) {
            lx += drawBadgePill(fitText(inst->tag, 14, 100, 1), lx, y + 12, 24, pal.accentSoftBg, pal.accent, ICON_CHECK, 14) + 8;
        }
    } else if (!r.latestTag.empty() && lx + 80 < rightX) {
        lx += drawBadgePill(fitText(r.latestTag, 14, 100, 1), lx, y + 12, 24, pal.greenSoftBg, pal.green, ICON_TAG, 14) + 8;
    }

    // Description inside card
    if (!r.desc.empty()) {
        std::string d = cutUtf8(r.desc, 190);
        SDL_Rect oldClip;
        SDL_RenderGetClipRect(ren, &oldClip);
        SDL_Rect descClip = {X0 + 16, y + 44, CW - 32, ch - 48};
        SDL_Rect inter;
        if (SDL_IntersectRect(&oldClip, &descClip, &inter)) {
            SDL_RenderSetClipRect(ren, &inter);
            drawText(d, 18, pal.textSecondary, X0 + 18, y + 45, CW - 36);
            SDL_RenderSetClipRect(ren, &oldClip);
        }
    }
}

static void drawRepoHeaderItem(const Item& it, int y) {
    const Palette& pal = curTheme();
    int ch = it.h - it.gap;
    const Repo& r = it.cardRepo;

    uiFillRound(ren, X0, y, CW, ch, 14, pal.cardBg);
    uiStrokeRound(ren, X0, y, CW, ch, 14, 1, pal.cardBorder);

    int cy = y + 16;
    int lx = X0 + 22;

    // Stats row: Lang • Stars • Forks • License • Updated
    if (!r.lang.empty()) {
        uiFillRound(ren, lx, cy + 6, 11, 11, 5, languageColor(r.lang));
        lx += 17;
        Tex lt = getText(r.lang, 18, pal.textPrimary, 0, 1);
        drawText(r.lang, 18, pal.textPrimary, lx, cy, 0, 1);
        lx += lt.w + 22;
    }

    uiDrawIcon(ren, ICON_STAR, lx + 8, cy + 11, 17, pal.gold);
    lx += 22;
    std::string st = std::to_string(r.stars);
    Tex stT = getText(st, 18, pal.gold, 0, 1);
    drawText(st, 18, pal.gold, lx, cy, 0, 1);
    lx += stT.w + 22;

    if (r.forks > 0) {
        uiDrawIcon(ren, ICON_FORK, lx + 8, cy + 11, 17, pal.textSecondary);
        lx += 22;
        std::string fk = std::to_string(r.forks);
        Tex fkT = getText(fk, 18, pal.textSecondary);
        drawText(fk, 18, pal.textSecondary, lx, cy);
        lx += fkT.w + 22;
    }

    if (!r.license.empty()) {
        lx += drawBadgePill(r.license, lx, cy - 1, 24, pal.pillBg, pal.textSecondary, ICON_NONE, 14) + 16;
    }
    if (r.archived) {
        lx += drawBadgePill(T("Архив", "Archived"), lx, cy - 1, 24, pal.goldSoftBg, pal.gold, ICON_NONE, 14) + 16;
    }

    std::string upd = T("Обновлено: ", "Updated: ") + fmtTime(r.updated);
    Tex ut = getText(upd, 17, pal.textMuted);
    if (lx + ut.w < X0 + CW - 20) {
        drawText(upd, 17, pal.textMuted, X0 + CW - 22 - ut.w, cy + 1);
    }
    cy += 34;

    if (!r.desc.empty()) {
        cy += drawText(r.desc, 20, pal.textPrimary, X0 + 22, cy, CW - 44) + 12;
    }

    if (!r.topics.empty()) {
        int tx = X0 + 22;
        for (const auto& tp : r.topics) {
            Tex tt = getText(tp, 14, pal.accent, 0, 1);
            if (tx + tt.w + 24 > X0 + CW - 20) break;
            tx += drawBadgePill(tp, tx, cy, 24, pal.accentSoftBg, pal.accent, ICON_NONE, 14) + 8;
        }
        cy += 32;
    }

    const InstalledInfo* inst = findInstalled(r.name);
    if (inst) {
        std::string info = T("Установлено на консоли: ", "Installed on console: ") + inst->tag + "  (" + inst->path + ")";
        SDL_Color ic = (!r.latestTag.empty() && isNewerVer(r.latestTag, inst->tag)) ? pal.gold : pal.green;
        uiDrawIcon(ren, ICON_CHECK, X0 + 30, cy + 11, 16, ic);
        drawText(fitText(info, 17, CW - 72, 1), 17, ic, X0 + 44, cy, 0, 1);
    }
}

static void drawAppBannerItem(const Item& it, int y) {
    const Palette& pal = curTheme();
    int ch = it.h - it.gap;
    uiFillRound(ren, X0, y, CW, ch, 16, pal.cardBg);
    uiStrokeRound(ren, X0, y, CW, ch, 16, 1, pal.cardBorder);

    int ix = X0 + 22, iy = y + (ch - 92) / 2;
    if (gAppIconLargeTex) {
        SDL_Rect dst = {ix, iy, 92, 92};
        SDL_RenderCopy(ren, gAppIconLargeTex, nullptr, &dst);
    }
    int tx = ix + 114;
    int ty = y + 22;
    std::string appName = "GitHub Browser NX";
    Tex nt = getText(appName, 28, pal.textPrimary, 0, 1);
    drawText(appName, 28, pal.textPrimary, tx, ty, 0, 1);
    drawBadgePill("v" APP_VERSION_STR, tx + nt.w + 14, ty + 4, 24, pal.accentSoftBg, pal.accent, ICON_NONE, 14);

    ty += 40;
    drawText(T("Браузер GitHub, просмотр README и умный установщик релизов для Nintendo Switch",
               "GitHub browser, README viewer & smart release installer for Nintendo Switch"),
             17, pal.textSecondary, tx, ty);
    ty += 28;
    drawText("https://github.com/Ebush1yKoz/ghbrowser-nx", 17, pal.accent, tx, ty);
}

static void drawSkeletonItem(const Item& it, int y) {
    const Palette& pal = curTheme();
    int ch = it.h - it.gap;
    Uint32 ticks = SDL_GetTicks();

    uiFillRound(ren, X0, y, CW, ch, 14, pal.cardBg);
    uiStrokeRound(ren, X0, y, CW, ch, 14, 1, pal.cardBorder);

    // Top animated progress sweep bar
    int barX = X0 + 20, barY = y + 18, barW = CW - 40, barH = 4;
    uiFillRound(ren, barX, barY, barW, barH, 2, pal.pillBg);
    float pos = (float)(ticks % 1300) / 1300.0f;
    float ease = 0.5f - 0.5f * std::cos(pos * 3.1415926f * 2.0f);
    int segW = std::max(120, barW / 4);
    int segX = barX + (int)((barW - segW) * ease);
    uiFillRound(ren, segX, barY, segW, barH, 2, pal.accent);

    // Animated label + pulsing dots
    int dotPhase = (int)((ticks / 220) % 3);
    int lx = X0 + 24, ly = y + 36;
    std::string msg = it.text.empty() ? T("Загрузка данных с GitHub...", "Loading from GitHub...") : it.text;
    Tex mt = getText(msg, 19, pal.accent, 0, 1);
    drawText(msg, 19, pal.accent, lx, ly, 0, 1);
    for (int d = 0; d < 3; d++) {
        SDL_Color dc = (d == dotPhase) ? pal.accent : pal.pillBg;
        int r = (d == dotPhase) ? 5 : 4;
        uiFillRound(ren, lx + mt.w + 16 + d * 16 - r, ly + 12 - r, r * 2, r * 2, r, dc);
    }

    // Smooth shimmer skeleton lines representing README / releases content
    float wave = (float)(ticks % 1600) / 1600.0f;
    auto shimmerColor = [&](float offset) -> SDL_Color {
        float phase = std::fmod(wave + offset, 1.0f);
        float glow = 0.5f + 0.5f * std::sin(phase * 6.2831853f);
        Uint8 mix = (Uint8)(glow * 26);
        return {
            (Uint8)std::min(255, pal.pillBg.r + mix),
            (Uint8)std::min(255, pal.pillBg.g + mix),
            (Uint8)std::min(255, pal.pillBg.b + mix + 6),
            255
        };
    };

    int sy = y + 82;
    uiFillRound(ren, X0 + 24, sy, 320, 20, 8, shimmerColor(0.0f));
    sy += 34;
    uiFillRound(ren, X0 + 24, sy, CW - 140, 13, 6, shimmerColor(0.18f));
    sy += 24;
    uiFillRound(ren, X0 + 24, sy, CW - 260, 13, 6, shimmerColor(0.32f));
    sy += 24;
    uiFillRound(ren, X0 + 24, sy, CW - 380, 13, 6, shimmerColor(0.46f));
}

static void drawPage(Page& p) {
    const Palette& pal = curTheme();
    SDL_SetRenderDrawColor(ren, pal.bg.r, pal.bg.g, pal.bg.b, 255);
    SDL_RenderClear(ren);

    int vTop = viewTop(p);
    int vBot = viewBot();

    // 1. Scrollable Content Area
    SDL_Rect clip = {0, vTop, SW, vBot - vTop};
    SDL_Rect wide = {0, vTop - 4, SW, vBot - vTop + 8};
    SDL_RenderSetClipRect(ren, &clip);

    if (p.feedLoading) {
        int boxW = 580, boxH = 144;
        int bx = (SW - boxW) / 2;
        int by = vTop + (vBot - vTop - boxH) / 2;
        uiFillRound(ren, bx, by, boxW, boxH, 16, pal.cardBg);
        uiStrokeRound(ren, bx, by, boxW, boxH, 16, 1, pal.cardBorder);

        int phase = (int)((SDL_GetTicks() / 200) % 3);
        for (int d = 0; d < 3; d++) {
            SDL_Color dc = (d == phase) ? pal.accent : pal.pillBg;
            int r = (d == phase) ? 6 : 5;
            uiFillRound(ren, SW / 2 - 22 + d * 22 - r, by + 26 - r, r * 2, r * 2, r, dc);
        }

        std::string msg = T("Загрузка репозиториев...", "Loading repositories...");
        Tex mt = getText(msg, 23, pal.textPrimary, 0, 1);
        drawText(msg, 23, pal.textPrimary, bx + (boxW - mt.w) / 2, by + 48, 0, 1);

        std::string sub = fitText((gSet.globalSearch && !gQuery.empty()) ? ("GitHub: " + gQuery) : categoryLabel(gCategory), 18, boxW - 40);
        Tex st = getText(sub, 18, pal.accent);
        drawText(sub, 18, pal.accent, bx + (boxW - st.w) / 2, by + 90);
    }

    for (size_t i = 0; i < p.items.size(); i++) {
        Item& it = p.items[i];
        int y = vTop + it.y - p.scroll;
        if (it.h == 0 || y + it.h < vTop || y > vBot) continue;

        if (it.kind == K_REPO_CARD) {
            SDL_RenderSetClipRect(ren, &wide);
            drawRepoCardItem(it, y, (int)i == p.focus);
            SDL_RenderSetClipRect(ren, &clip);
        } else if (it.kind == K_REPO_HEADER) {
            drawRepoHeaderItem(it, y);
        } else if (it.kind == K_APP_BANNER) {
            drawAppBannerItem(it, y);
        } else if (it.kind == K_SKELETON) {
            drawSkeletonItem(it, y);
        } else if (it.kind == K_TEXT) {
            int wrapW = CW - it.indent - (it.code ? 28 : 0) - (it.bar ? 22 : 0);
            int style = it.bold ? 1 : 0;
            Tex t = getText(it.text, it.size, it.col, wrapW, style);
            int tx = X0 + it.indent;
            if (it.code) {
                uiFillRound(ren, tx, y, CW - it.indent, t.h + 18, 10, pal.codeBg);
                uiStrokeRound(ren, tx, y, CW - it.indent, t.h + 18, 10, 1, pal.cardBorder);
                drawText(it.text, it.size, it.col, tx + 14, y + 9, wrapW, style);
            } else if (it.bar) {
                SDL_Color bc = (it.quoteCol.a != 0) ? it.quoteCol : pal.quoteBar;
                uiFillRound(ren, tx, y, 4, t.h, 2, bc);
                drawText(it.text, it.size, it.col, tx + 18, y, wrapW, style);
            } else {
                drawText(it.text, it.size, it.col, tx, y, wrapW, style);
            }
            if (it.underline) uiFillRect(ren, X0, y + t.h + 5, CW, 1, pal.divider);
        } else if (it.kind == K_RULE) {
            uiFillRect(ren, X0, y + 10, CW, 1, pal.divider);
        } else if (it.kind == K_IMAGE) {
            ImgSlot* s = it.img;
            if (s && s->state.load() == 4 && s->tex) {
                SDL_Rect r = {X0 + (CW - s->w) / 2, y + 8, s->w, s->h};
                SDL_RenderCopy(ren, s->tex, nullptr, &r);
            } else {
                drawText(T("Загрузка изображения...", "Loading image..."), 16, pal.textMuted, X0 + 4, y + 6);
            }
        } else if (it.kind == K_BUTTON) {
            bool foc = ((int)i == p.focus);
            SDL_Color bg = it.primaryBtn
                         ? (foc ? pal.primaryFocusBg : pal.primaryBg)
                         : (foc ? pal.cardFocusBg : pal.cardBg);
            SDL_RenderSetClipRect(ren, &wide);
            uiFillRound(ren, X0, y, CW, BTN_H, 11, bg);
            if (foc) uiStrokeRound(ren, X0 - 2, y - 2, CW + 4, BTN_H + 4, 13, 3, pal.focusRing);
            else uiStrokeRound(ren, X0, y, CW, BTN_H, 11, 1, it.primaryBtn ? pal.primaryBorder : pal.cardBorder);
            if (it.primaryBtn) {
                uiFillRound(ren, X0 + 7, y + 9, 4, BTN_H - 18, 2, pal.accent);
            }
            SDL_RenderSetClipRect(ren, &clip);

            if (it.field) {
                std::string prefix = gSet.globalSearch ? "GitHub: " : (categoryBaseQuery(gCategory) + " + ");
                Tex lt = getText(prefix, 20, pal.textSecondary);
                drawText(prefix, 20, pal.textSecondary, X0 + 18, y + (BTN_H - lt.h) / 2);
                int fx = X0 + 18 + lt.w + 8, fw = X0 + CW - 18 - fx;
                uiFillRound(ren, fx, y + 7, fw, BTN_H - 14, 8, pal.bg);
                uiStrokeRound(ren, fx, y + 7, fw, BTN_H - 14, 8, 1, pal.cardBorder);
                bool empty = it.text.empty();
                std::string val = fitText(empty ? T("нажми A и введи запрос...", "press A and type query...") : it.text, 20, fw - 24);
                Tex vt = getText(val, 20, empty ? pal.textMuted : pal.textPrimary);
                drawText(val, 20, empty ? pal.textMuted : pal.textPrimary, fx + 12, y + (BTN_H - vt.h) / 2);
                continue;
            }

            int rw = 0;
            if (!it.right.empty()) {
                if (it.primaryBtn) {
                    Tex rt = getText(it.right, 16, pal.accent, 0, 1);
                    int pw = rt.w + 22;
                    int ph = 28;
                    int px = X0 + CW - 16 - pw;
                    int py = y + (BTN_H - ph) / 2;
                    uiFillRound(ren, px, py, pw, ph, ph / 2, pal.accentSoftBg);
                    drawText(it.right, 16, pal.accent, px + 11, py + (ph - rt.h) / 2, 0, 1);
                    rw = pw + 26;
                } else {
                    Tex rt = getText(it.right, 19, pal.accent, 0, 1);
                    rw = rt.w + 28;
                    drawText(it.right, 19, pal.accent, X0 + CW - 20 - rt.w, y + (BTN_H - rt.h) / 2, 0, 1);
                }
            }

            int lx = X0 + (it.primaryBtn ? 22 : 18);
            if (it.icon != ICON_NONE) {
                if (it.primaryBtn) {
                    int bsz = 30;
                    uiFillRound(ren, lx, y + (BTN_H - bsz) / 2, bsz, bsz, 8, pal.accentSoftBg);
                    uiDrawIcon(ren, it.icon, lx + bsz / 2, y + BTN_H / 2, 18, pal.accent);
                    lx += bsz + 12;
                } else {
                    SDL_Color ic = (it.icon == ICON_HEART_FILL) ? pal.pink : pal.accent;
                    uiDrawIcon(ren, it.icon, lx + 10, y + BTN_H / 2, 20, ic);
                    lx += 30;
                }
            }
            std::string label = fitText(it.text, 21, X0 + CW - 24 - rw - lx, it.primaryBtn ? 1 : 0);
            Tex lt = getText(label, 21, pal.textPrimary, 0, it.primaryBtn ? 1 : 0);
            drawText(label, 21, pal.textPrimary, lx, y + (BTN_H - lt.h) / 2, 0, it.primaryBtn ? 1 : 0);
        }
    }
    SDL_RenderSetClipRect(ren, nullptr);

    if (p.feedLoadingMore) {
        std::string lm = T("Подгрузка репозиториев...", "Loading more repositories...");
        Tex lmt = getText(lm, 16, pal.accent, 0, 1);
        int pw = lmt.w + 36, ph = 32;
        int px = (SW - pw) / 2, py = vBot - ph - 10;
        uiFillRound(ren, px, py, pw, ph, 16, pal.cardBg);
        uiStrokeRound(ren, px, py, pw, ph, 16, 1, pal.accent);
        drawText(lm, 16, pal.accent, px + 18, py + (ph - lmt.h) / 2, 0, 1);
    }

    if (!p.bottomNote.empty()) {
        drawText(fitText(p.bottomNote, 15, CW), 15, pal.textMuted, X0, vBot - 22);
    }

    // 2. Top Header Bar
    uiFillRect(ren, 0, 0, SW, HEADER_H, pal.headerBg);
    uiFillRect(ren, 0, HEADER_H - 1, SW, 1, pal.divider);

    std::string exitLbl = T("+ Выход", "+ Exit");
    Tex exT = getText(exitLbl, 17, pal.textSecondary, 0, 1);
    int exW = exT.w + 26;
    exitBtnRect = {SW - 28 - exW, (HEADER_H - 34) / 2, exW, 34};
    uiFillRound(ren, exitBtnRect.x, exitBtnRect.y, exitBtnRect.w, exitBtnRect.h, 17, pal.pillBg);
    drawText(exitLbl, 17, pal.textSecondary, exitBtnRect.x + 13, exitBtnRect.y + (34 - exT.h) / 2, 0, 1);

    int rightLimit = exitBtnRect.x - 14;

    // Auth / Account chip on main screen
    authChipRect = {0, 0, 0, 0};
    sortHeaderRect = {0, 0, 0, 0};
    bool mainPg = (stackPages.size() == 1);
    if (mainPg) {
        std::string authStr = !gGithubUser.empty() ? ("@" + gGithubUser)
                            : (!gGithubToken.empty() ? std::string("GitHub Token") : T("Войти (QR)", "Sign in (QR)"));
        SDL_Color authFg = !gGithubToken.empty() ? pal.green : pal.accent;
        SDL_Color authBg = !gGithubToken.empty() ? pal.greenSoftBg : pal.accentSoftBg;
        Tex at = getText(authStr, 15, authFg, 0, 1);
        int aw = at.w + 40;
        authChipRect = {rightLimit - aw, (HEADER_H - 32) / 2, aw, 32};
        drawBadgePill(authStr, authChipRect.x, authChipRect.y, 32, authBg, authFg, ICON_USER, 15);
        rightLimit = authChipRect.x - 12;

        std::string ver = std::string("v") + APP_VERSION_STR;
        Tex vt = getText(ver, 15, pal.textMuted);
        rightLimit -= vt.w;
        drawText(ver, 15, pal.textMuted, rightLimit, (HEADER_H - vt.h) / 2);
        rightLimit -= 16;
    } else if (p.hasRepo) {
        std::string ns = std::to_string(p.repo.stars);
        Tex nt = getText(ns, 18, pal.gold, 0, 1);
        rightLimit -= nt.w;
        drawText(ns, 18, pal.gold, rightLimit, (HEADER_H - nt.h) / 2, 0, 1);
        rightLimit -= 22;
        uiDrawIcon(ren, ICON_STAR, rightLimit + 9, HEADER_H / 2, 17, pal.gold);
        rightLimit -= 14;
    }

    int titleX = 32;
    if (mainPg && gAppIconSmallTex) {
        SDL_Rect icDst = {24, (HEADER_H - 34) / 2, 34, 34};
        SDL_RenderCopy(ren, gAppIconSmallTex, nullptr, &icDst);
        titleX = 68;
    }
    std::string rawTitle = p.titleFn ? p.titleFn() : p.title;
    std::string fittedTitle = fitText(rawTitle, 24, std::max(140, rightLimit - titleX - (mainPg ? 230 : 10)), 1);
    Tex titleT = getText(fittedTitle, 24, pal.textPrimary, 0, 1);
    drawText(fittedTitle, 24, pal.textPrimary, titleX, (HEADER_H - titleT.h) / 2, 0, 1);

    // Sleek [ZL] sort mode pill right next to the title on the main screen (clickable!)
    if (mainPg) {
        std::string sLbl = sortLabel(gSort);
        Tex zlt = getText("ZL", 13, pal.keyText, 0, 1);
        Tex st = getText(sLbl, 15, pal.accent, 0, 1);
        int kw = std::max(28, zlt.w + 10);
        int sw = 6 + kw + 8 + 16 + 6 + st.w + 12;
        int sx = titleX + titleT.w + 16;
        if (sx + sw < rightLimit - 6) {
            int sy = (HEADER_H - 32) / 2;
            sortHeaderRect = {sx, sy, sw, 32};
            uiFillRound(ren, sx, sy, sw, 32, 16, pal.pillBg);
            uiStrokeRound(ren, sx, sy, sw, 32, 16, 1, pal.cardBorder);
            int px = sx + 6;
            uiFillRound(ren, px, sy + 5, kw, 22, 6, pal.keyBg);
            drawText("ZL", 13, pal.keyText, px + (kw - zlt.w) / 2, sy + 5 + (22 - zlt.h) / 2, 0, 1);
            px += kw + 8;
            uiDrawIcon(ren, ICON_SORT, px + 7, sy + 16, 15, pal.accent);
            px += 20;
            drawText(sLbl, 15, pal.accent, px, sy + (32 - st.h) / 2, 0, 1);
        }
    }

    // 3. Category Tabs Bar (Main Screen)
    tabRects.clear();
    if (p.showTabs) {
        uiFillRect(ren, 0, HEADER_H, SW, TABBAR_H, pal.tabBarBg);
        uiFillRect(ren, 0, HEADER_H + TABBAR_H - 1, SW, 1, pal.divider);

        int tx = 28;
        // [L] bumper hint
        Tex lKey = getText("L", 14, pal.keyText, 0, 1);
        uiFillRound(ren, tx, HEADER_H + 10, 28, 24, 6, pal.keyBg);
        drawText("L", 14, pal.keyText, tx + (28 - lKey.w) / 2, HEADER_H + 10 + (24 - lKey.h) / 2, 0, 1);
        tx += 38;

        for (int c = 0; c < NUM_CATEGORIES; c++) {
            bool active = (!gSet.globalSearch || gQuery.empty()) && (c == gCategory);
            std::string lbl = categoryLabel(c);
            SDL_Color fg = active ? pal.accent : pal.textSecondary;
            Tex ct = getText(lbl, 17, fg, 0, active ? 1 : 0);
            int tw = ct.w + 26;
            SDL_Rect tr = {tx, HEADER_H + 5, tw, TABBAR_H - 10};
            tabRects.push_back(tr);
            if (active) {
                uiFillRound(ren, tr.x, tr.y, tr.w, tr.h, 8, pal.tabActiveBg);
                uiFillRect(ren, tr.x + 8, HEADER_H + TABBAR_H - 3, tr.w - 16, 3, pal.tabActiveBorder);
            }
            drawText(lbl, 17, fg, tr.x + 13, HEADER_H + (TABBAR_H - ct.h) / 2, 0, active ? 1 : 0);
            tx += tw + 8;
        }

        // [R] bumper hint
        Tex rKey = getText("R", 14, pal.keyText, 0, 1);
        uiFillRound(ren, tx + 2, HEADER_H + 10, 28, 24, 6, pal.keyBg);
        drawText("R", 14, pal.keyText, tx + 2 + (28 - rKey.w) / 2, HEADER_H + 10 + (24 - rKey.h) / 2, 0, 1);

        // Active global search badge on right side of tab bar
        if (!gQuery.empty()) {
            std::string qChip = (gSet.globalSearch ? T("Весь GitHub: ", "All GitHub: ") : T("Фильтр: ", "Filter: ")) + gQuery;
            qChip = fitText(qChip, 15, SW - tx - 70, 1);
            Tex qt = getText(qChip, 15, pal.gold, 0, 1);
            int qw = qt.w + 38;
            if (SW - 28 - qw > tx + 36) {
                drawBadgePill(qChip, SW - 28 - qw, HEADER_H + 8, 28, pal.goldSoftBg, pal.gold,
                              gSet.globalSearch ? ICON_GLOBE : ICON_SEARCH, 15);
            }
        }
    }

    // 4. Scrollbar
    int vh = vBot - vTop;
    if (p.contentH > vh) {
        uiFillRound(ren, SW - 14, vTop + 4, 6, vh - 8, 3, pal.pillBg);
        int th = std::max(36, (vh - 8) * vh / p.contentH);
        int mx = p.contentH - vh;
        int ty = vTop + 4 + (int)((long long)(vh - 8 - th) * p.scroll / mx);
        uiFillRound(ren, SW - 14, ty, 6, th, 3, pal.textMuted);
    }

    // 5. Bottom Control Bar with Switch Button Badges
    int fy = SH - FOOTER_H;
    uiFillRect(ren, 0, fy, SW, FOOTER_H, pal.footerBg);
    uiFillRect(ren, 0, fy, SW, 1, pal.divider);

    xHintRect = bHintRect = minusHintRect = zrHintRect = zlHintRect = yPillRect = {0, 0, 0, 0};

    int hx = 28;
    int cy = fy + FOOTER_H / 2;
    auto addPrompt = [&](const std::string& key, const std::string& lbl, IconId ic, SDL_Rect* outRect = nullptr) {
        int w = drawKeyPrompt(key, lbl, ic, hx, cy);
        if (outRect) *outRect = {hx - 6, fy + 6, w + 12, FOOTER_H - 12};
        hx += w + (mainPg ? 20 : 26);
    };

    if (mainPg) {
        addPrompt("-", T("Настройки", "Settings"), ICON_SETTINGS, &minusHintRect);
        int unread = countUnreadFavs();
        std::string favLbl = T("Избранное", "Favorites") + (unread > 0 ? (" (" + std::to_string(unread) + ")") : "");
        addPrompt("ZR", favLbl, unread > 0 ? ICON_HEART_FILL : ICON_HEART_LINE, &zrHintRect);
        addPrompt("X", T("Поиск", "Search"), ICON_SEARCH, &xHintRect);
        addPrompt("B", gQuery.empty() ? T("Обновить", "Refresh") : T("Сброс поиска", "Clear search"), ICON_REFRESH, &bHintRect);
    } else {
        addPrompt("A", T("Выбрать", "Select"), ICON_NONE);
        addPrompt(p.favMode == 2 ? "B/ZR" : "B", T("Назад", "Back"), ICON_NONE, &bHintRect);
        addPrompt("L/R", T("Страница", "Page"), ICON_NONE);
        if (p.favMode == 1 && p.hasRepo) {
            bool fv = isFavName(p.repo.name);
            addPrompt("X", fv ? T("В избранном", "Favorited") : T("В избранное", "Favorite"),
                      fv ? ICON_HEART_FILL : ICON_HEART_LINE, &xHintRect);
        } else if (p.favMode == 2) {
            addPrompt("X", T("Удалить из избранного", "Remove favorite"), ICON_HEART_FILL, &xHintRect);
        }
    }

    // Prominent Y Action Pill on the Right
    if (currentYAction(p)) {
        std::string yLbl = mainPg ? T("Релизы", "Releases") : T("Релизы / Скачать", "Releases / Download");
        Tex yt = getText(yLbl, 18, pal.textPrimary, 0, 1);
        int pw = 26 + 8 + 20 + yt.w + 28;
        yPillRect = {SW - 28 - pw, fy + (FOOTER_H - 40) / 2, pw, 40};
        uiFillRound(ren, yPillRect.x, yPillRect.y, yPillRect.w, yPillRect.h, 20, pal.accentSoftBg);
        uiStrokeRound(ren, yPillRect.x, yPillRect.y, yPillRect.w, yPillRect.h, 20, 1, pal.accent);

        int px = yPillRect.x + 10;
        Tex yk = getText("Y", 15, pal.keyText, 0, 1);
        uiFillRound(ren, px, cy - 13, 26, 26, 13, pal.keyBg);
        drawText("Y", 15, pal.keyText, px + (26 - yk.w) / 2, cy - yk.h / 2, 0, 1);
        px += 34;
        uiDrawIcon(ren, ICON_DOWNLOAD, px + 8, cy, 17, pal.accent);
        px += 22;
        drawText(yLbl, 18, pal.textPrimary, px, cy - yt.h / 2, 0, 1);
    }

    // 6. Toast Notification
    if (SDL_GetTicks() < toastUntil && !toastText.empty()) {
        Tex t = getText(toastText, 24, pal.textPrimary, 1020, 1);
        int bw = t.w + 48, bh = t.h + 28;
        int bx = (SW - bw) / 2, by = vBot - bh - 28;
        uiFillRound(ren, bx, by, bw, bh, 14, {12, 16, 22, 238});
        uiStrokeRound(ren, bx, by, bw, bh, 14, 2, pal.accent);
        drawText(toastText, 24, pal.textPrimary, bx + 24, by + 14, 1020, 1);
    }

    SDL_RenderPresent(ren);
}

// ---------- Forward Declarations ----------

struct UpdInfo { std::string tag, url, body; };
static bool fetchLatestSelfRelease(UpdInfo& u, std::string& err, PadState* cancelPad = &pad, std::atomic<bool>* cancelFlag = nullptr);
static Page* buildUpdatePage(const UpdInfo& u);
static void requestMainFeedLoad(bool forceRefresh, bool immediate);
static Page* buildSettingsPage();
static Page* buildAuthPage();
static void openReleases(const Repo& repo);
static void openReadme(const Repo& repo);

// ---------- Favorites Operations ----------

static void toggleFav(const Repo& r) {
    if (isFavName(r.name)) {
        std::string k = lowerStr(r.name);
        gFavs.erase(std::remove_if(gFavs.begin(), gFavs.end(), [&](const Repo& x) { return lowerStr(x.name) == k; }), gFavs.end());
        saveSettings();
        toast(T("Удалено из избранного", "Removed from favorites"));
    } else {
        Repo nr = r;
        nr.updated = minIso(nr.updated);
        nr.seenUpdated = nr.updated;
        nr.seenTag = nr.latestTag;
        gFavs.insert(gFavs.begin(), nr);
        saveSettings();
        toast(T("Добавлено в избранное", "Added to favorites"));
    }
}

static void refreshFavDates() {
    if (gFavs.empty()) return;
    bool changed = false;

    // If logged in, use 1 GraphQL batch query or batched search to fetch BOTH pushed_at AND latestRelease!
    size_t i = 0;
    int req = 0;
    while (i < gFavs.size() && req < 6) {
        std::string q;
        size_t j = i;
        while (j < gFavs.size()) {
            std::string part = (q.empty() ? "" : " ") + std::string("repo:") + gFavs[j].name;
            if (q.size() + part.size() > 240 && j > i) break;
            q += part;
            j++;
        }

        bool batchDone = false;
        if (!gGithubToken.empty()) {
            json payload;
            payload["query"] =
                "query($q:String!) { search(query:$q, type:REPOSITORY, first:50) {"
                "  nodes { ... on Repository { nameWithOwner description pushedAt stargazerCount primaryLanguage { name } latestRelease { tagName } } }"
                "} }";
            payload["variables"] = {{"q", q}};
            std::string resp, err;
            if (httpPostJson("https://api.github.com/graphql", payload.dump(), resp, err, "", &pad)) {
                json js = json::parse(resp, nullptr, false);
                if (!js.is_discarded() && js.contains("data") && js["data"].is_object() &&
                    js["data"].contains("search") && js["data"]["search"].contains("nodes")) {
                    batchDone = true;
                    for (const auto& it : js["data"]["search"]["nodes"]) {
                        if (!it.is_object()) continue;
                        std::string nm = lowerStr(jStr(it, "nameWithOwner"));
                        for (auto& f : gFavs) {
                            if (lowerStr(f.name) != nm) continue;
                            std::string u = minIso(jStr(it, "pushedAt"));
                            if (!u.empty() && u != f.updated) {
                                if (f.seenUpdated.empty()) f.seenUpdated = f.updated;
                                f.updated = u;
                                changed = true;
                            }
                            if (it.contains("latestRelease") && it["latestRelease"].is_object()) {
                                std::string tg = jStr(it["latestRelease"], "tagName");
                                if (!tg.empty() && tg != f.latestTag) {
                                    if (f.seenTag.empty()) f.seenTag = f.latestTag;
                                    f.latestTag = tg;
                                    changed = true;
                                }
                            }
                            if (it.contains("primaryLanguage") && it["primaryLanguage"].is_object()) {
                                std::string lg = jStr(it["primaryLanguage"], "name");
                                if (!lg.empty() && lg != f.lang) { f.lang = lg; changed = true; }
                            }
                            int ns = (it.contains("stargazerCount") && it["stargazerCount"].is_number()) ? it["stargazerCount"].get<int>() : f.stars;
                            if (ns != f.stars) { f.stars = ns; changed = true; }
                            std::string d = sanitizeUtf8(jStr(it, "description"));
                            if (!d.empty() && d != f.desc) { f.desc = d; changed = true; }
                        }
                    }
                }
            }
        }

        if (!batchDone) {
            std::string body, err;
            if (httpGet("https://api.github.com/search/repositories?q=" + urlEncode(q) + "&per_page=100",
                        body, err, "Accept: application/vnd.github+json", false, &pad)) {
                json js = json::parse(body, nullptr, false);
                if (!js.is_discarded() && js.contains("items") && js["items"].is_array()) {
                    for (const auto& it : js["items"]) {
                        std::string nm = lowerStr(jStr(it, "full_name"));
                        for (auto& f : gFavs) {
                            if (lowerStr(f.name) != nm) continue;
                            std::string u = minIso(jStr(it, "pushed_at"));
                            if (!u.empty() && u != f.updated) {
                                if (f.seenUpdated.empty()) f.seenUpdated = f.updated;
                                f.updated = u;
                                changed = true;
                            }
                            std::string lg = jStr(it, "language");
                            if (!lg.empty() && lg != f.lang) { f.lang = lg; changed = true; }
                            int ns = (it.contains("stargazers_count") && it["stargazers_count"].is_number()) ? it["stargazers_count"].get<int>() : f.stars;
                            if (ns != f.stars) { f.stars = ns; changed = true; }
                            std::string d = sanitizeUtf8(jStr(it, "description"));
                            if (!d.empty() && d != f.desc) { f.desc = d; changed = true; }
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

    for (const auto& r : list) {
        Repo copy = r;
        Item& card = pushItem(*p, K_REPO_CARD);
        card.cardRepo = r;
        card.favFresh = isFavUnread(r);
        card.gap = 10;
        card.action = [copy]() { openReadme(copy); };
        card.yAction = [copy]() { openReleases(copy); };
    }
    if (list.empty()) {
        addText(*p, T("Список избранного пока пуст.\nОткрой любой репозиторий и нажми X, чтобы сохранить его здесь.",
                      "Favorites list is empty.\nOpen any repository and press X to save it here."),
                22, curTheme().textSecondary, 12);
    }
    layoutPage(*p);
    return p;
}

static void openFavorites() {
    drawLoadingOverlay(T("Обновление избранного...", "Checking favorites for updates..."),
                       T("Нажми B для отмены", "Press B to cancel"));
    refreshFavDates();
    pushPage(buildFavPage());
}

// ---------- Smart Release Installer (.zip / .nro / .ovl / files) ----------

static bool performDownload(const Asset& a, const std::string& dstPath, std::string& err) {
    size_t sl = dstPath.find_last_of('/');
    if (sl != std::string::npos) ensureDirs(dstPath.substr(0, sl));
    DlCtx ctx{T("Скачивание файла", "Downloading file"), a.name};
    drawProgressScreen(ctx.title, a.name, 0.0, "0%");
    return downloadToFile(a.url, dstPath, err, dlProgressCb, &ctx);
}

static void runZipExtraction(const std::string& zipPath, const ZipAnalysis& za,
                             const std::string& targetDir, bool stripTop, bool deleteZipAfter,
                             const Repo& repo, const Release& rel, const Asset& as) {
    int count = 0;
    std::string err;
    Uint32 lastDraw = 0;
    bool ok = extractZipArchive(zipPath, za, targetDir, stripTop, count, err,
        [&](int cur, int total, const std::string& relPath) -> bool {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_B) return false;
            Uint32 now = SDL_GetTicks();
            if (now - lastDraw >= 60 || cur == total) {
                lastDraw = now;
                char st[96];
                snprintf(st, sizeof(st), "%d / %d", cur, total);
                drawProgressScreen(T("Распаковка архива", "Extracting archive"), relPath,
                                   total > 0 ? (double)cur / total : 1.0, st);
            }
            return true;
        });

    if (deleteZipAfter) remove(zipPath.c_str());

    if (ok) {
        recordInstalled(repo, rel.tag, as.name, targetDir);
        toast(T("Установлено файлов: ", "Installed files: ") + std::to_string(count) + " -> " + targetDir, 4500);
        deferred = []() {
            if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); }
        };
    } else {
        toast(T("Ошибка распаковки: ", "Extraction failed: ") + err, 4500);
    }
}

static void openZipInstallPage(const std::string& zipPath, const ZipAnalysis& za,
                               const Repo& repo, const Release& rel, const Asset& as) {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->title = T("Установка пакета: ", "Install package: ") + as.name;

    addText(*p, (gLang == 0 ? za.summaryRu : za.summaryEn) + "  •  " +
                T("Файлов: ", "Files: ") + std::to_string(za.entries.size()) + "  •  " +
                fmtSize(za.totalUncompBytes),
            21, pal.accent, 14, true);

    // Option 1: Smart recommended installation
    std::string recDir = za.recommendedDir;
    bool stripTop = za.stripTopFolder;
    Item& b1 = addButton(*p,
        T("Умная установка в ", "Smart install to ") + recDir + (stripTop ? T(" (без внешней папки)", " (unwrapped)") : ""),
        T("Рекомендуется", "Recommended"),
        [zipPath, za, recDir, stripTop, repo, rel, as]() {
            runZipExtraction(zipPath, za, recDir, stripTop, true, repo, rel, as);
        }, ICON_CHECK);
    b1.primaryBtn = true;

    // Option 2: Extract to subfolder in download directory
    std::string subDir = joinPath(gSet.dir, stripExt(as.name));
    if (subDir != recDir) {
        addButton(*p, T("Распаковать в папку ", "Extract to folder ") + subDir, T("Распаковать", "Extract"),
            [zipPath, za, subDir, repo, rel, as]() {
                runZipExtraction(zipPath, za, subDir, false, true, repo, rel, as);
            }, ICON_FOLDER);
    }

    // Option 3: Keep raw .zip in gSet.dir without extracting
    std::string keepPath = joinPath(gSet.dir, as.name);
    addButton(*p, T("Сохранить только архив .zip в ", "Keep .zip archive only in ") + keepPath, T("Оставить .zip", "Keep .zip"),
        [zipPath, keepPath, repo, rel, as]() {
            ensureDirs(gSet.dir);
            if (zipPath != keepPath) {
                remove(keepPath.c_str());
                rename(zipPath.c_str(), keepPath.c_str());
            }
            recordInstalled(repo, rel.tag, as.name, keepPath);
            toast(T("Сохранено: ", "Saved: ") + keepPath);
            deferred = []() {
                if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); }
            };
        }, ICON_ZIP);

    pushItem(*p, K_RULE);
    addText(*p, T("Содержимое архива (предпросмотр):", "Archive contents (preview):"), 19, pal.textSecondary, 8, true);

    size_t shown = std::min<size_t>(za.entries.size(), 120);
    for (size_t i = 0; i < shown; i++) {
        const auto& e = za.entries[i];
        addText(*p, "• " + e.path + "  (" + fmtSize(e.uncompSize) + ")", 16, pal.textMuted, 4);
    }
    if (za.entries.size() > shown) {
        addText(*p, "... +" + std::to_string(za.entries.size() - shown) + T(" файлов", " more files"), 16, pal.textMuted, 8);
    }
    pushPage(p);
}

static void handleAssetClick(const Asset& as, const Repo& repo, const Release& rel) {
    const Palette& pal = curTheme();

    if (endsWithCI(as.name, ".zip")) {
        ensureDirs("sdmc:/switch/ghbrowser");
        std::string tmpZip = "sdmc:/switch/ghbrowser/_pkg_download.zip";
        std::string err;
        if (!performDownload(as, tmpZip, err)) {
            toast(T("Ошибка скачивания: ", "Download error: ") + err);
            return;
        }
        ZipAnalysis za;
        if (!inspectZipForSwitch(tmpZip, repoShortOf(repo.name), stripExt(as.name), gSet.dir, za, err)) {
            // Fallback: move as plain file if zip inspection fails
            std::string dst = joinPath(gSet.dir, as.name);
            ensureDirs(gSet.dir);
            remove(dst.c_str());
            rename(tmpZip.c_str(), dst.c_str());
            recordInstalled(repo, rel.tag, as.name, dst);
            toast(T("Скачано (без распаковки): ", "Downloaded (raw): ") + dst);
            return;
        }
        openZipInstallPage(tmpZip, za, repo, rel, as);
        return;
    }

    if (endsWithCI(as.name, ".nro")) {
        std::string stem = stripExt(as.name);
        std::string appDirPath = "sdmc:/switch/" + stem + "/" + as.name;
        std::string directPath = joinPath(gSet.dir, as.name);
        if (appDirPath != directPath) {
            Page* p = new Page();
            p->title = T("Установка приложения: ", "Install Homebrew: ") + as.name;
            addText(*p, T("Куда установить файл приложения (.nro)?", "Where would you like to install this .nro app?"),
                    21, pal.textPrimary, 14, true);

            Item& b1 = addButton(*p, "sdmc:/switch/" + stem + "/" + as.name, T("Стандарт hbmenu", "Recommended"),
                [as, appDirPath, repo, rel]() {
                    std::string err;
                    if (performDownload(as, appDirPath, err)) {
                        recordInstalled(repo, rel.tag, as.name, appDirPath);
                        toast(T("Приложение установлено: ", "App installed: ") + appDirPath);
                        deferred = []() { if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); } };
                    } else toast(T("Ошибка: ", "Error: ") + err);
                }, ICON_CHECK);
            b1.primaryBtn = true;

            addButton(*p, directPath, T("Папка загрузок", "Downloads dir"),
                [as, directPath, repo, rel]() {
                    std::string err;
                    if (performDownload(as, directPath, err)) {
                        recordInstalled(repo, rel.tag, as.name, directPath);
                        toast(T("Готово: ", "Saved: ") + directPath);
                        deferred = []() { if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); } };
                    } else toast(T("Ошибка: ", "Error: ") + err);
                }, ICON_DOWNLOAD);

            pushPage(p);
            return;
        }
    }

    if (endsWithCI(as.name, ".ovl")) {
        std::string ovlPath = "sdmc:/switch/.overlays/" + as.name;
        std::string directPath = joinPath(gSet.dir, as.name);
        if (ovlPath != directPath) {
            Page* p = new Page();
            p->title = T("Установка оверлея: ", "Install Overlay: ") + as.name;
            Item& b1 = addButton(*p, ovlPath, T("Папка оверлеев Tesla", "Tesla Overlays"),
                [as, ovlPath, repo, rel]() {
                    std::string err;
                    if (performDownload(as, ovlPath, err)) {
                        recordInstalled(repo, rel.tag, as.name, ovlPath);
                        toast(T("Оверлей установлен: ", "Overlay installed: ") + ovlPath);
                        deferred = []() { if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); } };
                    } else toast(T("Ошибка: ", "Error: ") + err);
                }, ICON_CHECK);
            b1.primaryBtn = true;

            addButton(*p, directPath, T("Папка загрузок", "Downloads dir"),
                [as, directPath, repo, rel]() {
                    std::string err;
                    if (performDownload(as, directPath, err)) {
                        recordInstalled(repo, rel.tag, as.name, directPath);
                        toast(T("Готово: ", "Saved: ") + directPath);
                        deferred = []() { if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); } };
                    } else toast(T("Ошибка: ", "Error: ") + err);
                }, ICON_DOWNLOAD);

            pushPage(p);
            return;
        }
    }

    // Standard direct file download
    std::string dst = joinPath(gSet.dir, as.name);
    std::string err;
    if (performDownload(as, dst, err)) {
        recordInstalled(repo, rel.tag, as.name, dst);
        toast(T("Готово: ", "Saved: ") + dst);
    } else {
        toast(T("Ошибка: ", "Error: ") + err);
    }
}

// ---------- Repository, Readme & Releases Screens ----------

static void openReleaseDetail(const Release& rel, const Repo& repo) {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->hasRepo = true; p->repo = repo; p->favMode = 1;
    p->title = rel.tag + (rel.name.empty() || rel.name == rel.tag ? "" : " — " + rel.name);

    const InstalledInfo* inst = findInstalled(repo.name);
    if (inst && inst->tag == rel.tag) {
        addText(*p, T("✓ Эта версия уже установлена на консоли: ", "✓ This version is installed: ") + inst->path,
                19, pal.green, 10, true);
    }

    addText(*p, T("Файлы релиза (умная установка .zip / .nro / .ovl):", "Release assets (smart .zip / .nro / .ovl installer):"),
            20, pal.accent, 10, true);

    for (const auto& as : rel.assets) {
        Asset ac = as;
        IconId ic = endsWithCI(as.name, ".zip") ? ICON_ZIP
                  : (endsWithCI(as.name, ".nro") || endsWithCI(as.name, ".ovl") ? ICON_CHECK : ICON_DOWNLOAD);
        std::string actionLbl = endsWithCI(as.name, ".zip") ? T("Скачать и установить", "Download & Install")
                              : (endsWithCI(as.name, ".nro") || endsWithCI(as.name, ".ovl") ? T("Установить", "Install")
                                                                                            : T("Скачать", "Download"));
        addButton(*p, as.name + "  (" + fmtSize(as.size) + ")", actionLbl,
                  [ac, repo, rel]() { handleAssetClick(ac, repo, rel); }, ic);
    }
    if (rel.assets.empty()) {
        addText(*p, T("Прикреплённых бинарных файлов в этом релизе нет.", "No binary files attached to this release."),
                19, pal.textSecondary, 12);
    }

    pushItem(*p, K_RULE);
    addText(*p, T("Описание изменений", "Release notes") + "  (" + dayPart(rel.date) + ")", 23, pal.accent, 10, true);
    p->loader = std::make_shared<ImgLoader>();
    buildMarkdown(*p, rel.body.empty() ? T("Описание релиза отсутствует.", "No release notes provided.") : rel.body,
                  repo.name, repo.defaultBranch, p->loader.get());
    p->loader->start();
    pushPage(p);
}

// ---------- Non-Blocking Parallel Async Repo & Releases Loading ----------

struct ReleasesAsyncJob {
    std::string repoName;
    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    Thread th{};
    bool started = false;
    bool ok = false;
    std::vector<Release> rels;
    std::string err;

    static void entry(void* arg) { ((ReleasesAsyncJob*)arg)->run(); }
    void run() {
        ok = loadReleases(repoName, rels, err, true, nullptr, &cancel);
        done.store(true, std::memory_order_release);
    }
    void start() {
        if (R_SUCCEEDED(threadCreate(&th, entry, this, nullptr, 0x30000, 0x2C, -2))) {
            if (R_SUCCEEDED(threadStart(&th))) started = true;
            else threadClose(&th);
        }
        if (!started) run();
    }
};

struct RepoAsyncJob {
    std::string repoName;
    bool fetchReleases = true;
    std::atomic<bool> cancel{false};
    std::atomic<bool> readmeDone{false};
    std::atomic<bool> relsDone{false};
    Thread thReadme{};
    Thread thRels{};
    bool readmeStarted = false;
    bool relsStarted = false;

    bool readmeOk = false;
    std::string readmeMd;
    std::string readmeErr;

    bool relsOk = false;
    std::vector<Release> rels;
    std::string relsErr;

    static void readmeEntry(void* arg) {
        auto* self = (RepoAsyncJob*)arg;
        self->readmeOk = httpGet("https://api.github.com/repos/" + self->repoName + "/readme",
                                 self->readmeMd, self->readmeErr,
                                 "Accept: application/vnd.github.raw+json", true, nullptr, &self->cancel);
        self->readmeDone.store(true, std::memory_order_release);
    }
    static void relsEntry(void* arg) {
        auto* self = (RepoAsyncJob*)arg;
        self->relsOk = loadReleases(self->repoName, self->rels, self->relsErr, true, nullptr, &self->cancel);
        self->relsDone.store(true, std::memory_order_release);
    }
    void start() {
        if (R_SUCCEEDED(threadCreate(&thReadme, readmeEntry, this, nullptr, 0x40000, 0x2C, -2))) {
            if (R_SUCCEEDED(threadStart(&thReadme))) readmeStarted = true;
            else threadClose(&thReadme);
        }
        if (!readmeStarted) readmeEntry(this);

        if (fetchReleases) {
            if (R_SUCCEEDED(threadCreate(&thRels, relsEntry, this, nullptr, 0x30000, 0x2C, -2))) {
                if (R_SUCCEEDED(threadStart(&thRels))) relsStarted = true;
                else threadClose(&thRels);
            }
            if (!relsStarted) relsEntry(this);
        } else {
            relsDone.store(true, std::memory_order_release);
        }
    }
};

static std::vector<std::shared_ptr<RepoAsyncJob>> gRetiredRepoJobs;
static std::vector<std::shared_ptr<ReleasesAsyncJob>> gRetiredReleasesJobs;

static void retireSubpageJobs(Page* p) {
    if (!p) return;
    if (p->repoJob) {
        p->repoJob->cancel.store(true);
        gRetiredRepoJobs.push_back(p->repoJob);
        p->repoJob.reset();
    }
    if (p->releasesJob) {
        p->releasesJob->cancel.store(true);
        gRetiredReleasesJobs.push_back(p->releasesJob);
        p->releasesJob.reset();
    }
}

static void reapRetiredSubpageJobs(bool waitAll) {
    for (auto it = gRetiredRepoJobs.begin(); it != gRetiredRepoJobs.end();) {
        auto& j = *it;
        bool bothDone = j->readmeDone.load(std::memory_order_acquire) && j->relsDone.load(std::memory_order_acquire);
        if (waitAll || bothDone) {
            if (j->readmeStarted) { threadWaitForExit(&j->thReadme); threadClose(&j->thReadme); j->readmeStarted = false; }
            if (j->relsStarted)   { threadWaitForExit(&j->thRels);   threadClose(&j->thRels);   j->relsStarted = false; }
            it = gRetiredRepoJobs.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = gRetiredReleasesJobs.begin(); it != gRetiredReleasesJobs.end();) {
        auto& j = *it;
        if (waitAll || j->done.load(std::memory_order_acquire)) {
            if (j->started) { threadWaitForExit(&j->th); threadClose(&j->th); j->started = false; }
            it = gRetiredReleasesJobs.erase(it);
        } else {
            ++it;
        }
    }
}

static void populateReleasesPage(Page& p, const Repo& repo, const std::vector<Release>& rels, const std::string& err) {
    const Palette& pal = curTheme();
    p.items.clear();
    if (!err.empty()) {
        if (err != "cancelled") {
            addText(p, T("Ошибка загрузки релизов: ", "Failed to load releases: ") + err, 21, pal.red, 12, true);
            addButton(p, T("Повторить загрузку", "Retry"), "A",
                      [repo]() { deferred = [repo]() { delete stackPages.back(); stackPages.pop_back(); openReleases(repo); }; },
                      ICON_REFRESH);
        }
        layoutPage(p);
        return;
    }
    if (rels.empty()) {
        addText(p, T("У этого проекта пока нет опубликованных релизов.", "This project has no published releases yet."),
                21, pal.textSecondary, 12);
        layoutPage(p);
        return;
    }
    markFavSeen(repo.name, rels[0].tag);

    const InstalledInfo* inst = findInstalled(repo.name);
    for (size_t idx = 0; idx < rels.size(); idx++) {
        const auto& r = rels[idx];
        Release copy = r;
        std::string title = r.tag + (r.name.empty() || r.name == r.tag ? "" : "  •  " + r.name);
        if (r.prerelease) title += T(" [Pre-release]", " [Pre-release]");

        std::string right = dayPart(r.date) + "  (" + std::to_string(r.assets.size()) + ")";
        if (inst && inst->tag == r.tag) right = T("✓ Установлено  •  ", "✓ Installed  •  ") + right;

        Item& btn = addButton(p, title, right, [copy, repo]() { openReleaseDetail(copy, repo); },
                              (inst && inst->tag == r.tag) ? ICON_CHECK : ICON_TAG);
        if (idx == 0) btn.primaryBtn = true;

        std::string notes = cutUtf8(cleanMarkdownPreview(r.body), 175);
        if (!notes.empty()) addText(p, notes, 17, pal.textSecondary, 12);
    }
    layoutPage(p);
}

static void openReleasesWithList(const Repo& repo, const std::vector<Release>& rels) {
    if (rels.empty()) {
        toast(T("У этого проекта пока нет релизов", "This project has no releases yet"));
        return;
    }
    Page* p = new Page();
    p->hasRepo = true;
    p->repo = repo;
    p->favMode = 1;
    p->isReleasesPage = true;
    p->title = T("Релизы: ", "Releases: ") + repo.name;
    populateReleasesPage(*p, repo, rels, "");
    stackPages.push_back(p);
}

static void openReleases(const Repo& repo) {
    Page* p = new Page();
    p->hasRepo = true;
    p->repo = repo;
    p->favMode = 1;
    p->isReleasesPage = true;
    p->title = T("Релизы: ", "Releases: ") + repo.name;

    Item& sk = pushItem(*p, K_SKELETON);
    sk.text = T("Загрузка списка релизов...", "Loading releases...");
    sk.gap = 12;

    auto job = std::make_shared<ReleasesAsyncJob>();
    job->repoName = repo.name;
    p->releasesJob = job;
    pushPage(p);
    job->start();
}

static void rebuildRepoPageBody(Page& p) {
    const Palette& pal = curTheme();
    auto& job = p.repoJob;
    if (!job) return;

    // Remember scroll if user already started reading header
    int oldScroll = p.scroll;
    Repo repo = p.repo;

    bool relsReady = job->relsDone.load(std::memory_order_acquire);
    bool readmeReady = job->readmeDone.load(std::memory_order_acquire);

    if (relsReady && job->relsOk) {
        repo.releaseCount = (int)job->rels.size();
        if (!job->rels.empty()) repo.latestTag = job->rels[0].tag;
        p.repo = repo;
        markFavSeen(repo.name, repo.latestTag);
    }

    p.items.clear();

    // 1. Repository Info Header Card (immediately visible!)
    Item& hdr = pushItem(p, K_REPO_HEADER);
    hdr.cardRepo = repo;
    hdr.gap = 12;

    // 2. Quick Releases Button right below Header Card
    if (relsReady && job->relsOk) {
        if (!job->rels.empty()) {
            const Release& latest = job->rels[0];
            auto cachedRels = job->rels;
            std::string btnLbl = T("Релизы и файлы — последний: ", "Releases & downloads — latest: ") + latest.tag;
            std::string rightLbl = T("Файлов: ", "Files: ") + std::to_string(latest.assets.size());
            Item& rb = addButton(p, btnLbl, rightLbl,
                [repo, cachedRels]() { openReleasesWithList(repo, cachedRels); }, ICON_DOWNLOAD);
            rb.primaryBtn = true;
            p.yAction = [repo, cachedRels]() { openReleasesWithList(repo, cachedRels); };
        } else {
            addText(p, T("У этого репозитория нет опубликованных релизов.", "This repository has no published releases."),
                    18, pal.textMuted, 10);
        }
    } else {
        std::string lbl = !repo.latestTag.empty()
                        ? (T("Открыть релизы проекта (", "Open project releases (") + repo.latestTag + ")")
                        : T("Открыть релизы и скачать файлы", "Open releases & download files");
        Item& rb = addButton(p, lbl, relsReady ? "Y" : "...", [repo]() { openReleases(repo); }, ICON_DOWNLOAD);
        rb.primaryBtn = true;
    }

    pushItem(p, K_RULE);

    // 3. README body or smooth animated skeleton shimmer while loading!
    if (!readmeReady) {
        Item& sk = pushItem(p, K_SKELETON);
        sk.text = T("Загрузка описания и файлов репозитория...", "Loading README & releases...");
        sk.gap = 12;
    } else if (job->readmeOk) {
        p.loader = std::make_shared<ImgLoader>();
        buildMarkdown(p, cutUtf8(job->readmeMd, 75000), repo.name, repo.defaultBranch, p.loader.get());
        if (p.items.size() <= 3) addText(p, T("README пуст.", "README is empty."), 20, pal.textSecondary, 10);
        p.loader->start();
    } else if (job->readmeErr != "cancelled") {
        addText(p, T("README не загружен: ", "README not available: ") + job->readmeErr, 20, pal.textSecondary, 10);
        if (job->readmeErr.find("Rate Limit") != std::string::npos && gGithubToken.empty()) {
            addButton(p, T("Войти в GitHub по QR-коду (снять лимит до 5000/ч)", "Sign in to GitHub via QR (unlock 5,000 req/hr)"),
                      T("Войти", "Sign in"), []() { deferred = []() { pushPage(buildAuthPage()); }; }, ICON_USER);
        }
    }

    computeLayout(p);
    p.scroll = oldScroll;
    clampScroll(p);
    if (p.focus < 0) {
        for (size_t i = 0; i < p.items.size(); i++) {
            if (isFocusable(p.items[i])) { p.focus = (int)i; break; }
        }
    }
}

static void openReadme(const Repo& repoIn) {
    Repo repo = repoIn;
    markFavSeen(repo.name, repo.latestTag);

    Page* p = new Page();
    p->title = repo.name;
    p->hasRepo = true;
    p->repo = repo;
    p->favMode = 1;
    p->isRepoPage = true;
    p->yAction = [repo]() { openReleases(repo); };

    // Instant non-blocking push: Header Card + Quick Releases Button + Animated Skeleton!
    Item& hdr = pushItem(*p, K_REPO_HEADER);
    hdr.cardRepo = repo;
    hdr.gap = 12;

    std::string rbLbl = !repo.latestTag.empty()
                      ? (T("Открыть релизы проекта (", "Open project releases (") + repo.latestTag + ")")
                      : T("Открыть релизы и скачать файлы", "Open releases & download files");
    Item& rb = addButton(*p, rbLbl, "...", [repo]() { openReleases(repo); }, ICON_DOWNLOAD);
    rb.primaryBtn = true;

    pushItem(*p, K_RULE);

    Item& sk = pushItem(*p, K_SKELETON);
    sk.text = T("Загрузка описания и файлов репозитория...", "Loading README & releases...");
    sk.gap = 12;

    // Launch README and Releases in PARALLEL using pooled Keep-Alive connections!
    auto job = std::make_shared<RepoAsyncJob>();
    job->repoName = repo.name;
    job->fetchReleases = (!gGithubToken.empty() || gRateRemaining.load() > 15);
    p->repoJob = job;

    pushPage(p);
    job->start();
}

static void tickSubpageAsync() {
    reapRetiredSubpageJobs(false);
    if (stackPages.size() <= 1) return;
    Page& cur = *stackPages.back();

    if (cur.isReleasesPage && cur.releasesJob && cur.releasesJob->done.load(std::memory_order_acquire)) {
        auto job = cur.releasesJob;
        cur.releasesJob.reset();
        if (job->started) { threadWaitForExit(&job->th); threadClose(&job->th); job->started = false; }
        if (!job->cancel.load()) {
            populateReleasesPage(cur, cur.repo, job->rels, job->ok ? "" : job->err);
        }
    }

    if (cur.isRepoPage && cur.repoJob) {
        bool rmDone = cur.repoJob->readmeDone.load(std::memory_order_acquire);
        bool rlDone = cur.repoJob->relsDone.load(std::memory_order_acquire);
        if (rmDone && rlDone) {
            auto job = cur.repoJob;
            if (job->readmeStarted) { threadWaitForExit(&job->thReadme); threadClose(&job->thReadme); job->readmeStarted = false; }
            if (job->relsStarted)   { threadWaitForExit(&job->thRels);   threadClose(&job->thRels);   job->relsStarted = false; }
            if (!job->cancel.load()) rebuildRepoPageBody(cur);
            cur.repoJob.reset();
        }
    }
}

// ---------- Non-Blocking Async Main Feed System ----------

struct FeedState {
    FeedQueryParams params;
    int nextRestPage = 2;
    std::string gqlCursor;
    bool usingGql = false;
    bool more = true;
    std::set<std::string> seen;
};

struct CachedFeedSnapshot {
    std::vector<Repo> repos;
    bool usingGql = false;
    bool more = false;
    int nextRestPage = 2;
    std::string gqlCursor;
    Uint32 tick = 0;
};

struct FeedAsyncJob {
    uint64_t generation = 0;
    FeedQueryParams params;
    std::string cacheKey;
    bool isLoadMore = false;
    bool forceRefresh = false;
    bool checkStartupUpdate = false;
    bool preferGql = false;
    int inRestPage = 1;
    std::string inGqlCursor;
    std::shared_ptr<FeedState> moreState;

    std::atomic<bool> cancel{false};
    std::atomic<bool> done{false};
    Thread th{};
    bool started = false;

    bool ok = false;
    bool usedGql = false;
    bool hasMore = false;
    int outNextRestPage = 2;
    std::string outGqlCursor;
    std::vector<Repo> repos;
    std::string err;

    bool foundSelfUpdate = false;
    UpdInfo selfUpdate;

    static void entry(void* arg) { ((FeedAsyncJob*)arg)->run(); }

    void run() {
        if (!isLoadMore) {
            if (!params.token.empty()) {
                std::string cur;
                bool more = false;
                if (fetchReposGraphQL(params, repos, cur, more, forceRefresh, err, &cancel)) {
                    ok = true;
                    usedGql = true;
                    hasMore = more;
                    outGqlCursor = cur;
                }
            }
            if (!ok && !cancel.load()) {
                err.clear();
                repos.clear();
                int rawCnt = 0;
                int expectPerPage = (!params.globalSearch && params.category == CAT_HOMEBREW) ? 45 : 30;
                if (fetchReposRest(params, repos, 1, forceRefresh, err, &cancel, &rawCnt)) {
                    ok = true;
                    usedGql = false;
                    hasMore = (rawCnt >= expectPerPage);
                    outNextRestPage = 2;
                }
            }
        } else {
            if (preferGql) {
                std::string cur = inGqlCursor;
                bool more = false;
                if (fetchReposGraphQL(params, repos, cur, more, false, err, &cancel)) {
                    ok = true;
                    usedGql = true;
                    hasMore = more;
                    outGqlCursor = cur;
                }
            } else {
                int rawCnt = 0;
                int expectPerPage = (!params.globalSearch && params.category == CAT_HOMEBREW) ? 45 : 30;
                if (fetchReposRest(params, repos, inRestPage, false, err, &cancel, &rawCnt)) {
                    ok = true;
                    usedGql = false;
                    outNextRestPage = inRestPage + 1;
                    hasMore = (rawCnt >= expectPerPage && outNextRestPage <= 33);
                }
            }
        }

        if (checkStartupUpdate && !cancel.load()) {
            UpdInfo u;
            std::string uErr;
            if (fetchLatestSelfRelease(u, uErr, nullptr, &cancel) &&
                isNewerVer(u.tag, std::string("v") + APP_VERSION_STR) &&
                !u.url.empty()) {
                foundSelfUpdate = true;
                selfUpdate = u;
            }
        }
        done.store(true, std::memory_order_release);
    }

    void startThread() {
        if (R_SUCCEEDED(threadCreate(&th, entry, this, nullptr, 0x40000, 0x2C, -2))) {
            if (R_SUCCEEDED(threadStart(&th))) started = true;
            else threadClose(&th);
        }
        if (!started) {
            run(); // Fallback synchronous execution if thread creation ever fails
        }
    }
};

static std::map<std::string, CachedFeedSnapshot> gParsedFeedCache;
static std::shared_ptr<FeedAsyncJob> gActiveFeedJob;
static std::vector<std::shared_ptr<FeedAsyncJob>> gRetiredFeedJobs;
static uint64_t gFeedGeneration = 0;
static bool gFeedPending = false;
static bool gFeedPendingForce = false;
static bool gFeedCheckUpdateNext = false;
static bool gAuthChangedReloadFeed = false;
static Uint32 gFeedStartAt = 0;

static FeedQueryParams currentFeedParams() {
    FeedQueryParams qp;
    qp.category = gCategory;
    qp.sort = gSort;
    qp.globalSearch = gSet.globalSearch && !gQuery.empty();
    qp.query = gQuery;
    qp.token = gGithubToken;
    return qp;
}

static std::string makeFeedCacheKey(const FeedQueryParams& qp) {
    char b[64];
    snprintf(b, sizeof(b), "%d|%d|%d|%d|", qp.category, qp.sort, qp.globalSearch ? 1 : 0, qp.token.empty() ? 0 : 1);
    return std::string(b) + qp.query;
}

static void retireActiveFeedJob() {
    if (gActiveFeedJob) {
        gActiveFeedJob->cancel.store(true);
        gRetiredFeedJobs.push_back(gActiveFeedJob);
        gActiveFeedJob.reset();
    }
}

static void reapRetiredFeedJobs(bool waitAll) {
    for (auto it = gRetiredFeedJobs.begin(); it != gRetiredFeedJobs.end();) {
        auto& job = *it;
        if (waitAll || job->done.load(std::memory_order_acquire)) {
            if (job->started) {
                threadWaitForExit(&job->th);
                threadClose(&job->th);
                job->started = false;
            }
            it = gRetiredFeedJobs.erase(it);
        } else {
            ++it;
        }
    }
}

static void appendRepoCards(Page& p, const std::vector<Repo>& repos, FeedState& st) {
    for (const auto& r : repos) {
        if (!st.seen.insert(lowerStr(r.name)).second) continue;
        Repo copy = r;
        Item& card = pushItem(p, K_REPO_CARD);
        card.cardRepo = r;
        card.gap = 10;
        card.action = [copy]() { openReadme(copy); };
        card.yAction = [copy]() { openReleases(copy); };
    }
}

static void startFeedLoadMoreAsync(const std::shared_ptr<FeedState>& st) {
    if (stackPages.empty()) return;
    Page& pg = *stackPages[0];
    if (pg.feedLoading || pg.feedLoadingMore || gActiveFeedJob) return;
    if (!st->more) {
        toast(T("Больше репозиториев по запросу нет", "No more repositories"));
        return;
    }
    pg.feedLoadingMore = true;
    auto job = std::make_shared<FeedAsyncJob>();
    job->generation = gFeedGeneration;
    job->params = st->params;
    job->isLoadMore = true;
    job->preferGql = st->usingGql;
    job->inRestPage = st->nextRestPage;
    job->inGqlCursor = st->gqlCursor;
    job->moreState = st;
    gActiveFeedJob = job;
    job->startThread();
}

static void populateMainFeedSuccess(Page& p, const FeedQueryParams& qp,
                                    const std::vector<Repo>& repos, bool usedGql,
                                    bool hasMore, int nextRestPage, const std::string& gqlCursor) {
    const Palette& pal = curTheme();
    p.items.clear();
    p.feedLoading = false;
    p.feedLoadingMore = false;

    auto st = std::make_shared<FeedState>();
    st->params = qp;
    st->usingGql = usedGql;
    st->more = hasMore;
    st->nextRestPage = nextRestPage;
    st->gqlCursor = gqlCursor;

    appendRepoCards(p, repos, *st);
    if (repos.empty()) {
        addText(p, T("По этому запросу ничего не найдено.", "No repositories matched your query."),
                21, pal.textSecondary, 12);
    }

    p.loadMore = [st](Page&) -> bool {
        startFeedLoadMoreAsync(st);
        return false;
    };
    layoutPage(p);
}

static void populateMainFeedError(Page& p, const std::string& err) {
    const Palette& pal = curTheme();
    p.items.clear();
    p.feedLoading = false;
    p.feedLoadingMore = false;
    p.loadMore = nullptr;

    addText(p, T("Не удалось загрузить список проектов: ", "Failed to load repositories: ") + err,
            22, pal.red, 12, true);
    if (err.find("Rate Limit") != std::string::npos && gGithubToken.empty()) {
        addText(p, T("Без входа в аккаунт GitHub ограничивает поиск до 10 запросов в минуту и 60 в час.",
                     "Without signing in, GitHub limits search to 10 req/min and API to 60 req/hr."),
                19, pal.textSecondary, 14);
        Item& ab = addButton(p, T("Войти в GitHub по QR-коду с телефона (5000 запросов/час)",
                                  "Sign in to GitHub via Phone QR Code (5,000 req/hr)"),
                             T("Войти", "Sign in"),
                             []() { deferred = []() { pushPage(buildAuthPage()); }; }, ICON_USER);
        ab.primaryBtn = true;
    }
    addButton(p, T("Повторить загрузку", "Retry"), "B",
              []() { deferred = []() { requestMainFeedLoad(true, true); }; }, ICON_REFRESH);
    layoutPage(p);
}

static Page* createMainFeedShellPage() {
    Page* p = new Page();
    p->showTabs = true;
    p->feedLoading = true;
    p->titleFn = []() {
        if (gSet.globalSearch && !gQuery.empty()) return "GitHub Browser NX: " + gQuery;
        return std::string("GitHub Browser NX");
    };
    layoutPage(*p);
    return p;
}

static void requestMainFeedLoad(bool forceRefresh, bool immediate) {
    if (stackPages.empty()) return;
    Page& mainP = *stackPages[0];
    gFeedGeneration++;
    retireActiveFeedJob();

    FeedQueryParams qp = currentFeedParams();
    std::string key = makeFeedCacheKey(qp);

    if (forceRefresh) {
        gParsedFeedCache.erase(key);
    } else {
        auto it = gParsedFeedCache.find(key);
        if (it != gParsedFeedCache.end() && (SDL_GetTicks() - it->second.tick) < 5 * 60 * 1000) {
            gFeedPending = false;
            const CachedFeedSnapshot& snap = it->second;
            populateMainFeedSuccess(mainP, qp, snap.repos, snap.usingGql, snap.more, snap.nextRestPage, snap.gqlCursor);
            return;
        }
    }

    mainP.items.clear();
    mainP.focus = -1;
    mainP.scroll = 0;
    mainP.contentH = 0;
    mainP.loadMore = nullptr;
    mainP.feedLoading = true;
    mainP.feedLoadingMore = false;

    gFeedPending = true;
    gFeedPendingForce = forceRefresh;
    gFeedStartAt = SDL_GetTicks() + (immediate ? 0 : 100);
}

static void tickMainFeedAsync() {
    reapRetiredFeedJobs(false);
    if (stackPages.empty()) return;
    Page& mainP = *stackPages[0];

    if (stackPages.size() == 1 && gAuthChangedReloadFeed) {
        gAuthChangedReloadFeed = false;
        gParsedFeedCache.clear();
        requestMainFeedLoad(false, true);
    }

    if (gFeedPending && !gActiveFeedJob && (int32_t)(SDL_GetTicks() - gFeedStartAt) >= 0) {
        gFeedPending = false;
        auto job = std::make_shared<FeedAsyncJob>();
        job->generation = gFeedGeneration;
        job->params = currentFeedParams();
        job->cacheKey = makeFeedCacheKey(job->params);
        job->isLoadMore = false;
        job->forceRefresh = gFeedPendingForce;
        job->checkStartupUpdate = gFeedCheckUpdateNext;
        gFeedCheckUpdateNext = false;
        gActiveFeedJob = job;
        job->startThread();
    }

    if (gActiveFeedJob && gActiveFeedJob->done.load(std::memory_order_acquire)) {
        auto job = gActiveFeedJob;
        gActiveFeedJob.reset();
        if (job->started) {
            threadWaitForExit(&job->th);
            threadClose(&job->th);
            job->started = false;
        }

        if (!job->cancel.load() && job->generation == gFeedGeneration) {
            if (!job->isLoadMore) {
                if (job->ok) {
                    if (gParsedFeedCache.size() >= 16) gParsedFeedCache.clear();
                    gParsedFeedCache[job->cacheKey] = {
                        job->repos, job->usedGql, job->hasMore,
                        job->outNextRestPage, job->outGqlCursor, SDL_GetTicks()
                    };
                    populateMainFeedSuccess(mainP, job->params, job->repos, job->usedGql,
                                            job->hasMore, job->outNextRestPage, job->outGqlCursor);
                } else if (job->err != "cancelled") {
                    populateMainFeedError(mainP, job->err);
                }
            } else if (job->moreState) {
                mainP.feedLoadingMore = false;
                if (job->ok) {
                    auto& st = *job->moreState;
                    st.more = job->hasMore;
                    if (job->usedGql) st.gqlCursor = job->outGqlCursor;
                    else st.nextRestPage = job->outNextRestPage;
                    int oldFocus = mainP.focus;
                    appendRepoCards(mainP, job->repos, st);
                    computeLayout(mainP);
                    if (oldFocus >= 0 && oldFocus + 1 < (int)mainP.items.size() && isFocusable(mainP.items[oldFocus + 1])) {
                        mainP.focus = oldFocus + 1;
                        ensureVisible(mainP);
                    }
                } else if (job->err != "cancelled") {
                    toast(T("Ошибка подгрузки: ", "Load error: ") + job->err);
                }
            }
        }

        if (job->foundSelfUpdate && stackPages.size() == 1) {
            pushPage(buildUpdatePage(job->selfUpdate));
        }
    }
}

static void switchCategory(int newCat) {
    newCat = (newCat + NUM_CATEGORIES) % NUM_CATEGORIES;
    if (newCat == gCategory && (!gSet.globalSearch || gQuery.empty())) return;
    gCategory = newCat;
    if (gSet.globalSearch) gSet.globalSearch = false;
    requestMainFeedLoad(false, false);
}

static void cycleSort() {
    gSort = (gSort + 1) % 3;
    requestMainFeedLoad(false, false);
}

// ---------- Search Page ----------

static void executeSearch(const std::string& q) {
    gQuery = q;
    if (!q.empty()) addHistory(q);
    saveSettings();
    while (stackPages.size() > 1) {
        delete stackPages.back();
        stackPages.pop_back();
    }
    requestMainFeedLoad(false, true);
}

static Page* buildSearchPage(const std::string& query) {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->titleFn = []() { return T("Поиск проектов", "Search repositories"); };

    addText(*p, T("Режим области поиска", "Search scope"), 19, pal.accent, 6, true);
    addButton(*p,
        gSet.globalSearch
            ? T("Область: Весь GitHub (любые авторы и проекты)", "Scope: Entire GitHub (any project or author)")
            : T("Область: Проекты Nintendo Switch (", "Scope: Nintendo Switch projects (") + categoryLabel(gCategory) + ")",
        T("Переключить", "Toggle"),
        [query]() {
            deferred = [query]() {
                gSet.globalSearch = !gSet.globalSearch;
                saveSettings();
                replaceTop(buildSearchPage(query));
            };
        }, gSet.globalSearch ? ICON_GLOBE : ICON_SEARCH);

    addText(*p, T("Поисковый запрос", "Search query"), 19, pal.accent, 6, true);
    Item& f = addButton(*p, "", "", [query]() {
        deferred = [query]() {
            std::string out;
            if (askText(T("Введите поисковый запрос", "Enter search query"), query, out, 120))
                executeSearch(trimStr(out));
        };
    });
    f.field = true;
    f.text = query;

    if (!gQuery.empty()) {
        addButton(*p, T("Сбросить текущий фильтр («", "Clear active filter (\"") + gQuery + T("»)", "\")"),
                  T("Сбросить", "Clear"),
                  []() { deferred = []() { executeSearch(""); }; }, ICON_REFRESH);
    }

    if (!gHistory.empty()) {
        pushItem(*p, K_RULE);
        addText(*p, T("История поиска", "Recent searches"), 19, pal.accent, 8, true);
        for (const auto& h : gHistory) {
            std::string hq = h;
            addButton(*p, hq, T("Найти", "Search"), [hq]() { deferred = [hq]() { executeSearch(hq); }; }, ICON_SEARCH);
        }
        addButton(*p, T("Очистить историю поиска", "Clear search history"), "",
            [query]() {
                deferred = [query]() {
                    gHistory.clear();
                    saveSettings();
                    replaceTop(buildSearchPage(query));
                };
            });
    }

    layoutPage(*p);
    return p;
}

// ---------- Self-Update (`argv[0]` aware) ----------

static bool fetchLatestSelfRelease(UpdInfo& u, std::string& err, PadState* cancelPad, std::atomic<bool>* cancelFlag) {
    std::string body;
    if (!httpGet("https://api.github.com/repos/Ebush1yKoz/ghbrowser-nx/releases/latest", body, err,
                 "Accept: application/vnd.github+json", false, cancelPad, cancelFlag)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = "bad JSON"; return false; }
    u.tag = jStr(j, "tag_name");
    u.body = jStr(j, "body");
    if (j.contains("assets") && j["assets"].is_array()) {
        for (const auto& a : j["assets"]) {
            if (jStr(a, "name") == "ghbrowser.nro") u.url = jStr(a, "browser_download_url");
        }
    }
    if (u.tag.empty()) { err = "no tag"; return false; }
    return true;
}

static void installSelfUpdate(const UpdInfo& u) {
    const std::string target = gSelfNroPath;
    const std::string tmp = target + ".new";
    size_t sl = target.find_last_of('/');
    if (sl != std::string::npos) ensureDirs(target.substr(0, sl));

    DlCtx ctx{T("Обновление GH Browser", "Updating GH Browser"), "ghbrowser.nro (" + u.tag + ")"};
    drawProgressScreen(ctx.title, ctx.name, 0.0, "0%");
    std::string err;
    if (!downloadToFile(u.url, tmp, err, dlProgressCb, &ctx)) {
        toast(T("Ошибка обновления: ", "Update failed: ") + err);
        return;
    }

    bool validNro = false;
    FILE* f = fopen(tmp.c_str(), "rb");
    if (f) {
        char hdr[0x14] = {0};
        size_t n = fread(hdr, 1, sizeof(hdr), f);
        fclose(f);
        validNro = (n == sizeof(hdr) && std::memcmp(hdr + 0x10, "NRO0", 4) == 0);
    }
    if (!validNro) {
        remove(tmp.c_str());
        toast(T("Скачанный файл повреждён", "Downloaded NRO file is invalid"));
        return;
    }

    remove(target.c_str());
    if (rename(tmp.c_str(), target.c_str()) != 0) {
        toast(T("Не удалось заменить файл. Сохранено как: ", "Could not replace file. Saved as: ") + tmp);
        return;
    }
    drawLoadingOverlay(T("Обновлено до ", "Updated to ") + u.tag,
                       T("Приложение сейчас закроется — запусти его снова.", "Closing app — please relaunch from Homebrew Menu."));
    SDL_Delay(2400);
    gQuitRequest = true;
}

static Page* buildUpdatePage(const UpdInfo& u) {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->titleFn = []() { return T("Доступно обновление GH Browser", "GH Browser Update Available"); };
    addText(*p, T("Новая версия: ", "New version: ") + u.tag + "   •   " +
                T("Текущая: v", "Current: v") + APP_VERSION_STR, 24, pal.green, 12, true);

    std::string notes = cutUtf8(cleanMarkdownPreview(u.body), 650);
    if (!notes.empty()) addText(*p, notes, 19, pal.textPrimary, 14);

    addText(*p, T("Будет обновлён файл: ", "Target file: ") + gSelfNroPath, 17, pal.textSecondary, 16);

    Item& b1 = addButton(*p, T("Обновить сейчас", "Update now"), u.tag, [u]() { installSelfUpdate(u); }, ICON_DOWNLOAD);
    b1.primaryBtn = true;
    addButton(*p, T("Позже", "Not now"), "", []() {
        deferred = []() {
            if (stackPages.size() > 1) { delete stackPages.back(); stackPages.pop_back(); }
        };
    });
    layoutPage(*p);
    return p;
}

static void checkSelfUpdate(bool manual) {
    if (manual) drawLoadingOverlay(T("Проверка обновлений...", "Checking for updates..."));
    UpdInfo u;
    std::string err;
    if (!fetchLatestSelfRelease(u, err)) {
        if (manual && err != "cancelled") toast(T("Не удалось проверить обновления: ", "Update check failed: ") + err);
        return;
    }
    if (!isNewerVer(u.tag, std::string("v") + APP_VERSION_STR)) {
        if (manual) toast(T("Установлена самая свежая версия (v", "You are on the latest version (v") + APP_VERSION_STR + ")");
        return;
    }
    if (u.url.empty()) {
        if (manual) toast(T("В релизе пока нет файла ghbrowser.nro", "ghbrowser.nro asset missing in release"));
        return;
    }
    pushPage(buildUpdatePage(u));
}

// ---------- Interactive QR Code Authentication Modals & Page ----------

static void applyVerifiedToken(const std::string& token, const std::string& user) {
    gGithubToken = trimStr(token);
    setGithubTokenSnapshot(gGithubToken);
    gGithubUser = user;
    gTokenInvalid.store(false);
    clearApiCache();
    clearGqlCache();
    gParsedFeedCache.clear();
    gAuthChangedReloadFeed = true;
    saveSettings();
    toast(T("Вход выполнен: @", "Signed in as @") + user + T(" (лимит 5000/ч)", " (5,000 req/hr)"), 4200);
}

static void runWifiQrLoginModal() {
    WifiLoginServer srv;
    std::string url, err;
    if (!srv.start(gLang, url, err)) {
        toast(err);
        return;
    }
    int qrPx = 0;
    SDL_Texture* qrTex = createQrTexture(ren, url, 290, qrPx);
    if (!qrTex) {
        srv.stop();
        toast(T("Не удалось сгенерировать QR-код", "Failed to generate QR code"));
        return;
    }

    const Palette& pal = curTheme();
    std::string statusMsg = T("Ожидание сканирования QR-кода...", "Waiting for phone connection...");
    SDL_Color statusCol = pal.accent;

    while (appletMainLoop() && !gQuitRequest) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_B) break;
        SDL_Event e;
        bool cancelTap = false;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { gQuitRequest = true; break; }
            if (e.type == SDL_FINGERUP && e.tfinger.y * SH > SH - 80) cancelTap = true;
        }
        if (cancelTap) break;

        std::string candToken;
        if (srv.poll(candToken)) {
            statusMsg = T("Проверка токена на GitHub...", "Verifying token with GitHub...");
            SDL_SetRenderDrawColor(ren, pal.bg.r, pal.bg.g, pal.bg.b, 255);
            SDL_RenderClear(ren);
            drawLoadingOverlay(statusMsg);

            std::string user, vErr;
            if (verifyGithubToken(candToken, user, vErr, &pad)) {
                srv.sendAuthResultToClient(true, user);
                srv.stop();
                SDL_DestroyTexture(qrTex);
                applyVerifiedToken(candToken, user);
                return;
            } else {
                srv.sendAuthResultToClient(false, vErr);
                statusMsg = T("Ошибка токена: ", "Invalid token: ") + vErr;
                statusCol = pal.red;
            }
        }

        SDL_SetRenderDrawColor(ren, pal.bg.r, pal.bg.g, pal.bg.b, 255);
        SDL_RenderClear(ren);

        int cw = 1040, ch = 520;
        int cx = (SW - cw) / 2, cy = (SH - ch) / 2;
        uiFillRound(ren, cx, cy, cw, ch, 18, pal.cardBg);
        uiStrokeRound(ren, cx, cy, cw, ch, 18, 2, pal.cardBorder);

        // QR Code on left
        int qx = cx + 46, qy = cy + (ch - qrPx) / 2;
        uiFillRound(ren, qx - 12, qy - 12, qrPx + 24, qrPx + 24, 14, {255, 255, 255, 255});
        SDL_Rect qDst = {qx, qy, qrPx, qrPx};
        SDL_RenderCopy(ren, qrTex, nullptr, &qDst);

        // Instructions on right
        int rx = qx + qrPx + 48, rw = cx + cw - 40 - rx, ry = cy + 44;
        ry += drawText(T("Вход в GitHub по QR-коду (Wi-Fi)", "Sign in to GitHub via QR Code (Wi-Fi)"),
                       27, pal.textPrimary, rx, ry, rw, 1) + 18;
        ry += drawText(T("1. Убедись, что телефон и Switch подключены к одной Wi-Fi сети, и наведи камеру телефона на QR-код слева.",
                         "1. Connect your phone to the same Wi-Fi as your Switch and scan the QR code on the left."),
                       20, pal.textSecondary, rx, ry, rw) + 14;
        ry += drawText(T("2. На открывшейся странице нажми кнопку создания токена GitHub (без галочек прав!) и отправь его на консоль в 1 касание.",
                         "2. On the mobile page, tap the button to create a read-only GitHub token and beam it straight to your console."),
                       20, pal.textSecondary, rx, ry, rw) + 22;

        uiFillRound(ren, rx, ry, rw, 44, 10, pal.pillBg);
        drawText(url, 20, pal.accent, rx + 16, ry + 10, 0, 1);
        ry += 64;

        drawText(statusMsg, 20, statusCol, rx, ry, rw, 1);
        drawKeyPrompt("B", T("Отмена / Назад", "Cancel / Back"), ICON_NONE, rx, cy + ch - 38);

        SDL_RenderPresent(ren);
        if (!gHasVsync) SDL_Delay(16);
    }

    srv.stop();
    SDL_DestroyTexture(qrTex);
}

static void runDeviceFlowQrModal(const std::string& clientId) {
    drawLoadingOverlay(T("Запрос кода устройства у GitHub...", "Requesting device code from GitHub..."),
                       T("Нажми B для отмены", "Press B to cancel"));
    DeviceFlowState st;
    std::string err;
    if (!startGithubDeviceFlow(clientId, st, err, &pad)) {
        if (err != "cancelled") toast(T("Ошибка Device Flow: ", "Device Flow error: ") + err, 4500);
        return;
    }

    std::string qrUrl = !st.verificationUriComplete.empty() ? st.verificationUriComplete : st.verificationUri;
    int qrPx = 0;
    SDL_Texture* qrTex = createQrTexture(ren, qrUrl, 280, qrPx);
    if (!qrTex) {
        toast(T("Не удалось создать QR-код", "Failed to generate QR code"));
        return;
    }

    const Palette& pal = curTheme();
    Uint32 startTick = SDL_GetTicks();
    Uint32 nextPoll = startTick + (Uint32)(st.intervalSec * 1000);
    std::string statusMsg = T("Ожидание подтверждения в браузере...", "Waiting for authorization on phone/PC...");

    while (appletMainLoop() && !gQuitRequest) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & HidNpadButton_B) break;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) { gQuitRequest = true; break; }
        }

        Uint32 now = SDL_GetTicks();
        if ((int)((now - startTick) / 1000) >= st.expiresInSec) {
            toast(T("Время кода истекло, попробуй снова", "Device code expired, please try again"));
            break;
        }
        if (now >= nextPoll) {
            std::string tok, pErr;
            int pr = pollGithubDeviceFlow(clientId, st, tok, pErr);
            if (pr == 1) {
                std::string user, vErr;
                if (verifyGithubToken(tok, user, vErr, &pad)) {
                    SDL_DestroyTexture(qrTex);
                    applyVerifiedToken(tok, user);
                    return;
                }
            } else if (pr < 0) {
                toast(T("Ошибка авторизации: ", "Authorization failed: ") + pErr);
                break;
            }
            nextPoll = SDL_GetTicks() + (Uint32)(st.intervalSec * 1000);
        }

        SDL_SetRenderDrawColor(ren, pal.bg.r, pal.bg.g, pal.bg.b, 255);
        SDL_RenderClear(ren);

        int cw = 1040, ch = 520;
        int cx = (SW - cw) / 2, cy = (SH - ch) / 2;
        uiFillRound(ren, cx, cy, cw, ch, 18, pal.cardBg);
        uiStrokeRound(ren, cx, cy, cw, ch, 18, 2, pal.cardBorder);

        int qx = cx + 46, qy = cy + (ch - qrPx) / 2;
        uiFillRound(ren, qx - 12, qy - 12, qrPx + 24, qrPx + 24, 14, {255, 255, 255, 255});
        SDL_Rect qDst = {qx, qy, qrPx, qrPx};
        SDL_RenderCopy(ren, qrTex, nullptr, &qDst);

        int rx = qx + qrPx + 48, rw = cx + cw - 40 - rx, ry = cy + 44;
        ry += drawText("GitHub Device Flow", 28, pal.textPrimary, rx, ry, rw, 1) + 16;
        ry += drawText(T("Отсканируй QR-код или открой ", "Scan the QR code or visit ") + st.verificationUri +
                       T(" и введи этот одноразовый код:", " and enter this code:"),
                       20, pal.textSecondary, rx, ry, rw) + 22;

        Tex ct = getText(st.userCode, 44, pal.gold, 0, 1);
        uiFillRound(ren, rx, ry, ct.w + 48, ct.h + 24, 14, pal.pillBg);
        uiStrokeRound(ren, rx, ry, ct.w + 48, ct.h + 24, 14, 2, pal.gold);
        drawText(st.userCode, 44, pal.gold, rx + 24, ry + 12, 0, 1);
        ry += ct.h + 48;

        drawText(statusMsg, 20, pal.accent, rx, ry, rw, 1);
        drawKeyPrompt("B", T("Отмена", "Cancel"), ICON_NONE, rx, cy + ch - 38);

        SDL_RenderPresent(ren);
        if (!gHasVsync) SDL_Delay(16);
    }

    SDL_DestroyTexture(qrTex);
}

static Page* buildAuthPage() {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->titleFn = []() { return T("Аккаунт GitHub и лимиты API", "GitHub Account & API Limits"); };

    if (!gGithubToken.empty()) {
        std::string who = !gGithubUser.empty() ? ("@" + gGithubUser) : T("Токен активен", "Token active");
        addText(*p, T("✓ Вы авторизованы: ", "✓ Signed in: ") + who, 23, pal.green, 8, true);
        if (gTokenInvalid.load()) {
            addText(*p, T("Внимание: сохранённый токен отклонён GitHub (HTTP 401). Обновите вход.",
                          "Warning: saved token was rejected by GitHub (HTTP 401). Please sign in again."),
                    19, pal.red, 10, true);
        }
    } else {
        addText(*p, T("Статус: Гостевой режим (без токена — 60 запросов/час, поиск 10/мин)",
                      "Status: Guest mode (unauthenticated — 60 req/hr, search 10/min)"),
                21, pal.gold, 8, true);
    }

    addText(*p, T("Текущий остаток лимита API: ", "Remaining API quota: ") + rateLimitText(gLang) +
                T("\nС аккаунтом GitHub лимит вырастает до 5000 запросов/час, а в списке проектов сразу видны теги свежих релизов!",
                  "\nSigning in unlocks 5,000 req/hr and displays live release tags right on repository cards!"),
            18, pal.textSecondary, 16);

    Item& qrBtn = addButton(*p,
        T("Войти с телефона по QR-коду (Wi-Fi мост)", "Sign in with Phone via QR Code (Wi-Fi Bridge)"),
        T("Рекомендуется", "Recommended"),
        []() {
            deferred = []() {
                runWifiQrLoginModal();
                replaceTop(buildAuthPage());
            };
        }, ICON_USER);
    qrBtn.primaryBtn = true;

    addButton(*p,
        T("Вход через GitHub Device Flow (github.com/login/device)", "Sign in via GitHub Device Flow (github.com/login/device)"),
        gOauthClientId.empty() ? T("Нужен Client ID", "Set Client ID") : "QR",
        []() {
            deferred = []() {
                if (gOauthClientId.empty()) {
                    std::string cid;
                    if (askText(T("GitHub OAuth App Client ID (Ov23... / Iv1...)", "Enter GitHub OAuth Client ID"), "", cid, 80)) {
                        cid = trimStr(cid);
                        if (!cid.empty()) {
                            gOauthClientId = cid;
                            saveSettings();
                        }
                    }
                }
                if (!gOauthClientId.empty()) {
                    runDeviceFlowQrModal(gOauthClientId);
                    replaceTop(buildAuthPage());
                }
            };
        }, ICON_GLOBE);

    addButton(*p,
        T("Ввести токен вручную (ghp_... / github_pat_...)", "Enter Personal Access Token manually"),
        T("Клавиатура", "Keyboard"),
        []() {
            deferred = []() {
                std::string tok;
                if (askText(T("Вставьте GitHub Personal Access Token", "Enter GitHub Personal Access Token"), gGithubToken, tok, 200)) {
                    tok = trimStr(tok);
                    if (!tok.empty()) {
                        drawLoadingOverlay(T("Проверка токена на GitHub...", "Verifying token..."));
                        std::string user, err;
                        if (verifyGithubToken(tok, user, err, &pad)) {
                            applyVerifiedToken(tok, user);
                        } else if (err != "cancelled") {
                            toast(T("Неверный токен: ", "Token check failed: ") + err, 4500);
                        }
                        replaceTop(buildAuthPage());
                    }
                }
            };
        }, ICON_SETTINGS);

    if (!gOauthClientId.empty()) {
        addButton(*p, T("Изменить OAuth Client ID: ", "Change OAuth Client ID: ") + gOauthClientId,
                  T("Изменить", "Edit"),
                  []() {
                      deferred = []() {
                          std::string cid;
                          if (askText("OAuth Client ID", gOauthClientId, cid, 80)) {
                              gOauthClientId = trimStr(cid);
                              saveSettings();
                              replaceTop(buildAuthPage());
                          }
                      };
                  });
    }

    if (!gGithubToken.empty()) {
        pushItem(*p, K_RULE);
        addButton(*p, T("Выйти из аккаунта GitHub (удалить токен)", "Sign out of GitHub (clear token)"),
                  T("Выйти", "Sign out"),
                  []() {
                      deferred = []() {
                          gGithubToken.clear();
                          setGithubTokenSnapshot("");
                          gGithubUser.clear();
                          gTokenInvalid.store(false);
                          gRateLimit.store(-1);
                          gRateRemaining.store(-1);
                          clearApiCache();
                          clearGqlCache();
                          gParsedFeedCache.clear();
                          gAuthChangedReloadFeed = true;
                          saveSettings();
                          toast(T("Вы вышли из аккаунта", "Signed out"));
                          replaceTop(buildAuthPage());
                      };
                  });
    }

    layoutPage(*p);
    return p;
}

// ---------- Directory Picker & Settings Screens ----------

static Page* buildDirPage(const std::string& cur) {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->title = T("Выбор папки: ", "Choose folder: ") + cur;

    Item& sel = addButton(*p, T("Выбрать эту папку: ", "Use this folder: ") + cur, T("Применить", "Select"),
        [cur]() {
            deferred = [cur]() {
                gSet.dir = cur;
                saveSettings();
                toast(T("Папка загрузок: ", "Download folder: ") + cur);
                delete stackPages.back();
                stackPages.pop_back();
                replaceTop(buildSettingsPage());
            };
        }, ICON_CHECK);
    sel.primaryBtn = true;

    if (cur != "sdmc:/") {
        addButton(*p, T(".. (на уровень выше)", ".. (up one level)"), "",
            [cur]() {
                std::string par = parentPath(cur);
                deferred = [par]() { replaceTop(buildDirPage(par)); };
            }, ICON_FOLDER);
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
        return lowerStr(a) < lowerStr(b);
    });
    for (const auto& n : names) {
        std::string nx = joinPath(cur, n);
        addButton(*p, n + "/", "", [nx]() { deferred = [nx]() { replaceTop(buildDirPage(nx)); }; }, ICON_FOLDER);
    }
    if (names.empty()) addText(*p, T("(вложенных папок нет)", "(no subfolders)"), 19, pal.textMuted, 10);
    layoutPage(*p);
    return p;
}

static Page* buildSettingsPage() {
    const Palette& pal = curTheme();
    Page* p = new Page();
    p->titleFn = []() { return T("Настройки", "Settings"); };

    // 1. GitHub Account & QR Login
    addText(*p, T("Аккаунт GitHub (снятие лимитов API)", "GitHub Account (5,000 req/hr API quota)"), 19, pal.accent, 6, true);
    std::string accTitle = !gGithubToken.empty()
        ? (T("Аккаунт: ", "Account: ") + (!gGithubUser.empty() ? ("@" + gGithubUser) : std::string("Token")) +
           "  •  " + T("Лимит: ", "Quota: ") + rateLimitText(gLang))
        : T("Войти в GitHub по QR-коду с телефона / токену", "Sign in to GitHub via Phone QR Code / Token");
    Item& authBtn = addButton(*p, accTitle, !gGithubToken.empty() ? T("Управление", "Manage") : T("Войти (QR)", "Sign in (QR)"),
        []() { deferred = []() { pushPage(buildAuthPage()); }; }, ICON_USER);
    if (gGithubToken.empty()) authBtn.primaryBtn = true;

    // 2. Theme Switcher (GitHub Dark <-> Switch Horizon Dark)
    addText(*p, T("Оформление и язык", "Appearance & Language"), 19, pal.accent, 6, true);
    std::string themeName = (gThemeId == THEME_GITHUB_DARK) ? "GitHub Dark" : "Switch Horizon Dark";
    addButton(*p, T("Тема интерфейса: ", "UI Theme: ") + themeName, T("Сменить", "Switch"),
        []() {
            deferred = []() {
                gThemeId = (gThemeId == THEME_GITHUB_DARK) ? THEME_SWITCH_DARK : THEME_GITHUB_DARK;
                clearTexCache();
                saveSettings();
                replaceTop(buildSettingsPage());
            };
        }, ICON_SETTINGS);

    addButton(*p, T("Язык интерфейса: ", "Language: ") + std::string(gLang == 0 ? "Русский" : "English"),
              T("Сменить", "Switch"),
        []() {
            deferred = []() {
                gLang = (gLang == 0) ? 1 : 0;
                saveSettings();
                replaceTop(buildSettingsPage());
            };
        }, ICON_GLOBE);

    // 3. Downloads & Updates
    addText(*p, T("Файлы и обновления", "Storage & Updates"), 19, pal.accent, 6, true);
    addButton(*p, T("Папка загрузок по умолчанию: ", "Default download folder: ") + gSet.dir,
              T("Выбрать", "Browse"),
              []() { deferred = []() { pushPage(buildDirPage(gSet.dir)); }; }, ICON_FOLDER);

    addButton(*p, T("Проверить обновления GitHub Browser NX", "Check for GitHub Browser NX updates"),
              std::string("v") + APP_VERSION_STR,
              []() { deferred = []() { checkSelfUpdate(true); }; }, ICON_REFRESH);

    pushItem(*p, K_RULE);
    Item& banner = pushItem(*p, K_APP_BANNER);
    banner.gap = 12;
    p->bottomNote = T("Автор: ", "Author: ") + std::string("Max Jansen, ") + std::to_string(currentYear()) +
                    "  •  jansen.max.dev@gmail.com";
    layoutPage(*p);
    return p;
}

// ---------- Favorites Removal & Touch Dispatch ----------

static void handleFavKeyAction(Page& p) {
    if (p.favMode == 1 && p.hasRepo) {
        toggleFav(p.repo);
    } else if (p.favMode == 2 && p.focus >= 0 && p.focus < (int)p.items.size() && p.items[p.focus].kind == K_REPO_CARD) {
        std::string nm = p.items[p.focus].cardRepo.name;
        int ord = 0;
        for (int i = 0; i < p.focus; i++) if (isFocusable(p.items[i])) ord++;
        int sc = p.scroll;
        std::string k = lowerStr(nm);
        gFavs.erase(std::remove_if(gFavs.begin(), gFavs.end(), [&](const Repo& x) { return lowerStr(x.name) == k; }), gFavs.end());
        saveSettings();
        toast(T("Удалено из избранного", "Removed from favorites"));

        Page* np = buildFavPage();
        np->scroll = sc;
        clampScroll(*np);
        int idx = 0, last = -1;
        for (int i = 0; i < (int)np->items.size(); i++) {
            if (!isFocusable(np->items[i])) continue;
            last = i;
            if (idx == ord) { np->focus = i; break; }
            idx++;
        }
        if (np->focus < 0 || idx < ord) np->focus = last;
        if (np->focus >= 0) ensureVisible(*np);
        replaceTop(np);
    }
}

static bool hitRect(const SDL_Rect& r, int x, int y) {
    return r.w > 0 && x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

static void tapAt(Page& p, int x, int y) {
    if (hitRect(exitBtnRect, x, y)) { gQuitRequest = true; return; }
    if (stackPages.size() == 1 && hitRect(sortHeaderRect, x, y)) {
        deferred = []() { cycleSort(); };
        return;
    }
    if (stackPages.size() == 1 && hitRect(authChipRect, x, y)) {
        deferred = []() { pushPage(buildAuthPage()); };
        return;
    }
    if (p.showTabs) {
        for (int c = 0; c < (int)tabRects.size(); c++) {
            if (hitRect(tabRects[c], x, y)) {
                deferred = [c]() { switchCategory(c); };
                return;
            }
        }
    }
    if (hitRect(xHintRect, x, y)) {
        if (stackPages.size() == 1) deferred = []() { pushPage(buildSearchPage(gQuery)); };
        else if (p.favMode) deferred = []() { handleFavKeyAction(*stackPages.back()); };
        return;
    }
    if (hitRect(bHintRect, x, y)) {
        if (stackPages.size() > 1) {
            deferred = []() {
                Page* back = stackPages.back();
                retireSubpageJobs(back);
                delete back;
                stackPages.pop_back();
            };
        } else {
            deferred = []() {
                if (!gQuery.empty()) {
                    gQuery.clear();
                    gSet.globalSearch = false;
                    saveSettings();
                    requestMainFeedLoad(false, true);
                } else {
                    clearApiCache();
                    clearGqlCache();
                    gParsedFeedCache.clear();
                    requestMainFeedLoad(true, true);
                }
            };
        }
        return;
    }
    if (stackPages.size() == 1 && hitRect(zlHintRect, x, y)) {
        deferred = []() { cycleSort(); };
        return;
    }
    if (stackPages.size() == 1 && hitRect(zrHintRect, x, y)) {
        deferred = []() { openFavorites(); };
        return;
    }
    if (stackPages.size() == 1 && hitRect(minusHintRect, x, y)) {
        deferred = []() { pushPage(buildSettingsPage()); };
        return;
    }
    if (hitRect(yPillRect, x, y)) {
        auto act = currentYAction(p);
        if (act) act();
        return;
    }

    int vTop = viewTop(p), vBot = viewBot();
    if (y < vTop || y >= vBot || x > SW - 24) return;
    for (size_t i = 0; i < p.items.size(); i++) {
        Item& it = p.items[i];
        if (!isFocusable(it)) continue;
        int iy = vTop + it.y - p.scroll;
        int ih = it.h - it.gap;
        if (y >= iy && y < iy + ih) {
            p.focus = (int)i;
            if (it.action) it.action();
            return;
        }
    }
}

// ---------- Main Application Lifecycle ----------

static int runApp() {
    logLine("start v" APP_VERSION_STR);
    SocketInitConfig sockCfg = *socketGetDefaultInitConfig();
    sockCfg.tcp_tx_buf_size     = 0x10000;
    sockCfg.tcp_rx_buf_size     = 0x20000;
    sockCfg.tcp_tx_buf_max_size = 0x20000;
    sockCfg.tcp_rx_buf_max_size = 0x40000;
    sockCfg.sb_efficiency       = 4;
    sockCfg.num_bsd_sessions    = 6;
    if (R_FAILED(socketInitialize(&sockCfg))) {
        socketInitializeDefault();
    }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    plInitialize(PlServiceType_User);
    timeOk = R_SUCCEEDED(timeInitialize());
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);

    gLang = 1;
    if (R_SUCCEEDED(setInitialize())) {
        u64 code = 0;
        if (R_SUCCEEDED(setGetSystemLanguage(&code))) {
            char lb[9] = {0};
            std::memcpy(lb, &code, 8);
            if (std::strncmp(lb, "ru", 2) == 0) gLang = 0;
        }
        setExit();
    }
    loadSettings();

    if (SDL_Init(SDL_INIT_VIDEO) != 0) { logLine("SDL_Init failed"); return 1; }
    TTF_Init();
    win = SDL_CreateWindow("GitHub Browser NX", 0, 0, SW, SH, 0);
    if (!win) { logLine("window failed"); return 1; }

    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (ren) {
        gHasVsync = true;
        logLine("renderer accelerated+vsync ok");
    } else {
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
        gHasVsync = false;
        logLine("renderer software fallback ok");
    }
    if (!ren) { logLine("renderer failed"); return 1; }

    SDL_RenderSetLogicalSize(ren, SW, SH);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    if (R_FAILED(plGetSharedFontByType(&fontData, PlSharedFontType_Standard)))
        logLine("shared font failed");
    int imgFlags = IMG_INIT_PNG | IMG_INIT_JPG;
#ifdef IMG_INIT_WEBP
    imgFlags |= IMG_INIT_WEBP;
#endif
    IMG_Init(imgFlags);

    // Load embedded small (header) & large (Settings banner) app icons
    {
        SDL_RWops* rwS = SDL_RWFromConstMem(APP_ICON_SMALL_PNG, (int)APP_ICON_SMALL_PNG_len);
        if (rwS) {
            SDL_Surface* sf = IMG_Load_RW(rwS, 1);
            if (sf) {
                gAppIconSmallTex = SDL_CreateTextureFromSurface(ren, sf);
                if (gAppIconSmallTex) SDL_SetTextureBlendMode(gAppIconSmallTex, SDL_BLENDMODE_BLEND);
                SDL_FreeSurface(sf);
            }
        }
        SDL_RWops* rwL = SDL_RWFromConstMem(APP_ICON_LARGE_PNG, (int)APP_ICON_LARGE_PNG_len);
        if (rwL) {
            SDL_Surface* sf = IMG_Load_RW(rwL, 1);
            if (sf) {
                gAppIconLargeTex = SDL_CreateTextureFromSurface(ren, sf);
                if (gAppIconLargeTex) SDL_SetTextureBlendMode(gAppIconLargeTex, SDL_BLENDMODE_BLEND);
                SDL_FreeSurface(sf);
            }
        }
    }

    stackPages.push_back(createMainFeedShellPage());
    gFeedCheckUpdateNext = true;
    requestMainFeedLoad(false, true);

    bool running = true;
    bool touching = false, dragged = false, sbDrag = false;
    float startY = 0, lastY = 0;
    Uint32 holdStart = 0, lastRep = 0, holdStart2 = 0, lastRep2 = 0;
    float vel = 0, accum = 0;
    int overscroll = 0;
    bool overFired = false;
    Uint32 lastFrame = SDL_GetTicks(), lastMoveT = 0;
    Page* lastPg = nullptr;

    const u64 DPAD_LEFT  = HidNpadButton_Left | HidNpadButton_StickLLeft;
    const u64 DPAD_RIGHT = HidNpadButton_Right | HidNpadButton_StickLRight;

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
        bool mainPg = (stackPages.size() == 1);

        if (down & HidNpadButton_Plus) running = false;

        if ((down & HidNpadButton_B) && !mainPg) {
            Page* back = stackPages.back();
            retireSubpageJobs(back);
            delete back;
            stackPages.pop_back();
            continue;
        }
        if ((down & HidNpadButton_ZR) && p.favMode == 2 && !mainPg) {
            delete stackPages.back();
            stackPages.pop_back();
            continue;
        }

        // L / R switch Category Tabs on Main Screen, and Page Up/Down on subpages
        if (mainPg && p.showTabs) {
            if (down & HidNpadButton_L) { switchCategory(gCategory - 1); vel = 0; continue; }
            if (down & HidNpadButton_R) { switchCategory(gCategory + 1); vel = 0; continue; }
        }

        if ((down & HidNpadButton_ZL) && mainPg) {
            cycleSort();
            vel = 0;
            continue;
        }
        if ((down & HidNpadButton_ZR) && mainPg) {
            openFavorites();
            continue;
        }
        if ((down & HidNpadButton_X) && !mainPg && p.favMode) {
            handleFavKeyAction(p);
            continue;
        }
        if ((down & HidNpadButton_B) && mainPg) {
            if (!gQuery.empty()) {
                gQuery.clear();
                gSet.globalSearch = false;
                saveSettings();
                requestMainFeedLoad(false, true);
                toast(T("Поисковый фильтр сброшен", "Search filter cleared"), 2200);
            } else {
                clearApiCache();
                clearGqlCache();
                gParsedFeedCache.clear();
                requestMainFeedLoad(true, true);
            }
            vel = 0;
            continue;
        }
        if ((down & HidNpadButton_Minus) && mainPg) {
            pushPage(buildSettingsPage());
            continue;
        }
        if ((down & HidNpadButton_X) && mainPg) {
            pushPage(buildSearchPage(gQuery));
            continue;
        }
        if (down & HidNpadButton_Y) {
            auto act = currentYAction(p);
            if (act) { act(); continue; }
        }

        // Vertical D-Pad / Left Stick navigation
        int dir = 0;
        if (down & HidNpadButton_AnyUp) { dir = -1; holdStart = lastRep = now; }
        else if (down & HidNpadButton_AnyDown) { dir = 1; holdStart = lastRep = now; }
        else if ((held & HidNpadButton_AnyUp) && now - holdStart > 330 && now - lastRep > 80) { dir = -1; lastRep = now; }
        else if ((held & HidNpadButton_AnyDown) && now - holdStart > 330 && now - lastRep > 80) { dir = 1; lastRep = now; }
        if (dir) moveFocus(p, dir);

        // Page Up / Page Down (Left/Right everywhere, plus L/R on non-tab subpages)
        u64 pageUpMask   = DPAD_LEFT  | (mainPg ? 0 : HidNpadButton_L);
        u64 pageDownMask = DPAD_RIGHT | (mainPg ? 0 : HidNpadButton_R);
        int pdir = 0;
        if (down & pageUpMask) { pdir = -1; holdStart2 = lastRep2 = now; }
        else if (down & pageDownMask) { pdir = 1; holdStart2 = lastRep2 = now; }
        else if ((held & pageUpMask) && now - holdStart2 > 380 && now - lastRep2 > 170) { pdir = -1; lastRep2 = now; }
        else if ((held & pageDownMask) && now - holdStart2 > 380 && now - lastRep2 > 170) { pdir = 1; lastRep2 = now; }
        if (pdir) pageMove(p, pdir);

        // Smooth Right Stick scrolling
        HidAnalogStickState rs = padGetStickPos(&pad, 1);
        if (std::abs(rs.y) > 5500) {
            p.scroll -= (int)(rs.y / 32767.0 * 24);
            clampScroll(p);
        }

        if ((down & HidNpadButton_A) && p.focus >= 0 && p.focus < (int)p.items.size() && p.items[p.focus].action) {
            p.items[p.focus].action();
            continue;
        }

        // Touch & Kinetic Scrolling
        int vTop = viewTop(p), vBot = viewBot();
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_QUIT) running = false;
            else if (e.type == SDL_FINGERDOWN) {
                touching = true; dragged = false;
                float x = e.tfinger.x * SW, y = e.tfinger.y * SH;
                startY = lastY = y;
                vel = 0; accum = 0; lastMoveT = SDL_GetTicks(); overscroll = 0; overFired = false;
                sbDrag = (x > SW - 28 && y > vTop && y < vBot);
            } else if (e.type == SDL_FINGERMOTION && touching) {
                float y = e.tfinger.y * SH;
                if (sbDrag) {
                    int mx = std::max(0, p.contentH - (vBot - vTop));
                    float frac = (y - vTop) / (float)(vBot - vTop);
                    p.scroll = (int)(frac * mx);
                    clampScroll(p);
                } else {
                    if (!dragged && std::fabs(y - startY) > 14) dragged = true;
                    if (dragged) {
                        int mxs = std::max(0, p.contentH - (vBot - vTop));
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
                        vel = std::max(-6.0f, std::min(6.0f, vel));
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
                vel *= std::exp(-dt / 340.0f);
            } else if (!touching) {
                vel = 0;
            }
        }

        tickMainFeedAsync();
        tickSubpageAsync();
        pollImages(*stackPages.back());
        drawPage(*stackPages.back());
        if (!gHasVsync) SDL_Delay(14);
    }

    retireActiveFeedJob();
    reapRetiredFeedJobs(true);
    for (auto* pg : stackPages) retireSubpageJobs(pg);
    reapRetiredSubpageJobs(true);
    remove("sdmc:/switch/ghbrowser/_pkg_download.zip");
    for (auto* pg : stackPages) delete pg;
    stackPages.clear();
    if (gAppIconSmallTex) { SDL_DestroyTexture(gAppIconSmallTex); gAppIconSmallTex = nullptr; }
    if (gAppIconLargeTex) { SDL_DestroyTexture(gAppIconLargeTex); gAppIconLargeTex = nullptr; }
    clearTexCache();
    uiClearCaches();
    for (auto& kv : fonts) if (kv.second) TTF_CloseFont(kv.second);
    IMG_Quit();
    TTF_Quit();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    plExit();
    if (timeOk) timeExit();
    shutdownNetPool();
    curl_global_cleanup();
    socketExit();
    logLine("exit ok");
    return 0;
}

int main(int argc, char* argv[]) {
    if (argc >= 1 && argv && argv[0] && argv[0][0]) {
        std::string a0 = argv[0];
        if (endsWithCI(a0, ".nro")) {
            if (a0.rfind("sdmc:/", 0) == 0) gSelfNroPath = a0;
            else if (a0[0] == '/') gSelfNroPath = "sdmc:" + a0;
            else gSelfNroPath = "sdmc:/" + a0;
        }
    }
    try {
        return runApp();
    } catch (const std::exception& ex) {
        logLine((std::string("exception: ") + ex.what()).c_str());
    } catch (...) {
        logLine("unknown exception");
    }
    return 1;
}
