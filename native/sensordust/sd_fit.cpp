// Robust fit of one dust shadow: circle-overlap model x per-channel plane background,
// in log2 space, Levenberg-Marquardt over the 7 shape parameters with the planes
// solved exactly at every step (variable projection), IRLS (Tukey) against texture.
#include "sd_core.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace sd {

namespace {

const float LW[3] = {0.2126f, 0.7152f, 0.0722f};
const int NP = 7;   // cx, cy, ln a, ln rho, q_r, q_g, q_b   (k = sigmoid(q))

inline double sigm(double q) { return 1.0 / (1.0 + std::exp(-q)); }
inline double logit(double k) { k = std::clamp(k, 1e-4, 1 - 1e-4); return std::log(k / (1 - k)); }

struct Patch {
    int n = 0;
    double scale = 1;       // full-res px per patch px (2^level)
    double ox = 0, oy = 0;  // patch-centre coordinates (level px), plane origin
    std::vector<float> X, Y, lum, sig;   // centre coords (level px), log2 lum, noise sigma (log2)
    std::vector<std::array<float, 3>> v; // log2 per channel
    std::vector<float> w0;  // base weight (near-black pixels count little)
    int gw = 0, gh = 0;     // the patch is a gw x gh grid, row-major
};

// Radial profile table of spot_frac for the current (a, rho, soft).
struct Profile {
    double step = 0, reach = 0;
    std::vector<double> t;
    void build(double a, double rho, double soft) {
        reach = a + rho + soft + 0.5;
        const int N = 128;   // linear interpolation: ~0.1 px steps at fitting resolution
        step = reach / N;
        t.resize(N + 2);
        for (int i = 0; i <= N + 1; ++i) t[i] = spot_frac(i * step, a, rho, soft);
    }
    double operator()(double d) const {
        if (d >= reach) return 0;
        const double u = d / step;
        const int i = int(u);
        const double f = u - i;
        return t[i] * (1 - f) + t[i + 1] * f;
    }
};

struct Problem {
    const Patch& P;
    double soft;              // level px, includes pyramid blur
    double rmax;              // level px
    FitPrior prior;           // in level px
    bool neutral_prior = true;
    std::vector<float> w;     // current IRLS weights x w0 / sigma^2  (per pixel, per channel)
    std::array<double, 3> chs = {1, 1, 1};   // robust scale per channel

    explicit Problem(const Patch& p) : P(p) {}

    void unpack(const double* th, double& cx, double& cy, double& a, double& rho, double k[3]) const {
        cx = th[0]; cy = th[1];
        a = std::clamp(std::exp(th[2]), 0.15, rmax);
        rho = std::clamp(std::exp(th[3]), 0.02, rmax);
        for (int c = 0; c < 3; ++c) k[c] = sigm(th[4 + c]);
    }

