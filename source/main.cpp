#include <borealis.hpp>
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

static bool downloadFile(const std::string& url, const std::string& fname, std::string& err) {
    mkdir("sdmc:/downloads", 0777);
    std::string path = "sdmc:/downloads/" + fname;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { err = "cannot open " + path; return false; }
    static char buf[256 * 1024];
    setvbuf(f, buf, _IOFBF, sizeof(buf));
    CURL* c = curl_easy_init();
    setupCurl(c);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    fclose(f);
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

// ---------- UI ----------
class PageActivity : public brls::Activity {
public:
    explicit PageActivity(brls::View* v) : view(v) {}
    brls::View* createContentView() override { return view; }
private:
    brls::View* view;
};

static void pushPage(brls::View* v) { brls::Application::pushActivity(new PageActivity(v)); }

static brls::Label* mkLabel(const std::string& text, float size, bool focusable, float marginBottom) {
    brls::Label* l = new brls::Label();
    l->setText(text);
    l->setFontSize(size);
    l->setMarginBottom(marginBottom);
    l->setFocusable(focusable);
    return l;
}

static brls::Button* mkButton(const std::string& text, std::function<void()> cb) {
    brls::Button* b = new brls::Button();
    b->setText(text);
    b->setMarginBottom(6);
    b->registerClickAction([cb](brls::View* view) {
        cb();
        return true;
    });
    return b;
}

static brls::AppletFrame* mkFrame(const std::string& title, brls::Box*& box) {
    brls::AppletFrame* frame = new brls::AppletFrame();
    frame->setTitle(title);
    box = new brls::Box(brls::Axis::COLUMN);
    box->setPadding(10, 40, 10, 40);
    brls::ScrollingFrame* scroll = new brls::ScrollingFrame();
    scroll->setContentView(box);
    scroll->setGrow(1.0f);
    brls::Box* root = new brls::Box(brls::Axis::COLUMN);
    root->addView(scroll);
    brls::Label* info = mkLabel("+ : выход из программы", 16, false, 4);
    info->setMarginLeft(40);
    root->addView(info);
    frame->setContentView(root);
    return frame;
}

static void doDownload(const Asset& a) {
    brls::Application::notify("Скачивание: " + a.name);
    std::string err;
    if (downloadFile(a.url, a.name, err)) brls::Application::notify("Готово: sdmc:/downloads/" + a.name);
    else brls::Application::notify("Ошибка: " + err);
}

static void addFileRow(brls::Box* box, const Asset& a) {
    brls::Box* row = new brls::Box(brls::Axis::ROW);
    row->setAlignItems(brls::AlignItems::CENTER);
    row->setMarginBottom(8);
    brls::Label* l = mkLabel(a.name + "  (" + mb(a.size) + ")", 18, false, 0);
    l->setGrow(1.0f);
    row->addView(l);
    Asset copy = a;
    row->addView(mkButton("Скачать", [copy]() { doDownload(copy); }));
    box->addView(row);
}

static void openRelease(const Release& rel) {
    brls::Box* box = nullptr;
    brls::AppletFrame* frame = mkFrame(rel.tag + (rel.name.empty() || rel.name == rel.tag ? "" : " - " + rel.name), box);

    box->addView(mkLabel("Что нового  (" + day(rel.date) + ")", 22, true, 8));
    auto parts = chunks(cleanMarkdown(rel.body), 450, 12);
    if (parts.empty()) parts.push_back("Описание релиза отсутствует");
    for (auto& p : parts) box->addView(mkLabel(p, 18, true, 10));

    box->addView(mkLabel("Файлы", 22, true, 8));
    for (auto& as : rel.assets) addFileRow(box, as);
    if (rel.assets.empty()) box->addView(mkLabel("Файлов в релизе нет", 18, true, 8));
    pushPage(frame);
}

static void openReleases(const Repo& repo) {
    std::vector<Release> rels;
    std::string err;
    if (!loadReleases(repo.name, rels, err)) { brls::Application::notify("Ошибка загрузки релизов: " + err); return; }
    if (rels.empty()) { brls::Application::notify("У проекта нет релизов"); return; }

    brls::Box* box = nullptr;
    brls::AppletFrame* frame = mkFrame("Релизы: " + repo.name, box);
    for (auto& r : rels) {
        std::string label = day(r.date) + "   " + r.tag + (r.name.empty() || r.name == r.tag ? "" : "   " + r.name);
        Release copy = r;
        box->addView(mkButton(label, [copy]() { openRelease(copy); }));
        std::string info = "Файлов: " + std::to_string(r.assets.size());
        std::string notes = cut(cleanMarkdown(r.body), 160);
        if (!notes.empty()) info += "  |  " + notes;
        box->addView(mkLabel(info, 15, false, 14));
    }
    pushPage(frame);
}

static void openReadme(const Repo& repo) {
    brls::Box* box = nullptr;
    brls::AppletFrame* frame = mkFrame("README: " + repo.name, box);
    std::string readme, err;
    if (httpGet("https://api.github.com/repos/" + repo.name + "/readme", readme, err, "Accept: application/vnd.github.raw+json")) {
        auto parts = chunks(cleanMarkdown(cut(readme, 20000)), 450, 30);
        if (parts.empty()) parts.push_back("README пустой");
        for (auto& p : parts) box->addView(mkLabel(p, 17, true, 10));
    } else {
        box->addView(mkLabel("README не загружен: " + err, 17, true, 10));
    }
    pushPage(frame);
}

static void openRepo(const Repo& repo) {
    brls::Box* box = nullptr;
    brls::AppletFrame* frame = mkFrame(repo.name, box);

    Repo copy = repo;
    box->addView(mkButton("Установить (релизы)", [copy]() { openReleases(copy); }));
    box->addView(mkButton("Читать README", [copy]() { openReadme(copy); }));
    box->addView(mkLabel("Звёзд: " + std::to_string(repo.stars) + "   Обновлено: " + day(repo.updated), 18, false, 8));
    box->addView(mkLabel(repo.desc.empty() ? "Нет описания" : cut(repo.desc, 600), 20, false, 14));
    pushPage(frame);
}

static brls::View* buildRepoView() {
    brls::Box* box = nullptr;
    brls::AppletFrame* frame = mkFrame("GitHub: Nintendo Switch (по дате обновления)", box);
    std::vector<Repo> repos;
    std::string err;
    if (!loadRepos(repos, err)) box->addView(mkLabel("Не удалось загрузить список: " + err + "\nПерезапусти приложение", 20, true, 8));
    for (auto& r : repos) {
        Repo copy = r;
        box->addView(mkButton(day(r.updated) + "   " + r.name, [copy]() { openRepo(copy); }));
        if (!r.desc.empty()) box->addView(mkLabel(cut(r.desc, 140), 15, false, 12));
    }
    return frame;
}

int main(int argc, char* argv[]) {
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    if (!brls::Application::init()) return EXIT_FAILURE;
    brls::Application::setGlobalQuit(true);
    brls::Application::createWindow("GH Browser");

    brls::Application::pushActivity(new PageActivity(buildRepoView()));
    while (brls::Application::mainLoop());

    curl_global_cleanup();
    socketExit();
    return EXIT_SUCCESS;
}
