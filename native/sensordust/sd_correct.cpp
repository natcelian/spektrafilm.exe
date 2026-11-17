// Correction: out = encode(decode(in) / T), with strength, a neutral gain cap
// (transmission floor) and an optional heal of the cores the cap holds back.
#include "sd_core.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace sd {

namespace {

struct Grid {
    int cell = 64, gw = 0, gh = 0;
    std::vector<std::vector<int>> cells;
    void build(const std::vector<Spot>& spots, int W, int H, double soft) {
        cell = 64;
        gw = (W + cell - 1) / cell; gh = (H + cell - 1) / cell;
        cells.assign(size_t(gw) * gh, {});
        for (int i = 0; i < int(spots.size()); ++i) {
            const Spot& s = spots[i];
            const double r = spot_reach(s, soft);
            const int cx0 = std::max(0, int((s.x - r) / cell)), cx1 = std::min(gw - 1, int((s.x + r) / cell));
            const int cy0 = std::max(0, int((s.y - r) / cell)), cy1 = std::min(gh - 1, int((s.y + r) / cell));
            for (int cy = cy0; cy <= cy1; ++cy)
                for (int cx = cx0; cx <= cx1; ++cx) cells[size_t(cy) * gw + cx].push_back(i);
        }
    }
    const std::vector<int>* at(int x, int y) const {
        if (gw == 0) return nullptr;
        const int cx = std::min(gw - 1, x / cell), cy = std::min(gh - 1, y / cell);
        const auto& v = cells[size_t(cy) * gw + cx];
        return v.empty() ? nullptr : &v;
    }
};

// Transmission of ONE spot at offset (dx, dy), distance d, for the chosen method.
// Returns false when the spot does not act here (outside its reach, or replaced
// by its heal patch).
bool spot_T(const Spot& s, double dx, double dy, double d, const CorrectParams& p, double T[3]) {
    if (d >= spot_reach(s, p.soft)) return false;
    if (p.method == RM_HEAL && !s.patch.empty()) return false;
    if (p.method == RM_PRECISE && !s.prof.empty()) {
        const int nb = int(s.prof.size() / (3 * PROF_NH));
        const double u = d / s.prof_step;
        const int b = std::min(nb - 1, int(u));
        const int b1 = std::min(nb - 1, b + 1);
        const double t = std::min(1.0, u - b);
        const double cs = d > 1e-6 ? dx / d : 1.0, sn = d > 1e-6 ? dy / d : 0.0;
        const double basis[PROF_NH] = {1, cs, sn, cs * cs - sn * sn, 2 * cs * sn};
        for (int c = 0; c < 3; ++c) {
            const float* P0 = &s.prof[(size_t(b) * 3 + c) * PROF_NH];
            const float* P1 = &s.prof[(size_t(b1) * 3 + c) * PROF_NH];
            double P = 0;
            for (int h = 0; h < PROF_NH; ++h) P += basis[h] * (P0[h] * (1 - t) + P1[h] * t);
            T[c] = std::clamp(1.0 - p.depth_rgb[c] * (1.0 - P), 0.0, 1.2);
        }
        return true;
    }
    const double f = spot_frac(d, s.a, s.rho, p.soft);
    double g = 1.0;
    if (s.has_g) g = std::exp(diffraction_g(s.g, d / std::max(1e-6, s.a + s.rho)));
    if (f <= 0 && g == 1.0) return false;
    for (int c = 0; c < 3; ++c) T[c] = std::clamp((1.0 - s.k[c] * p.depth_rgb[c] * f) * g, 0.0, 1.2);
    return true;
}

// Raw product transmission (before strength / floor).
void raw_T(const std::vector<Spot>& spots, const std::vector<int>& idx, double px, double py,
           const CorrectParams& p, double T[3], bool* touched) {
    T[0] = T[1] = T[2] = 1.0;
    bool any = false;
    for (int i : idx) {
        const Spot& s = spots[i];
        const double dx = px - s.x, dy = py - s.y;
        double t1[3];
        if (!spot_T(s, dx, dy, std::sqrt(dx * dx + dy * dy), p, t1)) continue;
        any = true;
        for (int c = 0; c < 3; ++c) T[c] *= t1[c];
    }
    if (touched) *touched = any;
}

}  // namespace

