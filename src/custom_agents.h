#pragma once

#include "pipeline_runner.h"

#include <string>
#include <string_view>

namespace maaend_lite {

struct CustomRecognitionArg {
    uint64_t task_id = 0;
    std::string node_name;
    std::string custom_recognition_name;
    JsonVal param;
    const ImageBuffer* image = nullptr;
    RectI roi{};
};

struct CustomActionArg {
    uint64_t task_id = 0;
    std::string node_name;
    std::string custom_action_name;
    JsonVal param;
    RectI box{};
    RecoResultDetail reco_detail;
};

// Evaluates MaaEnd boolexpr integer/boolean expressions (e.g. "{item_a} + {item_b} >= 10 && !({x} == 0)").
struct BoolExprValue {
    bool is_bool = false;
    bool bool_val = false;
    int64_t int_val = 0;

    bool Truthy() const noexcept { return is_bool ? bool_val : (int_val != 0); }
};

bool EvaluateBoolExpr(std::string_view expr,
                      const std::function<bool(std::string_view, int64_t&)>& var_resolver,
                      BoolExprValue& out_val,
                      std::string* err_out = nullptr);

// Extracts integer quantities from OCR text (supports commas, +Lv, "1.38万", "12k", etc.).
bool ExtractOcrNumber(std::string_view text, int64_t& out_num) noexcept;

class CustomAgentState {
public:
    CustomAgentState(const PakReader& pak, const EssenceFilterEngine& ef);
    ~CustomAgentState();

    bool RunRecognition(PipelineContext& ctx,
                        const CustomRecognitionArg& arg,
                        RecoResultDetail& out_res);

    bool RunAction(PipelineContext& ctx,
                   const CustomActionArg& arg);

    // Direct IMS accessors for unit tests & UI inspection
    void SetImsQuantity(std::string_view item_id, int64_t qty, bool mark_synced = false);
    int64_t GetImsQuantity(std::string_view item_id) const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace maaend_lite
