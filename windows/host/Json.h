#pragma once
#include <yyjson.h>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

namespace tv {

class JsonVal {
public:
    JsonVal() = default;
    explicit JsonVal(yyjson_val* v) : v_(v) {}

    explicit operator bool() const { return v_ != nullptr; }

    bool isObject() const { return v_ && yyjson_is_obj(v_); }
    bool isArray() const { return v_ && yyjson_is_arr(v_); }
    bool isString() const { return v_ && yyjson_is_str(v_); }
    bool isBool() const { return v_ && yyjson_is_bool(v_); }
    bool isNum() const { return v_ && yyjson_is_num(v_); }
    bool isInt() const { return v_ && yyjson_is_int(v_); }
    bool isNull() const { return !v_ || yyjson_is_null(v_); }

    size_t size() const {
        if (!v_) return 0;
        if (yyjson_is_arr(v_)) return yyjson_arr_size(v_);
        if (yyjson_is_obj(v_)) return yyjson_obj_size(v_);
        return 0;
    }

    JsonVal get(const char* key) const {
        return isObject() ? JsonVal(yyjson_obj_get(v_, key)) : JsonVal();
    }
    JsonVal get(std::string_view key) const {
        return isObject() ? JsonVal(yyjson_obj_getn(v_, key.data(), key.size())) : JsonVal();
    }
    JsonVal operator[](const char* key) const { return get(key); }
    JsonVal operator[](std::string_view key) const { return get(key); }

    bool contains(const char* key) const { return static_cast<bool>(get(key)); }
    bool contains(std::string_view key) const { return static_cast<bool>(get(key)); }

    std::string str(std::string_view def = {}) const {
        if (isString()) return std::string(yyjson_get_str(v_), yyjson_get_len(v_));
        return std::string(def);
    }
    std::string str(const char* key, std::string_view def = {}) const {
        return get(key).str(def);
    }

    bool boolean(bool def = false) const {
        return isBool() ? yyjson_get_bool(v_) : def;
    }
    bool boolean(const char* key, bool def = false) const {
        return get(key).boolean(def);
    }

    int64_t i64(int64_t def = 0) const {
        if (!v_) return def;
        if (yyjson_is_sint(v_)) return yyjson_get_sint(v_);
        if (yyjson_is_uint(v_)) return static_cast<int64_t>(yyjson_get_uint(v_));
        if (yyjson_is_real(v_)) return static_cast<int64_t>(yyjson_get_real(v_));
        return def;
    }
    int64_t i64(const char* key, int64_t def = 0) const {
        return get(key).i64(def);
    }

    int i32(int def = 0) const { return static_cast<int>(i64(def)); }
    int i32(const char* key, int def = 0) const { return static_cast<int>(get(key).i64(def)); }

    double num(double def = 0.0) const {
        return isNum() ? yyjson_get_num(v_) : def;
    }
    double num(const char* key, double def = 0.0) const {
        return get(key).num(def);
    }

    template <class Fn>
    void forEachArray(Fn&& fn) const {
        if (!isArray()) return;
        size_t idx = 0, max = 0;
        yyjson_val* item = nullptr;
        yyjson_arr_foreach(v_, idx, max, item) {
            fn(JsonVal(item));
        }
    }

    template <class Fn>
    void forEachObject(Fn&& fn) const {
        if (!isObject()) return;
        size_t idx = 0, max = 0;
        yyjson_val* key = nullptr;
        yyjson_val* val = nullptr;
        yyjson_obj_foreach(v_, idx, max, key, val) {
            fn(std::string_view(yyjson_get_str(key), yyjson_get_len(key)), JsonVal(val));
        }
    }

private:
    yyjson_val* v_ = nullptr;
};

class JsonDoc {
public:
    JsonDoc() = default;
    explicit JsonDoc(yyjson_doc* d) : doc_(d) {}
    ~JsonDoc() { if (doc_) yyjson_doc_free(doc_); }

