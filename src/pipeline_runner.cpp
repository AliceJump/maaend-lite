#include "pipeline_runner.h"
#include "custom_agents.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <regex>

namespace maaend_lite {

namespace {

std::string NowTimeStr() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%02u:%02u:%02u", st.wHour, st.wMinute, st.wSecond);
    return std::string(buf);
}

bool IsSwitchOn(std::string_view v) noexcept {
    return v == "Yes" || v == "yes" || v == "true" || v == "True" || v == "1";
}

std::vector<std::string> SplitCsv(std::string_view sv) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < sv.size()) {
        size_t comma = sv.find(',', pos);
        std::string_view tok = (comma == std::string_view::npos) ? sv.substr(pos) : sv.substr(pos, comma - pos);
        while (!tok.empty() && tok.front() == ' ') tok.remove_prefix(1);
        while (!tok.empty() && tok.back() == ' ') tok.remove_suffix(1);
        if (!tok.empty()) out.emplace_back(tok);
        if (comma == std::string_view::npos) break;
        pos = comma + 1;
    }
    return out;
}

std::string LookupMultiInputVal(std::string_view encoded, std::string_view key, std::string_view fallback) {
    size_t pos = 0;
    while (pos < encoded.size()) {
        size_t semi = encoded.find(';', pos);
        std::string_view pair = (semi == std::string_view::npos) ? encoded.substr(pos) : encoded.substr(pos, semi - pos);
        size_t eq = pair.find('=');
        if (eq != std::string_view::npos && pair.substr(0, eq) == key) {
            return std::string(pair.substr(eq + 1));
        }
        if (semi == std::string_view::npos) break;
        pos = semi + 1;
    }
    return std::string(fallback);
}

// Extracts unified recognition type and flattened param lookup helper (supports both v5 flat and v1 nested formats).
std::string GetRecoType(const JsonVal& spec) {
    const JsonVal* r = spec.find("recognition");
    if (!r) return "DirectHit";
    if (r->is_string()) return r->as_string();
    if (r->is_object()) {
        const JsonVal* t = r->find("type");
        if (t && t->is_string()) return t->as_string();
    }
    return "DirectHit";
}

const JsonVal* FindRecoParam(const JsonVal& spec, std::string_view key) {
    // Check top-level flat override first, then recognition.param
    if (const JsonVal* top = spec.find(key)) return top;
    if (const JsonVal* r = spec.find("recognition"); r && r->is_object()) {
        if (const JsonVal* p = r->find("param"); p && p->is_object()) {
            if (const JsonVal* sub = p->find(key)) return sub;
        }
    }
    return nullptr;
}

std::string GetActionType(const JsonVal& spec) {
    const JsonVal* a = spec.find("action");
    if (!a) return "DoNothing";
    if (a->is_string()) return a->as_string();
    if (a->is_object()) {
        const JsonVal* t = a->find("type");
        if (t && t->is_string()) return t->as_string();
    }
    return "DoNothing";
}

const JsonVal* FindActionParam(const JsonVal& spec, std::string_view key) {
    if (const JsonVal* top = spec.find(key)) return top;
    if (const JsonVal* a = spec.find("action"); a && a->is_object()) {
        if (const JsonVal* p = a->find("param"); p && p->is_object()) {
            if (const JsonVal* sub = p->find(key)) return sub;
        }
    }
    return nullptr;
}

bool ParseRect4(const JsonVal* v, RectI& out) {
    if (!v || !v->is_array()) return false;
    const auto& arr = v->as_array();
    if (arr.size() == 4) {
        out.x = static_cast<int>(arr[0].as_int());
        out.y = static_cast<int>(arr[1].as_int());
        out.w = static_cast<int>(arr[2].as_int());
        out.h = static_cast<int>(arr[3].as_int());
        return true;
    }
    if (arr.size() == 2) {
        out.x = static_cast<int>(arr[0].as_int());
        out.y = static_cast<int>(arr[1].as_int());
        out.w = 1;
        out.h = 1;
        return true;
    }
    return false;
}

void ApplyRectOffset(RectI& r, const JsonVal* off_v) {
    if (!off_v || !off_v->is_array()) return;
    const auto& a = off_v->as_array();
    if (a.size() >= 2) {
        r.x += static_cast<int>(a[0].as_int());
        r.y += static_cast<int>(a[1].as_int());
    }
    if (a.size() >= 4) {
        r.w = std::max(1, r.w + static_cast<int>(a[2].as_int()));
        r.h = std::max(1, r.h + static_cast<int>(a[3].as_int()));
    }
}

std::vector<std::string> ParseStringList(const JsonVal* v) {
    std::vector<std::string> out;
    if (!v) return out;
    if (v->is_string()) {
        out.push_back(v->as_string());
    } else if (v->is_number()) {
        out.push_back(v->to_display_string());
    } else if (v->is_array()) {
        for (const auto& it : v->as_array()) {
            if (it.is_string()) {
                out.push_back(it.as_string());
            } else if (it.is_number()) {
                out.push_back(it.to_display_string());
            } else if (it.is_object()) {
                const auto* nm = it.find("name");
                if (nm && nm->is_string()) {
                    std::string s;
                    if (it.get("jump_back").as_bool(false)) s += "[JumpBack]";
                    if (it.get("anchor").as_bool(false)) s += "[Anchor]";
                    s += nm->as_string();
                    out.push_back(std::move(s));
                }
            }
        }
    }
    return out;
}

struct NextTransition {
    std::string resolved_node;
    bool jump_back = false;
};

bool RegexOrSubstringMatch(const std::string& text, const std::string& pattern) {
    if (pattern.empty()) return true;
    try {
        std::regex re(pattern, std::regex_constants::ECMAScript | std::regex_constants::icase);
        if (std::regex_search(text, re)) return true;
    } catch (...) {
        // Fallback to direct substring match if pattern uses PCRE-only syntax
    }
    return text.find(pattern) != std::string::npos;
}

std::string ApplyOcrReplacements(std::string text, const JsonVal* rep_v) {
    if (!rep_v || !rep_v->is_array()) return text;
    for (const auto& pair_v : rep_v->as_array()) {
        if (!pair_v.is_array() || pair_v.size() < 2) continue;
        const std::string& from_pat = pair_v.as_array()[0].as_string();
        const std::string& to_str = pair_v.as_array()[1].as_string();
        if (from_pat.empty()) continue;
        try {
            std::regex re(from_pat);
            text = std::regex_replace(text, re, to_str);
            continue;
        } catch (...) {
        }
        size_t pos = 0;
        while ((pos = text.find(from_pat, pos)) != std::string::npos) {
            text.replace(pos, from_pat.size(), to_str);
            pos += to_str.size();
        }
    }
    return text;
}

} // namespace

struct PipelineRunner::TaskSession final : public PipelineContext {
    PipelineRunner& owner;
    uint64_t task_id = 0;
    bool dry_run = false;
    bool task_stop_flag = false;
    uint32_t executed_nodes = 0;

    std::unordered_map<std::string, JsonVal> node_overrides;
    std::unordered_map<std::string, std::string> anchors;
    std::unordered_map<std::string, uint32_t> hit_counts;
    std::unordered_map<std::string, RecoResultDetail> last_reco;

    int def_rate_limit_ms = 1000;
    int def_timeout_ms = 20000;
    int def_pre_delay_ms = 200;
    int def_post_delay_ms = 200;

    explicit TaskSession(PipelineRunner& r, uint64_t tid, bool dry)
        : owner(r), task_id(tid), dry_run(dry) {
        std::string def_json;
        if (owner.pak_.ReadDataText("default_pipeline.json", def_json)) {
            JsonVal dv = JsonVal::parse_or_null(def_json);
            const JsonVal* d = dv.find("Default");
            const JsonVal& cfg = (d && d->is_object()) ? *d : dv;
            if (cfg.is_object()) {
                def_rate_limit_ms = static_cast<int>(cfg.get("rate_limit").as_int(1000));
                def_timeout_ms = static_cast<int>(cfg.get("timeout").as_int(20000));
                def_pre_delay_ms = static_cast<int>(cfg.get("pre_delay").as_int(200));
                def_post_delay_ms = static_cast<int>(cfg.get("post_delay").as_int(200));
            }
        }
        {
            std::lock_guard<std::mutex> lk(owner.mu_);
            node_overrides = owner.resource_overrides_;
        }
    }

