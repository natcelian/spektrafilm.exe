#include "sd_album.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace sd {

// ------------------------------------------------------------------ coordinates
void pq_to_uv(double p, double q, int orient, double& u, double& v) {
    switch (orient) {
    case 90: u = q; v = -p; break;
    case 180: u = -p; v = -q; break;
    case 270: u = -q; v = p; break;
    default: u = p; v = q;
    }
}

void photo_to_sensor(double x, double y, int w, int h, int orient, double& u, double& v) {
    const double L = std::max(w, h);
    pq_to_uv((x - 0.5 * w) / L, (y - 0.5 * h) / L, orient, u, v);
}

void sensor_to_photo(double u, double v, int w, int h, int orient, double& x, double& y) {
    const double L = std::max(w, h);
    double p, q;
    switch (orient) {
    case 90: p = -v; q = u; break;
    case 180: p = -u; q = -v; break;
    case 270: p = v; q = -u; break;
    default: p = u; q = v;
    }
    x = p * L + 0.5 * w;
    y = q * L + 0.5 * h;
}

std::string hex64(uint64_t h) {
    char b[24];
    std::snprintf(b, sizeof b, "%016llx", static_cast<unsigned long long>(h));
    return b;
}

// ------------------------------------------------------------------ layers
double Layer::wt_at(size_t i) const { return wt[i] == 0 ? 0.0 : std::exp2(wt[i] / 16.0); }
uint8_t Layer::wt_code(double w) {
    if (w <= 0) return 0;
    return uint8_t(std::clamp(std::lround(16.0 * std::log2(w)), 1L, 255L));
}

Layer make_layer(const Frame& f) {
    Layer out;
    const double L = std::max(f.full_w, f.full_h);
    int l = 1;
    for (int k = 1; k < f.levels(); ++k)
        if (std::fabs(std::log2((L / std::ldexp(1.0, k)) / STACK_N)) < std::fabs(std::log2((L / std::ldexp(1.0, l)) / STACK_N))) l = k;
    const Img& Lm = f.lum[l];
    const int W = Lm.w, H = Lm.h;
    // dip = local mean - value (17 x 17 box); clutter^2 = mean of dip^2 over a RING
    // (the 29 x 29 box minus the 13 x 13 centre): the dust must not inflate the
    // clutter at its own centre, or every photo down-weights it together.
    Img S, D2s, D2c;
    box_sum(Lm, 8, S);
    Img D(W, H, 1), D2(W, H, 1);
    for (int y = 0; y < H; ++y) {
        const int ny = std::min(H - 1, y + 8) - std::max(0, y - 8) + 1;
        for (int x = 0; x < W; ++x) {
            const int nx = std::min(W - 1, x + 8) - std::max(0, x - 8) + 1;
            const float d = S.at(x, y) / float(nx * ny) - Lm.at(x, y);
            D.at(x, y) = d;
            D2.at(x, y) = d * d;
        }
    }
    box_sum(D2, 14, D2s);
    box_sum(D2, 6, D2c);
    out.w = W; out.h = H; out.scale = std::ldexp(1.0, l);
    out.dip.resize(size_t(W) * H);
    out.wt.resize(size_t(W) * H);
    const float dark = float(std::log2(8 * f.eps));
    for (int y = 0; y < H; ++y) {
        const int ny = std::min(H - 1, y + 14) - std::max(0, y - 14) + 1;
        const int nyc = std::min(H - 1, y + 6) - std::max(0, y - 6) + 1;
        for (int x = 0; x < W; ++x) {
            const int nx = std::min(W - 1, x + 14) - std::max(0, x - 14) + 1;
            const int nxc = std::min(W - 1, x + 6) - std::max(0, x - 6) + 1;
            const size_t i = size_t(y) * W + x;
            const double nring = double(nx * ny - nxc * nyc);
            const double c2 = nring > 0 ? std::max(0.0, double(D2s.at(x, y)) - D2c.at(x, y)) / nring : 1.0;
            out.dip[i] = int16_t(std::clamp(std::lround(D.d[i] / Layer::DIP_Q), -32767L, 32767L));
            out.wt[i] = Lm.d[i] < dark ? 0 : Layer::wt_code(1.0 / (c2 + 0.002 * 0.002));
        }
    }
    return out;
}

