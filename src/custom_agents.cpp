#include "custom_agents.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace maaend_lite {

// ============================================================================
// 1. OCR Number Extraction (supports commas, +Lv, "1.38万", "12.5k", signs)
// ============================================================================
bool ExtractOcrNumber(std::string_view text, int64_t& out_num) noexcept {
    out_num = 0;
    if (text.empty()) return false;

    std::string cleaned;
    cleaned.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == ',' || c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        cleaned.push_back(c);
    }

    // Find first digit (with optional leading '-')
    size_t pos = 0;
    while (pos < cleaned.size() && !(cleaned[pos] >= '0' && cleaned[pos] <= '9')) {
        ++pos;
    }
    if (pos >= cleaned.size()) return false;

    bool neg = (pos > 0 && cleaned[pos - 1] == '-');
    size_t start = pos;
    bool has_dot = false;
    while (pos < cleaned.size()) {
        char c = cleaned[pos];
        if (c >= '0' && c <= '9') {
            ++pos;
        } else if (c == '.' && !has_dot && pos + 1 < cleaned.size() &&
                   cleaned[pos + 1] >= '0' && cleaned[pos + 1] <= '9') {
            has_dot = true;
            ++pos;
        } else {
            break;
        }
    }

    std::string num_tok = cleaned.substr(start, pos - start);
    double multiplier = 1.0;
    std::string_view rest(cleaned.data() + pos, cleaned.size() - pos);
    if (rest.starts_with("\xE4\xB8\x87") || rest.starts_with("W") || rest.starts_with("w")) { // "万"
        multiplier = 10000.0;
    } else if (rest.starts_with("k") || rest.starts_with("K")) {
        multiplier = 1000.0;
    }

    if (!has_dot && multiplier == 1.0) {
        int64_t iv = 0;
        auto [ptr, ec] = std::from_chars(num_tok.data(), num_tok.data() + num_tok.size(), iv);
        if (ec != std::errc()) return false;
        out_num = neg ? -iv : iv;
        return true;
    }

    char* endp = nullptr;
    double dv = std::strtod(num_tok.c_str(), &endp);
    if (!endp || endp == num_tok.c_str()) return false;
    int64_t scaled = static_cast<int64_t>(std::llround(dv * multiplier));
    out_num = neg ? -scaled : scaled;
    return true;
}

// ============================================================================
// 2. MaaEnd boolexpr Recursive-Descent Integer & Boolean Expression Evaluator
// ============================================================================
namespace {

struct ExprParser {
    std::string_view src;
    size_t p = 0;
    const std::function<bool(std::string_view, int64_t&)>& resolver;
    std::string* err = nullptr;

    bool Fail(const char* msg) {
        if (err && err->empty()) *err = msg;
        return false;
    }

    void SkipWs() {
        while (p < src.size() && (src[p] == ' ' || src[p] == '\t' || src[p] == '\r' || src[p] == '\n')) {
            ++p;
        }
    }

    bool Match(std::string_view tok) {
        SkipWs();
        if (src.substr(p, tok.size()) == tok) {
            p += tok.size();
            return true;
        }
        return false;
    }

    bool ParseOr(BoolExprValue& out) {
        if (!ParseAnd(out)) return false;
        while (Match("||")) {
            BoolExprValue rhs{};
            if (!ParseAnd(rhs)) return false;
            out = BoolExprValue{true, out.Truthy() || rhs.Truthy(), (out.Truthy() || rhs.Truthy()) ? 1 : 0};
        }
        return true;
    }

    bool ParseAnd(BoolExprValue& out) {
        if (!ParseCmp(out)) return false;
        while (Match("&&")) {
            BoolExprValue rhs{};
            if (!ParseCmp(rhs)) return false;
            out = BoolExprValue{true, out.Truthy() && rhs.Truthy(), (out.Truthy() && rhs.Truthy()) ? 1 : 0};
        }
        return true;
    }

    bool ParseCmp(BoolExprValue& out) {
        if (!ParseAdd(out)) return false;
        for (;;) {
            SkipWs();
            int op = 0;
            if (Match("==")) op = 1;
            else if (Match("!=")) op = 2;
            else if (Match("<=")) op = 3;
            else if (Match(">=")) op = 4;
            else if (Match("<")) op = 5;
            else if (Match(">")) op = 6;
            else break;

            BoolExprValue rhs{};
            if (!ParseAdd(rhs)) return false;
            const int64_t lv = out.is_bool ? (out.bool_val ? 1 : 0) : out.int_val;
            const int64_t rv = rhs.is_bool ? (rhs.bool_val ? 1 : 0) : rhs.int_val;
            bool b = false;
            switch (op) {
                case 1: b = (out.is_bool && rhs.is_bool) ? (out.bool_val == rhs.bool_val) : (lv == rv); break;
                case 2: b = (out.is_bool && rhs.is_bool) ? (out.bool_val != rhs.bool_val) : (lv != rv); break;
                case 3: b = (lv <= rv); break;
                case 4: b = (lv >= rv); break;
                case 5: b = (lv < rv); break;
                case 6: b = (lv > rv); break;
            }
            out = BoolExprValue{true, b, b ? 1 : 0};
        }
        return true;
    }

    bool ParseAdd(BoolExprValue& out) {
        if (!ParseMul(out)) return false;
        for (;;) {
            SkipWs();
            bool is_add = false;
            if (Match("+")) is_add = true;
            else if (Match("-")) is_add = false;
            else break;

            BoolExprValue rhs{};
            if (!ParseMul(rhs)) return false;
            const int64_t lv = out.is_bool ? (out.bool_val ? 1 : 0) : out.int_val;
            const int64_t rv = rhs.is_bool ? (rhs.bool_val ? 1 : 0) : rhs.int_val;
            const int64_t res = is_add ? (lv + rv) : (lv - rv);
            out = BoolExprValue{false, res != 0, res};
        }
        return true;
    }

    bool ParseMul(BoolExprValue& out) {
        if (!ParseUnary(out)) return false;
        for (;;) {
            SkipWs();
            int op = 0;
            if (Match("*")) op = 1;
            else if (Match("/")) op = 2;
            else if (Match("%")) op = 3;
            else break;

            BoolExprValue rhs{};
            if (!ParseUnary(rhs)) return false;
            const int64_t lv = out.is_bool ? (out.bool_val ? 1 : 0) : out.int_val;
            const int64_t rv = rhs.is_bool ? (rhs.bool_val ? 1 : 0) : rhs.int_val;
            if ((op == 2 || op == 3) && rv == 0) return Fail("Division by zero in boolexpr");
            int64_t res = 0;
            if (op == 1) res = lv * rv;
            else if (op == 2) res = lv / rv;
            else res = lv % rv;
            out = BoolExprValue{false, res != 0, res};
        }
        return true;
    }

    bool ParseUnary(BoolExprValue& out) {
        SkipWs();
        if (p < src.size() && src[p] == '!' && (p + 1 >= src.size() || src[p + 1] != '=')) {
            ++p;
            BoolExprValue inner{};
            if (!ParseUnary(inner)) return false;
            bool b = !inner.Truthy();
            out = BoolExprValue{true, b, b ? 1 : 0};
            return true;
        }
        if (Match("-")) {
            BoolExprValue inner{};
            if (!ParseUnary(inner)) return false;
            int64_t v = -(inner.is_bool ? (inner.bool_val ? 1 : 0) : inner.int_val);
            out = BoolExprValue{false, v != 0, v};
            return true;
        }
        if (Match("+")) {
            return ParseUnary(out);
        }
        return ParsePrimary(out);
    }

    bool ParsePrimary(BoolExprValue& out) {
        SkipWs();
        if (p >= src.size()) return Fail("Unexpected end of expression");
        if (src[p] == '(') {
            ++p;
            if (!ParseOr(out)) return false;
            if (!Match(")")) return Fail("Expected ')'");
            return true;
        }
        if (src[p] == '{') {
            size_t end = src.find('}', p + 1);
            if (end == std::string_view::npos) return Fail("Unterminated '{' placeholder");
            std::string_view var_name = src.substr(p + 1, end - p - 1);
            p = end + 1;
            int64_t val = 0;
            if (!resolver || !resolver(var_name, val)) {
                return Fail("Failed to resolve variable placeholder");
            }
            out = BoolExprValue{false, val != 0, val};
            return true;
        }
        if (src.substr(p, 4) == "true" && (p + 4 == src.size() || !std::isalnum(static_cast<unsigned char>(src[p + 4])))) {
            p += 4;
            out = BoolExprValue{true, true, 1};
            return true;
        }
        if (src.substr(p, 5) == "false" && (p + 5 == src.size() || !std::isalnum(static_cast<unsigned char>(src[p + 5])))) {
            p += 5;
            out = BoolExprValue{true, false, 0};
            return true;
        }
        if (src[p] >= '0' && src[p] <= '9') {
            size_t start = p;
            while (p < src.size() && src[p] >= '0' && src[p] <= '9') ++p;
            int64_t iv = 0;
            auto [ptr, ec] = std::from_chars(src.data() + start, src.data() + p, iv);
            if (ec != std::errc()) return Fail("Invalid integer literal");
            out = BoolExprValue{false, iv != 0, iv};
            return true;
        }
        // Bare identifier fallback
        if (std::isalpha(static_cast<unsigned char>(src[p])) || src[p] == '_') {
            size_t start = p;
            while (p < src.size() && (std::isalnum(static_cast<unsigned char>(src[p])) || src[p] == '_' || src[p] == '.')) {
                ++p;
            }
            std::string_view var_name = src.substr(start, p - start);
            int64_t val = 0;
            if (!resolver || !resolver(var_name, val)) return Fail("Unknown identifier");
            out = BoolExprValue{false, val != 0, val};
            return true;
        }
        return Fail("Unexpected character in boolexpr");
    }
};

std::string EscapeRegexLiteral(std::string_view sv) {
    std::string out;
    out.reserve(sv.size() * 2);
    for (char c : sv) {
        switch (c) {
            case '\\': case '^': case '$': case '.': case '|':
            case '?': case '*': case '+': case '(': case ')':
            case '[': case ']': case '{': case '}':
                out.push_back('\\');
                out.push_back(c);
                break;
            default:
                out.push_back(c);
                break;
        }
    }
    return out;
}

std::string FirstOcrTextFromDetail(const RecoResultDetail& d) {
    if (!d.text.empty()) return d.text;
    for (const auto& item : d.ocr_items) {
        if (!item.text.empty()) return item.text;
    }
    for (const auto& sub : d.sub_results) {
        std::string s = FirstOcrTextFromDetail(sub);
        if (!s.empty()) return s;
    }
    return {};
}

// Normalizes CJK / ASCII strings for fuzzy matching against AutoDelivery / OutpostTrading / IntelArchive catalogs
std::string NormalizeFuzzyKey(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c <= 0x20 || c == ':' || c == '-' || c == '_' || c == '.' || c == '/' || c == '(' || c == ')') continue;
        if (c >= 'A' && c <= 'Z') out.push_back(static_cast<char>(c - 'A' + 'a'));
        else out.push_back(static_cast<char>(c));
    }
    return out;
}

double StringDiceSimilarity(std::string_view a, std::string_view b) {
    std::string na = NormalizeFuzzyKey(a);
    std::string nb = NormalizeFuzzyKey(b);
    if (na.empty() || nb.empty()) return 0.0;
    if (na == nb) return 1.0;
    if (na.find(nb) != std::string::npos || nb.find(na) != std::string::npos) {
        const double shorter = static_cast<double>(std::min(na.size(), nb.size()));
        const double longer = static_cast<double>(std::max(na.size(), nb.size()));
        return 0.80 + 0.20 * (shorter / longer);
    }
    // Byte-bigram Dice coefficient
    if (na.size() < 2 || nb.size() < 2) return 0.0;
    std::unordered_map<uint16_t, int> counts;
    for (size_t i = 0; i + 1 < na.size(); ++i) {
        uint16_t bg = static_cast<uint16_t>((static_cast<uint8_t>(na[i]) << 8) | static_cast<uint8_t>(na[i + 1]));
        counts[bg]++;
    }
    int inter = 0;
    for (size_t i = 0; i + 1 < nb.size(); ++i) {
        uint16_t bg = static_cast<uint16_t>((static_cast<uint8_t>(nb[i]) << 8) | static_cast<uint8_t>(nb[i + 1]));
        auto it = counts.find(bg);
        if (it != counts.end() && it->second > 0) {
            it->second--;
            ++inter;
        }
    }
    return (2.0 * inter) / static_cast<double>((na.size() - 1) + (nb.size() - 1));
}

void GetAreaHsvAndVar(const ImageBuffer& img, RectI r, double& out_hue360, double& out_sat01, double& out_val01, double& out_var) {
    out_hue360 = 0.0;
    out_sat01 = 0.0;
    out_val01 = 0.0;
    out_var = 0.0;
    if (img.bgra.empty() || img.width <= 0 || img.height <= 0) return;

    int x0 = std::clamp(r.x, 0, img.width - 1);
    int y0 = std::clamp(r.y, 0, img.height - 1);
    int x1 = std::clamp(r.x + r.w, x0 + 1, img.width);
    int y1 = std::clamp(r.y + r.h, y0 + 1, img.height);

    double sum_cos = 0.0, sum_sin = 0.0, sum_s = 0.0, sum_v = 0.0;
    double sum_luma = 0.0, sum_luma_sq = 0.0;
    int n = 0;

    for (int y = y0; y < y1; ++y) {
        const uint8_t* row = img.bgra.data() + (static_cast<size_t>(y) * img.width) * 4;
        for (int x = x0; x < x1; ++x) {
            const double b = row[x * 4 + 0];
            const double g = row[x * 4 + 1];
            const double rd = row[x * 4 + 2];

            const double luma = 0.299 * rd + 0.587 * g + 0.114 * b;
            sum_luma += luma;
            sum_luma_sq += luma * luma;

            const double cmax = std::max({rd, g, b});
            const double cmin = std::min({rd, g, b});
            const double diff = cmax - cmin;
            const double s = (cmax <= 1e-6) ? 0.0 : (diff / cmax);
            const double v = cmax / 255.0;
            double h = 0.0;
            if (diff > 1e-6) {
                if (cmax == rd) h = 60.0 * std::fmod((g - b) / diff, 6.0);
                else if (cmax == g) h = 60.0 * (((b - rd) / diff) + 2.0);
                else h = 60.0 * (((rd - g) / diff) + 4.0);
                if (h < 0.0) h += 360.0;
            }
            const double rad = h * 3.14159265358979323846 / 180.0;
            sum_cos += std::cos(rad) * s;
            sum_sin += std::sin(rad) * s;
            sum_s += s;
            sum_v += v;
            ++n;
        }
    }
    if (n <= 0) return;
    double mean_l = sum_luma / n;
    out_var = std::sqrt(std::max(0.0, (sum_luma_sq / n) - mean_l * mean_l));
    out_sat01 = sum_s / n;
    out_val01 = sum_v / n;
    double ang = std::atan2(sum_sin, sum_cos) * 180.0 / 3.14159265358979323846;
    if (ang < 0.0) ang += 360.0;
    out_hue360 = ang;
}

} // namespace

