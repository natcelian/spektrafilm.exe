// SensorDust core: sensor-dust detection and removal by transmission inversion.
// BSD 3-Clause, see LICENSE. No dependency beyond the C++17 standard library.
//
// Physics (one particle on the sensor cover glass): a sensor point receives
// light through a cone whose cross-section at the particle's height is a disc of
// radius rho ~ t / (2 N n). A particle of radius a and opacity k blocks
// k * overlap(a, rho, d) / (pi rho^2) of it, so
//     T(p) = 1 - k * overlap(a, rho, |p - c|) / (pi rho^2)
// f/22: rho < a, a hard deep shadow of radius a. f/2: rho > a, a broad shallow
// disc of radius rho and depth k (a / rho)^2. The correction divides the image by
// T in scene linear: nothing is painted in, the texture under the shadow is the
// camera's own, scaled back up.
//
// Coordinates: pixels of the full-resolution ACTIVE image (black bars removed),
// origin top-left, pixel (i, j) centred at (i + 0.5, j + 0.5).
#pragma once
#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sd {

// ------------------------------------------------------------------ images
struct Img {
    int w = 0, h = 0, c = 0;
    std::vector<float> d;
    Img() = default;
    Img(int w_, int h_, int c_, float v = 0.f) : w(w_), h(h_), c(c_), d(size_t(w_) * h_ * c_, v) {}
    float* px(int x, int y) { return &d[(size_t(y) * w + x) * c]; }
    const float* px(int x, int y) const { return &d[(size_t(y) * w + x) * c]; }
    float& at(int x, int y, int ch = 0) { return d[(size_t(y) * w + x) * c + ch]; }
    float at(int x, int y, int ch = 0) const { return d[(size_t(y) * w + x) * c + ch]; }
    bool empty() const { return d.empty(); }
};

// A read-only view of a host image: RGBA or RGB float rows, any row stride,
// rows top-down after the view is set up (the OFX layer flips if needed).
struct View {
    const float* base = nullptr;
    int w = 0, h = 0;
    int comps = 4;              // floats per pixel
    std::ptrdiff_t stride = 0;  // floats per row (may be negative)
    const float* row(int y) const { return base + std::ptrdiff_t(y) * stride; }
};

// Number of worker threads used by parallel_for (0 = hardware concurrency).
void set_threads(int n);
void parallel_for(int begin, int end, const std::function<void(int, int)>& fn, int min_chunk = 16);

// ------------------------------------------------------------------ encodings
enum Encoding {
    ENC_LINEAR = 0, ENC_REC709_G24, ENC_SRGB, ENC_GAMMA22,
    ENC_LOGC3, ENC_LOGC4, ENC_DAVINCI_INTERMEDIATE, ENC_SLOG3, ENC_LOG3G10, ENC_CINEON,
    ENC_COUNT
};
const char* encoding_name(int e);
float decode(int enc, float code);
float encode(int enc, float lin);

// ------------------------------------------------------------------ model
struct Spot {
    double x = 0, y = 0;          // centre, full-res active pixels
    double a = 1, rho = 1;        // particle radius, cone radius at the particle (px)
    double k[3] = {1, 1, 1};      // opacity per channel
    // bookkeeping (not used by the model)
    double depth = 0;             // peak attenuation 1 - T_min (luminance)
    double z = 0;                 // detection significance (sigma units)
    double shape = 0;             // core residual / depth (lower = rounder)
    double texture = 0;           // clutter: robust spread of the surround (log2)
    double contrast = 0;          // depth (log2) / clutter: visibility against the surround
    double elong = 1;             // elongation of the observed dip (1 = round)
    int source = 0;               // SRC_*
    int id = -1;                  // album cluster id, -1 if none
    // ---- data of the removal methods (filled by prepare_removal) ----
    // Fast: diffraction terms of the parametric model, E = a + rho:
    //   T = T_geo * exp(g(d / E)), g a smooth radial curve: knots every 0.1 E from 0 to 1.6 E
    //   (linear between knots, 0 beyond 1.8 E). Real shadows have a brighter centre, a darker
    //   ring and a bright fringe just outside that the geometric disc does not have.
    float g[17] = {0};
    bool has_g = false;
    // Precise: measured transmission, direction-aware. For radial bin i (radius i*prof_step),
    // channel c: prof[(i*3 + c)*5 + h], h = {mean, cos, sin, cos 2th, sin 2th}.
    std::vector<float> prof;
    double prof_step = 0;
    // Heal: a cloned patch replacing the shadow. Active pixels, top-down; RGBA code
    // values, A = blend weight. Centre (x, y), radius patch_r.
    std::vector<float> patch;
    int px0 = 0, py0 = 0, pw = 0, ph = 0;
    double patch_r = 0;
    double outer() const { return a + rho; }
};
enum RemovalMethod { RM_FAST = 0, RM_PRECISE = 1, RM_HEAL = 2 };
const int PROF_NH = 5;
const int G_KNOTS = 17;         // Spot::g, every 0.1 E (the dark ring inside a real shadow is ~0.1 E wide)
// Value of the diffraction curve at u = d / E.
inline double diffraction_g(const float g[G_KNOTS], double u) {
    if (u >= 1.8) return 0.0;
    const double t = u / 0.1;
    const int k = int(t);
    if (k >= G_KNOTS - 1) return double(g[G_KNOTS - 1]) * (1.8 - u) / 0.2;   // fade to 0 over 1.6..1.8 E
    const double f = t - k;
    return g[k] * (1 - f) + g[k + 1] * f;
}
enum SpotSource { SRC_DETECTED = 0, SRC_ALBUM = 1, SRC_MANUAL = 2, SRC_WEAK = 3 };

