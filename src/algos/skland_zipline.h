#pragma once

#include "../pak_reader.h"
#include <cstdint>
#include <string>
#include <string_view>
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

    ZiplineSyncResult ParseMarkerPayload(std::string_view payload) const;
    ZiplineSyncResult FetchFromSklandWinHttp(std::string_view cred_token, std::string_view map_id = "1") const;

private:
    std::vector<ZiplineNode> anchors_;
};

} // namespace maaend_lite