    const PakReader& Pak() const noexcept override { return owner.pak_; }
    Win32Controller& Controller() noexcept override { return owner.ctrl_; }
    const EssenceFilterEngine& EssenceEngine() const noexcept override { return owner.ef_; }
    const SklandZiplineClient& ZiplineClient() const noexcept override { return owner.zipline_; }
    uint64_t ActiveTaskId() const noexcept override { return task_id; }

    bool IsStopping() const noexcept override {
        return task_stop_flag || owner.stop_requested_.load(std::memory_order_relaxed) ||
               (!owner.fast_test_mode_ && Win32Controller::IsEmergencyStopPressed());
    }

    bool IsFastTestMode() const noexcept override {
        return owner.fast_test_mode_;
    }

    void SleepRespectingMode(int ms) {
        if (ms <= 0 || owner.fast_test_mode_ || dry_run) return;
        int elapsed = 0;
        while (elapsed < ms && !IsStopping()) {
            const int chunk = std::min(50, ms - elapsed);
            Sleep(static_cast<DWORD>(chunk));
            elapsed += chunk;
        }
    }

    bool CaptureFrame(ImageBuffer& out_frame) override {
        if (owner.synthetic_provider_) {
            return owner.synthetic_provider_(out_frame);
        }
        if (dry_run) return false;
        return owner.ctrl_.Capture720p(out_frame);
    }

    const ImageBuffer* GetTemplateByPath(std::string_view rel_path) override {
        return owner.GetDecodedTemplateByPath(rel_path);
    }

    JsonVal GetNodeSpec(std::string_view node_name) const override {
        JsonVal base = JsonVal::object();
        if (const PakNode* pn = owner.pak_.FindNode(node_name)) {
            std::string_view js = owner.pak_.Str(pn->spec_json_s);
            if (!js.empty()) {
                JsonVal parsed;
                if (JsonVal::parse(js, parsed) && parsed.is_object()) {
                    base = std::move(parsed);
                }
            }
        }
        auto it = node_overrides.find(std::string(node_name));
        if (it != node_overrides.end()) {
            base.merge_from(it->second);
        }
        return base;
    }

    bool OverridePipeline(const JsonVal& patch, bool resource_global) override {
        if (!patch.is_object()) return false;
        for (const auto& [node_name, node_patch] : patch.as_object()) {
            if (!node_patch.is_object()) continue;
            auto it = node_overrides.find(node_name);
            if (it == node_overrides.end()) {
                node_overrides.emplace(node_name, node_patch);
            } else {
                it->second.merge_from(node_patch);
            }
            if (resource_global) {
                std::lock_guard<std::mutex> lk(owner.mu_);
                auto git = owner.resource_overrides_.find(node_name);
                if (git == owner.resource_overrides_.end()) {
                    owner.resource_overrides_.emplace(node_name, node_patch);
                } else {
                    git->second.merge_from(node_patch);
                }
            }
        }
        return true;
    }

    bool OverrideNext(std::string_view node_name, const std::vector<std::string>& next_list) override {
        JsonVal arr = JsonVal::array();
        for (const auto& s : next_list) arr.push_back(JsonVal(s));
        JsonVal np = JsonVal::object();
        np.set("next", std::move(arr));
        JsonVal root = JsonVal::object();
        root.set(node_name, std::move(np));
        return OverridePipeline(root, false);
    }

    void ClearHitCount(std::string_view node_name) override {
        if (node_name.empty()) {
            hit_counts.clear();
        } else {
            hit_counts.erase(std::string(node_name));
        }
    }

    uint32_t GetHitCount(std::string_view node_name) const override {
        auto it = hit_counts.find(std::string(node_name));
        return (it != hit_counts.end()) ? it->second : 0;
    }

    const RecoResultDetail* GetLastRecoResult(std::string_view node_name) const override {
        auto it = last_reco.find(std::string(node_name));
        return (it != last_reco.end()) ? &it->second : nullptr;
    }

    void RequestStopCurrentTask() override {
        task_stop_flag = true;
    }

    void PushLog(std::string tag, std::string msg, int level) override {
        owner.PushLog(std::move(tag), std::move(msg), level);
    }

    void RecordEssenceVerdict(bool locked_6star, bool locked_other, std::string highlight) override {
        std::lock_guard<std::mutex> lk(owner.mu_);
        owner.summary_.essence_scanned += 1;
        if (locked_6star) owner.summary_.essence_locked_6star += 1;
        else if (locked_other) owner.summary_.essence_locked_promising += 1;
        if (!highlight.empty()) owner.summary_.last_highlight = std::move(highlight);
    }

    void RecordPuzzleSolved() override {
        std::lock_guard<std::mutex> lk(owner.mu_);
        owner.summary_.puzzles_solved += 1;
        owner.summary_.last_highlight = "已完成当前源石电路拼图回溯求解与自动摆放";
    }

    RectI ResolveRoi(const JsonVal& spec, int frame_w, int frame_h) const {
        RectI r{0, 0, frame_w, frame_h};
        const JsonVal* rv = FindRecoParam(spec, "roi");
        if (rv) {
            if (rv->is_string() && !rv->as_string().empty()) {
                if (const auto* prior = GetLastRecoResult(rv->as_string()); prior && !prior->box.Empty()) {
                    r = prior->box;
                }
            } else {
                ParseRect4(rv, r);
            }
        }
        if (r.w <= 0 || r.h <= 0) {
            r = {0, 0, frame_w, frame_h};
        }
        ApplyRectOffset(r, FindRecoParam(spec, "roi_offset"));
        r.x = std::clamp(r.x, 0, std::max(0, frame_w - 1));
        r.y = std::clamp(r.y, 0, std::max(0, frame_h - 1));
        r.w = std::min(r.w, std::max(1, frame_w - r.x));
        r.h = std::min(r.h, std::max(1, frame_h - r.y));
        return r;
    }

    RectI ResolveTargetBox(const JsonVal& spec, const char* param_key, RectI fallback_box) const {
        RectI t = fallback_box.Empty() ? RectI{640, 360, 1, 1} : fallback_box;
        const JsonVal* tv = FindActionParam(spec, param_key);
        if (tv) {
            if (tv->is_bool()) {
                // true means current recognition box
            } else if (tv->is_string() && !tv->as_string().empty()) {
                if (const auto* prior = GetLastRecoResult(tv->as_string()); prior && !prior->box.Empty()) {
                    t = prior->box;
                }
            } else {
                ParseRect4(tv, t);
            }
        }
        std::string off_key = std::string(param_key) + "_offset";
        ApplyRectOffset(t, FindActionParam(spec, off_key));
        return t;
    }

    void UpdateAnchorsFromSpec(std::string_view node_name, const JsonVal& spec) {
        const JsonVal* av = spec.find("anchor");
        if (!av) return;
        if (av->is_string()) {
            if (!av->as_string().empty()) {
                anchors[av->as_string()] = std::string(node_name);
            }
        } else if (av->is_array()) {
            for (const auto& item : av->as_array()) {
                if (item.is_string() && !item.as_string().empty()) {
                    anchors[item.as_string()] = std::string(node_name);
                }
            }
        } else if (av->is_object()) {
            for (const auto& [ak, target_v] : av->as_object()) {
                if (target_v.is_null() || (target_v.is_string() && target_v.as_string().empty())) {
                    anchors.erase(ak);
                } else if (target_v.is_string()) {
                    anchors[ak] = target_v.as_string();
                } else if (target_v.is_bool() && target_v.as_bool()) {
                    anchors[ak] = std::string(node_name);
                }
            }
        }
    }

    void EmitFocusIfPresent(const JsonVal& spec, std::string_view event_key) {
        const JsonVal* fv = spec.find("focus");
        if (!fv) return;
        std::string msg;
        if (fv->is_string()) {
            if (event_key == "Node.Recognition.Succeeded") msg = fv->as_string();
        } else if (fv->is_object()) {
            if (const JsonVal* ev = fv->find(event_key); ev && ev->is_string()) {
                msg = ev->as_string();
            }
        }
        if (!msg.empty()) {
            PushLog("FOCUS", msg, 1);
        }
    }