    JsonDoc(const JsonDoc&) = delete;
    JsonDoc& operator=(const JsonDoc&) = delete;
    JsonDoc(JsonDoc&& o) noexcept : doc_(std::exchange(o.doc_, nullptr)) {}
    JsonDoc& operator=(JsonDoc&& o) noexcept {
        if (this != &o) {
            if (doc_) yyjson_doc_free(doc_);
            doc_ = std::exchange(o.doc_, nullptr);
        }
        return *this;
    }

    static JsonDoc parse(std::string_view text) {
        if (text.empty()) return {};
        return JsonDoc(yyjson_read(text.data(), text.size(), 0));
    }

    explicit operator bool() const { return doc_ != nullptr; }
    JsonVal root() const { return doc_ ? JsonVal(yyjson_doc_get_root(doc_)) : JsonVal(); }

    bool isObject() const { return root().isObject(); }
    bool isArray() const { return root().isArray(); }
    JsonVal operator[](const char* key) const { return root().get(key); }
    JsonVal operator[](std::string_view key) const { return root().get(key); }

    std::string dump(bool pretty = false, bool escapeUnicode = false) const {
        if (!doc_) return "{}";
        yyjson_mut_doc* mdoc = yyjson_doc_mut_copy(doc_, nullptr);
        if (!mdoc) return "{}";
        yyjson_write_flag flags = (pretty ? YYJSON_WRITE_PRETTY_TWO_SPACES : 0) |
                                  (escapeUnicode ? YYJSON_WRITE_ESCAPE_UNICODE : 0);
        size_t len = 0;
        char* str = yyjson_mut_write(mdoc, flags, &len);
        yyjson_mut_doc_free(mdoc);
        if (!str) return "{}";
        std::string out(str, len);
        std::free(str);
        return out;
    }

    yyjson_mut_doc* mutCopyRaw() const {
        return doc_ ? yyjson_doc_mut_copy(doc_, nullptr) : nullptr;
    }

private:
    yyjson_doc* doc_ = nullptr;
};

class MutJsonVal {
public:
    MutJsonVal() = default;
    MutJsonVal(yyjson_mut_doc* doc, yyjson_mut_val* val) : doc_(doc), val_(val) {}

    explicit operator bool() const { return doc_ != nullptr && val_ != nullptr; }

    MutJsonVal& set(const char* key, yyjson_mut_val* v) {
        if (doc_ && val_ && v) yyjson_mut_obj_put(val_, yyjson_mut_strcpy(doc_, key), v);
        return *this;
    }
    MutJsonVal& set(const char* key, bool v) { return set(key, yyjson_mut_bool(doc_, v)); }
    MutJsonVal& set(const char* key, int v) { return set(key, yyjson_mut_sint(doc_, v)); }
    MutJsonVal& set(const char* key, uint16_t v) { return set(key, yyjson_mut_uint(doc_, v)); }
    MutJsonVal& set(const char* key, int64_t v) { return set(key, yyjson_mut_sint(doc_, v)); }
    MutJsonVal& set(const char* key, uint64_t v) { return set(key, yyjson_mut_uint(doc_, v)); }
    MutJsonVal& set(const char* key, double v) { return set(key, yyjson_mut_real(doc_, v)); }
    MutJsonVal& set(const char* key, const char* v) {
        return set(key, yyjson_mut_strcpy(doc_, v ? v : ""));
    }
    MutJsonVal& set(const char* key, std::string_view v) {
        return set(key, yyjson_mut_strncpy(doc_, v.data(), v.size()));
    }
    MutJsonVal& set(const char* key, const std::string& v) {
        return set(key, std::string_view(v));
    }

    void erase(const char* key) {
        if (val_) yyjson_mut_obj_remove_key(val_, key);
    }

    MutJsonVal addObj(const char* key) {
        auto* o = yyjson_mut_obj(doc_);
        set(key, o);
        return MutJsonVal(doc_, o);
    }
    MutJsonVal addArr(const char* key) {
        auto* a = yyjson_mut_arr(doc_);
        set(key, a);
        return MutJsonVal(doc_, a);
    }

