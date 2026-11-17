// A plain C interface to the SensorDust core, for the Dyeworks' Reco tab (called through ctypes).
// BSD 3-Clause, see LICENSE.
//
// One session wraps one decoded frame: its pyramid is built once, then detection, manual pointing,
// the album and the correction all work on it. Everything but the pixels crosses the boundary as
// JSON text; the strings returned stay valid until the next call on the same thread.
#include "sd_core.h"
#include "sd_album.h"
#include "sd_json.h"

#include <cmath>
#include <exception>
#include <memory>
#include <string>
#include <vector>

#ifdef _WIN32
#define SD_API extern "C" __declspec(dllexport)
#else
#define SD_API extern "C"
#endif

namespace {

struct Session {
    sd::View view;
    int enc = 0;
    sd::Frame frame;
    sd::DetectResult det;
    bool detected = false;
};

thread_local std::string g_out;

const char* reply(const sd::json::Value& v) {
    g_out = v.dump();
    return g_out.c_str();
}

const char* fail(const char* what) {
    sd::json::Value o = sd::json::Value::object();
    o["error"] = what;
    return reply(o);
}

sd::json::Value num_array(const std::vector<double>& v) {
    sd::json::Value a = sd::json::Value::array();
    for (double x : v) a.push(sd::json::Value(x));
    return a;
}

double get(const sd::json::Value& j, const char* key, double def) {
    return j.has(key) ? j[key].num(def) : def;
}

}  // namespace

SD_API void* sd_session_new(const float* pixels, int w, int h, int comps, int enc, int threads) {
    try {
        if (threads > 0) sd::set_threads(threads);
        auto* s = new Session();
        s->view.base = pixels;
        s->view.w = w;
        s->view.h = h;
        s->view.comps = comps;
        s->view.stride = std::ptrdiff_t(w) * comps;
        s->enc = enc;
        sd::build_frame(s->view, enc, s->frame);
        return s;
    } catch (...) {
        return nullptr;
    }
}

SD_API void sd_session_free(void* handle) {
    delete static_cast<Session*>(handle);
}