bool write_layer(const std::string& file, const Layer& l) {
    std::ofstream o(file, std::ios::binary | std::ios::trunc);
    if (!o) return false;
    o.write("SDL2", 4);
    const int32_t wh[2] = {l.w, l.h};
    o.write(reinterpret_cast<const char*>(wh), sizeof wh);
    o.write(reinterpret_cast<const char*>(&l.scale), sizeof l.scale);
    o.write(reinterpret_cast<const char*>(l.dip.data()), l.dip.size() * sizeof(int16_t));
    o.write(reinterpret_cast<const char*>(l.wt.data()), l.wt.size());
    return bool(o);
}

bool read_layer(const std::string& file, Layer& l) {
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    char m[4];
    in.read(m, 4);
    if (std::memcmp(m, "SDL2", 4) != 0) return false;
    int32_t wh[2];
    in.read(reinterpret_cast<char*>(wh), sizeof wh);
    in.read(reinterpret_cast<char*>(&l.scale), sizeof l.scale);
    if (!in || wh[0] <= 0 || wh[1] <= 0 || wh[0] > 20000 || wh[1] > 20000) return false;
    l.w = wh[0]; l.h = wh[1];
    l.dip.resize(size_t(l.w) * l.h);
    l.wt.resize(size_t(l.w) * l.h);
    in.read(reinterpret_cast<char*>(l.dip.data()), l.dip.size() * sizeof(int16_t));
    in.read(reinterpret_cast<char*>(l.wt.data()), l.wt.size());
    return bool(in);
}

// ------------------------------------------------------------------ stacking
namespace {

// Gather one photo's layer into the sensor grid at orientation o; calls fn(cell, dip, w).
template <class F>
void gather(const PhotoRecord& r, const Layer& ly, int o, F fn) {
    const double L = std::max(r.w, r.h);
    const int N = STACK_N;
    for (int gy = 0; gy < N; ++gy) {
        const double v = (gy + 0.5) / N - 0.5;
        for (int gx = 0; gx < N; ++gx) {
            const double u = (gx + 0.5) / N - 0.5;
            double x, y;
            sensor_to_photo(u, v, r.w, r.h, o, x, y);
            const int lx = int(std::floor(x / ly.scale)), lyy = int(std::floor(y / ly.scale));
            if (lx < 0 || lyy < 0 || lx >= ly.w || lyy >= ly.h) continue;
            (void)L;
            const size_t i = size_t(lyy) * ly.w + lx;
            const double w = ly.wt_at(i);
            if (w <= 0) continue;
            fn(size_t(gy) * N + gx, ly.dip_at(i), w);
        }
    }
}

void accumulate(const Album& a, const std::vector<std::shared_ptr<const Layer>>& layers, const std::vector<int>& orient,
                const std::vector<float>* S0, std::vector<double>& num, std::vector<double>& W, std::vector<double>& W2,
                int skip = -1) {
    const size_t NN = size_t(STACK_N) * STACK_N;
    num.assign(NN, 0.0); W.assign(NN, 0.0); W2.assign(NN, 0.0);
    for (size_t i = 0; i < a.photos.size(); ++i) {
        if (int(i) == skip || !layers[i]) continue;
        gather(a.photos[i], *layers[i], orient[i], [&](size_t c, double d, double w) {
            // robust pass: drop a contribution that disagrees with the first stack
            if (S0 && std::fabs(d - (*S0)[c]) > 4.0 / std::sqrt(w) + 0.03) return;
            num[c] += w * d; W[c] += w; W2[c] += w * w;
        });
    }
}

}  // namespace

