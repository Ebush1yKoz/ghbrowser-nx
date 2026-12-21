#include <switch.h>
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>
#include <cstdio>
#include <sys/stat.h>

using json = nlohmann::json;
static PadState pad;

struct Repo { std::string name, desc, updated, url; int stars; };
struct Asset { std::string name, url; long long size; };
struct Release { std::string tag, name, date; std::vector<Asset> assets; };

static std::string S(const json& j, const char* k) {
    if (j.is_object() && j.contains(k) && j[k].is_string()) return j[k].get<std::string>();
    return "";
}

static size_t wcb(char* p, size_t s, size_t n, void* u) {
    ((std::string*)u)->append(p, s * n);
    return s * n;
}

static void setupCurl(CURL* c) {
    curl_easy_setopt(c, CURLOPT_USERAGENT, "switch-gh-browser/0.1");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 15L);
}

static bool httpGet(const std::string& url, std::string& out) {
    CURL* c = curl_easy_init();
    if (!c) return false;
    curl_slist* h = curl_slist_append(nullptr, "Accept: application/vnd.github+json");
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
    if (rc != CURLE_OK) { printf("curl error: %s\n", curl_easy_strerror(rc)); return false; }
    if (code != 200) { printf("HTTP %ld\n", code); return false; }
    return true;
}

static int xfer(void*, curl_off_t dt, curl_off_t dn, curl_off_t, curl_off_t) {
    static u64 last = 0;
    padUpdate(&pad);
    if (padGetButtonsDown(&pad) & HidNpadButton_B) return 1;
    u64 now = armTicksToNs(armGetSystemTick());
    if (now - last < 300000000ULL) return 0;
    last = now;
    if (dt > 0) printf("\r%lld / %lld KB (%d%%)   ", (long long)(dn / 1024), (long long)(dt / 1024), (int)(dn * 100 / dt));
    else printf("\r%lld KB   ", (long long)(dn / 1024));
    consoleUpdate(NULL);
    return 0;
}

static bool downloadFile(const std::string& url, const std::string& fname) {
    mkdir("sdmc:/downloads", 0777);
    std::string path = "sdmc:/downloads/" + fname;
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { printf("Cannot open %s\n", path.c_str()); return false; }
    static char buf[256 * 1024];
    setvbuf(f, buf, _IOFBF, sizeof(buf));
    CURL* c = curl_easy_init();
    setupCurl(c);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, xfer);
    printf("Downloading to %s\n(B = cancel)\n", path.c_str());
    consoleUpdate(NULL);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_cleanup(c);
    fclose(f);
    if (rc != CURLE_OK) {
        printf("\nFailed: %s\n", curl_easy_strerror(rc));
        remove(path.c_str());
        return false;
    }
    printf("\nDone.\n");
    return true;
}

static void waitKey(const char* msg) {
    printf("\n%s\n", msg);
    consoleUpdate(NULL);
    while (appletMainLoop()) {
        padUpdate(&pad);
        if (padGetButtonsDown(&pad) & (HidNpadButton_A | HidNpadButton_B | HidNpadButton_Plus)) break;
        consoleUpdate(NULL);
    }
}

// returns index, -1 = back, -2 = exit
static int menu(const std::string& title, const std::vector<std::string>& items, const std::string& footer) {
    int n = (int)items.size(), sel = 0, top = 0;
    const int rows = 38;
    bool redraw = true;
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 d = padGetButtonsDown(&pad);
        if (d & HidNpadButton_Plus) return -2;
        if (d & HidNpadButton_B) return -1;
        if (n > 0) {
            if (d & HidNpadButton_Down) { sel = (sel + 1) % n; redraw = true; }
            if (d & HidNpadButton_Up) { sel = (sel + n - 1) % n; redraw = true; }
            if (d & HidNpadButton_Right) { sel = std::min(n - 1, sel + 10); redraw = true; }
            if (d & HidNpadButton_Left) { sel = std::max(0, sel - 10); redraw = true; }
            if (d & HidNpadButton_A) return sel;
        }
        if (redraw) {
            if (sel < top) top = sel;
            if (sel >= top + rows) top = sel - rows + 1;
            consoleClear();
            printf("%s\n--------------------------------------------------------------------------------\n", title.c_str());
            if (n == 0) printf("(empty)\n");
            for (int i = top; i < n && i < top + rows; i++) {
                std::string s = items[i];
                if (s.size() > 76) s = s.substr(0, 76);
                printf("%s %s\n", i == sel ? ">" : " ", s.c_str());
            }
            printf("\x1b[44;1H%s", footer.c_str());
            redraw = false;
        }
        consoleUpdate(NULL);
    }
    return -2;
}

