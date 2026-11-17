// The three removal methods: what each spot needs before the correction pass.
//
//   Fast     the physical model x two diffraction terms fitted on the shadow's
//            radial profile (a brighter centre and a bright fringe just outside,
//            measured on real dust); faint spots, whose own profile is noise,
//            borrow the photo's median shape.
//   Precise  the shadow's own measured transmission, direction-aware (angular
//            harmonics up to 2: cat's-eye shadows near the frame corners,
//            elongated particles), each pixel weighted by its expected noise and
//            texture rejected per ring; insignificant harmonics are shrunk away.
//   Heal     a clone: the best-matching patch around the spot, joined to the
//            target by a harmonic (Poisson) blend so the edges disappear. Pixels
//            are invented, which is what a heal brush does.
#include "sd_core.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace sd {

namespace {

const double LW[3] = {0.2126, 0.7152, 0.0722};

// Solve A x = b (n x n, Gaussian elimination with pivoting). A, b are overwritten.
bool solve_n(std::vector<double>& A, std::vector<double>& b, int n, std::vector<double>* inv_diag = nullptr) {
    std::vector<double> M(size_t(n) * 2 * n, 0.0);
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) M[size_t(i) * 2 * n + j] = A[size_t(i) * n + j];
        M[size_t(i) * 2 * n + n + i] = 1.0;
    }
    for (int p = 0; p < n; ++p) {
        int piv = p;
        for (int q = p + 1; q < n; ++q) if (std::fabs(M[size_t(q) * 2 * n + p]) > std::fabs(M[size_t(piv) * 2 * n + p])) piv = q;
        if (std::fabs(M[size_t(piv) * 2 * n + p]) < 1e-15) return false;
        if (piv != p) for (int j = 0; j < 2 * n; ++j) std::swap(M[size_t(p) * 2 * n + j], M[size_t(piv) * 2 * n + j]);
        const double dv = M[size_t(p) * 2 * n + p];
        for (int j = 0; j < 2 * n; ++j) M[size_t(p) * 2 * n + j] /= dv;
        for (int q = 0; q < n; ++q) {
            if (q == p) continue;
            const double f = M[size_t(q) * 2 * n + p];
            if (f != 0) for (int j = 0; j < 2 * n; ++j) M[size_t(q) * 2 * n + j] -= f * M[size_t(p) * 2 * n + j];
        }
    }
    std::vector<double> x(n, 0.0);
    for (int i = 0; i < n; ++i)
        for (int j = 0; j < n; ++j) x[i] += M[size_t(i) * 2 * n + n + j] * b[j];
    if (inv_diag) { inv_diag->resize(n); for (int i = 0; i < n; ++i) (*inv_diag)[i] = M[size_t(i) * 2 * n + n + i]; }
    b = x;
    return true;
}

// Pixels around one spot, background (log plane per channel on a ring) divided out.
struct Samples {
    bool ok = false;
    double E = 0;                                 // a + rho + soft
    std::vector<float> dx, dy, d;
    std::vector<std::array<float, 3>> r;          // ratio to background
    double beta[3][3];                            // background plane (log2), centred on the spot
};

bool crowded(const std::vector<Spot>& spots, int i, double r1) {
    const Spot& s = spots[i];
    for (size_t j = 0; j < spots.size(); ++j)
        if (int(j) != i && std::hypot(spots[j].x - s.x, spots[j].y - s.y) < r1 + spots[j].a + spots[j].rho) return true;
    return false;
}

