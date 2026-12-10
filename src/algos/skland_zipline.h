#pragma once

#include "../pak_reader.h"
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace maaend_lite {

struct ZiplineNode {
    std::string id;
    std::string name;
    std::string region_id;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    bool user_unlocked = false;
};

struct ZiplineFrameCalib {
    std::string zone_name;
    std::string map_id;
    std::array<float, 6> plane{1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f};
    float height_scale = 1.0f;
    float height_offset = 0.0f;
};

struct ZiplineSyncResult {
    bool ok = false;
    int http_status = 0;
    size_t imported_count = 0;
    size_t matched_anchors = 0;
    std::string status_message;
    std::vector<ZiplineNode> nodes;
};

class SklandZiplineClient {
public:
    bool LoadAnchorsFromPak(const PakReader& pak);

    size_t AnchorCount() const noexcept { return anchors_.size(); }
    const std::vector<ZiplineNode>& Anchors() const noexcept { return anchors_; }
    const std::vector<ZiplineFrameCalib>& Frames() const noexcept { return frames_; }

    ZiplineSyncResult ParseMarkerPayload(std::string_view payload) const;
    ZiplineSyncResult FetchFromSklandWinHttp(std::string_view cred_token, std::string_view map_id = "map01") const;

private:
    std::vector<ZiplineNode> anchors_;
    std::vector<ZiplineFrameCalib> frames_;
    std::unordered_set<std::string> zipline_template_ids_;
};

} // namespace maaend_lite
