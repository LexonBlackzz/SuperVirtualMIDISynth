#include "configurator/LogoScope.h"

#include <algorithm>
#include <cmath>

namespace svms::cfg {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr float kRest = 0.4f;           // the static logo: bars at 40 % height
constexpr float kBandEdgeHz[5] = {40.0f, 250.0f, 1000.0f, 3000.0f, 1.0e9f};
// Music falls off with frequency, so the upper bands get a lift to move too.
constexpr float kTiltDb[4] = {0.0f, 4.0f, 8.0f, 12.0f};

float Smooth(float current, float target, float dt) {
    const float tau = target > current ? 0.03f : 0.25f;   // quick rise, slow fall
    return current + (target - current) * (1.0f - std::exp(-dt / tau));
}

} // namespace

void LogoScope::Feed(const SVMS_OutputScope& s) {
    if (s.frame_count == 0u || s.frame_count > SVMS_OUTPUT_SCOPE_FRAMES) return;
    if (havePosition_ && s.position == position_) return;   // the output has not moved
    havePosition_ = true;
    position_ = s.position;
    sinceFeed_ = 0.0f;

    frames_ = s.frame_count;
    float peak = 0.0f;
    for (uint32_t i = 0; i < frames_; ++i) {
        left_[i] = s.left[i];
        right_[i] = s.right[i];
        peak = (std::max)(peak, (std::max)(std::fabs(left_[i]), std::fabs(right_[i])));
    }
    peak_ = peak;

    // Four bands from a Hann-windowed DFT of the mid signal. 128 bins x 256
    // samples every 33 ms is trivial next to drawing the page.
    const uint32_t n = frames_;
    const float rate = static_cast<float>(s.sample_rate) / static_cast<float>(s.decimation ? s.decimation : 1u);
    float power[4] = {};
    if (rate > 0.0f && n >= 32u) {
        float mid[SVMS_OUTPUT_SCOPE_FRAMES];
        for (uint32_t i = 0; i < n; ++i) {
            const float w = 0.5f - 0.5f * std::cos(2.0f * kPi * static_cast<float>(i) / static_cast<float>(n - 1u));
            mid[i] = 0.5f * (left_[i] + right_[i]) * w;
        }
        for (uint32_t k = 1u; k < n / 2u; ++k) {
            const float hz = static_cast<float>(k) * rate / static_cast<float>(n);
            int band = -1;
            for (int b = 0; b < 4; ++b)
                if (hz >= kBandEdgeHz[b] && hz < kBandEdgeHz[b + 1]) band = b;
            if (band < 0) continue;
            float re = 0.0f, im = 0.0f;
            for (uint32_t i = 0; i < n; ++i) {
                const float a = 2.0f * kPi * static_cast<float>((k * i) % n) / static_cast<float>(n);
                re += mid[i] * std::cos(a);
                im -= mid[i] * std::sin(a);
            }
            power[band] += re * re + im * im;
        }
    }
    for (int b = 0; b < 4; ++b) {
        // One-sided Parseval with a Hann window (mean square 3/8) gives the band's rms.
        const float rms = std::sqrt(2.0f * power[b] / 0.375f) / static_cast<float>(n ? n : 1u);
        const float db = 20.0f * std::log10(rms + 1.0e-6f) + kTiltDb[b];
        target_[b] = (std::max)(0.0f, (std::min)(1.0f, (db + 54.0f) / 48.0f));   // -54 .. -6 dB
    }
}

void LogoScope::Tick(float dt, bool connected) {
    dt = (std::max)(0.0f, (std::min)(0.1f, dt));
    sinceFeed_ += dt;
    silent_ = !connected || frames_ == 0u || sinceFeed_ > 0.3f || peak_ < 1.0e-4f;
    for (int b = 0; b < 4; ++b) level_[b] = Smooth(level_[b], silent_ ? 0.0f : target_[b], dt);
    // Scopes show quiet music as large as loud: the gain follows the peak.
    const float want = 0.9f / (std::max)(peak_, 0.1f);
    gain_ += (want - gain_) * (1.0f - std::exp(-dt / (want < gain_ ? 0.05f : 0.5f)));
}

