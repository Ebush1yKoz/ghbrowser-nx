#include "net_auth.hpp"
#include <nlohmann/json.hpp>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

using json = nlohmann::json;

std::string gGithubToken;
std::string gGithubUser;
std::string gOauthClientId;
std::atomic<bool> gTokenInvalid{false};

std::atomic<int> gRateLimit{-1};
std::atomic<int> gRateRemaining{-1};
std::atomic<long long> gRateReset{0};

std::atomic<long long> gImgBytes{0};

namespace {

static std::mutex sNetMtx;
static std::mutex sPoolMtx;
static std::vector<CURL*> sCurlPool;
static const size_t MAX_CURL_POOL = 6;

static CURL* acquireCurl() {
    {
        std::lock_guard<std::mutex> lk(sPoolMtx);
        if (!sCurlPool.empty()) {
            CURL* c = sCurlPool.back();
            sCurlPool.pop_back();
            curl_easy_reset(c);
            return c;
        }
    }
    return curl_easy_init();
}

static void releaseCurl(CURL* c, bool reusable) {
    if (!c) return;
    if (reusable) {
        std::lock_guard<std::mutex> lk(sPoolMtx);
        if (sCurlPool.size() < MAX_CURL_POOL) {
            curl_easy_reset(c);
            sCurlPool.push_back(c);
            return;
        }
    }
    curl_easy_cleanup(c);
}

struct CacheEntry {
    std::string body;
    Uint32 tick = 0;
};

static std::map<std::string, CacheEntry> sApiCache;
static const Uint32 CACHE_TTL_MS = 5 * 60 * 1000; // 5 minutes
static const size_t MAX_CACHE_ENTRIES = 64;

static bool isGithubApiUrl(const std::string& url) {
    return url.rfind("https://api.github.com/", 0) == 0;
}

static size_t writeStrCb(char* p, size_t s, size_t n, void* u) {
    ((std::string*)u)->append(p, s * n);
    return s * n;
}

static std::string lowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static std::string trimAscii(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static size_t headerCb(char* buffer, size_t size, size_t nitems, void*) {
    size_t total = size * nitems;
    std::string line(buffer, total);
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        std::string key = lowerAscii(trimAscii(line.substr(0, colon)));
        std::string val = trimAscii(line.substr(colon + 1));
        if (key == "x-ratelimit-limit") gRateLimit.store(std::atoi(val.c_str()));
        else if (key == "x-ratelimit-remaining") gRateRemaining.store(std::atoi(val.c_str()));
        else if (key == "x-ratelimit-reset") gRateReset.store(std::atoll(val.c_str()));
    }
    return total;
}

struct CancelCtx {
    PadState* pad = nullptr;
    std::atomic<bool>* flag = nullptr;
    Uint32 lastPoll = 0;
    bool cancelled = false;
};

static int cancelXferCb(void* p, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    CancelCtx* ctx = (CancelCtx*)p;
    if (!ctx) return 0;
    if (ctx->flag && ctx->flag->load()) {
        ctx->cancelled = true;
        return 1;
    }
    if (!ctx->pad) return 0;
    Uint32 now = SDL_GetTicks();
    if (now - ctx->lastPoll < 50) return ctx->cancelled ? 1 : 0;
    ctx->lastPoll = now;
    padUpdate(ctx->pad);
    if (padGetButtonsDown(ctx->pad) & HidNpadButton_B) {
        ctx->cancelled = true;
        return 1;
    }
    return 0;
}

static void setupBaseCurl(CURL* c, long connectTimeoutSec = 10, long totalTimeoutSec = 22) {
    curl_easy_setopt(c, CURLOPT_USERAGENT, "ghbrowser-nx/0.11.3");
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, ""); // Enable gzip/deflate transparent decompression
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, connectTimeoutSec);
    if (totalTimeoutSec > 0) curl_easy_setopt(c, CURLOPT_TIMEOUT, totalTimeoutSec);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_DNS_CACHE_TIMEOUT, 600L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_MAXCONNECTS, 6L);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 131072L);
}

