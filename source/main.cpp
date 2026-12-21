#include <SDL2/SDL.h>
#include <SDL2/SDL_ttf.h>
#include <map>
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

static std::string mb(long long b) {
    char t[32];
    snprintf(t, sizeof(t), "%.2f MB", b / 1048576.0);
    return t;
}

// ---------- SDL basics ----------
static const int SW = 1280, SH = 720;
static const int VIEW_TOP = 84, VIEW_BOT = 650, X0 = 40, CW = 1150, BTN_H = 54;
static const SDL_Color WHITE = {255, 255, 255, 255};
static const SDL_Color GRAY = {170, 170, 170, 255};
static const SDL_Color ACCENT = {110, 200, 255, 255};

static SDL_Window* win = nullptr;
static SDL_Renderer* ren = nullptr;
static PadState pad;
static PlFontData fontData;
static std::map<int, TTF_Font*> fonts;

static TTF_Font* getFont(int size) {
    auto it = fonts.find(size);
    if (it != fonts.end()) return it->second;
    TTF_Font* f = TTF_OpenFontRW(SDL_RWFromMem(fontData.address, (int)fontData.size), 0, size);
    fonts[size] = f;
    return f;
}

struct Tex { SDL_Texture* t; int w, h; };
static std::map<std::string, Tex> texCache;

static Tex getText(const std::string& s, int size, SDL_Color c, int wrap = 0) {
    if (s.empty()) return {nullptr, 0, size + 4};
    char kb[48];
    snprintf(kb, sizeof(kb), "%d|%d|%02x%02x%02x|", size, wrap, c.r, c.g, c.b);
    std::string key = std::string(kb) + s;
    auto it = texCache.find(key);
    if (it != texCache.end()) return it->second;
    if (texCache.size() > 700) {
        for (auto& kv : texCache) if (kv.second.t) SDL_DestroyTexture(kv.second.t);
        texCache.clear();
    }
    TTF_Font* f = getFont(size);
    SDL_Surface* sf = nullptr;
    if (f) sf = wrap > 0 ? TTF_RenderUTF8_Blended_Wrapped(f, s.c_str(), c, wrap) : TTF_RenderUTF8_Blended(f, s.c_str(), c);
    Tex t = {nullptr, 0, size + 4};
    if (sf) {
        t.w = sf->w;
        t.h = sf->h;
        t.t = SDL_CreateTextureFromSurface(ren, sf);
        SDL_FreeSurface(sf);
    }
    texCache[key] = t;
    return t;
}

static int drawText(const std::string& s, int size, SDL_Color c, int x, int y, int wrap = 0) {
    Tex t = getText(s, size, c, wrap);
    if (t.t) { SDL_Rect r = {x, y, t.w, t.h}; SDL_RenderCopy(ren, t.t, nullptr, &r); }
    return t.h;
}

static void drawRect(int x, int y, int w, int h, SDL_Color c) {
    SDL_SetRenderDrawColor(ren, c.r, c.g, c.b, c.a);
    SDL_Rect r = {x, y, w, h};
    SDL_RenderFillRect(ren, &r);
}

