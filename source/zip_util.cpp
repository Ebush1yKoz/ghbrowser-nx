#include "zip_util.hpp"
#include <zlib.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>
#include <sys/stat.h>

namespace {

static uint16_t rd16(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static std::string toLower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

static bool endsWithCI(const std::string& s, const char* ext) {
    size_t el = std::strlen(ext);
    if (s.size() < el) return false;
    return toLower(s.substr(s.size() - el)) == toLower(ext);
}

// Sanitizes a ZIP entry path against Zip-Slip ("..", leading "/", drive colons)
static std::string sanitizeZipPath(const std::string& raw) {
    std::string tmp = raw;
    for (char& c : tmp) if (c == '\\') c = '/';
    std::vector<std::string> parts;
    size_t i = 0;
    while (i < tmp.size()) {
        size_t sl = tmp.find('/', i);
        std::string seg = (sl == std::string::npos) ? tmp.substr(i) : tmp.substr(i, sl - i);
        i = (sl == std::string::npos) ? tmp.size() : sl + 1;
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            if (!parts.empty()) parts.pop_back();
            continue;
        }
        if (seg.find(':') != std::string::npos) continue;
        parts.push_back(seg);
    }
    std::string res;
    for (size_t k = 0; k < parts.size(); k++) {
        if (k > 0) res += '/';
        res += parts[k];
    }
    return res;
}

static bool isKnownSdRootDir(const std::string& seg) {
    std::string l = toLower(seg);
    return l == "atmosphere" || l == "switch" || l == "bootloader" ||
           l == "config" || l == "saltysd" || l == "themes" ||
           l == "emummc" || l == "sept" || l == "warmboot_mariko";
}

static std::string joinSdPath(const std::string& base, const std::string& rel) {
    if (base.empty()) return rel;
    if (base.back() == '/') return base + rel;
    return base + "/" + rel;
}

static std::string parentDirOf(const std::string& filePath) {
    size_t sl = filePath.find_last_of('/');
    if (sl == std::string::npos) return "";
    return filePath.substr(0, sl);
}

} // namespace

void ensureDirs(const std::string& dirPath) {
    size_t start = dirPath.find(":/");
    start = (start == std::string::npos) ? 0 : start + 2;
    for (size_t i = start; i <= dirPath.size(); i++) {
        if (i == dirPath.size() || dirPath[i] == '/') {
            std::string sub = dirPath.substr(0, i);
            if (!sub.empty()) mkdir(sub.c_str(), 0777);
        }
    }
}