    RecoResultDetail EvaluateSpecRecognition(std::string_view node_name,
                                             const JsonVal& spec,
                                             const ImageBuffer& frame) {
        const auto t0 = std::chrono::steady_clock::now();
        RecoResultDetail res{};
        const std::string rtype = GetRecoType(spec);
        res.algorithm = rtype;

        const int fw = frame.width > 0 ? frame.width : Win32Controller::kWorkWidth;
        const int fh = frame.height > 0 ? frame.height : Win32Controller::kWorkHeight;
        const RectI roi = ResolveRoi(spec, fw, fh);

        OrderByKind order_by = OrderByKind::Horizontal;
        if (const JsonVal* obv = FindRecoParam(spec, "order_by"); obv && obv->is_string()) {
            order_by = VisionEngine::ParseOrderBy(obv->as_string());
        }
        int pick_index = 0;
        if (const JsonVal* idxv = FindRecoParam(spec, "index"); idxv && idxv->is_number()) {
            pick_index = static_cast<int>(idxv->as_int(0));
        }

        if (rtype == "DirectHit") {
            res.hit = true;
            res.box = roi;
            res.score = 1.0f;
        } else if (rtype == "TemplateMatch" || rtype == "FeatureMatch") {
            if (!frame.Empty()) {
                const auto tpls = ParseStringList(FindRecoParam(spec, "template"));
                std::vector<float> thresholds;
                if (const JsonVal* thv = FindRecoParam(spec, "threshold")) {
                    if (thv->is_number()) {
                        thresholds.push_back(static_cast<float>(thv->as_number(0.8)));
                    } else if (thv->is_array()) {
                        for (const auto& tv : thv->as_array()) {
                            thresholds.push_back(static_cast<float>(tv.as_number(0.8)));
                        }
                    }
                }
                if (thresholds.empty()) thresholds.push_back(rtype == "FeatureMatch" ? 0.60f : 0.80f);

                const int method = FindRecoParam(spec, "method")
                    ? static_cast<int>(FindRecoParam(spec, "method")->as_int(5))
                    : 5;
                const bool green_mask = FindRecoParam(spec, "green_mask")
                    ? FindRecoParam(spec, "green_mask")->as_bool(false)
                    : false;

                std::vector<MatchCandidate> merged;
                for (size_t i = 0; i < tpls.size(); ++i) {
                    const ImageBuffer* tpl = GetTemplateByPath(tpls[i]);
                    if (!tpl) continue;
                    const float thr = thresholds[std::min(i, thresholds.size() - 1)];
                    auto hits = (rtype == "FeatureMatch")
                        ? VisionEngine::MatchFeatureMulti(frame, *tpl, roi, thr, order_by)
                        : VisionEngine::MatchTemplateMulti(frame, *tpl, roi, thr, method, green_mask, order_by, 16);
                    for (const auto& h : hits) merged.push_back(h);
                }

                VisionEngine::SortCandidates(merged, order_by);
                res.filtered = std::move(merged);
                int sel = VisionEngine::ResolveCandidateIndex(res.filtered.size(), pick_index);
                if (sel >= 0) {
                    res.hit = true;
                    res.box = res.filtered[static_cast<size_t>(sel)].box;
                    res.score = res.filtered[static_cast<size_t>(sel)].score;
                }
            }
        } else if (rtype == "ColorMatch") {
            if (!frame.Empty()) {
                const int method = FindRecoParam(spec, "method")
                    ? static_cast<int>(FindRecoParam(spec, "method")->as_int(4))
                    : 4;
                const int min_cnt = FindRecoParam(spec, "count")
                    ? static_cast<int>(FindRecoParam(spec, "count")->as_int(1))
                    : 1;
                const bool connected = FindRecoParam(spec, "connected")
                    ? FindRecoParam(spec, "connected")->as_bool(false)
                    : false;

                std::vector<ColorRange> ranges;
                const JsonVal* lv = FindRecoParam(spec, "lower");
                const JsonVal* uv = FindRecoParam(spec, "upper");
                if (lv && uv && lv->is_array() && uv->is_array() && !lv->empty() && !uv->empty()) {
                    if (lv->as_array()[0].is_number()) {
                        ColorRange rg{};
                        for (size_t c = 0; c < std::min<size_t>(3, lv->size()); ++c) {
                            rg.lower[c] = static_cast<int>(lv->as_array()[c].as_int(0));
                        }
                        for (size_t c = 0; c < std::min<size_t>(3, uv->size()); ++c) {
                            rg.upper[c] = static_cast<int>(uv->as_array()[c].as_int(255));
                        }
                        ranges.push_back(rg);
                    } else {
                        const size_t n = std::min(lv->size(), uv->size());
                        for (size_t i = 0; i < n; ++i) {
                            const auto& la = lv->as_array()[i];
                            const auto& ua = uv->as_array()[i];
                            if (!la.is_array() || !ua.is_array()) continue;
                            ColorRange rg{};
                            for (size_t c = 0; c < std::min<size_t>(3, la.size()); ++c) {
                                rg.lower[c] = static_cast<int>(la.as_array()[c].as_int(0));
                            }
                            for (size_t c = 0; c < std::min<size_t>(3, ua.size()); ++c) {
                                rg.upper[c] = static_cast<int>(ua.as_array()[c].as_int(255));
                            }
                            ranges.push_back(rg);
                        }
                    }
                }

                res.filtered = VisionEngine::MatchColorMulti(frame, roi, method, ranges, min_cnt, connected, order_by);
                int sel = VisionEngine::ResolveCandidateIndex(res.filtered.size(), pick_index);
                if (sel >= 0) {
                    res.hit = true;
                    res.box = res.filtered[static_cast<size_t>(sel)].box;
                    res.score = res.filtered[static_cast<size_t>(sel)].score;
                }
            }
        } else if (rtype == "OCR") {
            if (!frame.Empty()) {
                const bool only_rec = FindRecoParam(spec, "only_rec")
                    ? FindRecoParam(spec, "only_rec")->as_bool(false)
                    : false;
                RectI ocr_roi = only_rec ? roi : roi;
                auto ocr_raw = WinRtOcrEngine::Instance().Recognize(frame, ocr_roi);

                const JsonVal* rep_v = FindRecoParam(spec, "replace");
                const auto expected_list = ParseStringList(FindRecoParam(spec, "expected"));

                std::vector<OcrTextItem> matched_items;
                for (auto item : ocr_raw.lines) {
                    item.text = ApplyOcrReplacements(std::move(item.text), rep_v);
                    if (item.text.empty()) continue;

                    bool ok = expected_list.empty();
                    for (const auto& pat : expected_list) {
                        if (RegexOrSubstringMatch(item.text, pat)) {
                            ok = true;
                            break;
                        }
                    }
                    if (ok) {
                        matched_items.push_back(std::move(item));
                    }
                }

                // Also test combined full_text if multi-line expression spans lines
                if (matched_items.empty() && !ocr_raw.full_text.empty()) {
                    std::string full_norm = ApplyOcrReplacements(ocr_raw.full_text, rep_v);
                    bool ok = expected_list.empty();
                    for (const auto& pat : expected_list) {
                        if (RegexOrSubstringMatch(full_norm, pat)) {
                            ok = true;
                            break;
                        }
                    }
                    if (ok) {
                        RectI ubox = !ocr_raw.lines.empty() ? ocr_raw.lines.front().box : roi;
                        matched_items.push_back({ubox, std::move(full_norm), 0.95f});
                    }
                }

                if (order_by == OrderByKind::Vertical) {
                    std::sort(matched_items.begin(), matched_items.end(),
                              [](const OcrTextItem& a, const OcrTextItem& b) { return a.box.y < b.box.y; });
                } else if (order_by == OrderByKind::Horizontal) {
                    std::sort(matched_items.begin(), matched_items.end(),
                              [](const OcrTextItem& a, const OcrTextItem& b) { return a.box.x < b.box.x; });
                }

                res.ocr_items = std::move(matched_items);
                for (const auto& it : res.ocr_items) {
                    res.filtered.push_back({it.box, it.score});
                }
                int sel = VisionEngine::ResolveCandidateIndex(res.ocr_items.size(), pick_index);
                if (sel >= 0) {
                    res.hit = true;
                    res.box = res.ocr_items[static_cast<size_t>(sel)].box;
                    res.text = res.ocr_items[static_cast<size_t>(sel)].text;
                    res.score = res.ocr_items[static_cast<size_t>(sel)].score;
                }
            }
        } else if (rtype == "And") {
            const JsonVal* all_v = FindRecoParam(spec, "all_of");
            if (all_v && all_v->is_array() && !all_v->empty()) {
                bool all_ok = true;
                for (const auto& sub_v : all_v->as_array()) {
                    RecoResultDetail sub_res{};
                    if (sub_v.is_string()) {
                        const std::string& sub_name = sub_v.as_string();
                        sub_res = RunRecognition(sub_name, frame, nullptr);
                        if (sub_res.hit) {
                            last_reco[sub_name] = sub_res;
                        }
                    } else if (sub_v.is_object()) {
                        sub_res = RunInlineRecognition(sub_v, frame);
                    }
                    if (!sub_res.hit) {
                        all_ok = false;
                        break;
                    }
                    res.sub_results.push_back(std::move(sub_res));
                }
                if (all_ok && !res.sub_results.empty()) {
                    int bidx = 0;
                    if (const JsonVal* bv = FindRecoParam(spec, "box_index"); bv && bv->is_number()) {
                        bidx = static_cast<int>(bv->as_int(0));
                    }
                    bidx = std::clamp(bidx, 0, static_cast<int>(res.sub_results.size()) - 1);
                    const auto& chosen = res.sub_results[static_cast<size_t>(bidx)];
                    res.hit = true;
                    res.box = chosen.box;
                    res.score = chosen.score;
                    res.text = chosen.text;
                    res.detail_json = chosen.detail_json;
                    res.ocr_items = chosen.ocr_items;
                    res.filtered = chosen.filtered;
                }
            }
        } else if (rtype == "Or") {
            const JsonVal* any_v = FindRecoParam(spec, "any_of");
            if (any_v && any_v->is_array()) {
                for (const auto& sub_v : any_v->as_array()) {
                    RecoResultDetail sub_res{};
                    if (sub_v.is_string()) {
                        const std::string& sub_name = sub_v.as_string();
                        sub_res = RunRecognition(sub_name, frame, nullptr);
                        if (sub_res.hit) last_reco[sub_name] = sub_res;
                    } else if (sub_v.is_object()) {
                        sub_res = RunInlineRecognition(sub_v, frame);
                    }
                    if (sub_res.hit) {
                        res.hit = true;
                        res.box = sub_res.box;
                        res.score = sub_res.score;
                        res.text = sub_res.text;
                        res.detail_json = sub_res.detail_json;
                        res.ocr_items = sub_res.ocr_items;
                        res.filtered = sub_res.filtered;
                        res.sub_results.push_back(std::move(sub_res));
                        break;
                    }
                }
            }
        } else if (rtype == "NeuralNetworkDetect" || rtype == "NeuralNetworkClassify") {
            // Zero-DLL HSV/edge cue detector for Endfield ProtocolSpace portal & AutoFight combat HUD
            if (!frame.Empty()) {
                std::string model_name;
                if (const JsonVal* mv = FindRecoParam(spec, "model"); mv && mv->is_string()) {
                    model_name = mv->as_string();
                }
                int expected_cls = -1;
                if (const JsonVal* ev = FindRecoParam(spec, "expected")) {
                    if (ev->is_number()) expected_cls = static_cast<int>(ev->as_int(-1));
                    else if (ev->is_array() && !ev->empty()) expected_cls = static_cast<int>(ev->as_array()[0].as_int(-1));
                }

                if (model_name.find("ProtocolSpace") != std::string::npos) {
                    // Portal / terminal beacon glow in ProtocolSpace / WarEcho / UmbralMonument
                    ColorRange glow_rg = (expected_cls == 0)
                        ? ColorRange{{85, 110, 175}, {112, 255, 255}}   // Cyan exit beacon
                        : ColorRange{{14, 120, 180}, {34, 255, 255}};   // Amber/gold start terminal
                    auto hits = VisionEngine::MatchColorMulti(
                        frame, {160, 100, 960, 480}, 40, std::span<const ColorRange>(&glow_rg, 1), 45, true, OrderByKind::Area);
                    if (!hits.empty()) {
                        res.hit = true;
                        res.box = hits.front().box;
                        res.score = 0.88f;
                    }
                } else if (model_name.find("AutoFight") != std::string::npos) {
                    // Red/crimson enemy attack flash ring for dodge or HUD combat detections
                    ColorRange flash_rg{{0, 165, 200}, {10, 255, 255}};
                    auto hits = VisionEngine::MatchColorMulti(
                        frame, {240, 120, 800, 480}, 40, std::span<const ColorRange>(&flash_rg, 1), 80, true, OrderByKind::Area);
                    if (!hits.empty()) {
                        res.hit = true;
                        res.box = hits.front().box;
                        res.score = 0.86f;
                    }
                }
            }
        } else if (rtype == "Custom") {
            std::string creco_name;
            if (const JsonVal* crv = FindRecoParam(spec, "custom_recognition"); crv && crv->is_string()) {
                creco_name = crv->as_string();
            }
            JsonVal cr_param = JsonVal(nullptr);
            if (const JsonVal* cpv = FindRecoParam(spec, "custom_recognition_param")) {
                if (cpv->is_string() && !cpv->as_string().empty()) {
                    cr_param = JsonVal::parse_or_null(cpv->as_string());
                } else {
                    cr_param = *cpv;
                }
            }
            CustomRecognitionArg arg{
                task_id,
                std::string(node_name),
                creco_name,
                std::move(cr_param),
                &frame,
                roi
            };
            RecoResultDetail custom_out{};
            if (owner.agent_state_->RunRecognition(*this, arg, custom_out)) {
                res = std::move(custom_out);
                res.hit = true;
                res.algorithm = "Custom";
                if (res.box.Empty()) res.box = roi;
            }
        }

        const bool inverse = spec.get("inverse").as_bool(false);
        if (inverse) {
            res.hit = !res.hit;
            if (res.hit && res.box.Empty()) {
                res.box = roi;
            }
        }

        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        if (ms > 0.005) {
            std::lock_guard<std::mutex> lk(owner.mu_);
            if (owner.summary_.avg_match_ms <= 0.0) {
                owner.summary_.avg_match_ms = ms;
            } else {
                owner.summary_.avg_match_ms = owner.summary_.avg_match_ms * 0.85 + ms * 0.15;
            }
        }
        return res;
    }

