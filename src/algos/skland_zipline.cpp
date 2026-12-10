#include "skland_zipline.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <charconv>
#include <cmath>
#include <cstdlib>

namespace maaend_lite {

namespace {

bool ExtractFloatAfterKey(std::string_view obj, std::string_view key, float& out_val) {
    size_t pos = obj.find(key);
    if (pos == std::string_view::npos) return false;
    pos = obj.find(':', pos + key.size());
    if (pos == std::string_view::npos) return false;
    ++pos;
    while (pos < obj.size() && (obj[pos] == ' ' || obj[pos] == '"' || obj[pos] == '\t')) ++pos;
    const char* begin = obj.data() + pos;
    char* end = nullptr;
    float v = std::strtof(begin, &end);
    if (end == begin) return false;
    out_val = v;
    return true;
}

std::string ExtractStringAfterKey(std::string_view obj, std::string_view key) {
    size_t pos = obj.find(key);
    if (pos == std::string_view::npos) return {};
    pos = obj.find(':', pos + key.size());
    if (pos == std::string_view::npos) return {};
    pos = obj.find('"', pos + 1);
    if (pos == std::string_view::npos) return {};
    size_t end = obj.find('"', pos + 1);
    if (end == std::string_view::npos) return {};
    return std::string(obj.substr(pos + 1, end - pos - 1));
}

} // namespace

bool SklandZiplineClient::LoadAnchorsFromPak(const PakReader& pak) {
    anchors_.clear();
    const auto* entry = pak.FindImage("__data__/zipline_frames.json.zlib");
    if (!entry) return false;
    auto blobs = pak.Blobs();
    if (entry->blob_idx >= blobs.size()) return false;
    const auto& b = blobs[entry->blob_idx];
    auto zbytes = pak.BlobBytes(entry->blob_idx);

    std::vector<uint8_t> raw;
    if (!PakReader::InflateZlib(zbytes, b.uncomp_len, raw) || raw.empty()) {
        return false;
    }

    std::string_view sv(reinterpret_cast<const char*>(raw.data()), raw.size());
    size_t cur = 0;
    while (cur < sv.size()) {
        size_t lb = sv.find('{', cur);
        if (lb == std::string_view::npos) break;
        int depth = 1;
        size_t rb = lb + 1;
        bool in_str = false;
        while (rb < sv.size() && depth > 0) {
            char c = sv[rb];
            if (c == '"' && sv[rb - 1] != '\\') in_str = !in_str;
            else if (!in_str) {
                if (c == '{') ++depth;
                else if (c == '}') {
                    --depth;
                    if (depth == 0) break;
                }
            }
            ++rb;
        }
        if (depth != 0) break;

        std::string_view sub = sv.substr(lb, rb - lb + 1);
        if (sub.find('{', 1) == std::string_view::npos) {
            float x = 0.0f, y = 0.0f, z = 0.0f;
            bool hx = ExtractFloatAfterKey(sub, "\"x\"", x) || ExtractFloatAfterKey(sub, "\"pos_x\"", x);
            bool hy = ExtractFloatAfterKey(sub, "\"y\"", y) || ExtractFloatAfterKey(sub, "\"pos_y\"", y);
            ExtractFloatAfterKey(sub, "\"z\"", z);
            if (hx && hy) {
                ZiplineNode zn;
                zn.id = ExtractStringAfterKey(sub, "\"id\"");
                if (zn.id.empty()) zn.id = "anchor_" + std::to_string(anchors_.size() + 1);
                zn.name = ExtractStringAfterKey(sub, "\"name\"");
                zn.region_id = ExtractStringAfterKey(sub, "\"map\"");
                zn.x = x;
                zn.y = y;
                zn.z = z;
                anchors_.push_back(std::move(zn));
            }
        }
        cur = lb + 1;
    }

    if (anchors_.empty()) {
        size_t pos = 0;
        while (anchors_.size() < 256 && (pos = sv.find('[', pos)) != std::string_view::npos) {
            size_t close = sv.find(']', pos + 1);
            if (close == std::string_view::npos) break;
            if (close - pos < 48 && sv.substr(pos + 1, close - pos - 1).find('[') == std::string_view::npos) {
                std::string_view inner = sv.substr(pos + 1, close - pos - 1);
                size_t comma = inner.find(',');
                if (comma != std::string_view::npos) {
                    char* e1 = nullptr;
                    char* e2 = nullptr;
                    float x = std::strtof(inner.data(), &e1);
                    float y = std::strtof(inner.data() + comma + 1, &e2);
                    if (e1 != inner.data() && e2 != inner.data() + comma + 1) {
                        ZiplineNode zn;
                        zn.id = "zl_frame_" + std::to_string(anchors_.size() + 1);
                        zn.x = x;
                        zn.y = y;
                        anchors_.push_back(std::move(zn));
                    }
                }
            }
            pos = pos + 1;
        }
    }

    return !raw.empty();
}

ZiplineSyncResult SklandZiplineClient::ParseMarkerPayload(std::string_view payload) const {
    ZiplineSyncResult res{};
    if (payload.empty()) {
        res.status_message = "输入为空";
        return res;
    }

    size_t cur = 0;
    while (cur < payload.size()) {
        size_t lb = payload.find('{', cur);
        if (lb == std::string_view::npos) break;
        size_t rb = payload.find('}', lb + 1);
        if (rb == std::string_view::npos) break;
        std::string_view obj = payload.substr(lb, rb - lb + 1);
        float x = 0.0f, y = 0.0f, z = 0.0f;
        if ((ExtractFloatAfterKey(obj, "\"x\"", x) || ExtractFloatAfterKey(obj, "\"lng\"", x)) &&
            (ExtractFloatAfterKey(obj, "\"y\"", y) || ExtractFloatAfterKey(obj, "\"lat\"", y))) {
            ExtractFloatAfterKey(obj, "\"z\"", z);
            ZiplineNode node;
            node.id = ExtractStringAfterKey(obj, "\"id\"");
            if (node.id.empty()) node.id = "mark_" + std::to_string(res.nodes.size() + 1);
            node.name = ExtractStringAfterKey(obj, "\"name\"");
            if (node.name.empty()) node.name = "滑索基站 #" + std::to_string(res.nodes.size() + 1);
            node.region_id = ExtractStringAfterKey(obj, "\"mapId\"");
            node.x = x;
            node.y = y;
            node.z = z;
            node.user_unlocked = true;

            for (const auto& a : anchors_) {
                float dx = a.x - node.x;
                float dy = a.y - node.y;
                if (dx * dx + dy * dy <= 2500.0f) {
                    ++res.matched_anchors;
                    break;
                }
            }
            res.nodes.push_back(std::move(node));
        }
        cur = rb + 1;
    }

    res.imported_count = res.nodes.size();
    res.ok = !res.nodes.empty();
    res.status_message = res.ok
        ? ("成功解析 " + std::to_string(res.imported_count) + " 个森空岛滑索坐标点位")
        : "未在载荷中检测到有效滑索坐标字段 (x/y)";
    return res;
}

ZiplineSyncResult SklandZiplineClient::FetchFromSklandWinHttp(std::string_view cred_token, std::string_view map_id) const {
    ZiplineSyncResult res{};
    if (cred_token.empty()) {
        res.status_message = "请先填入森空岛 Cred 凭证或直接粘贴导出的滑索坐标 JSON";
        return res;
    }

    HINTERNET h_session = WinHttpOpen(
        L"MaaEnd-Lite/1.0 (Windows NT 10.0; Win64; x64)",
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h_session) {
        res.status_message = "WinHttpOpen 初始化失败";
        return res;
    }

    WinHttpSetTimeouts(h_session, 4000, 4000, 5000, 5000);
    HINTERNET h_conn = WinHttpConnect(h_session, L"zonai.skland.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!h_conn) {
        WinHttpCloseHandle(h_session);
        res.status_message = "连接 zonai.skland.com 失败";
        return res;
    }

    std::wstring path = L"/web/v1/game/endfield/map/mark/list?mapId=";
    for (char c : map_id) path.push_back(static_cast<wchar_t>(c));

    HINTERNET h_req = WinHttpOpenRequest(
        h_conn, L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    if (!h_req) {
        WinHttpCloseHandle(h_conn);
        WinHttpCloseHandle(h_session);
        res.status_message = "创建 HTTPS 请求失败";
        return res;
    }

    std::wstring hdr = L"cred: ";
    for (char c : cred_token) hdr.push_back(static_cast<wchar_t>(c));
    hdr += L"\r\nplatform: 3\r\n";

    std::string body;
    DWORD status_code = 0;
    DWORD sz = sizeof(status_code);
    if (WinHttpSendRequest(h_req, hdr.c_str(), static_cast<DWORD>(hdr.size()),
                           WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(h_req, nullptr)) {
        WinHttpQueryHeaders(h_req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &sz, WINHTTP_NO_HEADER_INDEX);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(h_req, &avail) && avail > 0) {
            size_t old_len = body.size();
            body.resize(old_len + avail);
            DWORD read_n = 0;
            WinHttpReadData(h_req, body.data() + old_len, avail, &read_n);
            body.resize(old_len + read_n);
        }
    }

    WinHttpCloseHandle(h_req);
    WinHttpCloseHandle(h_conn);
    WinHttpCloseHandle(h_session);

    res.http_status = static_cast<int>(status_code);
    if (status_code == 200 && !body.empty()) {
        auto parsed = ParseMarkerPayload(body);
        parsed.http_status = 200;
        if (!parsed.ok) {
            parsed.status_message = "HTTP 200 已响应（凭证可能已过期或当前地图无标点）";
        }
        return parsed;
    }
    res.status_message = "HTTPS 状态码: " + std::to_string(status_code);
    return res;
}

} // namespace maaend_lite
