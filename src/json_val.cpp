#include "json_val.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace maaend_lite {

bool ReadFileBytesWin32(const std::filesystem::path& path, std::string& out) {
    out.clear();
    HANDLE hf = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    if (!GetFileSizeEx(hf, &sz) || sz.QuadPart < 0 || sz.QuadPart > 256LL * 1024 * 1024) {
        CloseHandle(hf);
        return false;
    }
    out.resize(static_cast<std::size_t>(sz.QuadPart));
    DWORD got = 0;
    bool ok = out.empty() ||
              (ReadFile(hf, out.data(), static_cast<DWORD>(out.size()), &got, nullptr) && got == out.size());
    CloseHandle(hf);
    if (!ok) out.clear();
    return ok;
}

bool WriteFileBytesWin32(const std::filesystem::path& path, std::string_view data, bool append) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    DWORD access = append ? FILE_APPEND_DATA : GENERIC_WRITE;
    DWORD disp = append ? OPEN_ALWAYS : CREATE_ALWAYS;
    HANDLE hf = CreateFileW(path.c_str(), access, FILE_SHARE_READ, nullptr, disp, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return false;
    if (append) {
        LARGE_INTEGER zero{};
        SetFilePointerEx(hf, zero, nullptr, FILE_END);
    }
    DWORD written = 0;
    bool ok = data.empty() ||
              (WriteFile(hf, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
               written == data.size());
    if (ok && !append) FlushFileBuffers(hf);
    CloseHandle(hf);
    return ok;
}

std::filesystem::path GetExeDirWin32() {
    wchar_t buf[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0) return std::filesystem::current_path();
    return std::filesystem::path(buf).parent_path();
}

std::string JsonVal::to_display_string() const {
    switch (kind_) {
        case Kind::Null: return "";
        case Kind::Bool: return bool_val_ ? "true" : "false";
        case Kind::Number: {
            char buf[64]{};
            if (is_int_) {
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(int_val_));
            } else {
                std::snprintf(buf, sizeof(buf), "%.6g", num_val_);
            }
            return buf;
        }
        case Kind::String: return str_val_;
        case Kind::Array: {
            std::string s;
            for (std::size_t i = 0; i < arr_val_.size(); ++i) {
                if (i) s += ", ";
                s += arr_val_[i].to_display_string();
            }
            return s;
        }
        case Kind::Object: return dump(-1);
    }
    return "";
}

bool JsonVal::contains(std::string_view key) const noexcept {
    return find(key) != nullptr;
}

