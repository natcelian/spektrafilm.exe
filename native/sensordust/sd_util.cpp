// Threads, encodings, the dust model, small statistics.
#include "sd_core.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <thread>

namespace sd {

static int g_threads = 0;
void set_threads(int n) { g_threads = n; }

void parallel_for(int begin, int end, const std::function<void(int, int)>& fn, int min_chunk) {
    const int n = end - begin;
    if (n <= 0) return;
    int nt = g_threads > 0 ? g_threads : int(std::thread::hardware_concurrency());
    nt = std::max(1, std::min(nt, (n + min_chunk - 1) / std::max(1, min_chunk)));
    if (nt == 1) { fn(begin, end); return; }
    // Dynamic chunks so uneven rows (spots cluster) still balance.
    const int chunk = std::max(min_chunk, n / (nt * 8) + 1);
    std::atomic<int> next(begin);
    auto work = [&]() {
        for (;;) {
            const int b = next.fetch_add(chunk);
            if (b >= end) break;
            fn(b, std::min(end, b + chunk));
        }
    };
    std::vector<std::thread> pool;
    for (int i = 1; i < nt; ++i) pool.emplace_back(work);
    work();
    for (auto& t : pool) t.join();
}

// ------------------------------------------------------------------ encodings
// Constants generated from the published formulas and checked against
// colour-science (see tests/test_encodings.py).
const char* encoding_name(int e) {
    static const char* names[ENC_COUNT] = {
        "Linear", "Rec.709 / Gamma 2.4", "sRGB", "Gamma 2.2",
        "ARRI LogC3 (EI800)", "ARRI LogC4", "DaVinci Intermediate", "Sony S-Log3",
        "RED Log3G10", "Cineon"};
    return (e >= 0 && e < ENC_COUNT) ? names[e] : "?";
}

static inline float spow(float x, float g) { return x < 0 ? -std::pow(-x, g) : std::pow(x, g); }

namespace logc3 { const float cut = 0.010591f, a = 5.555556f, b = 0.052272f, c = 0.247190f, d = 0.385537f, e = 5.367655f, f = 0.092809f; }
namespace logc4 {
const double A = (262144.0 - 16.0) / 117.45, B = (1023.0 - 95.0) / 1023.0, C = 95.0 / 1023.0;
const double S = (7.0 * std::log(2.0) * std::pow(2.0, 7.0 - 14.0 * C / B)) / (A * B);
const double T = (std::pow(2.0, 14.0 * (-C / B) + 6.0) - 64.0) / A;
}
namespace di { const float A = 0.0075f, B = 7.0f, C = 0.07329248f, M = 10.44426855f, LIN_CUT = 0.00262409f, LOG_CUT = 0.02740668f; }
static const float CIN_BLACK = std::pow(10.0f, (95.0f - 685.0f) / 300.0f);

float decode(int enc, float x) {
    switch (enc) {
    case ENC_LINEAR: return x;
    case ENC_REC709_G24: return spow(x, 2.4f);
    case ENC_SRGB: {
        const float ax = std::fabs(x);
        const float y = ax <= 0.04045f ? ax / 12.92f : std::pow((ax + 0.055f) / 1.055f, 2.4f);
        return x < 0 ? -y : y;
    }
    case ENC_GAMMA22: return spow(x, 2.2f);
    case ENC_LOGC3: {
        using namespace logc3;
        return x > e * cut + f ? (std::pow(10.0f, (x - d) / c) - b) / a : (x - f) / e;
    }
    case ENC_LOGC4: {
        using namespace logc4;
        return x >= 0 ? float((std::pow(2.0, 14.0 * (x - C) / B + 6.0) - 64.0) / A) : float(x * S + T);
    }
    case ENC_DAVINCI_INTERMEDIATE: {
        using namespace di;
        return x <= LOG_CUT ? x / M : std::pow(2.0f, x / C - B) - A;
    }
    case ENC_SLOG3:
        return x >= 171.2102946929f / 1023.0f ? std::pow(10.0f, (x * 1023.0f - 420.0f) / 261.5f) * 0.19f - 0.01f
                                             : (x * 1023.0f - 95.0f) * 0.01125f / (171.2102946929f - 95.0f);
    case ENC_LOG3G10: {
        const float a = 0.224282f, b = 155.975327f, c = 0.01f, g = 15.1927f;
        return (x < 0 ? x / g : (std::pow(10.0f, x / a) - 1.0f) / b) - c;
    }
    case ENC_CINEON:
        return (std::pow(10.0f, (1023.0f * x - 685.0f) / 300.0f) - CIN_BLACK) / (1.0f - CIN_BLACK);
    }
    return x;
}

float encode(int enc, float y) {
    switch (enc) {
    case ENC_LINEAR: return y;
    case ENC_REC709_G24: return spow(y, 1.0f / 2.4f);
    case ENC_SRGB: {
        const float ay = std::fabs(y);
        const float x = ay <= 0.0031308f ? ay * 12.92f : 1.055f * std::pow(ay, 1.0f / 2.4f) - 0.055f;
        return y < 0 ? -x : x;
    }
    case ENC_GAMMA22: return spow(y, 1.0f / 2.2f);
    case ENC_LOGC3: {
        using namespace logc3;
        return y > cut ? c * std::log10(std::max(a * y + b, 1e-12f)) + d : e * y + f;
    }
    case ENC_LOGC4: {
        using namespace logc4;
        return y >= T ? float((std::log2(std::max(A * y + 64.0, 1e-12)) - 6.0) / 14.0 * B + C) : float((y - T) / S);
    }
    case ENC_DAVINCI_INTERMEDIATE: {
        using namespace di;
        return y <= LIN_CUT ? y * M : (std::log2(std::max(y + A, 1e-12f)) + B) * C;
    }
    case ENC_SLOG3:
        return y >= 0.01125f ? (420.0f + std::log10(std::max((y + 0.01f) / 0.19f, 1e-12f)) * 261.5f) / 1023.0f
                             : (y * (171.2102946929f - 95.0f) / 0.01125f + 95.0f) / 1023.0f;
    case ENC_LOG3G10: {
        const float a = 0.224282f, b = 155.975327f, c = 0.01f, g = 15.1927f;
        const float v = y + c;
        return v < 0 ? v * g : a * std::log10(std::max(v * b + 1.0f, 1e-12f));
    }
    case ENC_CINEON:
        return (685.0f + 300.0f * std::log10(std::max(y * (1.0f - CIN_BLACK) + CIN_BLACK, 1e-12f))) / 1023.0f;
    }
    return y;
}

// ------------------------------------------------------------------ model
static const double PI = 3.14159265358979323846;

double overlap_frac(double d, double a, double rho) {
    d = std::fabs(d);
    a = std::max(a, 1e-6);
    if (rho < 1e-4) return d < a ? 1.0 : 0.0;   // pinhole limit: hard shadow
    if (d <= std::fabs(a - rho)) {
        const double m = std::min(a, rho);
        return (m * m) / (rho * rho);
    }
    if (d >= a + rho) return 0.0;
    const double dd = std::max(d, 1e-9);
    const double c1 = std::clamp((dd * dd + a * a - rho * rho) / (2 * dd * a), -1.0, 1.0);
    const double c2 = std::clamp((dd * dd + rho * rho - a * a) / (2 * dd * rho), -1.0, 1.0);
    const double sq = std::max((-dd + a + rho) * (dd + a - rho) * (dd - a + rho) * (dd + a + rho), 0.0);
    const double area = a * a * std::acos(c1) + rho * rho * std::acos(c2) - 0.5 * std::sqrt(sq);
    return area / (PI * rho * rho);
}

// 5-tap radial smoothing (1 4 6 4 1)/16 over +-soft: OLPF + diffraction.
double spot_frac(double d, double a, double rho, double soft) {
    if (soft <= 0) return overlap_frac(d, a, rho);
    return (1.0 * overlap_frac(std::fabs(d - soft), a, rho) + 4.0 * overlap_frac(std::fabs(d - 0.5 * soft), a, rho) +
            6.0 * overlap_frac(d, a, rho) + 4.0 * overlap_frac(d + 0.5 * soft, a, rho) +
            1.0 * overlap_frac(d + soft, a, rho)) / 16.0;
}

// ------------------------------------------------------------------ utilities
uint64_t fnv1a(const void* data, size_t n, uint64_t h) {
    const unsigned char* p = static_cast<const unsigned char*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

double median(std::vector<double> v) {
    if (v.empty()) return 0;
    const size_t m = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + m, v.end());
    double hi = v[m];
    if (v.size() % 2) return hi;
    const double lo = *std::max_element(v.begin(), v.begin() + m);
    return 0.5 * (lo + hi);
}

bool solve3(const double S[3][3], const double r[3], double b[3]) {
    const double det = S[0][0] * (S[1][1] * S[2][2] - S[1][2] * S[2][1]) - S[0][1] * (S[1][0] * S[2][2] - S[1][2] * S[2][0]) +
                       S[0][2] * (S[1][0] * S[2][1] - S[1][1] * S[2][0]);
    if (!(std::fabs(det) > 1e-18)) return false;
    for (int col = 0; col < 3; ++col) {
        double M[3][3];
        for (int u = 0; u < 3; ++u)
            for (int w = 0; w < 3; ++w) M[u][w] = (w == col) ? r[u] : S[u][w];
        b[col] = (M[0][0] * (M[1][1] * M[2][2] - M[1][2] * M[2][1]) - M[0][1] * (M[1][0] * M[2][2] - M[1][2] * M[2][0]) +
                  M[0][2] * (M[1][0] * M[2][1] - M[1][1] * M[2][0])) / det;
    }
    return true;
}

bool plane_fit(const std::vector<double>& x, const std::vector<double>& y, const std::vector<double>& v, double beta[3]) {
    double S[3][3] = {{0}}, B[3] = {0};
    for (size_t k = 0; k < v.size(); ++k) {
        const double f3[3] = {1, x[k], y[k]};
        for (int u = 0; u < 3; ++u) {
            B[u] += f3[u] * v[k];
            for (int w = 0; w < 3; ++w) S[u][w] += f3[u] * f3[w];
        }
    }
    if (solve3(S, B, beta)) return true;
    beta[0] = v.empty() ? 0 : B[0] / double(v.size());
    beta[1] = beta[2] = 0;
    return false;
}

double weighted_median(std::vector<std::pair<double, double>> vw) {
    if (vw.empty()) return 0;
    std::sort(vw.begin(), vw.end());
    double tot = 0;
    for (auto& p : vw) tot += p.second;
    double acc = 0;
    for (auto& p : vw) {
        acc += p.second;
        if (acc >= 0.5 * tot) return p.first;
    }
    return vw.back().first;
}

}  // namespace sd
