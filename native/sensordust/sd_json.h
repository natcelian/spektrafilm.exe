// Minimal JSON value, parser and writer (album files, CLI output).
#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "sd_core.h"

namespace sd {
namespace json {

class Value {
public:
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ };
    Value() = default;
    Value(bool b) : t_(BOOL), b_(b) {}
    Value(int n) : t_(NUM), n_(n) {}
    Value(long long n) : t_(NUM), n_(double(n)) {}
    Value(double n) : t_(NUM), n_(n) {}
    Value(const char* s) : t_(STR), s_(s) {}
    Value(const std::string& s) : t_(STR), s_(s) {}
    static Value array(std::vector<Value> v = {}) { Value x; x.t_ = ARR; x.a_ = std::move(v); return x; }
    static Value object() { Value x; x.t_ = OBJ; return x; }

    Type type() const { return t_; }
    bool is_obj() const { return t_ == OBJ; }
    bool is_arr() const { return t_ == ARR; }
    double num(double def = 0) const { return t_ == NUM ? n_ : (t_ == BOOL ? double(b_) : def); }
    bool boolean(bool def = false) const { return t_ == BOOL ? b_ : (t_ == NUM ? n_ != 0 : def); }
    const std::string& str() const { return s_; }
    const std::vector<Value>& arr() const { return a_; }
    std::vector<Value>& arr() { return a_; }
    const std::map<std::string, Value>& obj() const { return o_; }
    std::map<std::string, Value>& obj() { return o_; }
    size_t size() const { return t_ == ARR ? a_.size() : o_.size(); }
    bool has(const std::string& k) const { return t_ == OBJ && o_.count(k); }
    Value& operator[](const std::string& k) { if (t_ != OBJ) { *this = object(); } return o_[k]; }
    const Value& operator[](const std::string& k) const;
    const Value& operator[](size_t i) const { return a_[i]; }
    void push(Value v) { if (t_ != ARR) *this = array(); a_.push_back(std::move(v)); }
    std::string dump(int indent = -1) const;

private:
    void dump_to(std::string& out, int indent, int depth) const;
    Type t_ = NUL;
    bool b_ = false;
    double n_ = 0;
    std::string s_;
    std::vector<Value> a_;
    std::map<std::string, Value> o_;
};

// Throws std::runtime_error on malformed input.
Value parse(const std::string& text);

}  // namespace json

json::Value spot_to_json(const Spot& s);
json::Value spots_to_json(const std::vector<Spot>& v);
Spot spot_from_json(const json::Value& j);
std::vector<Spot> spots_from_json(const json::Value& j);

}  // namespace sd