const JsonVal* JsonVal::find(std::string_view key) const noexcept {
    if (kind_ != Kind::Object) return nullptr;
    for (const auto& kv : obj_val_) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

JsonVal* JsonVal::find_mut(std::string_view key) noexcept {
    if (kind_ != Kind::Object) return nullptr;
    for (auto& kv : obj_val_) {
        if (kv.first == key) return &kv.second;
    }
    return nullptr;
}

const JsonVal& JsonVal::get(std::string_view key) const noexcept {
    static const JsonVal kNull;
    const auto* p = find(key);
    return p ? *p : kNull;
}

void JsonVal::set(std::string_view key, JsonVal val) {
    auto& obj = as_object_mut();
    for (auto& kv : obj) {
        if (kv.first == key) {
            kv.second = std::move(val);
            return;
        }
    }
    obj.emplace_back(std::string(key), std::move(val));
}

bool JsonVal::erase(std::string_view key) {
    if (kind_ != Kind::Object) return false;
    for (auto it = obj_val_.begin(); it != obj_val_.end(); ++it) {
        if (it->first == key) {
            obj_val_.erase(it);
            return true;
        }
    }
    return false;
}

void JsonVal::merge_from(const JsonVal& patch) {
    if (!patch.is_object()) {
        *this = patch;
        return;
    }
    if (!is_object()) {
        *this = JsonVal::object();
    }
    for (const auto& [k, v] : patch.as_object()) {
        if (k == "focus" && v.is_object() && v.empty()) {
            set(k, v);
            continue;
        }
        JsonVal* existing = find_mut(k);
        if (existing && existing->is_object() && v.is_object()) {
            existing->merge_from(v);
        } else {
            set(k, v);
        }
    }
}

void JsonVal::substitute_inputs(const std::unordered_map<std::string, InputVar>& vars) {
    if (vars.empty()) return;
    if (kind_ == Kind::String) {
        if (str_val_.size() > 2 && str_val_.front() == '{' && str_val_.back() == '}' &&
            str_val_.find('{', 1) == std::string::npos) {
            std::string key = str_val_.substr(1, str_val_.size() - 2);
            auto it = vars.find(key);
            if (it != vars.end()) {
                if (it->second.is_int) {
                    std::int64_t iv = 0;
                    const auto& rv = it->second.raw_value;
                    auto [ptr, ec] = std::from_chars(rv.data(), rv.data() + rv.size(), iv);
                    if (ec == std::errc() && ptr == rv.data() + rv.size()) {
                        *this = JsonVal(iv);
                        return;
                    }
                }
                str_val_ = it->second.raw_value;
                return;
            }
        }
        std::size_t pos = 0;
        while ((pos = str_val_.find('{', pos)) != std::string::npos) {
            std::size_t end = str_val_.find('}', pos + 1);
            if (end == std::string::npos) break;
            std::string key = str_val_.substr(pos + 1, end - pos - 1);
            auto it = vars.find(key);
            if (it != vars.end()) {
                str_val_.replace(pos, end - pos + 1, it->second.raw_value);
                pos += it->second.raw_value.size();
            } else {
                pos = end + 1;
            }
        }
    } else if (kind_ == Kind::Array) {
        for (auto& item : arr_val_) item.substitute_inputs(vars);
    } else if (kind_ == Kind::Object) {
        for (auto& kv : obj_val_) kv.second.substitute_inputs(vars);
    }
}

bool JsonVal::operator==(const JsonVal& rhs) const noexcept {
    if (kind_ != rhs.kind_) return false;
    switch (kind_) {
        case Kind::Null: return true;
        case Kind::Bool: return bool_val_ == rhs.bool_val_;
        case Kind::Number:
            if (is_int_ && rhs.is_int_) return int_val_ == rhs.int_val_;
            return std::fabs(num_val_ - rhs.num_val_) <= 1e-9;
        case Kind::String: return str_val_ == rhs.str_val_;
        case Kind::Array: return arr_val_ == rhs.arr_val_;
        case Kind::Object:
            if (obj_val_.size() != rhs.obj_val_.size()) return false;
            for (const auto& kv : obj_val_) {
                const auto* rp = rhs.find(kv.first);
                if (!rp || !(kv.second == *rp)) return false;
            }
            return true;
    }
    return false;
}

namespace {

void append_escaped(std::string& out, std::string_view s) {
    out.push_back('"');
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char hex[8]{};
                    std::snprintf(hex, sizeof(hex), "\\u%04x", c);
                    out += hex;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    out.push_back('"');
}

void dump_impl(const JsonVal& v, std::string& out, int indent, int depth) {
    switch (v.kind()) {
        case JsonVal::Kind::Null: out += "null"; break;
        case JsonVal::Kind::Bool: out += v.as_bool() ? "true" : "false"; break;
        case JsonVal::Kind::Number: {
            char buf[64]{};
            if (v.is_int()) {
                std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v.as_int()));
            } else {
                double d = v.as_number();
                if (!std::isfinite(d)) {
                    out += "null";
                    break;
                }
                std::snprintf(buf, sizeof(buf), "%.12g", d);
            }
            out += buf;
            break;
        }
        case JsonVal::Kind::String: append_escaped(out, v.as_string()); break;
        case JsonVal::Kind::Array: {
            const auto& a = v.as_array();
            if (a.empty()) {
                out += "[]";
                break;
            }
            out.push_back('[');
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (i) out.push_back(',');
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
                }
                dump_impl(a[i], out, indent, depth + 1);
            }
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>(depth * indent), ' ');
            }
            out.push_back(']');
            break;
        }
        case JsonVal::Kind::Object: {
            const auto& o = v.as_object();
            if (o.empty()) {
                out += "{}";
                break;
            }
            out.push_back('{');
            for (std::size_t i = 0; i < o.size(); ++i) {
                if (i) out.push_back(',');
                if (indent >= 0) {
                    out.push_back('\n');
                    out.append(static_cast<std::size_t>((depth + 1) * indent), ' ');
                }
                append_escaped(out, o[i].first);
                out += (indent >= 0) ? ": " : ":";
                dump_impl(o[i].second, out, indent, depth + 1);
            }
            if (indent >= 0) {
                out.push_back('\n');
                out.append(static_cast<std::size_t>(depth * indent), ' ');
            }
            out.push_back('}');
            break;
        }
    }
}

