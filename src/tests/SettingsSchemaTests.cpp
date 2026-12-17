// The settings schema against the configuration it describes: every key in
// config.json has a row, every row's default and range agree with the
// reader, and every live row builds its commands from its own default.

#include "driver/RuntimeLinkProtocol.h"
#include "synth/Config.h"
#include "synth/SettingsSchema.h"

#include <nlohmann/json.hpp>

#include <cstdio>
#include <set>
#include <string>
#include <vector>

namespace {

using json = nlohmann::json;
int g_failures = 0;

void Fail(const std::string& what) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++g_failures;
}

void CollectLeaves(const json& node, const std::string& prefix,
                   std::vector<std::string>& out) {
    for (auto it = node.begin(); it != node.end(); ++it) {
        const std::string key = prefix.empty() ? it.key() : prefix + "." + it.key();
        // A row for an object covers everything under it.
        if (it->is_object() && !svms::FindSettingRow(key)) CollectLeaves(*it, key, out);
        else out.push_back(key);
    }
}

void SchemaCoversEveryConfigKey(const json& defaults) {
    std::vector<std::string> leaves;
    CollectLeaves(defaults, "", leaves);
    std::set<std::string> seen;
    for (const std::string& key : leaves) {
        if (key == "schema_version") continue;
        seen.insert(key);
        if (!svms::FindSettingRow(key)) Fail("no schema row for " + key);
    }
    size_t count = 0;
    const svms::SettingRow* rows = svms::AllSettings(&count);
    for (size_t i = 0; i < count; ++i)
        if (!seen.count(rows[i].key)) Fail(std::string("row without a config key: ") + rows[i].key);
}

void SchemaRowsAreSane(const json& defaults) {
    size_t count = 0;
    const svms::SettingRow* rows = svms::AllSettings(&count);
    std::set<std::string> keys;
    for (size_t i = 0; i < count; ++i) {
        const svms::SettingRow& row = rows[i];
        const std::string key = row.key;
        if (!keys.insert(key).second) Fail("duplicate row " + key);
        if (!*row.label || !*row.group || !*row.description) Fail("unlabelled row " + key);
        if (row.cores == 0) Fail("row for no core " + key);
        if (svms::CompareVersions(row.since, "0.13.0") < 0) Fail("bad since on " + key);
        const json def = svms::ValueAtKey(defaults, key);
        if (row.type == svms::SettingType::Int || row.type == svms::SettingType::Float) {
            if (!def.is_number() || row.min > row.max ||
                def.get<double>() < row.min || def.get<double>() > row.max)
                Fail("default outside the range of " + key);
        }
        if (row.type == svms::SettingType::Bool && !def.is_boolean())
            Fail("bool row with a non-bool default " + key);
        if (row.type == svms::SettingType::Enum) {
            const std::string options = std::string("|") + row.options + "|";
            const std::string value = def.is_string() ? def.get<std::string>() : def.dump();
            if (options.find("|" + value + "=") == std::string::npos)
                Fail("default not among the options of " + key);
        }
        // Each live row builds its commands from its own default.
        if (row.encode) {
            svms::RuntimeLinkCommandV2 base{};
            std::vector<svms::RuntimeLinkCommandV2> commands;
            // An empty list over an empty list changes nothing: no commands.
            const bool mayBeEmpty = row.type == svms::SettingType::List && def.empty();
            if (!row.encode(row.key, def, defaults, base, commands) ||
                (commands.empty() && !mayBeEmpty))
                Fail("live row cannot encode its default " + key);
        }
    }
}

void SchemaJsonFiltersByVersion() {
    const json all = json::parse(svms::SchemaJson(nullptr));
    const json none = json::parse(svms::SchemaJson("0.1.0"));
    size_t count = 0;
    svms::AllSettings(&count);
    if (all["settings"].size() != count) Fail("schema JSON misses settings");
    if (!none["settings"].empty()) Fail("version filter keeps settings");
    if (svms::CompareVersions("0.13.0", "0.13.1") >= 0 ||
        svms::CompareVersions("0.14.0", "0.13.9") <= 0 ||
        svms::CompareVersions("1.0.0", "1.0.0") != 0)
        Fail("version compare");
}

} // namespace

int main() {
    const json defaults = json::parse(svms::MakeConfigJsonText(svms::EngineConfig::Default()));
    SchemaCoversEveryConfigKey(defaults);
    SchemaRowsAreSane(defaults);
    SchemaJsonFiltersByVersion();
    if (g_failures) {
        std::fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    std::puts("settings schema: all checks passed");
    return 0;
}