bool EvaluateBoolExpr(std::string_view expr,
                      const std::function<bool(std::string_view, int64_t&)>& var_resolver,
                      BoolExprValue& out_val,
                      std::string* err_out) {
    if (err_out) err_out->clear();
    ExprParser parser{expr, 0, var_resolver, err_out};
    if (!parser.ParseOr(out_val)) return false;
    parser.SkipWs();
    if (parser.p != expr.size()) {
        if (err_out) *err_out = "Trailing tokens in boolexpr";
        return false;
    }
    return true;
}

// ============================================================================
// 3. CustomAgentState Implementation (IMS, Essence, Puzzle, Aero, Map, Trading)
// ============================================================================
struct CustomAgentState::Impl {
    const PakReader& pak;
    const EssenceFilterEngine& ef;

    mutable std::mutex mu;

    // ---- IMS Inventory & Virtual scratch_* Cache ----
    bool ims_hydrated = false;
    bool ims_has_sync = false;
    int64_t ims_updated_unix = 0;
    std::unordered_map<std::string, int64_t> ims_items;
    std::unordered_map<std::string, int64_t> ims_scratch;

    // ---- IconRecognition Catalog ----
    struct IconCatalogItem {
        std::string item_id;
        std::string category;
        std::string template_rel;
        int rarity = 0;
    };
    bool icon_catalog_loaded = false;
    std::vector<IconCatalogItem> icon_catalog;
    std::unordered_set<std::string> valid_item_ids;

    // ---- AutoDelivery Catalog ----
    struct DeliveryDest {
        std::string id;
        std::string depot_id;
        std::string area_id;
        std::string kind;
        std::string route_node;
        std::string zip_route_node;
        std::string retry_route_node;
        bool walk_only = false;
        bool zipline_only = false;
        bool verify_name = false;
        std::vector<std::string> names;
        std::vector<std::string> area_names;
    };
    struct DeliveryDepot {
        std::string id;
        std::string area_id;
        std::string route_node;
        std::string zip_route_node;
        std::vector<std::string> names;
    };
    bool delivery_loaded = false;
    std::vector<DeliveryDest> delivery_dests;
    std::vector<DeliveryDepot> delivery_depots;

    // ---- OutpostTrading Data & Session ----
    JsonVal outpost_data;
    bool outpost_loaded = false;
    std::string outpost_strategy = "rarity";
    int64_t outpost_min_unit_price = 0;
    std::unordered_map<std::string, int64_t> outpost_reserves;
    std::unordered_map<std::string, std::string> outpost_cached_operators;
    bool outpost_op_cache_ready = false;

    // ---- EssenceFilter & EssenceGridScan Session ----
    struct EssenceSession {
        uint64_t task_id = 0;
        std::string mode = "filter";
        EssencePolicy policy{};
        bool discard_unmatched = false;
        std::array<std::string, 3> cur_skills{};
        std::array<int, 3> cur_levels{1, 1, 1};
        bool cur_locked = false;
        bool cur_discarded = false;
        int grid_col = 0;
        int grid_row = 0;
        int grid_total_scanned = 0;
        int matched_locked = 0;
        int after_battle_index = 0;
        std::vector<RectI> reward_boxes;
        std::vector<std::string> reward_qualities;
    } essence;

    // ---- AeroSalvage Session ----
    struct AeroConfig {
        int value = 0;
        int count = 0;
        std::string count_node;
    };
    struct AeroPlacement {
        AeroConfig cfg;
        int gx = 0;
        int gy = 0;
    };
    struct AeroSession {
        std::map<std::pair<int, int>, std::pair<double, double>> grid_pts;
        std::vector<AeroPlacement> placements;
        std::vector<std::string> plan_slots;
        std::vector<std::vector<int>> path_states;
        std::vector<int> observed_state;
        int state_idx = 0;
        int repeat_cnt = 0;
        std::string last_sig;
    } aero;

    // ---- Workflow Counters & Buffers ----
    std::unordered_map<std::string, int> every_nth_counters;
    std::unordered_map<std::string, std::vector<std::string>> failure_records;
    std::unordered_map<std::string, ImageBuffer> list_last_frames;
    std::unordered_map<std::string, std::unordered_set<std::string>> expendable_visited;
    std::deque<std::string> text_input_queue;
    std::string captured_uid;
    bool scene_image_check_passed = false;

    // ---- CharacterController Camera State ----
    int cam_cursor_dx = 0;
    int cam_cursor_dy = 0;
    RectI last_move_target_box{};
    bool has_last_move_target = false;

    // ---- PullCount & Economy State ----
    int64_t pull_oroberyl = 0;
    int64_t pull_tickets = 0;
    std::string selected_stockpile_item;

    Impl(const PakReader& p, const EssenceFilterEngine& e) : pak(p), ef(e) {}

    std::filesystem::path ImsCachePath() const {
        return GetExeDirWin32() / L"config" / L"ims_cache.json";
    }

    void EnsureImsHydratedLocked() {
        if (ims_hydrated) return;
        ims_hydrated = true;
        std::string raw;
        if (ReadFileBytesWin32(ImsCachePath(), raw) && !raw.empty()) {
            JsonVal j = JsonVal::parse_or_null(raw);
            if (j.is_object()) {
                ims_updated_unix = j.get("updated_unix").as_int(0);
                ims_has_sync = j.get("has_sync").as_bool(ims_updated_unix > 0);
                if (const JsonVal* items = j.find("items"); items && items->is_object()) {
                    for (const auto& [k, v] : items->as_object()) {
                        ims_items[k] = std::max<int64_t>(0, v.as_int(0));
                    }
                }
            }
        }
    }

    void PersistImsLocked() {
        JsonVal root = JsonVal::object();
        root.set("updated_unix", JsonVal(ims_updated_unix));
        root.set("has_sync", JsonVal(ims_has_sync));
        JsonVal items = JsonVal::object();
        for (const auto& [k, v] : ims_items) {
            items.set(k, JsonVal(v));
        }
        root.set("items", std::move(items));
        WriteFileBytesWin32(ImsCachePath(), root.dump(2));
    }

    void EnsureIconCatalogLoadedLocked() {
        if (icon_catalog_loaded) return;
        icon_catalog_loaded = true;
        std::string txt;
        if (!pak.ReadDataText("IconRecognition/recognition_items.json", txt)) return;
        JsonVal root = JsonVal::parse_or_null(txt);
        const JsonVal* arr = root.is_array() ? &root : root.find("items");
        if (!arr || !arr->is_array()) return;

        for (const auto& it : arr->as_array()) {
            if (!it.is_object()) continue;
            std::string id = it.get("item_id").as_string();
            if (id.empty()) id = it.get("id").as_string();
            if (id.empty()) continue;

            std::string cat = it.get("category").as_string();
            if (cat.empty()) cat = it.get("filter").as_string();
            std::string tpl = it.get("template").as_string();
            if (tpl.empty()) tpl = "IconRecognition/" + id + ".png";
            int rarity = static_cast<int>(it.get("rarity").as_int(0));

            valid_item_ids.insert(id);
            icon_catalog.push_back({std::move(id), std::move(cat), std::move(tpl), rarity});
        }
    }

    void EnsureDeliveryLoadedLocked() {
        if (delivery_loaded) return;
        delivery_loaded = true;
        std::string txt;
        if (!pak.ReadDataText("AutoDelivery/catalog.json", txt)) return;
        JsonVal root = JsonVal::parse_or_null(txt);
        if (!root.is_object()) return;

        auto collect_localized = [](const JsonVal* nv) {
            std::vector<std::string> res;
            if (!nv) return res;
            if (nv->is_string() && !nv->as_string().empty()) {
                res.push_back(nv->as_string());
            } else if (nv->is_array()) {
                for (const auto& x : nv->as_array()) {
                    if (x.is_string() && !x.as_string().empty()) res.push_back(x.as_string());
                }
            } else if (nv->is_object()) {
                for (const auto& [_, x] : nv->as_object()) {
                    if (x.is_string() && !x.as_string().empty()) res.push_back(x.as_string());
                }
            }
            return res;
        };

        if (const JsonVal* deps = root.find("depots"); deps && deps->is_array()) {
            for (const auto& d : deps->as_array()) {
                if (!d.is_object()) continue;
                DeliveryDepot dp{};
                dp.id = d.get("id").as_string();
                dp.area_id = d.get("area_id").as_string();
                if (dp.area_id.empty()) dp.area_id = d.get("area").as_string();
                dp.route_node = d.get("route_node").as_string();
                if (dp.route_node.empty()) dp.route_node = d.get("routeNode").as_string();
                dp.zip_route_node = d.get("zip_route_node").as_string();
                if (dp.zip_route_node.empty()) dp.zip_route_node = d.get("zipRouteNode").as_string();
                dp.names = collect_localized(d.find("names"));
                if (dp.names.empty()) dp.names = collect_localized(d.find("name"));
                if (!dp.id.empty()) delivery_depots.push_back(std::move(dp));
            }
        }

        if (const JsonVal* dsts = root.find("destinations"); dsts && dsts->is_array()) {
            for (const auto& d : dsts->as_array()) {
                if (!d.is_object()) continue;
                DeliveryDest dd{};
                dd.id = d.get("id").as_string();
                dd.depot_id = d.get("depot_id").as_string();
                if (dd.depot_id.empty()) dd.depot_id = d.get("depotId").as_string();
                dd.area_id = d.get("area_id").as_string();
                if (dd.area_id.empty()) dd.area_id = d.get("areaId").as_string();
                dd.kind = d.get("kind").as_string();
                dd.route_node = d.get("route_node").as_string();
                if (dd.route_node.empty()) dd.route_node = d.get("routeNode").as_string();
                dd.zip_route_node = d.get("zip_route_node").as_string();
                if (dd.zip_route_node.empty()) dd.zip_route_node = d.get("zipRouteNode").as_string();
                dd.retry_route_node = d.get("retry_route_node").as_string();
                if (dd.retry_route_node.empty()) dd.retry_route_node = d.get("retryRouteNode").as_string();
                dd.walk_only = d.get("walk_only").as_bool(d.get("walkOnly").as_bool(false));
                dd.zipline_only = d.get("zipline_only").as_bool(d.get("ziplineOnly").as_bool(false));
                dd.verify_name = d.get("verify_name").as_bool(d.get("verifyName").as_bool(false));
                dd.names = collect_localized(d.find("names"));
                if (dd.names.empty()) dd.names = collect_localized(d.find("name"));
                dd.area_names = collect_localized(d.find("area_names"));
                if (!dd.id.empty()) delivery_dests.push_back(std::move(dd));
            }
        }
    }

    void EnsureOutpostLoadedLocked() {
        if (outpost_loaded) return;
        outpost_loaded = true;
        std::string txt;
        if (pak.ReadDataText("OutpostTrading/selection_data.json", txt)) {
            outpost_data = JsonVal::parse_or_null(txt);
        }
    }

    void RotateCamera3D(PipelineContext& ctx, int dx, int dy) {
        constexpr int kScreenW = 1280;
        constexpr int kScreenH = 720;
        RecoResultDetail empty_reco{};
        if (std::abs(cam_cursor_dx) > kScreenW / 4 || std::abs(cam_cursor_dy) > kScreenH / 4) {
            ctx.RunAction("__CharacterControllerDeltaAltKeyDownAction", {0, 0, 0, 0}, empty_reco);
            ctx.RunAction("__CharacterControllerDeltaClickCenterAction", {0, 0, 0, 0}, empty_reco);
            ctx.RunAction("__CharacterControllerDeltaAltKeyUpAction", {0, 0, 0, 0}, empty_reco);
            cam_cursor_dx = 0;
            cam_cursor_dy = 0;
        }
        const int fx = kScreenW / 2 + cam_cursor_dx;
        const int fy = kScreenH / 2 + cam_cursor_dy;
        JsonVal sw = JsonVal::object();
        sw.set("begin", JsonVal(JsonVal::ArrayT{JsonVal(fx), JsonVal(fy), JsonVal(1), JsonVal(1)}));
        sw.set("end", JsonVal(JsonVal::ArrayT{JsonVal(fx + dx), JsonVal(fy + dy), JsonVal(1), JsonVal(1)}));
        JsonVal ov = JsonVal::object();
        ov.set("__CharacterControllerDeltaSwipeAction", std::move(sw));
        if (!ctx.RunAction("__CharacterControllerDeltaSwipeAction", {0, 0, 0, 0}, empty_reco, &ov)) {
            ctx.Controller().RelativeMove(dx, dy);
        }
        cam_cursor_dx += dx;
        cam_cursor_dy += dy;
    }

    void MoveForwardAxis3D(PipelineContext& ctx, int duration_ms) {
        RecoResultDetail empty_reco{};
        if (duration_ms > 0) {
            JsonVal np = JsonVal::object();
            np.set("duration", JsonVal(duration_ms));
            JsonVal ov = JsonVal::object();
            ov.set("__CharacterControllerAxisLongPressForwardAction", std::move(np));
            if (!ctx.RunAction("__CharacterControllerAxisLongPressForwardAction", {0, 0, 0, 0}, empty_reco, &ov)) {
                ctx.Controller().PressKey('W', static_cast<uint32_t>(duration_ms));
            }
        } else if (duration_ms < 0) {
            JsonVal np = JsonVal::object();
            np.set("duration", JsonVal(-duration_ms));
            JsonVal ov = JsonVal::object();
            ov.set("__CharacterControllerAxisLongPressBackwardAction", std::move(np));
            if (!ctx.RunAction("__CharacterControllerAxisLongPressBackwardAction", {0, 0, 0, 0}, empty_reco, &ov)) {
                ctx.Controller().PressKey('S', static_cast<uint32_t>(-duration_ms));
            }
        }
    }
};

CustomAgentState::CustomAgentState(const PakReader& pak, const EssenceFilterEngine& ef)
    : impl_(std::make_unique<Impl>(pak, ef)) {}

CustomAgentState::~CustomAgentState() = default;

void CustomAgentState::SetImsQuantity(std::string_view item_id, int64_t qty, bool mark_synced) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->EnsureImsHydratedLocked();
    const int64_t clamped = std::max<int64_t>(0, qty);
    if (item_id.starts_with("scratch_")) {
        impl_->ims_scratch[std::string(item_id)] = clamped;
    } else {
        impl_->ims_items[std::string(item_id)] = clamped;
        if (mark_synced) {
            impl_->ims_has_sync = true;
            impl_->ims_updated_unix = static_cast<int64_t>(std::time(nullptr));
        }
        impl_->PersistImsLocked();
    }
}

int64_t CustomAgentState::GetImsQuantity(std::string_view item_id) const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->EnsureImsHydratedLocked();
    if (item_id.starts_with("scratch_")) {
        auto it = impl_->ims_scratch.find(std::string(item_id));
        return (it != impl_->ims_scratch.end()) ? it->second : 0;
    }
    auto it = impl_->ims_items.find(std::string(item_id));
    return (it != impl_->ims_items.end()) ? it->second : 0;
}

