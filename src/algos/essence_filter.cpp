#include "essence_filter.h"

#include <algorithm>

namespace maaend_lite {

namespace {

std::string TrimAsciiAndFullwidthSpace(std::string_view sv) {
    size_t b = 0;
    size_t e = sv.size();
    while (b < e) {
        unsigned char c = static_cast<unsigned char>(sv[b]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '+' || c == '-') {
            ++b;
        } else if (b + 3 <= e && sv.substr(b, 3) == "\xE3\x80\x80") {
            b += 3;
        } else {
            break;
        }
    }
    while (e > b) {
        unsigned char c = static_cast<unsigned char>(sv[e - 1]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '+' || c == '-' || (c >= '0' && c <= '9')) {
            --e;
        } else if (e >= b + 3 && sv.substr(e - 3, 3) == "\xE3\x80\x80") {
            e -= 3;
        } else {
            break;
        }
    }
    return std::string(sv.substr(b, e - b));
}

std::string StripWeaponSkillSuffix(std::string_view raw) {
    size_t cut = raw.size();
    const std::string_view delims[] = {
        "\xC2\xB7",     // · (U+00B7)
        "\xE3\x83\xBB", // ・ (U+30FB)
        "\xE2\x80\xA2", // • (U+2022)
        "\xE2\x80\xA7", // ‧ (U+2027)
        "\xE3\x80\x81", // 、 (U+3001)
        ".",
        ":",
        "\xEF\xBC\x9A", // ：
        "[",
        "\xE3\x80\x90", // 【
        "(",
        "\xEF\xBC\x88"  // （
    };
    for (auto d : delims) {
        size_t pos = raw.find(d);
        if (pos != std::string_view::npos && pos < cut) {
            cut = pos;
        }
    }
    return TrimAsciiAndFullwidthSpace(raw.substr(0, cut));
}

bool ContainsSkill(const std::vector<std::string>& vec, const std::string& s) {
    return std::find(vec.begin(), vec.end(), s) != vec.end();
}

bool SameTripleUnordered(const std::array<std::string, 3>& a, const std::array<std::string, 3>& b) {
    std::array<std::string_view, 3> sa{a[0], a[1], a[2]};
    std::array<std::string_view, 3> sb{b[0], b[1], b[2]};
    std::sort(sa.begin(), sa.end());
    std::sort(sb.begin(), sb.end());
    return sa == sb;
}

} // namespace

size_t EssenceFilterEngine::CountUtf8Runes(std::string_view s) noexcept {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) {
            ++count;
        }
    }
    return count;
}

bool EssenceFilterEngine::LoadFromPak(const PakReader& pak) {
    if (!pak.IsOpen()) return false;
    weapons_.clear();
    for (auto& s : slot_skills_) s.clear();
    all_skills_.clear();
    aliases_.clear();
    stopwords_.clear();

    // First pass: load aliases and suffix stopwords
    for (const auto& se : pak.Skills()) {
        std::string k(pak.Str(se.cn_s));
        std::string v(pak.Str(se.target_or_term_s));
        if (se.pool == 0) {
            if (!k.empty() && !v.empty()) aliases_[k] = v;
        } else if (se.pool == 4) {
            if (!k.empty()) stopwords_.push_back(k);
        }
    }

    // Second pass: load canonical slot1..slot3 skill roots
    for (const auto& se : pak.Skills()) {
        if (se.pool >= 1 && se.pool <= 3) {
            std::string base = NormalizeSkillText(pak.Str(se.cn_s));
            if (!base.empty()) {
                auto& bucket = slot_skills_[se.pool - 1];
                if (!ContainsSkill(bucket, base)) bucket.push_back(base);
                if (!ContainsSkill(all_skills_, base)) all_skills_.push_back(base);
            }
        }
    }

    // Third pass: normalize every weapon's 3 skills into the exact same canonical root space
    for (const auto& w : pak.Weapons()) {
        WeaponDef wd;
        wd.id = std::string(pak.Str(w.id_s));
        wd.name_cn = std::string(pak.Str(w.name_cn_s));
        wd.type = std::string(pak.Str(w.type_s));
        wd.rarity = static_cast<int>(w.rarity);
        wd.base_skills[0] = NormalizeSkillText(pak.Str(w.skill0_s));
        wd.base_skills[1] = NormalizeSkillText(pak.Str(w.skill1_s));
        wd.base_skills[2] = NormalizeSkillText(pak.Str(w.skill2_s));
        for (const auto& bs : wd.base_skills) {
            if (!bs.empty() && !ContainsSkill(all_skills_, bs)) {
                all_skills_.push_back(bs);
            }
        }
        weapons_.push_back(std::move(wd));
    }

    return !weapons_.empty() && !all_skills_.empty();
}

