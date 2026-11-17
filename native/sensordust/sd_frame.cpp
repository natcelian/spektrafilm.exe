// Frame analysis: active area, linear pyramid, log luminance, noise profile, box sums.
#include "sd_core.h"

#include <algorithm>
#include <cmath>

namespace sd {

static const float LR = 0.2126f, LG = 0.7152f, LB = 0.0722f;

// Code values at or above this count as clipped (display and log encodings).
static bool is_clipped(int enc, const float* p) {
    if (enc == ENC_LINEAR) return false;
    return p[0] >= 0.998f || p[1] >= 0.998f || p[2] >= 0.998f;
}

double NoiseProfile::at(double L) const {
    if (sigma.empty()) return 0.01;
    const int n = int(sigma.size());
    double t = (L - lo) / (hi - lo) * n - 0.5;
    if (t <= 0) return sigma.front();
    if (t >= n - 1) return sigma.back();
    const int i = int(t);
    const double f = t - i;
    return sigma[i] * (1 - f) + sigma[i + 1] * f;
}

void box_sum(const Img& src, int h, Img& dst) {
    const int W = src.w, H = src.h;
    Img tmp(W, H, 1);
    // Row pass: prefix sums in double.
    parallel_for(0, H, [&](int y0, int y1) {
        std::vector<double> P(W + 1);
        for (int y = y0; y < y1; ++y) {
            const float* s = &src.d[size_t(y) * W];
            P[0] = 0;
            for (int x = 0; x < W; ++x) P[x + 1] = P[x] + s[x];
            float* t = &tmp.d[size_t(y) * W];
            for (int x = 0; x < W; ++x) {
                const int a = std::max(0, x - h), b = std::min(W, x + h + 1);
                t[x] = float(P[b] - P[a]);
            }
        }
    });
    dst = Img(W, H, 1);
    // Column pass on blocks of columns, prefix down each column.
    const int BLK = 64;
    parallel_for(0, (W + BLK - 1) / BLK, [&](int b0, int b1) {
        std::vector<double> P;
        for (int b = b0; b < b1; ++b) {
            const int x0 = b * BLK, x1 = std::min(W, x0 + BLK), nx = x1 - x0;
            P.assign(size_t(H + 1) * nx, 0.0);
            for (int y = 0; y < H; ++y)
                for (int x = x0; x < x1; ++x)
                    P[size_t(y + 1) * nx + (x - x0)] = P[size_t(y) * nx + (x - x0)] + tmp.d[size_t(y) * W + x];
            for (int y = 0; y < H; ++y) {
                const int a = std::max(0, y - h), c = std::min(H, y + h + 1);
                for (int x = x0; x < x1; ++x)
                    dst.d[size_t(y) * W + x] = float(P[size_t(c) * nx + (x - x0)] - P[size_t(a) * nx + (x - x0)]);
            }
        }
    }, 1);
}

// A row (or column) is a letterbox bar when it is constant and near black.
static bool bar_line(const View& v, bool is_row, int idx, int from, int to) {
    const float* ref = is_row ? v.row(idx) + from * v.comps : v.row(from) + idx * v.comps;
    if (std::fabs(ref[0]) > 0.002f || std::fabs(ref[1]) > 0.002f || std::fabs(ref[2]) > 0.002f) return false;
    for (int i = from; i < to; ++i) {
        const float* p = is_row ? v.row(idx) + i * v.comps : v.row(i) + idx * v.comps;
        if (std::fabs(p[0] - ref[0]) > 1e-6f || std::fabs(p[1] - ref[1]) > 1e-6f || std::fabs(p[2] - ref[2]) > 1e-6f)
            return false;
    }
    return true;
}

// Noise of log2 luminance per luminance bin, from a 4-neighbour Laplacian residual.
static NoiseProfile noise_profile(const std::function<float(int, int)>& L, int W, int H, int step) {
    NoiseProfile np;
    const int NB = 28;
    np.lo = -12; np.hi = 2;
    std::vector<std::vector<float>> bins(NB);
    for (int y = 1; y < H - 1; y += step)
        for (int x = 1 + (y % 2); x < W - 1; x += step) {
            const float c = L(x, y);
            const float d = c - 0.25f * (L(x - 1, y) + L(x + 1, y) + L(x, y - 1) + L(x, y + 1));
            int b = int((c - np.lo) / (np.hi - np.lo) * NB);
            if (b < 0 || b >= NB) continue;
            bins[b].push_back(std::fabs(d));
        }
    // MAD -> sigma of the residual -> sigma of one pixel (white noise: var(d) = 1.25 var).
    std::vector<double> s(NB, -1);
    for (int b = 0; b < NB; ++b) {
        if (bins[b].size() < 500) continue;
        auto& v = bins[b];
        // Lowest decile of |d| instead of the median: texture only ever adds to d,
        // so the quietest pixels of each bin measure the noise (scaled for a Gaussian:
        // the 10th percentile of |N(0, s)| is 0.1257 s).
        std::nth_element(v.begin(), v.begin() + v.size() / 10, v.end());
        s[b] = v[v.size() / 10] / 0.1257 / std::sqrt(1.25);
    }
    // Fill empty bins from neighbours, and make the profile non-increasing with
    // brightness (shot noise in log units) by a running MINIMUM from dark to
    // bright: a sparse bright bin (pixels on a clipping edge) can read far too
    // high, and must not be pushed down into every darker bin.
    int first = -1;
    for (int b = 0; b < NB; ++b) if (s[b] > 0) { first = b; break; }
    if (first < 0) { np.sigma.assign(NB, 0.01); return np; }
    for (int b = 0; b < first; ++b) s[b] = s[first];
    for (int b = first + 1; b < NB; ++b) s[b] = s[b] < 0 ? s[b - 1] : std::min(s[b], s[b - 1]);
    for (double& x : s) x = std::max(x, 1e-4);
    np.sigma = s;
    return np;
}

void build_frame(const View& v, int enc, Frame& f, bool detect_bars) {
    f = Frame();
    f.enc = enc;
    int x0 = 0, y0 = 0, x1 = v.w, y1 = v.h;
    if (detect_bars) {
        while (y0 < y1 - 16 && bar_line(v, true, y0, x0, x1)) ++y0;
        while (y1 - 1 > y0 + 16 && bar_line(v, true, y1 - 1, x0, x1)) --y1;
        while (x0 < x1 - 16 && bar_line(v, false, x0, y0, y1)) ++x0;
        while (x1 - 1 > x0 + 16 && bar_line(v, false, x1 - 1, y0, y1)) --x1;
    }
    f.crop_x = x0; f.crop_y = y0;
    f.full_w = x1 - x0; f.full_h = y1 - y0;

    // Level 1 straight from the host image: 2x2 means of decoded linear RGB.
    const int W1 = f.full_w / 2, H1 = f.full_h / 2;
    f.lin.emplace_back();   // level 0 lives in the view
    f.clip.emplace_back();
    f.lin.emplace_back(W1, H1, 3);
    f.clip.emplace_back(W1, H1, 1);
    {
        Img& L1 = f.lin[1];
        Img& C1 = f.clip[1];
        parallel_for(0, H1, [&](int ya, int yb) {
            for (int y = ya; y < yb; ++y) {
                const float* r0 = v.row(y0 + 2 * y) + x0 * v.comps;
                const float* r1 = v.row(y0 + 2 * y + 1) + x0 * v.comps;
                for (int x = 0; x < W1; ++x) {
                    const float* q[4] = {r0 + 2 * x * v.comps, r0 + (2 * x + 1) * v.comps,
                                         r1 + 2 * x * v.comps, r1 + (2 * x + 1) * v.comps};
                    float acc[3] = {0, 0, 0};
                    int nclip = 0;
                    for (int k = 0; k < 4; ++k) {
                        nclip += is_clipped(enc, q[k]);
                        for (int c = 0; c < 3; ++c) acc[c] += decode(enc, q[k][c]);
                    }
                    float* o = L1.px(x, y);
                    for (int c = 0; c < 3; ++c) o[c] = 0.25f * acc[c];
                    C1.at(x, y) = 0.25f * nclip;
                }
            }
        });
    }
    // Coarser levels.
    while (std::min(f.lin.back().w, f.lin.back().h) >= 64) {
        const Img& s = f.lin.back();
        const Img& sc = f.clip.back();
        Img n(s.w / 2, s.h / 2, 3), nc(s.w / 2, s.h / 2, 1);
        parallel_for(0, n.h, [&](int ya, int yb) {
            for (int y = ya; y < yb; ++y)
                for (int x = 0; x < n.w; ++x) {
                    for (int c = 0; c < 3; ++c)
                        n.at(x, y, c) = 0.25f * (s.at(2 * x, 2 * y, c) + s.at(2 * x + 1, 2 * y, c) +
                                                 s.at(2 * x, 2 * y + 1, c) + s.at(2 * x + 1, 2 * y + 1, c));
                    nc.at(x, y) = 0.25f * (sc.at(2 * x, 2 * y) + sc.at(2 * x + 1, 2 * y) +
                                           sc.at(2 * x, 2 * y + 1) + sc.at(2 * x + 1, 2 * y + 1));
                }
        });
        f.lin.push_back(std::move(n));
        f.clip.push_back(std::move(nc));
    }
    // Luminance floor from the median luminance of a coarse level.
    {
        const Img& s = f.lin[std::min<int>(3, f.levels() - 1)];
        std::vector<double> ys;
        ys.reserve(size_t(s.w) * s.h);
        for (int i = 0; i < s.w * s.h; ++i) ys.push_back(LR * s.d[3 * i] + LG * s.d[3 * i + 1] + LB * s.d[3 * i + 2]);
        f.lum_mid = std::max(1e-6, median(ys));
        f.eps = std::max(1e-7, 0.002 * f.lum_mid);
    }
    f.lum.resize(f.levels());
    for (int l = 1; l < f.levels(); ++l) {
        const Img& s = f.lin[l];
        Img L(s.w, s.h, 1);
        const float eps = float(f.eps);
        parallel_for(0, s.h, [&](int ya, int yb) {
            for (int y = ya; y < yb; ++y)
                for (int x = 0; x < s.w; ++x) {
                    const float* p = s.px(x, y);
                    L.at(x, y) = std::log2(std::max(LR * p[0] + LG * p[1] + LB * p[2], 0.0f) + eps);
                }
        });
        f.lum[l] = std::move(L);
    }
    // Noise profiles: level 0 sampled from the view, others from the pyramid.
    f.noise.resize(f.levels());
    {
        const float eps = float(f.eps);
        auto L0 = [&](int x, int y) {
            const float* p = v.row(y0 + y) + (x0 + x) * v.comps;
            return std::log2(std::max(LR * decode(enc, p[0]) + LG * decode(enc, p[1]) + LB * decode(enc, p[2]), 0.0f) + eps);
        };
        const int step = std::max(2, int(std::sqrt(double(f.full_w) * f.full_h / 400000.0)));
        f.noise[0] = noise_profile(L0, f.full_w, f.full_h, step);
    }
    for (int l = 1; l < f.levels(); ++l) {
        const Img& L = f.lum[l];
        const int step = std::max(1, int(std::sqrt(double(L.w) * L.h / 400000.0)));
        f.noise[l] = noise_profile([&](int x, int y) { return L.at(x, y); }, L.w, L.h, step);
    }
    // Content hash on the coarsest level with at least 32 px on the short side.
    {
        int l = f.levels() - 1;
        while (l > 1 && std::min(f.lum[l].w, f.lum[l].h) < 32) --l;
        const Img& L = f.lum[l];
        std::vector<int16_t> q(L.d.size());
        for (size_t i = 0; i < q.size(); ++i) q[i] = int16_t(std::lround(L.d[i] * 16.0f));
        uint64_t h = fnv1a(q.data(), q.size() * sizeof(int16_t));
        const int dims[2] = {f.full_w, f.full_h};
        f.hash = fnv1a(dims, sizeof(dims), h);
    }
}

}  // namespace sd
