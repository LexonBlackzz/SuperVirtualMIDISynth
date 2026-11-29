#include "configurator/tune/KimrashiFetch.h"

#include <windows.h>
#include <bcrypt.h>
#include <shlobj.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include "monocypher-ed25519.h"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <vector>

namespace svms::cfg::tune {

namespace {

namespace fs = std::filesystem;

// Kimrashi's release key (its src/sig.rs PUBLIC_KEY).
constexpr uint8_t kReleaseKey[32] = {240, 206, 9,   148, 225, 158, 57,  74,  50,  161, 168,
                                     138, 25,  46,  211, 157, 124, 236, 145, 158, 201, 180,
                                     36,  241, 180, 20,  22,  102, 157, 156, 56,  138};
constexpr char kLatestReleaseUrl[] = "https://api.github.com/repos/LexonBlackzz/Kimrashi/releases/latest";
constexpr uint64_t kMaxExeBytes = 256ull << 20;   // Kimrashi's own updater limit
constexpr size_t kMaxTextBytes = 1u << 20;

bool StartsWith(const std::string& s, const char* prefix) {
    return s.rfind(prefix, 0) == 0;
}

std::string VersionText(const Version& v) {
    return std::to_string(v[0]) + "." + std::to_string(v[1]) + "." + std::to_string(v[2]);
}

// "v0.7" -> 0.7.0, "0.4.1" -> 0.4.1; anything else (suffixes, four parts) fails.
std::optional<Version> ParseTag(std::string tag) {
    if (!tag.empty() && (tag[0] == 'v' || tag[0] == 'V')) tag.erase(0, 1);
    Version out{};
    size_t part = 0, start = 0;
    while (true) {
        if (part == 3) return std::nullopt;
        const size_t dot = tag.find('.', start);
        const std::string piece = tag.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
        if (piece.empty() || piece.size() > 9 || piece.find_first_not_of("0123456789") != std::string::npos)
            return std::nullopt;
        out[part++] = static_cast<uint32_t>(std::stoul(piece));
        if (dot == std::string::npos) break;
        start = dot + 1;
    }
    return out;
}

template <size_t N>
bool Unhex(const std::string& text, std::array<uint8_t, N>& out) {
    size_t b = text.find_first_not_of(" \t\r\n");
    size_t e = text.find_last_not_of(" \t\r\n");
    if (b == std::string::npos || e - b + 1 != 2 * N) return false;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < N; ++i) {
        const int hi = nibble(text[b + 2 * i]), lo = nibble(text[b + 2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = static_cast<uint8_t>(hi * 16 + lo);
    }
    return true;
}

std::string Hex(const uint8_t* bytes, size_t n) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (size_t i = 0; i < n; ++i) {
        out += digits[bytes[i] >> 4];
        out += digits[bytes[i] & 15];
    }
    return out;
}

class Sha256Stream {
public:
    Sha256Stream() {
        if (BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
            BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0);
    }
    ~Sha256Stream() {
        if (hash_) BCryptDestroyHash(hash_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }
    void Add(const uint8_t* data, size_t size) {
        if (hash_) BCryptHashData(hash_, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0);
    }
    std::array<uint8_t, 32> Finish() {
        std::array<uint8_t, 32> out{};
        if (hash_) BCryptFinishHash(hash_, out.data(), 32, 0);
        return out;
    }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

// GitHub serves API replies from api.github.com and release assets through a
// redirect to its asset CDN; nothing else is accepted, before or after redirects.
bool AllowedHost(const std::wstring& host) {
    return host == L"github.com" || host == L"api.github.com" ||
           host == L"objects.githubusercontent.com" || host == L"release-assets.githubusercontent.com";
}

std::wstring Widen(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// GET `url` over HTTPS, handing each chunk to `sink` (false = stop). Fails on any
// status but 200, on a host outside AllowedHost (also after redirects), on cancel,
// or when more than `maxBytes` arrive.
template <typename Sink>
bool HttpGet(const std::string& url, uint64_t maxBytes, const std::atomic<bool>& cancel, Sink&& sink,
             std::string* why) {
    const std::wstring wide = Widen(url);
    URL_COMPONENTS parts = {sizeof(parts)};
    wchar_t host[256] = {}, path[2048] = {};
    parts.lpszHostName = host;
    parts.dwHostNameLength = 256;
    parts.lpszUrlPath = path;
    parts.dwUrlPathLength = 2048;
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS ||
        !AllowedHost(host)) {
        if (why) *why = "refused to download from " + url;
        return false;
    }
    HINTERNET session = WinHttpOpen(L"SuperVirtualMIDISynth-Configurator", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) {
        if (why) *why = "could not open an internet connection";
        return false;
    }
    WinHttpSetTimeouts(session, 10000, 10000, 15000, 30000);
    HINTERNET connect = WinHttpConnect(session, host, parts.nPort, 0);
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    const wchar_t* headers = L"Accept: application/vnd.github+json\r\n";
    bool ok = request && WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0,
                                            0, 0) &&
              WinHttpReceiveResponse(request, nullptr);
    DWORD status = 0u, size = sizeof(status);
    if (ok)
        ok = WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) &&
             status == 200u;
    if (ok) {
        // Where the redirects ended.
        wchar_t finalUrl[4096] = {};
        DWORD bytes = sizeof(finalUrl);
        URL_COMPONENTS fin = {sizeof(fin)};
        wchar_t finalHost[256] = {};
        fin.lpszHostName = finalHost;
        fin.dwHostNameLength = 256;
        ok = WinHttpQueryOption(request, WINHTTP_OPTION_URL, finalUrl, &bytes) &&
             WinHttpCrackUrl(finalUrl, 0, 0, &fin) && fin.nScheme == INTERNET_SCHEME_HTTPS &&
             AllowedHost(finalHost);
        if (!ok && why) *why = "the download was redirected somewhere unexpected";
    }
    uint64_t total = 0;
    std::vector<uint8_t> buffer(64u << 10);
    while (ok) {
        if (cancel.load()) {
            if (why) *why = "cancelled";
            ok = false;
            break;
        }
        DWORD read = 0u;
        if (!WinHttpReadData(request, buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            ok = false;
            break;
        }
        if (read == 0u) break;
        total += read;
        if (total > maxBytes) {
            if (why) *why = "the download was larger than expected";
            ok = false;
            break;
        }
        if (!sink(buffer.data(), static_cast<size_t>(read))) {
            ok = false;
            break;
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    if (!ok && why && why->empty())
        *why = status && status != 200u ? "GitHub returned HTTP " + std::to_string(status)
                                        : "could not download " + url;
    return ok;
}

bool HttpGetText(const std::string& url, const std::atomic<bool>& cancel, std::string& out, std::string* why) {
    out.clear();
    return HttpGet(url, kMaxTextBytes, cancel,
                   [&](const uint8_t* data, size_t n) {
                       out.append(reinterpret_cast<const char*>(data), n);
                       return true;
                   },
                   why);
}

} // namespace

std::optional<KimrashiAsset> ParseKimrashiRelease(const std::string& releaseJson, std::string* why,
                                                  const Version& minVersion) {
    auto fail = [&](const std::string& reason) -> std::optional<KimrashiAsset> {
        if (why) *why = reason;
        return std::nullopt;
    };
    const nlohmann::json r = nlohmann::json::parse(releaseJson, nullptr, false);
    if (r.is_discarded() || !r.is_object()) return fail("unexpected reply from GitHub");
    if (r.value("draft", false) || r.value("prerelease", false))
        return fail("the latest Kimrashi release is not a stable release");
    KimrashiAsset asset;
    asset.tag = r.value("tag_name", std::string());
    const std::optional<Version> version = ParseTag(asset.tag);
    if (!version) return fail("unreadable Kimrashi version \"" + asset.tag + "\"");
    asset.version = *version;
    if (asset.version < minVersion)
        return fail("Kimrashi " + VersionText(asset.version) + " is too old; the test needs " +
                    VersionText(minVersion) + " or newer");
    const nlohmann::json& assets = r.contains("assets") ? r["assets"] : nlohmann::json::array();
    if (!assets.is_array()) return fail("unexpected reply from GitHub");
    for (const nlohmann::json& a : assets) {
        const std::string name = a.value("name", std::string());
        if (name.size() < 4) continue;
        std::string lower = name;
        for (char& c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lower.compare(lower.size() - 4, 4, ".exe") != 0) continue;
        const std::string digest = a.contains("digest") && a["digest"].is_string() ? a["digest"].get<std::string>()
                                                                                 : std::string();
        if (!StartsWith(digest, "sha256:") || !Unhex(digest.substr(7), asset.sha256))
            return fail("the Kimrashi download has no SHA-256 digest");
        asset.exeUrl = a.value("browser_download_url", std::string());
        asset.size = a.value("size", uint64_t{0});
        for (const nlohmann::json& s : assets)
            if (s.value("name", std::string()) == name + ".sig")
                asset.sigUrl = s.value("browser_download_url", std::string());
        if (asset.sigUrl.empty()) return fail("the Kimrashi download has no signature");
        if (!StartsWith(asset.exeUrl, "https://github.com/") || !StartsWith(asset.sigUrl, "https://github.com/"))
            return fail("the Kimrashi download is not on github.com");
        if (asset.size == 0 || asset.size > kMaxExeBytes) return fail("the Kimrashi download has an odd size");
        return asset;
    }
    return fail("the latest Kimrashi release has no program to download");
}

bool VerifyKimrashiSignature(const Version& version, const std::array<uint8_t, 32>& sha256,
                             const std::string& sigHex) {
    std::array<uint8_t, 64> signature{};
    if (!Unhex(sigHex, signature)) return false;
    const std::string message = "kimrashi " + VersionText(version) + "\n" + Hex(sha256.data(), sha256.size());
    return crypto_ed25519_check(signature.data(), kReleaseKey, reinterpret_cast<const uint8_t*>(message.data()),
                                message.size()) == 0;
}

std::array<uint8_t, 32> Sha256(const uint8_t* data, size_t size) {
    Sha256Stream s;
    s.Add(data, size);
    return s.Finish();
}

std::wstring FetchKimrashi(const std::wstring& runDir, const std::atomic<bool>& cancel, std::string* why,
                           const Version& minVersion) {
    std::string text;
    if (!HttpGetText(kLatestReleaseUrl, cancel, text, why)) return {};
    const std::optional<KimrashiAsset> asset = ParseKimrashiRelease(text, why, minVersion);
    if (!asset) return {};
    std::string sig;
    if (!HttpGetText(asset->sigUrl, cancel, sig, why)) return {};

    const fs::path exe = fs::path(runDir) / L"kimrashi.exe";
    const fs::path part = fs::path(runDir) / L"kimrashi.exe.part";
    Sha256Stream hash;
    bool ok;
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        ok = out && HttpGet(asset->exeUrl, asset->size, cancel,
                            [&](const uint8_t* data, size_t n) {
                                hash.Add(data, n);
                                out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(n));
                                return static_cast<bool>(out);
                            },
                            why);
        ok = ok && out.flush();
    }
    std::error_code ec;
    if (ok && fs::file_size(part, ec) != asset->size) {
        if (why) *why = "the Kimrashi download is incomplete";
        ok = false;
    }
    if (ok && hash.Finish() != asset->sha256) {
        if (why) *why = "the Kimrashi download does not match its SHA-256 digest";
        ok = false;
    }
    if (ok && !VerifyKimrashiSignature(asset->version, asset->sha256, sig)) {
        if (why) *why = "the Kimrashi download is not signed with the Kimrashi release key";
        ok = false;
    }
    if (ok) {
        fs::rename(part, exe, ec);
        ok = !ec;
        if (!ok && why) *why = "could not save the Kimrashi download";
    }
    if (!ok) {
        fs::remove(part, ec);
        return {};
    }
    return exe.wstring();
}

std::wstring AutoTuneRoot() {
    PWSTR local = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &local)))
        out = (fs::path(local) / L"SuperVirtualMIDISynth" / L"autotune").wstring();
    CoTaskMemFree(local);
    return out;
}