std::string EssenceFilterEngine::NormalizeSkillText(std::string_view raw) const {
    std::string cleaned = StripWeaponSkillSuffix(raw);
    if (cleaned.empty()) return {};

    // 1. Apply CN aliases before stopword stripping ("源石技艺提升" -> "源石技艺强度提升", "进发" -> "迸发")
    auto it = aliases_.find(cleaned);
    if (it != aliases_.end()) {
        cleaned = it->second;
    } else {
        for (const auto& [ak, av] : aliases_) {
            size_t pos = cleaned.find(ak);
            if (pos != std::string::npos) {
                cleaned = cleaned.substr(0, pos) + av + cleaned.substr(pos + ak.size());
                break;
            }
        }
    }

    // 2. Iteratively strip trailing suffixStopwords ("提升", "效率", "伤害", etc.) down to canonical root
    bool changed = true;
    while (changed) {
        changed = false;
        if (!all_skills_.empty() && ContainsSkill(all_skills_, cleaned)) {
            break;
        }
        for (const auto& sw : stopwords_) {
            if (cleaned.size() > sw.size() && cleaned.ends_with(sw)) {
                cleaned.resize(cleaned.size() - sw.size());
                cleaned = TrimAsciiAndFullwidthSpace(cleaned);
                changed = true;
                break;
            }
        }
    }
    return cleaned;
}

std::string EssenceFilterEngine::ResolveCanonicalSkill(std::string_view raw, int expected_slot) const {
    std::string norm = NormalizeSkillText(raw);
    if (norm.empty()) return {};

    if (expected_slot >= 1 && expected_slot <= 3) {
        const auto& pool = slot_skills_[expected_slot - 1];
        if (ContainsSkill(pool, norm)) return norm;
    }
    if (ContainsSkill(all_skills_, norm)) return norm;

    // Handle OCR dropping the tiny middle dot '·' between skill root and suffix (e.g. "压制多层斩断" -> "压制")
    auto try_longest_root_prefix = [&](const std::vector<std::string>& candidates) -> std::string {
        std::string best;
        for (const auto& cand : candidates) {
            if (!cand.empty() && norm.starts_with(cand) && cand.size() > best.size()) {
                best = cand;
            }
        }
        return best;
    };
    if (expected_slot >= 1 && expected_slot <= 3) {
        std::string slot_root = try_longest_root_prefix(slot_skills_[expected_slot - 1]);
        if (!slot_root.empty()) return slot_root;
    }
    {
        std::string global_root = try_longest_root_prefix(all_skills_);
        if (!global_root.empty()) return global_root;
    }

    if (CountUtf8Runes(norm) >= 4) {
        auto try_prefix = [&](const std::vector<std::string>& candidates) -> std::string {
            std::string matched;
            int hits = 0;
            for (const auto& cand : candidates) {
                if (cand.starts_with(norm)) {
                    matched = cand;
                    ++hits;
                }
            }
            return (hits == 1) ? matched : std::string{};
        };

        if (expected_slot >= 1 && expected_slot <= 3) {
            std::string slot_hit = try_prefix(slot_skills_[expected_slot - 1]);
            if (!slot_hit.empty()) return slot_hit;
        }
        std::string global_hit = try_prefix(all_skills_);
        if (!global_hit.empty()) return global_hit;
    }

    return norm;
}

EssenceVerdict EssenceFilterEngine::Evaluate(const EssenceInput& input, const EssencePolicy& policy) const {
    EssenceVerdict v{};
    for (int i = 0; i < 3; ++i) {
        v.canonical_skills[i] = ResolveCanonicalSkill(input.ocr_skills[i], i + 1);
    }

    const WeaponDef* best_wpn = nullptr;
    for (const auto& w : weapons_) {
        if (w.base_skills[0].empty() || w.base_skills[1].empty() || w.base_skills[2].empty()) continue;
        if (SameTripleUnordered(v.canonical_skills, w.base_skills)) {
            if (!best_wpn || w.rarity > best_wpn->rarity) {
                best_wpn = &w;
            }
        }
    }

    if (best_wpn) {
        v.matched_rarity = best_wpn->rarity;
        v.matched_weapon_id = best_wpn->id;
        v.matched_weapon_cn = best_wpn->name_cn;
        if ((best_wpn->rarity == 6 && policy.keep_6star) ||
            (best_wpn->rarity == 5 && policy.keep_5star) ||
            (best_wpn->rarity == 4 && policy.keep_4star)) {
            v.keep_lock = true;
            v.rule_hit = std::to_string(best_wpn->rarity) + "★专武毕业匹配 (" + best_wpn->name_cn + ")";
            return v;
        }
    }

    if (policy.keep_future_promising && input.is_gold_rarity &&
        !v.canonical_skills[0].empty() && !v.canonical_skills[1].empty() && !v.canonical_skills[2].empty()) {
        const bool strong_s2 = (v.canonical_skills[1].find("攻击") != std::string::npos ||
                                v.canonical_skills[1].find("暴击") != std::string::npos ||
                                v.canonical_skills[1].find("法术") != std::string::npos ||
                                v.canonical_skills[1].find("源石") != std::string::npos);
        const bool valid_s3 = ContainsSkill(slot_skills_[2], v.canonical_skills[2]);
        if (strong_s2 && valid_s3 && (input.levels[0] + input.levels[1] + input.levels[2] >= 5)) {
            v.keep_lock = true;
            v.rule_hit = "未来可期高潜坯子";
            return v;
        }
    }

    if (policy.keep_slot3_practical && input.levels[2] >= 3 && ContainsSkill(slot_skills_[2], v.canonical_skills[2])) {
        v.keep_lock = true;
        v.rule_hit = "三号位满级实用词条";
        return v;
    }

    v.feed_trash = true;
    v.rule_hit = best_wpn ? ("命中低星武器 (" + best_wpn->name_cn + ") · 按策略设为狗粮") : "无匹配毕业武器 · 设为狗粮";
    return v;
}

} // namespace maaend_lite