Samples sample_spot(const View& v, int enc, int crop_x, int crop_y, const Spot& s, double soft, double rin_m, double r0_m, double r1_m) {
    Samples S;
    S.E = s.a + s.rho + soft;
    const double rin = rin_m * S.E, r0 = r0_m * S.E, r1 = r1_m * S.E;
    const int x0 = int(std::floor(s.x - r1)), x1 = int(std::ceil(s.x + r1));
    const int y0 = int(std::floor(s.y - r1)), y1 = int(std::ceil(s.y + r1));
    if (x0 + crop_x < 0 || y0 + crop_y < 0 || x1 + crop_x >= v.w || y1 + crop_y >= v.h) return S;
    std::vector<double> xs, ys, vl[3];
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const double d = std::hypot(x + 0.5 - s.x, y + 0.5 - s.y);
            if (d < r0 || d > r1) continue;
            const float* p = v.row(y + crop_y) + (x + crop_x) * v.comps;
            xs.push_back(x + 0.5 - s.x); ys.push_back(y + 0.5 - s.y);
            for (int c = 0; c < 3; ++c) vl[c].push_back(std::log2(std::max(1e-7f, decode(enc, p[c]))));
        }
    if (xs.size() < 50) return S;
    for (int c = 0; c < 3; ++c) {
        plane_fit(xs, ys, vl[c], S.beta[c]);
        std::vector<double> e(xs.size());
        for (size_t k = 0; k < xs.size(); ++k) e[k] = std::fabs(vl[c][k] - S.beta[c][0] - S.beta[c][1] * xs[k] - S.beta[c][2] * ys[k]);
        const double sc = 1.4826 * median(e) * 3 + 1e-6;
        std::vector<double> xx, yy, vv;
        for (size_t k = 0; k < xs.size(); ++k)
            if (e[k] < sc) { xx.push_back(xs[k]); yy.push_back(ys[k]); vv.push_back(vl[c][k]); }
        if (xx.size() < 30) return S;
        plane_fit(xx, yy, vv, S.beta[c]);
    }
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x) {
            const double dx = x + 0.5 - s.x, dy = y + 0.5 - s.y, d = std::hypot(dx, dy);
            if (d >= rin) continue;
            const float* p = v.row(y + crop_y) + (x + crop_x) * v.comps;
            std::array<float, 3> rr;
            for (int c = 0; c < 3; ++c) {
                const double lv = std::log2(std::max(1e-7f, decode(enc, p[c])));
                rr[c] = float(std::exp2(lv - S.beta[c][0] - S.beta[c][1] * dx - S.beta[c][2] * dy));
            }
            S.dx.push_back(float(dx)); S.dy.push_back(float(dy)); S.d.push_back(float(d)); S.r.push_back(rr);
        }
    S.ok = true;
    return S;
}

double geo_T_lum(const Spot& s, double d, double soft) {
    double kl = 0;
    for (int c = 0; c < 3; ++c) kl += LW[c] * s.k[c];
    return std::max(0.0, 1.0 - kl * spot_frac(d, s.a, s.rho, soft));
}

// ---------------------------------------------------------------- Fast
// The diffraction curve g(d/E): least squares on the log ratio of the measured
// radial profile to the geometric model, hat functions every 0.1 E, a light
// second-difference smoothing.
struct FastFit { bool ok = false; double g[G_KNOTS] = {0}; double D = 0; };

FastFit fit_fast(const Samples& S, const Spot& s, double soft) {
    FastFit out;
    out.D = 1.0 - geo_T_lum(s, 0, soft);
    const double E = std::max(1e-6, s.a + s.rho);
    const double step = std::max(1.0, S.E / 30.0);
    const int nb = int(std::ceil(1.8 * E / step)) + 1;
    std::vector<std::vector<float>> bins(nb);
    for (size_t k = 0; k < S.d.size(); ++k) {
        const int b = int(S.d[k] / step + 0.5);
        if (b >= nb) continue;
        bins[b].push_back(float(LW[0] * S.r[k][0] + LW[1] * S.r[k][1] + LW[2] * S.r[k][2]));
    }
    std::vector<double> A(G_KNOTS * G_KNOTS, 0.0), rhs(G_KNOTS, 0.0);
    int used = 0;
    for (int b = 0; b < nb; ++b) {
        if (bins[b].size() < 6) continue;
        const double r = b * step, u = r / E;
        if (u >= 1.8) continue;
        const double tg = geo_T_lum(s, r, soft);
        if (tg < 0.05) continue;
        std::vector<double> vals(bins[b].begin(), bins[b].end());
        const double y = std::log(std::max(1e-4, median(vals)) / tg);
        double basis[G_KNOTS];
        for (int k = 0; k < G_KNOTS; ++k) {
            float e[G_KNOTS] = {0};
            e[k] = 1;
            basis[k] = diffraction_g(e, u);
        }
        const double w = double(bins[b].size());
        for (int i = 0; i < G_KNOTS; ++i) {
            rhs[i] += w * basis[i] * y;
            for (int j = 0; j < G_KNOTS; ++j) A[i * G_KNOTS + j] += w * basis[i] * basis[j];
        }
        ++used;
    }
    if (used < 8) return out;
    // smoothing: lambda * sum (g[k-1] - 2 g[k] + g[k+1])^2, scaled to the data weight
    double tr = 0;
    for (int i = 0; i < G_KNOTS; ++i) tr += A[i * G_KNOTS + i];
    const double lam = 0.02 * tr / G_KNOTS;
    for (int k = 1; k + 1 < G_KNOTS; ++k) {
        const int idx[3] = {k - 1, k, k + 1};
        const double c[3] = {1, -2, 1};
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) A[idx[i] * G_KNOTS + idx[j]] += lam * c[i] * c[j];
    }
    for (int i = 0; i < G_KNOTS; ++i) A[i * G_KNOTS + i] += 1e-9 * (tr + 1);
    if (!solve_n(A, rhs, G_KNOTS)) return out;
    for (int k = 0; k < G_KNOTS; ++k) out.g[k] = rhs[k];
    out.ok = true;
    return out;
}