void eval_T(const std::vector<Spot>& spots, const std::vector<int>& idx, double px, double py,
            const CorrectParams& p, double T[3]) {
    raw_T(spots, idx, px, py, p, T, nullptr);
    double Ts[3];
    for (int c = 0; c < 3; ++c) Ts[c] = 1.0 - p.strength * (1.0 - T[c]);
    const double tmin = std::max(1e-6, std::min({Ts[0], Ts[1], Ts[2]}));
    const double up = tmin < p.floor ? p.floor / tmin : 1.0;
    for (int c = 0; c < 3; ++c) T[c] = std::min(1.2, Ts[c] * up);
}

// Heal planes: per spot whose core is held back by the floor, a log-plane fit of
// the CORRECTED surround, used to fill the remaining dark core. hs: host pixels.
std::vector<HealPlane> heal_planes(const View& in, int enc, const std::vector<Spot>& hs, const CorrectParams& p) {
    const int W = in.w, H = in.h;
    Grid g;
    g.build(hs, W, H, p.soft);
    std::vector<HealPlane> heal(hs.size());
    parallel_for(0, int(hs.size()), [&](int a, int b) {
        for (int i = a; i < b; ++i) {
            const Spot& s = hs[i];
            double t0[3];
            std::vector<int> self{i};
            CorrectParams q = p; q.floor = 0; q.heal = false;
            raw_T(hs, self, s.x, s.y, q, t0, nullptr);
            const double tmin = 1.0 - p.strength * (1.0 - std::min({t0[0], t0[1], t0[2]}));
            if (tmin >= p.floor) continue;
            const double r0 = spot_reach(s, p.soft), r1 = r0 + std::max(3.0, 0.6 * r0);
            double S[3][3] = {{0}}, B[3][3] = {{0}};
            for (int y = std::max(0, int(s.y - r1)); y < std::min(H, int(s.y + r1) + 1); ++y)
                for (int x = std::max(0, int(s.x - r1)); x < std::min(W, int(s.x + r1) + 1); ++x) {
                    const double d = std::hypot(x + 0.5 - s.x, y + 0.5 - s.y);
                    if (d < r0 || d > r1) continue;
                    const std::vector<int>* idx = g.at(x, y);
                    double T[3] = {1, 1, 1};
                    if (idx) eval_T(hs, *idx, x + 0.5, y + 0.5, p, T);
                    const float* px = in.row(y) + x * in.comps;
                    const double f3[3] = {1, x + 0.5 - s.x, y + 0.5 - s.y};
                    for (int c = 0; c < 3; ++c) {
                        const double vl = std::log2(std::max(1e-7, double(decode(enc, px[c])) / T[c]));
                        for (int u = 0; u < 3; ++u) B[c][u] += f3[u] * vl;
                    }
                    for (int u = 0; u < 3; ++u)
                        for (int w = 0; w < 3; ++w) S[u][w] += f3[u] * f3[w];
                }
            if (S[0][0] < 12) continue;
            // Solve the shared 3x3 normal matrix for each channel.
            const double det = S[0][0] * (S[1][1] * S[2][2] - S[1][2] * S[2][1]) -
                               S[0][1] * (S[1][0] * S[2][2] - S[1][2] * S[2][0]) +
                               S[0][2] * (S[1][0] * S[2][1] - S[1][1] * S[2][0]);
            if (std::fabs(det) < 1e-12) continue;
            for (int c = 0; c < 3; ++c)
                for (int col = 0; col < 3; ++col) {
                    double M[3][3];
                    for (int u = 0; u < 3; ++u)
                        for (int w = 0; w < 3; ++w) M[u][w] = (w == col) ? B[c][u] : S[u][w];
                    heal[i].b[c][col] = (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) -
                                         M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) +
                                         M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0])) / det;
                }
            heal[i].on = true;
        }
    }, 1);
    return heal;
}

