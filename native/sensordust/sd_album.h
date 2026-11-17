// Album: dust shared by many photos from the same body.
//
// Dust sits on the sensor, so across a set of photos it stays at the same SENSOR
// position while the scene changes. Every photo that passes through the plugin
// leaves a small "dip map" (how much darker each point is than its surround, in
// log2, at ~1536 px on the long side) and a weight map (how smooth it is there).
// The album stacks them in sensor coordinates, each photo weighted by its own
// smoothness: dust adds up, scene content from one photo is outvoted by the
// others. Spots found in the stack are then corrected in every photo, including
// those where texture hides them from single-frame detection.
#pragma once
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "sd_core.h"
#include "sd_json.h"

namespace sd {

const int STACK_N = 1536;          // sensor stack grid: STACK_N x STACK_N over [-0.5, 0.5]^2 (long-side units)

struct Layer {
    int w = 0, h = 0;              // layer grid (photo orientation)
    double scale = 1;              // photo active px per layer px
    std::vector<int16_t> dip;      // log2 dip, DIP_Q per step (positive = darker than surround)
    std::vector<uint8_t> wt;       // weight, log-quantised
    static constexpr double DIP_Q = 0.0005;
    double dip_at(size_t i) const { return dip[i] * DIP_Q; }
    double wt_at(size_t i) const;
    static uint8_t wt_code(double w);
};

struct PhotoRecord {
    std::string id;
    int w = 0, h = 0;              // active area
    int orient = -1;               // 0, 90, 180, 270: photo = sensor rotated clockwise; -1 unsolved
    bool orient_locked = false;    // set by the user; never re-solved
    double rho = 0;                // cone radius / long side, 0 if unknown
    std::string added;
    std::vector<Spot> strong;      // confident detections, photo px / long side (x, y centre-origin)
};

struct AlbumParams {
    double z_min = 8;              // stack significance (sigma) for a spot
    double neff_min = 1.6;         // effective number of photos behind a spot
    double min_depth = 0.01;
    int portrait_default = 90;
};

// A spot found in the stack.
struct StackSpot {
    int id = 0;
    double u = 0, v = 0;           // sensor, long-side units
    double r = 0;                  // half-depth radius, long-side units
    double dip = 0;                // stacked dip at the peak (log2)
    double z = 0, neff = 0;
    // particle estimate from photos where it is clearly visible (0 if none)
    double a = 0, k[3] = {0, 0, 0};
    int n_measured = 0;
};

struct Stack {
    long long version = -1;
    int n_photos = 0;
    std::vector<float> S, W, W2;   // weighted mean dip, sum of weights, sum of squared weights
    std::vector<StackSpot> spots;
    std::vector<int> orient;       // solved orientation per photo (album order)
};

class Album {
public:
    std::vector<PhotoRecord> photos;
    int find(const std::string& id) const;
    void upsert(const PhotoRecord& r);
    bool remove(const std::string& id);
    json::Value to_json() const;
    static Album from_json(const json::Value& j);
};

// Coordinate maps between a photo's active pixels and sensor coordinates.
void pq_to_uv(double p, double q, int orient, double& u, double& v);
void photo_to_sensor(double x, double y, int w, int h, int orient, double& u, double& v);
void sensor_to_photo(double u, double v, int w, int h, int orient, double& x, double& y);

// The dip map of one frame.
Layer make_layer(const Frame& f);

// Stack an album (layers loaded through the store), solve orientations, find spots.
void build_stack(const Album& album, const std::vector<std::shared_ptr<const Layer>>& layers,
                 const AlbumParams& p, Stack& st);

struct AlbumApplyParams {
    AlbumParams album;
    double soft = 1.0;             // px
    double aperture_scale = 1.0;   // multiplies the cone radius when this photo's own cannot be measured
    int forced_orient = -1;        // -1 auto
};
struct AlbumApplyResult {
    std::vector<Spot> spots;       // to correct in this photo
    int orient = 0;
    double rho = 0;                // px, this photo
    int n_stack = 0, n_in_frame = 0, n_verified = 0, n_hidden = 0, n_absent = 0;
    PhotoRecord record;            // this photo's record (rho and orientation filled in)
};
AlbumApplyResult album_apply(const View& v, int enc, const Frame& f, const DetectResult& det, const Stack& st,
                             const Album& album, const std::string& photo_id, const AlbumApplyParams& p);

PhotoRecord make_record(const Frame& f, const DetectResult& det, const std::string& id);

// Album files: <folder>/<name>.sdalbum (JSON) and <folder>/<name>.layers/<id>.sdl
// (binary dip maps), shared by every instance of the plugin in the process
// (cached, reloaded when the file changes, written atomically).
class AlbumStore {
public:
    static AlbumStore& instance();
    std::string path_for(const std::string& folder, const std::string& name) const;
    Album load(const std::string& path);
    bool save_photo(const std::string& path, const PhotoRecord& r, const Layer& layer);
    bool update_record(const std::string& path, const PhotoRecord& r);   // JSON only, layer kept
    bool remove_photo(const std::string& path, const std::string& id);
    bool reset(const std::string& path);
    long long version(const std::string& path);
    // The stack for the album's current version (built once per version).
    std::shared_ptr<const Stack> stack(const std::string& path, const AlbumParams& p);
private:
    std::mutex mu_;
    struct Entry { std::string path; long long mtime = -1; Album album; };
    std::vector<Entry> cache_;
    struct StackEntry { std::string path; long long version = -1; double key = 0; std::shared_ptr<const Stack> st; };
    std::vector<StackEntry> stacks_;
    Album load_locked(const std::string& path);
    bool write_locked(const std::string& path, const Album& a);
};

std::string default_album_folder();
void make_dirs(const std::string& path);   // mkdir -p
std::string hex64(uint64_t h);
bool write_layer(const std::string& file, const Layer& l);
bool read_layer(const std::string& file, Layer& l);

}  // namespace sd