static bool loadRepos(std::vector<Repo>& repos) {
    repos.clear();
    std::string body;
    printf("Searching GitHub...\n");
    consoleUpdate(NULL);
    if (!httpGet("https://api.github.com/search/repositories?q=nintendo+switch&sort=updated&order=desc&per_page=50", body)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.contains("items")) return false;
    for (auto& it : j["items"]) {
        Repo r;
        r.name = S(it, "full_name");
        r.desc = S(it, "description");
        r.updated = S(it, "pushed_at");
        r.url = S(it, "html_url");
        r.stars = it.contains("stargazers_count") && it["stargazers_count"].is_number() ? it["stargazers_count"].get<int>() : 0;
        repos.push_back(r);
    }
    return true;
}

static bool loadReleases(const std::string& full, std::vector<Release>& rels) {
    rels.clear();
    std::string body;
    printf("Loading releases...\n");
    consoleUpdate(NULL);
    if (!httpGet("https://api.github.com/repos/" + full + "/releases?per_page=30", body)) return false;
    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_array()) return false;
    for (auto& it : j) {
        Release r;
        r.tag = S(it, "tag_name");
        r.name = S(it, "name");
        r.date = S(it, "published_at");
        if (it.contains("assets") && it["assets"].is_array()) {
            for (auto& a : it["assets"]) {
                Asset as;
                as.name = S(a, "name");
                as.url = S(a, "browser_download_url");
                as.size = a.contains("size") && a["size"].is_number() ? a["size"].get<long long>() : 0;
                r.assets.push_back(as);
            }
        }
        rels.push_back(r);
    }
    return true;
}

static void assetsScreen(const Release& r) {
    std::vector<std::string> items;
    for (auto& a : r.assets) {
        char b[64];
        snprintf(b, sizeof(b), " (%.2f MB)", a.size / 1048576.0);
        items.push_back(a.name + b);
    }
    while (true) {
        int s = menu("Assets: " + r.tag, items, "A = download   B = back   + = exit");
        if (s < 0) { if (s == -2) { /* exit handled by caller via flag */ } return; }
        consoleClear();
        downloadFile(r.assets[s].url, r.assets[s].name);
        waitKey("Press A/B to continue");
    }
}

static void releasesScreen(const Repo& repo) {
    consoleClear();
    std::vector<Release> rels;
    if (!loadReleases(repo.name, rels)) { waitKey("Failed to load releases. Press A/B"); return; }
    std::vector<std::string> items;
    for (auto& r : rels) {
        items.push_back(r.date.substr(0, 10) + "  " + r.tag + "  " + r.name + "  [" + std::to_string(r.assets.size()) + " files]");
    }
    while (true) {
        int s = menu("Releases: " + repo.name, items, "A = open   B = back");
        if (s < 0) return;
        assetsScreen(rels[s]);
    }
}

static int detailScreen(const Repo& r) {
    consoleClear();
    printf("%s\n--------------------------------------------------------------------------------\n", r.name.c_str());
    printf("Updated: %s\nStars: %d\n%s\n\n%s\n", r.updated.c_str(), r.stars, r.url.c_str(), r.desc.c_str());
    printf("\x1b[44;1HA = Install (show releases)   B = back");
    consoleUpdate(NULL);
    while (appletMainLoop()) {
        padUpdate(&pad);
        u64 d = padGetButtonsDown(&pad);
        if (d & HidNpadButton_A) { releasesScreen(r); return 0; }
        if (d & HidNpadButton_B) return 0;
        if (d & HidNpadButton_Plus) return -2;
        consoleUpdate(NULL);
    }
    return -2;
}

int main() {
    consoleInit(NULL);
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);
    socketInitializeDefault();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    std::vector<Repo> repos;
    if (!loadRepos(repos)) waitKey("Search failed. Press A/B");

    while (appletMainLoop()) {
        std::vector<std::string> items;
        for (auto& r : repos) items.push_back(r.updated.substr(0, 10) + "  " + r.name);
        int s = menu("GitHub: 'nintendo switch' (sorted by last update)", items, "A = open   Y = refresh   + = exit");
        if (s == -2 || s == -1) break;
        if (detailScreen(repos[s]) == -2) break;
    }

    curl_global_cleanup();
    socketExit();
    consoleExit(NULL);
    return 0;
}
