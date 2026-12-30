#pragma once
#include <SDL2/SDL.h>
#include <switch.h>
#include <curl/curl.h>
#include <atomic>
#include <memory>
#include <string>
#include <vector>

// Global GitHub authentication & rate limit state
extern std::string gGithubToken;
extern std::string gGithubUser;
extern std::string gOauthClientId;
extern std::atomic<bool> gTokenInvalid;

extern std::atomic<int> gRateLimit;
extern std::atomic<int> gRateRemaining;
extern std::atomic<long long> gRateReset;

// Thread-safe token accessors for background workers
std::string getGithubTokenSnapshot();
void setGithubTokenSnapshot(const std::string& token);

// Total bytes currently occupied by decoded README/release SDL_Textures
extern std::atomic<long long> gImgBytes;

void clearApiCache();
void shutdownNetPool();
std::string urlEncode(const std::string& s);
std::string rateLimitText(int lang);

// Cancellable HTTP GET with optional 5-minute RAM cache and automatic GitHub auth header
bool httpGet(const std::string& url, std::string& out, std::string& err,
             const char* accept = "Accept: application/vnd.github+json",
             bool useCache = true, PadState* cancelPad = nullptr,
             std::atomic<bool>* cancelFlag = nullptr);

bool httpPostJson(const std::string& url, const std::string& jsonBody,
                  std::string& out, std::string& err,
                  const std::string& bearerToken = "", PadState* cancelPad = nullptr,
                  std::atomic<bool>* cancelFlag = nullptr);

bool httpPostForm(const std::string& url, const std::string& formBody,
                  std::string& out, std::string& err, PadState* cancelPad = nullptr);

// Verifies a GitHub token via GET /user and returns the GitHub login username
bool verifyGithubToken(const std::string& token, std::string& outUser, std::string& err, PadState* cancelPad = nullptr);

// File download with progress callback
using DlProgressFn = int (*)(void* ctx, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow);
bool downloadToFile(const std::string& url, const std::string& path, std::string& err,
                    DlProgressFn progCb, void* progCtx);

// Smart image URL resolver & parallel multi-threaded RAII image loader
std::string resolveGitHubImageUrl(const std::string& repoFull, const std::string& branch, std::string u);
bool shouldSkipBadgeImage(const std::string& url);

struct ImgSlot {
    std::string url;
    std::vector<unsigned char> data;
    std::atomic<int> state{0}; // 0=wait, 1=loading, 2=bytes ready, 3=failed, 4=texture ready
    SDL_Texture* tex = nullptr;
    int w = 0, h = 0;
    long long texMem = 0;

    ImgSlot() = default;
    ~ImgSlot() {
        if (tex) {
            SDL_DestroyTexture(tex);
            tex = nullptr;
            long long prev = gImgBytes.fetch_sub(texMem);
            if (prev < texMem) gImgBytes.store(0);
            texMem = 0;
        }
    }
    ImgSlot(const ImgSlot&) = delete;
    ImgSlot& operator=(const ImgSlot&) = delete;
};

struct ImgLoader {
    static constexpr int MAX_WORKERS = 3;
    std::vector<std::unique_ptr<ImgSlot>> slots;
    std::atomic<bool> cancel{false};
    std::atomic<size_t> nextIdx{0};
    Thread workers[MAX_WORKERS]{};
    bool workerStarted[MAX_WORKERS]{false, false, false};
    int workerCount = 0;

    static void threadEntry(void* arg);
    void workerLoop();
    void start();
    ~ImgLoader();
};

// Local Wi-Fi QR Phone Login HTTP Bridge
std::string getSwitchLanIp();

class WifiLoginServer {
public:
    WifiLoginServer() = default;
    ~WifiLoginServer() { stop(); }

    bool start(int lang, std::string& outUrl, std::string& err);
    void stop();
    // Non-blocking poll; returns true if a candidate token was submitted by phone
    bool poll(std::string& outCandidateToken);
    void sendAuthResultToClient(bool ok, const std::string& userOrErr);

private:
    int listenFd_ = -1;
    int pendingClientFd_ = -1;
    int port_ = 0;
    int lang_ = 0;
    std::string pin_;
};

// GitHub OAuth Device Flow (RFC 8628)
struct DeviceFlowState {
    std::string deviceCode;
    std::string userCode;
    std::string verificationUri;
    std::string verificationUriComplete;
    int intervalSec = 5;
    int expiresInSec = 900;
};

bool startGithubDeviceFlow(const std::string& clientId, DeviceFlowState& st, std::string& err, PadState* cancelPad = nullptr);
// Returns: 1 = authorized (outToken filled), 0 = still pending, -1 = error/expired
int pollGithubDeviceFlow(const std::string& clientId, DeviceFlowState& st, std::string& outToken, std::string& err);