    RecoResultDetail RunRecognition(std::string_view node_name,
                                    const ImageBuffer& frame,
                                    const JsonVal* temp_override) override {
        if (temp_override && temp_override->is_object()) {
            auto saved = node_overrides;
            OverridePipeline(*temp_override, false);
            JsonVal spec = GetNodeSpec(node_name);
            auto out = EvaluateSpecRecognition(node_name, spec, frame);
            node_overrides = std::move(saved);
            return out;
        }
        JsonVal spec = GetNodeSpec(node_name);
        return EvaluateSpecRecognition(node_name, spec, frame);
    }

    RecoResultDetail RunInlineRecognition(const JsonVal& inline_spec,
                                          const ImageBuffer& frame) override {
        return EvaluateSpecRecognition("__inline__", inline_spec, frame);
    }

    void WaitFreezesIfConfigured(const JsonVal* wf_v, RectI default_box) {
        if (!wf_v || dry_run || owner.fast_test_mode_) return;
        int freeze_ms = 0;
        float threshold = 0.95f;
        int rate_ms = 250;
        int timeout_ms = 20000;
        RectI roi = default_box;

        if (wf_v->is_number()) {
            freeze_ms = static_cast<int>(wf_v->as_int(0));
        } else if (wf_v->is_object()) {
            freeze_ms = static_cast<int>(wf_v->get("time").as_int(1));
            threshold = static_cast<float>(wf_v->get("threshold").as_number(0.95));
            rate_ms = std::max(50, static_cast<int>(wf_v->get("rate_limit").as_int(250)));
            timeout_ms = std::max(freeze_ms, static_cast<int>(wf_v->get("timeout").as_int(20000)));
            if (const JsonVal* rv = wf_v->find("target"); rv) {
                if (rv->is_string() && !rv->as_string().empty()) {
                    if (const auto* pr = GetLastRecoResult(rv->as_string())) roi = pr->box;
                } else {
                    ParseRect4(rv, roi);
                }
            }
            ApplyRectOffset(roi, wf_v->find("target_offset"));
        }
        if (freeze_ms <= 0) return;

        ImageBuffer prev_frame;
        if (!CaptureFrame(prev_frame)) return;
        const auto t_start = std::chrono::steady_clock::now();
        auto stable_since = t_start;

        while (!IsStopping()) {
            SleepRespectingMode(rate_ms);
            ImageBuffer cur_frame;
            if (!CaptureFrame(cur_frame)) break;
            const auto now = std::chrono::steady_clock::now();
            float sim = VisionEngine::ComputeRoiSimilarity(prev_frame, cur_frame, roi);
            if (sim >= threshold) {
                if (std::chrono::duration_cast<std::chrono::milliseconds>(now - stable_since).count() >= freeze_ms) {
                    break;
                }
            } else {
                prev_frame = std::move(cur_frame);
                stable_since = now;
            }
            if (std::chrono::duration_cast<std::chrono::milliseconds>(now - t_start).count() >= timeout_ms) {
                break;
            }
        }
    }