void build_stack(const Album& album, const std::vector<std::shared_ptr<const Layer>>& layers, const AlbumParams& p, Stack& st) {
    const int N = STACK_N;
    const size_t NN = size_t(N) * N;
    const size_t P = album.photos.size();
    st.n_photos = int(P);
    st.orient.assign(P, 0);
    std::vector<char> free_o(P, 0);
    for (size_t i = 0; i < P; ++i) {
        const PhotoRecord& r = album.photos[i];
        const bool portrait = r.h > r.w;
        st.orient[i] = r.orient >= 0 ? r.orient : (portrait ? p.portrait_default : 0);
        free_o[i] = !r.orient_locked && portrait;
    }
    std::vector<double> num, W, W2;
    // Orientation: each free (portrait) photo takes the rotation whose dips line up
    // with the stack of all the OTHER photos (correlation over the cells where that
    // stack is significant). Two sweeps.
    for (int sweep = 0; sweep < 2; ++sweep) {
        bool any = false;
        for (size_t i = 0; i < P; ++i) any |= free_o[i] && layers[i];
        if (!any) break;
        accumulate(album, layers, st.orient, nullptr, num, W, W2);
        for (size_t i = 0; i < P; ++i) {
            if (!free_o[i] || !layers[i]) continue;
            // stack of the others = total minus own contribution
            std::vector<double> on(num), oW(W);
            gather(album.photos[i], *layers[i], st.orient[i], [&](size_t c, double d, double w) { on[c] -= w * d; oW[c] -= w; });
            double sc[2] = {0, 0};
            const int alt[2] = {90, 270};
            for (int h = 0; h < 2; ++h)
                gather(album.photos[i], *layers[i], alt[h], [&](size_t c, double d, double w) {
                    if (oW[c] <= 0) return;
                    const double S = on[c] / oW[c], z = S * std::sqrt(oW[c]);
                    if (z > 4) sc[h] += std::min(w, 1e4) * d * std::min(z, 50.0);
                });
            if (sc[0] > 0 && sc[0] > 1.5 * std::max(0.0, sc[1])) st.orient[i] = 90;
            else if (sc[1] > 0 && sc[1] > 1.5 * std::max(0.0, sc[0])) st.orient[i] = 270;
        }
    }
    // Stack, then a robust second pass.
    accumulate(album, layers, st.orient, nullptr, num, W, W2);
    std::vector<float> S0(NN, 0.0f);
    for (size_t c = 0; c < NN; ++c) S0[c] = W[c] > 0 ? float(num[c] / W[c]) : 0.0f;
    accumulate(album, layers, st.orient, &S0, num, W, W2);
    st.S.assign(NN, 0.0f); st.W.assign(NN, 0.0f); st.W2.assign(NN, 0.0f);
    for (size_t c = 0; c < NN; ++c) {
        st.S[c] = W[c] > 0 ? float(num[c] / W[c]) : 0.0f;
        st.W[c] = float(W[c]);
        st.W2[c] = float(W2[c]);
    }
    // Spots: local maxima of Z = S sqrt(W) backed by more than one photo.
    st.spots.clear();
    const double s_min = 0.45 * -std::log2(1.0 - std::clamp(p.min_depth, 0.0, 0.9));
    std::vector<StackSpot> cand;
    for (int y = 2; y < N - 2; ++y)
        for (int x = 2; x < N - 2; ++x) {
            const size_t c = size_t(y) * N + x;
            if (st.W[c] <= 0) continue;
            const double S = st.S[c], z = S * std::sqrt(double(st.W[c]));
            if (z < p.z_min || S < s_min) continue;
            const double neff = double(st.W[c]) * st.W[c] / std::max(1e-30, double(st.W2[c]));
            if (neff < p.neff_min) continue;
            bool mx = true;
            for (int dy = -2; dy <= 2 && mx; ++dy)
                for (int dx = -2; dx <= 2; ++dx) {
                    if (!dx && !dy) continue;
                    const size_t c2 = size_t(y + dy) * N + (x + dx);
                    if (st.S[c2] * std::sqrt(std::max(0.0f, st.W[c2])) > z) { mx = false; break; }
                }
            if (!mx) continue;
            // half-depth radius from 8 rays
            double rsum = 0;
            for (int k = 0; k < 8; ++k) {
                const double ang = k * 3.14159265358979 / 4;
                double r = 0.5;
                for (; r < 40; r += 0.5) {
                    const int xx = int(std::lround(x + r * std::cos(ang))), yy = int(std::lround(y + r * std::sin(ang)));
                    if (xx < 0 || yy < 0 || xx >= N || yy >= N) break;
                    if (st.S[size_t(yy) * N + xx] < 0.5 * S) break;
                }
                rsum += r;
            }
            // Centre on the DIP (centroid of the positive stacked dip within the
            // half-depth radius), not on the significance peak: Z carries sqrt(W),
            // which pulls the peak towards whichever side of the spot is smoothest.
            const double rh = std::max(1.0, rsum / 8);
            double sw = 0, sx = 0, sy = 0;
            for (int dy = -int(rh) - 1; dy <= int(rh) + 1; ++dy)
                for (int dx = -int(rh) - 1; dx <= int(rh) + 1; ++dx) {
                    if (dx * dx + dy * dy > (rh + 0.5) * (rh + 0.5)) continue;
                    const int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= N || yy >= N) continue;
                    const size_t c2 = size_t(yy) * N + xx;
                    if (st.W[c2] <= 0) continue;
                    const double wv = std::max(0.0, st.S[c2] - 0.5 * S);
                    sw += wv; sx += wv * (xx + 0.5); sy += wv * (yy + 0.5);
                }
            StackSpot s;
            const double fx = sw > 0 ? sx / sw : x + 0.5, fy = sw > 0 ? sy / sw : y + 0.5;
            s.u = fx / N - 0.5; s.v = fy / N - 0.5;
            s.r = rh / N;
            s.dip = S; s.z = z; s.neff = neff;
            cand.push_back(s);
        }
    std::sort(cand.begin(), cand.end(), [](const StackSpot& a, const StackSpot& b) { return a.z > b.z; });
    for (const StackSpot& s : cand) {
        bool dup = false;
        for (const StackSpot& k : st.spots)
            if (std::hypot(s.u - k.u, s.v - k.v) < 1.5 * std::max(s.r, k.r) + 1.5 / N) { dup = true; break; }
        if (!dup) st.spots.push_back(s);
    }
    // Particle parameters AND a sub-pixel position from photos where the spot was
    // measured with confidence (single-frame detections and verified album fits).
    for (size_t k = 0; k < st.spots.size(); ++k) {
        StackSpot& s = st.spots[k];
        s.id = int(k);
        std::vector<double> as, ks[3], us, vs;
        for (size_t i = 0; i < P; ++i) {
            const PhotoRecord& r = album.photos[i];
            for (const Spot& d : r.strong) {
                double u, v;
                pq_to_uv(d.x, d.y, st.orient[i], u, v);
                if (std::hypot(u - s.u, v - s.v) > std::max(4.0 / N, 0.8 * s.r)) continue;
                // read (a, rho) at this photo's rho when known
                Spot sp = d, sw;
                if (r.rho > 0 && swapped_reading(d, sw) && std::fabs(std::log(sw.rho / r.rho)) < std::fabs(std::log(d.rho / r.rho))) sp = sw;
                as.push_back(sp.a);
                for (int ch = 0; ch < 3; ++ch) ks[ch].push_back(sp.k[ch]);
                us.push_back(u); vs.push_back(v);
            }
        }
        s.n_measured = int(as.size());
        if (!as.empty()) {
            s.a = median(as);
            for (int ch = 0; ch < 3; ++ch) s.k[ch] = median(ks[ch]);
            s.u = median(us); s.v = median(vs);
        }
    }
}