static std::string formatHttpError(long code, const std::string& body) {
    if (code == 403 || code == 429) {
        if (body.find("rate limit") != std::string::npos || gRateRemaining.load() == 0) {
            return "HTTP " + std::to_string(code) + " (Rate Limit)";
        }
    }
    return "HTTP " + std::to_string(code);
}

} // namespace

std::string getGithubTokenSnapshot() {
    std::lock_guard<std::mutex> lk(sNetMtx);
    return gGithubToken;
}

void setGithubTokenSnapshot(const std::string& token) {
    std::lock_guard<std::mutex> lk(sNetMtx);
    gGithubToken = token;
}

void clearApiCache() {
    std::lock_guard<std::mutex> lk(sNetMtx);
    sApiCache.clear();
}

void shutdownNetPool() {
    std::lock_guard<std::mutex> lk(sPoolMtx);
    for (CURL* c : sCurlPool) {
        if (c) curl_easy_cleanup(c);
    }
    sCurlPool.clear();
}

std::string urlEncode(const std::string& s) {
    std::string out;
    out.reserve(s.size() * 3);
    static const char hex[] = "0123456789ABCDEF";
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

std::string rateLimitText(int lang) {
    int lim = gRateLimit.load();
    int rem = gRateRemaining.load();
    if (lim <= 0 || rem < 0) {
        return lang == 0 ? "неизвестно (будет обновлено при запросе)" : "unknown (updated after first request)";
    }
    char buf[96];
    snprintf(buf, sizeof(buf), "%d / %d", rem, lim);
    return buf;
}

bool httpGet(const std::string& url, std::string& out, std::string& err,
             const char* accept, bool useCache, PadState* cancelPad,
             std::atomic<bool>* cancelFlag) {
    if (cancelFlag && cancelFlag->load()) { err = "cancelled"; return false; }
    std::string cacheKey = std::string(accept ? accept : "") + "|" + url;
    if (useCache) {
        std::lock_guard<std::mutex> lk(sNetMtx);
        auto it = sApiCache.find(cacheKey);
        if (it != sApiCache.end() && (SDL_GetTicks() - it->second.tick) < CACHE_TTL_MS) {
            out = it->second.body;
            return true;
        }
    }

    bool ghApi = isGithubApiUrl(url);
    std::string tokSnap = ghApi ? getGithubTokenSnapshot() : "";
    bool sendToken = ghApi && !tokSnap.empty();

    for (int attempt = 1; attempt <= 2; attempt++) {
        if (cancelFlag && cancelFlag->load()) { err = "cancelled"; return false; }
        out.clear();
        CURL* c = acquireCurl();
        if (!c) { err = "curl init"; return false; }

        curl_slist* headers = nullptr;
        if (accept && accept[0]) headers = curl_slist_append(headers, accept);
        if (ghApi) headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
        if (sendToken) {
            std::string auth = "Authorization: Bearer " + tokSnap;
            headers = curl_slist_append(headers, auth.c_str());
        }

        setupBaseCurl(c, 8, 20);
        curl_easy_setopt(c, CURLOPT_URL, url.c_str());
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeStrCb);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
        if (ghApi) curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, headerCb);

        CancelCtx cctx{cancelPad, cancelFlag, SDL_GetTicks(), false};
        if (cancelPad || cancelFlag) {
            curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
            curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelXferCb);
            curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cctx);
        }

        CURLcode rc = curl_easy_perform(c);
        long code = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_slist_free_all(headers);
        releaseCurl(c, rc == CURLE_OK);

        if (cctx.cancelled || rc == CURLE_ABORTED_BY_CALLBACK || (cancelFlag && cancelFlag->load())) {
            err = "cancelled";
            return false;
        }
        if (rc == CURLE_OK && code == 200) {
            if (useCache && out.size() < 256 * 1024) {
                std::lock_guard<std::mutex> lk(sNetMtx);
                if (sApiCache.size() >= MAX_CACHE_ENTRIES) sApiCache.erase(sApiCache.begin());
                sApiCache[cacheKey] = {out, SDL_GetTicks()};
            }
            return true;
        }
        if (rc == CURLE_OK && code == 401 && sendToken) {
            gTokenInvalid.store(true);
            sendToken = false;
            attempt--;
            continue;
        }
        if (rc == CURLE_OK) {
            err = formatHttpError(code, out);
            return false;
        }
        err = curl_easy_strerror(rc);
        if (attempt < 2 && !(cancelFlag && cancelFlag->load())) svcSleepThread(400000000LL);
    }
    return false;
}

