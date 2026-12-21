#include <borealis.hpp>
#include <switch.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
#include <sstream>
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
static void confirmDownload(const Asset& asset) {
    brls::Dialog* dialog = new brls::Dialog("Скачать файл\n" + asset.name + " (" + mb(asset.size) + ")\nв папку sdmc:/downloads ?");
    Asset a = asset;
    dialog->addButton("Скачать", [dialog, a](brls::View* view) {
        brls::Application::notify("Скачивание... Подожди, экран может замереть");
        dialog->close([a]() {
            std::string err;
            if (downloadFile(a.url, a.name, err)) brls::Application::notify("Готово: sdmc:/downloads/" + a.name);
            else brls::Application::notify("Ошибка: " + err);
        });
    });
    dialog->addButton("Отмена", [dialog](brls::View* view) { dialog->close(); });
    dialog->setCancelable(true);
    dialog->open();
}

static void openRelease(const std::string& repoName, const Release& rel) {
    brls::AppletFrame* frame = new brls::AppletFrame(true, true);
    frame->setTitle(rel.tag + (rel.name.empty() || rel.name == rel.tag ? "" : " - " + rel.name));
    brls::List* list = new brls::List();

    std::string notes = cleanMarkdown(rel.body);
    auto parts = chunks(notes, 450, 12);
    if (parts.empty()) parts.push_back("Описание релиза отсутствует");
    for (size_t i = 0; i < parts.size(); i++) {
        std::string title = "Что нового";
        if (parts.size() > 1) title += " (" + std::to_string(i + 1) + "/" + std::to_string(parts.size()) + ")";
        list->addView(new brls::ListItem(title, parts[i]));
    }
    for (auto& as : rel.assets) {
        brls::ListItem* item = new brls::ListItem(as.name);
        item->setValue("Скачать  " + mb(as.size), false);
        Asset copy = as;
        item->getClickEvent()->subscribe([copy](brls::View* view) { confirmDownload(copy); });
        list->addView(item);
    }
    if (rel.assets.empty()) list->addView(new brls::ListItem("Файлов в релизе нет"));
    frame->setContentView(list);
    brls::Application::pushView(frame);
}

static void openReleases(const Repo& repo) {
    std::vector<Release> rels;
    std::string err;
    if (!loadReleases(repo.name, rels, err)) { brls::Application::notify("Ошибка загрузки релизов: " + err); return; }
    if (rels.empty()) { brls::Application::notify("У проекта нет релизов"); return; }

    brls::AppletFrame* frame = new brls::AppletFrame(true, true);
    frame->setTitle("Релизы: " + repo.name);
    brls::List* list = new brls::List();
    for (auto& r : rels) {
        std::string label = r.tag + (r.name.empty() || r.name == r.tag ? "" : "  " + r.name);
        std::string desc = day(r.date) + "  |  файлов: " + std::to_string(r.assets.size());
        std::string notes = cut(cleanMarkdown(r.body), 200);
        if (!notes.empty()) desc += "\n" + notes;
        brls::ListItem* item = new brls::ListItem(label, desc);
        Release copy = r;
        std::string repoName = repo.name;
        item->getClickEvent()->subscribe([repoName, copy](brls::View* view) { openRelease(repoName, copy); });
        list->addView(item);
    }
    frame->setContentView(list);
    brls::Application::pushView(frame);
}

static void openRepo(const Repo& repo) {
    brls::AppletFrame* frame = new brls::AppletFrame(true, true);
    frame->setTitle(repo.name);
    brls::List* list = new brls::List();

    brls::ListItem* install = new brls::ListItem("Установить", "Открыть список релизов с файлами для скачивания");
    Repo copy = repo;
    install->getClickEvent()->subscribe([copy](brls::View* view) { openReleases(copy); });
    list->addView(install);

    list->addView(new brls::ListItem("Информация",
        "Звёзд: " + std::to_string(repo.stars) + "\nОбновлено: " + day(repo.updated) + "\n" + repo.url));
    list->addView(new brls::ListItem("Описание", repo.desc.empty() ? "Нет описания" : repo.desc));

    std::string readme, err;
    if (httpGet("https://api.github.com/repos/" + repo.name + "/readme", readme, err, "Accept: application/vnd.github.raw+json")) {
        auto parts = chunks(cleanMarkdown(cut(readme, 20000)), 450, 30);
        for (size_t i = 0; i < parts.size(); i++)
            list->addView(new brls::ListItem("README (" + std::to_string(i + 1) + "/" + std::to_string(parts.size()) + ")", parts[i]));
    } else {
        list->addView(new brls::ListItem("README", "Не удалось загрузить: " + err));
    }
    frame->setContentView(list);
    brls::Application::pushView(frame);
}

static brls::View* buildRepoView() {
    brls::AppletFrame* frame = new brls::AppletFrame(true, true);
    frame->setTitle("GitHub: Nintendo Switch (по дате обновления)");
    brls::List* list = new brls::List();
    std::vector<Repo> repos;
    std::string err;
    if (!loadRepos(repos, err)) {
        list->addView(new brls::ListItem("Не удалось загрузить список", err + "\nПерезапусти приложение"));
    }
    for (auto& r : repos) {
        brls::ListItem* item = new brls::ListItem(r.name, cut(r.desc, 160));
        item->setValue(day(r.updated), true);
        Repo copy = r;
        item->getClickEvent()->subscribe([copy](brls::View* view) { openRepo(copy); });
        list->addView(item);
    }
    frame->setContentView(list);
    return frame;
}

int main(int argc, char* argv[]) {
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    brls::Logger::setLogLevel(brls::LogLevel::DEBUG);
    brls::i18n::loadTranslations();
    if (!brls::Application::init("GH Browser")) return EXIT_FAILURE;
    brls::Application::createWindow("GH Browser");
    brls::Application::setCommonFooter("GH Browser 0.2");

    brls::Application::pushView(buildRepoView());
    while (brls::Application::mainLoop());

    curl_global_cleanup();
    socketExit();
    return EXIT_SUCCESS;
}