void LogoScope::Draw(ImDrawList* dl, float x, float top, float w, float h, float scale, int view,
                     ImU32 color, bool still) const {
    const bool idle = still || silent_;
    if (view == 1) DrawScope(dl, x, top, w, h, scale, color, idle);
    else if (view == 2) DrawVector(dl, x, top, w, h, scale, color, idle);
    else DrawBars(dl, x, top, w, h, scale, color, still);
}

void LogoScope::DrawBars(ImDrawList* dl, float x, float top, float w, float h, float scale,
                         ImU32 color, bool still) const {
    // Four 4 px bars on a 6 px pitch (the static logo), growing from kRest upward.
    (void)w;
    for (int i = 0; i < 4; ++i) {
        const float lvl = still ? 0.0f : level_[i];
        const float bh = (kRest + (1.0f - kRest) * lvl) * h;
        const float bx = x + static_cast<float>(i) * 6.0f * scale;
        dl->AddRectFilled(ImVec2(bx, top + h - bh), ImVec2(bx + 4.0f * scale, top + h), color, 2.0f * scale);
    }
}

void LogoScope::DrawScope(ImDrawList* dl, float x, float top, float w, float h, float scale,
                          ImU32 color, bool idle) const {
    const float cy = top + h * 0.5f;
    const int points = static_cast<int>(w / (0.5f * scale));
    ImVec2 pts[128];
    const int count = (std::min)(points, 128);
    if (count < 2) return;
    // Idle: one calm sine cycle so the logo still reads as a scope.
    // Live: start on a rising zero crossing so a steady tone holds still.
    uint32_t start = 0;
    const uint32_t shown = (std::min)(frames_, SVMS_OUTPUT_SCOPE_FRAMES / 2u);
    if (!idle) {
        const uint32_t last = frames_ > shown ? frames_ - shown : 0u;
        for (uint32_t i = 0; i < last; ++i) {
            const float a = 0.5f * (left_[i] + right_[i]);
            const float b = 0.5f * (left_[i + 1] + right_[i + 1]);
            if (a <= 0.0f && b > 0.0f) { start = i; break; }
        }
    }
    for (int p = 0; p < count; ++p) {
        const float u = static_cast<float>(p) / static_cast<float>(count - 1);
        float v;
        if (idle) {
            v = 0.45f * std::sin(2.0f * kPi * u);
        } else {
            const uint32_t i = start + static_cast<uint32_t>(u * static_cast<float>(shown - 1u));
            v = 0.5f * (left_[i] + right_[i]) * gain_ * 0.5f;
        }
        v = (std::max)(-0.5f, (std::min)(0.5f, v));
        pts[p] = ImVec2(x + u * w, cy - v * h);
    }
    dl->AddPolyline(pts, count, color, ImDrawFlags_None, 1.6f * scale);
}

void LogoScope::DrawVector(ImDrawList* dl, float x, float top, float w, float h, float scale,
                           ImU32 color, bool idle) const {
    const ImVec2 c(x + w * 0.5f, top + h * 0.5f);
    const float r = (std::min)(w, h) * 0.5f;
    if (idle) {
        // Mono is a vertical line in a vectorscope: mid points up.
        dl->AddLine(ImVec2(c.x, c.y + r * 0.45f), ImVec2(c.x, c.y - r * 0.45f), color, 1.6f * scale);
        return;
    }
    ImVec2 pts[SVMS_OUTPUT_SCOPE_FRAMES];
    const float k = gain_ * 0.7071f;   // L/R to mid (up) and side (right)
    for (uint32_t i = 0; i < frames_; ++i) {
        const float side = (std::max)(-1.0f, (std::min)(1.0f, (left_[i] - right_[i]) * k));
        const float mid = (std::max)(-1.0f, (std::min)(1.0f, (left_[i] + right_[i]) * k));
        pts[i] = ImVec2(c.x + side * r, c.y - mid * r);
    }
    dl->AddPolyline(pts, static_cast<int>(frames_), color, ImDrawFlags_None, 1.2f * scale);
}

} // namespace svms::cfg
