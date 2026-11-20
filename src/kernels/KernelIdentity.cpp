#include "kernels/KernelIdentity.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace svms::kk {
namespace {

constexpr uint32_t kFitHalf = 128;   // H extends 2 x kFitHalf frames past lmax
constexpr uint32_t kFitWindow = 8;   // the weight fit uses L +- 8 frames

// Solves the 3x3 system m y = v and returns y[0]; false if singular.
bool SolveFirst3(double m[3][3], double v[3], double& y0) {
    double a[3][4];
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) a[r][c] = m[r][c];
        a[r][3] = v[r];
    }
    for (int col = 0; col < 3; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 3; ++r)
            if (std::fabs(a[r][col]) > std::fabs(a[pivot][col])) pivot = r;
        if (!(std::fabs(a[pivot][col]) > 1e-300)) return false;
        if (pivot != col)
            for (int c = 0; c < 4; ++c) std::swap(a[col][c], a[pivot][c]);
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double f = a[r][col] / a[col][col];
            for (int c = col; c < 4; ++c) a[r][c] -= f * a[col][c];
        }
    }
    y0 = a[0][3] / a[0][0];
    return std::isfinite(y0);
}

bool Finite(const StereoKernel& k) {
    for (size_t t = 0; t < k.l.size(); ++t)
        if (!std::isfinite(k.l[t]) || !std::isfinite(k.r[t])) return false;
    return true;
}

double Energy(const StereoKernel& k, size_t from, size_t to) {
    double e = 0.0;
    for (size_t t = from; t < to && t < k.l.size(); ++t)
        e += double(k.l[t]) * k.l[t] + double(k.r[t]) * k.r[t];
    return e;
}

float At(const std::vector<float>& v, size_t t) { return t < v.size() ? v[t] : 0.0f; }

}  // namespace

uint32_t KernelIdentity::RungFor(uint32_t length) const {
    const uint32_t l = (std::max)(1u, length);
    return l < spacing ? 0u : l / spacing;
}

const StereoKernel& KernelIdentity::Rung(uint32_t j) {
    if (j >= rungs.size()) {
        rungs.resize(j + 1u);
        rungBuilt.resize(j + 1u, 0u);
        weights.resize(j + 1u);
    }
    if (!rungBuilt[j]) {
        rungBuilt[j] = 1u;
        const uint32_t d = RungStart(j);
        StereoKernel& k = rungs[j];
        if (!render || !render(d, d + params.kernelTailFrames, true, k) || !Finite(k)) {
            k.l.clear();
            k.r.clear();
        } else {
            // Before the note-off the head supplies the note, so these taps
            // never reach the output; zeros keep their partitions empty.
            std::fill(k.l.begin(), k.l.begin() + (std::min<size_t>)(d, k.l.size()), 0.0f);
            std::fill(k.r.begin(), k.r.begin() + (std::min<size_t>)(d, k.r.size()), 0.0f);
        }
    }
    return rungs[j];
}

float KernelIdentity::Weight(uint32_t j, uint32_t length) {
    const uint32_t L = (std::max)(1u, length);
    const StereoKernel& K = Rung(j);
    const uint32_t d = RungStart(j);
    std::vector<float>& table = weights[j];
    if (table.empty()) table.assign(spacing + 1u, std::numeric_limits<float>::quiet_NaN());
    const uint32_t slot = L - d;
    if (slot < table.size() && !std::isnan(table[slot])) return table[slot];
    // Past the rung's note-off, held / rung at frame t is the weight a note
    // released at t would get: the sample cancels, so it is a pure envelope
    // ratio, smooth in t but steep in an attack. Fit
    // held ~ (c + e x + f x^2) K over a few frames around L (x = t - L) and
    // take c; averaging over the window keeps a zero crossing at L harmless.
    const uint32_t from = (std::max)(d, L > kFitWindow ? L - kFitWindow : 0u);
    const uint32_t to = L + kFitWindow + 1u;
    double m[3][3] = {}, v[3] = {};
    for (uint32_t t = from; t < to; ++t) {
        const double x = double(t) - double(L);
        for (int ch = 0; ch < 2; ++ch) {
            const double k = At(ch ? K.r : K.l, t), h = At(ch ? held.r : held.l, t);
            const double basis[3] = {k, x * k, x * x * k};
            for (int a = 0; a < 3; ++a) {
                v[a] += h * basis[a];
                for (int b = 0; b < 3; ++b) m[a][b] += basis[a] * basis[b];
            }
        }
    }
    double w = 0.0;
    if (!SolveFirst3(m, v, w) && m[0][0] > 0.0) w = v[0] / m[0][0];
    const float result = std::isfinite(w) ? float(w) : 0.0f;
    if (slot < table.size()) table[slot] = result;
    return result;
}

size_t KernelIdentity::Bytes() const {
    size_t b = (held.l.size() + held.r.size()) * sizeof(float);
    for (const StereoKernel& k : rungs) b += (k.l.size() + k.r.size()) * sizeof(float);
    for (const auto& t : weights) b += t.size() * sizeof(float);
    return b;
}

bool BuildKernelIdentity(NoteRenderFn render, const IdentityParams& p,
                         KernelIdentity& out, std::string* whyNot) {
    out = KernelIdentity();
    out.render = std::move(render);
    out.params = p;
    out.lmax = p.lmax;
    out.spacing = (std::max)(1u, p.releaseFrames / 3u);
    auto fail = [&](const char* why) {
        out.kernelable = false;
        if (whyNot) *whyNot = why;
        return false;
    };
    if (!out.render || p.lmax < 2u || p.releaseFrames == 0u) return fail("bad parameters");
    if (!out.render(kHeld, p.lmax + 2u * kFitHalf, false, out.held)) return fail("held render failed");
    if (!Finite(out.held)) return fail("held render not finite");
    if (!(Energy(out.held, 0, out.held.l.size()) > 0.0)) return fail("held render silent");

    const uint32_t s = out.spacing;
    const uint32_t probes[] = {1u, s + s / 2u, p.lmax / 2u, p.lmax - 1u};
    for (uint32_t L : probes) {
        if (L >= p.lmax) continue;
        StereoKernel note;
        if (!out.render(L, L + p.releaseFrames, false, note) || !Finite(note))
            return fail("probe render failed");
        const uint32_t j = out.RungFor(L);
        const StereoKernel& K = out.Rung(j);
        if (K.l.empty()) return fail("rung render failed");
        const float c = out.Weight(j, L);
        double err = 0.0;
        const size_t end = (std::min<size_t>)(note.l.size(), size_t(L) + p.releaseFrames);
        for (size_t t = 0; t < end; ++t) {
            const float rl = t < L ? At(out.held.l, t) : c * At(K.l, t);
            const float rr = t < L ? At(out.held.r, t) : c * At(K.r, t);
            err += double(rl - note.l[t]) * (rl - note.l[t]) + double(rr - note.r[t]) * (rr - note.r[t]);
        }
        const double e = Energy(note, 0, end);
        if (!(e > 0.0) || !(err <= 1e-8 * e)) return fail("probe does not match (not separable)");
    }
    out.kernelable = true;
    if (whyNot) whyNot->clear();
    return true;
}

}  // namespace svms::kk