// ---------------------------------------------------------------- Precise
bool fit_precise(const Samples& S, Spot& s) {
    const double step = std::max(1.0, S.E / 30.0);
    const int nb = int(std::ceil(2.0 * S.E / step)) + 1;
    std::vector<std::vector<int>> bins(nb);
    for (size_t k = 0; k < S.d.size(); ++k) {
        const int b = int(S.d[k] / step + 0.5);
        if (b < nb) bins[b].push_back(int(k));
    }
    std::vector<float> prof(size_t(nb) * 3 * PROF_NH, 0.0f);
    for (int b = 0; b < nb; ++b)
        for (int c = 0; c < 3; ++c) {
            // merge thin central bins with their neighbours
            std::vector<int> ks = bins[b];
            if (ks.size() < 24) {
                if (b > 0) ks.insert(ks.end(), bins[b - 1].begin(), bins[b - 1].end());
                if (b + 1 < nb) ks.insert(ks.end(), bins[b + 1].begin(), bins[b + 1].end());
            }
            float* P = &prof[(size_t(b) * 3 + c) * PROF_NH];
            if (ks.empty()) { P[0] = 1; continue; }
            std::vector<double> vals;
            for (int k : ks) vals.push_back(S.r[k][c]);
            const double med = median(vals);
            std::vector<double> ad;
            for (double x : vals) ad.push_back(std::fabs(x - med));
            const double mad = std::max(1e-5, 1.4826 * median(ad));
            // harmonics only where there are enough pixels around the ring
            const int nh = ks.size() >= 40 ? PROF_NH : 1;
            std::vector<double> A(size_t(nh) * nh, 0.0), rhs(nh, 0.0);
            double sw = 0, swr2 = 0;
            for (size_t q = 0; q < ks.size(); ++q) {
                const int k = ks[q];
                const double u = (S.r[k][c] - med) / (4.685 * mad);
                if (std::fabs(u) >= 1) continue;                     // texture crossing the ring
                const double tuk = (1 - u * u) * (1 - u * u);
                // photon noise: weight by the ring's EXPECTED level (weighting by the pixel's own
                // value biases the mean towards brighter pixels); uniform within a ring
                const double w = tuk * std::max(0.05, med);
                const double dd = std::max(1e-6f, S.d[k]);
                const double cs = S.dx[k] / dd, sn = S.dy[k] / dd;
                const double basis[PROF_NH] = {1, cs, sn, cs * cs - sn * sn, 2 * cs * sn};
                for (int i = 0; i < nh; ++i) {
                    rhs[i] += w * basis[i] * S.r[k][c];
                    for (int j = 0; j < nh; ++j) A[size_t(i) * nh + j] += w * basis[i] * basis[j];
                }
                sw += w;
                swr2 += w * S.r[k][c] * S.r[k][c];
            }
            std::vector<double> inv;
            std::vector<double> A2 = A;
            if (sw <= 0 || !solve_n(A2, rhs, nh, &inv)) { P[0] = float(med); continue; }
            // residual variance -> standard errors -> shrink insignificant harmonics
            double chi = swr2;
            {
                std::vector<double> Ax(nh, 0.0);
                for (int i = 0; i < nh; ++i) for (int j = 0; j < nh; ++j) Ax[i] += A[size_t(i) * nh + j] * rhs[j];
                double xAx = 0, xb = 0;
                for (int i = 0; i < nh; ++i) xAx += rhs[i] * Ax[i];
                // chi = sum w r^2 - 2 x.b + x A x, with b = A x at the solution: sum w r^2 - x A x
                chi = std::max(0.0, swr2 - xAx);
                (void)xb;
            }
            const double s2 = chi / std::max(1.0, double(ks.size()) - nh);
            P[0] = float(rhs[0]);
            for (int h = 1; h < nh; ++h) {
                const double se = std::sqrt(std::max(1e-30, s2 * inv[h]));
                const double t = rhs[h] / se;
                P[h] = float(rhs[h] * std::max(0.0, 1.0 - 4.0 / (t * t)));
            }
        }
    // radial smoothing (3-tap) of every coefficient, then taper to identity between 1.7E and 2E
    std::vector<float> sm(prof);
    for (int b = 1; b + 1 < nb; ++b)
        for (int q = 0; q < 3 * PROF_NH; ++q)
            sm[size_t(b) * 3 * PROF_NH + q] = 0.25f * prof[size_t(b - 1) * 3 * PROF_NH + q] + 0.5f * prof[size_t(b) * 3 * PROF_NH + q] +
                                             0.25f * prof[size_t(b + 1) * 3 * PROF_NH + q];
    for (int b = 0; b < nb; ++b) {
        const double t = std::clamp((b * step - 1.7 * S.E) / (0.3 * S.E), 0.0, 1.0);
        for (int c = 0; c < 3; ++c) {
            float* P = &sm[(size_t(b) * 3 + c) * PROF_NH];
            P[0] = float(P[0] * (1 - t) + t);
            for (int h = 1; h < PROF_NH; ++h) P[h] = float(P[h] * (1 - t));
        }
    }
    s.prof = std::move(sm);
    s.prof_step = step;
    return true;
}