bool inspectZipForSwitch(const std::string& zipPath, const std::string& repoShortName,
                         const std::string& zipStem, const std::string& defaultDlDir,
                         ZipAnalysis& out, std::string& err) {
    out = ZipAnalysis{};
    FILE* f = fopen(zipPath.c_str(), "rb");
    if (!f) { err = "cannot open zip"; return false; }

    fseek(f, 0, SEEK_END);
    long fileSize = ftell(f);
    if (fileSize < 22) { fclose(f); err = "zip too small"; return false; }

    long searchLen = std::min<long>(fileSize, 65557);
    std::vector<uint8_t> tail((size_t)searchLen);
    fseek(f, fileSize - searchLen, SEEK_SET);
    if (fread(tail.data(), 1, tail.size(), f) != tail.size()) {
        fclose(f);
        err = "zip read error";
        return false;
    }

    long eocdPos = -1;
    for (long i = (long)tail.size() - 22; i >= 0; i--) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            eocdPos = i;
            break;
        }
    }
    if (eocdPos < 0) { fclose(f); err = "not a valid zip (EOCD missing)"; return false; }

    const uint8_t* eocd = tail.data() + eocdPos;
    uint16_t numEntries = rd16(eocd + 10);
    uint32_t cdSize = rd32(eocd + 12);
    uint32_t cdOffset = rd32(eocd + 16);
    if ((long long)cdOffset + cdSize > fileSize || cdSize > 32u * 1024 * 1024) {
        fclose(f);
        err = "corrupt zip central directory";
        return false;
    }

    std::vector<uint8_t> cd(cdSize);
    fseek(f, (long)cdOffset, SEEK_SET);
    if (cdSize > 0 && fread(cd.data(), 1, cdSize, f) != cdSize) {
        fclose(f);
        err = "failed reading central directory";
        return false;
    }
    fclose(f);

    size_t pos = 0;
    for (uint16_t idx = 0; idx < numEntries && pos + 46 <= cd.size(); idx++) {
        const uint8_t* h = cd.data() + pos;
        if (rd32(h) != 0x02014b50u) break;
        uint16_t flags = rd16(h + 8);
        uint16_t method = rd16(h + 10);
        uint32_t compSz = rd32(h + 20);
        uint32_t uncompSz = rd32(h + 24);
        uint16_t nameLen = rd16(h + 28);
        uint16_t extraLen = rd16(h + 30);
        uint16_t commentLen = rd16(h + 32);
        uint32_t localOff = rd32(h + 42);

        if (pos + 46 + nameLen > cd.size()) break;
        std::string rawName((const char*)(h + 46), nameLen);
        pos += 46 + nameLen + extraLen + commentLen;

        if (flags & 0x0001) continue; // Skip encrypted entries
        if (!rawName.empty() && (rawName.back() == '/' || rawName.back() == '\\')) continue;

        std::string clean = sanitizeZipPath(rawName);
        if (clean.empty()) continue;
        if (clean.rfind("__MACOSX/", 0) == 0) continue;

        ZipEntryInfo e;
        e.path = clean;
        e.method = method;
        e.compSize = compSz;
        e.uncompSize = uncompSz;
        e.localOffset = localOff;
        out.entries.push_back(e);
        out.totalUncompBytes += uncompSz;
        if (endsWithCI(clean, ".nro")) out.nroCount++;
        if (endsWithCI(clean, ".ovl")) out.ovlCount++;
    }

    if (out.entries.empty()) {
        err = "zip archive has no files";
        return false;
    }

    // Analyze directory structure for Atmosphere / Nintendo Switch
    bool hasSdRootDir = false;
    std::set<std::string> topSegs;
    bool allInSubdir = true;
    for (const auto& e : out.entries) {
        size_t sl = e.path.find('/');
        if (sl == std::string::npos) {
            allInSubdir = false;
        } else {
            std::string first = e.path.substr(0, sl);
            topSegs.insert(first);
            if (isKnownSdRootDir(first)) hasSdRootDir = true;
        }
    }

    std::string appFolder = !repoShortName.empty() ? repoShortName : (!zipStem.empty() ? zipStem : "homebrew_app");

    if (hasSdRootDir) {
        out.kind = ZIP_SD_ROOT;
        out.stripTopFolder = false;
        out.recommendedDir = "sdmc:/";
        out.summaryRu = "Структура для корня microSD (Atmosphere / Switch)";
        out.summaryEn = "SD root layout detected (Atmosphere / Switch)";
    } else if (allInSubdir && topSegs.size() == 1) {
        std::string wrap = *topSegs.begin();
        out.wrapperFolder = wrap;
        bool secondIsSdRoot = false;
        for (const auto& e : out.entries) {
            std::string rest = e.path.substr(wrap.size() + 1);
            size_t sl2 = rest.find('/');
            if (sl2 != std::string::npos && isKnownSdRootDir(rest.substr(0, sl2))) {
                secondIsSdRoot = true;
                break;
            }
        }
        if (secondIsSdRoot) {
            out.kind = ZIP_SD_ROOT_WRAPPED;
            out.stripTopFolder = true;
            out.recommendedDir = "sdmc:/";
            out.summaryRu = "Пакет для корня microSD внутри папки «" + wrap + "»";
            out.summaryEn = "SD root package wrapped inside \"" + wrap + "\"";
        } else if (out.nroCount > 0) {
            out.kind = ZIP_SWITCH_APP_DIR;
            out.stripTopFolder = false;
            out.recommendedDir = "sdmc:/switch";
            out.summaryRu = "Папка приложения Homebrew (.nro) → sdmc:/switch/" + wrap;
            out.summaryEn = "Homebrew app folder (.nro) → sdmc:/switch/" + wrap;
        } else {
            out.kind = ZIP_GENERIC;
            out.stripTopFolder = false;
            out.recommendedDir = defaultDlDir;
            out.summaryRu = "Архив с папкой «" + wrap + "»";
            out.summaryEn = "Archive containing folder \"" + wrap + "\"";
        }
    } else if (out.nroCount > 0) {
        out.kind = ZIP_LOOSE_NRO;
        out.stripTopFolder = false;
        out.recommendedDir = "sdmc:/switch/" + appFolder;
        out.summaryRu = "Файлы приложения (.nro) без папки → sdmc:/switch/" + appFolder;
        out.summaryEn = "Loose Homebrew (.nro) files → sdmc:/switch/" + appFolder;
    } else if (out.ovlCount > 0) {
        out.kind = ZIP_LOOSE_OVL;
        out.stripTopFolder = false;
        out.recommendedDir = "sdmc:/switch/.overlays";
        out.summaryRu = "Оверлей Tesla/Ultrahand (.ovl) → sdmc:/switch/.overlays";
        out.summaryEn = "Tesla/Ultrahand overlay (.ovl) → sdmc:/switch/.overlays";
    } else {
        out.kind = ZIP_GENERIC;
        out.stripTopFolder = false;
        out.recommendedDir = joinSdPath(defaultDlDir, zipStem.empty() ? appFolder : zipStem);
        out.summaryRu = "Обычный архив файлов";
        out.summaryEn = "Standard file archive";
    }
    return true;
}