    bool ExecuteSpecAction(std::string_view node_name,
                           const JsonVal& spec,
                           RectI reco_box,
                           const RecoResultDetail& reco_detail,
                           bool* out_stop_task = nullptr) {
        const std::string atype = GetActionType(spec);
        if (atype == "DoNothing") {
            return true;
        }
        if (atype == "StopTask") {
            if (out_stop_task) *out_stop_task = true;
            return true;
        }

        const RectI target = ResolveTargetBox(spec, "target", reco_box);
        const int contact = FindActionParam(spec, "contact")
            ? static_cast<int>(FindActionParam(spec, "contact")->as_int(0))
            : 0;

        if (atype == "Click") {
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.ClickContact(target.CenterX(), target.CenterY(), contact, 35, false);
            }
            return true;
        }
        if (atype == "LongPress") {
            const uint32_t dur = static_cast<uint32_t>(
                std::max<int64_t>(50, FindActionParam(spec, "duration") ? FindActionParam(spec, "duration")->as_int(800) : 800));
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.LongPress(target.CenterX(), target.CenterY(), dur, contact);
            }
            return true;
        }
        if (atype == "Swipe" || atype == "MultiSwipe") {
            const JsonVal* swipes_v = FindActionParam(spec, "swipes");
            if (atype == "MultiSwipe" && swipes_v && swipes_v->is_array()) {
                for (const auto& sw : swipes_v->as_array()) {
                    RectI b = reco_box, e = target;
                    ParseRect4(sw.find("begin"), b);
                    ApplyRectOffset(b, sw.find("begin_offset"));
                    ParseRect4(sw.find("end"), e);
                    ApplyRectOffset(e, sw.find("end_offset"));
                    uint32_t dur = static_cast<uint32_t>(std::max<int64_t>(40, sw.get("duration").as_int(250)));
                    uint32_t ehold = static_cast<uint32_t>(std::max<int64_t>(0, sw.get("end_hold").as_int(0)));
                    bool hover = sw.get("only_hover").as_bool(false);
                    if (!dry_run && owner.ctrl_.IsAttached()) {
                        owner.ctrl_.Swipe(b.CenterX(), b.CenterY(), e.CenterX(), e.CenterY(), dur, ehold, hover, contact);
                    }
                }
                return true;
            }

            RectI begin_box = ResolveTargetBox(spec, "begin", reco_box);
            RectI end_box = ResolveTargetBox(spec, "end", target);
            const uint32_t dur = static_cast<uint32_t>(
                std::max<int64_t>(40, FindActionParam(spec, "duration") ? FindActionParam(spec, "duration")->as_int(250) : 250));
            const uint32_t ehold = static_cast<uint32_t>(
                std::max<int64_t>(0, FindActionParam(spec, "end_hold") ? FindActionParam(spec, "end_hold")->as_int(0) : 0));
            const bool only_hover = FindActionParam(spec, "only_hover")
                ? FindActionParam(spec, "only_hover")->as_bool(false)
                : false;
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.Swipe(begin_box.CenterX(), begin_box.CenterY(),
                                  end_box.CenterX(), end_box.CenterY(),
                                  dur, ehold, only_hover, contact);
            }
            return true;
        }
        if (atype == "TouchDown") {
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.TouchDown(contact, target.CenterX(), target.CenterY());
            }
            return true;
        }
        if (atype == "TouchMove") {
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.TouchMove(contact, target.CenterX(), target.CenterY());
            }
            return true;
        }
        if (atype == "TouchUp") {
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.TouchUp(contact);
            }
            return true;
        }
        if (atype == "Scroll") {
            const int dx = FindActionParam(spec, "dx") ? static_cast<int>(FindActionParam(spec, "dx")->as_int(0)) : 0;
            const int dy = FindActionParam(spec, "dy") ? static_cast<int>(FindActionParam(spec, "dy")->as_int(0)) : 0;
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.Scroll(target.CenterX(), target.CenterY(), dx, dy);
            }
            return true;
        }
        if (atype == "Key" || atype == "ClickKey" || atype == "LongPressKey" ||
            atype == "KeyDown" || atype == "KeyUp") {
            std::vector<uint16_t> keys;
            if (const JsonVal* kv = FindActionParam(spec, "key")) {
                if (kv->is_number()) {
                    keys.push_back(static_cast<uint16_t>(kv->as_int()));
                } else if (kv->is_array()) {
                    for (const auto& item : kv->as_array()) {
                        if (item.is_number()) keys.push_back(static_cast<uint16_t>(item.as_int()));
                    }
                }
            }
            const uint32_t dur = (atype == "LongPressKey")
                ? static_cast<uint32_t>(std::max<int64_t>(40, FindActionParam(spec, "duration") ? FindActionParam(spec, "duration")->as_int(600) : 600))
                : 40u;

            if (!dry_run && owner.ctrl_.IsAttached()) {
                for (uint16_t vk : keys) {
                    if (atype == "KeyDown") owner.ctrl_.KeyDown(vk);
                    else if (atype == "KeyUp") owner.ctrl_.KeyUp(vk);
                    else owner.ctrl_.PressKey(vk, dur);
                }
            }
            return true;
        }
        if (atype == "InputText") {
            std::string txt;
            if (const JsonVal* iv = FindActionParam(spec, "input_text"); iv && iv->is_string()) {
                txt = iv->as_string();
            }
            if (!dry_run && owner.ctrl_.IsAttached() && !txt.empty()) {
                owner.ctrl_.InputTextUtf8(txt);
            }
            return true;
        }
        if (atype == "StopApp") {
            if (!dry_run && owner.ctrl_.IsAttached()) {
                owner.ctrl_.CloseGameWindow();
            }
            return true;
        }
        if (atype == "Screencap" || atype == "StartApp") {
            if (atype == "Screencap") {
                ImageBuffer snap;
                CaptureFrame(snap);
            }
            return true;
        }
        if (atype == "Custom") {
            std::string cact_name;
            if (const JsonVal* cav = FindActionParam(spec, "custom_action"); cav && cav->is_string()) {
                cact_name = cav->as_string();
            }
            JsonVal ca_param = JsonVal(nullptr);
            if (const JsonVal* cap = FindActionParam(spec, "custom_action_param")) {
                if (cap->is_string() && !cap->as_string().empty()) {
                    ca_param = JsonVal::parse_or_null(cap->as_string());
                } else {
                    ca_param = *cap;
                }
            }
            CustomActionArg arg{
                task_id,
                std::string(node_name),
                cact_name,
                std::move(ca_param),
                target,
                reco_detail
            };
            return owner.agent_state_->RunAction(*this, arg);
        }
        return true;
    }

    bool RunAction(std::string_view node_name,
                   RectI box,
                   const RecoResultDetail& reco_detail,
                   const JsonVal* temp_override) override {
        if (temp_override && temp_override->is_object()) {
            auto saved = node_overrides;
            OverridePipeline(*temp_override, false);
            JsonVal spec = GetNodeSpec(node_name);
            bool ok = ExecuteSpecAction(node_name, spec, box, reco_detail, nullptr);
            node_overrides = std::move(saved);
            return ok;
        }
        JsonVal spec = GetNodeSpec(node_name);
        return ExecuteSpecAction(node_name, spec, box, reco_detail, nullptr);
    }

    std::vector<NextTransition> ResolveEligibleTransitions(const JsonVal& cur_spec, const char* list_key) const {
        std::vector<NextTransition> out;
        const auto raw_items = ParseStringList(cur_spec.find(list_key));
        for (const auto& raw : raw_items) {
            std::string_view sv = raw;
            bool jb = false;
            bool is_anchor = false;
            for (;;) {
                if (sv.starts_with("[JumpBack]")) {
                    jb = true;
                    sv.remove_prefix(10);
                } else if (sv.starts_with("[Anchor]")) {
                    is_anchor = true;
                    sv.remove_prefix(8);
                } else {
                    break;
                }
            }
            if (sv.empty()) continue;

            std::string target_name(sv);
            if (is_anchor) {
                auto ait = anchors.find(target_name);
                if (ait == anchors.end() || ait->second.empty()) continue;
                target_name = ait->second;
            }

            JsonVal cand_spec = GetNodeSpec(target_name);
            if (cand_spec.empty() && !owner.pak_.FindNode(target_name)) {
                continue;
            }
            if (!cand_spec.get("enabled").as_bool(true)) {
                continue;
            }
            uint64_t max_hit = UINT32_MAX;
            if (const JsonVal* mhv = cand_spec.find("max_hit"); mhv && mhv->is_number()) {
                max_hit = static_cast<uint64_t>(std::max<int64_t>(0, mhv->as_int()));
            }
            if (GetHitCount(target_name) >= max_hit) {
                continue;
            }
            out.push_back({std::move(target_name), jb});
        }
        return out;
    }

    bool CommitAndExecuteHitNode(const std::string& node_name,
                                 const JsonVal& spec,
                                 const RecoResultDetail& reco_res,
                                 bool& out_stop_task,
                                 bool& out_action_failed) {
        ++executed_nodes;
        hit_counts[node_name] += 1;
        last_reco[node_name] = reco_res;
        UpdateAnchorsFromSpec(node_name, spec);

        {
            std::lock_guard<std::mutex> lk(owner.mu_);
            owner.current_node_name_ = node_name;
        }
        if (owner.on_state_change_) owner.on_state_change_();

        EmitFocusIfPresent(spec, "Node.Recognition.Succeeded");

        const int pre_delay = static_cast<int>(spec.get("pre_delay").as_int(def_pre_delay_ms));
        SleepRespectingMode(pre_delay);
        WaitFreezesIfConfigured(spec.find("pre_wait_freezes"), reco_res.box);

        EmitFocusIfPresent(spec, "Node.Action.Starting");
        out_stop_task = false;
        const bool act_ok = ExecuteSpecAction(node_name, spec, reco_res.box, reco_res, &out_stop_task);
        if (act_ok) {
            EmitFocusIfPresent(spec, "Node.Action.Succeeded");
        } else {
            EmitFocusIfPresent(spec, "Node.Action.Failed");
            out_action_failed = true;
        }

        const int post_delay = static_cast<int>(spec.get("post_delay").as_int(def_post_delay_ms));
        SleepRespectingMode(post_delay);
        WaitFreezesIfConfigured(spec.find("post_wait_freezes"), reco_res.box);
        return true;
    }

    bool RunTask(std::string_view entry_node, const JsonVal* temp_override) override {
        if (entry_node.empty() || IsStopping()) return false;

        std::unordered_map<std::string, JsonVal> saved_overrides;
        const bool has_scoped_ov = (temp_override && temp_override->is_object());
        if (has_scoped_ov) {
            saved_overrides = node_overrides;
            OverridePipeline(*temp_override, false);
        }
        auto restore_guard = [&]() {
            if (has_scoped_ov) node_overrides = std::move(saved_overrides);
        };

        std::string cur_name(entry_node);
        JsonVal entry_spec = GetNodeSpec(cur_name);
        if (entry_spec.empty() && !owner.pak_.FindNode(cur_name)) {
            restore_guard();
            return false;
        }

        // 1. Evaluate & execute entry node unless it is a pure virtual holder with no recognition
        if (entry_spec.get("enabled").as_bool(true)) {
            const std::string entry_rtype = GetRecoType(entry_spec);
            RecoResultDetail entry_reco{};
            if (entry_rtype == "DirectHit") {
                ImageBuffer dummy;
                entry_reco = EvaluateSpecRecognition(cur_name, entry_spec, dummy);
            } else {
                const int entry_timeout = owner.fast_test_mode_
                    ? static_cast<int>(entry_spec.get("timeout").as_int(150))
                    : static_cast<int>(entry_spec.get("timeout").as_int(def_timeout_ms));
                const int entry_rate = owner.fast_test_mode_
                    ? 0
                    : std::max(50, static_cast<int>(entry_spec.get("rate_limit").as_int(def_rate_limit_ms)));
                const auto t0 = std::chrono::steady_clock::now();
                while (!IsStopping()) {
                    ImageBuffer frame;
                    CaptureFrame(frame);
                    entry_reco = EvaluateSpecRecognition(cur_name, entry_spec, frame);
                    if (entry_reco.hit) break;
                    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
                    if (elapsed >= entry_timeout || owner.fast_test_mode_) break;
                    SleepRespectingMode(entry_rate);
                }
            }

            if (!entry_reco.hit) {
                restore_guard();
                return false;
            }

            bool stop_now = false;
            bool act_failed = false;
            CommitAndExecuteHitNode(cur_name, entry_spec, entry_reco, stop_now, act_failed);
            if (stop_now || task_stop_flag) {
                restore_guard();
                return !act_failed;
            }
            if (act_failed) {
                // Re-fetch spec in case action applied overrides before failing
                entry_spec = GetNodeSpec(cur_name);
                auto err_cands = ResolveEligibleTransitions(entry_spec, "on_error");
                if (err_cands.empty()) {
                    restore_guard();
                    return false;
                }
            }
        }

        // 2. Main MaaFramework v5 DAG transition & [JumpBack] stack loop
        std::vector<std::string> jump_stack;
        bool force_on_error = false;
        constexpr uint32_t kMaxDagTransitions = 8192;

        for (uint32_t step = 0; step < kMaxDagTransitions && !IsStopping() && !task_stop_flag; ++step) {
            JsonVal cur_spec = GetNodeSpec(cur_name);
            auto candidates = ResolveEligibleTransitions(cur_spec, force_on_error ? "on_error" : "next");
            force_on_error = false;

            if (candidates.empty()) {
                if (!jump_stack.empty()) {
                    cur_name = std::move(jump_stack.back());
                    jump_stack.pop_back();
                    continue;
                }
                break;
            }

            const int timeout_ms = owner.fast_test_mode_
                ? static_cast<int>(cur_spec.get("timeout").as_int(150))
                : static_cast<int>(cur_spec.get("timeout").as_int(def_timeout_ms));
            const int rate_ms = owner.fast_test_mode_
                ? 0
                : std::max(40, static_cast<int>(cur_spec.get("rate_limit").as_int(def_rate_limit_ms)));

            const auto poll_start = std::chrono::steady_clock::now();
            bool matched_any = false;
            NextTransition chosen_trans{};
            RecoResultDetail chosen_reco{};
            JsonVal chosen_spec{};
            int fast_polls = 0;

            while (!IsStopping() && !task_stop_flag) {
                ImageBuffer frame;
                CaptureFrame(frame);

                // Refresh candidate specs each poll iteration in case custom recognitions updated overrides
                candidates = ResolveEligibleTransitions(GetNodeSpec(cur_name), "next");
                if (candidates.empty()) break;

                for (const auto& cand : candidates) {
                    JsonVal cspec = GetNodeSpec(cand.resolved_node);
                    RecoResultDetail rres = EvaluateSpecRecognition(cand.resolved_node, cspec, frame);
                    if (rres.hit) {
                        matched_any = true;
                        chosen_trans = cand;
                        chosen_reco = std::move(rres);
                        // Re-fetch spec because custom recognition (e.g. MapFind) may have called OverrideNext!
                        chosen_spec = GetNodeSpec(cand.resolved_node);
                        break;
                    }
                }
                if (matched_any) break;

                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - poll_start).count();
                if (elapsed >= timeout_ms) break;
                if (owner.fast_test_mode_ && elapsed >= timeout_ms) break;
                if (owner.fast_test_mode_) {
                    // Allow synthetic providers that advance frames on each CaptureFrame call up to 8 polls
                    static constexpr int kFastMaxPolls = 8;
                    if (elapsed >= timeout_ms || step > kMaxDagTransitions) break;
                    if (++fast_polls >= kFastMaxPolls) {
                        break;
                    }
                } else {
                    SleepRespectingMode(rate_ms);
                }
            }

            if (!matched_any) {
                EmitFocusIfPresent(cur_spec, "Node.Recognition.Failed");
                auto err_cands = ResolveEligibleTransitions(GetNodeSpec(cur_name), "on_error");
                if (!err_cands.empty()) {
                    ImageBuffer frame;
                    CaptureFrame(frame);
                    for (const auto& ec : err_cands) {
                        JsonVal espec = GetNodeSpec(ec.resolved_node);
                        RecoResultDetail eres = EvaluateSpecRecognition(ec.resolved_node, espec, frame);
                        if (eres.hit) {
                            matched_any = true;
                            chosen_trans = ec;
                            chosen_reco = std::move(eres);
                            chosen_spec = GetNodeSpec(ec.resolved_node);
                            break;
                        }
                    }
                }
                if (!matched_any) {
                    if (!jump_stack.empty()) {
                        cur_name = std::move(jump_stack.back());
                        jump_stack.pop_back();
                        continue;
                    }
                    restore_guard();
                    return false;
                }
            }

            bool stop_now = false;
            bool act_failed = false;
            CommitAndExecuteHitNode(chosen_trans.resolved_node, chosen_spec, chosen_reco, stop_now, act_failed);
            if (stop_now || task_stop_flag) {
                restore_guard();
                return !act_failed;
            }

            if (chosen_trans.jump_back) {
                jump_stack.push_back(cur_name);
            }
            cur_name = chosen_trans.resolved_node;

            if (act_failed) {
                auto err_cands = ResolveEligibleTransitions(GetNodeSpec(cur_name), "on_error");
                if (!err_cands.empty()) {
                    force_on_error = true;
                } else if (jump_stack.empty()) {
                    restore_guard();
                    return false;
                }
            }
        }

        restore_guard();
        return true;
    }
};