    // Residuals (normalised) for parameters th; if g_out, also store the model dip.
    // with_dip=false evaluates the plane-only model (k = 0).
    void residuals(const double* th, std::vector<double>& r, bool with_dip = true,
                   std::vector<std::array<float, 3>>* resid_raw = nullptr) const {
        double cx, cy, a, rho, k[3];
        unpack(th, cx, cy, a, rho, k);
        Profile prof;
        prof.build(a, rho, soft);
        const int n = P.n;
        std::vector<std::array<float, 3>> t(P.v);
        if (with_dip) {
            const double reach = prof.reach;
            for (int i = 0; i < n; ++i) {
                const double dx = P.X[i] - cx, dy = P.Y[i] - cy;
                if (std::fabs(dx) >= reach || std::fabs(dy) >= reach) continue;
                const double f = prof(std::sqrt(dx * dx + dy * dy));
                if (f <= 0) continue;
                for (int c = 0; c < 3; ++c) t[i][c] = float(P.v[i][c] - std::log2(std::max(1.0 - k[c] * f, 1e-3)));
            }
        }
        r.assign(size_t(n) * 3, 0.0);
        for (int c = 0; c < 3; ++c) {
            // weighted plane fit of t (background) per channel
            double S[3][3] = {{0}}, b[3] = {0};
            for (int i = 0; i < n; ++i) {
                const double wi = w[size_t(i) * 3 + c];
                if (wi <= 0) continue;
                const double x = P.X[i] - P.ox, y = P.Y[i] - P.oy;
                const double f3[3] = {1, x, y};
                for (int p = 0; p < 3; ++p) {
                    b[p] += wi * f3[p] * t[i][c];
                    for (int q = 0; q < 3; ++q) S[p][q] += wi * f3[p] * f3[q];
                }
            }
            double beta[3] = {0, 0, 0};
            {
                // 3x3 solve (Cramer) with a tiny ridge on the slopes
                S[1][1] += 1e-9; S[2][2] += 1e-9;
                const double det = S[0][0] * (S[1][1] * S[2][2] - S[1][2] * S[2][1]) -
                                   S[0][1] * (S[1][0] * S[2][2] - S[1][2] * S[2][0]) +
                                   S[0][2] * (S[1][0] * S[2][1] - S[1][1] * S[2][0]);
                if (std::fabs(det) > 1e-30) {
                    for (int col = 0; col < 3; ++col) {
                        double M[3][3];
                        for (int p = 0; p < 3; ++p)
                            for (int q = 0; q < 3; ++q) M[p][q] = (q == col) ? b[p] : S[p][q];
                        beta[col] = (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) -
                                     M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) +
                                     M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0])) / det;
                    }
                }
            }
            for (int i = 0; i < n; ++i) {
                const double x = P.X[i] - P.ox, y = P.Y[i] - P.oy;
                const double e = t[i][c] - (beta[0] + beta[1] * x + beta[2] * y);
                r[size_t(i) * 3 + c] = e * std::sqrt(std::max(0.0f, w[size_t(i) * 3 + c]));
                if (resid_raw) (*resid_raw)[i][c] = float(e);
            }
        }
        if (!with_dip) return;
        // priors (already in sigma units)
        if (prior.use) {
            r.push_back((cx - prior.x) / prior.pos_sigma);
            r.push_back((cy - prior.y) / prior.pos_sigma);
            if (prior.a_sigma > 0) r.push_back((std::log(a) - std::log(prior.a)) / prior.a_sigma);
            if (prior.rho_sigma > 0) r.push_back((std::log(rho) - std::log(prior.rho)) / prior.rho_sigma);
            if (prior.k_sigma > 0)
                for (int c = 0; c < 3; ++c) r.push_back((k[c] - prior.k[c]) / prior.k_sigma);
        }
        if (neutral_prior) {
            const double km = (k[0] + k[1] + k[2]) / 3;
            for (int c = 0; c < 3; ++c) r.push_back((k[c] - km) / 0.3);
        }
    }

    double cost(const double* th) const {
        std::vector<double> r;
        residuals(th, r);
        double s = 0;
        for (double e : r) s += e * e;
        return s;
    }
};

