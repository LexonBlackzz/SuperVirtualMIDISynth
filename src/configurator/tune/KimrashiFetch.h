#ifndef SVMS_CONFIGURATOR_TUNE_KIMRASHIFETCH_H
#define SVMS_CONFIGURATOR_TUNE_KIMRASHIFETCH_H

// The auto-tune player: Kimrashi's latest GitHub release, checked the way
// Kimrashi's own updater checks it (GitHub URLs only, the asset's SHA-256
// digest, and an ed25519 signature over "kimrashi X.Y.Z\n<sha256 hex>" made
// with the Kimrashi release key).

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace svms::cfg::tune {

using Version = std::array<uint32_t, 3>;

// The first release whose headless mode has --loop-for, --json and --parent-pid.
constexpr Version kKimrashiMinVersion = {0u, 7u, 1u};

struct KimrashiAsset {
    std::string tag;
    Version version{};
    std::string exeUrl;
    std::string sigUrl;
    uint64_t size = 0u;
    std::array<uint8_t, 32> sha256{};
};

// Reads a GitHub "latest release" reply. Empty with `why` set when the release
// is a draft or prerelease, older than `minVersion`, or has no .exe asset with
// a sha256 digest and a matching .sig on https://github.com/.
std::optional<KimrashiAsset> ParseKimrashiRelease(const std::string& releaseJson, std::string* why,
                                                  const Version& minVersion = kKimrashiMinVersion);

// `sigHex` is the .sig file's text: 128 hex characters, surrounding whitespace allowed.
bool VerifyKimrashiSignature(const Version& version, const std::array<uint8_t, 32>& sha256,
                             const std::string& sigHex);

std::array<uint8_t, 32> Sha256(const uint8_t* data, size_t size);

// Downloads the latest release into <runDir>\kimrashi.exe and checks it. Returns
// the exe path, or empty with `why` set (nothing is left behind on failure).
std::wstring FetchKimrashi(const std::wstring& runDir, const std::atomic<bool>& cancel, std::string* why,
                           const Version& minVersion = kKimrashiMinVersion);

// %LOCALAPPDATA%\SuperVirtualMIDISynth\autotune
std::wstring AutoTuneRoot();
// A fresh run-<timestamp> folder under AutoTuneRoot(); empty on failure.
std::wstring CreateRunDir();
void RemoveRunDir(const std::wstring& runDir);
// Every run-* folder a crashed run left behind.
void RemoveStaleRunDirs();

} // namespace svms::cfg::tune

#endif