// ---------------------------------------------------------------- Heal
bool make_patch(const View& v, int enc, int crop_x, int crop_y, std::vector<Spot>& spots, int i, double soft,
                const std::vector<double>& reach) {
    Spot& s = spots[i];
    const double E = s.a + s.rho + soft;
    const double Rt = std::max(3.0, 1.7 * E + 2.0);          // shadow + diffraction fringe
    const double bw = std::max(4.0, 0.35 * Rt);                 // matching band
    const int W = v.w, H = v.h;
    auto inside = [&](double cx, double cy, double r) {
        return cx - r + crop_x >= 0 && cy - r + crop_y >= 0 && cx + r + crop_x < W - 1 && cy + r + crop_y < H - 1;
    };
    if (!inside(s.x, s.y, Rt + bw)) return false;
    auto lum_log = [&](double x, double y) {
        const int xi = int(x) + crop_x, yi = int(y) + crop_y;
        const float* p = v.row(yi) + xi * v.comps;
        return std::log2(std::max(1e-7, LW[0] * decode(enc, p[0]) + LW[1] * decode(enc, p[1]) + LW[2] * decode(enc, p[2])));
    };
    // band samples (subsampled to ~500)
    std::vector<std::pair<float, float>> band;
    const int stepb = std::max(1, int(std::sqrt((3.14159 * ((Rt + bw) * (Rt + bw) - Rt * Rt)) / 500.0)));
    for (int dy = -int(Rt + bw); dy <= int(Rt + bw); dy += stepb)
        for (int dx = -int(Rt + bw); dx <= int(Rt + bw); dx += stepb) {
            const double d = std::hypot(dx + 0.5, dy + 0.5);
            if (d >= Rt && d <= Rt + bw) band.push_back({float(dx), float(dy)});
        }
    if (band.size() < 16) return false;
    std::vector<double> tl(band.size());
    for (size_t k = 0; k < band.size(); ++k) tl[k] = lum_log(s.x + band[k].first, s.y + band[k].second);
    // candidate sources on three rings, clear of every other shadow
    double best = 1e30, bx = 0, by = 0;
    for (double Dm : {2.4, 3.3, 4.3})
        for (int a = 0; a < 24; ++a) {
            const double ang = a * 2 * 3.14159265358979 / 24 + (Dm > 3 ? 0.13 : 0.0);
            const double cx = s.x + Dm * Rt * std::cos(ang), cy = s.y + Dm * Rt * std::sin(ang);
            if (!inside(cx, cy, Rt + bw)) continue;
            bool clean = true;
            for (size_t j = 0; j < spots.size() && clean; ++j)
                if (int(j) != i && std::hypot(spots[j].x - cx, spots[j].y - cy) < Rt + bw + reach[j]) clean = false;
            if (!clean) continue;
            double m = 0;
            std::vector<double> sl(band.size());
            for (size_t k = 0; k < band.size(); ++k) { sl[k] = lum_log(cx + band[k].first, cy + band[k].second); m += tl[k] - sl[k]; }
            m /= double(band.size());
            double ssd = 0;
            for (size_t k = 0; k < band.size(); ++k) { const double e = tl[k] - sl[k] - m; ssd += e * e; }
            ssd = ssd / double(band.size()) + 1e-6 * Dm;   // slight preference for near sources
            if (ssd < best) { best = ssd; bx = cx; by = cy; }
        }
    if (best >= 1e29) return false;
    const double ox = bx - s.x, oy = by - s.y;
    // Boundary difference (target - source, log2, per channel) on a ring just outside
    // Rt, as a low-order Fourier series fitted robustly; its harmonic extension
    // (a_n r^n cos n.th ...) is the smooth correction inside. (A per-angle average
    // carries the ring's grain into the patch as blotches.)
    auto logc = [&](double x, double y, int c) {
        const float* p = v.row(int(y) + crop_y) + (int(x) + crop_x) * v.comps;
        return std::log2(std::max(1e-7f, decode(enc, p[c])));
    };
    const int NF = 3, NC = 2 * NF + 1;
    const double r0 = Rt, r1 = Rt + std::max(4.0, 0.25 * Rt);
    struct RS { double f[7]; double dl[3]; };
    std::vector<RS> ring;
    for (int dy = -int(r1 + 1); dy <= int(r1 + 1); ++dy)
        for (int dx = -int(r1 + 1); dx <= int(r1 + 1); ++dx) {
            const double d = std::hypot(dx + 0.5, dy + 0.5);
            if (d < r0 || d > r1) continue;
            const double th = std::atan2(dy + 0.5, dx + 0.5);
            RS q;
            q.f[0] = 1;
            for (int n = 1; n <= NF; ++n) { q.f[2 * n - 1] = std::cos(n * th); q.f[2 * n] = std::sin(n * th); }
            for (int c = 0; c < 3; ++c) q.dl[c] = logc(s.x + dx, s.y + dy, c) - logc(bx + dx, by + dy, c);
            ring.push_back(q);
        }
    if (ring.size() < size_t(8 * NC)) return false;
    double coef[3][7] = {{0}};
    for (int c = 0; c < 3; ++c) {
        std::vector<double> w(ring.size(), 1.0), res(ring.size());
        for (int it = 0; it < 3; ++it) {
            std::vector<double> A(size_t(NC) * NC, 0.0), rhs(NC, 0.0);
            double sw = 0;
            for (size_t k = 0; k < ring.size(); ++k) {
                if (w[k] <= 0) continue;
                sw += w[k];
                for (int i2 = 0; i2 < NC; ++i2) {
                    rhs[i2] += w[k] * ring[k].f[i2] * ring[k].dl[c];
                    for (int j2 = 0; j2 < NC; ++j2) A[size_t(i2) * NC + j2] += w[k] * ring[k].f[i2] * ring[k].f[j2];
                }
            }
            for (int j2 = 1; j2 < NC; ++j2) A[size_t(j2) * NC + j2] += 1e-3 * sw;   // mild shrink of the harmonics
            if (sw <= 0 || !solve_n(A, rhs, NC)) break;
            for (int j2 = 0; j2 < NC; ++j2) coef[c][j2] = rhs[j2];
            for (size_t k = 0; k < ring.size(); ++k) {
                double e = ring[k].dl[c];
                for (int j2 = 0; j2 < NC; ++j2) e -= coef[c][j2] * ring[k].f[j2];
                res[k] = std::fabs(e);
            }
            std::vector<double> tmp(res);
            const double sc = std::max(1e-4, 4.685 * 1.4826 * median(tmp));
            for (size_t k = 0; k < ring.size(); ++k) { const double u = res[k] / sc; w[k] = u < 1 ? (1 - u * u) * (1 - u * u) : 0.0; }
        }
    }
    // patch: source + harmonic extension of the boundary difference
    const double R = Rt + 2;                                    // 2 px feather outside Rt
    s.px0 = int(std::floor(s.x - R)); s.py0 = int(std::floor(s.y - R));
    s.pw = int(std::ceil(s.x + R)) - s.px0 + 1; s.ph = int(std::ceil(s.y + R)) - s.py0 + 1;
    s.patch.assign(size_t(s.pw) * s.ph * 4, 0.0f);
    for (int yy = 0; yy < s.ph; ++yy)
        for (int xx = 0; xx < s.pw; ++xx) {
            const double px = s.px0 + xx + 0.5, py = s.py0 + yy + 0.5;
            const double dx = px - s.x, dy = py - s.y, d = std::hypot(dx, dy);
            if (d > R) continue;
            const double alpha = d <= Rt ? 1.0 : std::clamp((R - d) / (R - Rt), 0.0, 1.0);
            const double rr = std::min(d / Rt, 1.0);
            const double th = std::atan2(dy, dx);
            double corr[3];
            for (int c = 0; c < 3; ++c) {
                corr[c] = coef[c][0];
                double rn = 1;
                for (int n = 1; n <= NF; ++n) {
                    rn *= rr;
                    corr[c] += rn * (coef[c][2 * n - 1] * std::cos(n * th) + coef[c][2 * n] * std::sin(n * th));
                }
            }
            float* o = &s.patch[(size_t(yy) * s.pw + xx) * 4];
            const int sx = int(std::floor(px + ox)) + crop_x, sy = int(std::floor(py + oy)) + crop_y;
            const float* sp = v.row(std::clamp(sy, 0, H - 1)) + std::clamp(sx, 0, W - 1) * v.comps;
            for (int c = 0; c < 3; ++c) {
                const double lin = std::exp2(std::log2(std::max(1e-7f, decode(enc, sp[c]))) + corr[c]);
                o[c] = encode(enc, float(lin));
            }
            o[3] = float(alpha);
        }
    s.patch_r = R;
    return true;
}

}  // namespace