std::wstring CreateRunDir() {
    const std::wstring root = AutoTuneRoot();
    if (root.empty()) return {};
    wchar_t name[64];
    std::swprintf(name, 64, L"run-%llu-%lu", static_cast<unsigned long long>(std::time(nullptr)),
                  static_cast<unsigned long>(GetCurrentProcessId()));
    const fs::path dir = fs::path(root) / name;
    std::error_code ec;
    fs::create_directories(dir, ec);
    return ec ? std::wstring() : dir.wstring();
}

void RemoveRunDir(const std::wstring& runDir) {
    if (runDir.empty()) return;
    std::error_code ec;
    // Only ever a run-* folder under our root.
    const fs::path dir(runDir);
    if (dir.parent_path() != fs::path(AutoTuneRoot()) || !StartsWith(dir.filename().string(), "run-")) return;
    fs::remove_all(dir, ec);
}

void RemoveStaleRunDirs() {
    const std::wstring root = AutoTuneRoot();
    std::error_code ec;
    if (root.empty() || !fs::is_directory(root, ec)) return;
    for (const fs::directory_entry& e : fs::directory_iterator(root, ec))
        if (e.is_directory(ec) && StartsWith(e.path().filename().string(), "run-")) RemoveRunDir(e.path().wstring());
}

} // namespace svms::cfg::tune