struct Parser {
    std::string_view s;
    std::size_t p{0};
    std::string* err{nullptr};

    bool fail(const char* msg) {
        if (err && err->empty()) *err = msg;
        return false;
    }

    void skip_ws() {
        if (p == 0 && s.size() >= 3 && static_cast<unsigned char>(s[0]) == 0xEF &&
            static_cast<unsigned char>(s[1]) == 0xBB && static_cast<unsigned char>(s[2]) == 0xBF) {
            p = 3;
        }
        while (p < s.size()) {
            char c = s[p];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++p;
            } else if (c == '/' && p + 1 < s.size() && s[p + 1] == '/') {
                p += 2;
                while (p < s.size() && s[p] != '\n') ++p;
            } else if (c == '/' && p + 1 < s.size() && s[p + 1] == '*') {
                p += 2;
                while (p + 1 < s.size() && !(s[p] == '*' && s[p + 1] == '/')) ++p;
                p = (p + 1 < s.size()) ? p + 2 : s.size();
            } else {
                break;
            }
        }
    }

    static void append_utf8(std::string& dst, std::uint32_t cp) {
        if (cp <= 0x7Fu) {
            dst.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            dst.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            dst.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            dst.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else {
            dst.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            dst.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            dst.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            dst.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }

    bool parse_hex4(std::uint32_t& out) {
        if (p + 4 > s.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[p++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (p >= s.size() || s[p] != '"') return fail("Expected '\"'");
        ++p;
        out.clear();
        while (p < s.size()) {
            char c = s[p++];
            if (c == '"') return true;
            if (c == '\\') {
                if (p >= s.size()) return fail("Unterminated escape");
                char e = s[p++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        std::uint32_t u1 = 0;
                        if (!parse_hex4(u1)) return fail("Invalid \\uXXXX");
                        if (u1 >= 0xD800u && u1 <= 0xDBFFu && p + 2 <= s.size() &&
                            s[p] == '\\' && s[p + 1] == 'u') {
                            p += 2;
                            std::uint32_t u2 = 0;
                            if (!parse_hex4(u2)) return fail("Invalid surrogate \\uXXXX");
                            if (u2 >= 0xDC00u && u2 <= 0xDFFFu) {
                                u1 = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
                            }
                        }
                        append_utf8(out, u1);
                        break;
                    }
                    default: out.push_back(e); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return fail("Unterminated string");
    }

    bool parse_value(JsonVal& out, int depth) {
        if (depth > 128) return fail("JSON nesting too deep");
        skip_ws();
        if (p >= s.size()) return fail("Unexpected EOF");
        char c = s[p];
        if (c == '"') {
            std::string str;
            if (!parse_string(str)) return false;
            out = JsonVal(std::move(str));
            return true;
        }
        if (c == '{') {
            ++p;
            JsonVal obj = JsonVal::object();
            skip_ws();
            if (p < s.size() && s[p] == '}') {
                ++p;
                out = std::move(obj);
                return true;
            }
            while (p < s.size()) {
                skip_ws();
                if (p < s.size() && s[p] == '}') {
                    ++p;
                    out = std::move(obj);
                    return true;
                }
                std::string key;
                if (!parse_string(key)) return false;
                skip_ws();
                if (p >= s.size() || s[p] != ':') return fail("Expected ':'");
                ++p;
                JsonVal val;
                if (!parse_value(val, depth + 1)) return false;
                obj.set(key, std::move(val));
                skip_ws();
                if (p < s.size() && s[p] == ',') {
                    ++p;
                    continue;
                }
                if (p < s.size() && s[p] == '}') {
                    ++p;
                    out = std::move(obj);
                    return true;
                }
                return fail("Expected ',' or '}'");
            }
            return fail("Unterminated object");
        }
        if (c == '[') {
            ++p;
            JsonVal arr = JsonVal::array();
            skip_ws();
            if (p < s.size() && s[p] == ']') {
                ++p;
                out = std::move(arr);
                return true;
            }
            while (p < s.size()) {
                skip_ws();
                if (p < s.size() && s[p] == ']') {
                    ++p;
                    out = std::move(arr);
                    return true;
                }
                JsonVal item;
                if (!parse_value(item, depth + 1)) return false;
                arr.push_back(std::move(item));
                skip_ws();
                if (p < s.size() && s[p] == ',') {
                    ++p;
                    continue;
                }
                if (p < s.size() && s[p] == ']') {
                    ++p;
                    out = std::move(arr);
                    return true;
                }
                return fail("Expected ',' or ']'");
            }
            return fail("Unterminated array");
        }
        if (s.substr(p, 4) == "true") {
            p += 4;
            out = JsonVal(true);
            return true;
        }
        if (s.substr(p, 5) == "false") {
            p += 5;
            out = JsonVal(false);
            return true;
        }
        if (s.substr(p, 4) == "null") {
            p += 4;
            out = JsonVal(nullptr);
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            std::size_t start = p;
            if (s[p] == '-') ++p;
            bool is_float = false;
            while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
            if (p < s.size() && s[p] == '.') {
                is_float = true;
                ++p;
                while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
            }
            if (p < s.size() && (s[p] == 'e' || s[p] == 'E')) {
                is_float = true;
                ++p;
                if (p < s.size() && (s[p] == '+' || s[p] == '-')) ++p;
                while (p < s.size() && s[p] >= '0' && s[p] <= '9') ++p;
            }
            std::string num_str(s.substr(start, p - start));
            if (!is_float) {
                std::int64_t iv = 0;
                auto [ptr, ec] = std::from_chars(num_str.data(), num_str.data() + num_str.size(), iv);
                if (ec == std::errc() && ptr == num_str.data() + num_str.size()) {
                    out = JsonVal(iv);
                    return true;
                }
            }
            char* endp = nullptr;
            double dv = std::strtod(num_str.c_str(), &endp);
            if (!endp || endp != num_str.c_str() + num_str.size()) return fail("Invalid number");
            out = JsonVal(dv);
            return true;
        }
        return fail("Unexpected token in JSON");
    }
};

} // namespace

std::string JsonVal::dump(int indent) const {
    std::string out;
    out.reserve(256);
    dump_impl(*this, out, indent, 0);
    return out;
}

bool JsonVal::parse(std::string_view text, JsonVal& out, std::string* error_out) {
    if (error_out) error_out->clear();
    Parser parser{text, 0, error_out};
    if (!parser.parse_value(out, 0)) return false;
    parser.skip_ws();
    if (parser.p != text.size()) {
        if (error_out) *error_out = "Trailing characters after JSON value";
        return false;
    }
    return true;
}

JsonVal JsonVal::parse_or_null(std::string_view text) {
    JsonVal v;
    if (!parse(text, v, nullptr)) return JsonVal(nullptr);
    return v;
}

} // namespace maaend_lite