bool httpPostJson(const std::string& url, const std::string& jsonBody,
                  std::string& out, std::string& err,
                  const std::string& bearerToken, PadState* cancelPad,
                  std::atomic<bool>* cancelFlag) {
    if (cancelFlag && cancelFlag->load()) { err = "cancelled"; return false; }
    out.clear();
    CURL* c = acquireCurl();
    if (!c) { err = "curl init"; return false; }

    bool ghApi = isGithubApiUrl(url);
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "Content-Type: application/json");
    std::string tok = !bearerToken.empty() ? bearerToken : (ghApi ? getGithubTokenSnapshot() : "");
    if (!tok.empty()) {
        std::string auth = "Authorization: Bearer " + tok;
        headers = curl_slist_append(headers, auth.c_str());
    }

    setupBaseCurl(c, 8, 20);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, jsonBody.c_str());
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)jsonBody.size());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeStrCb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);
    if (ghApi) curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, headerCb);

    CancelCtx cctx{cancelPad, cancelFlag, SDL_GetTicks(), false};
    if (cancelPad || cancelFlag) {
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelXferCb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cctx);
    }

    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    releaseCurl(c, rc == CURLE_OK);

    if (cctx.cancelled || rc == CURLE_ABORTED_BY_CALLBACK || (cancelFlag && cancelFlag->load())) {
        err = "cancelled";
        return false;
    }
    if (rc == CURLE_OK && code >= 200 && code < 300) return true;
    if (rc == CURLE_OK) { err = formatHttpError(code, out); return false; }
    err = curl_easy_strerror(rc);
    return false;
}

bool httpPostForm(const std::string& url, const std::string& formBody,
                  std::string& out, std::string& err, PadState* cancelPad) {
    out.clear();
    CURL* c = acquireCurl();
    if (!c) { err = "curl init"; return false; }

    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");

    setupBaseCurl(c, 8, 18);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_POST, 1L);
    curl_easy_setopt(c, CURLOPT_POSTFIELDS, formBody.c_str());
    curl_easy_setopt(c, CURLOPT_POSTFIELDSIZE, (long)formBody.size());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeStrCb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &out);

    CancelCtx cctx{cancelPad, nullptr, SDL_GetTicks(), false};
    if (cancelPad) {
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelXferCb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cctx);
    }

    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    releaseCurl(c, rc == CURLE_OK);

    if (cctx.cancelled || rc == CURLE_ABORTED_BY_CALLBACK) { err = "cancelled"; return false; }
    if (rc == CURLE_OK && code >= 200 && code < 300) return true;
    if (rc == CURLE_OK) { err = "HTTP " + std::to_string(code); return false; }
    err = curl_easy_strerror(rc);
    return false;
}

bool verifyGithubToken(const std::string& token, std::string& outUser, std::string& err, PadState* cancelPad) {
    std::string clean = trimAscii(token);
    if (clean.empty()) { err = "empty token"; return false; }

    std::string body;
    CURL* c = acquireCurl();
    if (!c) { err = "curl init"; return false; }
    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/vnd.github+json");
    headers = curl_slist_append(headers, "X-GitHub-Api-Version: 2022-11-28");
    std::string auth = "Authorization: Bearer " + clean;
    headers = curl_slist_append(headers, auth.c_str());

    setupBaseCurl(c, 8, 16);
    curl_easy_setopt(c, CURLOPT_URL, "https://api.github.com/user");
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, writeStrCb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, headerCb);

    CancelCtx cctx{cancelPad, nullptr, SDL_GetTicks(), false};
    if (cancelPad) {
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelXferCb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &cctx);
    }

    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    releaseCurl(c, rc == CURLE_OK);

    if (cctx.cancelled || rc == CURLE_ABORTED_BY_CALLBACK) { err = "cancelled"; return false; }
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); return false; }
    if (code != 200) { err = "HTTP " + std::to_string(code); return false; }

    json j = json::parse(body, nullptr, false);
    if (j.is_discarded() || !j.is_object() || !j.contains("login") || !j["login"].is_string()) {
        err = "bad user JSON";
        return false;
    }
    outUser = j["login"].get<std::string>();
    return !outUser.empty();
}