// Levenberg-Marquardt; returns final cost, fills JtJ (for uncertainties).
double lm(const Problem& pb, double* th, int iters, double JtJ_out[NP][NP]) {
    const double hstep[NP] = {0.02, 0.02, 0.01, 0.01, 0.02, 0.02, 0.02};
    std::vector<double> r0, r1;
    pb.residuals(th, r0);
    double c0 = 0;
    for (double e : r0) c0 += e * e;
    double lambda = 1e-2;
    double A[NP][NP], g[NP];
    for (int it = 0; it < iters; ++it) {
        // Jacobian by forward differences
        std::vector<std::vector<double>> J(NP);
        for (int j = 0; j < NP; ++j) {
            double t2[NP];
            std::copy(th, th + NP, t2);
            t2[j] += hstep[j];
            pb.residuals(t2, r1);
            const size_t m = std::min(r1.size(), r0.size());
            J[j].resize(m);
            for (size_t i = 0; i < m; ++i) J[j][i] = (r1[i] - r0[i]) / hstep[j];
        }
        const size_t m = J[0].size();
        for (int p = 0; p < NP; ++p) {
            g[p] = 0;
            for (size_t i = 0; i < m; ++i) g[p] += J[p][i] * r0[i];
            for (int q = p; q < NP; ++q) {
                double s = 0;
                for (size_t i = 0; i < m; ++i) s += J[p][i] * J[q][i];
                A[p][q] = A[q][p] = s;
            }
        }
        if (JtJ_out) for (int p = 0; p < NP; ++p) for (int q = 0; q < NP; ++q) JtJ_out[p][q] = A[p][q];
        bool improved = false;
        for (int tries = 0; tries < 8; ++tries) {
            // solve (A + lambda diag A) d = -g by Gaussian elimination
            double M[NP][NP + 1];
            for (int p = 0; p < NP; ++p) {
                for (int q = 0; q < NP; ++q) M[p][q] = A[p][q] + (p == q ? lambda * (A[p][p] + 1e-9) : 0.0);
                M[p][NP] = -g[p];
            }
            bool sing = false;
            for (int p = 0; p < NP; ++p) {
                int piv = p;
                for (int q = p + 1; q < NP; ++q) if (std::fabs(M[q][p]) > std::fabs(M[piv][p])) piv = q;
                if (std::fabs(M[piv][p]) < 1e-18) { sing = true; break; }
                if (piv != p) for (int q = 0; q <= NP; ++q) std::swap(M[p][q], M[piv][q]);
                for (int q = p + 1; q < NP; ++q) {
                    const double f = M[q][p] / M[p][p];
                    for (int s = p; s <= NP; ++s) M[q][s] -= f * M[p][s];
                }
            }
            if (sing) { lambda *= 10; continue; }
            double d[NP];
            for (int p = NP - 1; p >= 0; --p) {
                double s = M[p][NP];
                for (int q = p + 1; q < NP; ++q) s -= M[p][q] * d[q];
                d[p] = s / M[p][p];
            }
            // keep steps sane
            for (int p = 0; p < 2; ++p) d[p] = std::clamp(d[p], -3.0, 3.0);
            for (int p = 2; p < NP; ++p) d[p] = std::clamp(d[p], -1.5, 1.5);
            double t2[NP];
            for (int p = 0; p < NP; ++p) t2[p] = th[p] + d[p];
            pb.residuals(t2, r1);
            double c1 = 0;
            for (double e : r1) c1 += e * e;
            if (c1 < c0) {
                std::copy(t2, t2 + NP, th);
                const double rel = (c0 - c1) / std::max(c0, 1e-30);
                r0.swap(r1);
                c0 = c1;
                lambda = std::max(lambda / 3, 1e-7);
                improved = true;
                if (rel < 1e-7) return c0;
                break;
            }
            lambda *= 4;
        }
        if (!improved) break;
    }
    return c0;
}

// Robust scale (MAD) of the normalised residuals of one channel.
double robust_scale(const std::vector<std::array<float, 3>>& e, const Patch& P, int c) {
    std::vector<double> a;
    a.reserve(P.n);
    for (int i = 0; i < P.n; ++i)
        if (P.w0[i] > 0) a.push_back(std::fabs(e[i][c]) / std::max(1e-6f, P.sig[i]));
    if (a.size() < 8) return 1;
    return std::max(0.5, 1.4826 * median(a));
}

bool gather_patch(const View& v, int enc, const Frame& f, int lvl, double cxf, double cyf, int half, Patch& P) {
    const double s = std::ldexp(1.0, lvl);
    P.scale = s;
    const int W = lvl == 0 ? f.full_w : f.lin[lvl].w;
    const int H = lvl == 0 ? f.full_h : f.lin[lvl].h;
    const double cx = cxf / s, cy = cyf / s;
    const int x0 = std::max(0, int(std::floor(cx)) - half), x1 = std::min(W, int(std::floor(cx)) + half + 1);
    const int y0 = std::max(0, int(std::floor(cy)) - half), y1 = std::min(H, int(std::floor(cy)) + half + 1);
    if (x1 - x0 < 5 || y1 - y0 < 5) return false;
    P.ox = cx; P.oy = cy;
    P.gw = x1 - x0; P.gh = y1 - y0;
    const int n = (x1 - x0) * (y1 - y0);
    P.n = n;
    P.X.resize(n); P.Y.resize(n); P.lum.resize(n); P.sig.resize(n); P.v.resize(n); P.w0.resize(n);
    const float eps = float(f.eps);
    const NoiseProfile& np = f.noise[lvl];
    int i = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x, ++i) {
            float rgb[3];
            bool clipped = false;
            if (lvl == 0) {
                const float* p = v.row(f.crop_y + y) + (f.crop_x + x) * v.comps;
                clipped = enc != ENC_LINEAR && (p[0] >= 0.998f || p[1] >= 0.998f || p[2] >= 0.998f);
                for (int c = 0; c < 3; ++c) rgb[c] = decode(enc, p[c]);
            } else {
                const float* p = f.lin[lvl].px(x, y);
                for (int c = 0; c < 3; ++c) rgb[c] = p[c];
                clipped = f.clip[lvl].at(x, y) > 0.0f;
            }
            P.X[i] = float(x + 0.5); P.Y[i] = float(y + 0.5);
            const float Y = std::max(0.0f, LW[0] * rgb[0] + LW[1] * rgb[1] + LW[2] * rgb[2]);
            P.lum[i] = std::log2(Y + eps);
            for (int c = 0; c < 3; ++c) P.v[i][c] = std::log2(std::max(rgb[c], 0.0f) + eps);
            P.sig[i] = float(std::max(1e-4, np.at(P.lum[i])));
            // Pixels near the luminance floor carry no multiplicative information.
            // Clipped highlights are kept: a clipped background is constant, and the dust
            // still darkens it multiplicatively (dividing by T takes it back to the clip).
            (void)clipped;
            P.w0[i] = Y < 2 * eps ? 0.05f : 1.0f;
        }
    return true;
}

}  // namespace