void apply_correction(const View& in, float* out, std::ptrdiff_t out_stride, int out_comps, int enc,
                      int crop_x, int crop_y, const std::vector<Spot>& spots, const CorrectParams& p) {
    const int W = in.w, H = in.h;
    Grid g;
    // Spot coordinates are in active-area pixels; the grid is in host pixels.
    std::vector<Spot> hs = spots;
    for (Spot& s : hs) { s.x += crop_x; s.y += crop_y; }
    g.build(hs, W, H, p.soft);

    const std::vector<HealPlane> heal = p.heal ? heal_planes(in, enc, hs, p) : std::vector<HealPlane>(hs.size());

    parallel_for(0, H, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const float* src = in.row(y);
            float* dst = out + std::ptrdiff_t(y) * out_stride;
            for (int x = 0; x < W; ++x) {
                const float* s = src + x * in.comps;
                float* o = dst + x * out_comps;
                const std::vector<int>* idx = g.at(x, y);
                bool touched = false;
                double T[3] = {1, 1, 1};
                if (idx) {
                    raw_T(hs, *idx, x + 0.5, y + 0.5, p, T, &touched);
                }
                if (!touched) {
                    for (int c = 0; c < out_comps; ++c) o[c] = c < in.comps ? s[c] : 1.0f;
                } else {
                    double Ts[3];
                    for (int c = 0; c < 3; ++c) Ts[c] = 1.0 - p.strength * (1.0 - T[c]);
                    const double tmin = std::max(1e-6, std::min({Ts[0], Ts[1], Ts[2]}));
                    const double up = tmin < p.floor ? p.floor / tmin : 1.0;
                    double lin[3];
                    // (T may exceed 1 in a diffraction fringe, brighter than the background)
                    for (int c = 0; c < 3; ++c) lin[c] = decode(enc, s[c]) / std::min(1.2, Ts[c] * up);
                    if (p.heal && tmin < p.floor) {
                        // blend towards the surround plane, 0 at the floor, 1 at half the floor
                        const double m = std::clamp((p.floor - tmin) / (0.5 * p.floor), 0.0, 1.0);
                        const double mm = m * m * (3 - 2 * m);
                        for (int i : *idx) {
                            if (!heal[i].on) continue;
                            const Spot& sp = hs[i];
                            if (std::hypot(x + 0.5 - sp.x, y + 0.5 - sp.y) >= spot_reach(sp, p.soft)) continue;
                            for (int c = 0; c < 3; ++c) {
                                const double pl = heal[i].b[c][0] + heal[i].b[c][1] * (x + 0.5 - sp.x) + heal[i].b[c][2] * (y + 0.5 - sp.y);
                                const double lv = std::log2(std::max(1e-7, lin[c]));
                                lin[c] = std::exp2(lv + mm * (pl - lv));
                            }
                            break;
                        }
                    }
                    for (int c = 0; c < 3; ++c) o[c] = encode(enc, float(lin[c]));
                    for (int c = 3; c < out_comps; ++c) o[c] = c < in.comps ? s[c] : 1.0f;
                }
                // Heal method: cloned patches over the result (strength blends them in)
                if (idx && p.method == RM_HEAL)
                    for (int i : *idx) {
                        const Spot& sp = hs[i];
                        if (sp.patch.empty()) continue;
                        const int xx = x - (sp.px0 + crop_x), yy = y - (sp.py0 + crop_y);
                        if (xx < 0 || yy < 0 || xx >= sp.pw || yy >= sp.ph) continue;
                        const float* q = &sp.patch[(size_t(yy) * sp.pw + xx) * 4];
                        const float a = float(std::clamp(p.strength, 0.0, 1.0)) * q[3];
                        if (a <= 0) continue;
                        for (int c = 0; c < 3; ++c) o[c] = o[c] * (1 - a) + q[c] * a;
                    }
            }
        }
    });
}

}  // namespace sd