    MutJsonVal& push(yyjson_mut_val* v) {
        if (val_ && v) yyjson_mut_arr_append(val_, v);
        return *this;
    }
    MutJsonVal& push(bool v) { return push(yyjson_mut_bool(doc_, v)); }
    MutJsonVal& push(int v) { return push(yyjson_mut_sint(doc_, v)); }
    MutJsonVal& push(int64_t v) { return push(yyjson_mut_sint(doc_, v)); }
    MutJsonVal& push(uint64_t v) { return push(yyjson_mut_uint(doc_, v)); }
    MutJsonVal& push(double v) { return push(yyjson_mut_real(doc_, v)); }
    MutJsonVal& push(const char* v) { return push(yyjson_mut_strcpy(doc_, v ? v : "")); }
    MutJsonVal& push(std::string_view v) {
        return push(yyjson_mut_strncpy(doc_, v.data(), v.size()));
    }
    MutJsonVal& push(const std::string& v) { return push(std::string_view(v)); }

    MutJsonVal pushObj() {
        auto* o = yyjson_mut_obj(doc_);
        if (val_ && o) yyjson_mut_arr_append(val_, o);
        return MutJsonVal(doc_, o);
    }

private:
    yyjson_mut_doc* doc_ = nullptr;
    yyjson_mut_val* val_ = nullptr;
};

class MutJsonDoc {
public:
    MutJsonDoc() : doc_(yyjson_mut_doc_new(nullptr)) {}
    explicit MutJsonDoc(yyjson_mut_doc* d) : doc_(d) {}
    ~MutJsonDoc() { if (doc_) yyjson_mut_doc_free(doc_); }

    MutJsonDoc(const MutJsonDoc&) = delete;
    MutJsonDoc& operator=(const MutJsonDoc&) = delete;
    MutJsonDoc(MutJsonDoc&& o) noexcept : doc_(std::exchange(o.doc_, nullptr)) {}
    MutJsonDoc& operator=(MutJsonDoc&& o) noexcept {
        if (this != &o) {
            if (doc_) yyjson_mut_doc_free(doc_);
            doc_ = std::exchange(o.doc_, nullptr);
        }
        return *this;
    }

    static MutJsonDoc object() {
        MutJsonDoc d;
        yyjson_mut_doc_set_root(d.doc_, yyjson_mut_obj(d.doc_));
        return d;
    }
    static MutJsonDoc array() {
        MutJsonDoc d;
        yyjson_mut_doc_set_root(d.doc_, yyjson_mut_arr(d.doc_));
        return d;
    }
    static MutJsonDoc parseObjectOrEmpty(std::string_view text) {
        if (!text.empty()) {
            if (auto* idoc = yyjson_read(text.data(), text.size(), 0)) {
                yyjson_val* r = yyjson_doc_get_root(idoc);
                if (r && yyjson_is_obj(r)) {
                    auto* mdoc = yyjson_doc_mut_copy(idoc, nullptr);
                    yyjson_doc_free(idoc);
                    if (mdoc) return MutJsonDoc(mdoc);
                } else {
                    yyjson_doc_free(idoc);
                }
            }
        }
        return object();
    }

    MutJsonVal root() const {
        return MutJsonVal(doc_, doc_ ? yyjson_mut_doc_get_root(doc_) : nullptr);
    }

    std::string dump(bool pretty = false, bool escapeUnicode = false) const {
        if (!doc_) return "{}";
        yyjson_write_flag flags = (pretty ? YYJSON_WRITE_PRETTY_TWO_SPACES : 0) |
                                  (escapeUnicode ? YYJSON_WRITE_ESCAPE_UNICODE : 0);
        size_t len = 0;
        char* str = yyjson_mut_write(doc_, flags, &len);
        if (!str) return "{}";
        std::string out(str, len);
        std::free(str);
        return out;
    }

private:
    yyjson_mut_doc* doc_ = nullptr;
};

} // namespace tv
