#include "configurator/Theme.h"
#include "imgui.h"

#include "configurator/PlatformUtil.h"
#ifndef _WIN32
#include <limits.h>
#include <unistd.h>
#endif

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <fstream>
#include <string>

namespace svms::cfg {
namespace {

enum class ThemeSource {
    BuiltIn,
    AppData,
    Portable,
};

ThemeSettings g_theme{};
ThemeSource g_source = ThemeSource::BuiltIn;
std::wstring g_sourcePath;
bool g_loaded = false;
bool g_dirty = false;
UiFonts g_fonts;

ImVec4 Mix(const ImVec4& a, const ImVec4& b, float t) {
    t = (std::max)(0.0f, (std::min)(1.0f, t));
    return ImVec4(a.x + (b.x - a.x) * t,
                  a.y + (b.y - a.y) * t,
                  a.z + (b.z - a.z) * t,
                  a.w + (b.w - a.w) * t);
}

ImVec4 HslToColor(float h, float s, float l) {
    h = std::fmod(h, 1.0f);
    if (h < 0.0f) h += 1.0f;
    const float c = (1.0f - std::fabs(2.0f * l - 1.0f)) * s;
    const float x = c * (1.0f - std::fabs(std::fmod(h * 6.0f, 2.0f) - 1.0f));
    const float m = l - c * 0.5f;
    float r = 0.0f, g = 0.0f, b = 0.0f;
    const int sector = static_cast<int>(h * 6.0f);
    switch (sector) {
        case 0: r = c; g = x; break;
        case 1: r = x; g = c; break;
        case 2: g = c; b = x; break;
        case 3: g = x; b = c; break;
        case 4: r = x; b = c; break;
        default: r = c; b = x; break;
    }
    return ImVec4(r + m, g + m, b + m, 1.0f);
}

ImFont* g_monoFont = nullptr;

ImVec4 Alpha(const ImVec4& c, float a) {
    return ImVec4(c.x, c.y, c.z, a);
}

fs::path PortableThemePathImpl() {
#ifdef _WIN32
    wchar_t exePath[32768] = {};
    const DWORD len = GetModuleFileNameW(nullptr, exePath,
                                         static_cast<DWORD>(std::size(exePath)));
    if (len == 0 || len >= std::size(exePath)) {
        return fs::path(L"configurator_theme.json");
    }
    return fs::path(exePath).parent_path() / L"configurator_theme.json";
#else
    char exePath[PATH_MAX] = {};
    const ssize_t len = readlink("/proc/self/exe", exePath, sizeof(exePath) - 1);
    if (len <= 0) return fs::path("configurator_theme.json");
    return fs::path(std::string(exePath, static_cast<size_t>(len))).parent_path() /
           "configurator_theme.json";
#endif
}

fs::path AppDataThemePathImpl() {
#ifdef _WIN32
    wchar_t appData[32768] = {};
    const DWORD len = GetEnvironmentVariableW(
        L"APPDATA", appData, static_cast<DWORD>(std::size(appData)));
    if (len == 0 || len >= std::size(appData)) return {};
    return fs::path(appData) / L"SuperVirtualMIDISynth" / L"configurator_theme.json";
#else
    std::string base;
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME")) base = xdg;
    else if (const char* home = std::getenv("HOME")) base = std::string(home) + "/.config";
    if (base.empty()) return {};
    return fs::path(base) / "SuperVirtualMIDISynth" / "configurator_theme.json";
#endif
}

int HexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool ParseHexByte(const std::string& s, size_t pos, unsigned& out) {
    if (pos + 1 >= s.size()) return false;
    const int hi = HexNibble(s[pos]);
    const int lo = HexNibble(s[pos + 1]);
    if (hi < 0 || lo < 0) return false;
    out = static_cast<unsigned>((hi << 4) | lo);
    return true;
}

bool ParseColor(const nlohmann::json& value, ImVec4& out) {
    if (value.is_string()) {
        const std::string s = value.get<std::string>();
        if ((s.size() != 7 && s.size() != 9) || s[0] != '#') return false;
        unsigned r = 0, g = 0, b = 0, a = 255;
        if (!ParseHexByte(s, 1, r) || !ParseHexByte(s, 3, g) ||
            !ParseHexByte(s, 5, b)) return false;
        if (s.size() == 9 && !ParseHexByte(s, 7, a)) return false;
        out = ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
        return true;
    }

    if (value.is_array() && (value.size() == 3 || value.size() == 4)) {
        try {
            out.x = value.at(0).get<float>();
            out.y = value.at(1).get<float>();
            out.z = value.at(2).get<float>();
            out.w = value.size() == 4 ? value.at(3).get<float>() : 1.0f;
            out.x = (std::max)(0.0f, (std::min)(1.0f, out.x));
            out.y = (std::max)(0.0f, (std::min)(1.0f, out.y));
            out.z = (std::max)(0.0f, (std::min)(1.0f, out.z));
            out.w = (std::max)(0.0f, (std::min)(1.0f, out.w));
            return true;
        } catch (...) {
            return false;
        }
    }
    return false;
}

std::string ColorToHex(const ImVec4& c) {
    auto byte = [](float v) -> unsigned {
        v = (std::max)(0.0f, (std::min)(1.0f, v));
        return static_cast<unsigned>(std::lround(v * 255.0f));
    };
    char buf[16] = {};
    const unsigned a = byte(c.w);
    if (a == 255u) {
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X",
                      byte(c.x), byte(c.y), byte(c.z));
    } else {
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X%02X",
                      byte(c.x), byte(c.y), byte(c.z), a);
    }
    return std::string(buf);
}

