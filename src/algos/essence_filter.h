#pragma once

#include "../pak_reader.h"
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace maaend_lite {

struct EssencePolicy {
    bool keep_6star = true;
    bool keep_5star = true;
    bool keep_4star = false;
    bool keep_future_promising = true;
    bool keep_slot3_practical = false;
};

struct EssenceInput {
    std::array<std::string, 3> ocr_skills;
    std::array<int, 3> levels{1, 1, 1};
    bool is_gold_rarity = true;
};

struct EssenceVerdict {
    bool keep_lock = false;
    bool feed_trash = false;
    int matched_rarity = 0;
    std::string matched_weapon_id;
    std::string matched_weapon_cn;
    std::array<std::string, 3> canonical_skills;
    std::string rule_hit;
};

class EssenceFilterEngine {
public:
    bool LoadFromPak(const PakReader& pak);

    std::string NormalizeSkillText(std::string_view raw) const;
    std::string ResolveCanonicalSkill(std::string_view raw, int expected_slot = 0) const;
    EssenceVerdict Evaluate(const EssenceInput& input, const EssencePolicy& policy = {}) const;

    size_t WeaponCount() const noexcept { return weapons_.size(); }
    size_t CanonicalSkillCount() const noexcept { return all_skills_.size(); }

    static size_t CountUtf8Runes(std::string_view s) noexcept;

private:
    struct WeaponDef {
        std::string id;
        std::string name_cn;
        std::string type;
        int rarity = 4;
        std::array<std::string, 3> base_skills;
    };

    std::vector<WeaponDef> weapons_;
    std::vector<std::string> slot_skills_[3];
    std::vector<std::string> all_skills_;
    std::unordered_map<std::string, std::string> aliases_;
    std::vector<std::string> stopwords_;
};

} // namespace maaend_lite