void prepare_removal(const View& v, int enc, int crop_x, int crop_y, std::vector<Spot>& spots, double soft, int method) {
    const int n = int(spots.size());
    std::vector<FastFit> ff(n);
    std::vector<char> clear(n, 0);
    for (Spot& s : spots) { s.has_g = false; for (float& x : s.g) x = 0; s.prof.clear(); s.patch.clear(); s.patch_r = 0; }
    parallel_for(0, n, [&](int a, int b) {
        for (int i = a; i < b; ++i) {
            if (crowded(spots, i, 3.0 * (spots[i].a + spots[i].rho + soft))) continue;
            Samples S = sample_spot(v, enc, crop_x, crop_y, spots[i], soft, 2.0, 2.2, 3.0);
            if (!S.ok) continue;
            ff[i] = fit_fast(S, spots[i], soft);
            clear[i] = spots[i].contrast >= 8 && spots[i].depth >= 0.02;
            if (method == RM_PRECISE && clear[i]) fit_precise(S, spots[i]);
        }
    }, 1);
    // Fast: faint spots borrow the photo's median diffraction curve (relative to depth)
    double med_rel[G_KNOTS] = {0};
    {
        std::vector<double> col[G_KNOTS];
        for (int i = 0; i < n; ++i)
            if (ff[i].ok && clear[i] && ff[i].D > 0.01)
                for (int k = 0; k < G_KNOTS; ++k) col[k].push_back(ff[i].g[k] / ff[i].D);
        for (int k = 0; k < G_KNOTS; ++k) med_rel[k] = col[k].empty() ? 0.0 : median(col[k]);
    }
    for (int i = 0; i < n; ++i) {
        Spot& s = spots[i];
        const double D = 1.0 - geo_T_lum(s, 0, soft);
        const double w = ff[i].ok ? std::clamp((s.contrast - 3.0) / 10.0, 0.0, 1.0) : 0.0;
        bool any = false;
        for (int k = 0; k < G_KNOTS; ++k) {
            const double own = ff[i].ok && ff[i].D > 1e-3 ? ff[i].g[k] / ff[i].D : med_rel[k];
            s.g[k] = float(std::clamp(D * (w * own + (1 - w) * med_rel[k]), -0.7, 0.7));
            any |= s.g[k] != 0;
        }
        s.has_g = any;
    }
    std::vector<double> reach(n);
    for (int i = 0; i < n; ++i) reach[i] = std::max(spot_reach(spots[i], soft), 1.7 * (spots[i].a + spots[i].rho + soft) + 2.0);
    if (method == RM_HEAL)
        parallel_for(0, n, [&](int a, int b) {
            for (int i = a; i < b; ++i) make_patch(v, enc, crop_x, crop_y, spots, i, soft, reach);
        }, 1);
}

}  // namespace sd
