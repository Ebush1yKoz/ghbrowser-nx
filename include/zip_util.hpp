#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct ZipEntryInfo {
    std::string path;          // Sanitized relative path using '/'
    uint16_t method = 0;       // 0 = store, 8 = deflate
    uint32_t compSize = 0;
    uint32_t uncompSize = 0;
    uint32_t localOffset = 0;
};

enum ZipKind {
    ZIP_SD_ROOT = 0,          // Contains atmosphere/, switch/, bootloader/, config/, etc. at root
    ZIP_SD_ROOT_WRAPPED = 1,  // Wrapped in single top folder containing atmosphere/, switch/, etc.
    ZIP_SWITCH_APP_DIR = 2,   // Single top folder containing .nro
    ZIP_LOOSE_NRO = 3,        // Loose .nro (+ assets) at root -> sdmc:/switch/<app>/
    ZIP_LOOSE_OVL = 4,        // Loose .ovl Tesla/Ultrahand overlay -> sdmc:/switch/.overlays/
    ZIP_GENERIC = 5           // Generic archive -> <downloadDir>/<zipStem>/
};

struct ZipAnalysis {
    std::vector<ZipEntryInfo> entries;
    long long totalUncompBytes = 0;
    ZipKind kind = ZIP_GENERIC;
    bool stripTopFolder = false;
    std::string wrapperFolder;
    std::string recommendedDir;  // e.g. "sdmc:/" or "sdmc:/switch/app"
    std::string summaryRu;
    std::string summaryEn;
    int nroCount = 0;
    int ovlCount = 0;
};

void ensureDirs(const std::string& dirPath);

// Inspects a .zip file and auto-detects the optimal Atmosphere / Switch installation target
bool inspectZipForSwitch(const std::string& zipPath, const std::string& repoShortName,
                         const std::string& zipStem, const std::string& defaultDlDir,
                         ZipAnalysis& out, std::string& err);

// Extracts all entries to targetDir (optionally stripping the outer wrapper folder).
// progCb returns true to continue, false to cancel extraction.
using ZipProgressFn = std::function<bool(int curIdx, int totalCount, const std::string& relPath)>;
bool extractZipArchive(const std::string& zipPath, const ZipAnalysis& info,
                       const std::string& targetDir, bool stripTop,
                       int& outExtractedCount, std::string& err,
                       ZipProgressFn progCb = nullptr);
