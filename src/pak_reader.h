#pragma once

#include "pak_format.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace maaend_lite {

class PakReader {
public:
    PakReader() = default;
    ~PakReader();

    PakReader(const PakReader&) = delete;
    PakReader& operator=(const PakReader&) = delete;
    PakReader(PakReader&& other) noexcept;
    PakReader& operator=(PakReader&& other) noexcept;

    bool OpenFile(const wchar_t* path, std::string* err = nullptr);
    void Close();

    bool IsOpen() const noexcept { return base_ != nullptr && size_ >= sizeof(PakHeader); }
    size_t TotalBytes() const noexcept { return size_; }
    const PakHeader* Header() const noexcept {
        return reinterpret_cast<const PakHeader*>(base_);
    }

    bool VerifyChecksums(std::string* err = nullptr) const;

    std::string_view Str(uint32_t offset) const noexcept;
    std::span<const uint32_t> U32Slice(uint32_t first, uint32_t count) const noexcept;

    std::span<const PakGroup> Groups() const noexcept { return SectionSpan<PakGroup>(kSecGroups); }
    std::span<const PakTask> Tasks() const noexcept { return SectionSpan<PakTask>(kSecTasks); }
    std::span<const PakOption> Options() const noexcept { return SectionSpan<PakOption>(kSecOptions); }
    std::span<const PakOptionCase> OptionCases() const noexcept { return SectionSpan<PakOptionCase>(kSecOptionCases); }
    std::span<const PakPreset> Presets() const noexcept { return SectionSpan<PakPreset>(kSecPresets); }
    std::span<const PakPresetItem> PresetItems() const noexcept { return SectionSpan<PakPresetItem>(kSecPresetItems); }
    std::span<const PakNode> Nodes() const noexcept { return SectionSpan<PakNode>(kSecNodes); }
    std::span<const PakImageEntry> Images() const noexcept { return SectionSpan<PakImageEntry>(kSecImages); }
    std::span<const PakBlob> Blobs() const noexcept { return SectionSpan<PakBlob>(kSecBlobs); }
    std::span<const PakWeapon> Weapons() const noexcept { return SectionSpan<PakWeapon>(kSecWeapons); }
    std::span<const PakSkillEntry> Skills() const noexcept { return SectionSpan<PakSkillEntry>(kSecSkills); }

    std::span<const uint8_t> BlobBytes(uint32_t blob_idx) const noexcept;

    const PakNode* FindNode(std::string_view name) const noexcept;
    const PakImageEntry* FindImage(std::string_view rel_path) const noexcept;
    const PakTask* FindTask(std::string_view name, uint32_t* out_idx = nullptr) const noexcept;

    bool ReadDataText(std::string_view data_key, std::string& out_utf8) const;

    static uint32_t ComputeCrc32(const uint8_t* data, size_t len) noexcept;
    static bool InflateZlib(std::span<const uint8_t> zbuf, size_t expected_uncomp, std::vector<uint8_t>& out);

private:
    template <typename T>
    std::span<const T> SectionSpan(PakSectionId id) const noexcept {
        if (!IsOpen()) return {};
        const auto& sd = Header()->sections[id];
        if (static_cast<size_t>(sd.offset) + sd.byte_len > size_) return {};
        if (sd.count * sizeof(T) > sd.byte_len) return {};
        return std::span<const T>(reinterpret_cast<const T*>(base_ + sd.offset), sd.count);
    }

    void* file_handle_ = nullptr;
    void* mapping_handle_ = nullptr;
    const uint8_t* base_ = nullptr;
    size_t size_ = 0;
};

} // namespace maaend_lite