double overlap_frac(double d, double a, double rho);
double spot_frac(double d, double a, double rho, double soft);
// Radius beyond which a spot has no effect.
inline double spot_reach(const Spot& s, double soft) {
    const double E = s.a + s.rho;
    double r = E + soft + 1.0;
    if (s.has_g) r = std::max(r, 1.8 * E + soft + 1.0);   // the diffraction curve
    if (!s.prof.empty()) r = std::max(r, s.prof_step * double(s.prof.size() / (3 * PROF_NH)));
    if (!s.patch.empty()) r = std::max(r, s.patch_r);
    return r;
}

// ------------------------------------------------------------------ analysis
// Everything the detector derives from one frame. Built once per frame and cached.
// Per-pixel noise of log2 luminance as a function of log2 luminance.
struct NoiseProfile {
    double lo = -12, hi = 2;        // log2 luminance range covered
    std::vector<double> sigma;      // one value per bin (monotone-cleaned)
    double at(double L) const;
};

struct Frame {
    int full_w = 0, full_h = 0;     // active area size (full resolution)
    int crop_x = 0, crop_y = 0;     // active area origin in the host image (top-down rows)
    int enc = 0;
    std::vector<Img> lin;           // pyramid: lin[l] RGB linear at 1/2^l (lin[0] empty: read from the view)
    std::vector<Img> lum;           // log2(luminance + eps) at each level (lum[0] empty)
    std::vector<Img> clip;          // fraction of clipped full-res pixels (level >= 1)
    std::vector<NoiseProfile> noise;// per level (noise[0] = full resolution)
    double eps = 1e-4;              // luminance floor added before the log
    double lum_mid = 0.18;          // median linear luminance
    uint64_t hash = 0;              // content hash (coarse level)
    int levels() const { return int(lin.size()); }
};

// Box sum over a (2h+1)^2 window clipped to the image (1-channel images).
void box_sum(const Img& src, int h, Img& dst);

struct DetectParams {
    double sensitivity = 0.5;       // 0..1, moves every threshold together
    double min_depth = 0.01;        // smallest attenuation reported (fraction)
    double max_radius_frac = 0.02;  // largest spot radius, fraction of the long side
    double soft_frac = 0.00025;     // edge softness, fraction of the long side
    bool allow_chroma = false;      // accept strongly coloured dips
    bool shared_rho = true;         // enforce one cone radius (one aperture) per frame
    int max_candidates = 6000;      // before the surround gate
    int max_fits = 600;             // after it
    bool debug = false;             // keep every fit in DetectResult::all_fits
};


// Fit a spot near a given position (manual placement, album refinement).
// prior: optional priors (a, k, rho, position); returns false if no dip there.
struct FitPrior {
    bool use = false;
    double x = 0, y = 0, pos_sigma = 1;      // px
    double a = 0, a_sigma = 0;               // relative (log) sigma, 0 = unconstrained
    double rho = 0, rho_sigma = 0;           // relative (log) sigma
    double k[3] = {0, 0, 0}; double k_sigma = 0;
    // Optional starting point (one of the two starts), independent of the priors.
    bool seeded = false;
    double seed_a = 0, seed_rho = 0, seed_k[3] = {0.5, 0.5, 0.5};
};