PipelineRunner::PipelineRunner(const PakReader& pak, Win32Controller& ctrl, const EssenceFilterEngine& ef)
    : pak_(pak),
      ctrl_(ctrl),
      ef_(ef),
      agent_state_(std::make_unique<CustomAgentState>(pak, ef)) {
    zipline_.LoadAnchorsFromPak(pak_);
    summary_.last_highlight = "MaaFramework v5 原生 DAG 状态机与 WinRT OCR 引擎就绪";
    PushLog("CORE", "MaaEnd-Lite C++20 完整迁移引擎已加载（1280x720 标准视觉 + WinRT OCR + 全量自定义算子）", 1);
}

PipelineRunner::~PipelineRunner() {
    RequestStop();
    if (worker_.joinable()) worker_.join();
}

void PipelineRunner::SetSyntheticFrameProvider(SyntheticFrameProvider provider, bool fast_test_mode) {
    synthetic_provider_ = std::move(provider);
    fast_test_mode_ = fast_test_mode;
}

bool PipelineRunner::StartQueue(std::vector<TaskRunConfig> queue, bool dry_run_if_detached) {
    if (running_.load()) return false;
    if (worker_.joinable()) worker_.join();

    size_t enabled_cnt = 0;
    for (const auto& q : queue) {
        if (q.enabled) ++enabled_cnt;
    }
    if (enabled_cnt == 0) {
        PushLog("QUEUE", "当前未启用任何日常环节或理智去向，请先开启至少一项", 2);
        return false;
    }

    PushLog("QUEUE", "启动日常托管流水线（共排入 " + std::to_string(enabled_cnt) + " 个有序阶段）", 1);
    stop_requested_.store(false);
    launch_kind_.store(RunLaunchKind::DailyQueue);
    running_.store(true);
    worker_ = std::jthread([this, q = std::move(queue), dry_run_if_detached]() mutable {
        WorkerLoop(std::move(q), RunLaunchKind::DailyQueue, dry_run_if_detached);
    });
    return true;
}