void ReadColor(const nlohmann::json& root, const char* key, ImVec4& value) {
    const auto it = root.find(key);
    if (it != root.end()) {
        ImVec4 parsed = value;
        if (ParseColor(*it, parsed)) value = parsed;
    }
}

bool LoadThemeFile(const fs::path& path,
                   ThemeSettings& out,
                   std::string* error,
                   bool* forcedModern = nullptr) {
    try {
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            if (error) *error = "Could not open theme file.";
            return false;
        }
        nlohmann::json root;
        in >> root;
        if (!root.is_object()) {
            if (error) *error = "Theme JSON root must be an object.";
            return false;
        }

        ThemeSettings t = BuiltInTheme();
        ReadColor(root, "accent", t.accent);
        ReadColor(root, "background", t.background);
        ReadColor(root, "sidebar", t.sidebar);
        ReadColor(root, "panel", t.panel);
        ReadColor(root, "control", t.control);
        ReadColor(root, "text", t.text);
        ReadColor(root, "mutedText", t.mutedText);
        ReadColor(root, "warning", t.warning);
        ReadColor(root, "error", t.error);
        ReadColor(root, "success", t.success);

        if (root.contains("colorStrength") && root["colorStrength"].is_number())
            t.colorStrength = root["colorStrength"].get<float>();
        if (root.contains("cornerRadius") && root["cornerRadius"].is_number())
            t.cornerRadius = root["cornerRadius"].get<float>();
        if (root.contains("density") && root["density"].is_number())
            t.density = root["density"].get<float>();
        if (root.contains("style") && root["style"].is_number_integer())
            t.style = (std::max)(0, (std::min)(1, root["style"].get<int>()));
        if (root.contains("motion") && root["motion"].is_number_integer())
            t.motion = (std::max)(0, (std::min)(2, root["motion"].get<int>()));
        if (root.contains("ui_scale") && root["ui_scale"].is_number())
            t.uiScale = (std::max)(0.75f, (std::min)(1.75f, root["ui_scale"].get<float>()));
        if (root.contains("fire") && root["fire"].is_boolean())
            t.fire = root["fire"].get<bool>();
        if (root.contains("tour_at_start") && root["tour_at_start"].is_boolean())
            t.tourAtStart = root["tour_at_start"].get<bool>();
        if (root.contains("logo_view") && root["logo_view"].is_number_integer())
            t.logoView = (std::max)(0, (std::min)(2, root["logo_view"].get<int>()));
        if (root.contains("custom_accent")) {
            ImVec4 parsed = t.customAccent;
            if (ParseColor(root["custom_accent"], parsed)) {
                t.customAccent = parsed;
                t.hasCustomAccent = true;
            }
        }
        // Style 1 used to be Refined ("Boring"); it now means Modern. Files
        // from before 0.11 land on Modern once, whatever they said.
        const int uiVersion = root.contains("ui_version") && root["ui_version"].is_number_integer()
            ? root["ui_version"].get<int>() : 0;
        if (uiVersion < kThemeUiVersion) {
            t.style = kStyleModern;
            if (forcedModern) *forcedModern = true;
        }

        t.colorStrength = (std::max)(0.0f, (std::min)(1.0f, t.colorStrength));
        t.cornerRadius = (std::max)(0.0f, (std::min)(12.0f, t.cornerRadius));
        t.density = (std::max)(0.75f, (std::min)(1.35f, t.density));
        // Modern's surfaces are fixed design tokens; only the accent is kept.
        if (t.style == kStyleModern) ApplyModernPalette(t, t.accent);
        out = t;
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

nlohmann::json ThemeToJson(const ThemeSettings& t) {
    return {
        {"schema", 1},
        {"ui_version", kThemeUiVersion},
        {"accent", ColorToHex(t.accent)},
        {"background", ColorToHex(t.background)},
        {"sidebar", ColorToHex(t.sidebar)},
        {"panel", ColorToHex(t.panel)},
        {"control", ColorToHex(t.control)},
        {"text", ColorToHex(t.text)},
        {"mutedText", ColorToHex(t.mutedText)},
        {"warning", ColorToHex(t.warning)},
        {"error", ColorToHex(t.error)},
        {"success", ColorToHex(t.success)},
        {"colorStrength", t.colorStrength},
        {"cornerRadius", t.cornerRadius},
        {"density", t.density},
        {"style", t.style},
        {"motion", t.motion},
        {"ui_scale", t.uiScale},
        {"fire", t.fire},
        {"tour_at_start", t.tourAtStart},
        {"logo_view", t.logoView},
        {"custom_accent", t.hasCustomAccent ? ColorToHex(t.customAccent) : std::string()},
    };
}

bool WriteThemeFile(const fs::path& path,
                    const ThemeSettings& theme,
                    std::string* error) {
    try {
        if (!path.parent_path().empty())
            fs::create_directories(path.parent_path());

        const fs::path temp = path.wstring() + L".tmp";
        {
            std::ofstream out(temp, std::ios::binary | std::ios::trunc);
            if (!out) {
                if (error) *error = "Could not create theme file.";
                return false;
            }
            out << ThemeToJson(theme).dump(2) << '\n';
            if (!out.good()) {
                if (error) *error = "Could not finish writing theme file.";
                return false;
            }
        }

        if (!util::ReplaceFile(temp, path)) {
            std::error_code ec;
            fs::remove(temp, ec);
            if (error) *error = "Could not replace the saved theme file.";
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        if (error) *error = e.what();
        return false;
    }
}

void EnsureThemeLoaded(std::string* error = nullptr) {
    if (g_loaded) return;

    g_theme = BuiltInTheme();
    g_source = ThemeSource::BuiltIn;
    g_sourcePath.clear();
    g_dirty = false;

    const auto portable = PortableThemePathImpl();
    const auto appData = AppDataThemePathImpl();
    std::error_code ec;
    std::string localError;

    bool forced = false;
    if (!portable.empty() && fs::exists(portable, ec)) {
        ThemeSettings loaded;
        if (LoadThemeFile(portable, loaded, &localError, &forced)) {
            g_theme = loaded;
            g_source = ThemeSource::Portable;
            g_sourcePath = portable.wstring();
            g_loaded = true;
            if (forced) WriteThemeFile(portable, g_theme, nullptr);
            return;
        }
    }

    ec.clear();
    if (!appData.empty() && fs::exists(appData, ec)) {
        ThemeSettings loaded;
        std::string appError;
        if (LoadThemeFile(appData, loaded, &appError, &forced)) {
            g_theme = loaded;
            g_source = ThemeSource::AppData;
            g_sourcePath = appData.wstring();
            g_loaded = true;
            if (forced) WriteThemeFile(appData, g_theme, nullptr);
            return;
        }
        if (error) *error = appError;
    } else if (error && !localError.empty()) {
        *error = localError;
    }

    g_loaded = true;
}

void ApplyBaseColors() {
    auto& s = ImGui::GetStyle();
    const ThemeSettings& t = g_theme;
    const float d = t.density;

    s.WindowRounding = t.cornerRadius;
    s.ChildRounding = t.cornerRadius;
    s.FrameRounding = (std::min)(t.cornerRadius, 6.0f);
    s.GrabRounding = (std::min)(t.cornerRadius, 6.0f);
    s.PopupRounding = t.cornerRadius;
    s.ScrollbarRounding = t.cornerRadius;
    s.TabRounding = (std::min)(t.cornerRadius, 6.0f);
    s.FramePadding = ImVec2(8.0f * d, 4.0f * d);
    s.ItemSpacing = ImVec2(8.0f * d, 6.0f * d);
    s.ItemInnerSpacing = ImVec2(6.0f * d, 4.0f * d);
    s.WindowPadding = ImVec2(12.0f * d, 12.0f * d);
    s.ScrollbarSize = 14.0f * d;
    s.GrabMinSize = 8.0f * d;
    s.WindowBorderSize = 0.0f;
    s.ChildBorderSize = 0.0f;
    s.PopupBorderSize = 1.0f;
    s.FrameBorderSize = 1.0f;
    s.Alpha = 1.0f;

    ImVec4* colors = s.Colors;
    const ImVec4 border = Mix(t.panel, t.text, 0.11f);
    const ImVec4 controlHover = Mix(t.control, t.accent, 0.14f);
    const ImVec4 controlActive = Mix(t.control, t.accent, 0.25f);
    const ImVec4 accentHover = Mix(t.accent, t.text, 0.12f);
    const ImVec4 disabled = Mix(t.mutedText, t.background, 0.38f);

    colors[ImGuiCol_Text]                  = t.text;
    colors[ImGuiCol_TextDisabled]          = disabled;
    colors[ImGuiCol_WindowBg]              = t.background;
    colors[ImGuiCol_ChildBg]               = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_PopupBg]               = Alpha(Mix(t.background, t.panel, 0.55f), 0.98f);
    colors[ImGuiCol_Border]                = border;
    colors[ImGuiCol_BorderShadow]          = ImVec4(0, 0, 0, 0);
    const bool modern = t.style == kStyleModern;
    if (modern) {
        s.FrameRounding = 10.0f;
        s.GrabRounding = 9.0f;
        s.ChildRounding = 14.0f;
        s.PopupRounding = 12.0f;
        s.ScrollbarRounding = 5.0f;
        s.ScrollbarSize = 10.0f;
        s.FramePadding = ImVec2(14.0f, 9.0f);
        s.ItemSpacing = ImVec2(10.0f, 8.0f);
        s.WindowPadding = ImVec2(14.0f, 14.0f);
    }
    // Rack: inset "display" look for text fields, combos and sliders.
    // Modern: the card2 surface.
    const ImVec4 lcd = modern ? t.control : Mix(t.background, ImVec4(0, 0, 0, 1), 0.45f);
    colors[ImGuiCol_FrameBg]               = lcd;
    colors[ImGuiCol_FrameBgHovered]        = Mix(lcd, t.accent, 0.12f);
    colors[ImGuiCol_FrameBgActive]         = Mix(lcd, t.accent, 0.20f);
    colors[ImGuiCol_TitleBg]               = Mix(t.background, t.sidebar, 0.35f);
    colors[ImGuiCol_TitleBgActive]         = Mix(t.background, t.sidebar, 0.35f);
    colors[ImGuiCol_TitleBgCollapsed]      = Alpha(Mix(t.background, t.sidebar, 0.35f), 0.55f);
    colors[ImGuiCol_MenuBarBg]             = t.sidebar;
    colors[ImGuiCol_ScrollbarBg]           = Alpha(t.background, 0.65f);
    colors[ImGuiCol_ScrollbarGrab]         = Mix(t.control, t.text, 0.13f);
    colors[ImGuiCol_ScrollbarGrabHovered]  = Mix(t.control, t.text, 0.23f);
    colors[ImGuiCol_ScrollbarGrabActive]   = Mix(t.control, t.text, 0.32f);
    colors[ImGuiCol_CheckMark]             = t.accent;
    colors[ImGuiCol_SliderGrab]            = Alpha(t.accent, 0.82f);
    colors[ImGuiCol_SliderGrabActive]      = accentHover;
    colors[ImGuiCol_Button]                = t.control;
    colors[ImGuiCol_ButtonHovered]         = Mix(t.control, t.accent, 0.27f);
    colors[ImGuiCol_ButtonActive]          = Mix(t.control, t.accent, 0.40f);
    colors[ImGuiCol_Header]                = controlHover;
    colors[ImGuiCol_HeaderHovered]         = Mix(t.control, t.accent, 0.27f);
    colors[ImGuiCol_HeaderActive]          = Mix(t.control, t.accent, 0.40f);
    colors[ImGuiCol_Separator]             = border;
    colors[ImGuiCol_SeparatorHovered]      = Alpha(t.accent, 0.55f);
    colors[ImGuiCol_SeparatorActive]       = Alpha(t.accent, 0.85f);
    colors[ImGuiCol_ResizeGrip]            = Alpha(t.accent, 0.25f);
    colors[ImGuiCol_ResizeGripHovered]     = Alpha(t.accent, 0.67f);
    colors[ImGuiCol_ResizeGripActive]      = Alpha(t.accent, 0.95f);
    colors[ImGuiCol_Tab]                   = Mix(t.background, t.control, 0.48f);
    colors[ImGuiCol_TabHovered]            = Mix(t.control, t.accent, 0.27f);
    colors[ImGuiCol_TabActive]             = controlHover;
    colors[ImGuiCol_TabUnfocused]          = Mix(t.background, t.control, 0.48f);
    colors[ImGuiCol_TabUnfocusedActive]    = t.control;
    colors[ImGuiCol_TableHeaderBg]         = t.control;
    colors[ImGuiCol_TableBorderStrong]     = border;
    colors[ImGuiCol_TableBorderLight]      = Mix(t.panel, t.text, 0.08f);
    colors[ImGuiCol_TableRowBg]            = ImVec4(0, 0, 0, 0);
    colors[ImGuiCol_TableRowBgAlt]         = Alpha(t.text, 0.025f);
    colors[ImGuiCol_TextSelectedBg]        = Alpha(t.accent, 0.35f);
    colors[ImGuiCol_DragDropTarget]        = Alpha(t.accent, 0.90f);
    colors[ImGuiCol_NavHighlight]          = t.accent;
    colors[ImGuiCol_NavWindowingHighlight] = Alpha(t.text, 0.70f);
    colors[ImGuiCol_NavWindowingDimBg]     = Alpha(t.text, 0.20f);
    colors[ImGuiCol_ModalWindowDimBg]      = Alpha(t.background, 0.70f);
    if (modern) {
        const ImVec4 line2(0x3A / 255.0f, 0x3A / 255.0f, 0x44 / 255.0f, 1.0f);
        const ImVec4 card3(0x2A / 255.0f, 0x2A / 255.0f, 0x33 / 255.0f, 1.0f);
        colors[ImGuiCol_Border]               = line2;
        colors[ImGuiCol_PopupBg]              = t.control;
        colors[ImGuiCol_FrameBgHovered]       = Mix(t.control, card3, 0.7f);
        colors[ImGuiCol_FrameBgActive]        = card3;
        colors[ImGuiCol_Button]               = t.control;
        colors[ImGuiCol_ButtonHovered]        = card3;
        colors[ImGuiCol_ButtonActive]         = Mix(card3, t.accent, 0.18f);
        colors[ImGuiCol_Header]               = Alpha(t.accent, 0.16f);
        colors[ImGuiCol_HeaderHovered]        = Alpha(t.accent, 0.22f);
        colors[ImGuiCol_HeaderActive]         = Alpha(t.accent, 0.30f);
        colors[ImGuiCol_ScrollbarBg]          = ImVec4(0, 0, 0, 0);
        colors[ImGuiCol_ScrollbarGrab]        = card3;
        colors[ImGuiCol_ScrollbarGrabHovered] = line2;
        colors[ImGuiCol_ScrollbarGrabActive]  = Mix(line2, t.text, 0.2f);
        colors[ImGuiCol_SliderGrab]           = t.accent;
    }
}

} // namespace