bool downloadToFile(const std::string& url, const std::string& path, std::string& err,
                    DlProgressFn progCb, void* progCtx) {
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) { err = "cannot open " + path; return false; }
    std::vector<char> ioBuf(256 * 1024);
    setvbuf(f, ioBuf.data(), _IOFBF, ioBuf.size());

    CURL* c = curl_easy_init();
    if (!c) { fclose(f); remove(path.c_str()); err = "curl init"; return false; }
    setupBaseCurl(c, 15, 0); // No total timeout on large binary downloads
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 25L);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    if (progCb) {
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, progCb);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, progCtx);
    }

    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    fclose(f);

    if (rc == CURLE_ABORTED_BY_CALLBACK) { err = "cancelled"; remove(path.c_str()); return false; }
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); remove(path.c_str()); return false; }
    if (code != 200) { err = "HTTP " + std::to_string(code); remove(path.c_str()); return false; }
    return true;
}

// ---------- Image URL resolution & multi-threaded loader ----------

static std::string encodeUrlSpaces(const std::string& u) {
    std::string r;
    r.reserve(u.size() + 8);
    for (char c : u) {
        if (c == ' ') r += "%20";
        else r += c;
    }
    return r;
}

std::string resolveGitHubImageUrl(const std::string& repoFull, const std::string& branch, std::string u) {
    u = trimAscii(u);
    if (u.size() >= 2 && ((u.front() == '"' && u.back() == '"') || (u.front() == '\'' && u.back() == '\'')))
        u = u.substr(1, u.size() - 2);

    if (u.rfind("//", 0) == 0) u = "https:" + u;

    // Convert github.com/<owner>/<repo>/blob/<ref>/<path> -> raw.githubusercontent.com/<owner>/<repo>/<ref>/<path>
    const std::string ghPrefix = "https://github.com/";
    if (u.rfind(ghPrefix, 0) == 0) {
        std::string rest = u.substr(ghPrefix.size());
        size_t s1 = rest.find('/');
        size_t s2 = s1 == std::string::npos ? std::string::npos : rest.find('/', s1 + 1);
        if (s2 != std::string::npos) {
            std::string ownerRepo = rest.substr(0, s2);
            std::string afterRepo = rest.substr(s2);
            if (afterRepo.rfind("/blob/", 0) == 0) {
                std::string tail = afterRepo.substr(6);
                size_t q = tail.find('?');
                if (q != std::string::npos) tail = tail.substr(0, q);
                return encodeUrlSpaces("https://raw.githubusercontent.com/" + ownerRepo + "/" + tail);
            }
            if (afterRepo.rfind("/raw/", 0) == 0) {
                std::string tail = afterRepo.substr(5);
                size_t q = tail.find('?');
                if (q != std::string::npos) tail = tail.substr(0, q);
                return encodeUrlSpaces("https://raw.githubusercontent.com/" + ownerRepo + "/" + tail);
            }
        }
    }

    if (u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0) return encodeUrlSpaces(u);
    if (repoFull.empty()) return encodeUrlSpaces(u);

    while (u.rfind("./", 0) == 0) u = u.substr(2);
    while (!u.empty() && u[0] == '/') u = u.substr(1);
    std::string ref = branch.empty() ? "HEAD" : branch;
    return encodeUrlSpaces("https://raw.githubusercontent.com/" + repoFull + "/" + ref + "/" + u);
}