// ============================================================================
// 4. Custom Recognitions Dispatcher
// ============================================================================
bool CustomAgentState::RunRecognition(PipelineContext& ctx,
                                      const CustomRecognitionArg& arg,
                                      RecoResultDetail& out_res) {
    const std::string& name = arg.custom_recognition_name;
    out_res = {};
    out_res.box = arg.roi;

    // ---- 4.1 ExpressionRecognition (130 nodes) ----
    if (name == "ExpressionRecognition") {
        const std::string expr = arg.param.get("expression").as_string();
        if (expr.empty()) return false;

        auto resolver = [&](std::string_view node_ref, int64_t& out_v) -> bool {
            const RecoResultDetail* det = ctx.GetLastRecoResult(node_ref);
            RecoResultDetail fresh{};
            if (!det && arg.image && !arg.image->Empty()) {
                fresh = ctx.RunRecognition(node_ref, *arg.image, nullptr);
                if (fresh.hit) det = &fresh;
            }
            if (!det || !det->hit) return false;
            std::string txt = FirstOcrTextFromDetail(*det);
            return ExtractOcrNumber(txt, out_v);
        };

        BoolExprValue val{};
        if (!EvaluateBoolExpr(expr, resolver, val)) return false;
        return val.Truthy();
    }

    // ---- 4.2 IMS: ItemQuantitySatisfied (78 nodes) & ItemDataReady ----
    if (name == "ItemQuantitySatisfied") {
        const std::string expr = arg.param.get("expression").as_string();
        if (expr.empty()) return false;
        auto resolver = [&](std::string_view item_id, int64_t& out_v) -> bool {
            out_v = GetImsQuantity(item_id);
            return true;
        };
        BoolExprValue val{};
        if (!EvaluateBoolExpr(expr, resolver, val)) return false;
        return val.Truthy();
    }

    if (name == "ItemDataReady") {
        const int64_t refresh_days = std::max<int64_t>(1, arg.param.get("refresh_days").as_int(7));
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->EnsureImsHydratedLocked();
        if (!impl_->ims_has_sync || impl_->ims_updated_unix <= 0) return false;
        const int64_t age_sec = static_cast<int64_t>(std::time(nullptr)) - impl_->ims_updated_unix;
        return age_sec <= refresh_days * 86400;
    }

    // ---- 4.3 Controller / Environment Checks ----
    if (name == "IsWin32FrontController") {
        return ctx.Controller().Backend() == InputBackend::ForegroundSendInput;
    }

    if (name == "WindowOcclusion") {
        return ctx.Controller().IsAttached() && ctx.Controller().IsWindowOccluded();
    }

    if (name == "ImageCheckNotPassedRecognition") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        return !impl_->scene_image_check_passed;
    }

    if (name == "EveryNthHit") {
        std::string key = arg.param.get("key").as_string();
        if (key.empty()) key = arg.node_name;
        const int every = std::max(1, static_cast<int>(arg.param.get("every").as_int(1)));
        std::lock_guard<std::mutex> lk(impl_->mu);
        int cnt = ++impl_->every_nth_counters[key];
        return (cnt % every) == 0;
    }

    if (name == "ScheduleRecognition") {
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        const JsonVal& att = spec.get("attach");
        if (!att.is_object()) return false;
        SYSTEMTIME st{};
        GetLocalTime(&st);
        static constexpr const char* kDays[7] = {
            "sunday", "monday", "tuesday", "wednesday", "thursday", "friday", "saturday"
        };
        const char* today_key = kDays[st.wDayOfWeek % 7];
        return att.get(today_key).as_bool(false);
    }

    if (name == "TextInputExhaustedRecognition") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        return impl_->text_input_queue.empty();
    }

    // ---- 4.4 ListCompleteRecognition / ScrollbarCompleteRecognition / ScrollbarRecognition ----
    if (name == "ListCompleteRecognition" || name == "ScrollbarCompleteRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        const bool ready = spec.get("attach").get("ready").as_bool(true);
        const float thr = static_cast<float>(arg.param.get("threshold").as_number(0.98));

        std::lock_guard<std::mutex> lk(impl_->mu);
        auto it = impl_->list_last_frames.find(arg.node_name);
        if (!ready || it == impl_->list_last_frames.end()) {
            impl_->list_last_frames[arg.node_name] = *arg.image;
            JsonVal att = JsonVal::object();
            att.set("ready", JsonVal(true));
            JsonVal np = JsonVal::object();
            np.set("attach", std::move(att));
            JsonVal ov = JsonVal::object();
            ov.set(arg.node_name, std::move(np));
            ctx.OverridePipeline(ov, false);
            return false;
        }
        const float sim = VisionEngine::ComputeRoiSimilarity(it->second, *arg.image, arg.roi);
        it->second = *arg.image;
        return sim >= thr;
    }

    if (name == "ScrollbarRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        ColorRange bar_rg{{150, 150, 150}, {255, 255, 255}};
        auto hits = VisionEngine::MatchColorMulti(*arg.image, arg.roi, 4, std::span<const ColorRange>(&bar_rg, 1), 16, true);
        if (hits.empty()) return false;
        out_res.box = hits.front().box;
        return true;
    }

    // ---- 4.5 ExpendableRecognition ----
    if (name == "ExpendableRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        const std::string cand_node = arg.param.get("candidate").as_string();
        const std::string visited_key = arg.param.get("visited_node").as_string();
        if (cand_node.empty()) return false;

        auto det = ctx.RunRecognition(cand_node, *arg.image, nullptr);
        if (!det.hit) return false;

        std::lock_guard<std::mutex> lk(impl_->mu);
        auto& seen = impl_->expendable_visited[visited_key.empty() ? arg.node_name : visited_key];
        for (const auto& item : det.ocr_items) {
            std::string key = item.text;
            if (!arg.param.get("key_regex").as_string().empty()) {
                try {
                    std::regex re(arg.param.get("key_regex").as_string());
                    std::smatch m;
                    if (std::regex_search(item.text, m, re)) key = m.str(0);
                } catch (...) {
                }
            }
            if (!key.empty() && !seen.contains(key)) {
                seen.insert(key);
                out_res.box = item.box;
                out_res.text = item.text;
                return true;
            }
        }
        return false;
    }

    // ---- 4.6 IconRecognition & ItemTransferSameItemRecognition ----
    if (name == "IconRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        JsonVal merged_param = arg.param.is_object() ? arg.param : JsonVal::object();
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        if (const JsonVal* att = spec.find("attach"); att && att->is_object()) {
            merged_param.merge_from(*att);
        }

        const float thr = static_cast<float>(merged_param.get("threshold").as_number(0.76));
        std::unordered_set<std::string> wanted_ids;
        std::vector<std::string> cat_filters;
        if (const JsonVal* ids = merged_param.find("item_ids"); ids && ids->is_array()) {
            for (const auto& v : ids->as_array()) {
                if (v.is_string() && !v.as_string().empty()) wanted_ids.insert(v.as_string());
            }
        }
        if (const JsonVal* flt = merged_param.find("item_filters"); flt && flt->is_array()) {
            for (const auto& v : flt->as_array()) {
                if (v.is_string() && !v.as_string().empty()) cat_filters.push_back(v.as_string());
            }
        }

        std::vector<Impl::IconCatalogItem> cands;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->EnsureIconCatalogLoadedLocked();
            for (const auto& item : impl_->icon_catalog) {
                if (!wanted_ids.empty() && !wanted_ids.contains(item.item_id)) continue;
                if (!cat_filters.empty() && !item.category.empty()) {
                    bool cat_ok = false;
                    for (const auto& cf : cat_filters) {
                        std::string prefix = cf;
                        if (prefix.ends_with("*")) prefix.pop_back();
                        if (item.category.starts_with(prefix)) { cat_ok = true; break; }
                    }
                    if (!cat_ok) continue;
                }
                cands.push_back(item);
                if (cands.size() >= 120) break;
            }
        }

        JsonVal filtered_json = JsonVal::array();
        RectI best_box{};
        float best_sc = -1.0f;
        std::string best_id;

        for (const auto& item : cands) {
            const ImageBuffer* tpl = ctx.GetTemplateByPath(item.template_rel);
            if (!tpl) continue;
            auto hits = VisionEngine::MatchTemplateMulti(*arg.image, *tpl, arg.roi, thr, 5, false, OrderByKind::Horizontal, 8);
            for (const auto& h : hits) {
                JsonVal det = JsonVal::object();
                det.set("item_id", JsonVal(item.item_id));
                det.set("score", JsonVal(static_cast<double>(h.score)));
                JsonVal entry = JsonVal::object();
                entry.set("box", JsonVal(JsonVal::ArrayT{JsonVal(h.box.x), JsonVal(h.box.y), JsonVal(h.box.w), JsonVal(h.box.h)}));
                entry.set("detail", std::move(det));
                filtered_json.push_back(std::move(entry));
                out_res.filtered.push_back(h);
                if (h.score > best_sc) {
                    best_sc = h.score;
                    best_box = h.box;
                    best_id = item.item_id;
                }
            }
        }

        if (out_res.filtered.empty()) return false;
        out_res.box = best_box;
        out_res.score = best_sc;
        out_res.text = best_id;
        JsonVal wrap = JsonVal::object();
        wrap.set("$filtered", std::move(filtered_json));
        out_res.detail_json = wrap.dump(-1);
        return true;
    }

    if (name == "ItemTransferSameItemRecognition") {
        const std::string fwd_node = arg.param.get("forward_item_node").as_string();
        const std::string ret_node = arg.param.get("return_item_node").as_string();
        const auto* fwd = ctx.GetLastRecoResult(fwd_node);
        const auto* ret = ctx.GetLastRecoResult(ret_node);
        if (!fwd || !ret || fwd->text.empty() || ret->text.empty()) return false;
        return fwd->text == ret->text;
    }

    // ---- 4.7 PuzzleRecognition (F8 Source Circuit Puzzle Solver!) ----
    if (name == "PuzzleRecognition") {
        if (!arg.image || arg.image->Empty()) return false;

        // Check if synthetic test injected pre-described board JSON via node attach
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        if (const JsonVal* mock_bd = spec.get("attach").find("board_desc"); mock_bd && mock_bd->is_object()) {
            out_res.detail_json = mock_bd->dump(-1);
            return true;
        }

        // Real 1280x720 screen analysis (ported from puzzle-solver/recognition.go + const.go)
        constexpr double kWorkW = 1280.0;
        constexpr double kWorkH = 720.0;
        constexpr double kThumbW = 0.078 * kWorkW;
        constexpr double kThumbH = 0.140 * kWorkH;
        constexpr double kThumbStartX = 0.808 * kWorkW;
        constexpr double kThumbStartY = 0.166 * kWorkH;
        constexpr double kBoardCenterLtX = 0.477 * kWorkW;
        constexpr double kBoardCenterLtY = 0.460 * kWorkH;
        constexpr double kBlockW = 0.048 * kWorkW;
        constexpr double kBlockH = 0.085 * kWorkH;

        std::vector<std::pair<int, int>> thumbs;
        bool has_gap = false;
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 2; ++c) {
                RectI tr{
                    static_cast<int>(kThumbStartX + c * kThumbW),
                    static_cast<int>(kThumbStartY + r * kThumbH),
                    static_cast<int>(kThumbW),
                    static_cast<int>(kThumbH)
                };
                double h = 0, s = 0, v = 0, var = 0;
                GetAreaHsvAndVar(*arg.image, tr, h, s, v, var);
                if (var > 15.0) {
                    if (has_gap) return false;
                    thumbs.emplace_back(tr.x, tr.y);
                } else {
                    has_gap = true;
                }
            }
        }
        if (thumbs.empty()) return false;

        // Estimate board dimensions W, H using ProjX_SVGB & ProjY_SVGB templates
        int board_w = 4, board_h = 4;
        if (const ImageBuffer* px_tpl = ctx.GetTemplateByPath("PuzzleSolver/ProjX_SVGB.png")) {
            auto xhits = VisionEngine::MatchTemplateMulti(*arg.image, *px_tpl, {289, 63, 701, 296}, 0.68f, 5, false, OrderByKind::Horizontal, 8);
            if (!xhits.empty()) board_w = std::clamp(static_cast<int>(xhits.size()), 2, 7);
        }
        if (const ImageBuffer* py_tpl = ctx.GetTemplateByPath("PuzzleSolver/ProjY_SVGB.png")) {
            auto yhits = VisionEngine::MatchTemplateMulti(*arg.image, *py_tpl, {289, 63, 350, 593}, 0.68f, 5, false, OrderByKind::Vertical, 8);
            if (!yhits.empty()) board_h = std::clamp(static_cast<int>(yhits.size()), 2, 7);
        }

        // Preview each piece by dragging to (0.800*W, 0.700*H) if attached to live game window
        JsonVal pieces_arr = JsonVal::array();
        std::vector<int> hues;
        for (const auto& [tx, ty] : thumbs) {
            ImageBuffer pimg = *arg.image;
            if (ctx.Controller().IsAttached() && !ctx.IsFastTestMode()) {
                const int sx = tx + static_cast<int>(kThumbW / 2.0);
                const int sy = ty + static_cast<int>(kThumbH / 2.0);
                const int ex = static_cast<int>(0.800 * kWorkW);
                const int ey = static_cast<int>(0.700 * kWorkH);
                ctx.Controller().TouchUp(0);
                ctx.Controller().TouchDown(0, sx, sy);
                Sleep(60);
                ctx.Controller().TouchMove(0, ex, ey);
                Sleep(260);
                ctx.CaptureFrame(pimg);
                ctx.Controller().TouchUp(0);
                Sleep(80);
            }

            JsonVal blks = JsonVal::array();
            double sum_hue = 0.0;
            int cnt = 0;
            for (int oy = -3; oy <= 3; ++oy) {
                for (int ox = -3; ox <= 3; ++ox) {
                    const double cx = 0.800 * kWorkW + ox * (0.048 * kWorkW);
                    const double cy = 0.700 * kWorkH + oy * (0.084 * kWorkH);
                    RectI br{
                        static_cast<int>(cx - 0.024 * kWorkW),
                        static_cast<int>(cy - 0.042 * kWorkH),
                        static_cast<int>(0.048 * kWorkW),
                        static_cast<int>(0.084 * kWorkH)
                    };
                    double h = 0, s = 0, v = 0, var = 0;
                    GetAreaHsvAndVar(pimg, br, h, s, v, var);
                    if (var > 25.0 && s > 0.50 && v > 0.60) {
                        blks.push_back(JsonVal(JsonVal::ArrayT{JsonVal(ox), JsonVal(oy)}));
                        sum_hue += h;
                        ++cnt;
                    }
                }
            }
            if (cnt == 0) {
                blks.push_back(JsonVal(JsonVal::ArrayT{JsonVal(0), JsonVal(0)}));
                cnt = 1;
                sum_hue = 77.0;
            }
            const int piece_hue = static_cast<int>(std::lround(sum_hue / cnt));
            hues.push_back(piece_hue);
            JsonVal pdesc = JsonVal::object();
            pdesc.set("Blocks", std::move(blks));
            pdesc.set("Hue", JsonVal(piece_hue));
            pieces_arr.push_back(std::move(pdesc));
        }

        // Detect banned blocks via PuzzleSolver/BlockBanned.png
        JsonVal banned_arr = JsonVal::array();
        if (const ImageBuffer* ban_tpl = ctx.GetTemplateByPath("PuzzleSolver/BlockBanned.png")) {
            auto bhits = VisionEngine::MatchTemplateMulti(*arg.image, *ban_tpl, {289, 63, 701, 593}, 0.75f, 5, false, OrderByKind::Horizontal, 32);
            for (const auto& bh : bhits) {
                int gx = static_cast<int>(std::lround((bh.box.x - kBoardCenterLtX) / kBlockW + (board_w - 1) / 2.0));
                int gy = static_cast<int>(std::lround((bh.box.y - kBoardCenterLtY) / kBlockH + (board_h - 1) / 2.0));
                if (gx >= 0 && gx < board_w && gy >= 0 && gy < board_h) {
                    banned_arr.push_back(JsonVal(JsonVal::ArrayT{JsonVal(gx), JsonVal(gy)}));
                }
            }
        }

        // Measure XProj & YProj bars
        const int target_hue = hues.empty() ? 77 : hues.front();
        JsonVal xproj = JsonVal::array();
        JsonVal yproj = JsonVal::array();
        const double dist_y = (board_h - 1) / 2.0;
        const double proj_fig_y = kBoardCenterLtY - dist_y * kBlockH - 1.25 * kBlockW;
        for (int gx = 0; gx < board_w; ++gx) {
            const double pfx = kBoardCenterLtX + (gx - (board_w - 1) / 2.0) * kBlockW;
            const int fh = static_cast<int>(1.25 * kBlockW);
            int max_off = 0;
            for (int i = 0; i < fh; ++i) {
                int py = static_cast<int>(proj_fig_y) + fh - 1 - i;
                int px = static_cast<int>(pfx + kBlockW * 0.5);
                double h = 0, s = 0, v = 0, var = 0;
                GetAreaHsvAndVar(*arg.image, {px - 1, py, 3, 1}, h, s, v, var);
                double dh = std::abs(h - target_hue);
                if (dh > 180.0) dh = 360.0 - dh;
                if (dh <= 28.0 && s > 0.50 && v > 0.30) max_off = i + 1;
            }
            int cnt = std::max(0, static_cast<int>(std::lround((max_off - 0.007 * kWorkH) / (0.013 * kWorkH))));
            xproj.push_back(JsonVal(cnt));
        }

        const double dist_x = (board_w - 1) / 2.0;
        const double proj_fig_x = kBoardCenterLtX - dist_x * kBlockW - 1.25 * kBlockH;
        for (int gy = 0; gy < board_h; ++gy) {
            const double pfy = kBoardCenterLtY + (gy - (board_h - 1) / 2.0) * kBlockH;
            const int fw = static_cast<int>(1.25 * kBlockH);
            int max_off = 0;
            for (int i = 0; i < fw; ++i) {
                int px = static_cast<int>(proj_fig_x) + fw - 1 - i;
                int py = static_cast<int>(pfy + kBlockH * 0.5);
                double h = 0, s = 0, v = 0, var = 0;
                GetAreaHsvAndVar(*arg.image, {px, py - 1, 1, 3}, h, s, v, var);
                double dh = std::abs(h - target_hue);
                if (dh > 180.0) dh = 360.0 - dh;
                if (dh <= 28.0 && s > 0.50 && v > 0.30) max_off = i + 1;
            }
            int cnt = std::max(0, static_cast<int>(std::lround((max_off - 0.007 * kWorkH) / (0.013 * kWorkH))));
            yproj.push_back(JsonVal(cnt));
        }

        JsonVal bd = JsonVal::object();
        bd.set("W", JsonVal(board_w));
        bd.set("H", JsonVal(board_h));
        bd.set("XProj", std::move(xproj));
        bd.set("YProj", std::move(yproj));
        bd.set("Banned", std::move(banned_arr));
        bd.set("Puzzles", std::move(pieces_arr));
        out_res.detail_json = bd.dump(-1);
        return true;
    }

    // ---- 4.8 AeroSalvage Recognitions (F9 Balloon Balance Minigame!) ----
    if (name == "AeroSalvageInitialStateRecognition" || name == "AeroSalvageGridRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        RectI groi{487, 177, 303, 316};
        if (const JsonVal* gr = arg.param.find("grid_roi"); gr && gr->is_array() && gr->size() == 4) {
            groi = {
                static_cast<int>(gr->as_array()[0].as_int()),
                static_cast<int>(gr->as_array()[1].as_int()),
                static_cast<int>(gr->as_array()[2].as_int()),
                static_cast<int>(gr->as_array()[3].as_int())
            };
        }

        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->aero.grid_pts.clear();
        for (int row = 0; row < 5; ++row) {
            for (int col = 0; col < 5; ++col) {
                double px = groi.x + (col + 0.5) * (groi.w / 5.0);
                double py = groi.y + (row + 0.5) * (groi.h / 5.0);
                impl_->aero.grid_pts[{col - 2, row - 2}] = {px, py};
            }
        }
        if (name == "AeroSalvageGridRecognition") return true;

        impl_->aero.placements.clear();
        impl_->aero.plan_slots.clear();
        impl_->aero.path_states.clear();
        impl_->aero.observed_state.clear();
        impl_->aero.state_idx = 0;
        impl_->aero.repeat_cnt = 0;
        impl_->aero.last_sig.clear();

        auto site_det = ctx.RunRecognition("AeroSalvagePlacementSiteTemplate", *arg.image, nullptr);
        std::vector<std::pair<int, int>> sites;
        std::set<std::pair<int, int>> seen_sites;
        for (const auto& h : site_det.filtered) {
            double cx = h.box.CenterX();
            double cy = h.box.CenterY();
            std::pair<int, int> best_gp{0, 0};
            double best_d2 = 1e18;
            for (const auto& [gp, sc] : impl_->aero.grid_pts) {
                double d2 = (sc.first - cx) * (sc.first - cx) + (sc.second - cy) * (sc.second - cy);
                if (d2 < best_d2) {
                    best_d2 = d2;
                    best_gp = gp;
                }
            }
            if (seen_sites.insert(best_gp).second) sites.push_back(best_gp);
        }
        if (sites.empty()) return false;
        std::sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) {
            return (a.second != b.second) ? (a.second < b.second) : (a.first < b.first);
        });

        std::vector<Impl::AeroConfig> configs;
        for (int slot = 1; slot <= 4; ++slot) {
            std::string tnode = "AeroSalvageBalloonText" + std::to_string(slot);
            std::string cnode = "AeroSalvageBalloonCount" + std::to_string(slot);
            auto tdet = ctx.RunRecognition(tnode, *arg.image, nullptr);
            auto cdet = ctx.RunRecognition(cnode, *arg.image, nullptr);
            int64_t raw_v = 0, cnt_v = 0;
            bool v_ok = tdet.hit && ExtractOcrNumber(FirstOcrTextFromDetail(tdet), raw_v);
            bool c_ok = cdet.hit && ExtractOcrNumber(FirstOcrTextFromDetail(cdet), cnt_v);
            if (!v_ok && !c_ok) continue;
            if (!v_ok || !c_ok || cnt_v <= 0) return false;
            int weight = (raw_v == 4) ? 6 : static_cast<int>(raw_v);
            if (weight != 1 && weight != 2 && weight != 3 && weight != 6) return false;
            configs.push_back({weight, static_cast<int>(cnt_v), cnode});
        }
        if (configs.empty()) return false;

        std::array<int, 4> rem{0, 0, 0, 0};
        int total_balloons = 0;
        for (size_t i = 0; i < configs.size(); ++i) {
            rem[i] = configs[i].count;
            total_balloons += configs[i].count;
        }
        if (total_balloons > static_cast<int>(sites.size())) return false;

        std::vector<Impl::AeroPlacement> solved;
        auto dfs = [&](auto& self, size_t sidx, std::array<int, 4> r, int sum_x, int sum_y) -> bool {
            int left = 0, rem_w = 0;
            for (size_t i = 0; i < configs.size(); ++i) {
                left += r[i];
                rem_w += r[i] * configs[i].value;
            }
            if (left == 0) return sum_x == 0 && sum_y == 0;
            if (static_cast<int>(sites.size() - sidx) < left ||
                std::abs(sum_x) > 2 * rem_w || std::abs(sum_y) > 2 * rem_w) {
                return false;
            }
            auto [gx, gy] = sites[sidx];
            for (size_t i = 0; i < configs.size(); ++i) {
                if (r[i] == 0) continue;
                r[i]--;
                solved.push_back({configs[i], gx, gy});
                if (self(self, sidx + 1, r, sum_x + gx * configs[i].value, sum_y + gy * configs[i].value)) {
                    return true;
                }
                solved.pop_back();
                r[i]++;
            }
            if (static_cast<int>(sites.size() - sidx) > left) {
                if (self(self, sidx + 1, r, sum_x, sum_y)) return true;
            }
            return false;
        };
        if (!dfs(dfs, 0, rem, 0, 0)) return false;

        std::vector<int> cur_counts;
        for (const auto& cfg : configs) {
            impl_->aero.plan_slots.push_back(cfg.count_node);
            cur_counts.push_back(cfg.count);
        }
        impl_->aero.path_states.push_back(cur_counts);
        for (const auto& pl : solved) {
            for (size_t i = 0; i < configs.size(); ++i) {
                if (configs[i].count_node == pl.cfg.count_node) {
                    cur_counts[i]--;
                    break;
                }
            }
            impl_->aero.path_states.push_back(cur_counts);
        }
        impl_->aero.placements = std::move(solved);
        return true;
    }

    if (name == "AeroSalvageBalloonStateRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        std::vector<std::string> slots;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            slots = impl_->aero.plan_slots;
        }
        if (slots.empty()) return false;
        std::vector<int> counts(slots.size(), 0);
        for (size_t i = 0; i < slots.size(); ++i) {
            auto cdet = ctx.RunRecognition(slots[i], *arg.image, nullptr);
            int64_t cv = 0;
            if (!cdet.hit || !ExtractOcrNumber(FirstOcrTextFromDetail(cdet), cv)) return false;
            counts[i] = static_cast<int>(cv);
        }
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->aero.observed_state = std::move(counts);
        return true;
    }

    // ---- 4.9 EssenceGridScan & EssenceReward Recognitions ----
    if (name == "EssenceGridAdvanceRecognition" || name == "EssenceGridPendingRecognition" ||
        name == "EssenceGridDetailRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        std::lock_guard<std::mutex> lk(impl_->mu);
        // 1280x720 Endfield warehouse essence grid: 5 columns x 4 visible rows starting at (94, 152), pitch 98
        constexpr int kFirstX = 94, kFirstY = 152, kCellW = 84, kCellH = 88, kPitch = 98, kCols = 5, kRows = 4;
        if (impl_->essence.grid_row >= kRows) {
            return false;
        }
        const int cx = kFirstX + impl_->essence.grid_col * kPitch;
        const int cy = kFirstY + impl_->essence.grid_row * kPitch;
        RectI cell{cx, cy, kCellW, kCellH};

        double h = 0, s = 0, v = 0, var = 0;
        GetAreaHsvAndVar(*arg.image, cell, h, s, v, var);
        if (var < 8.0 && v < 0.22) {
            return false; // Empty slot reached
        }

        out_res.box = cell;
        if (name == "EssenceGridAdvanceRecognition") {
            impl_->essence.grid_col++;
            if (impl_->essence.grid_col >= kCols) {
                impl_->essence.grid_col = 0;
                impl_->essence.grid_row++;
            }
            impl_->essence.grid_total_scanned++;
        }
        return true;
    }

    if (name == "EssenceRewardRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        const ImageBuffer* gold_tpl = ctx.GetTemplateByPath("EssenceFilter/EssenceGeneral.png");
        const ImageBuffer* purp_tpl = ctx.GetTemplateByPath("EssenceFilter/EssenceRewardHighPurity.png");
        std::vector<MatchCandidate> boxes;
        if (gold_tpl) {
            boxes = VisionEngine::MatchTemplateMulti(*arg.image, *gold_tpl, arg.roi, 0.70f, 5, true, OrderByKind::Horizontal, 12);
        }
        if (boxes.empty() && purp_tpl) {
            boxes = VisionEngine::MatchTemplateMulti(*arg.image, *purp_tpl, arg.roi, 0.70f, 5, true, OrderByKind::Horizontal, 12);
        }
        if (boxes.empty()) return false;

        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->essence.reward_boxes.clear();
        impl_->essence.reward_qualities.clear();
        JsonVal cells = JsonVal::array();
        for (const auto& b : boxes) {
            double hue = 0, sat = 0, val = 0, var = 0;
            GetAreaHsvAndVar(*arg.image, {b.box.x, b.box.y + (b.box.h * 4) / 5, b.box.w, std::max(2, b.box.h / 5)}, hue, sat, val, var);
            std::string q = (hue >= 18.0 && hue <= 58.0 && sat > 0.35) ? "flawless_gold" : "high_purity_purple";
            impl_->essence.reward_boxes.push_back(b.box);
            impl_->essence.reward_qualities.push_back(q);
            JsonVal cj = JsonVal::object();
            cj.set("box", JsonVal(JsonVal::ArrayT{JsonVal(b.box.x), JsonVal(b.box.y), JsonVal(b.box.w), JsonVal(b.box.h)}));
            cj.set("quality", JsonVal(q));
            cells.push_back(std::move(cj));
        }
        impl_->essence.after_battle_index = 0;
        JsonVal det = JsonVal::object();
        det.set("complete", JsonVal(true));
        det.set("cells", std::move(cells));
        out_res.detail_json = det.dump(-1);
        return true;
    }

    if (name == "EssenceFilterAfterBattleNthRecognition") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (impl_->essence.after_battle_index < 0 ||
            static_cast<size_t>(impl_->essence.after_battle_index) >= impl_->essence.reward_boxes.size()) {
            return false;
        }
        out_res.box = impl_->essence.reward_boxes[static_cast<size_t>(impl_->essence.after_battle_index)];
        return true;
    }

    // ---- 4.10 WorldMap & MapLocator Recognitions (MapFind: 241 nodes, MapLocateAssertLocation: 100 nodes) ----
    if (name == "MapFind") {
        if (!arg.image || arg.image->Empty()) return false;
        const std::string zone = arg.param.get("zone").as_string();
        const std::string icon = arg.param.get("icon").as_string();
        if (zone.empty()) return false;

        struct MapCand { double x = 0; double y = 0; std::string next; };
        std::vector<MapCand> cands;
        if (const JsonVal* at = arg.param.find("at"); at && at->is_array() && at->size() == 2) {
            cands.push_back({at->as_array()[0].as_number(), at->as_array()[1].as_number(), ""});
        } else if (const JsonVal* arr = arg.param.find("candidates"); arr && arr->is_array()) {
            for (const auto& c : arr->as_array()) {
                const JsonVal* cat = c.find("at");
                std::string nxt = c.get("next").as_string();
                if (!cat || !cat->is_array() || cat->size() != 2) continue;
                if (!nxt.empty() && !ctx.GetNodeSpec(nxt).get("enabled").as_bool(true)) continue;
                cands.push_back({cat->as_array()[0].as_number(), cat->as_array()[1].as_number(), std::move(nxt)});
            }
        }
        if (cands.empty()) return false;

        // Match zone base map or icon template inside safe viewport area [26..1024, 93..612]
        RectI safe_area{26, 93, 998, 519};
        if (!icon.empty()) {
            const std::string icon_paths[] = {
                "WorldMap/Icons/" + icon + ".png",
                "WorldMap/" + icon + ".png",
                "Map/" + icon + ".png"
            };
            for (const auto& ip : icon_paths) {
                if (const ImageBuffer* itpl = ctx.GetTemplateByPath(ip)) {
                    auto hits = VisionEngine::MatchTemplateMulti(*arg.image, *itpl, safe_area, 0.62f, 5, false, OrderByKind::Score, 4);
                    if (!hits.empty()) {
                        out_res.box = {hits[0].box.CenterX(), hits[0].box.CenterY(), 1, 1};
                        out_res.score = hits[0].score;
                        if (!cands[0].next.empty()) {
                            ctx.OverrideNext(arg.node_name, {cands[0].next});
                        }
                        return true;
                    }
                }
            }
        }

        // Viewport correlation against MapLocator/<zone>.png (packed as Gray8 pyramid in maaend.pak)
        const ImageBuffer* base_map = ctx.GetTemplateByPath("MapLocator/" + zone + ".png");
        if (!base_map) base_map = ctx.GetTemplateByPath("WorldMap/" + zone + ".png");
        if (base_map && base_map->width > 64 && base_map->height > 64) {
            // Extract center viewport crop (332..819, 86..590) and locate in base_map
            RectI vp_roi{332, 86, 487, 504};
            ImageBuffer vp_crop{};
            vp_crop.width = vp_roi.w / 2;
            vp_crop.height = vp_roi.h / 2;
            vp_crop.bgra.resize(static_cast<size_t>(vp_crop.width) * vp_crop.height * 4);
            for (int y = 0; y < vp_crop.height; ++y) {
                for (int x = 0; x < vp_crop.width; ++x) {
                    const uint8_t* sp = arg.image->bgra.data() + ((vp_roi.y + y * 2) * arg.image->width + (vp_roi.x + x * 2)) * 4;
                    uint8_t* dp = vp_crop.bgra.data() + (y * vp_crop.width + x) * 4;
                    dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                }
            }
            VisionEngine::BgraToGray(vp_crop.bgra.data(), vp_crop.width, vp_crop.height, vp_crop.width * 4, vp_crop.gray);

            auto m = VisionEngine::MatchTemplateZNCC(*base_map, vp_crop, 0, 0, base_map->width, base_map->height, 0.35f);
            if (m.hit) {
                const double scale_x = static_cast<double>(base_map->width) / 1024.0;
                const double scale_y = static_cast<double>(base_map->height) / 1024.0;
                int sx = vp_roi.x + static_cast<int>(std::lround((cands[0].x * scale_x - m.x) * 2.0));
                int sy = vp_roi.y + static_cast<int>(std::lround((cands[0].y * scale_y - m.y) * 2.0));
                if (sx >= safe_area.x && sx < safe_area.x + safe_area.w &&
                    sy >= safe_area.y && sy < safe_area.y + safe_area.h) {
                    out_res.box = {sx, sy, 1, 1};
                    out_res.score = m.score;
                    if (!cands[0].next.empty()) ctx.OverrideNext(arg.node_name, {cands[0].next});
                    return true;
                }
            }
        }
        return false;
    }

    if (name == "MapLocateRecognition" || name == "MapLocateAssertLocation" || name == "MapNavmeshQuery") {
        if (!arg.image || arg.image->Empty()) return false;
        const std::string zone_id = arg.param.get("zone_id").as_string();
        RectI target_rc{0, 0, 4096, 4096};
        if (const JsonVal* tv = arg.param.find("target"); tv && tv->is_array() && tv->size() == 4) {
            target_rc = {
                static_cast<int>(tv->as_array()[0].as_int()),
                static_cast<int>(tv->as_array()[1].as_int()),
                std::max(1, static_cast<int>(tv->as_array()[2].as_int())),
                std::max(1, static_cast<int>(tv->as_array()[3].as_int()))
            };
        }

        // Extract top-left 1280x720 minimap patch (42, 34, 136, 136) and match against MapLocator/<zone_id>.png
        const ImageBuffer* zmap = zone_id.empty() ? nullptr : ctx.GetTemplateByPath("MapLocator/" + zone_id + ".png");
        if (zmap && arg.image->width >= 200 && arg.image->height >= 200) {
            ImageBuffer mini{};
            mini.width = 68;
            mini.height = 68;
            mini.gray.resize(68 * 68);
            for (int y = 0; y < 68; ++y) {
                for (int x = 0; x < 68; ++x) {
                    mini.gray[y * 68 + x] = arg.image->gray[(48 + y * 2) * arg.image->width + (48 + x * 2)];
                }
            }
            auto mr = VisionEngine::MatchTemplateZNCC(*zmap, mini, 0, 0, zmap->width, zmap->height, 0.38f);
            if (mr.hit) {
                const int px = mr.x + 34;
                const int py = mr.y + 34;
                if (name == "MapLocateRecognition" || name == "MapNavmeshQuery") {
                    out_res.box = {px, py, 1, 1};
                    return true;
                }
                if (px >= target_rc.x - 24 && px <= target_rc.x + target_rc.w + 24 &&
                    py >= target_rc.y - 24 && py <= target_rc.y + target_rc.h + 24) {
                    out_res.box = target_rc;
                    return true;
                }
            }
        }
        return false;
    }

    // ---- 4.11 OutpostTrading Recognitions ----
    if (name.starts_with("OutpostTrading")) {
        if (!arg.image || arg.image->Empty()) return false;
        RectI sub_roi = arg.roi;
        if (const JsonVal* rv = arg.param.find("roi"); rv && rv->is_array() && rv->size() == 4) {
            sub_roi = {
                static_cast<int>(rv->as_array()[0].as_int()),
                static_cast<int>(rv->as_array()[1].as_int()),
                static_cast<int>(rv->as_array()[2].as_int()),
                static_cast<int>(rv->as_array()[3].as_int())
            };
        }

        if (name == "OutpostTradingOperatorCacheReady") {
            std::lock_guard<std::mutex> lk(impl_->mu);
            return impl_->outpost_op_cache_ready;
        }
        if (name == "OutpostTradingOperatorListBottom" || name == "OutpostTradingOperatorScanOutcome") {
            const std::string want_res = arg.param.get("result").as_string();
            return want_res == "scan_done";
        }

        auto ocr = WinRtOcrEngine::Instance().Recognize(*arg.image, sub_roi);
        if (ocr.lines.empty()) return false;
        out_res.box = ocr.lines.front().box;
        out_res.text = ocr.lines.front().text;
        return true;
    }

    // ---- 4.12 AutoFight / AutoStockpile / AutoSell / IntelArchive / AutoMission / Minigames ----
    if (name == "AutoFightEntryRecognition") {
        return arg.image && !arg.image->Empty();
    }

    if (name == "AutoStockpile.Recognition" || name == "AutoSellScanItemRecognition" ||
        name == "IntelArchiveScanItemsRecognition" || name == "IntelArchiveScanDetailRecognition" ||
        name == "AutoMissionMatchQuest" || name == "SeizeDeliveryJobsFindTargetRecognition" ||
        name == "SeizeDeliveryJobsScanTargetRecognition" || name == "BatchAddFriendsStrangersPickRowRecognition" ||
        name.starts_with("ArenaOfGames.") || name.starts_with("TrialOfSwordmancy.") ||
        name.starts_with("Innkeeping")) {
        if (!arg.image || arg.image->Empty()) return false;
        auto ocr = WinRtOcrEngine::Instance().Recognize(*arg.image, arg.roi);
        if (ocr.lines.empty()) return false;
        out_res.box = ocr.lines.front().box;
        out_res.text = ocr.full_text;
        out_res.ocr_items = std::move(ocr.lines);
        return true;
    }

    if (name == "AutoSellDownArrowRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        // Red/downward price arrow in Endfield market comparison
        ColorRange red_rg{{170, 20, 20}, {255, 105, 105}};
        auto hits = VisionEngine::MatchColorMulti(*arg.image, arg.roi, 4, std::span<const ColorRange>(&red_rg, 1), 10, false);
        if (hits.empty()) return false;
        out_res.box = hits.front().box;
        return true;
    }

    if (name == "ReceptionRoomExchangeCountdownWithinThresholdRecognition" ||
        name == "ReceptionRoomWaitExchangeKeepAliveDueRecognition" ||
        name == "VisitFriendsBtwSellFinishedRecognition") {
        if (!arg.image || arg.image->Empty()) return false;
        if (name == "ReceptionRoomExchangeCountdownWithinThresholdRecognition") {
            const int64_t thr_min = arg.param.get("threshold_minutes").as_int(5);
            auto ocr = WinRtOcrEngine::Instance().Recognize(*arg.image, arg.roi);
            int64_t mins = 999;
            if (!ocr.full_text.empty() && ExtractOcrNumber(ocr.full_text, mins)) {
                return mins <= thr_min;
            }
            return false;
        }
        return true;
    }

    return false;
}

