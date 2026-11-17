#include "sd_json.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>

namespace sd {
namespace json {

const Value& Value::operator[](const std::string& k) const {
    static const Value null;
    if (t_ != OBJ) return null;
    auto it = o_.find(k);
    return it == o_.end() ? null : it->second;
}

static void esc(std::string& out, const std::string& s) {
    out += '"';
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                out += b;
            } else out += c;
        }
    }
    out += '"';
}

void Value::dump_to(std::string& out, int indent, int depth) const {
    auto nl = [&](int d) {
        if (indent < 0) return;
        out += '\n';
        out.append(size_t(indent) * d, ' ');
    };
    switch (t_) {
    case NUL: out += "null"; break;
    case BOOL: out += b_ ? "true" : "false"; break;
    case NUM: {
        if (!std::isfinite(n_)) { out += "null"; break; }
        char b[32];
        if (n_ == std::floor(n_) && std::fabs(n_) < 1e15) std::snprintf(b, sizeof b, "%.0f", n_);
        else std::snprintf(b, sizeof b, "%.9g", n_);
        out += b;
        break;
    }
    case STR: esc(out, s_); break;
    case ARR: {
        out += '[';
        // short numeric arrays stay on one line
        bool flat = a_.size() <= 16;
        for (auto& v : a_) if (v.t_ == ARR || v.t_ == OBJ) flat = false;
        for (size_t i = 0; i < a_.size(); ++i) {
            if (i) out += ',';
            if (!flat) nl(depth + 1);
            a_[i].dump_to(out, indent, depth + 1);
        }
        if (!flat && !a_.empty()) nl(depth);
        out += ']';
        break;
    }
    case OBJ: {
        out += '{';
        size_t i = 0;
        for (auto& kv : o_) {
            if (i++) out += ',';
            nl(depth + 1);
            esc(out, kv.first);
            out += indent >= 0 ? ": " : ":";
            kv.second.dump_to(out, indent, depth + 1);
        }
        if (!o_.empty()) nl(depth);
        out += '}';
        break;
    }
    }
}

std::string Value::dump(int indent) const {
    std::string s;
    dump_to(s, indent, 0);
    return s;
}

namespace {
struct Parser {
    const std::string& s;
    size_t i = 0;
    [[noreturn]] void fail(const char* what) {
        throw std::runtime_error(std::string("JSON: ") + what + " at " + std::to_string(i));
    }
    void ws() { while (i < s.size() && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) ++i; }
    bool lit(const char* w) {
        size_t n = 0;
        while (w[n]) ++n;
        if (s.compare(i, n, w) == 0) { i += n; return true; }
        return false;
    }
    std::string str() {
        if (s[i] != '"') fail("expected string");
        ++i;
        std::string out;
        while (i < s.size() && s[i] != '"') {
            char c = s[i++];
            if (c == '\\') {
                if (i >= s.size()) fail("bad escape");
                char e = s[i++];
                switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                case 'u': {
                    if (i + 4 > s.size()) fail("bad \\u");
                    const unsigned cp = unsigned(std::strtoul(s.substr(i, 4).c_str(), nullptr, 16));
                    i += 4;
                    if (cp < 0x80) out += char(cp);
                    else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
                    else { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
                    break;
                }
                default: out += e;
                }
            } else out += c;
        }
        if (i >= s.size()) fail("unterminated string");
        ++i;
        return out;
    }
    Value val() {
        ws();
        if (i >= s.size()) fail("unexpected end");
        const char c = s[i];
        if (c == '{') {
            ++i;
            Value o = Value::object();
            ws();
            if (s[i] == '}') { ++i; return o; }
            for (;;) {
                ws();
                std::string k = str();
                ws();
                if (s[i] != ':') fail("expected :");
                ++i;
                o[k] = val();
                ws();
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == '}') { ++i; return o; }
                fail("expected , or }");
            }
        }
        if (c == '[') {
            ++i;
            Value a = Value::array();
            ws();
            if (s[i] == ']') { ++i; return a; }
            for (;;) {
                a.push(val());
                ws();
                if (s[i] == ',') { ++i; continue; }
                if (s[i] == ']') { ++i; return a; }
                fail("expected , or ]");
            }
        }
        if (c == '"') return Value(str());
        if (lit("true")) return Value(true);
        if (lit("false")) return Value(false);
        if (lit("null")) return Value();
        char* end = nullptr;
        const double d = std::strtod(s.c_str() + i, &end);
        if (end == s.c_str() + i) fail("bad value");
        i = size_t(end - s.c_str());
        return Value(d);
    }
};
}  // namespace

Value parse(const std::string& text) {
    Parser p{text};
    Value v = p.val();
    p.ws();
    if (p.i != text.size()) p.fail("trailing characters");
    return v;
}

}  // namespace json

json::Value spot_to_json(const Spot& s) {
    json::Value o = json::Value::object();
    o["x"] = s.x; o["y"] = s.y; o["a"] = s.a; o["rho"] = s.rho;
    o["k"] = json::Value::array({json::Value(s.k[0]), json::Value(s.k[1]), json::Value(s.k[2])});
    o["depth"] = s.depth; o["z"] = s.z; o["shape"] = s.shape; o["texture"] = s.texture; o["contrast"] = s.contrast; o["elong"] = s.elong;
    o["source"] = s.source; o["id"] = s.id;
    if (s.has_g) { json::Value gg = json::Value::array(); for (float x : s.g) gg.push(json::Value(double(x))); o["g"] = gg; }
    return o;
}

json::Value spots_to_json(const std::vector<Spot>& v) {
    json::Value a = json::Value::array();
    for (const Spot& s : v) a.push(spot_to_json(s));
    return a;
}

Spot spot_from_json(const json::Value& j) {
    Spot s;
    s.x = j["x"].num(); s.y = j["y"].num(); s.a = j["a"].num(1); s.rho = j["rho"].num(1);
    const json::Value& k = j["k"];
    if (k.is_arr() && k.size() == 3) for (int c = 0; c < 3; ++c) s.k[c] = k[c].num(1);
    s.depth = j["depth"].num(); s.z = j["z"].num(); s.shape = j["shape"].num();
    s.texture = j["texture"].num(); s.contrast = j["contrast"].num(); s.elong = j["elong"].num(1); s.source = int(j["source"].num()); s.id = int(j["id"].num(-1));
    return s;
}

std::vector<Spot> spots_from_json(const json::Value& j) {
    std::vector<Spot> v;
    if (j.is_arr()) for (const auto& e : j.arr()) v.push_back(spot_from_json(e));
    return v;
}

}  // namespace sd