static std::string fit(const std::string& s, int size, int maxW) {
    TTF_Font* f = getFont(size);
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
    drawText("Скачивание", 30, WHITE, 60, 200);
    drawText(fit(name, 22, 1100), 22, ACCENT, 60, 260);
    drawRect(60, 330, 1160, 36, {80, 80, 80, 255});
    double frac = dt > 0 ? (double)dn / (double)dt : 0.0;
    drawRect(60, 330, (int)(1160 * frac), 36, {60, 160, 255, 255});
    char b[96];
    if (dt > 0) snprintf(b, sizeof(b), "%d%%   %.2f / %.2f MB", (int)(frac * 100), dn / 1048576.0, dt / 1048576.0);
    else snprintf(b, sizeof(b), "%.2f MB", dn / 1048576.0);
    drawText(b, 22, WHITE, 60, 385);
    drawText("B: отмена", 20, GRAY, 60, 440);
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

static bool downloadFile(const std::string& url, const std::string& fname, std::string& err, DlCtx* ctx) {
    mkdir("sdmc:/downloads", 0777);
    std::string path = "sdmc:/downloads/" + fname;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { err = "не открыть файл " + path; return false; }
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
    if (rc == CURLE_ABORTED_BY_CALLBACK) { err = "отменено"; remove(path.c_str()); return false; }
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); remove(path.c_str()); return false; }
    if (code != 200) { err = "HTTP " + std::to_string(code); remove(path.c_str()); return false; }
    return true;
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
static bool loadRepos(std::vector<Repo>& repos, std::string& err) {
    std::string body;
    if (!httpGet("https://api.github.com/search/repositories?q=nintendo+switch&sort=updated&order=desc&per_page=50", body, err)) return false;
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
enum Kind { K_TEXT, K_BUTTON };
struct Item {
    Kind kind = K_TEXT;
    std::string text, right;
    int size = 20;
    SDL_Color col = {255, 255, 255, 255};
    int gap = 10;
    std::function<void()> action;
    int y = 0, h = 0;
};
struct Page {
    std::string title;
    std::vector<Item> items;
    int scroll = 0, focus = -1, contentH = 0;
};

static std::vector<Page*> stackPages;
static std::string toastText;
static Uint32 toastUntil = 0;
static void toast(const std::string& s) { toastText = s; toastUntil = SDL_GetTicks() + 4000; }

static void addText(Page& p, const std::string& s, int size = 20, SDL_Color c = WHITE, int gap = 10) {
    Item it; it.kind = K_TEXT; it.text = s; it.size = size; it.col = c; it.gap = gap;
    p.items.push_back(it);
}
static void addButton(Page& p, const std::string& text, const std::string& right, std::function<void()> act) {
    Item it; it.kind = K_BUTTON; it.text = text; it.right = right; it.gap = 8; it.action = act;
    p.items.push_back(it);
}

static void clampScroll(Page& p) {
    int mx = std::max(0, p.contentH - (VIEW_BOT - VIEW_TOP));
    p.scroll = std::max(0, std::min(p.scroll, mx));
}

static void layoutPage(Page& p) {
    int y = 0;
    p.focus = -1;
    for (size_t i = 0; i < p.items.size(); i++) {
        Item& it = p.items[i];
        it.y = y;
        if (it.kind == K_TEXT) {
            Tex t = getText(it.text, it.size, it.col, CW);
            it.h = t.h + it.gap;
        } else {
            it.h = BTN_H + it.gap;
            if (p.focus < 0) p.focus = (int)i;
        }
        y += it.h;
    }
    p.contentH = y + 10;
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
    else if (it.y < p.scroll + 10) p.scroll = it.y - 10;
    else if (it.y + BTN_H > p.scroll + vh - 10) p.scroll = it.y + BTN_H - vh + 10;
    clampScroll(p);
}

static void moveFocus(Page& p, int dir) {
    bool any = false;
    for (auto& it : p.items) if (it.kind == K_BUTTON) any = true;
    if (!any) { p.scroll += dir * 90; clampScroll(p); return; }
    int i = p.focus + dir;
    while (i >= 0 && i < (int)p.items.size() && p.items[i].kind != K_BUTTON) i += dir;
    if (i >= 0 && i < (int)p.items.size()) { p.focus = i; ensureVisible(p); }
    else { p.scroll += dir * 90; clampScroll(p); }
}

static void drawPage(Page& p) {
    SDL_SetRenderDrawColor(ren, 45, 45, 45, 255);
    SDL_RenderClear(ren);

    SDL_Rect clip = {0, VIEW_TOP, SW, VIEW_BOT - VIEW_TOP};
    SDL_RenderSetClipRect(ren, &clip);
    for (size_t i = 0; i < p.items.size(); i++) {
        Item& it = p.items[i];
        int y = VIEW_TOP + it.y - p.scroll;
        if (y + it.h < VIEW_TOP || y > VIEW_BOT) continue;
        if (it.kind == K_TEXT) {
            drawText(it.text, it.size, it.col, X0, y, CW);
        } else {
            bool foc = (int)i == p.focus;
            drawRect(X0, y, CW, BTN_H, foc ? SDL_Color{90, 90, 90, 255} : SDL_Color{70, 70, 70, 255});
            if (foc) {
                SDL_SetRenderDrawColor(ren, 60, 160, 255, 255);
                for (int k = 0; k < 4; k++) {
                    SDL_Rect r = {X0 - k, y - k, CW + 2 * k, BTN_H + 2 * k};
                    SDL_RenderDrawRect(ren, &r);
                }
            }
            int rw = 0;
            if (!it.right.empty()) {
                Tex t = getText(it.right, 20, ACCENT);
                rw = t.w + 30;
                drawText(it.right, 20, ACCENT, X0 + CW - 20 - t.w, y + (BTN_H - t.h) / 2);
            }
            std::string label = fit(it.text, 24, CW - 40 - rw);
            Tex t = getText(label, 24, WHITE);
            drawText(label, 24, WHITE, X0 + 20, y + (BTN_H - t.h) / 2);
        }
    }
    SDL_RenderSetClipRect(ren, nullptr);

    drawRect(0, 0, SW, VIEW_TOP - 6, {45, 45, 45, 255});
    drawText(fit(p.title, 30, SW - 120), 30, WHITE, 60, 22);
    drawRect(30, VIEW_TOP - 4, SW - 60, 2, {220, 220, 220, 255});
    drawRect(0, VIEW_BOT + 2, SW, SH - VIEW_BOT, {45, 45, 45, 255});
    drawRect(30, VIEW_BOT + 4, SW - 60, 2, {220, 220, 220, 255});
    drawText("A Открыть     B Назад     + Выход из программы     Касание: прокрутка", 20, WHITE, 40, 678);

    int vh = VIEW_BOT - VIEW_TOP;
    if (p.contentH > vh) {
        drawRect(1250, VIEW_TOP, 8, vh, {70, 70, 70, 255});
        int th = std::max(40, vh * vh / p.contentH);
        int mx = p.contentH - vh;
        int ty = VIEW_TOP + (int)((long long)(vh - th) * p.scroll / mx);
        drawRect(1250, ty, 8, th, {200, 200, 200, 255});
    }

    if (SDL_GetTicks() < toastUntil) {
        Tex t = getText(fit(toastText, 22, 1100), 22, WHITE);
        drawRect((SW - t.w) / 2 - 20, 590, t.w + 40, 44, {20, 20, 20, 235});
        drawText(fit(toastText, 22, 1100), 22, WHITE, (SW - t.w) / 2, 596);
    }
    SDL_RenderPresent(ren);
}

// ---------- screens ----------
static void doDownload(const Asset& a) {
    DlCtx ctx = {a.name};
    drawProgress(a.name, 0, 0);
    std::string err;
    if (downloadFile(a.url, a.name, err, &ctx)) toast("Готово: sdmc:/downloads/" + a.name);
    else toast("Ошибка: " + err);
}

static void openRelease(const Release& rel) {
    Page* p = new Page();
    p->title = rel.tag + (rel.name.empty() || rel.name == rel.tag ? "" : " - " + rel.name);
    addText(*p, "Файлы (нажми A или коснись, чтобы скачать в sdmc:/downloads)", 20, ACCENT, 10);
    for (auto& as : rel.assets) {
        Asset copy = as;
        addButton(*p, as.name + "  (" + mb(as.size) + ")", "Скачать", [copy]() { doDownload(copy); });
    }
    if (rel.assets.empty()) addText(*p, "Файлов в релизе нет", 20, WHITE, 10);
    addText(*p, "Что нового  (" + day(rel.date) + ")", 24, ACCENT, 10);
    auto parts = chunks(cleanMarkdown(rel.body), 1200, 12);
    if (parts.empty()) parts.push_back("Описание релиза отсутствует");
    for (auto& s : parts) addText(*p, s, 19, WHITE, 10);
    pushPage(p);
}

static void openReleases(const Repo& repo) {
    drawMessage("Загрузка релизов...");
    std::vector<Release> rels;
    std::string err;
    if (!loadReleases(repo.name, rels, err)) { toast("Ошибка загрузки релизов: " + err); return; }
    if (rels.empty()) { toast("У проекта нет релизов"); return; }
    Page* p = new Page();
    p->title = "Релизы: " + repo.name;
    for (auto& r : rels) {
        Release copy = r;
        addButton(*p, r.tag + (r.name.empty() || r.name == r.tag ? "" : "   " + r.name), day(r.date), [copy]() { openRelease(copy); });
        std::string info = "Файлов: " + std::to_string(r.assets.size());
        std::string notes = cut(cleanMarkdown(r.body), 160);
        if (!notes.empty()) info += "  |  " + notes;
        addText(*p, info, 17, GRAY, 12);
    }
    pushPage(p);
}

static void openReadme(const Repo& repo) {
    drawMessage("Загрузка README...");
    std::string readme, err;
    Page* p = new Page();
    p->title = "README: " + repo.name;
    if (httpGet("https://api.github.com/repos/" + repo.name + "/readme", readme, err, "Accept: application/vnd.github.raw+json")) {
        auto parts = chunks(cleanMarkdown(cut(readme, 30000)), 1500, 40);
        if (parts.empty()) parts.push_back("README пустой");
        for (auto& s : parts) addText(*p, s, 19, WHITE, 12);
    } else {
        addText(*p, "README не загружен: " + err, 20, WHITE, 10);
    }
    pushPage(p);
}

static void openRepo(const Repo& repo) {
    Page* p = new Page();
    p->title = repo.name;
    Repo copy = repo;
    addButton(*p, "Установить (релизы)", "", [copy]() { openReleases(copy); });
    addButton(*p, "Читать README", "", [copy]() { openReadme(copy); });
    addText(*p, "Звёзд: " + std::to_string(repo.stars) + "     Обновлено: " + day(repo.updated), 20, ACCENT, 10);
    addText(*p, repo.url, 18, GRAY, 10);
    addText(*p, repo.desc.empty() ? "Нет описания" : repo.desc, 22, WHITE, 10);
    pushPage(p);
}

static Page* buildRepoPage() {
    drawMessage("Поиск на GitHub...");
    Page* p = new Page();
    p->title = "GitHub: Nintendo Switch (по дате обновления)";
    std::vector<Repo> repos;
    std::string err;
    if (!loadRepos(repos, err)) addText(*p, "Не удалось загрузить список: " + err + "\nПерезапусти приложение", 22, WHITE, 10);
    for (auto& r : repos) {
        Repo copy = r;
        addButton(*p, r.name, day(r.updated), [copy]() { openRepo(copy); });
        if (!r.desc.empty()) addText(*p, cut(r.desc, 200), 17, GRAY, 12);
    }
    layoutPage(*p);
    return p;
}

static void tapAt(Page& p, int x, int y) {
    if (y < VIEW_TOP || y >= VIEW_BOT || x > 1220) return;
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

int main(int argc, char* argv[]) {
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_DEFAULT);
    plInitialize(PlServiceType_User);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);

    SDL_Init(SDL_INIT_VIDEO);
    TTF_Init();
    win = SDL_CreateWindow("GH Browser", 0, 0, SW, SH, 0);
    ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_SOFTWARE);
    SDL_RenderSetLogicalSize(ren, SW, SH);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    plGetSharedFontByType(&fontData, PlSharedFontType_Standard);

    stackPages.push_back(buildRepoPage());

    bool running = true;
    bool touching = false, dragged = false, sbDrag = false;
    float startY = 0, lastY = 0;
    Uint32 holdStart = 0, lastRep = 0;

    while (running && appletMainLoop()) {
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

        int dir = 0;
        if (down & HidNpadButton_AnyUp) { dir = -1; holdStart = lastRep = now; }
        else if (down & HidNpadButton_AnyDown) { dir = 1; holdStart = lastRep = now; }
        else if ((held & HidNpadButton_AnyUp) && now - holdStart > 350 && now - lastRep > 90) { dir = -1; lastRep = now; }
        else if ((held & HidNpadButton_AnyDown) && now - holdStart > 350 && now - lastRep > 90) { dir = 1; lastRep = now; }
        if (dir) moveFocus(p, dir);

        if (down & HidNpadButton_L) { p.scroll -= 500; clampScroll(p); }
        if (down & HidNpadButton_R) { p.scroll += 500; clampScroll(p); }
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
                    if (dragged) { p.scroll -= (int)(y - lastY); clampScroll(p); }
                    lastY = y;
                }
            } else if (e.type == SDL_FINGERUP && touching) {
                touching = false;
                if (!dragged && !sbDrag) {
                    tapAt(p, (int)(e.tfinger.x * SW), (int)(e.tfinger.y * SH));
                }
            }
        }
        if (stackPages.empty()) break;
        drawPage(*stackPages.back());
    }

    for (auto* pg : stackPages) delete pg;
    for (auto& kv : texCache) if (kv.second.t) SDL_DestroyTexture(kv.second.t);
    for (auto& kv : fonts) if (kv.second) TTF_CloseFont(kv.second);
    TTF_Quit();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    plExit();
    curl_global_cleanup();
    socketExit();
    return 0;
}
