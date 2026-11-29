// Auto-tune: the pure parts (release parsing, signature check, search, judging,
// stress MIDI, trial settings). Nothing here touches the network or audio.

#include "configurator/tune/KimrashiFetch.h"

#include <cstdio>
#include <cstring>
#include <string>

using namespace svms::cfg::tune;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

std::string Hex(const std::array<uint8_t, 32>& bytes) {
    static const char* digits = "0123456789abcdef";
    std::string out;
    for (uint8_t b : bytes) {
        out += digits[b >> 4];
        out += digits[b & 15];
    }
    return out;
}

// Kimrashi's own updater fixture (src/update.rs tests).
const char* kReleaseFixture = R"({
    "url": "https://api.github.com/repos/LexonBlackzz/Kimrashi/releases/1",
    "tag_name": "v0.4.1", "draft": false, "prerelease": false,
    "html_url": "https://github.com/LexonBlackzz/Kimrashi/releases/tag/v0.4.1",
    "body": "Fixes.",
    "assets": [
      {"name": "notes.txt", "size": 10, "browser_download_url": "https://github.com/x/notes.txt", "digest": null},
      {"name": "kimrashi.exe", "size": 10870784,
       "browser_download_url": "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe",
       "digest": "sha256:b8457be768b857f19e34265d1f31f91a0d8b256d9d52a709cc1fd790d53bed59"},
      {"name": "kimrashi.exe.sig", "size": 129,
       "browser_download_url": "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe.sig",
       "digest": null}
    ]})";

const std::array<uint32_t, 3> kAnyVersion = {0u, 0u, 0u};

std::string Replace(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    if (at != std::string::npos) text.replace(at, from.size(), to);
    return text;
}

void ParseReleaseFixture() {
    std::string why;
    const auto asset = ParseKimrashiRelease(kReleaseFixture, &why, kAnyVersion);
    CHECK(asset.has_value());
    if (!asset) return;
    CHECK(asset->tag == "v0.4.1");
    CHECK(asset->version == (std::array<uint32_t, 3>{0u, 4u, 1u}));
    CHECK(asset->exeUrl == "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe");
    CHECK(asset->sigUrl == "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe.sig");
    CHECK(asset->size == 10870784u);
    CHECK(Hex(asset->sha256) == "b8457be768b857f19e34265d1f31f91a0d8b256d9d52a709cc1fd790d53bed59");
}

void ParseReleaseRejectsNonGithub() {
    std::string why;
    const std::string json = Replace(kReleaseFixture,
        "https://github.com/LexonBlackzz/Kimrashi/releases/download/v0.4.1/kimrashi.exe\"",
        "https://example.com/kimrashi.exe\"");
    CHECK(!ParseKimrashiRelease(json, &why, kAnyVersion).has_value());
    CHECK(!why.empty());
}

void ParseReleaseRejectsMissingSig() {
    std::string why;
    const std::string json = Replace(kReleaseFixture, "\"kimrashi.exe.sig\"", "\"other.sig\"");
    CHECK(!ParseKimrashiRelease(json, &why, kAnyVersion).has_value());
}

void ParseReleaseRejectsOldVersion() {
    std::string why;
    CHECK(!ParseKimrashiRelease(kReleaseFixture, &why, {0u, 7u, 1u}).has_value());
    CHECK(why.find("0.7.1") != std::string::npos);
}

void ParseReleaseRejectsPrerelease() {
    std::string why;
    const std::string json = Replace(kReleaseFixture, "\"prerelease\": false", "\"prerelease\": true");
    CHECK(!ParseKimrashiRelease(json, &why, kAnyVersion).has_value());
}

void ParseReleaseTwoPartTag() {
    std::string why;
    const std::string json = Replace(kReleaseFixture, "\"tag_name\": \"v0.4.1\"", "\"tag_name\": \"v0.7\"");
    const auto asset = ParseKimrashiRelease(json, &why, kAnyVersion);
    CHECK(asset.has_value());
    if (asset) CHECK(asset->version == (std::array<uint32_t, 3>{0u, 7u, 0u}));
}

// The published v0.7 release: its GitHub digest and its kimrashi.exe.sig.
const char* kV07Sha256 = "bb68bd3aaf57fe2eee7f2e8ddda26e280f7ba23cefb03f7da078adc05ae2314f";
const char* kV07Sig =
    "e6c36a59b19679f26866215d5558e0770177012127a67829500c794438a9134b"
    "5c9cdf45385a936df15ed41f3345d5ee464c45b858cf294a5f4d69e312979e0a\n";

std::array<uint8_t, 32> FromHex(const char* hex) {
    std::array<uint8_t, 32> out{};
    for (size_t i = 0; i < 32; ++i) {
        unsigned v = 0;
        std::sscanf(hex + 2 * i, "%2x", &v);
        out[i] = static_cast<uint8_t>(v);
    }
    return out;
}

void VerifySignatureKnownGood() {
    CHECK(VerifyKimrashiSignature({0u, 7u, 0u}, FromHex(kV07Sha256), kV07Sig));
}

void VerifySignatureTampered() {
    std::array<uint8_t, 32> sha = FromHex(kV07Sha256);
    sha[31] ^= 1u;
    CHECK(!VerifyKimrashiSignature({0u, 7u, 0u}, sha, kV07Sig));
    CHECK(!VerifyKimrashiSignature({0u, 7u, 1u}, FromHex(kV07Sha256), kV07Sig));
    CHECK(!VerifyKimrashiSignature({0u, 7u, 0u}, FromHex(kV07Sha256), "not hex"));
}

void Sha256Abc() {
    const char* abc = "abc";
    CHECK(Hex(Sha256(reinterpret_cast<const uint8_t*>(abc), 3)) ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}

} // namespace

int main() {
    ParseReleaseFixture();
    ParseReleaseRejectsNonGithub();
    ParseReleaseRejectsMissingSig();
    ParseReleaseRejectsOldVersion();
    ParseReleaseRejectsPrerelease();
    ParseReleaseTwoPartTag();
    VerifySignatureKnownGood();
    VerifySignatureTampered();
    Sha256Abc();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::printf("auto-tune tests passed\n");
    return 0;
}