bool shouldSkipBadgeImage(const std::string& url) {
    std::string l = lowerAscii(url);
    size_t q = l.find('?');
    std::string path = q == std::string::npos ? l : l.substr(0, q);
    if (path.size() >= 4 && path.compare(path.size() - 4, 4, ".svg") == 0) return true;
    if (l.find("shields.io") != std::string::npos ||
        l.find("badge.fury.io") != std::string::npos ||
        l.find("codecov.io") != std::string::npos ||
        l.find("travis-ci.") != std::string::npos ||
        l.find("/workflows/") != std::string::npos ||
        l.find("/actions/workflows/") != std::string::npos ||
        l.find("ko-fi.com") != std::string::npos ||
        l.find("buymeacoffee.com") != std::string::npos ||
        l.find("star-history.com") != std::string::npos) {
        return true;
    }
    return false;
}

namespace {

struct BinFetchCtx {
    std::vector<unsigned char>* out;
    std::atomic<bool>* cancel;
};

static size_t binWriteCb(char* p, size_t s, size_t n, void* u) {
    BinFetchCtx* c = (BinFetchCtx*)u;
    size_t t = s * n;
    // Allow up to 12 MB compressed PNG/JPG/WebP screenshots
    if (c->out->size() + t > 12u * 1024 * 1024) return 0;
    c->out->insert(c->out->end(), (unsigned char*)p, (unsigned char*)p + t);
    return t;
}

static int binProgCb(void* u, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    BinFetchCtx* c = (BinFetchCtx*)u;
    return (c->cancel && c->cancel->load()) ? 1 : 0;
}

static bool fetchImageBytesWithHandle(CURL*& c, const std::string& url, std::vector<unsigned char>& out, std::atomic<bool>* cancel) {
    if (!c) c = acquireCurl();
    if (!c) return false;
    curl_easy_reset(c);
    BinFetchCtx ctx{&out, cancel};
    setupBaseCurl(c, 7, 16);
    curl_easy_setopt(c, CURLOPT_URL, url.c_str());
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, binWriteCb);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, binProgCb);
    curl_easy_setopt(c, CURLOPT_XFERINFODATA, &ctx);
    CURLcode rc = curl_easy_perform(c);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (rc != CURLE_OK) {
        releaseCurl(c, false);
        c = nullptr;
        return false;
    }
    return code == 200;
}

} // namespace

void ImgLoader::threadEntry(void* arg) {
    ((ImgLoader*)arg)->workerLoop();
}

void ImgLoader::workerLoop() {
    CURL* workerCurl = nullptr;
    while (!cancel.load()) {
        size_t idx = nextIdx.fetch_add(1);
        if (idx >= slots.size()) break;
        ImgSlot* s = slots[idx].get();
        s->state.store(1);
        std::vector<unsigned char> buf;
        if (fetchImageBytesWithHandle(workerCurl, s->url, buf, &cancel) && !buf.empty() && !cancel.load()) {
            s->data.swap(buf);
            s->state.store(2);
        } else {
            s->state.store(3);
        }
    }
    if (workerCurl) releaseCurl(workerCurl, !cancel.load());
}

void ImgLoader::start() {
    if (slots.empty()) return;
    workerCount = (int)std::min<size_t>(MAX_WORKERS, slots.size());
    for (int i = 0; i < workerCount; i++) {
        if (R_SUCCEEDED(threadCreate(&workers[i], threadEntry, this, nullptr, 0x40000, 0x2C, -2))) {
            if (R_SUCCEEDED(threadStart(&workers[i]))) workerStarted[i] = true;
            else threadClose(&workers[i]);
        }
    }
}

ImgLoader::~ImgLoader() {
    cancel.store(true);
    for (int i = 0; i < workerCount; i++) {
        if (workerStarted[i]) {
            threadWaitForExit(&workers[i]);
            threadClose(&workers[i]);
            workerStarted[i] = false;
        }
    }
    slots.clear(); // Invokes ~ImgSlot() which destroys textures & decrements gImgBytes
}

// ---------- Local Wi-Fi QR Phone Login Bridge ----------