bool extractZipArchive(const std::string& zipPath, const ZipAnalysis& info,
                       const std::string& targetDir, bool stripTop,
                       int& outExtractedCount, std::string& err,
                       ZipProgressFn progCb) {
    outExtractedCount = 0;
    FILE* f = fopen(zipPath.c_str(), "rb");
    if (!f) { err = "cannot open zip"; return false; }

    std::vector<uint8_t> inBuf(32 * 1024);
    std::vector<uint8_t> outBuf(64 * 1024);
    int total = (int)info.entries.size();

    for (int idx = 0; idx < total; idx++) {
        const ZipEntryInfo& e = info.entries[idx];
        std::string rel = e.path;
        if (stripTop && !info.wrapperFolder.empty() &&
            rel.rfind(info.wrapperFolder + "/", 0) == 0) {
            rel = rel.substr(info.wrapperFolder.size() + 1);
        }
        if (rel.empty()) continue;

        if (progCb && !progCb(idx + 1, total, rel)) {
            fclose(f);
            err = "cancelled";
            return false;
        }

        if (e.method != 0 && e.method != 8) {
            fclose(f);
            err = "unsupported compression method (" + std::to_string(e.method) + ") in " + rel;
            return false;
        }

        if (fseek(f, (long)e.localOffset, SEEK_SET) != 0) {
            fclose(f);
            err = "seek failed on " + rel;
            return false;
        }
        uint8_t lhdr[30];
        if (fread(lhdr, 1, 30, f) != 30 || rd32(lhdr) != 0x04034b50u) {
            fclose(f);
            err = "bad local header on " + rel;
            return false;
        }
        uint16_t lNameLen = rd16(lhdr + 26);
        uint16_t lExtraLen = rd16(lhdr + 28);
        if (fseek(f, (long)(e.localOffset + 30 + lNameLen + lExtraLen), SEEK_SET) != 0) {
            fclose(f);
            err = "data seek failed on " + rel;
            return false;
        }

        std::string dstPath = joinSdPath(targetDir, rel);
        std::string pdir = parentDirOf(dstPath);
        if (!pdir.empty()) ensureDirs(pdir);

        FILE* outF = fopen(dstPath.c_str(), "wb");
        if (!outF) {
            fclose(f);
            err = "cannot write " + dstPath;
            return false;
        }

        bool ok = true;
        if (e.method == 0) {
            uint32_t rem = e.compSize;
            while (rem > 0) {
                size_t chunk = std::min<size_t>(rem, inBuf.size());
                if (fread(inBuf.data(), 1, chunk, f) != chunk ||
                    fwrite(inBuf.data(), 1, chunk, outF) != chunk) {
                    ok = false;
                    break;
                }
                rem -= (uint32_t)chunk;
            }
        } else {
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
                fclose(outF);
                fclose(f);
                err = "zlib init failed";
                return false;
            }
            uint32_t rem = e.compSize;
            int zret = Z_OK;
            while (rem > 0 || zs.avail_in > 0) {
                if (zs.avail_in == 0 && rem > 0) {
                    size_t chunk = std::min<size_t>(rem, inBuf.size());
                    if (fread(inBuf.data(), 1, chunk, f) != chunk) { ok = false; break; }
                    rem -= (uint32_t)chunk;
                    zs.next_in = inBuf.data();
                    zs.avail_in = (uInt)chunk;
                }
                zs.next_out = outBuf.data();
                zs.avail_out = (uInt)outBuf.size();
                zret = inflate(&zs, Z_NO_FLUSH);
                size_t have = outBuf.size() - zs.avail_out;
                if (have > 0 && fwrite(outBuf.data(), 1, have, outF) != have) {
                    ok = false;
                    break;
                }
                if (zret == Z_STREAM_END) break;
                if (zret != Z_OK && zret != Z_BUF_ERROR) { ok = false; break; }
                if (zret == Z_BUF_ERROR && rem == 0 && zs.avail_in == 0) break;
            }
            inflateEnd(&zs);
        }

        fclose(outF);
        if (!ok) {
            remove(dstPath.c_str());
            fclose(f);
            err = "extract failed on " + rel;
            return false;
        }
        outExtractedCount++;
    }

    fclose(f);
    return true;
}