// ------------------------------------------------------------------ album json
int Album::find(const std::string& id) const {
    for (size_t i = 0; i < photos.size(); ++i) if (photos[i].id == id) return int(i);
    return -1;
}
void Album::upsert(const PhotoRecord& r) {
    const int i = find(r.id);
    if (i >= 0) photos[i] = r; else photos.push_back(r);
}
bool Album::remove(const std::string& id) {
    const int i = find(id);
    if (i < 0) return false;
    photos.erase(photos.begin() + i);
    return true;
}

json::Value Album::to_json() const {
    json::Value o = json::Value::object();
    o["format"] = "sensordust-album";
    o["version"] = 3;
    json::Value ps = json::Value::array();
    for (const PhotoRecord& r : photos) {
        json::Value p = json::Value::object();
        p["id"] = r.id; p["w"] = r.w; p["h"] = r.h; p["orient"] = r.orient; p["rho"] = r.rho; p["added"] = r.added;
        if (r.orient_locked) p["locked"] = true;
        json::Value ss = json::Value::array();
        for (const Spot& s : r.strong) {
            json::Value row = json::Value::array({json::Value(s.x), json::Value(s.y), json::Value(s.a), json::Value(s.rho),
                                                  json::Value(s.k[0]), json::Value(s.k[1]), json::Value(s.k[2]),
                                                  json::Value(s.depth), json::Value(s.contrast)});
            ss.push(row);
        }
        p["strong"] = ss;
        ps.push(p);
    }
    o["photos"] = ps;
    return o;
}