std::string getSwitchLanIp() {
    int sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (sock >= 0) {
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(53);
        inet_pton(AF_INET, "8.8.8.8", &remote.sin_addr);
        if (connect(sock, (sockaddr*)&remote, sizeof(remote)) == 0) {
            sockaddr_in local{};
            socklen_t len = sizeof(local);
            if (getsockname(sock, (sockaddr*)&local, &len) == 0) {
                char ip[INET_ADDRSTRLEN] = {0};
                if (inet_ntop(AF_INET, &local.sin_addr, ip, sizeof(ip))) {
                    close(sock);
                    std::string res(ip);
                    if (!res.empty() && res != "0.0.0.0" && res != "127.0.0.1") return res;
                }
            }
        }
        close(sock);
    }
    long hid = gethostid();
    if (hid != 0) {
        in_addr a{};
        a.s_addr = (in_addr_t)hid;
        char ip[INET_ADDRSTRLEN] = {0};
        if (inet_ntop(AF_INET, &a, ip, sizeof(ip))) {
            std::string res(ip);
            if (res != "0.0.0.0" && res != "127.0.0.1") return res;
        }
    }
    return "";
}

bool WifiLoginServer::start(int lang, std::string& outUrl, std::string& err) {
    stop();
    lang_ = lang;
    std::string ip = getSwitchLanIp();
    if (ip.empty()) {
        err = lang == 0 ? "Нет подключения к Wi-Fi (IP не получен)" : "No Wi-Fi connection (LAN IP unavailable)";
        return false;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) { err = "socket() failed"; return false; }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int boundPort = 0;
    for (int p = 8585; p <= 8595; p++) {
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons((uint16_t)p);
        if (bind(fd, (sockaddr*)&addr, sizeof(addr)) == 0) {
            boundPort = p;
            break;
        }
    }
    if (boundPort == 0 || listen(fd, 4) < 0) {
        close(fd);
        err = "bind/listen failed";
        return false;
    }

    uint32_t rnd = (uint32_t)(SDL_GetTicks() ^ (uintptr_t)this ^ (uint32_t)time(nullptr));
    char pinBuf[16];
    snprintf(pinBuf, sizeof(pinBuf), "%04u", (unsigned)(1000 + (rnd % 9000)));
    pin_ = pinBuf;
    listenFd_ = fd;
    port_ = boundPort;
    outUrl = "http://" + ip + ":" + std::to_string(port_) + "/?k=" + pin_;
    return true;
}

void WifiLoginServer::stop() {
    if (pendingClientFd_ >= 0) { close(pendingClientFd_); pendingClientFd_ = -1; }
    if (listenFd_ >= 0) { close(listenFd_); listenFd_ = -1; }
}

static void sendHttpAll(int fd, const std::string& resp) {
    size_t sent = 0;
    while (sent < resp.size()) {
        ssize_t n = send(fd, resp.data() + sent, resp.size() - sent, 0);
        if (n <= 0) break;
        sent += (size_t)n;
    }
}

