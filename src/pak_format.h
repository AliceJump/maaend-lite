#pragma once

#include <cstdint>

namespace maaend_lite {

inline constexpr char kPakMagic[4] = {'M', 'E', 'P', 'K'};
inline constexpr uint32_t kPakVersion = 2;
inline constexpr uint32_t kPakSectionCount = 14;

enum PakSectionId : uint32_t {
    kSecStrings     = 0,
    kSecU32List     = 1,
    kSecGroups      = 2,
    kSecTasks       = 3,
    kSecOptions     = 4,
    kSecOptionCases = 5,
    kSecPresets     = 6,
    kSecPresetItems = 7,
    kSecNodes       = 8,
    kSecImages      = 9,
    kSecBlobs       = 10,
    kSecWeapons     = 11,
    kSecSkills      = 12,
    kSecBlobData    = 13,
};

enum class RecoKind : uint16_t {
    DirectHit           = 0,
    TemplateMatch       = 1,
    FeatureMatch        = 2,
    ColorMatch          = 3,
    OCR                 = 4,
    NeuralNetworkDetect = 5,
    And                 = 6,
    Or                  = 7,
    Custom              = 8,
};

enum class ActKind : uint16_t {
    DoNothing    = 0,
    Click        = 1,
    LongPress    = 2,
    Swipe        = 3,
    Key          = 4,
    InputText    = 5,
    StartApp     = 6,
    StopApp      = 7,
    StopTask     = 8,
    Custom       = 9,
    KeyDown      = 10,
    KeyUp        = 11,
    LongPressKey = 12,
    Scroll       = 13,
    TouchDown    = 14,
    TouchMove    = 15,
    TouchUp      = 16,
    Screencap    = 17,
};

enum class OptionKind : uint32_t {
    Select   = 0,
    Switch   = 1,
    Checkbox = 2,
    Input    = 3,
};

struct SectionDesc {
    uint32_t offset;
    uint32_t count;
    uint32_t byte_len;
};
static_assert(sizeof(SectionDesc) == 12);

struct PakHeader {
    char magic[4];
    uint32_t version;
    uint32_t flags;
    uint32_t total_bytes;
    SectionDesc sections[kPakSectionCount];
    uint32_t header_crc32;
    uint32_t payload_crc32;
};
static_assert(sizeof(PakHeader) == 192);

struct PakGroup {
    uint32_t name_s;
    uint32_t label_s;
    uint32_t desc_s;
    uint32_t flags;
};
static_assert(sizeof(PakGroup) == 16);

struct PakTask {
    uint32_t name_s;
    uint32_t label_s;
    uint32_t desc_s;
    uint32_t entry_s;
    uint32_t group_s;
    uint32_t opt_first;
    uint32_t opt_count;
    uint32_t flags;
    uint32_t override_s; // MEPK v2: task-level pipeline_override JSON
};
static_assert(sizeof(PakTask) == 36);

struct PakOption {
    uint32_t name_s;
    uint32_t label_s;
    uint32_t desc_s;
    uint32_t type_kind;
    uint32_t default_val_s;
    uint32_t case_first;
    uint32_t case_count;
    uint32_t flags;
    uint32_t override_s; // MEPK v2: option-level pipeline_override JSON (for input options)
};
static_assert(sizeof(PakOption) == 36);

struct PakOptionCase {
    uint32_t name_s;
    uint32_t label_s;
    uint32_t desc_s;
    uint32_t sub_opt_first;
    uint32_t sub_opt_count;
    uint32_t override_s;
    uint32_t flags; // MEPK v2: bit 0 = input pipeline_type is int
};
static_assert(sizeof(PakOptionCase) == 28);

struct PakPreset {
    uint32_t name_s;
    uint32_t label_s;
    uint32_t desc_s;
    uint32_t item_first;
    uint32_t item_count;
    uint32_t flags;
};
static_assert(sizeof(PakPreset) == 24);

struct PakPresetItem {
    uint32_t task_idx;
    uint32_t enabled;
    uint32_t opt_json_s;
    uint32_t flags;
};
static_assert(sizeof(PakPresetItem) == 16);

struct PakNode {
    uint32_t name_s;
    uint32_t desc_s;
    uint16_t reco_kind;
    uint16_t act_kind;
    int16_t roi[4];
    int16_t target_roi[4];
    float threshold;
    uint32_t pre_delay_ms;
    uint32_t post_delay_ms;
    uint32_t max_hit;
    uint32_t tpl_first;
    uint32_t tpl_count;
    uint32_t next_first;
    uint32_t next_count;
    uint32_t err_first;
    uint32_t err_count;
    uint32_t custom_reco_s;
    uint32_t custom_act_s;
    uint32_t expected_s;
    uint32_t spec_json_s; // MEPK v2: full normalized MaaFramework v5 node JSON spec
};
static_assert(sizeof(PakNode) == 84);

struct PakImageEntry {
    uint32_t path_s;
    uint32_t blob_idx;
    uint16_t width;
    uint16_t height;
    uint16_t orig_width;
    uint16_t orig_height;
    uint32_t format_kind; // 0 = PNG, 1 = Gray8 PNG pyramid, 2 = Zlib Data
    uint32_t flags;
    uint32_t reserved0;
    uint32_t reserved1;
};
static_assert(sizeof(PakImageEntry) == 32);

struct PakBlob {
    uint32_t data_off;
    uint32_t data_len;
    uint32_t uncomp_len;
    uint32_t crc32;
};
static_assert(sizeof(PakBlob) == 16);

struct PakWeapon {
    uint32_t id_s;
    uint32_t name_cn_s;
    uint32_t type_s;
    uint32_t icon_s;
    uint32_t rarity;
    uint32_t skill0_s;
    uint32_t skill1_s;
    uint32_t skill2_s;
};
static_assert(sizeof(PakWeapon) == 32);

struct PakSkillEntry {
    uint32_t pool; // 1..3 = skill pool, 0 = alias (cn_s -> target_or_term_s), 4 = stopword (cn_s)
    uint32_t id;
    uint32_t cn_s;
    uint32_t target_or_term_s;
    uint32_t flags;
};
static_assert(sizeof(PakSkillEntry) == 20);

} // namespace maaend_lite
