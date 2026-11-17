// Manual pointing and spot labels.
#include "sd_core.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sd {

FitResult find_dust_near(const View& v, int enc, const Frame& f, double x, double y, double r_search, double soft,
                         double rho_hint) {
    r_search = std::max(r_search, 4.0);
    // Expected shadow radius: the aperture's when known, else a third of the search radius.
    const double R = rho_hint > 0 ? 1.3 * rho_hint : std::max(3.0, r_search / 3.0);
    int l = int(std::lround(std::log2(std::max(1.0, R / 4.0))));
    l = std::clamp(l, 1, f.levels() - 1);
    const Img& L = f.lum[l];
    const double s = std::ldexp(1.0, l);
    const double cx = x / s, cy = y / s, rs = r_search / s, Rl = std::max(1.0, R / s);
    const int hin = std::max(1, int(std::lround(0.6 * Rl)));
    const int hout = 2 * hin + 2;
    // dust-sized box contrast at every point of the window (direct sums: small window)
    struct P { double x, y, c; };
    std::vector<P> pts;
    auto mean_box = [&](int px, int py, int h) {
        double sum = 0; int n = 0;
        for (int yy = std::max(0, py - h); yy <= std::min(L.h - 1, py + h); ++yy)
            for (int xx = std::max(0, px - h); xx <= std::min(L.w - 1, px + h); ++xx) { sum += L.at(xx, yy); ++n; }
        return std::make_pair(sum, n);
    };
    for (int py = int(cy - rs); py <= int(cy + rs); ++py)
        for (int px = int(cx - rs); px <= int(cx + rs); ++px) {
            if (px < 0 || py < 0 || px >= L.w || py >= L.h) continue;
            if (std::hypot(px + 0.5 - cx, py + 0.5 - cy) > rs) continue;
            const auto in = mean_box(px, py, hin);
            const auto gap = mean_box(px, py, hin + 1);
            const auto out = mean_box(px, py, hout);
            const int nr = out.second - gap.second;
            if (nr < 4) continue;
            const double c = (out.first - gap.first) / nr - in.first / in.second;
            pts.push_back({(px + 0.5) * s, (py + 0.5) * s, c});
        }
    std::sort(pts.begin(), pts.end(), [](const P& a, const P& b) { return a.c > b.c; });
    // up to 4 distinct deepest dips + the pointed position itself
    std::vector<P> starts{{x, y, 0}};
    for (const P& p : pts) {
        bool near = false;
        for (const P& q : starts) if (std::hypot(p.x - q.x, p.y - q.y) < 0.8 * R) { near = true; break; }
        if (!near) starts.push_back(p);
        if (starts.size() >= 5) break;
    }
    FitResult best;
    double best_score = -1;
    for (const P& st : starts) {
        FitPrior pr;
        pr.use = true;
        pr.x = st.x; pr.y = st.y; pr.pos_sigma = std::max(1.5, 0.35 * R);
        if (rho_hint > 0) { pr.rho = rho_hint; pr.rho_sigma = 0.2; pr.seeded = true; pr.seed_rho = rho_hint; pr.seed_a = 0.5 * rho_hint; }
        FitResult fr = fit_spot(v, enc, f, st.x, st.y, R, soft, pr);
        if (!fr.ok || fr.s.depth < 0.002) continue;
        if (std::hypot(fr.s.x - x, fr.s.y - y) > r_search + 0.5 * (fr.s.a + fr.s.rho)) continue;
        const double score = fr.contrast * (fr.shape < 0.6 ? 1.0 : 0.3) * (fr.elong < 1.8 ? 1.0 : 0.5);
        if (score > best_score) { best_score = score; best = fr; }
    }
    return best;
}

std::string spot_label(double x, double y, int w, int h) {
    const int cols = 20;
    const double cell = double(std::max(w, 1)) / cols;
    const int cx = std::clamp(int(x / cell), 0, cols - 1);
    const int cy = std::max(0, int(y / cell));
    char b[16];
    std::snprintf(b, sizeof b, "%c%d", char('A' + cx), cy + 1);
    (void)h;
    return b;
}

void label_spots(std::vector<Spot>& spots, int w, int h, std::vector<std::string>& labels) {
    // stable order inside a cell: left to right
    std::vector<int> order(spots.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = int(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) { return spots[a].x < spots[b].x; });
    labels.assign(spots.size(), "");
    std::vector<std::pair<std::string, int>> count;
    for (int i : order) {
        const std::string base = spot_label(spots[i].x, spots[i].y, w, h);
        int n = 0;
        for (auto& c : count) if (c.first == base) n = ++c.second;
        if (n == 0) count.push_back({base, 0});
        labels[i] = n == 0 ? base : base + char('a' + n);
    }
    // a cell with several spots: the first gets 'a' too
    for (size_t i = 0; i < labels.size(); ++i) {
        const std::string base = spot_label(spots[i].x, spots[i].y, w, h);
        for (auto& c : count)
            if (c.first == base && c.second > 0 && labels[i] == base) labels[i] = base + 'a';
    }
}

}  // namespace sd