static std::string buildMobileHtml(int lang, const std::string& pin) {
    bool ru = (lang == 0);
    std::string html =
        "<!doctype html><html><head><meta charset='utf-8'>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>GH Browser Switch</title>"
        "<style>"
        "body{margin:0;padding:20px;background:#0d1117;color:#e6edf3;font-family:-apple-system,system-ui,sans-serif;}"
        ".card{max-width:440px;margin:12px auto;background:#161b22;border:1px solid #30363d;border-radius:14px;padding:22px;}"
        "h2{margin:0 0 8px;font-size:21px;color:#58a6ff;}"
        "p{color:#8b949e;font-size:14px;line-height:1.45;}"
        "a.btn,button{display:block;width:100%;box-sizing:border-box;text-align:center;padding:13px 16px;"
        "border-radius:10px;font-size:15px;font-weight:600;text-decoration:none;border:none;cursor:pointer;margin-top:12px;}"
        "a.btn{background:#21262d;color:#58a6ff;border:1px solid #30363d;}"
        "button{background:#238636;color:#fff;}"
        "input{width:100%;box-sizing:border-box;padding:13px;border-radius:10px;border:1px solid #30363d;"
        "background:#0d1117;color:#e6edf3;font-size:15px;margin-top:14px;}"
        "#st{margin-top:14px;font-size:14px;font-weight:600;}"
        "</style></head><body><div class='card'>"
        "<h2>GH Browser • Nintendo Switch</h2>";
    if (ru) {
        html += "<p>1. Нажмите кнопку ниже, чтобы открыть страницу создания токена GitHub. "
                "<b>Никакие галочки прав ставить не нужно</b> — просто прокрутите вниз, нажмите <b>Generate token</b> и скопируйте его (5000 запросов/час).</p>"
                "<a class='btn' target='_blank' href='https://github.com/settings/tokens/new?description=GH+Browser+Switch'>"
                "1. Открыть GitHub и создать токен</a>"
                "<p style='margin-top:18px'>2. Вставьте скопированный токен (<code>ghp_...</code> или <code>github_pat_...</code>) и отправьте на консоль:</p>"
                "<input id='tk' type='password' placeholder='Вставьте токен сюда...' autocomplete='off'>"
                "<button onclick='go()'>2. Отправить на Nintendo Switch</button>";
    } else {
        html += "<p>1. Tap below to open GitHub token creation. "
                "<b>No permission checkboxes are needed</b> — simply scroll down, tap <b>Generate token</b>, and copy it (unlocks 5,000 req/hr).</p>"
                "<a class='btn' target='_blank' href='https://github.com/settings/tokens/new?description=GH+Browser+Switch'>"
                "1. Open GitHub &amp; Create Token</a>"
                "<p style='margin-top:18px'>2. Paste your token (<code>ghp_...</code> or <code>github_pat_...</code>) and send it to your console:</p>"
                "<input id='tk' type='password' placeholder='Paste token here...' autocomplete='off'>"
                "<button onclick='go()'>2. Send to Nintendo Switch</button>";
    }
    html += "<div id='st'></div></div><script>"
            "async function go(){"
            "const st=document.getElementById('st');"
            "const v=document.getElementById('tk').value.trim();"
            "if(!v){st.style.color='#f85149';st.textContent='" +
            std::string(ru ? "Введите токен" : "Please paste a token") + "';return;}"
            "st.style.color='#58a6ff';st.textContent='" +
            std::string(ru ? "Проверка на консоли..." : "Verifying on Switch...") + "';"
            "try{const r=await fetch('/auth?k=" + pin + "',{method:'POST',headers:{'Content-Type':'text/plain'},body:v});"
            "const j=await r.json();"
            "if(j.ok){st.style.color='#3fb950';st.textContent='\xE2\x9C\x93 @'+j.msg;}"
            "else{st.style.color='#f85149';st.textContent='✕ '+j.msg;}"
            "}catch(e){st.style.color='#f85149';st.textContent='Error: '+e;}}"
            "</script></body></html>";
    return html;
}

bool WifiLoginServer::poll(std::string& outCandidateToken) {
    if (listenFd_ < 0 || pendingClientFd_ >= 0) return false;
    sockaddr_in cli{};
    socklen_t clen = sizeof(cli);
    int cfd = accept(listenFd_, (sockaddr*)&cli, &clen);
    if (cfd < 0) return false;

    // Short blocking read with timeout to capture request headers + small body
    timeval tv{1, 200000};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::string req;
    char buf[2048];
    ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
    if (n <= 0) { close(cfd); return false; }
    req.assign(buf, (size_t)n);

    size_t hdrEnd = req.find("\r\n\r\n");
    if (hdrEnd != std::string::npos) {
        std::string lowerHdr = lowerAscii(req.substr(0, hdrEnd));
        size_t clPos = lowerHdr.find("content-length:");
        if (clPos != std::string::npos) {
            int cl = std::atoi(lowerHdr.c_str() + clPos + 15);
            while ((int)(req.size() - (hdrEnd + 4)) < cl && cl < 4096) {
                ssize_t m = recv(cfd, buf, sizeof(buf) - 1, 0);
                if (m <= 0) break;
                req.append(buf, (size_t)m);
            }
        }
    }

    size_t lineEnd = req.find("\r\n");
    std::string firstLine = lineEnd == std::string::npos ? req : req.substr(0, lineEnd);
    std::string keyParam = "k=" + pin_;
    if (firstLine.find(keyParam) == std::string::npos) {
        std::string resp = "HTTP/1.1 403 Forbidden\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\nInvalid PIN";
        sendHttpAll(cfd, resp);
        close(cfd);
        return false;
    }

    if (firstLine.rfind("GET ", 0) == 0) {
        std::string body = buildMobileHtml(lang_, pin_);
        std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nCache-Control: no-store\r\n"
                           "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        sendHttpAll(cfd, resp);
        close(cfd);
        return false;
    }

    if (firstLine.rfind("POST /auth", 0) == 0 && hdrEnd != std::string::npos) {
        outCandidateToken = trimAscii(req.substr(hdrEnd + 4));
        pendingClientFd_ = cfd;
        return !outCandidateToken.empty();
    }

    close(cfd);
    return false;
}

