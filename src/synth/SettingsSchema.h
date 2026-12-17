#ifndef SVMS_SYNTH_SETTINGSSCHEMA_H
#define SVMS_SYNTH_SETTINGSSCHEMA_H

// One table describing every setting, metric and action the engine offers:
// what the SVMS API serves as its schema, and what SVMS_Set uses to apply a
// live setting through the same command handlers the configurator drives.
// Keys are config.json paths ("reverb.mix").

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace svms {

struct RuntimeLinkCommandV2;
} // namespace svms
struct SVMS_TelemetryV3;
namespace svms {

enum class SettingType : uint8_t { Bool, Int, Float, Enum, String, List, Object };

enum CoreMask : uint8_t { kCoreV3 = 1, kCoreV4 = 2, kCoreBoth = 3 };

// Builds the commands that set `key` to `value` live. `base` arrives with the
// live mixing state filled in (for ApplyLiveConfig rows); `settings` is the
// whole settings document before the change, for rows whose command carries
// sibling keys or edits a list entry by entry.
using SettingEncoder = bool (*)(const char* key, const nlohmann::json& value,
                                const nlohmann::json& settings,
                                const RuntimeLinkCommandV2& base,
                                std::vector<RuntimeLinkCommandV2>& out);

struct SettingRow {
    const char* key;
    const char* label;
    const char* description;
    const char* group;
    const char* unit;          // "" when none
    SettingType type;
    double min, max;           // Int/Float only
    const char* options;       // Enum: "value=Label|value=Label"
    uint8_t cores;             // CoreMask
    const char* since;         // SVMS version that introduced the key
    SettingEncoder encode;     // nullptr = applies at the next restart
};

// A metric is read from the engine's telemetry record, so its number is the
// one the older telemetry calls report.
struct MetricRow {
    const char* id;
    const char* label;
    const char* unit;
    uint8_t cores;
    const char* since;
    double (*read)(const SVMS_TelemetryV3& t);
    bool offline;              // offline sessions fill it too
};

struct ActionRow {
    const char* name;
    const char* label;
    const char* description;
    const char* args;          // JSON shape as text, "" = no arguments
    const char* since;
};

const SettingRow* AllSettings(size_t* count);
const MetricRow* AllMetrics(size_t* count);
const ActionRow* AllActions(size_t* count);
const SettingRow* FindSettingRow(const std::string& key);
const MetricRow* FindMetricRow(const std::string& id);
const ActionRow* FindActionRow(const std::string& name);

// Whether `value` has the row's type and lies in its range or options.
bool SettingValueFits(const SettingRow& row, const nlohmann::json& value);

// {"version", "settings":[...], "metrics":[...], "actions":[...]}; rows newer
// than maxVersion ("0.14.0") are left out, nullptr/"" keeps everything.
std::string SchemaJson(const char* maxVersion);

// Semantic version compare of "a.b.c" strings: <0, 0, >0.
int CompareVersions(const char* a, const char* b);

// Reads the value at a dotted key in a nested document; null when absent.
nlohmann::json ValueAtKey(const nlohmann::json& document, const std::string& key);
// Writes `value` at a dotted key, creating objects on the way.
void SetValueAtKey(nlohmann::json& document, const std::string& key,
                   const nlohmann::json& value);

} // namespace svms

#endif