Album Album::from_json(const json::Value& j) {
    Album a;
    if (!j.is_obj() || j["format"].str() != "sensordust-album" || j["version"].num() < 3) return a;
    for (const auto& p : j["photos"].arr()) {
        PhotoRecord r;
        r.id = p["id"].str(); r.w = int(p["w"].num()); r.h = int(p["h"].num());
        r.orient = int(p["orient"].num(-1)); r.rho = p["rho"].num(); r.added = p["added"].str();
        r.orient_locked = p["locked"].boolean();
        for (const auto& row : p["strong"].arr()) {
            if (!row.is_arr() || row.size() < 9) continue;
            Spot s;
            s.x = row[0].num(); s.y = row[1].num(); s.a = row[2].num(); s.rho = row[3].num();
            for (int c = 0; c < 3; ++c) s.k[c] = row[4 + c].num();
            s.depth = row[7].num(); s.contrast = row[8].num();
            r.strong.push_back(s);
        }
        a.photos.push_back(std::move(r));
    }
    return a;
}

static std::string today() {
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%d %H:%M", &tmv);
    return b;
}

PhotoRecord make_record(const Frame& f, const DetectResult& det, const std::string& id) {
    PhotoRecord r;
    r.id = id; r.w = f.full_w; r.h = f.full_h;
    r.added = today();
    const double L = std::max(f.full_w, f.full_h);
    r.rho = det.rho_support >= 2 ? det.rho / L : 0;
    for (const Spot& s : det.accepted) {
        // stored in photo coordinates, centre origin, long-side units
        Spot n = s;
        n.x = (s.x - 0.5 * f.full_w) / L; n.y = (s.y - 0.5 * f.full_h) / L;
        n.a = s.a / L; n.rho = s.rho / L;
        r.strong.push_back(n);
    }
    return r;
}

// ------------------------------------------------------------------ apply
static int solve_own_orientation(const Frame& f, const Stack& st, int portrait_default) {
    const bool portrait = f.full_h > f.full_w;
    if (!portrait || st.S.empty()) return portrait ? portrait_default : 0;
    const Layer ly = make_layer(f);
    PhotoRecord r;
    r.w = f.full_w; r.h = f.full_h;
    double sc[2] = {0, 0};
    const int alt[2] = {90, 270};
    for (int h = 0; h < 2; ++h)
        gather(r, ly, alt[h], [&](size_t c, double d, double w) {
            if (st.W[c] <= 0) return;
            const double z = st.S[c] * std::sqrt(double(st.W[c]));
            if (z > 4) sc[h] += std::min(w, 1e4) * d * std::min(z, 50.0);
        });
    if (sc[0] > 0 && sc[0] > 1.5 * std::max(0.0, sc[1])) return 90;
    if (sc[1] > 0 && sc[1] > 1.5 * std::max(0.0, sc[0])) return 270;
    return portrait_default;
}