void WifiLoginServer::sendAuthResultToClient(bool ok, const std::string& userOrErr) {
    if (pendingClientFd_ < 0) return;
    json j;
    j["ok"] = ok;
    j["msg"] = userOrErr;
    std::string body = j.dump();
    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\n"
                       "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    sendHttpAll(pendingClientFd_, resp);
    close(pendingClientFd_);
    pendingClientFd_ = -1;
}

// ---------- GitHub OAuth Device Flow ----------

bool startGithubDeviceFlow(const std::string& clientId, DeviceFlowState& st, std::string& err, PadState* cancelPad) {
    std::string resp;
    std::string form = "client_id=" + urlEncode(trimAscii(clientId)) + "&scope=";
    if (!httpPostForm("https://github.com/login/device/code", form, resp, err, cancelPad)) return false;

    json j = json::parse(resp, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = "bad JSON"; return false; }
    if (j.contains("error") && j["error"].is_string()) {
        err = j["error"].get<std::string>();
        if (j.contains("error_description") && j["error_description"].is_string())
            err += ": " + j["error_description"].get<std::string>();
        return false;
    }
    auto gs = [&](const char* k) -> std::string {
        return (j.contains(k) && j[k].is_string()) ? j[k].get<std::string>() : "";
    };
    st.deviceCode = gs("device_code");
    st.userCode = gs("user_code");
    st.verificationUri = gs("verification_uri");
    st.verificationUriComplete = gs("verification_uri_complete");
    st.intervalSec = (j.contains("interval") && j["interval"].is_number()) ? std::max(5, j["interval"].get<int>()) : 5;
    st.expiresInSec = (j.contains("expires_in") && j["expires_in"].is_number()) ? j["expires_in"].get<int>() : 900;
    if (st.deviceCode.empty() || st.userCode.empty()) { err = "missing device_code"; return false; }
    if (st.verificationUri.empty()) st.verificationUri = "https://github.com/login/device";
    return true;
}

int pollGithubDeviceFlow(const std::string& clientId, DeviceFlowState& st, std::string& outToken, std::string& err) {
    std::string resp;
    std::string form = "client_id=" + urlEncode(trimAscii(clientId)) +
                       "&device_code=" + urlEncode(st.deviceCode) +
                       "&grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Adevice_code";
    if (!httpPostForm("https://github.com/login/oauth/access_token", form, resp, err, nullptr)) return -1;

    json j = json::parse(resp, nullptr, false);
    if (j.is_discarded() || !j.is_object()) { err = "bad JSON"; return -1; }
    if (j.contains("access_token") && j["access_token"].is_string()) {
        outToken = j["access_token"].get<std::string>();
        return outToken.empty() ? -1 : 1;
    }
    std::string e = (j.contains("error") && j["error"].is_string()) ? j["error"].get<std::string>() : "unknown";
    if (e == "authorization_pending") return 0;
    if (e == "slow_down") {
        st.intervalSec += 5;
        if (j.contains("interval") && j["interval"].is_number())
            st.intervalSec = std::max(st.intervalSec, j["interval"].get<int>());
        return 0;
    }
    err = e;
    return -1;
}
