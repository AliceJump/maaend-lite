#pragma once

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace maaend_lite {

// Order-preserving lightweight JSON/JSONC value for Zero-DLL MaaFramework v5 pipeline runtime.
class JsonVal {
public:
    enum class Kind : std::uint8_t { Null = 0, Bool, Number, String, Array, Object };
    using ArrayT = std::vector<JsonVal>;
    using ObjectT = std::vector<std::pair<std::string, JsonVal>>;

    JsonVal() = default;
    JsonVal(std::nullptr_t) : kind_(Kind::Null) {}
    JsonVal(bool b) : kind_(Kind::Bool), bool_val_(b) {}
    JsonVal(int v) : kind_(Kind::Number), num_val_(static_cast<double>(v)), is_int_(true), int_val_(v) {}
    JsonVal(std::int64_t v) : kind_(Kind::Number), num_val_(static_cast<double>(v)), is_int_(true), int_val_(v) {}
    JsonVal(double v) : kind_(Kind::Number), num_val_(v), is_int_(false) {}
    JsonVal(const char* s) : kind_(Kind::String), str_val_(s ? s : "") {}
    JsonVal(std::string_view s) : kind_(Kind::String), str_val_(s) {}
    JsonVal(std::string s) : kind_(Kind::String), str_val_(std::move(s)) {}
    JsonVal(ArrayT arr) : kind_(Kind::Array), arr_val_(std::move(arr)) {}
    JsonVal(ObjectT obj) : kind_(Kind::Object), obj_val_(std::move(obj)) {}

    static JsonVal array() { return JsonVal(ArrayT{}); }
    static JsonVal object() { return JsonVal(ObjectT{}); }

    Kind kind() const noexcept { return kind_; }
    bool is_null() const noexcept { return kind_ == Kind::Null; }
    bool is_bool() const noexcept { return kind_ == Kind::Bool; }
    bool is_number() const noexcept { return kind_ == Kind::Number; }
    bool is_int() const noexcept { return kind_ == Kind::Number && is_int_; }
    bool is_string() const noexcept { return kind_ == Kind::String; }
    bool is_array() const noexcept { return kind_ == Kind::Array; }
    bool is_object() const noexcept { return kind_ == Kind::Object; }

    bool as_bool(bool fallback = false) const noexcept { return kind_ == Kind::Bool ? bool_val_ : fallback; }
    double as_number(double fallback = 0.0) const noexcept { return kind_ == Kind::Number ? num_val_ : fallback; }
    std::int64_t as_int(std::int64_t fallback = 0) const noexcept {
        if (kind_ != Kind::Number) return fallback;
        return is_int_ ? int_val_ : static_cast<std::int64_t>(std::llround(num_val_));
    }
    const std::string& as_string() const noexcept {
        static const std::string kEmpty;
        return kind_ == Kind::String ? str_val_ : kEmpty;
    }
    std::string to_display_string() const;

    const ArrayT& as_array() const noexcept {
        static const ArrayT kEmpty;
        return kind_ == Kind::Array ? arr_val_ : kEmpty;
    }
    ArrayT& as_array_mut() {
        if (kind_ != Kind::Array) {
            kind_ = Kind::Array;
            arr_val_.clear();
        }
        return arr_val_;
    }

    const ObjectT& as_object() const noexcept {
        static const ObjectT kEmpty;
        return kind_ == Kind::Object ? obj_val_ : kEmpty;
    }
    ObjectT& as_object_mut() {
        if (kind_ != Kind::Object) {
            kind_ = Kind::Object;
            obj_val_.clear();
        }
        return obj_val_;
    }

    std::size_t size() const noexcept {
        if (kind_ == Kind::Array) return arr_val_.size();
        if (kind_ == Kind::Object) return obj_val_.size();
        return 0;
    }
    bool empty() const noexcept { return size() == 0; }

    bool contains(std::string_view key) const noexcept;
    const JsonVal* find(std::string_view key) const noexcept;
    JsonVal* find_mut(std::string_view key) noexcept;
    const JsonVal& get(std::string_view key) const noexcept;
    void set(std::string_view key, JsonVal val);
    bool erase(std::string_view key);
    void push_back(JsonVal val) { as_array_mut().push_back(std::move(val)); }

    void merge_from(const JsonVal& patch);

    struct InputVar {
        std::string raw_value;
        bool is_int = false;
    };
    void substitute_inputs(const std::unordered_map<std::string, InputVar>& vars);

    bool operator==(const JsonVal& rhs) const noexcept;
    bool operator!=(const JsonVal& rhs) const noexcept { return !(*this == rhs); }

    std::string dump(int indent = -1) const;
    static bool parse(std::string_view text, JsonVal& out, std::string* error_out = nullptr);
    static JsonVal parse_or_null(std::string_view text);

private:
    Kind kind_{Kind::Null};
    bool bool_val_{false};
    bool is_int_{false};
    double num_val_{0.0};
    std::int64_t int_val_{0};
    std::string str_val_{};
    ArrayT arr_val_{};
    ObjectT obj_val_{};
};

bool ReadFileBytesWin32(const std::filesystem::path& path, std::string& out);
bool WriteFileBytesWin32(const std::filesystem::path& path, std::string_view data, bool append = false);
std::filesystem::path GetExeDirWin32();

} // namespace maaend_lite