bool PipelineRunner::StartSingleTask(TaskRunConfig single_task, RunLaunchKind kind, bool dry_run_if_detached) {
    if (running_.load()) {
        PushLog("BUSY", "当前已有任务正在执行，请先按 F10 或点击停止后再触发新操作", 2);
        return false;
    }
    if (worker_.joinable()) worker_.join();

    single_task.enabled = true;
    const auto tasks = pak_.Tasks();
    if (single_task.task_idx < tasks.size()) {
        std::string lbl(pak_.Str(tasks[single_task.task_idx].label_s));
        if (kind == RunLaunchKind::CompanionAssist) {
            PushLog("ASSIST", "开启手操伴随守护：" + lbl + "（F10 可随时中断）", 1);
        } else {
            PushLog("TOOL", "即点单次执行：" + lbl + "（执行完毕自动停止，不改动日常勾选）", 1);
        }
    }

    std::vector<TaskRunConfig> q;
    q.push_back(std::move(single_task));
    stop_requested_.store(false);
    launch_kind_.store(kind);
    running_.store(true);
    worker_ = std::jthread([this, q = std::move(q), kind, dry_run_if_detached]() mutable {
        WorkerLoop(std::move(q), kind, dry_run_if_detached);
    });
    return true;
}

void PipelineRunner::RequestStop() {
    stop_requested_.store(true, std::memory_order_relaxed);
}

std::string PipelineRunner::CurrentTaskLabel() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_task_label_;
}

std::string PipelineRunner::CurrentNodeName() const {
    std::lock_guard<std::mutex> lk(mu_);
    return current_node_name_;
}

LootSummaryCard PipelineRunner::GetLootSummary() const {
    std::lock_guard<std::mutex> lk(mu_);
    return summary_;
}

std::vector<RunnerLogEntry> PipelineRunner::RecentLogs(size_t max_items) const {
    std::lock_guard<std::mutex> lk(mu_);
    std::vector<RunnerLogEntry> out;
    const size_t n = std::min(max_items, logs_.size());
    out.reserve(n);
    for (size_t i = logs_.size() - n; i < logs_.size(); ++i) {
        out.push_back(logs_[i]);
    }
    return out;
}

void PipelineRunner::PushLog(std::string tag, std::string msg, int level) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        logs_.push_back(RunnerLogEntry{NowTimeStr(), std::move(tag), std::move(msg), level});
        while (logs_.size() > 160) logs_.pop_front();
        cb = on_state_change_;
    }
    if (cb) cb();
}

void PipelineRunner::RecordZiplineSync(size_t count) {
    StateCallback cb;
    {
        std::lock_guard<std::mutex> lk(mu_);
        summary_.ziplines_synced += static_cast<uint32_t>(count);
        summary_.last_highlight = "已同步 " + std::to_string(count) + " 个森空岛滑索锚点至内存寻路网";
        cb = on_state_change_;
    }
    PushLog("ZIPLINE", "森空岛滑索标点已导入（共 " + std::to_string(count) + " 处）", 1);
}

const ImageBuffer* PipelineRunner::GetDecodedTemplate(uint32_t img_idx) {
    std::lock_guard<std::mutex> lk(tpl_mu_);
    auto it = tpl_cache_.find(img_idx);
    if (it != tpl_cache_.end()) return &it->second;
    auto imgs = pak_.Images();
    if (img_idx >= imgs.size()) return nullptr;
    const auto& im_ent = imgs[img_idx];
    if (im_ent.format_kind >= 2) return nullptr;
    auto bytes = pak_.BlobBytes(im_ent.blob_idx);
    ImageBuffer decoded;
    if (!VisionEngine::DecodePngFromMemory(bytes, decoded)) return nullptr;
    auto [ins_it, _] = tpl_cache_.emplace(img_idx, std::move(decoded));
    return &ins_it->second;
}

const ImageBuffer* PipelineRunner::GetDecodedTemplateByPath(std::string_view rel_path) {
    const PakImageEntry* ent = pak_.FindImage(rel_path);
    if (!ent) return nullptr;
    const auto imgs = pak_.Images();
    const uint32_t idx = static_cast<uint32_t>(ent - imgs.data());
    return GetDecodedTemplate(idx);
}