void ApplyRackPalette(ThemeSettings& t, const ImVec4& accent, float strength) {
    strength = (std::max)(0.0f, (std::min)(1.0f, strength));
    float h = 0.0f, s = 0.0f, v = 0.0f;
    ImGui::ColorConvertRGBtoHSV(accent.x, accent.y, accent.z, h, s, v);
    // Near-grey picks (the "Mono" look) tint nothing: the lamp stays coloured
    // but the chassis stays neutral graphite.
    const float chroma = s < 0.10f ? 0.0f : 1.0f;
    const float k = strength * chroma;

    t.accent     = ImVec4(accent.x, accent.y, accent.z, 1.0f);
    t.background = HslToColor(h, 0.18f * k, 0.090f);   // chassis
    t.sidebar    = HslToColor(h, 0.15f * k, 0.115f);   // nav strip
    t.panel      = HslToColor(h, 0.16f * k, 0.135f);   // rack panels
    t.control    = HslToColor(h, 0.14f * k, 0.185f);   // key faces
    t.text       = HslToColor(h, 0.20f * k, 0.91f);
    t.mutedText  = HslToColor(h, 0.10f * k, 0.58f);

    // Semantic colours never follow the accent.
    t.warning = ImVec4(0.95f, 0.72f, 0.25f, 1.0f);
    t.error   = ImVec4(1.00f, 0.36f, 0.29f, 1.0f);
    t.success = ImVec4(0.44f, 0.86f, 0.55f, 1.0f);
}