// The circle-overlap profile is symmetric in (a, rho) up to a scale that the
// opacity absorbs: (a, rho, k) and (rho, a, k a^2 / rho^2) cast the same shadow.
// Returns false when the swapped opacity would exceed 1 (not physical).
bool swapped_reading(const Spot& s, Spot& out);
struct FitResult {
    Spot s;
    bool ok = false;
    double chi_gain = 0;   // sqrt(delta chi2) / sigma: significance of the dip
    double sigma = 0;      // clutter of the surround (log2)
    double contrast = 0;   // depth(log2) / clutter
    double shape = 0;      // core residual RMS beyond clutter / depth(log2)
    double elong = 1;      // sqrt of the eigenvalue ratio of the observed dip's second moments
    double offset = 0;     // centroid of the observed dip off the fitted centre, / (a + rho)
    double chroma_r = 0, chroma_b = 0;   // ln of the log-dip ratios R/G and B/G
    double rho_rel_err = 1;// relative uncertainty of rho (from curvature)
};
FitResult fit_spot(const View& v, int enc, const Frame& f, double x, double y, double r_hint,
                   double soft, const FitPrior& prior = FitPrior(), int force_level = -1);

struct DetectResult {
    std::vector<Spot> accepted;     // confident single-frame detections
    std::vector<Spot> weak;         // lower-confidence candidates (album evidence)
    double rho = 0;                 // shared cone radius of this frame (px), 0 if unknown
    int rho_support = 0;            // how many spots determined it
    int n_candidates = 0;
    std::vector<FitResult> all_fits;   // DetectParams::debug only
    std::vector<std::vector<double>> cand_dump;  // debug: x, y, r, z, c, clutter, level, stage (0 raw, 1 gated, 2 fitted)
};

// Encoding decode applied; RGBA/RGB host view -> pyramid. Black bars are detected
// and excluded (their bbox becomes the active area).
void build_frame(const View& v, int enc, Frame& f, bool detect_bars = true);

// Single-frame detection.
DetectResult detect(const View& v, int enc, const Frame& f, const DetectParams& p);

// Manual pointing: find the dust shadow near (x, y) within r_search px. Candidates
// are the deepest dips of a dust-sized box contrast in the window, each fitted; the
// best (most visible, dust-shaped, inside the window) wins. rho_hint (px, 0 = unknown)
// is the frame's aperture when known.
FitResult find_dust_near(const View& v, int enc, const Frame& f, double x, double y, double r_search,
                         double soft, double rho_hint);

// Stable position label of a spot, e.g. "C4": column letter A..T across the width,
// row number down (square cells), then a/b/c when a cell holds several spots.
std::string spot_label(double x, double y, int w, int h);
void label_spots(std::vector<Spot>& spots, int w, int h, std::vector<std::string>& labels);

// ------------------------------------------------------------------ correction
struct CorrectParams {
    double strength = 1.0;
    double floor = 0.2;       // smallest transmission divided by (gain cap 1/floor)
    double soft = 1.0;        // edge softness, px
    bool heal = false;        // fill cores held back by the floor from their surround
    double depth_rgb[3] = {1, 1, 1};
    int method = RM_FAST;     // which per-spot data is used (see Spot)
};
struct HealPlane { bool on = false; double b[3][3] = {{0}}; };
// Heal planes for spots in HOST pixel coordinates (crop already added).
std::vector<HealPlane> heal_planes(const View& in, int enc, const std::vector<Spot>& host_spots, const CorrectParams& p);
// out (same layout as the view) = encode(decode(in) / T). Pixels outside every
// spot's reach are copied unchanged, bit for bit.
void apply_correction(const View& in, float* out, std::ptrdiff_t out_stride, int out_comps, int enc,
                      int crop_x, int crop_y, const std::vector<Spot>& spots, const CorrectParams& p);
// Transmission (effective, after strength and floor) at one pixel; RGB.
// Fill the per-spot data of a removal method (needs the image):
//   RM_FAST     diffraction curve g (all spots; faint ones borrow the photo's median curve)
//   RM_PRECISE  + measured direction-aware profiles for clear spots
//   RM_HEAL     + cloned patches (spots without a clean source keep the fast model)
void prepare_removal(const View& v, int enc, int crop_x, int crop_y, std::vector<Spot>& spots, double soft, int method);
void eval_T(const std::vector<Spot>& spots, const std::vector<int>& idx, double px, double py,
            const CorrectParams& p, double T[3]);

// ------------------------------------------------------------------ utilities
uint64_t fnv1a(const void* data, size_t n, uint64_t h = 1469598103934665603ULL);
double median(std::vector<double> v);
double weighted_median(std::vector<std::pair<double, double>> vw);
// Least-squares plane v = b0 + b1 x + b2 y. Returns false if degenerate (beta = mean, 0, 0).
bool plane_fit(const std::vector<double>& x, const std::vector<double>& y, const std::vector<double>& v, double beta[3]);
// Solve a 3x3 system S b = r (Cramer). Returns false if singular.
bool solve3(const double S[3][3], const double r[3], double b[3]);

}  // namespace sd
