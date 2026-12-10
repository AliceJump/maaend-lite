#include "skland_zipline.h"
#include "../json_val.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <cmath>
#include <cstdlib>

namespace maaend_lite {

namespace {

const JsonVal* FindParamInNodeSpec(const JsonVal& spec, std::string_view key) {
    if (const JsonVal* top = spec.find(key)) return top;
    if (const JsonVal* r = spec.find("recognition"); r && r->is_object()) {
        if (const JsonVal* p = r->find("param"); p && p->is_object()) {
            if (const JsonVal* sub = p->find(key)) return sub;
        }
    }
    return nullptr;
}

} // namespace

bool SklandZiplineClient::LoadAnchorsFromPak(const PakReader& pak) {
    anchors_.clear();
    frames_.clear();
    zipline_template_ids_.clear();

    std::string raw_json;
    if (!pak.ReadDataText("MapNavigator/zipline_frames.json", raw_json) &&
        !pak.ReadDataText("zipline_frames.json", raw_json)) {
        return false;
    }

    JsonVal root;
    if (!JsonVal::parse(raw_json, root) || !root.is_object()) {
        return false;
    }

    // 1. Parse zipline tower template IDs ("滑索架", "长距滑索架")
    if (const JsonVal* types = root.find("types"); types && types->is_array()) {
        for (const auto& t : types->as_array()) {
            if (!t.is_object()) continue;
            std::string tid = t.get("template_id").as_string();
            if (!tid.empty()) zipline_template_ids_.insert(std::move(tid));
        }
    }

    // 2. Parse affine calibration frames (Skland world sx/sz -> navmesh base pixel nav_x/nav_y)
    if (const JsonVal* fr_arr = root.find("frames"); fr_arr && fr_arr->is_array()) {
        for (const auto& f : fr_arr->as_array()) {
            if (!f.is_object()) continue;
            const JsonVal* pl = f.find("plane");
            if (!pl || !pl->is_array() || pl->size() != 6) continue;

            ZiplineFrameCalib cal{};
            cal.zone_name = f.get("zone_name").as_string();
            cal.map_id = f.get("map_id").as_string();
            bool valid_nums = true;
            for (size_t i = 0; i < 6; ++i) {
                if (!pl->as_array()[i].is_number()) { valid_nums = false; break; }
                cal.plane[i] = static_cast<float>(pl->as_array()[i].as_number());
            }
            if (!valid_nums || cal.zone_name.empty()) continue;
            cal.height_scale = static_cast<float>(f.get("height_scale").as_number(1.0));
            cal.height_offset = static_cast<float>(f.get("height_offset").as_number(0.0));
            frames_.push_back(std::move(cal));
        }
    }

    // 3. Extract real world map & zipline navigation anchors from compiled MapFind nodes in pak
    for (const auto& nd : pak.Nodes()) {
        if (pak.Str(nd.custom_reco_s) != "MapFind") continue;
        JsonVal spec;
        if (!JsonVal::parse(pak.Str(nd.spec_json_s), spec) || !spec.is_object()) continue;
        const JsonVal* cp = FindParamInNodeSpec(spec, "custom_recognition_param");
        if (!cp || !cp->is_object()) continue;

        const std::string zone = cp->get("zone").as_string();
        if (zone.empty()) continue;
        const std::string nname(pak.Str(nd.name_s));

        auto push_anchor = [&](double ax, double ay, const std::string& suffix) {
            for (const auto& ex : anchors_) {
                if (ex.region_id == zone &&
                    std::abs(ex.x - static_cast<float>(ax)) < 1.0f &&
                    std::abs(ex.y - static_cast<float>(ay)) < 1.0f) {
                    return;
                }
            }
            ZiplineNode zn{};
            zn.id = suffix.empty() ? nname : (nname + "_" + suffix);
            zn.name = nname;
            zn.region_id = zone;
            zn.x = static_cast<float>(ax);
            zn.y = static_cast<float>(ay);
            zn.z = 0.0f;
            anchors_.push_back(std::move(zn));
        };

        if (const JsonVal* at = cp->find("at"); at && at->is_array() && at->size() == 2) {
            push_anchor(at->as_array()[0].as_number(), at->as_array()[1].as_number(), "");
        } else if (const JsonVal* cands = cp->find("candidates"); cands && cands->is_array()) {
            for (size_t i = 0; i < cands->size(); ++i) {
                const JsonVal* cat = cands->as_array()[i].find("at");
                if (cat && cat->is_array() && cat->size() == 2) {
                    push_anchor(cat->as_array()[0].as_number(), cat->as_array()[1].as_number(), std::to_string(i));
                }
            }
        }
        if (anchors_.size() >= 256) break;
    }

    return !frames_.empty() && !anchors_.empty();
}

ZiplineSyncResult SklandZiplineClient::ParseMarkerPayload(std::string_view payload) const {
    ZiplineSyncResult res{};
    if (payload.empty()) {
        res.status_message = "输入为空";
        return res;
    }

    JsonVal parsed;
    if (!JsonVal::parse(payload, parsed)) {
        res.status_message = "JSON 解析失败，请粘贴合法的森空岛滑索坐标 JSON";
        return res;
    }

    auto collect_markers = [&](auto& self, const JsonVal& v) -> void {
        if (v.is_array()) {
            for (const auto& item : v.as_array()) self(self, item);
            return;
        }
        if (!v.is_object()) return;

        // Check if this object is a marker entry (supports both Skland saveMarks {templateId, pos:{x,y,z}} and flat {x,y,z})
        std::string tpl_id = v.get("templateId").as_string();
        if (tpl_id.empty()) tpl_id = v.get("template_id").as_string();

        bool has_coords = false;
        bool is_skland_world_pos = false;
        float x = 0.0f, y = 0.0f, z = 0.0f;

        if (const JsonVal* pos = v.find("pos"); pos && pos->is_object()) {
            if (pos->contains("x") && (pos->contains("z") || pos->contains("y"))) {
                x = static_cast<float>(pos->get("x").as_number());
                y = static_cast<float>(pos->get("y").as_number());
                z = static_cast<float>(pos->get("z").as_number());
                has_coords = true;
                is_skland_world_pos = true;
            }
        } else if ((v.contains("x") || v.contains("lng")) && (v.contains("y") || v.contains("lat"))) {
            x = static_cast<float>(v.contains("x") ? v.get("x").as_number() : v.get("lng").as_number());
            y = static_cast<float>(v.contains("y") ? v.get("y").as_number() : v.get("lat").as_number());
            z = static_cast<float>(v.get("z").as_number(0.0));
            has_coords = true;
        }

        if (has_coords) {
            if (!tpl_id.empty() && !zipline_template_ids_.empty() && !zipline_template_ids_.contains(tpl_id)) {
                return; // Skip non-zipline structures when templateId is specified
            }

            ZiplineNode node{};
            node.id = v.get("id").as_string();
            if (node.id.empty()) node.id = "mark_" + std::to_string(res.nodes.size() + 1);
            node.name = v.get("name").as_string();
            if (node.name.empty()) {
                node.name = (tpl_id == "0f45150a59b97bd0de9a4eed7a0fbf23")
                    ? ("长距滑索架 #" + std::to_string(res.nodes.size() + 1))
                    : ("滑索基站 #" + std::to_string(res.nodes.size() + 1));
            }
            node.region_id = v.get("mapId").as_string();
            if (node.region_id.empty()) node.region_id = v.get("map_id").as_string();
            if (node.region_id.empty()) node.region_id = "map01";
            node.x = x;
            node.y = y;
            node.z = z;
            node.user_unlocked = true;

            float nav_x = x;
            float nav_y = y;
            if (is_skland_world_pos && !frames_.empty()) {
                const ZiplineFrameCalib* cal = &frames_.front();
                for (const auto& fc : frames_) {
                    if (!fc.map_id.empty() && fc.map_id == node.region_id) {
                        cal = &fc;
                        break;
                    }
                }
                nav_x = cal->plane[0] * x + cal->plane[1] * z + cal->plane[2];
                nav_y = cal->plane[3] * x + cal->plane[4] * z + cal->plane[5];
            }

            for (const auto& a : anchors_) {
                const float dx = a.x - nav_x;
                const float dy = a.y - nav_y;
                if (dx * dx + dy * dy <= 3600.0f) {
                    ++res.matched_anchors;
                    break;
                }
            }
            res.nodes.push_back(std::move(node));
            return;
        }

        for (const auto& [_, child] : v.as_object()) {
            if (child.is_object() || child.is_array()) {
                self(self, child);
            }
        }
    };

    collect_markers(collect_markers, parsed);

    res.imported_count = res.nodes.size();
    res.ok = !res.nodes.empty();
    res.status_message = res.ok
        ? ("成功解析 " + std::to_string(res.imported_count) + " 个森空岛滑索坐标点位")
        : "未在载荷中检测到有效滑索坐标字段 (pos / x / y)";
    return res;
}

ZiplineSyncResult SklandZiplineClient::FetchFromSklandWinHttp(std::string_view cred_token, std::string_view map_id) const {
    ZiplineSyncResult res{};
    if (cred_token.empty()) {
        res.status_message = "请先填入森空岛 Cred 凭证或直接粘贴导出的滑索坐标 JSON";
        return res;
    }

    HINTERNET h_session = WinHttpOpen(
        L"MaaEnd-Lite/2.0 (Windows NT 10.0; Win64; x64)",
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