void PipelineRunner::BuildOptionOverrides(
    const TaskRunConfig& cfg,
    std::unordered_map<std::string, JsonVal>& out_overrides) const {
    const auto tasks = pak_.Tasks();
    const auto opts = pak_.Options();
    const auto cases = pak_.OptionCases();
    if (cfg.task_idx >= tasks.size()) return;

    const auto& task = tasks[cfg.task_idx];

    auto apply_patch_json = [&](std::string_view ov_str,
                                const std::unordered_map<std::string, JsonVal::InputVar>* vars = nullptr) {
        if (ov_str.empty()) return;
        JsonVal patch;
        if (!JsonVal::parse(ov_str, patch) || !patch.is_object()) return;
        if (vars && !vars->empty()) {
            patch.substitute_inputs(*vars);
        }
        for (const auto& [node_name, node_patch] : patch.as_object()) {
            if (!node_patch.is_object()) continue;
            auto it = out_overrides.find(node_name);
            if (it == out_overrides.end()) {
                out_overrides.emplace(node_name, node_patch);
            } else {
                it->second.merge_from(node_patch);
            }
        }
    };

    // 1. Task-level base pipeline_override
    apply_patch_json(pak_.Str(task.override_s));

    // 2. Recursive option & case pipeline_override traversal
    std::vector<uint8_t> visited(opts.size(), 0);
    auto visit_opt = [&](auto& self, uint32_t oidx, int depth) -> void {
        if (oidx >= opts.size() || visited[oidx] || depth > 6) return;
        visited[oidx] = 1;

        const auto& o = opts[oidx];
        const auto kind = static_cast<OptionKind>(o.type_kind);

        std::string raw_val(pak_.Str(o.default_val_s));
        if (auto it = cfg.option_values.find(oidx); it != cfg.option_values.end()) {
            raw_val = it->second;
        }

        if (kind == OptionKind::Input) {
            std::unordered_map<std::string, JsonVal::InputVar> ivars;
            if (o.case_count <= 1) {
                std::string k = std::string(pak_.Str(o.name_s));
                bool is_int = false;
                if (o.case_count == 1 && o.case_first < cases.size()) {
                    const auto& cs = cases[o.case_first];
                    k = std::string(pak_.Str(cs.name_s));
                    is_int = (cs.flags & 1u) != 0;
                    if (raw_val.empty()) raw_val = std::string(pak_.Str(cs.desc_s));
                }
                ivars[k] = JsonVal::InputVar{raw_val, is_int};
            } else if (o.case_first + o.case_count <= cases.size()) {
                for (uint32_t c = 0; c < o.case_count; ++c) {
                    const auto& cs = cases[o.case_first + c];
                    std::string k(pak_.Str(cs.name_s));
                    std::string sub_v = LookupMultiInputVal(raw_val, k, pak_.Str(cs.desc_s));
                    ivars[k] = JsonVal::InputVar{std::move(sub_v), (cs.flags & 1u) != 0};
                }
            }
            apply_patch_json(pak_.Str(o.override_s), &ivars);
            return;
        }

        if (kind == OptionKind::Checkbox) {
            const auto selected_set = SplitCsv(raw_val);
            for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
                const auto& cs = cases[o.case_first + c];
                std::string_view cname = pak_.Str(cs.name_s);
                if (std::find(selected_set.begin(), selected_set.end(), cname) != selected_set.end()) {
                    apply_patch_json(pak_.Str(cs.override_s));
                    for (uint32_t sub_idx : pak_.U32Slice(cs.sub_opt_first, cs.sub_opt_count)) {
                        self(self, sub_idx, depth + 1);
                    }
                }
            }
            return;
        }

        // Select or Switch
        int matched_c = -1;
        for (uint32_t c = 0; c < o.case_count && (o.case_first + c) < cases.size(); ++c) {
            std::string_view cname = pak_.Str(cases[o.case_first + c].name_s);
            if (cname == raw_val || (kind == OptionKind::Switch && IsSwitchOn(cname) == IsSwitchOn(raw_val))) {
                matched_c = static_cast<int>(c);
                break;
            }
        }
        if (matched_c < 0 && o.case_count > 0) matched_c = 0;
        if (matched_c >= 0 && (o.case_first + static_cast<uint32_t>(matched_c)) < cases.size()) {
            const auto& cs = cases[o.case_first + static_cast<uint32_t>(matched_c)];
            apply_patch_json(pak_.Str(cs.override_s));
            for (uint32_t sub_idx : pak_.U32Slice(cs.sub_opt_first, cs.sub_opt_count)) {
                self(self, sub_idx, depth + 1);
            }
        }
    };

    for (uint32_t root_oidx : pak_.U32Slice(task.opt_first, task.opt_count)) {
        visit_opt(visit_opt, root_oidx, 0);
    }
}

bool PipelineRunner::RunTaskSync(const TaskRunConfig& cfg,
                                 const JsonVal* extra_override,
                                 uint32_t* out_executed_nodes) {
    const auto tasks = pak_.Tasks();
    if (cfg.task_idx >= tasks.size()) return false;
    const auto& task = tasks[cfg.task_idx];
    std::string_view entry = pak_.Str(task.entry_s);
    if (entry.empty()) return true;

    TaskSession session(*this, next_task_id_.fetch_add(1), false);
    BuildOptionOverrides(cfg, session.node_overrides);
    if (extra_override && extra_override->is_object()) {
        session.OverridePipeline(*extra_override, false);
    }
    const bool ok = session.RunTask(entry, nullptr);
    if (out_executed_nodes) *out_executed_nodes = session.executed_nodes;
    return ok;
}

bool PipelineRunner::RunEntrySync(std::string_view entry_node,
                                  const JsonVal* extra_override,
                                  uint32_t* out_executed_nodes) {
    if (entry_node.empty()) return false;
    TaskSession session(*this, next_task_id_.fetch_add(1), false);
    if (extra_override && extra_override->is_object()) {
        session.OverridePipeline(*extra_override, false);
    }
    const bool ok = session.RunTask(entry_node, nullptr);
    if (out_executed_nodes) *out_executed_nodes = session.executed_nodes;
    return ok;
}

void PipelineRunner::WorkerLoop(std::vector<TaskRunConfig> queue, RunLaunchKind kind, bool dry_run_if_detached) {
    const bool has_synth = static_cast<bool>(synthetic_provider_);
    const bool live_win = has_synth || ctrl_.IsAttached() || ctrl_.AutoAttach(ctrl_.Backend());

    if (live_win && !has_synth) {
        PushLog("WIN32", "已绑定终末地窗口 (" + std::to_string(ctrl_.Info().client_w) + "x" +
                         std::to_string(ctrl_.Info().client_h) + " -> 1280x720 标准视觉 PID:" +
                         std::to_string(ctrl_.Info().pid) + ")", 1);
    } else if (!live_win && !dry_run_if_detached) {
        PushLog("WIN32", "未检测到运行中的《明日方舟：终末地》窗口，已拒绝空跑。请先启动游戏后再点击执行。", 2);
        {
            std::lock_guard<std::mutex> lk(mu_);
            current_task_label_ = "未连终末地 · 已拒绝空跑";
            current_node_name_ = "DETACHED";
        }
        launch_kind_.store(RunLaunchKind::Idle);
        running_.store(false);
        if (on_state_change_) on_state_change_();
        return;
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        resource_overrides_.clear();
    }

    const auto tasks = pak_.Tasks();
    for (const auto& item : queue) {
        if (stop_requested_.load() || (!fast_test_mode_ && Win32Controller::IsEmergencyStopPressed())) {
            PushLog("STOP", "收到中断信号 (F10 / 停止按钮)，已安全停止", 2);
            break;
        }
        if (!item.enabled || item.task_idx >= tasks.size()) continue;

        const auto& t = tasks[item.task_idx];
        const std::string tname(pak_.Str(t.name_s));
        const std::string tlabel(pak_.Str(t.label_s));
        const std::string entry(pak_.Str(t.entry_s));

        {
            std::lock_guard<std::mutex> lk(mu_);
            current_task_label_ = tlabel;
            current_node_name_ = entry.empty() ? tname : entry;
        }
        PushLog("RUN", "执行 [" + tlabel + "] -> " + (entry.empty() ? tname : entry), 0);

        TaskSession session(*this, next_task_id_.fetch_add(1), !live_win && dry_run_if_detached);
        BuildOptionOverrides(item, session.node_overrides);

        const bool ok = entry.empty() ? true : session.RunTask(entry, nullptr);

        if (ok) {
            {
                std::lock_guard<std::mutex> lk(mu_);
                summary_.completed_tasks += 1;
            }
            PushLog("DONE", "完成 [" + tlabel + "]（执行 " + std::to_string(session.executed_nodes) + " 个节点）", 1);
        } else if (stop_requested_.load()) {
            PushLog("STOP", "已中止 [" + tlabel + "]", 2);
            break;
        } else {
            PushLog("WARN", "阶段 [" + tlabel + "] 识别超时或条件未满足（执行 " +
                            std::to_string(session.executed_nodes) + " 个节点后结束）", 2);
        }
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        current_task_label_ = (kind == RunLaunchKind::SingleTool) ? "就绪 · 单次工具执行完毕" : "就绪 · 等待指令";
        current_node_name_ = "READY";
    }
    launch_kind_.store(RunLaunchKind::Idle);
    running_.store(false);
    if (on_state_change_) on_state_change_();
}

} // namespace maaend_lite