// The frame's active area: crop x, y, width, height, and a content hash.
SD_API const char* sd_session_info(void* handle) {
    try {
        const Session* s = static_cast<Session*>(handle);
        sd::json::Value o = sd::json::Value::object();
        o["crop"] = num_array({double(s->frame.crop_x), double(s->frame.crop_y), double(s->frame.full_w), double(s->frame.full_h)});
        o["hash"] = sd::hex64(s->frame.hash);
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

SD_API const char* sd_detect(void* handle, const char* params_json) {
    try {
        Session* s = static_cast<Session*>(handle);
        const sd::json::Value p = sd::json::parse(params_json);
        sd::DetectParams dp;
        dp.sensitivity = get(p, "sensitivity", dp.sensitivity);
        dp.min_depth = get(p, "min_depth", dp.min_depth);
        dp.max_radius_frac = get(p, "max_radius_frac", dp.max_radius_frac);
        dp.soft_frac = get(p, "soft_frac", dp.soft_frac);
        dp.allow_chroma = p.has("allow_chroma") && p["allow_chroma"].boolean();
        dp.shared_rho = !p.has("shared_rho") || p["shared_rho"].boolean(true);
        s->det = sd::detect(s->view, s->enc, s->frame, dp);
        s->detected = true;
        sd::json::Value o = sd::json::Value::object();
        o["rho"] = s->det.rho;
        o["rho_support"] = s->det.rho_support;
        o["n_candidates"] = s->det.n_candidates;
        o["accepted"] = sd::spots_to_json(s->det.accepted);
        o["weak"] = sd::spots_to_json(s->det.weak);
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

// Stable position labels ("C4"); returns the spots in labelled order and one label per spot.
SD_API const char* sd_label(void* handle, const char* spots_json) {
    try {
        const Session* s = static_cast<Session*>(handle);
        std::vector<sd::Spot> spots = sd::spots_from_json(sd::json::parse(spots_json));
        std::vector<std::string> labels;
        sd::label_spots(spots, s->frame.full_w, s->frame.full_h, labels);
        sd::json::Value o = sd::json::Value::object();
        o["spots"] = sd::spots_to_json(spots);
        sd::json::Value l = sd::json::Value::array();
        for (const std::string& t : labels) l.push(sd::json::Value(t));
        o["labels"] = l;
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

// Manual pointing: the dust near (x, y) within r pixels.
SD_API const char* sd_find_near(void* handle, double x, double y, double r, double soft, double rho_hint) {
    try {
        const Session* s = static_cast<Session*>(handle);
        const sd::FitResult fr = sd::find_dust_near(s->view, s->enc, s->frame, x, y, r, soft, rho_hint);
        sd::json::Value o = sd::json::Value::object();
        o["ok"] = fr.ok;
        o["spot"] = sd::spot_to_json(fr.s);
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

// The album: learn this frame (optionally), then the spots the album says to correct in it.
// Needs sd_detect to have run on this session.
SD_API const char* sd_album(void* handle, const char* album_path, const char* photo_id, int learn,
                            double z_min, double neff_min, int forced_orient, double soft) {
    try {
        Session* s = static_cast<Session*>(handle);
        if (!s->detected) return fail("detect first");
        const std::string path = album_path, id = photo_id;
        sd::AlbumStore& store = sd::AlbumStore::instance();
        sd::AlbumApplyParams ap;
        ap.album.z_min = z_min;
        ap.album.neff_min = neff_min;
        ap.forced_orient = forced_orient;
        ap.soft = soft;
        if (learn) {
            sd::PhotoRecord rec = sd::make_record(s->frame, s->det, id);
            const sd::Album current = store.load(path);
            const int i = current.find(id);
            if (i >= 0) {
                rec.orient = current.photos[i].orient;
                rec.orient_locked = current.photos[i].orient_locked;
            }
            store.save_photo(path, rec, sd::make_layer(s->frame));
        }
        const sd::Album album = store.load(path);
        std::shared_ptr<const sd::Stack> stack = store.stack(path, ap.album);
        sd::AlbumApplyResult ar = sd::album_apply(s->view, s->enc, s->frame, s->det, *stack, album, id, ap);
        if (learn) store.save_photo(path, ar.record, sd::make_layer(s->frame));
        sd::json::Value o = sd::json::Value::object();
        o["orient"] = ar.orient;
        o["rho"] = ar.rho;
        o["n_stack"] = ar.n_stack;
        o["n_in_frame"] = ar.n_in_frame;
        o["n_verified"] = ar.n_verified;
        o["n_hidden"] = ar.n_hidden;
        o["n_absent"] = ar.n_absent;
        o["photos_in_album"] = int(album.photos.size());
        o["spots"] = sd::spots_to_json(ar.spots);
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

SD_API int sd_album_forget(const char* album_path, const char* photo_id) {
    try {
        return sd::AlbumStore::instance().remove_photo(album_path, photo_id) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

SD_API int sd_album_reset(const char* album_path) {
    try {
        return sd::AlbumStore::instance().reset(album_path) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

// The removal data a method needs (measured curves, profiles, heal patches), added to each spot.
SD_API const char* sd_prepare(void* handle, const char* spots_json, int method, double soft) {
    try {
        const Session* s = static_cast<Session*>(handle);
        std::vector<sd::Spot> spots = sd::spots_from_json(sd::json::parse(spots_json));
        sd::prepare_removal(s->view, s->enc, s->frame.crop_x, s->frame.crop_y, spots, soft, method);
        sd::json::Value o = sd::json::Value::object();
        o["spots"] = sd::spots_to_json(spots);
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

// out has the frame's layout (h x w x comps floats); pixels outside every spot are copied unchanged.
SD_API const char* sd_correct(void* handle, const char* spots_json, const char* params_json, float* out) {
    try {
        const Session* s = static_cast<Session*>(handle);
        const sd::json::Value p = sd::json::parse(params_json);
        std::vector<sd::Spot> spots = sd::spots_from_json(sd::json::parse(spots_json));
        sd::CorrectParams cp;
        cp.strength = get(p, "strength", cp.strength);
        cp.floor = get(p, "floor", cp.floor);
        cp.soft = get(p, "soft", cp.soft);
        cp.heal = p.has("heal") && p["heal"].boolean();
        cp.method = int(get(p, "method", sd::RM_FAST));
        sd::apply_correction(s->view, out, s->view.stride, s->view.comps, s->enc,
                             s->frame.crop_x, s->frame.crop_y, spots, cp);
        sd::json::Value o = sd::json::Value::object();
        o["ok"] = true;
        o["corrected"] = int(spots.size());
        return reply(o);
    } catch (const std::exception& e) {
        return fail(e.what());
    }
}

SD_API const char* sd_version() {
    return "1";
}