AlbumApplyResult album_apply(const View& v, int enc, const Frame& f, const DetectResult& det, const Stack& st,
                             const Album& album, const std::string& photo_id, const AlbumApplyParams& p) {
    AlbumApplyResult res;
    const double L = std::max(f.full_w, f.full_h);
    res.record = make_record(f, det, photo_id);

    // 1. Orientation: solved in the stack if this photo is part of it.
    const int idx = album.find(photo_id);
    int orient;
    if (p.forced_orient >= 0) orient = p.forced_orient;
    else if (idx >= 0 && idx < int(st.orient.size())) orient = st.orient[idx];
    else orient = solve_own_orientation(f, st, p.album.portrait_default);
    res.orient = orient;
    res.record.orient = orient;
    res.record.orient_locked = p.forced_orient >= 0;
    res.n_stack = int(st.spots.size());

    // 2. Stack spots inside this frame.
    struct Cand { const StackSpot* s; double x, y, R; };
    std::vector<Cand> cs;
    for (const StackSpot& s : st.spots) {
        double x, y;
        sensor_to_photo(s.u, s.v, f.full_w, f.full_h, orient, x, y);
        const double R = std::max(2.0, s.r * L * 1.3);
        if (x < -R || y < -R || x > f.full_w + R || y > f.full_h + R) continue;
        cs.push_back({&s, x, y, R});
    }
    res.n_in_frame = int(cs.size());

    // 3. This photo's cone radius: free fits where the photo shows the spot clearly.
    std::vector<double> album_rhos;
    for (const PhotoRecord& r : album.photos) if (r.rho > 0) album_rhos.push_back(r.rho * L);
    double rho_fb = det.rho_support >= 2 ? det.rho : (album_rhos.empty() ? 0.0 : median(album_rhos) * p.aperture_scale);
    std::vector<FitResult> ff(cs.size());
    parallel_for(0, int(cs.size()), [&](int a, int b) {
        for (int i = a; i < b; ++i) {
            FitPrior pr;
            pr.use = true;
            pr.x = cs[i].x; pr.y = cs[i].y; pr.pos_sigma = std::max(1.5, 0.3 * cs[i].R);
            if (cs[i].s->n_measured > 0) {
                pr.a = cs[i].s->a * L; pr.a_sigma = 0.3;
                for (int ch = 0; ch < 3; ++ch) pr.k[ch] = std::clamp(cs[i].s->k[ch], 0.02, 0.99);
                pr.k_sigma = 0.25;
            }
            ff[i] = fit_spot(v, enc, f, cs[i].x, cs[i].y, cs[i].R, p.soft, pr);
        }
    }, 1);
    std::vector<std::pair<double, double>> rv;
    for (size_t i = 0; i < cs.size(); ++i) {
        const FitResult& fr = ff[i];
        if (!fr.ok || fr.contrast < 5 || fr.shape > 0.5) continue;
        // with a known particle radius the reading is pinned; otherwise vote both readings
        rv.push_back({std::log(fr.s.rho), fr.contrast});
        Spot sw;
        if (cs[i].s->n_measured == 0 && swapped_reading(fr.s, sw)) rv.push_back({std::log(sw.rho), 0.5 * fr.contrast});
    }
    if (det.rho_support >= 2) rv.push_back({std::log(det.rho), 10.0 * det.rho_support});
    double rho = !rv.empty() ? std::exp(weighted_median(rv)) : rho_fb;
    if (rho <= 0) {
        // nothing measured anywhere: the stack's own half-depth radius
        std::vector<double> rs;
        for (const Cand& c : cs) rs.push_back(c.R / 1.3);
        rho = rs.empty() ? 4.0 : median(rs);
    }
    res.rho = rho;
    res.record.rho = rv.empty() ? res.record.rho : rho / L;

    // 4. Final fit per spot at this photo's rho, then decide.
    std::vector<FitResult> fin(cs.size());
    parallel_for(0, int(cs.size()), [&](int a, int b) {
        for (int i = a; i < b; ++i) {
            const StackSpot& s = *cs[i].s;
            FitPrior pr;
            pr.use = true;
            // position known to sub-pixel when some photo measured it, else only to the stack grid
            pr.x = cs[i].x; pr.y = cs[i].y; pr.pos_sigma = s.n_measured > 0 ? 1.0 : std::max(2.0, 0.35 * cs[i].R);
            pr.rho = rho; pr.rho_sigma = 0.1;
            pr.seeded = true; pr.seed_rho = rho;
            if (s.n_measured > 0) {
                pr.a = s.a * L; pr.a_sigma = 0.25;
                for (int ch = 0; ch < 3; ++ch) pr.k[ch] = std::clamp(s.k[ch], 0.02, 0.99);
                pr.k_sigma = 0.15;
                pr.seed_a = pr.a;
                for (int ch = 0; ch < 3; ++ch) pr.seed_k[ch] = pr.k[ch];
            } else {
                const double dep = std::clamp(1.0 - std::exp2(-s.dip / 0.85), 0.005, 0.95);
                pr.seed_a = rho * std::sqrt(std::min(1.0, dep / 0.8));
                for (int ch = 0; ch < 3; ++ch) pr.seed_k[ch] = 0.8;
            }
            fin[i] = fit_spot(v, enc, f, cs[i].x, cs[i].y, std::max(cs[i].R, rho + 1), p.soft, pr);
        }
    }, 1);
    const double LWt[3] = {0.2126, 0.7152, 0.0722};
    for (size_t i = 0; i < cs.size(); ++i) {
        const StackSpot& s = *cs[i].s;
        Spot prior;
        prior.x = cs[i].x; prior.y = cs[i].y; prior.rho = rho;
        if (s.n_measured > 0) {
            prior.a = s.a * L;
            for (int ch = 0; ch < 3; ++ch) prior.k[ch] = std::clamp(s.k[ch], 0.0, 1.0);
        } else {
            // only the stacked depth is known: a particle that casts it at this rho
            const double dep = std::clamp(1.0 - std::exp2(-s.dip / 0.85), 0.005, 0.95);
            prior.a = rho * std::sqrt(std::min(1.0, dep / 0.8));
            for (int ch = 0; ch < 3; ++ch) prior.k[ch] = 0.8;
        }
        double kl = 0;
        for (int ch = 0; ch < 3; ++ch) kl += LWt[ch] * prior.k[ch];
        const double exp_depth = std::clamp(kl * spot_frac(0, prior.a, prior.rho, p.soft), 0.0, 0.999);
        const double exp_log = -std::log2(1 - exp_depth);
        prior.depth = exp_depth;
        prior.source = SRC_ALBUM;
        prior.id = s.id;
        const FitResult& fr = fin[i];
        const double fit_log = -std::log2(std::max(1e-3, 1 - fr.s.depth));
        if (fr.ok && fr.contrast >= 3 && fr.s.depth >= 0.4 * exp_depth && fr.s.depth <= 2.5 * exp_depth + 0.02) {
            Spot sp = fr.s;
            sp.source = SRC_ALBUM; sp.id = s.id;
            res.spots.push_back(sp);
            ++res.n_verified;
            if (fr.contrast >= 5) {
                // a confident measurement: feeds the album (sub-pixel position, particle)
                Spot n = sp;
                n.x = (sp.x - 0.5 * f.full_w) / L; n.y = (sp.y - 0.5 * f.full_h) / L;
                n.a = sp.a / L; n.rho = sp.rho / L;
                bool dup = false;
                for (const Spot& q : res.record.strong) if (std::hypot(q.x - n.x, q.y - n.y) < 2.0 / L) { dup = true; break; }
                if (!dup) res.record.strong.push_back(n);
            }
        } else if (fr.ok && fr.sigma > 0 && exp_log / fr.sigma >= 5 && fit_log < 0.3 * exp_log) {
            ++res.n_absent;   // plainly visible here if present, and it is not: moved or cleaned
        } else {
            res.spots.push_back(prior);   // hidden by texture here: apply the album's model
            ++res.n_hidden;
        }
    }
    // 5. This photo's own confident detections that are not album spots.
    for (const Spot& s : det.accepted) {
        bool dup = false;
        for (const Spot& t : res.spots)
            if (std::hypot(s.x - t.x, s.y - t.y) < 0.6 * std::max(s.a + s.rho, t.a + t.rho) + 2) { dup = true; break; }
        if (!dup) res.spots.push_back(s);
    }
    return res;
}