void ApplyModernPalette(ThemeSettings& t, const ImVec4& accent) {
    auto hex = [](unsigned rgb) {
        return ImVec4(((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f,
                      (rgb & 0xFF) / 255.0f, 1.0f);
    };
    t.accent     = ImVec4(accent.x, accent.y, accent.z, 1.0f);
    t.background = hex(0x0E0E11);
    t.sidebar    = hex(0x131317);
    t.panel      = hex(0x19191E);   // card
    t.control    = hex(0x222229);   // card2
    t.text       = hex(0xECECF1);
    t.mutedText  = hex(0xA3A3B0);
    t.warning    = hex(0xFFB23E);
    t.error      = hex(0xF58E99);
    t.success    = hex(0x5BD69A);
    t.cornerRadius = 10.0f;
}

void RebuildPalette(ThemeSettings& t) {
    if (t.style == kStyleModern) ApplyModernPalette(t, t.accent);
    else ApplyRackPalette(t, t.accent, t.colorStrength);
}

bool IsModernStyle() { return GetThemeSettings().style == kStyleModern; }
UiFonts& Fonts() { return g_fonts; }

ThemeSettings BuiltInTheme() {
    ThemeSettings t;
    t.colorStrength = 0.65f;
    t.cornerRadius = 5.0f;
    t.density = 1.0f;
    t.style = kStyleModern;
    ApplyModernPalette(t, ImVec4(1.00f, 0.698f, 0.243f, 1.0f));
    return t;
}

const ThemeSettings& GetThemeSettings() {
    EnsureThemeLoaded();
    return g_theme;
}

ThemeSettings& EditThemeSettings() {
    EnsureThemeLoaded();
    return g_theme;
}

void ApplyTheme() {
    EnsureThemeLoaded();
    ApplyBaseColors();
}

void MarkThemeDirty() {
    EnsureThemeLoaded();
    g_dirty = true;
}

bool IsThemeDirty() {
    EnsureThemeLoaded();
    return g_dirty;
}

const char* GetThemeSourceName() {
    EnsureThemeLoaded();
    switch (g_source) {
        case ThemeSource::Portable: return "Portable override";
        case ThemeSource::AppData:  return "AppData";
        default:                    return "Built-in";
    }
}

std::wstring GetThemeSourcePath() {
    EnsureThemeLoaded();
    return g_sourcePath;
}

std::wstring GetAppDataThemePath() {
    return AppDataThemePathImpl().wstring();
}

std::wstring GetPortableThemePath() {
    return PortableThemePathImpl().wstring();
}

bool SaveTheme(ThemeStorage storage, std::string* error) {
    EnsureThemeLoaded();
    const auto path = storage == ThemeStorage::Portable
        ? PortableThemePathImpl() : AppDataThemePathImpl();
    if (path.empty()) {
        if (error) *error = "Theme path is unavailable.";
        return false;
    }
    if (!WriteThemeFile(path, g_theme, error)) return false;

    g_source = storage == ThemeStorage::Portable
        ? ThemeSource::Portable : ThemeSource::AppData;
    g_sourcePath = path.wstring();
    g_dirty = false;
    return true;
}

void ResetThemePreview() {
    EnsureThemeLoaded();
    g_theme = BuiltInTheme();
    g_dirty = true;
    ApplyBaseColors();
}

bool ReloadThemeFromDisk(std::string* error) {
    g_loaded = false;
    EnsureThemeLoaded(error);
    ApplyBaseColors();
    return error == nullptr || error->empty();
}

void PushEffectPageStyle() {
    EnsureThemeLoaded();
    const ThemeSettings& t = g_theme;
    const ImVec4 effectBg = Mix(t.background, t.panel, 0.24f);
    const ImVec4 frame = Mix(t.control, t.background, 0.16f);

    ImGui::PushStyleColor(ImGuiCol_WindowBg, effectBg);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, frame);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, Mix(frame, t.accent, 0.13f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, Mix(frame, t.accent, 0.22f));
    ImGui::PushStyleColor(ImGuiCol_Button, Mix(t.control, t.background, 0.10f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, Mix(t.control, t.accent, 0.20f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, Mix(t.control, t.accent, 0.34f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrab, Alpha(t.accent, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, Mix(t.accent, t.text, 0.12f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, (std::min)(t.cornerRadius, 6.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, (std::min)(t.cornerRadius, 6.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(10.0f * t.density, 5.0f * t.density));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * t.density, 7.0f * t.density));
}

void PopEffectPageStyle() {
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(9);
}

const ImVec4& GetAccent()      { EnsureThemeLoaded(); return g_theme.accent; }
ImVec4 GetAccentDim()          { EnsureThemeLoaded(); return Alpha(g_theme.accent, 0.15f); }
ImVec4 GetAccentHover()        { EnsureThemeLoaded(); return Mix(g_theme.accent, g_theme.text, 0.12f); }
const ImVec4& GetWarning()     { EnsureThemeLoaded(); return g_theme.warning; }
const ImVec4& GetError()       { EnsureThemeLoaded(); return g_theme.error; }
const ImVec4& GetSuccess()     { EnsureThemeLoaded(); return g_theme.success; }
const ImVec4& GetMutedText()   { EnsureThemeLoaded(); return g_theme.mutedText; }
ImVec4 GetDisabledText()       { EnsureThemeLoaded(); return Mix(g_theme.mutedText, g_theme.background, 0.38f); }
const ImVec4& GetSidebarBg()   { EnsureThemeLoaded(); return g_theme.sidebar; }
const ImVec4& GetPanelBg()     { EnsureThemeLoaded(); return g_theme.panel; }
ImVec4 GetInputBorder()        { EnsureThemeLoaded(); return Mix(g_theme.panel, g_theme.text, 0.14f); }
ImVec4 GetLcdBg()              { EnsureThemeLoaded(); return Mix(g_theme.background, ImVec4(0, 0, 0, 1), 0.45f); }
ImVec4 GetKeyBg()              { EnsureThemeLoaded(); return g_theme.control; }
ImVec4 GetKeyEdge()            { EnsureThemeLoaded(); return Mix(g_theme.background, ImVec4(0, 0, 0, 1), 0.60f); }
ImVec4 GetPanelEdge()          { EnsureThemeLoaded(); return Mix(g_theme.panel, g_theme.text, 0.11f); }
ImVec4 GetLedOff()             { EnsureThemeLoaded(); return Mix(g_theme.accent, g_theme.background, 0.80f); }
ImFont* GetMonoFont()          { return g_monoFont; }
void SetMonoFont(ImFont* font) { g_monoFont = font; }

} // namespace svms::cfg
