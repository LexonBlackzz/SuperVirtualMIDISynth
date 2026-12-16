#ifndef SVMS_CONFIGURATOR_THEME_H
#define SVMS_CONFIGURATOR_THEME_H

#include "imgui.h"

#include <string>

namespace svms::cfg {

struct ThemeColors {
    ImGuiCol_ idx;
    unsigned int col;
};

struct ThemeSettings {
    ImVec4 accent;
    ImVec4 background;
    ImVec4 sidebar;
    ImVec4 panel;
    ImVec4 control;
    ImVec4 text;
    ImVec4 mutedText;
    ImVec4 warning;
    ImVec4 error;
    ImVec4 success;
    float colorStrength = 0.65f;
    float cornerRadius = 4.0f;
    float density = 1.0f;
    // kStyleRack (bevelled keys, lamps, screws, caps) or kStyleModern.
    int style = 1;
    // Motion level: 0 Full, 1 Calm, 2 Off (see Anim.h).
    int motion = 0;
    // Settings > Look > Size: multiplies the OS DPI scale (default 1.25).
    float uiScale = 1.25f;
    // Settings > Look. The load meter fire (session 4) and the welcome tour read these.
    bool fire = true;
    bool tourAtStart = true;
    // What the logo in the top bar shows (click to cycle): 0 bars, 1 oscilloscope, 2 vectorscope.
    int logoView = 0;
    // The last colour picked with the Custom swatch, kept while a preset is active.
    bool hasCustomAccent = false;
    ImVec4 customAccent = ImVec4(1.0f, 0.698f, 0.243f, 1.0f);
};

inline constexpr int kStyleRack = 0;
inline constexpr int kStyleModern = 1;
// Theme files written before this get Modern forced once (a deliberate choice
// for the 0.11 redesign); after that the user's style choice sticks.
inline constexpr int kThemeUiVersion = 11;

bool IsModernStyle();

// Embedded Geist / Geist Mono faces (system fonts when embedding failed).
struct UiFonts {
    ImFont* ui = nullptr;          // Geist Regular, 14 px base
    ImFont* medium = nullptr;
    ImFont* semibold = nullptr;
    ImFont* bold = nullptr;
    ImFont* mono = nullptr;        // Geist Mono Regular
    ImFont* monoMedium = nullptr;
};
UiFonts& Fonts();

enum class ThemeStorage {
    AppData,
    Portable,
};

const ThemeSettings& GetThemeSettings();
ThemeSettings& EditThemeSettings();
ThemeSettings BuiltInTheme();

void ApplyTheme();
void MarkThemeDirty();
bool IsThemeDirty();
const char* GetThemeSourceName();
std::wstring GetThemeSourcePath();
std::wstring GetAppDataThemePath();
std::wstring GetPortableThemePath();

bool SaveTheme(ThemeStorage storage, std::string* error = nullptr);
void ResetThemePreview();
bool ReloadThemeFromDisk(std::string* error = nullptr);

// Rack-style palette: derives chassis, nav, panel, key, and text tones from
// one accent colour. `strength` (0..1) is how much of the accent hue tints
// the dark surfaces; 0 gives neutral graphite with a coloured lamp.
void ApplyRackPalette(ThemeSettings& theme, const ImVec4& accent, float strength);
// Modern: fixed neutral tokens from the approved design plus the accent.
void ApplyModernPalette(ThemeSettings& theme, const ImVec4& accent);
// Regenerates the palette for the theme's current style and accent.
void RebuildPalette(ThemeSettings& theme);

void PushEffectPageStyle();
void PopEffectPageStyle();

const ImVec4& GetAccent();
ImVec4 GetAccentDim();
ImVec4 GetAccentHover();
const ImVec4& GetWarning();
const ImVec4& GetError();
const ImVec4& GetSuccess();
const ImVec4& GetMutedText();
ImVec4 GetDisabledText();
const ImVec4& GetSidebarBg();
const ImVec4& GetPanelBg();
ImVec4 GetInputBorder();
// Rack-look helpers, all derived from the current theme.
ImVec4 GetLcdBg();       // inset display background
ImVec4 GetKeyBg();       // raised key face
ImVec4 GetKeyEdge();     // key underside / screw heads / slots
ImVec4 GetPanelEdge();   // 1px panel outline
ImVec4 GetLedOff();      // unlit lamp
ImFont* GetMonoFont();   // nullptr until fonts are built
void SetMonoFont(ImFont* font);

inline constexpr float kSidebarWidth = 200.0f;
inline constexpr float kFooterHeight = 48.0f;
inline constexpr float kHeaderHeight = 34.0f;
inline constexpr float kMasterHeight = 100.0f;
inline constexpr float kChainHeight = 46.0f;
inline constexpr float kMinWindowWidth = 1100.0f;
inline constexpr float kMinWindowHeight = 660.0f;
inline constexpr float kDefaultWindowWidth = 1180.0f;
inline constexpr float kDefaultWindowHeight = 760.0f;

} // namespace svms::cfg

#endif