// ------------------------------------------------------------------ store
std::string default_album_folder() {
#ifdef _WIN32
    const char* ad = std::getenv("APPDATA");
    std::string base = ad ? ad : ".";
    return base + "\\SensorDust\\albums";
#else
    const char* home = std::getenv("HOME");
    std::string base = home ? home : ".";
#ifdef __APPLE__
    return base + "/Library/Application Support/SensorDust/albums";
#else
    return base + "/.local/share/SensorDust/albums";
#endif
#endif
}

void make_dirs(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i < path.size(); ++i) {
        cur += path[i];
        if ((path[i] == '\\' || path[i] == '/') && cur.size() > 3) {
#ifdef _WIN32
            CreateDirectoryA(cur.c_str(), nullptr);
#else
            mkdir(cur.c_str(), 0755);
#endif
        }
    }
#ifdef _WIN32
    CreateDirectoryA(path.c_str(), nullptr);
#else
    mkdir(path.c_str(), 0755);
#endif
}

static std::string layer_dir(const std::string& album_path) {
    const size_t dot = album_path.rfind(".sdalbum");
    return (dot == std::string::npos ? album_path : album_path.substr(0, dot)) + ".layers";
}
static std::string layer_file(const std::string& album_path, const std::string& id) {
#ifdef _WIN32
    return layer_dir(album_path) + "\\" + id + ".sdl";
#else
    return layer_dir(album_path) + "/" + id + ".sdl";
#endif
}

AlbumStore& AlbumStore::instance() {
    static AlbumStore s;
    return s;
}

