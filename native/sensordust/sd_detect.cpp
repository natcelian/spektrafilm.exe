// Single-frame detection.
//
// 1. Candidates: at every pyramid level, a centre-minus-ring contrast of log2
//    luminance on box windows, normalised by what noise AND local texture can
//    produce there. Dust is only visible where the surround is smooth, and that
//    is exactly where this test is sensitive; in texture a real shadow is masked
//    for the eye as well as for the detector.
// 2. Validation: each candidate is fitted with the physical model (fit_spot).
//    A shadow must be significant, round and shaped like a circle-overlap
//    profile, and nearly neutral.
// 3. One aperture per frame: all dust sits on the same glass, so every spot in
//    a frame shares one cone radius rho. The well-determined spots vote for it,
//    and every spot is refitted with it: blobs that only fit with their own rho
//    are scene content, not dust.
#include "sd_core.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>

namespace sd {

namespace {

struct Cand {
    double x, y, r;   // full-res px
    double z, c, tex;
    int level;
    double elong = 1;   // cheap pre-fit elongation of the dip (after level: brace init order)
};

struct Thresholds {
    double z_cand, z_fit, shape, z_weak, shape_weak;
    double cand_contrast;   // box contrast / surround clutter, before fitting
    double contrast;        // fitted depth / clutter, confident detection
    double contrast_weak;   // same, album evidence
    double chroma_r, chroma_b;  // |ln| of the log-dip ratios R/G, B/G allowed
    double elong, elong_weak;   // elongation of the observed dip
    double offset;              // dip centroid off the fitted centre, / (a + rho)
};

Thresholds thresholds(double sens) {
    sens = std::clamp(sens, 0.0, 1.0);
    Thresholds t;
    // sensitivity 0.5 -> defaults; 1 -> permissive; 0 -> strict
    const double m = std::pow(2.0, (0.5 - sens) * 1.6);   // 0.57 .. 1.74
    t.z_cand = 4.0 * m;
    t.z_fit = 9.0 * m;
    t.shape = 0.35 / std::sqrt(m);
    t.z_weak = 5.0 * m;
    t.shape_weak = 0.55 / std::sqrt(m);
    t.cand_contrast = 2.2 * m;
    t.contrast = 6.5 * m;
    t.contrast_weak = 2.5 * m;
    t.chroma_r = 0.22 / std::sqrt(m);
    t.chroma_b = 0.30 / std::sqrt(m);
    t.elong = 1.0 + 0.40 / m;
    t.elong_weak = 1.0 + 0.9 / m;
    t.offset = 0.30 / std::sqrt(m);
    return t;
}

void level_candidates(const Frame& f, int l, const DetectParams& p, const Thresholds& th, const std::vector<int>& hs_force, double z_thr,
                      std::vector<Cand>& out, std::mutex& mu) {
    const Img& L = f.lum[l];
    const int W = L.w, H = L.h;
    const double scale = std::ldexp(1.0, l);
    const double long_side = std::max(f.full_w, f.full_h);
    const double rmax = p.max_radius_frac * long_side;
    const NoiseProfile& np = f.noise[l];
    const double min_c = -std::log2(1.0 - std::clamp(p.min_depth, 0.0, 0.9)) * 0.45;
    const int hs_l1[3] = {1, 2, 3}, hs_other[2] = {2, 3};
    const int* hs = l == 1 ? hs_l1 : hs_other;
    const int nh = hs_force.empty() ? (l == 1 ? 3 : 2) : int(hs_force.size());
    for (int hi = 0; hi < nh; ++hi) {
        const int h = hs_force.empty() ? hs[hi] : hs_force[hi];
        const double r_full = (h + 0.5) * scale;
        if (r_full > rmax * 1.2) continue;
        const int hin = h, hgap = h + 1, hout = 2 * h + 2;
        Img Sin, Sgap, Sout;
        box_sum(L, hin, Sin);
        box_sum(L, hgap, Sgap);
        box_sum(L, hout, Sout);
        // Clutter AT THE DIP'S SCALE: the spread, over the ring, of dip-sized box
        // means (gradient removed by a wide box). Pixel-level spread is the wrong
        // yardstick: it counts noise the eye averages away over a large shadow, and
        // correlated noise (demosaic, noise reduction, high ISO) looks like texture.
        Img M(W, H, 1);
        for (int y = 0; y < H; ++y) {
            const int ny = std::min(H - 1, y + hin) - std::max(0, y - hin) + 1;
            for (int x = 0; x < W; ++x) {
                const int nx = std::min(W - 1, x + hin) - std::max(0, x - hin) + 1;
                M.at(x, y) = Sin.at(x, y) / float(nx * ny);
            }
        }
        Img MB;
        const int hb = 3 * hout;
        box_sum(M, hb, MB);
        Img D(W, H, 1), D2(W, H, 1);
        for (int y = 0; y < H; ++y) {
            const int ny = std::min(H - 1, y + hb) - std::max(0, y - hb) + 1;
            for (int x = 0; x < W; ++x) {
                const int nx = std::min(W - 1, x + hb) - std::max(0, x - hb) + 1;
                const float dd = M.at(x, y) - MB.at(x, y) / float(nx * ny);
                D.at(x, y) = dd;
                D2.at(x, y) = dd * dd;
            }
        }
        Img DSg, DSo, DQg, DQo;
        box_sum(D, hgap, DSg);
        box_sum(D, hout, DSo);
        box_sum(D2, hgap, DQg);
        box_sum(D2, hout, DQo);
        Img Z(W, H, 1, 0.0f), Cc(W, H, 1, 0.0f), T(W, H, 1, 0.0f);
        parallel_for(0, H, [&](int y0, int y1) {
            for (int y = y0; y < y1; ++y) {
                const int ny_in = std::min(H - 1, y + hin) - std::max(0, y - hin) + 1;
                const int ny_gap = std::min(H - 1, y + hgap) - std::max(0, y - hgap) + 1;
                const int ny_out = std::min(H - 1, y + hout) - std::max(0, y - hout) + 1;
                for (int x = 0; x < W; ++x) {
                    const int nx_in = std::min(W - 1, x + hin) - std::max(0, x - hin) + 1;
                    const int nx_gap = std::min(W - 1, x + hgap) - std::max(0, x - hgap) + 1;
                    const int nx_out = std::min(W - 1, x + hout) - std::max(0, x - hout) + 1;
                    const double n_in = double(nx_in) * ny_in;
                    const double n_ring = double(nx_out) * ny_out - double(nx_gap) * ny_gap;
                    if (n_ring < 4) continue;
                    const size_t i = size_t(y) * W + x;
                    const double m_in = Sin.d[i] / n_in;
                    const double m_ring = (double(Sout.d[i]) - Sgap.d[i]) / n_ring;
                    const double c = m_ring - m_in;
                    if (c < min_c) continue;
                    const double dm = (double(DSo.d[i]) - DSg.d[i]) / n_ring;
                    const double var_ring = std::max(0.0, (double(DQo.d[i]) - DQg.d[i]) / n_ring - dm * dm);
                    const double sn = np.at(m_ring) / std::sqrt(n_in);   // floor: white noise of a dip-sized mean
                    const double den = std::sqrt(var_ring + sn * sn);
                    Z.d[i] = float(c / std::max(den, 1e-6));
                    Cc.d[i] = float(c);
                    T.d[i] = float(std::sqrt(var_ring));
                }
            }
        });
        // Local maxima of Z (5x5) above threshold.
        std::vector<Cand> local;
        for (int y = 2; y < H - 2; ++y)
            for (int x = 2; x < W - 2; ++x) {
                const float z = Z.at(x, y);
                if (z < z_thr) continue;
                bool mx = true;
                for (int dy = -2; dy <= 2 && mx; ++dy)
                    for (int dx = -2; dx <= 2; ++dx)
                        if ((dx || dy) && Z.at(x + dx, y + dy) > z) { mx = false; break; }
                if (!mx) continue;
                local.push_back({(x + 0.5) * scale, (y + 0.5) * scale, r_full * 1.15, z, Cc.at(x, y), T.at(x, y), l});
            }
        std::lock_guard<std::mutex> lk(mu);
        out.insert(out.end(), local.begin(), local.end());
    }
}

// Robust clutter of an annulus outside each candidate's dip (plane removed, MAD,
// absolute log2 units) -> c.tex. Candidates with too few samples get tex = 1e9.
void measure_surround(const Frame& f, std::vector<Cand>& cs) {
    parallel_for(0, int(cs.size()), [&](int a, int b) {
        std::vector<double> xs, ys, vs, e;
        for (int i = a; i < b; ++i) {
            Cand& c = cs[i];
            c.tex = 1e9;
            const Img& L = f.lum[c.level];
            const double s = std::ldexp(1.0, c.level);
            const double cx = c.x / s, cy = c.y / s, R = c.r / s;
            const double r0 = 1.5 * R + 1, r1 = 2.6 * R + 2;
            // samples are local means over ~R/3, the scale at which the eye compares
            const int hs = std::max(0, int(std::lround(0.35 * R)));
            xs.clear(); ys.clear(); vs.clear();
            for (int y = std::max(0, int(cy - r1)); y <= std::min(L.h - 1, int(cy + r1)); ++y)
                for (int x = std::max(0, int(cx - r1)); x <= std::min(L.w - 1, int(cx + r1)); ++x) {
                    const double d = std::hypot(x + 0.5 - cx, y + 0.5 - cy);
                    if (d < r0 || d > r1) continue;
                    double sum = 0;
                    int n = 0;
                    for (int v2 = std::max(0, y - hs); v2 <= std::min(L.h - 1, y + hs); ++v2)
                        for (int u2 = std::max(0, x - hs); u2 <= std::min(L.w - 1, x + hs); ++u2) { sum += L.at(u2, v2); ++n; }
                    xs.push_back(x + 0.5 - cx); ys.push_back(y + 0.5 - cy); vs.push_back(sum / n);
                }
            if (vs.size() < 12) continue;
            double beta[3];
            plane_fit(xs, ys, vs, beta);
            e.resize(vs.size());
            for (size_t k = 0; k < vs.size(); ++k) e[k] = std::fabs(vs[k] - beta[0] - beta[1] * xs[k] - beta[2] * ys[k]);
            c.tex = std::max(1e-5, 1.4826 * median(e));
            // Cheap elongation of the dip itself (second moments of plane - value over
            // 1.3 R): twigs, cracks and edges are rejected before the costly fit.
            double sw = 0, mx = 0, my = 0, mxx = 0, myy = 0, mxy = 0;
            const double rr = 1.3 * R + 1;
            for (int y = std::max(0, int(cy - rr)); y <= std::min(L.h - 1, int(cy + rr)); ++y)
                for (int x = std::max(0, int(cx - rr)); x <= std::min(L.w - 1, int(cx + rr)); ++x) {
                    const double dx = x + 0.5 - cx, dy = y + 0.5 - cy;
                    if (dx * dx + dy * dy > rr * rr) continue;
                    const double o = beta[0] + beta[1] * dx + beta[2] * dy - L.at(x, y) - 2 * c.tex;
                    if (o <= 0) continue;
                    sw += o; mx += o * dx; my += o * dy; mxx += o * dx * dx; myy += o * dy * dy; mxy += o * dx * dy;
                }
            c.elong = 1;
            if (sw > 0) {
                mx /= sw; my /= sw;
                const double cxx = mxx / sw - mx * mx, cyy = myy / sw - my * my, cxy = mxy / sw - mx * my;
                const double tr = cxx + cyy, dt = std::sqrt(std::max(0.0, 0.25 * (cxx - cyy) * (cxx - cyy) + cxy * cxy));
                c.elong = std::sqrt((0.5 * tr + dt) / std::max(1e-9, 0.5 * tr - dt));
            }
        }
    }, 8);
}

}  // namespace

DetectResult detect(const View& v, int enc, const Frame& f, const DetectParams& p) {
    DetectResult res;
    const Thresholds th = thresholds(p.sensitivity);
    const double long_side = std::max(f.full_w, f.full_h);
    const double soft = p.soft_frac * long_side;
    const double rmax = p.max_radius_frac * long_side;

    const bool timing = std::getenv("SD_DEBUG") != nullptr;
    auto t_last = std::chrono::steady_clock::now();
    auto tick = [&](const char* what) {
        if (!timing) return;
        const auto now = std::chrono::steady_clock::now();
        std::fprintf(stderr, "  [detect] %-28s %7.1f ms\n", what, std::chrono::duration<double, std::milli>(now - t_last).count());
        t_last = now;
    };
    std::vector<Cand> cands;
    std::mutex mu;
    for (int l = 1; l < f.levels(); ++l) {
        if (std::min(f.lum[l].w, f.lum[l].h) < 24) break;
        level_candidates(f, l, p, th, {}, th.z_cand, cands, mu);
    }
    // Non-maximum suppression in space AND scale: strongest first, but a candidate
    // only suppresses neighbours of a similar size (a dark patch of foliage 100 px
    // wide must not swallow a 10 px dust shadow on the sky next to it).
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.z > b.z; });
    std::vector<Cand> kept;
    for (const Cand& c : cands) {
        bool dup = false;
        for (const Cand& k : kept) {
            const double ratio = std::max(c.r, k.r) / std::max(1e-6, std::min(c.r, k.r));
            if (ratio < 2.2 && std::hypot(c.x - k.x, c.y - k.y) < 0.8 * std::max(c.r, k.r)) { dup = true; break; }
        }
        if (!dup) kept.push_back(c);
        if (int(kept.size()) >= p.max_candidates) break;
    }
    auto dump = [&](int stage) {
        if (!p.debug) return;
        for (const Cand& c : kept) res.cand_dump.push_back({c.x, c.y, c.r, c.z, c.c, c.tex, double(c.level), double(stage)});
    };
    dump(0);
    // Surround gate: robust clutter of an annulus outside the dip (plane removed,
    // MAD, absolute log2 units). Cheap (a few hundred samples per candidate) and
    // it removes most scene content before the costly fit: a dark gap between
    // leaves is deep and round enough, but it does not stand out from its
    // surround the way a shadow on sky does.
    {
        measure_surround(f, kept);
        std::vector<Cand> g;
        for (size_t i = 0; i < kept.size(); ++i)
            if (kept[i].c / kept[i].tex >= th.cand_contrast && kept[i].elong <= th.elong_weak + 0.4) g.push_back(kept[i]);
        kept.swap(g);
    }
    // Fit budget, shared fairly between scales: small high-contrast scene specks
    // are numerous at fine levels and must not starve the large, soft, faint
    // shadows of dust shot wide open (found at coarse levels). Each level gets a
    // quota of its most visible candidates, then the rest goes by visibility.
    std::sort(kept.begin(), kept.end(), [](const Cand& a, const Cand& b) { return a.c / a.tex > b.c / b.tex; });
    dump(1);

    if (int(kept.size()) > p.max_fits) {
        std::map<int, int> per;
        for (const Cand& c : kept) per[c.level] = 0;
        const int quota = std::max(40, p.max_fits / (2 * std::max<int>(1, int(per.size()))));
        std::vector<Cand> sel, rest;
        for (const Cand& c : kept) {
            if (per[c.level] < quota) { sel.push_back(c); ++per[c.level]; }
            else rest.push_back(c);
        }
        for (const Cand& c : rest) {
            if (int(sel.size()) >= p.max_fits) break;
            sel.push_back(c);
        }
        kept.swap(sel);
    }
    res.n_candidates = int(kept.size());
    tick("candidates + gate");

    // Validate by fitting.
    std::vector<FitResult> fits(kept.size());
    parallel_for(0, int(kept.size()), [&](int a, int b) {
        for (int i = a; i < b; ++i) fits[i] = fit_spot(v, enc, f, kept[i].x, kept[i].y, kept[i].r, soft);
    }, 1);

    auto neutral = [&](const FitResult& fr, double slack) {
        if (p.allow_chroma) return true;
        // Shallow dips measure their colour poorly: widen the tolerance below ~5.5 %.
        const double dl = -std::log2(std::max(1e-3, 1.0 - fr.s.depth));
        const double s = slack * std::max(1.0, 0.08 / std::max(1e-4, dl));
        return std::fabs(fr.chroma_r) <= s * th.chroma_r && std::fabs(fr.chroma_b) <= s * th.chroma_b;
    };
    // Roundness bar that tightens with depth: the elongation of a deep dip is measured
    // precisely, and real deep shadows are round (pupil or particle disc, 1.00-1.05
    // measured); a faint one's elongation is mostly noise.
    auto round_enough = [&](const FitResult& fr) {
        const double dl = -std::log2(std::max(1e-3, 1.0 - fr.s.depth));
        const double lim = 1.0 + (th.elong - 1.0) * (0.3 + 0.7 * std::min(1.0, 0.06 / std::max(1e-4, dl)));
        return fr.elong <= lim;
    };
    auto sane = [&](const Spot& s) { return s.a + s.rho < rmax && s.depth >= 0.5 * p.min_depth; };
    auto strong_ok = [&](const FitResult& fr) {
        return fr.ok && sane(fr.s) && neutral(fr, 1.0) && fr.chi_gain >= th.z_fit && fr.shape <= th.shape &&
               fr.contrast >= th.contrast && fr.s.depth >= p.min_depth && round_enough(fr) && fr.offset <= th.offset;
    };
    auto weak_ok = [&](const FitResult& fr) {
        return fr.ok && sane(fr.s) && neutral(fr, 1.5) && fr.chi_gain >= th.z_weak && fr.shape <= th.shape_weak &&
               fr.contrast >= th.contrast_weak && fr.elong <= th.elong_weak && fr.offset <= 2 * th.offset;
    };
    if (p.debug) res.all_fits = fits;

    std::vector<int> acc, weak;
    for (size_t i = 0; i < fits.size(); ++i) {
        if (strong_ok(fits[i])) acc.push_back(int(i));
        else if (weak_ok(fits[i])) weak.push_back(int(i));
    }

    // One aperture per frame. Each confident spot votes for its cone radius under
    // BOTH readings of the (a, rho) symmetry; the value most spots agree on is the
    // frame's rho (kernel-density mode in ln rho).
    struct Vote { double v; int spot; };
    std::vector<Vote> votes;
    for (int i : acc) {
        const Spot& s = fits[i].s;
        votes.push_back({std::log(s.rho), i});
        Spot sw;
        if (swapped_reading(s, sw) && std::fabs(std::log(s.a / s.rho)) > 0.05) votes.push_back({std::log(sw.rho), i});
    }
    double rho_shared = 0;
    if (p.shared_rho && !votes.empty()) {
        const double bw = 0.15;
        double best = -1, best_v = 0;
        for (const Vote& c : votes) {
            // density at c.v, counting each spot at most once (its nearest reading)
            std::vector<double> near(fits.size(), 1e9);
            for (const Vote& o : votes) near[o.spot] = std::min(near[o.spot], std::fabs(o.v - c.v));
            double dens = 0;
            // weighted by significance and size: a big soft shadow is stronger evidence
            // of the aperture than a tiny scene speck (which sunlit gravel produces by the dozen)
            for (int i : acc)
                if (near[i] < 3 * bw)
                    dens += std::sqrt(std::max(1.0, fits[i].chi_gain)) * (fits[i].s.a + fits[i].s.rho) *
                            std::exp(-0.5 * (near[i] / bw) * (near[i] / bw));
            if (dens > best) { best = dens; best_v = c.v; }
        }
        int support = 0;
        for (int i : acc) {
            double dmin = 1e9;
            for (const Vote& o : votes) if (o.spot == i) dmin = std::min(dmin, std::fabs(o.v - best_v));
            support += dmin < 0.25;
        }
        if (support >= 2) {
            rho_shared = std::exp(best_v);
            res.rho = rho_shared;
            res.rho_support = support;
        }
    }

    auto emit = [&](const FitResult& fr, bool strong) {
        Spot s = fr.s;
        s.source = strong ? SRC_DETECTED : SRC_WEAK;
        (strong ? res.accepted : res.weak).push_back(s);
    };

    tick("fits");
    if (rho_shared > 0) {
        // With the aperture known, a round, neutral dip of EXACTLY the shadow size
        // this aperture casts is strong evidence in itself: accepted at a lower
        // visibility bar than a blind detection (faint dust on a noisy sky).
        auto aperture_ok = [&](const FitResult& fr) {
            return fr.ok && sane(fr.s) && neutral(fr, 1.2) && fr.chi_gain >= th.z_weak && fr.shape <= th.shape &&
                   fr.contrast >= 0.6 * th.contrast && round_enough(fr) && fr.offset <= th.offset &&
                   std::fabs(std::log(fr.s.rho / rho_shared)) < 0.2 && fr.s.depth >= 0.5 * p.min_depth;
        };
        // Refit everything with the shared rho as a prior (seeded on the reading
        // closest to it); a spot must still pass. Blobs that only fit with their own
        // rho are scene content, or dust on another surface.
        std::vector<int> all = acc;
        all.insert(all.end(), weak.begin(), weak.end());
        std::vector<FitResult> refit(all.size());
        parallel_for(0, int(all.size()), [&](int a, int b) {
            for (int j = a; j < b; ++j) {
                const Spot& s0 = fits[all[j]].s;
                Spot seed = s0, sw;
                if (swapped_reading(s0, sw) && std::fabs(std::log(sw.rho / rho_shared)) < std::fabs(std::log(s0.rho / rho_shared)))
                    seed = sw;
                FitPrior pr;
                pr.use = true;
                pr.x = s0.x; pr.y = s0.y;
                pr.pos_sigma = std::max(1.0, 0.3 * (s0.a + s0.rho));
                pr.rho = rho_shared; pr.rho_sigma = 0.12;
                pr.seeded = true;
                pr.seed_a = seed.a; pr.seed_rho = rho_shared;
                for (int c = 0; c < 3; ++c) pr.seed_k[c] = std::clamp(seed.k[c], 0.01, 0.99);
                refit[j] = fit_spot(v, enc, f, s0.x, s0.y, std::max(s0.a + s0.rho, 1.5), soft, pr);
            }
        }, 1);
        for (size_t j = 0; j < all.size(); ++j) {
            const bool was_strong = j < acc.size();
            const FitResult& f0 = fits[all[j]];
            const FitResult& f1 = refit[j];
            // Kept with its own rho only if overwhelming: probably another surface
            // (a filter, the rear element).
            // (never smaller than the cone: a+rho < 0.7 rho_shared cannot be dust on this glass)
            const bool free_ok = was_strong && f0.contrast > 4 * th.contrast && f0.shape < 0.5 * th.shape &&
                                 f0.s.a + f0.s.rho >= 0.7 * rho_shared;
            // after the refit the spot must agree with the frame's aperture (either reading)
            Spot sw1;
            const bool rho_consistent = std::fabs(std::log(f1.s.rho / rho_shared)) < 0.3 ||
                                        (swapped_reading(f1.s, sw1) && std::fabs(std::log(sw1.rho / rho_shared)) < 0.3);
            if (rho_consistent && (strong_ok(f1) || aperture_ok(f1))) emit(f1, true);
            else if (rho_consistent && !was_strong && weak_ok(f1)) emit(f1, false);
            else if (free_ok) emit(f0, true);
            else if (was_strong && weak_ok(f1)) emit(f1, false);
        }
        tick("shared-rho refits");
        // Second scan at the KNOWN shadow size. With the aperture known, every dust
        // shadow in this frame has radius a + rho >= rho: a matched filter of that
        // size on the right pyramid level finds large, soft, faint shadows that the
        // blind multi-scale scan saw only at a finer, wrong scale (or not at all),
        // with a lower threshold, since the fit that follows is constrained.
        std::vector<Cand> todo;
        {
            int lk = int(std::lround(std::log2(std::max(1.0, 0.75 * rho_shared / 3.0))));
            lk = std::clamp(lk, 1, f.levels() - 1);
            const double sk = std::ldexp(1.0, lk);
            std::vector<int> hs;
            for (double mult : {1.2, 1.8}) {
                const int h = std::max(1, int(std::lround(0.6 * mult * rho_shared / sk - 0.5)));
                if (hs.empty() || hs.back() != h) hs.push_back(h);
            }
            std::vector<Cand> ks;
            std::mutex mk;
            level_candidates(f, lk, p, th, hs, 0.6 * th.z_cand, ks, mk);
            measure_surround(f, ks);
            std::sort(ks.begin(), ks.end(), [](const Cand& a, const Cand& b) { return a.c / a.tex > b.c / b.tex; });
            for (const Cand& c : ks) {
                if (c.c / c.tex < 0.8 * th.cand_contrast) break;
                if (c.elong > th.elong_weak + 0.4) continue;
                bool near = false;
                for (const Spot& s : res.accepted) if (std::hypot(c.x - s.x, c.y - s.y) < 0.6 * (s.a + s.rho)) { near = true; break; }
                if (!near) for (const Cand& t : todo) if (std::hypot(c.x - t.x, c.y - t.y) < 0.8 * rho_shared) { near = true; break; }
                if (!near) todo.push_back(c);
                if (todo.size() >= 120) break;
            }
        }
        tick("known-scale scan");
        std::vector<FitResult> rescue(todo.size());
        parallel_for(0, int(todo.size()), [&](int a, int b) {
            for (int j = a; j < b; ++j) {
                FitPrior pr;
                pr.use = true;
                pr.x = todo[j].x; pr.y = todo[j].y;
                pr.pos_sigma = std::max(2.0, 0.4 * rho_shared);
                pr.rho = rho_shared; pr.rho_sigma = 0.12;
                pr.seeded = true;
                pr.seed_rho = rho_shared;
                pr.seed_a = 0.4 * rho_shared;
                for (int c = 0; c < 3; ++c) pr.seed_k[c] = 0.6;
                rescue[j] = fit_spot(v, enc, f, todo[j].x, todo[j].y, 1.3 * rho_shared, soft, pr);
            }
        }, 1);
        if (std::getenv("SD_DEBUG")) {
            std::fprintf(stderr, "known-scale scan: %zu fitted\n", todo.size());
            for (size_t j = 0; j < todo.size(); ++j)
                std::fprintf(stderr, "  c %.0f %.0f r%.0f c/t %.2f -> %.0f %.0f depth %.3f chi %.0f shape %.2f contrast %.1f elong %.2f off %.2f cr %.2f cb %.2f\n", todo[j].x, todo[j].y, todo[j].r, todo[j].c / todo[j].tex, rescue[j].s.x, rescue[j].s.y, rescue[j].s.depth, rescue[j].chi_gain, rescue[j].shape, rescue[j].contrast, rescue[j].elong, rescue[j].offset, rescue[j].chroma_r, rescue[j].chroma_b);
        }
        for (const FitResult& fr : rescue) {
            bool dup = false;
            for (const Spot& s : res.accepted) if (std::hypot(fr.s.x - s.x, fr.s.y - s.y) < 0.5 * (s.a + s.rho)) { dup = true; break; }
            if (dup) continue;
            if (strong_ok(fr) || aperture_ok(fr)) emit(fr, true);
            else if (weak_ok(fr)) emit(fr, false);
        }
    } else {
        for (int i : acc) emit(fits[i], true);
        for (int i : weak) emit(fits[i], false);
    }
    tick("known-scale scan + refits");
    return res;
}

}  // namespace sd
