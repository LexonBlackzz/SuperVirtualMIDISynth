#ifndef SVMS_CONFIGURATOR_LOGOSCOPE_H
#define SVMS_CONFIGURATOR_LOGOSCOPE_H

// The four bars of the SVMS logo, driven by the engine's real output.
// View 0 is a four-band level meter, 1 an oscilloscope, 2 a vectorscope.
// The analysis runs here, on the telemetry thread's copy of the output
// window (SVMS_OutputScope), never on the audio thread.

#include "imgui.h"
#include "include/svmsapi.h"

namespace svms::cfg {

class LogoScope {
public:
    static constexpr int kViews = 3;

    // A new output window (call when one was read).
    void Feed(const SVMS_OutputScope& scope);
    // Once per frame: smoothing, and silence when nothing is playing.
    void Tick(float dt, bool connected);
    // Draws into the box (x, top) .. (x + w, top + h). `still` draws the idle
    // frame whatever is playing (Motion Off).
    void Draw(ImDrawList* dl, float x, float top, float w, float h, float scale,
              int view, ImU32 color, bool still) const;

private:
    void DrawBars(ImDrawList* dl, float x, float top, float w, float h, float scale, ImU32 color,
                  bool idle) const;
    void DrawScope(ImDrawList* dl, float x, float top, float w, float h, float scale, ImU32 color,
                   bool idle) const;
    void DrawVector(ImDrawList* dl, float x, float top, float w, float h, float scale, ImU32 color,
                    bool idle) const;

    float target_[4] = {};
    float level_[4] = {};
    float left_[SVMS_OUTPUT_SCOPE_FRAMES] = {};
    float right_[SVMS_OUTPUT_SCOPE_FRAMES] = {};
    uint32_t frames_ = 0;
    uint32_t position_ = 0;
    bool havePosition_ = false;
    float peak_ = 0.0f;      // of the newest window
    float gain_ = 1.0f;      // smoothed display gain for the scopes
    float sinceFeed_ = 1e9f; // seconds since the output moved
    bool silent_ = true;
};

} // namespace svms::cfg

#endif