std::string AlbumStore::path_for(const std::string& folder, const std::string& name) const {
    std::string safe;
    for (char c : name) safe += (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.') ? c : '_';
    if (safe.empty()) safe = "default";
    std::string dir = folder.empty() ? default_album_folder() : folder;
#ifdef _WIN32
    const char sep = '\\';
#else
    const char sep = '/';
#endif
    if (!dir.empty() && dir.back() != '\\' && dir.back() != '/') dir += sep;
    return dir + safe + ".sdalbum";
}

long long AlbumStore::version(const std::string& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    return static_cast<long long>(st.st_mtime) * 1000000000LL + static_cast<long long>(st.st_size);
}

Album AlbumStore::load_locked(const std::string& path) {
    const long long ver = version(path);
    for (Entry& e : cache_)
        if (e.path == path && e.mtime == ver) return e.album;
    Album a;
    if (ver != 0) {
        std::ifstream in(path, std::ios::binary);
        std::stringstream ss;
        ss << in.rdbuf();
        try { a = Album::from_json(json::parse(ss.str())); } catch (...) { a = Album(); }
    }
    for (Entry& e : cache_)
        if (e.path == path) { e.mtime = ver; e.album = a; return a; }
    cache_.push_back({path, ver, a});
    return a;
}

Album AlbumStore::load(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    return load_locked(path);
}

bool AlbumStore::write_locked(const std::string& path, const Album& a) {
    const size_t cut = path.find_last_of("\\/");
    if (cut != std::string::npos) make_dirs(path.substr(0, cut));
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out << a.to_json().dump(0);
        if (!out) return false;
    }
#ifdef _WIN32
    if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) return false;
#else
    if (std::rename(tmp.c_str(), path.c_str()) != 0) return false;
#endif
    for (Entry& e : cache_) if (e.path == path) e.mtime = -1;
    return true;
}

bool AlbumStore::save_photo(const std::string& path, const PhotoRecord& r, const Layer& layer) {
    std::lock_guard<std::mutex> lk(mu_);
    make_dirs(layer_dir(path));
    if (!write_layer(layer_file(path, r.id), layer)) return false;
    Album a = load_locked(path);
    const int i = a.find(r.id);
    PhotoRecord rr = r;
    if (i >= 0 && a.photos[i].orient_locked && !r.orient_locked) { rr.orient = a.photos[i].orient; rr.orient_locked = true; }
    a.upsert(rr);
    return write_locked(path, a);
}

bool AlbumStore::remove_photo(const std::string& path, const std::string& id) {
    std::lock_guard<std::mutex> lk(mu_);
    Album a = load_locked(path);
    std::remove(layer_file(path, id).c_str());
    if (!a.remove(id)) return true;
    return write_locked(path, a);
}

bool AlbumStore::reset(const std::string& path) {
    std::lock_guard<std::mutex> lk(mu_);
    Album a = load_locked(path);
    for (const PhotoRecord& r : a.photos) std::remove(layer_file(path, r.id).c_str());
    stacks_.clear();
    return write_locked(path, Album());
}

std::shared_ptr<const Stack> AlbumStore::stack(const std::string& path, const AlbumParams& p) {
    std::lock_guard<std::mutex> lk(mu_);
    const long long ver = version(path);
    const double key = p.z_min * 1000 + p.neff_min * 10 + p.min_depth + p.portrait_default * 1e6;
    for (StackEntry& e : stacks_)
        if (e.path == path && e.version == ver && e.key == key) return e.st;
    Album a = load_locked(path);
    std::vector<std::shared_ptr<const Layer>> layers(a.photos.size());
    for (size_t i = 0; i < a.photos.size(); ++i) {
        auto l = std::make_shared<Layer>();
        if (read_layer(layer_file(path, a.photos[i].id), *l)) layers[i] = l;
    }
    auto st = std::make_shared<Stack>();
    build_stack(a, layers, p, *st);
    st->version = ver;
    for (StackEntry& e : stacks_)
        if (e.path == path) { e.version = ver; e.key = key; e.st = st; return st; }
    stacks_.push_back({path, ver, key, st});
    return st;
}

}  // namespace sd

namespace sd {
bool AlbumStore::update_record(const std::string& path, const PhotoRecord& r) {
    std::lock_guard<std::mutex> lk(mu_);
    Album a = load_locked(path);
    const int i = a.find(r.id);
    PhotoRecord rr = r;
    if (i >= 0 && a.photos[i].orient_locked && !r.orient_locked) { rr.orient = a.photos[i].orient; rr.orient_locked = true; }
    a.upsert(rr);
    return write_locked(path, a);
}
}  // namespace sd