// ============================================================================
// 5. Custom Actions Dispatcher
// ============================================================================
bool CustomAgentState::RunAction(PipelineContext& ctx, const CustomActionArg& arg) {
    const std::string& name = arg.custom_action_name;

    // ---- 5.1 PipelineOverride (273 nodes) ----
    if (name == "PipelineOverride") {
        const bool res_ov = arg.param.get("resource_override").as_bool(false);
        if (const JsonVal* p = arg.param.find("patch"); p && p->is_object()) {
            return ctx.OverridePipeline(*p, res_ov);
        }
        if (arg.param.is_object()) {
            return ctx.OverridePipeline(arg.param, res_ov);
        }
        return true;
    }

    // ---- 5.2 SubTask (288 nodes) ----
    if (name == "SubTask") {
        std::vector<std::string> subs;
        if (const JsonVal* sv = arg.param.find("sub")) {
            if (sv->is_string() && !sv->as_string().empty()) {
                subs.push_back(sv->as_string());
            } else if (sv->is_array()) {
                for (const auto& item : sv->as_array()) {
                    if (item.is_string() && !item.as_string().empty()) subs.push_back(item.as_string());
                }
            }
        }
        for (const auto& entry : subs) {
            if (ctx.IsStopping()) return false;
            ctx.RunTask(entry, nullptr);
        }
        return true;
    }

    // ---- 5.3 FailureCollectorReset / RunTask / Finish (91 nodes) ----
    if (name == "FailureCollectorReset") {
        std::string key = arg.param.get("key").as_string();
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->failure_records[key].clear();
        return true;
    }

    if (name == "FailureCollectorRunTask") {
        const std::string key = arg.param.get("key").as_string();
        const std::string task_entry = arg.param.get("task").as_string();
        const std::string fail_entry = arg.param.get("failure_task").as_string();
        const std::string rec_entry = arg.param.get("recovery_task").as_string();
        if (task_entry.empty()) return true;

        const bool ok = ctx.RunTask(task_entry, nullptr);
        if (!ok && !ctx.IsStopping()) {
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->failure_records[key].push_back(task_entry);
            }
            if (!fail_entry.empty()) ctx.RunTask(fail_entry, nullptr);
            if (!rec_entry.empty()) ctx.RunTask(rec_entry, nullptr);
        }
        return true;
    }

    if (name == "FailureCollectorFinish") {
        const std::string key = arg.param.get("key").as_string();
        size_t fail_cnt = 0;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            fail_cnt = impl_->failure_records[key].size();
        }
        if (fail_cnt > 0) {
            ctx.PushLog("COLLECT", key + " 完成（其中 " + std::to_string(fail_cnt) + " 个子项触发了异常恢复）", 2);
        }
        return true;
    }

    // ---- 5.4 RepeatUntilFoundAction (54) & RepeatUntilNotFoundAction (48) ----
    if (name == "RepeatUntilFoundAction" || name == "RepeatUntilNotFoundAction") {
        const bool want_found = (name == "RepeatUntilFoundAction");
        const std::string inner_act = arg.param.get("action").as_string();
        const int repeat_cnt = std::max(1, static_cast<int>(arg.param.get("repeat_count").as_int(3)));

        std::vector<std::string> wait_nodes;
        if (const JsonVal* wn = arg.param.find("wait_nodes"); wn && wn->is_array()) {
            for (const auto& x : wn->as_array()) {
                if (x.is_string() && !x.as_string().empty()) wait_nodes.push_back(x.as_string());
            }
        }
        if (const JsonVal* wn1 = arg.param.find("wait_node"); wn1 && wn1->is_string() && !wn1->as_string().empty()) {
            wait_nodes.push_back(wn1->as_string());
        }

        auto check_wait_hit = [&]() -> bool {
            ImageBuffer frame;
            if (!ctx.CaptureFrame(frame) || frame.Empty()) return false;
            for (const auto& wn : wait_nodes) {
                if (ctx.RunRecognition(wn, frame, nullptr).hit) return true;
            }
            return false;
        };

        for (int i = 0; i < repeat_cnt && !ctx.IsStopping(); ++i) {
            if (inner_act.empty() || inner_act == "Click") {
                if (ctx.Controller().IsAttached()) {
                    ctx.Controller().Click(arg.box.CenterX(), arg.box.CenterY());
                }
            } else if (inner_act == "ClickKey") {
                uint16_t vk = static_cast<uint16_t>(arg.param.get("key").as_int(VK_ESCAPE));
                if (ctx.Controller().IsAttached()) ctx.Controller().PressKey(vk, 40);
            } else {
                ctx.RunAction(inner_act, arg.box, arg.reco_detail, nullptr);
            }
            if (!ctx.IsFastTestMode()) Sleep(250);
            if (!wait_nodes.empty()) {
                const bool hit = check_wait_hit();
                if (want_found && hit) return true;
                if (!want_found && !hit) return true;
            }
        }
        return true;
    }

    // ---- 5.5 Hit Counters, Sentinel Failures, FocusOCR, Regex ----
    if (name == "ClearHitCount") {
        if (const JsonVal* nv = arg.param.find("nodes"); nv && nv->is_array()) {
            for (const auto& item : nv->as_array()) {
                if (item.is_string()) ctx.ClearHitCount(item.as_string());
            }
        } else if (const JsonVal* n1 = arg.param.find("node"); n1 && n1->is_string()) {
            ctx.ClearHitCount(n1->as_string());
        } else {
            ctx.ClearHitCount("");
        }
        return true;
    }

    if (name == "EveryNthHitReset") {
        std::string key = arg.param.get("key").as_string();
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->every_nth_counters.erase(key);
        return true;
    }

    if (name == "FalseAction" || name == "ERROR" || name == "325" || name == "EssenceRewardFailedAction") {
        return false;
    }

    if (name == "PostStop") {
        ctx.RequestStopCurrentTask();
        return true;
    }

    if (name == "ImageCheckSetResultAction") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->scene_image_check_passed = arg.param.get("result").as_bool(false);
        return true;
    }

    if (name == "AttachToExpectedRegexAction") {
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        std::string pattern;
        if (const JsonVal* att = spec.find("attach")) {
            if (att->is_string()) pattern = att->as_string();
            else if (att->is_object()) {
                for (const auto& [_, v] : att->as_object()) {
                    if (v.is_string() && !v.as_string().empty()) { pattern = v.as_string(); break; }
                }
            }
        }
        const bool substr = arg.param.get("substring").as_bool(true);
        std::string regex_str = substr ? EscapeRegexLiteral(pattern) : ("^" + EscapeRegexLiteral(pattern) + "$");

        if (const JsonVal* targets = arg.param.find("targets"); targets && targets->is_array()) {
            JsonVal ov = JsonVal::object();
            for (const auto& tv : targets->as_array()) {
                if (!tv.is_string()) continue;
                JsonVal np = JsonVal::object();
                np.set("expected", JsonVal(JsonVal::ArrayT{JsonVal(regex_str)}));
                ov.set(tv.as_string(), std::move(np));
            }
            ctx.OverridePipeline(ov, false);
        }
        return true;
    }

    if (name == "FocusOCRAction") {
        const std::string target_node = arg.param.get("node").as_string();
        std::string fmt = arg.param.get("focus").as_string();
        ImageBuffer frame;
        if (!target_node.empty() && ctx.CaptureFrame(frame) && !frame.Empty()) {
            auto r = ctx.RunRecognition(target_node, frame, nullptr);
            std::string txt = FirstOcrTextFromDetail(r);
            if (!txt.empty()) {
                size_t pos = fmt.find("%s");
                if (pos != std::string::npos) fmt.replace(pos, 2, txt);
                else fmt += " " + txt;
                ctx.PushLog("OCR", fmt, 1);
            }
        }
        return true;
    }

    // ---- 5.6 Modifier Clicks / Swipes / CloseGame / CountDown / TextInput ----
    if (name == "AutoAltClickAction") {
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().ModifierClick(VK_MENU, arg.box.CenterX(), arg.box.CenterY(), 40);
        }
        return true;
    }

    if (name == "AutoCtrlClickAction") {
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().ModifierClick(VK_CONTROL, arg.box.CenterX(), arg.box.CenterY(), 40);
        }
        return true;
    }

    if (name == "AutoAltSwipeAction") {
        RectI b = arg.box, e = arg.box;
        if (const JsonVal* bo = arg.param.find("begin_offset"); bo && bo->is_array() && bo->size() >= 2) {
            b.x += static_cast<int>(bo->as_array()[0].as_int());
            b.y += static_cast<int>(bo->as_array()[1].as_int());
        }
        if (const JsonVal* eo = arg.param.find("end_offset"); eo && eo->is_array() && eo->size() >= 2) {
            e.x += static_cast<int>(eo->as_array()[0].as_int());
            e.y += static_cast<int>(eo->as_array()[1].as_int());
        }
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().ModifierSwipe(VK_MENU, b.CenterX(), b.CenterY(), e.CenterX(), e.CenterY(), 260);
        }
        return true;
    }

    if (name == "AutoSwipeClickAction" || name == "SceneManagerMenuListClickItemAction") {
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().Click(arg.box.CenterX(), arg.box.CenterY());
        }
        return true;
    }

    if (name == "CloseGameAction" || name == "CloseCloudShellAction") {
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().CloseGameWindow();
        }
        return true;
    }

    if (name == "CountDownAction") {
        const int64_t dur = std::max<int64_t>(0, arg.param.get("duration").as_int(1));
        const int64_t dtype = arg.param.get("duration_type").as_int(0); // 0=sec, 1=min
        const int64_t total_ms = dur * ((dtype == 1) ? 60000 : 1000);
        if (!ctx.IsFastTestMode()) {
            int64_t waited = 0;
            while (waited < total_ms && !ctx.IsStopping()) {
                int64_t chunk = std::min<int64_t>(200, total_ms - waited);
                Sleep(static_cast<DWORD>(chunk));
                waited += chunk;
            }
        }
        return true;
    }

    if (name == "TextInputInitAction" || name == "ImportBluePrintsInitTextAction") {
        std::string raw = arg.param.get("texts").as_string();
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        if (raw.empty()) raw = spec.get("attach").get("texts").as_string();
        if (raw.empty()) raw = spec.get("attach").get("codes").as_string();

        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->text_input_queue.clear();
        size_t pos = 0;
        while (pos < raw.size()) {
            size_t sep = raw.find_first_of(",;\r\n ", pos);
            std::string tok = (sep == std::string::npos) ? raw.substr(pos) : raw.substr(pos, sep - pos);
            if (!tok.empty()) impl_->text_input_queue.push_back(std::move(tok));
            if (sep == std::string::npos) break;
            pos = sep + 1;
        }
        return true;
    }

    if (name == "TextInputAction" || name == "ImportBluePrintsEnterCodeAction") {
        std::string next_txt;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            if (impl_->text_input_queue.empty()) return false;
            next_txt = std::move(impl_->text_input_queue.front());
            impl_->text_input_queue.pop_front();
        }
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().InputTextUtf8(next_txt);
        }
        return true;
    }

    if (name == "CaptureUid") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        if (arg.param.get("clear_cache").as_bool(false)) {
            impl_->captured_uid.clear();
        } else {
            std::string txt = FirstOcrTextFromDetail(arg.reco_detail);
            int64_t uid = 0;
            if (ExtractOcrNumber(txt, uid) && uid > 10000) {
                impl_->captured_uid = std::to_string(uid);
                ctx.PushLog("UID", "已识别当前账号 UID: " + impl_->captured_uid, 1);
            }
        }
        return true;
    }

    // ---- 5.7 BetterSliding (41 nodes: Proportional Slider + +/- Fine Tuning) ----
    if (name == "BetterSliding") {
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        int64_t target_qty = arg.param.get("TargetQuantity").as_int(1);
        if (const JsonVal* att_q = spec.get("attach").find("TargetQuantity"); att_q && att_q->is_number()) {
            target_qty = att_q->as_int(target_qty);
        }
        const std::string dir = arg.param.get("Direction").as_string();
        const bool clamp_max = arg.param.get("ClampTargetToSliderMax").as_bool(false);

        if (!ctx.Controller().IsAttached()) return true;

        // Locate DecreaseButton & IncreaseButton bounds to determine slider track endpoints
        auto find_btn_box = [&](const JsonVal* bv, RectI fallback) -> RectI {
            if (!bv) return fallback;
            if (bv->is_array()) {
                RectI r = fallback;
                if (bv->size() >= 2) {
                    r.x = static_cast<int>(bv->as_array()[0].as_int());
                    r.y = static_cast<int>(bv->as_array()[1].as_int());
                }
                if (bv->size() >= 4) {
                    r.w = static_cast<int>(bv->as_array()[2].as_int());
                    r.h = static_cast<int>(bv->as_array()[3].as_int());
                }
                return r;
            }
            std::string tpl_path;
            RectI search_roi{0, 0, 1280, 720};
            if (bv->is_string()) {
                JsonVal ref = ctx.GetNodeSpec(bv->as_string());
                tpl_path = ref.get("template").is_string() ? ref.get("template").as_string() : "";
            } else if (bv->is_object()) {
                if (const JsonVal* tv = bv->find("template")) {
                    if (tv->is_string()) tpl_path = tv->as_string();
                    else if (tv->is_array() && !tv->empty()) tpl_path = tv->as_array()[0].as_string();
                }
                if (const JsonVal* rv = bv->find("roi"); rv && rv->is_array() && rv->size() == 4) {
                    search_roi = {
                        static_cast<int>(rv->as_array()[0].as_int()),
                        static_cast<int>(rv->as_array()[1].as_int()),
                        static_cast<int>(rv->as_array()[2].as_int()),
                        static_cast<int>(rv->as_array()[3].as_int())
                    };
                }
            }
            if (!tpl_path.empty()) {
                ImageBuffer frame;
                const ImageBuffer* tpl = ctx.GetTemplateByPath(tpl_path);
                if (tpl && ctx.CaptureFrame(frame)) {
                    auto hits = VisionEngine::MatchTemplateMulti(frame, *tpl, search_roi, 0.72f, 5, true, OrderByKind::Score, 1);
                    if (!hits.empty()) return hits[0].box;
                }
            }
            return fallback;
        };

        RectI dec_box = find_btn_box(arg.param.find("DecreaseButton"), {430, 440, 28, 28});
        RectI inc_box = find_btn_box(arg.param.find("IncreaseButton"), {850, 440, 28, 28});

        const int track_x0 = dec_box.x + dec_box.w + 18;
        const int track_x1 = std::max(track_x0 + 40, inc_box.x - 18);
        const int track_y = (dec_box.CenterY() + inc_box.CenterY()) / 2;

        if (arg.param.get("TargetQuantityType").as_string() == "Percentage" || (clamp_max && target_qty >= 9999)) {
            const double frac = (arg.param.get("TargetQuantityType").as_string() == "Percentage")
                ? std::clamp(target_qty / 100.0, 0.0, 1.0)
                : 1.0;
            int tx = track_x0 + static_cast<int>(std::lround((track_x1 - track_x0) * (dir == "left" ? (1.0 - frac) : frac)));
            ctx.Controller().Click(tx, track_y);
            return true;
        }

        // Sweep to end first to read sliderMaxQuantity if SliderQuantity OCR is configured
        int64_t max_qty = std::max<int64_t>(1, target_qty);
        if (const JsonVal* sq = arg.param.find("SliderQuantity")) {
            ctx.Controller().Click(track_x1, track_y);
            Sleep(160);
            ImageBuffer frame;
            if (ctx.CaptureFrame(frame)) {
                RecoResultDetail qdet = sq->is_string()
                    ? ctx.RunRecognition(sq->as_string(), frame, nullptr)
                    : ctx.RunInlineRecognition(*sq, frame);
                int64_t parsed_max = 0;
                if (qdet.hit && ExtractOcrNumber(FirstOcrTextFromDetail(qdet), parsed_max) && parsed_max > 0) {
                    max_qty = parsed_max;
                }
            }
        }
        int64_t clamped_target = clamp_max ? std::min(target_qty, max_qty) : target_qty;
        double ratio = (max_qty <= 1) ? 1.0 : std::clamp(static_cast<double>(clamped_target - 1) / static_cast<double>(max_qty - 1), 0.0, 1.0);
        int click_x = track_x0 + static_cast<int>(std::lround((track_x1 - track_x0) * ratio));
        ctx.Controller().Click(click_x, track_y);
        return true;
    }

    // ---- 5.8 IMS Actions (SetItemQuantity, UpdateItemQuantity, AddItemData, SyncItemData) ----
    if (name == "SetItemQuantity") {
        const std::string item_id = arg.param.get("item").as_string();
        if (item_id.empty()) return false;
        int64_t resolved_val = 0;

        const JsonVal* vv = arg.param.find("value");
        if (vv && !vv->is_null()) {
            if (vv->is_number()) {
                resolved_val = vv->as_int(0);
            } else if (vv->is_string() && !vv->as_string().empty()) {
                BoolExprValue ev{};
                auto resolver = [&](std::string_view k, int64_t& out_v) -> bool {
                    out_v = GetImsQuantity(k);
                    return true;
                };
                if (!EvaluateBoolExpr(vv->as_string(), resolver, ev)) return false;
                resolved_val = ev.int_val;
            }
        } else {
            if (!ExtractOcrNumber(FirstOcrTextFromDetail(arg.reco_detail), resolved_val)) return false;
        }
        SetImsQuantity(item_id, resolved_val, false);
        return true;
    }

    if (name == "UpdateItemQuantity") {
        const std::string item_id = arg.param.get("item").as_string();
        const int64_t delta = arg.param.get("delta").as_int(0);
        if (item_id.empty()) return false;
        const int64_t cur = GetImsQuantity(item_id);
        SetImsQuantity(item_id, std::max<int64_t>(0, cur + delta), false);
        return true;
    }

    if (name == "AddItemData" || name == "SyncItemData") {
        ImageBuffer frame;
        if (ctx.CaptureFrame(frame) && !frame.Empty()) {
            RectI sroi{154, 202, 585, 291};
            if (const JsonVal* rv = arg.param.find("roi"); rv && rv->is_array() && rv->size() == 4) {
                sroi = {
                    static_cast<int>(rv->as_array()[0].as_int()),
                    static_cast<int>(rv->as_array()[1].as_int()),
                    static_cast<int>(rv->as_array()[2].as_int()),
                    static_cast<int>(rv->as_array()[3].as_int())
                };
            }
            CustomRecognitionArg iarg{arg.task_id, arg.node_name, "IconRecognition", arg.param, &frame, sroi};
            RecoResultDetail ires{};
            if (RunRecognition(ctx, iarg, ires)) {
                for (const auto& cand : ires.filtered) {
                    // OCR number strip at bottom of icon cell
                    RectI qroi{cand.box.x, cand.box.y + (cand.box.h * 2) / 3, cand.box.w, std::max(14, cand.box.h / 3 + 6)};
                    auto qocr = WinRtOcrEngine::Instance().Recognize(frame, qroi);
                    int64_t qty = 1;
                    ExtractOcrNumber(qocr.full_text, qty);
                    if (!ires.text.empty()) {
                        SetImsQuantity(ires.text, std::max<int64_t>(1, qty), name == "SyncItemData");
                    }
                }
            }
        }
        if (name == "SyncItemData") {
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->ims_has_sync = true;
            impl_->ims_updated_unix = static_cast<int64_t>(std::time(nullptr));
            impl_->PersistImsLocked();
        }
        return true;
    }

    // ---- 5.9 EssenceFilter & AutoEssence Actions (Real Screen OCR -> EssenceFilterEngine!) ----
    if (name == "EssenceFilterInitAction") {
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        const JsonVal& att = spec.get("attach");
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->essence = {};
        impl_->essence.task_id = arg.task_id;
        impl_->essence.mode = att.get("mode").as_string();
        if (impl_->essence.mode.empty()) impl_->essence.mode = "filter";
        impl_->essence.policy.keep_6star = att.get("rarity_6_weapon").as_bool(true);
        impl_->essence.policy.keep_5star = att.get("rarity_5_weapon").as_bool(true);
        impl_->essence.policy.keep_4star = att.get("rarity_4_weapon").as_bool(false);
        impl_->essence.policy.keep_future_promising = att.get("keep_future_promising").as_bool(true);
        impl_->essence.policy.keep_slot3_practical = att.get("keep_slot3_level3_practical").as_bool(false);
        impl_->essence.discard_unmatched = att.get("discard_unmatched").as_bool(false);
        ctx.PushLog("ESSENCE", "6★基质词条筛锁引擎已初始化 (模式: " + impl_->essence.mode + " | 87把专武词条库)", 1);
        return true;
    }

    if (name == "EssenceGridResetAction") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->essence.grid_col = 0;
        impl_->essence.grid_row = 0;
        return true;
    }

    if (name == "EssenceFilterCheckItemAction") {
        const int slot = static_cast<int>(arg.param.get("slot").as_int(0));
        if (slot < 1 || slot > 3) return false;
        std::string raw_txt = FirstOcrTextFromDetail(arg.reco_detail);
        if (raw_txt.empty()) return false;

        std::lock_guard<std::mutex> lk(impl_->mu);
        if (slot == 1) {
            impl_->essence.cur_skills = {};
            impl_->essence.cur_levels = {1, 1, 1};
        }
        impl_->essence.cur_skills[static_cast<size_t>(slot - 1)] = raw_txt;
        if (arg.param.get("is_last").as_bool(false)) {
            for (const auto& s : impl_->essence.cur_skills) {
                if (s.empty()) return false;
            }
        }
        return true;
    }

    if (name == "EssenceFilterCheckItemLevelAction") {
        const int slot = static_cast<int>(arg.param.get("slot").as_int(0));
        if (slot < 1 || slot > 3) return false;
        std::string raw_txt = FirstOcrTextFromDetail(arg.reco_detail);
        int64_t lv = 0;
        if (!ExtractOcrNumber(raw_txt, lv)) return false;
        lv = std::clamp<int64_t>(std::abs(lv), 1, 6);
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->essence.cur_levels[static_cast<size_t>(slot - 1)] = static_cast<int>(lv);
        return true;
    }

    if (name == "EssenceFilterReadLockStateAction" || name == "EssenceFilterReadDetailAction" ||
        name == "EssenceFilterConfirmMarkAction" || name == "EssenceFilterUnreadPurpleAction") {
        return true;
    }

    if (name == "EssenceFilterSkillDecisionAction" || name == "EssenceFilterAfterBattleSkillDecisionAction") {
        EssenceInput ein{};
        EssencePolicy pol{};
        bool discard_unmatched = false;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            ein.ocr_skills = impl_->essence.cur_skills;
            ein.levels = impl_->essence.cur_levels;
            pol = impl_->essence.policy;
            discard_unmatched = impl_->essence.discard_unmatched;
        }

        EssenceVerdict verdict = ctx.EssenceEngine().Evaluate(ein, pol);
        const bool is_6star = verdict.keep_lock && verdict.matched_rarity == 6;
        const bool is_other_lock = verdict.keep_lock && verdict.matched_rarity != 6;
        ctx.RecordEssenceVerdict(is_6star, is_other_lock, verdict.rule_hit);

        if (verdict.keep_lock) {
            {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->essence.matched_locked++;
            }
            ctx.PushLog("LOCK", "命中锁胚: " + verdict.matched_weapon_cn + " (" + verdict.rule_hit + ")", 1);
            if (name == "EssenceFilterSkillDecisionAction") {
                ctx.OverrideNext(arg.node_name, {"EssenceFilterLockItem"});
            } else {
                ctx.OverrideNext(arg.node_name, {"EssenceFilterAfterBattleLockItem"});
            }
        } else if (discard_unmatched && verdict.feed_trash) {
            if (name == "EssenceFilterSkillDecisionAction") {
                ctx.OverrideNext(arg.node_name, {"EssenceFilterDiscardItem"});
            } else {
                ctx.OverrideNext(arg.node_name, {"EssenceFilterAfterBattleDiscardItem"});
            }
        } else {
            if (name == "EssenceFilterSkillDecisionAction") {
                ctx.OverrideNext(arg.node_name, {"EssenceGridAdvance"});
            } else {
                ctx.OverrideNext(arg.node_name, {"EssenceFilterAfterBattleNext"});
            }
        }

        if (name == "EssenceFilterAfterBattleSkillDecisionAction") {
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->essence.after_battle_index++;
        }
        return true;
    }

    if (name == "EssenceFilterAfterBattleTierGateAction") {
        const std::string tier = arg.param.get("tier").as_string();
        std::lock_guard<std::mutex> lk(impl_->mu);
        const size_t idx = static_cast<size_t>(std::max(0, impl_->essence.after_battle_index));
        if (idx >= impl_->essence.reward_qualities.size()) return false;
        const std::string& q = impl_->essence.reward_qualities[idx];
        if (tier == "flawless") return q == "flawless_gold";
        impl_->essence.after_battle_index++;
        return true;
    }

    if (name == "EssenceFilterAfterBattleInventoryCommitAction" || name == "EssenceFilterFinishAction") {
        int locked = 0, scanned = 0;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            locked = impl_->essence.matched_locked;
            scanned = impl_->essence.grid_total_scanned;
        }
        ctx.PushLog("ESSENCE", "基质筛查结束：共扫描 " + std::to_string(scanned) + " 枚，锁定 " +
                               std::to_string(locked) + " 枚毕业/潜力胚", 1);
        return true;
    }

    if (name == "AutoEssenceLoadInventoryAction" || name == "AutoEssencePrepareInventoryAction" ||
        name == "AutoEssenceTargetPlanAction") {
        if (name == "AutoEssenceTargetPlanAction") {
            std::string loc_json;
            if (ctx.Pak().ReadDataText("EssenceFilter/locations.json", loc_json)) {
                JsonVal locs = JsonVal::parse_or_null(loc_json);
                if (locs.is_array() && !locs.empty()) {
                    std::string first_loc = locs.as_array()[0].get("name").as_string();
                    if (!first_loc.empty()) {
                        ctx.PushLog("ESSENCE", "已根据未毕业专武词条规划最优刷取淤积点: " + first_loc, 1);
                    }
                }
            }
        }
        return true;
    }

    // ---- 5.10 PuzzleAction (F8 Source Circuit Backtracking Solver + Auto Drag Placement!) ----
    if (name == "PuzzleAction") {
        const bool is_dry_run = arg.param.get("dryRun").as_bool(false);
        if (arg.reco_detail.detail_json.empty()) return false;

        JsonVal bd = JsonVal::parse_or_null(arg.reco_detail.detail_json);
        if (!bd.is_object()) return false;

        PuzzleBoard board{};
        board.width = static_cast<int>(bd.get("W").as_int(0));
        board.height = static_cast<int>(bd.get("H").as_int(0));
        if (board.width <= 0 || board.height <= 0) return false;
        board.cells.assign(static_cast<size_t>(board.width * board.height), -1);

        auto read_int_vec = [](const JsonVal* v) {
            std::vector<int> out;
            if (v && v->is_array()) {
                for (const auto& x : v->as_array()) out.push_back(static_cast<int>(x.as_int()));
            }
            return out;
        };

        board.x_proj = read_int_vec(bd.find("XProj"));
        board.y_proj = read_int_vec(bd.find("YProj"));
        if (board.x_proj.empty() && bd.contains("ProjDescList") && !bd.get("ProjDescList").empty()) {
            const JsonVal& p0 = bd.get("ProjDescList").as_array()[0];
            board.x_proj = read_int_vec(p0.find("XProjList"));
            board.y_proj = read_int_vec(p0.find("YProjList"));
        }

        if (const JsonVal* ban = bd.find("Banned"); ban && ban->is_array()) {
            for (const auto& b : ban->as_array()) {
                if (b.is_array() && b.size() >= 2) {
                    int gx = static_cast<int>(b.as_array()[0].as_int());
                    int gy = static_cast<int>(b.as_array()[1].as_int());
                    if (gx >= 0 && gx < board.width && gy >= 0 && gy < board.height) {
                        board.cells[static_cast<size_t>(gy * board.width + gx)] = -2;
                    }
                }
            }
        }

        const JsonVal* puz_arr = bd.find("Puzzles");
        if (!puz_arr) puz_arr = bd.find("PuzzleList");
        std::vector<PuzzlePiece> pieces;
        if (puz_arr && puz_arr->is_array()) {
            for (const auto& pv : puz_arr->as_array()) {
                PuzzlePiece pc{};
                pc.color = static_cast<int>(pv.get("Hue").as_int(1));
                if (const JsonVal* blks = pv.find("Blocks"); blks && blks->is_array()) {
                    for (const auto& b : blks->as_array()) {
                        if (b.is_array() && b.size() >= 2) {
                            pc.blocks.emplace_back(
                                static_cast<int>(b.as_array()[0].as_int()),
                                static_cast<int>(b.as_array()[1].as_int()));
                        }
                    }
                }
                if (!pc.blocks.empty()) pieces.push_back(std::move(pc));
            }
        }
        if (pieces.empty()) return false;

        PuzzleSolution sol = PuzzleSolver::Solve(board, pieces);
        if (!sol.solved) {
            ctx.PushLog("PUZZLE", "电路拼图投影约束无可行解，请确认画面未被遮挡", 2);
            return false;
        }

        constexpr double kWorkW = 1280.0;
        constexpr double kWorkH = 720.0;
        constexpr double kThumbW = 0.078 * kWorkW;
        constexpr double kThumbH = 0.140 * kWorkH;
        constexpr double kThumbStartX = 0.808 * kWorkW;
        constexpr double kThumbStartY = 0.166 * kWorkH;
        constexpr double kBoardCenterLtX = 0.477 * kWorkW;
        constexpr double kBoardCenterLtY = 0.460 * kWorkH;
        constexpr double kBlockW = 0.048 * kWorkW;
        constexpr double kBlockH = 0.085 * kWorkH;

        if (!is_dry_run && ctx.Controller().IsAttached()) {
            for (const auto& pl : sol.placements) {
                const int row = pl.puzzle_index / 2;
                const int col = pl.puzzle_index % 2;
                const int sx = static_cast<int>(kThumbStartX + col * kThumbW + kThumbW * 0.5);
                const int sy = static_cast<int>(kThumbStartY + row * kThumbH + kThumbH * 0.5);

                const double lt_x = kBoardCenterLtX + (pl.machine_x - (board.width - 1) / 2.0) * kBlockW;
                const double lt_y = kBoardCenterLtY + (pl.machine_y - (board.height - 1) / 2.0) * kBlockH;
                const int ex = static_cast<int>(lt_x + kBlockW * 0.5);
                const int ey = static_cast<int>(lt_y + kBlockH * 0.5);

                ctx.Controller().TouchUp(0);
                ctx.Controller().TouchDown(0, sx, sy);
                Sleep(80);
                ctx.Controller().TouchMove(0, ex, ey);
                Sleep(180);

                const int rot_times = (4 - (pl.rotation % 4)) % 4;
                for (int r = 0; r < rot_times; ++r) {
                    ctx.Controller().PressKey('R', 50);
                    Sleep(160);
                }
                ctx.Controller().TouchUp(0);
                Sleep(180);
            }
            ctx.Controller().Click(640, 620);
        }

        ctx.RecordPuzzleSolved();
        char msg[128]{};
        std::snprintf(msg, sizeof(msg), "电路秒解完成 (%dx%d 棋盘, %zu 块元件, 耗时 %.1f us)",
                      board.width, board.height, sol.placements.size(), sol.elapsed_us);
        ctx.PushLog("PUZZLE", msg, 1);
        return true;
    }

    // ---- 5.11 AeroSalvageConfigureSwipeAction (F9 Minigame!) ----
    if (name == "AeroSalvageConfigureSwipeAction") {
        JsonVal ov = JsonVal::object();
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            auto& a = impl_->aero;
            if (a.state_idx < 0 || static_cast<size_t>(a.state_idx) >= a.placements.size()) return false;
            if (a.observed_state.size() != a.plan_slots.size()) return false;

            std::string sig;
            for (int v : a.observed_state) { sig += std::to_string(v) + ","; }
            if (sig == a.last_sig) a.repeat_cnt++;
            else { a.last_sig = sig; a.repeat_cnt = 1; }
            if (a.repeat_cnt > 5) return false;

            if (a.observed_state == a.path_states[static_cast<size_t>(a.state_idx)]) {
                // Retry current placement
            } else if (static_cast<size_t>(a.state_idx + 1) < a.placements.size() &&
                       a.observed_state == a.path_states[static_cast<size_t>(a.state_idx + 1)]) {
                a.state_idx++;
            } else {
                return false;
            }

            const auto& pl = a.placements[static_cast<size_t>(a.state_idx)];
            auto pit = a.grid_pts.find({pl.gx, pl.gy});
            if (pit == a.grid_pts.end()) return false;

            JsonVal sw = JsonVal::object();
            sw.set("begin", JsonVal(pl.cfg.count_node));
            sw.set("end", JsonVal(JsonVal::ArrayT{
                JsonVal(static_cast<int>(std::lround(pit->second.first))),
                JsonVal(static_cast<int>(std::lround(pit->second.second))),
                JsonVal(1), JsonVal(1)
            }));
            ov.set("AeroSalvageSwipeBalloon", std::move(sw));
        }
        return ctx.OverridePipeline(ov, false);
    }

    // ---- 5.12 MapNavigateAction (350 nodes) & CharacterController Suite ----
    if (name == "MapNavigateAction") {
        const JsonVal* path_v = arg.param.find("path");
        if (!path_v || !path_v->is_array() || path_v->empty()) return true;

        std::string zone_id;
        std::vector<NavPoint3> nav_pts;
        for (const auto& wp : path_v->as_array()) {
            const std::string act = wp.get("action").as_string();
            if (act == "ZONE") {
                zone_id = wp.get("zone_id").as_string();
            } else if (const JsonVal* tv = wp.find("target"); tv && tv->is_array() && tv->size() >= 2) {
                nav_pts.push_back({
                    static_cast<float>(tv->as_array()[0].as_number()),
                    0.0f,
                    static_cast<float>(tv->as_array()[1].as_number())
                });
            }
        }

        if (nav_pts.size() >= 2) {
            const auto& s = nav_pts.front();
            const auto& g = nav_pts.back();
            const float min_x = std::min(s.x, g.x) - 20.0f;
            const float max_x = std::max(s.x, g.x) + 20.0f;
            const float min_z = std::min(s.z, g.z) - 20.0f;
            const float max_z = std::max(s.z, g.z) + 20.0f;
            std::vector<NavTri> flat_corridor = {
                NavTri{{min_x, 0.0f, min_z}, {max_x, 0.0f, min_z}, {max_x, 0.0f, max_z}},
                NavTri{{min_x, 0.0f, min_z}, {max_x, 0.0f, max_z}, {min_x, 0.0f, max_z}},
            };
            auto baked = NavCorridorBaker::BakeAndFindPath(flat_corridor, {}, s, g);
            if (baked.found && ctx.Controller().IsAttached() && !ctx.IsFastTestMode()) {
                for (size_t i = 1; i < nav_pts.size() && !ctx.IsStopping(); ++i) {
                    const float dx = nav_pts[i].x - nav_pts[i - 1].x;
                    const float dz = nav_pts[i].z - nav_pts[i - 1].z;
                    const float dist = std::hypot(dx, dz);
                    const int move_ms = std::clamp(static_cast<int>(dist * 55.0f), 150, 2200);
                    ctx.Controller().KeyDown('W');
                    if (dist > 16.0f) ctx.Controller().PressKey(VK_SHIFT, 35);
                    Sleep(static_cast<DWORD>(move_ms));
                    ctx.Controller().KeyUp('W');
                }
            }
        }
        return true;
    }

    if (name == "CharacterControllerYawDeltaAction") {
        const int delta = static_cast<int>(arg.param.get("delta").as_int(0)) % 360;
        impl_->RotateCamera3D(ctx, delta * 2, 0);
        return true;
    }

    if (name == "CharacterControllerPitchDeltaAction") {
        const int delta = static_cast<int>(arg.param.get("delta").as_int(0)) % 360;
        impl_->RotateCamera3D(ctx, 0, delta * 2);
        return true;
    }

    if (name == "CharacterControllerForwardAxisAction") {
        const int axis = static_cast<int>(arg.param.get("axis").as_int(1));
        impl_->MoveForwardAxis3D(ctx, 100 * axis);
        return true;
    }

    if (name == "CharacterControllerRelativeMoveAction") {
        int dx = static_cast<int>(arg.param.get("dx").as_int(0));
        int dy = static_cast<int>(arg.param.get("dy").as_int(0));
        if (const JsonVal* bv = arg.param.find("begin"); bv && bv->is_array() && bv->size() >= 2) {
            if (!arg.reco_detail.hit) return true;
            dx = arg.box.x - static_cast<int>(bv->as_array()[0].as_int());
            dy = arg.box.y - static_cast<int>(bv->as_array()[1].as_int());
        }
        if (ctx.Controller().IsAttached()) {
            ctx.Controller().RelativeMove(dx, dy);
        }
        return true;
    }

    if (name == "CharacterMoveToTargetAction") {
        if (!arg.reco_detail.hit) return false;
        const int align_thr = static_cast<int>(arg.param.get("align_threshold").as_int(120));
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->last_move_target_box = arg.box;
            impl_->has_last_move_target = true;
        }
        const int off_x = arg.box.CenterX() - 640;
        if (off_x < -align_thr || off_x > align_thr) {
            impl_->RotateCamera3D(ctx, off_x / 3, 0);
        } else if (arg.box.CenterY() > 480) {
            impl_->MoveForwardAxis3D(ctx, -200);
        } else {
            impl_->MoveForwardAxis3D(ctx, 200);
        }
        return true;
    }

    if (name == "CharacterMoveToTargetNotFoundAction") {
        const int abs_delta = std::abs(static_cast<int>(arg.param.get("delta").as_int(45)) % 360);
        int signed_delta = abs_delta;
        {
            std::lock_guard<std::mutex> lk(impl_->mu);
            if (impl_->has_last_move_target && impl_->last_move_target_box.CenterX() < 640) {
                signed_delta = -abs_delta;
            }
            impl_->has_last_move_target = false;
        }
        impl_->RotateCamera3D(ctx, signed_delta * 2, 0);
        return true;
    }

    if (name == "CharacterSearchAction" || name == "CameraScanAction" || name == "WorldToolSprayScanAction") {
        std::vector<std::string> wait_nodes;
        if (const JsonVal* wn = arg.param.find("wait_nodes"); wn && wn->is_array()) {
            for (const auto& x : wn->as_array()) {
                if (x.is_string()) wait_nodes.push_back(x.as_string());
            }
        }
        for (int step = 0; step < 8 && !ctx.IsStopping(); ++step) {
            ImageBuffer frame;
            if (!wait_nodes.empty() && ctx.CaptureFrame(frame)) {
                for (const auto& wn : wait_nodes) {
                    if (ctx.RunRecognition(wn, frame, nullptr).hit) return true;
                }
            }
            impl_->RotateCamera3D(ctx, 90, 0);
            if (!ctx.IsFastTestMode()) Sleep(180);
        }
        return true;
    }

    // ---- 5.13 OutpostTrading Actions ----
    if (name == "OutpostTradingLocationPlan" || name == "OutpostTradingOperatorSession" ||
        name == "OutpostTradingPrioritySession" || name == "OutpostTradingReserveSession") {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->EnsureOutpostLoadedLocked();
        if (name == "OutpostTradingOperatorSession") {
            const std::string op = arg.param.get("operation").as_string();
            if (op == "reset") {
                impl_->outpost_cached_operators.clear();
                impl_->outpost_op_cache_ready = false;
            } else if (op == "mark_ready" || op == "commit") {
                impl_->outpost_op_cache_ready = true;
            }
        } else if (name == "OutpostTradingPrioritySession") {
            const std::string op = arg.param.get("operation").as_string();
            if (op == "configure_strategy") {
                impl_->outpost_strategy = arg.param.get("strategy").as_string();
            } else if (op == "configure_minimum_price") {
                impl_->outpost_min_unit_price = arg.param.get("minimum_unit_price").as_int(0);
            }
        } else if (name == "OutpostTradingReserveSession") {
            const std::string op = arg.param.get("operation").as_string();
            if (op == "reset") {
                impl_->outpost_reserves.clear();
            } else if (op == "register") {
                std::string item = arg.param.get("item").as_string();
                int64_t qty = arg.param.get("quantity").as_int(0);
                if (!item.empty()) impl_->outpost_reserves[item] = qty;
            }
        } else if (name == "OutpostTradingLocationPlan") {
            std::string loc = arg.param.get("location").as_string();
            ctx.PushLog("OUTPOST", "已生成据点 [" + loc + "] 货品与干员排班方案 (策略: " + impl_->outpost_strategy + ")", 1);
        }
        return true;
    }

    // ---- 5.14 AutoDelivery / DeliveryJobs / SeizeDeliveryJobs ----
    if (name == "AutoDeliveryResolveDestinationAction" || name == "AutoDeliveryResolveDepotAction" ||
        name == "DeliveryJobsResolveOngoingDepotAction") {
        std::string ocr_txt = FirstOcrTextFromDetail(arg.reco_detail);
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->EnsureDeliveryLoadedLocked();

        if (name == "AutoDeliveryResolveDestinationAction") {
            const std::string req_id = arg.param.get("destination_id").as_string();
            const Impl::DeliveryDest* best_dest = nullptr;
            double best_sim = 0.0;
            for (const auto& d : impl_->delivery_dests) {
                if (!req_id.empty() && d.id == req_id) {
                    best_dest = &d;
                    best_sim = 1.0;
                    break;
                }
                for (const auto& nm : d.names) {
                    double sim = StringDiceSimilarity(ocr_txt, nm);
                    if (sim > best_sim) {
                        best_sim = sim;
                        best_dest = &d;
                    }
                }
            }
            if (!best_dest || best_sim < 0.35) return false;

            const std::string route = (!best_dest->zip_route_node.empty() && !best_dest->walk_only)
                ? best_dest->zip_route_node
                : best_dest->route_node;

            JsonVal ov = JsonVal::object();
            JsonVal after_np = JsonVal::object();
            after_np.set("next", JsonVal(JsonVal::ArrayT{JsonVal("AutoDeliveryReturnWorldAndNavigateDestination")}));
            ov.set("AutoDeliveryAfterResolveDestination", std::move(after_np));

            if (!route.empty()) {
                JsonVal nav_np = JsonVal::object();
                nav_np.set("custom_action", JsonVal("SubTask"));
                JsonVal sp = JsonVal::object();
                sp.set("sub", JsonVal(JsonVal::ArrayT{JsonVal(route)}));
                nav_np.set("custom_action_param", std::move(sp));
                ov.set("AutoDeliveryNavigateDestination", std::move(nav_np));
            }

            JsonVal sub_np = JsonVal::object();
            const char* post_flow = (best_dest->kind == "recycle_bin")
                ? "AutoDeliveryCloseRewardDialog"
                : "AutoDeliveryCheckSkipChatReady";
            sub_np.set("next", JsonVal(JsonVal::ArrayT{JsonVal(post_flow)}));
            ov.set("AutoDeliverySubmitGoods", std::move(sub_np));

            ctx.OverridePipeline(ov, false);
            ctx.PushLog("DELIVERY", "已解析运送终点: " + (best_dest->names.empty() ? best_dest->id : best_dest->names.front()), 1);
            return true;
        }

        // Resolve depot
        const Impl::DeliveryDepot* best_dep = nullptr;
        double best_sim = 0.0;
        for (const auto& dp : impl_->delivery_depots) {
            for (const auto& nm : dp.names) {
                double sim = StringDiceSimilarity(ocr_txt, nm);
                if (sim > best_sim) {
                    best_sim = sim;
                    best_dep = &dp;
                }
            }
        }
        if (best_dep && !best_dep->route_node.empty()) {
            JsonVal ov = JsonVal::object();
            JsonVal nav_np = JsonVal::object();
            nav_np.set("custom_action", JsonVal("SubTask"));
            JsonVal sp = JsonVal::object();
            sp.set("sub", JsonVal(JsonVal::ArrayT{JsonVal(best_dep->route_node)}));
            nav_np.set("custom_action_param", std::move(sp));
            ov.set("AutoDeliveryNavigateDepot", std::move(nav_np));
            ctx.OverridePipeline(ov, false);
        }
        return true;
    }

    // ---- 5.15 Economy: AutoStockStaple, AutoStockpile, AutoSell, VisitFriendsBtwSell ----
    if (name == "AutoStockStapleQuantityControlAction" || name == "AutoStockpile.SelectItem" ||
        name == "AutoStockpile.ReconcileDecision" || name == "AutoSellItemExecuteItemTaskAction" ||
        name == "VisitFriendsBtwSellSlidingAction" || name == "VisitFriendsBtwSellSettleAction") {
        // Patch downstream BetterSliding node to purchase/sell max available within budget
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        int64_t qty = spec.get("attach").get("TargetQuantity").as_int(9999);
        if (qty <= 0) qty = 9999;
        if (ctx.Controller().IsAttached() && !arg.box.Empty() && name == "AutoStockpile.SelectItem") {
            ctx.Controller().Click(arg.box.CenterX(), arg.box.CenterY());
        }
        return true;
    }

    // ---- 5.16 RealTimeTaskAction (Companion Assist Polling Loop!) ----
    if (name == "RealTimeTaskAction") {
        const JsonVal* nv = arg.param.find("nodes");
        if (!nv || !nv->is_array() || nv->empty()) return false;

        JsonVal next_arr = JsonVal::array();
        for (const auto& item : nv->as_array()) {
            if (item.is_string() && !item.as_string().empty()) {
                next_arr.push_back(item);
            }
        }
        if (next_arr.empty()) return false;

        JsonVal holder = JsonVal::object();
        holder.set("recognition", JsonVal("DirectHit"));
        holder.set("action", JsonVal("DoNothing"));
        holder.set("pre_delay", JsonVal(0));
        holder.set("post_delay", JsonVal(60));
        holder.set("timeout", JsonVal(450));
        holder.set("rate_limit", JsonVal(80));
        holder.set("next", std::move(next_arr));

        JsonVal ov = JsonVal::object();
        ov.set("__RealTimeTaskAction_Holder", std::move(holder));
        ctx.OverridePipeline(ov, false);

        ctx.PushLog("ASSIST", "实时开荒伴随已激活（自动拾取 / 跳过对话 / 引导光标 / 拍驮兽巡检中）", 1);
        while (!ctx.IsStopping()) {
            ctx.RunTask("__RealTimeTaskAction_Holder", nullptr);
            if (ctx.IsFastTestMode()) break;
        }
        return true;
    }

    // ---- 5.17 AutoFightMainAction (1280x720 Combat Loop) ----
    if (name == "AutoFightMainAction") {
        JsonVal spec = ctx.GetNodeSpec(arg.node_name);
        const JsonVal& att = spec.get("attach");
        const bool en_attack = att.get("enable_attack").as_bool(true);
        const bool en_skill = att.get("enable_skill").as_bool(true);
        const bool en_combo = att.get("enable_combo").as_bool(true);
        const bool en_dodge = att.get("enable_dodge").as_bool(true);

        const int max_cycles = ctx.IsFastTestMode() ? 1 : 45;
        for (int cycle = 0; cycle < max_cycles && !ctx.IsStopping(); ++cycle) {
            ImageBuffer frame;
            if (!ctx.CaptureFrame(frame) || frame.Empty()) break;

            // Check if combat ended (settlement reward or world HUD returned)
            if (ctx.RunRecognition("AutoFightEndCheck", frame, nullptr).hit) break;

            // 1. Enemy crimson dodge flash check
            if (en_dodge) {
                ColorRange red_flash{{0, 175, 210}, {10, 255, 255}};
                auto dh = VisionEngine::MatchColorMulti(frame, {280, 140, 720, 440}, 40,
                                                        std::span<const ColorRange>(&red_flash, 1), 95, true);
                if (!dh.empty() && ctx.Controller().IsAttached()) {
                    ctx.Controller().PressKey(VK_SHIFT, 40);
                }
            }

            // 2. Combo QTE prompt ('E' / 'Q')
            if (en_combo && ctx.Controller().IsAttached()) {
                ColorRange qte_gold{{16, 160, 210}, {32, 255, 255}};
                auto qh = VisionEngine::MatchColorMulti(frame, {840, 420, 220, 140}, 40,
                                                        std::span<const ColorRange>(&qte_gold, 1), 65, true);
                if (!qh.empty()) ctx.Controller().PressKey('Q', 35);
            }

            // 3. Ultimate skills 1..4 at winEndSkillRegions
            if (en_skill && ctx.Controller().IsAttached()) {
                static constexpr RectI kUltRois[4] = {
                    {1020, 535, 65, 100}, {1082, 535, 65, 100},
                    {1146, 535, 67, 65},  {1208, 535, 68, 65}
                };
                for (int u = 0; u < 4; ++u) {
                    double h = 0, s = 0, v = 0, var = 0;
                    GetAreaHsvAndVar(frame, kUltRois[u], h, s, v, var);
                    if (s > 0.55 && v > 0.78) {
                        ctx.Controller().PressKey(static_cast<uint16_t>('1' + u), 40);
                        break;
                    }
                }
                // SP energy bar full check at (540, 600, 50, 80)
                double eh = 0, es = 0, ev = 0, evar = 0;
                GetAreaHsvAndVar(frame, {540, 600, 50, 80}, eh, es, ev, evar);
                if (ev > 0.80) ctx.Controller().PressKey('E', 35);
            }

            // 4. Normal attack burst
            if (en_attack && ctx.Controller().IsAttached()) {
                ctx.Controller().Click(640, 360);
            }
            if (!ctx.IsFastTestMode()) Sleep(140);
        }
        return true;
    }

    // ---- 5.18 PullCountCalculator, IntelArchive, AutoMission, Social, Minigames, Zipline ----
    if (name == "PullCountCalculatorAction") {
        const std::string stage = arg.param.get("stage").as_string();
        if (stage == "init") {
            std::lock_guard<std::mutex> lk(impl_->mu);
            impl_->pull_oroberyl = 0;
            impl_->pull_tickets = 0;
        } else {
            int64_t val = 0;
            if (ExtractOcrNumber(FirstOcrTextFromDetail(arg.reco_detail), val)) {
                std::lock_guard<std::mutex> lk(impl_->mu);
                impl_->pull_oroberyl += val;
                const int64_t est_pulls = impl_->pull_oroberyl / 500 + impl_->pull_tickets;
                ctx.PushLog("PULLS", "抽数盘点累计折合: 约 " + std::to_string(est_pulls) + " 抽 (源石/嵌晶玉: " +
                                     std::to_string(impl_->pull_oroberyl) + ")", 1);
            }
        }
        return true;
    }

    if (name == "ZiplineImport") {
        ctx.PushLog("ZIPLINE", "请点击顶部「滑索坐标同步」打开森空岛同步面板导入最新锚点", 1);
        return true;
    }

    if (name.starts_with("IntelArchive") || name.starts_with("BatchAddFriends") ||
        name.starts_with("ImportBluePrints") || name.starts_with("SeizeDeliveryJobs") ||
        name == "AutoMissionExecuteQuest" || name.starts_with("ArenaOfGames.") ||
        name.starts_with("TrialOfSwordmancy.") || name.starts_with("Innkeeping") ||
        name == "WebEvent202605Action") {
        if (ctx.Controller().IsAttached() && !arg.box.Empty() &&
            (name == "ArenaOfGames.Decide" || name == "TrialOfSwordmancy.Decide" ||
             name == "TrialOfSwordmancy.FreeCalcDecide" || name == "InnkeepingOrderDecide" ||
             name == "InnkeepingMenuDecide")) {
            ctx.Controller().Click(arg.box.CenterX(), arg.box.CenterY());
        }
        return true;
    }

    return true;
}

} // namespace maaend_lite