bool swapped_reading(const Spot& s, Spot& out) {
    out = s;
    out.a = s.rho;
    out.rho = s.a;
    const double r2 = (s.a * s.a) / std::max(1e-12, s.rho * s.rho);
    for (int c = 0; c < 3; ++c) {
        out.k[c] = s.k[c] * r2;
        if (out.k[c] > 1.0) return false;
    }
    return true;
}

FitResult fit_spot(const View& v, int enc, const Frame& f, double x, double y, double r_hint, double soft,
                   const FitPrior& prior_full, int force_level) {
    FitResult out;
    r_hint = std::max(r_hint, 1.0);
    int lvl = force_level >= 0 ? force_level : std::max(0, int(std::floor(std::log2(r_hint / 5.0))));
    lvl = std::min(lvl, f.levels() - 1);
    const double s = std::ldexp(1.0, lvl);
    const double R = r_hint / s;
    const int half = int(std::clamp(std::ceil(2.4 * R + 3), 7.0, 28.0));
    Patch P;
    if (!gather_patch(v, enc, f, lvl, x, y, half, P)) return out;

    Problem pb(P);
    const double soft_l = soft / s;
    pb.soft = lvl == 0 ? soft_l : std::sqrt(soft_l * soft_l + 0.58 * 0.58);
    pb.rmax = std::max(3.0, 2.2 * half);
    // Priors in level px. A weak position prior is always on: the fit must stay on
    // the dip it was started on, not wander onto a neighbour.
    pb.prior = prior_full;
    pb.prior.use = true;
    if (!prior_full.use) {
        pb.prior.x = x / s; pb.prior.y = y / s; pb.prior.pos_sigma = std::max(1.0, 0.6 * R);
        pb.prior.a_sigma = 0; pb.prior.rho_sigma = 0; pb.prior.k_sigma = 0;
    } else {
        pb.prior.x = prior_full.x / s; pb.prior.y = prior_full.y / s;
        pb.prior.pos_sigma = std::max(0.25, prior_full.pos_sigma / s);
        pb.prior.a = prior_full.a / s; pb.prior.rho = prior_full.rho / s;
    }
    pb.w.assign(size_t(P.n) * 3, 0.0f);
    for (int i = 0; i < P.n; ++i)
        for (int c = 0; c < 3; ++c) pb.w[size_t(i) * 3 + c] = P.w0[i] / (P.sig[i] * P.sig[i]);

    // Initial depth from the data: centre vs ring of the luminance.
    double depth0;
    {
        double sc = 0, nc = 0, sr = 0, nr = 0;
        for (int i = 0; i < P.n; ++i) {
            if (P.w0[i] <= 0) continue;
            const double d = std::hypot(P.X[i] - x / s, P.Y[i] - y / s);
            if (d < 0.5 * R) { sc += P.lum[i]; nc += 1; }
            else if (d > 1.3 * R && d < 2.2 * R) { sr += P.lum[i]; nr += 1; }
        }
        const double c = (nc > 0 && nr > 0) ? sr / nr - sc / nc : 0.02;
        depth0 = std::clamp(1.0 - std::exp2(-c), 0.004, 0.95);
    }

    // Two starts (hard and soft regime), each with IRLS; keep the cheaper.
    double best[NP], best_cost = 1e300, best_JtJ[NP][NP];
    std::vector<float> best_w;
    std::array<double, 3> best_chs{};
    const double starts[2][3] = {
        // a, rho, k
        {0.9 * R, 0.35 * R, depth0},
        {0.45 * R, 1.0 * R, std::min(0.98, depth0 * 1.0 / (0.45 * 0.45))},
    };
    for (int st = 0; st < 2; ++st) {
        double th[NP] = {pb.prior.x, pb.prior.y, std::log(std::max(0.2, starts[st][0])),
                         std::log(std::max(0.05, starts[st][1])), 0, 0, 0};
        for (int c = 0; c < 3; ++c) th[4 + c] = logit(starts[st][2]);
        if (st == 0 && prior_full.seeded) {
            th[2] = std::log(std::max(0.2, prior_full.seed_a / s));
            th[3] = std::log(std::max(0.05, prior_full.seed_rho / s));
            for (int c = 0; c < 3; ++c) th[4 + c] = logit(prior_full.seed_k[c]);
        } else if (prior_full.use) {
            if (prior_full.a_sigma > 0) th[2] = std::log(std::max(0.2, pb.prior.a));
            if (prior_full.rho_sigma > 0) th[3] = std::log(std::max(0.05, pb.prior.rho));
            if (prior_full.k_sigma > 0) for (int c = 0; c < 3; ++c) th[4 + c] = logit(prior_full.k[c]);
        }
        // reset weights
        for (int i = 0; i < P.n; ++i)
            for (int c = 0; c < 3; ++c) pb.w[size_t(i) * 3 + c] = P.w0[i] / (P.sig[i] * P.sig[i]);
        pb.chs = {1, 1, 1};
        double JtJ[NP][NP];
        double cst = 0;
        std::vector<std::array<float, 3>> e(P.n);
        std::vector<double> rr;
        for (int irls = 0; irls < 2; ++irls) {
            cst = lm(pb, th, 8, JtJ);
            pb.residuals(th, rr, true, &e);
            // Tukey weights on residual / (scale * sigma)
            for (int c = 0; c < 3; ++c) pb.chs[c] = robust_scale(e, P, c);
            const double tk = irls == 0 ? 6.0 : 4.685;
            for (int i = 0; i < P.n; ++i)
                for (int c = 0; c < 3; ++c) {
                    const double sc = pb.chs[c] * P.sig[i];
                    const double u = e[i][c] / (tk * sc);
                    const double tw = std::fabs(u) < 1 ? (1 - u * u) * (1 - u * u) : 0.0;
                    pb.w[size_t(i) * 3 + c] = float(P.w0[i] * tw / (sc * sc));
                }
        }
        cst = lm(pb, th, 12, JtJ);
        // Final weights from the FINAL residuals. Weights left over from an earlier,
        // poorer iterate can mark the dust itself as an outlier, and the
        // significance measured with them then reads ~0 on a perfect fit.
        pb.residuals(th, rr, true, &e);
        for (int c = 0; c < 3; ++c) pb.chs[c] = robust_scale(e, P, c);
        for (int i = 0; i < P.n; ++i)
            for (int c = 0; c < 3; ++c) {
                const double sc = pb.chs[c] * P.sig[i];
                const double u = e[i][c] / (4.685 * sc);
                const double tw = std::fabs(u) < 1 ? (1 - u * u) * (1 - u * u) : 0.0;
                pb.w[size_t(i) * 3 + c] = float(P.w0[i] * tw / (sc * sc));
            }
        cst = lm(pb, th, 6, JtJ);
        // Compare starts on the same footing: unweighted robust loss of raw residuals.
        pb.residuals(th, rr, true, &e);
        double loss = 0;
        for (int i = 0; i < P.n; ++i)
            for (int c = 0; c < 3; ++c) {
                const double u = e[i][c] / (4.685 * std::max(0.5, pb.chs[c]) * P.sig[i]);
                loss += P.w0[i] * (std::fabs(u) < 1 ? 1 - std::pow(1 - u * u, 3) : 1.0);
            }
        (void)cst;
        if (loss < best_cost) {
            best_cost = loss;
            std::copy(th, th + NP, best);
            std::copy(&JtJ[0][0], &JtJ[0][0] + NP * NP, &best_JtJ[0][0]);
            best_w = pb.w;
            best_chs = pb.chs;
        }
    }
    pb.w = best_w;
    pb.chs = best_chs;

    double cx, cy, a, rho, k[3];
    pb.unpack(best, cx, cy, a, rho, k);
    // Significance: chi2 of the plane-only model minus chi2 of the fit, same weights.
    std::vector<double> r_fit, r_flat;
    std::vector<std::array<float, 3>> e(P.n);
    pb.residuals(best, r_fit, true, &e);
    pb.residuals(best, r_flat, false);
    double c_fit = 0, c_flat = 0;
    for (size_t i = 0; i < size_t(P.n) * 3; ++i) { c_fit += r_fit[i] * r_fit[i]; c_flat += r_flat[i] * r_flat[i]; }
    out.chi_gain = std::sqrt(std::max(0.0, c_flat - c_fit));

    // Shape: residual inside the shadow, beyond noise, relative to the dip depth.
    Profile prof;
    prof.build(a, rho, pb.soft);
    const double f0 = prof(0);
    double kl = 0;
    for (int c = 0; c < 3; ++c) kl += LW[c] * k[c];
    const double depth = std::clamp(kl * f0, 0.0, 1.0);
    const double depth_log = -std::log2(std::max(1e-3, 1 - depth));
    // Clutter: robust spread of the luminance residual in the SURROUND (outside the
    // shadow's reach), in log2, at the fit level, where the dip spans a few pixels.
    // depth / clutter is the visibility of the dip against its own neighbourhood;
    // it does not depend on a noise estimate (JPEG noise reduction, heavy texture).
    // The residual is box-smoothed at about a third of the shadow radius first: the
    // eye compares a dip with the surround at the dip's own scale, not with the
    // per-pixel noise it averages away.
    std::vector<double> el(P.n);
    for (int i = 0; i < P.n; ++i) el[i] = LW[0] * e[i][0] + LW[1] * e[i][1] + LW[2] * e[i][2];
    const int rb = std::max(0, int(std::lround(0.35 * (a + rho))));
    std::vector<double> els(el);
    if (rb > 0 && P.gw * P.gh == P.n) {
        std::vector<double> tmp(P.n);
        for (int y = 0; y < P.gh; ++y)
            for (int x = 0; x < P.gw; ++x) {
                double s0 = 0; int c0 = 0;
                for (int u = std::max(0, x - rb); u <= std::min(P.gw - 1, x + rb); ++u) { s0 += el[y * P.gw + u]; ++c0; }
                tmp[y * P.gw + x] = s0 / c0;
            }
        for (int y = 0; y < P.gh; ++y)
            for (int x = 0; x < P.gw; ++x) {
                double s0 = 0; int c0 = 0;
                for (int u = std::max(0, y - rb); u <= std::min(P.gh - 1, y + rb); ++u) { s0 += tmp[u * P.gw + x]; ++c0; }
                els[y * P.gw + x] = s0 / c0;
            }
    }
    std::vector<double> sur, sur_px;
    double se = 0, cnt = 0;
    const double reg = 1.3 * (a + rho) + pb.soft;
    const double reach = a + rho + pb.soft + 1.0;
    for (int i = 0; i < P.n; ++i) {
        if (P.w0[i] <= 0) continue;
        const double d = std::hypot(P.X[i] - cx, P.Y[i] - cy);
        if (d > reach) sur_px.push_back(std::fabs(el[i]));
        if (d > reach + rb) sur.push_back(std::fabs(els[i]));
        if (d > reg) continue;
        se += el[i] * el[i];
        cnt += 1;
    }
    const double clutter = sur.size() >= 12 ? std::max(1e-5, 1.4826 * median(sur)) : 1.0;
    const double clutter_px = sur_px.size() >= 12 ? std::max(1e-5, 1.4826 * median(sur_px)) : 1.0;
    out.shape = cnt > 0 ? std::sqrt(std::max(0.0, se / cnt - clutter_px * clutter_px)) / std::max(1e-4, depth_log) : 9;
    out.sigma = clutter;
    out.contrast = depth_log / clutter;

    // Elongation of the OBSERVED dip (data minus background, above 2x the pixel
    // clutter), second moments about the fitted centre within 1.5x the reach: a
    // shadow is the pupil or particle disc; twigs, cracks and pebbles are not round.
    {
        double sw = 0, mx = 0, my = 0, mxx = 0, myy = 0, mxy = 0;
        const double r2 = 1.5 * reach;
        for (int i = 0; i < P.n; ++i) {
            if (P.w0[i] <= 0) continue;
            const double dx = P.X[i] - cx, dy = P.Y[i] - cy;
            if (dx * dx + dy * dy > r2 * r2) continue;
            const double f = prof(std::sqrt(dx * dx + dy * dy));
            double lt = 0;
            for (int c = 0; c < 3; ++c) lt += LW[c] * std::log2(std::max(1.0 - k[c] * f, 1e-3));
            const double o = -(el[i] + lt) - 2 * clutter_px;
            if (o <= 0) continue;
            sw += o; mx += o * dx; my += o * dy; mxx += o * dx * dx; myy += o * dy * dy; mxy += o * dx * dy;
        }
        if (sw > 0) {
            mx /= sw; my /= sw;
            const double cxx = mxx / sw - mx * mx, cyy = myy / sw - my * my, cxy = mxy / sw - mx * my;
            const double tr = cxx + cyy, dt = std::sqrt(std::max(0.0, 0.25 * (cxx - cyy) * (cxx - cyy) + cxy * cxy));
            const double l1 = 0.5 * tr + dt, l2 = std::max(1e-9, 0.5 * tr - dt);
            out.elong = std::sqrt(l1 / l2);
            out.offset = std::hypot(mx, my) / std::max(0.5, a + rho);
        } else {
            out.elong = 1; out.offset = 0;
        }
    }
    // Achromatic test on the log-dip per channel: dust scales every channel by the
    // same factor, so the dip has the colour of its background. A brown twig on a
    // blue sky does not (and in log-dip terms that stays visible for deep dips,
    // where the opacities themselves all crowd towards 1).
    {
        double D[3];
        for (int c = 0; c < 3; ++c) D[c] = -std::log2(std::max(1e-3, 1.0 - k[c] * f0));
        // Relative to green, with a small floor so a dip present in one channel
        // only (a defect on a clipped highlight) reads as strongly coloured.
        if (std::max({D[0], D[1], D[2]}) > 0.004) {
            const double e0 = 0.002;
            out.chroma_r = std::log((D[0] + e0) / (D[1] + e0));
            out.chroma_b = std::log((D[2] + e0) / (D[1] + e0));
        }
    }

    // Relative uncertainty of rho: sqrt of the ln-rho diagonal of (JtJ)^-1.
    {
        double M[NP][2 * NP];
        for (int p = 0; p < NP; ++p)
            for (int q = 0; q < 2 * NP; ++q) M[p][q] = q < NP ? best_JtJ[p][q] + (p == q ? 1e-9 : 0) : (q - NP == p);
        bool ok = true;
        for (int p = 0; p < NP && ok; ++p) {
            int piv = p;
            for (int q = p + 1; q < NP; ++q) if (std::fabs(M[q][p]) > std::fabs(M[piv][p])) piv = q;
            if (std::fabs(M[piv][p]) < 1e-18) { ok = false; break; }
            for (int q = 0; q < 2 * NP; ++q) std::swap(M[p][q], M[piv][q]);
            const double d = M[p][p];
            for (int q = 0; q < 2 * NP; ++q) M[p][q] /= d;
            for (int r = 0; r < NP; ++r)
                if (r != p) {
                    const double fct = M[r][p];
                    for (int q = 0; q < 2 * NP; ++q) M[r][q] -= fct * M[p][q];
                }
        }
        out.rho_rel_err = ok ? std::sqrt(std::max(0.0, M[3][NP + 3])) : 1.0;
    }

    out.s.x = cx * s; out.s.y = cy * s;
    out.s.a = a * s; out.s.rho = rho * s;
    for (int c = 0; c < 3; ++c) out.s.k[c] = k[c];
    out.s.depth = depth;
    out.s.z = out.chi_gain;
    out.s.shape = out.shape;
    out.s.texture = clutter;
    out.s.contrast = out.contrast;
    out.s.elong = out.elong;
    out.ok = std::isfinite(out.chi_gain) && depth > 0;
    return out;
}

}  // namespace sd
