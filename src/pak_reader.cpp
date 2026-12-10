#include "pak_reader.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>

namespace maaend_lite {

namespace {

constexpr std::array<uint32_t, 256> MakeCrcTable() {
    std::array<uint32_t, 256> table{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        table[i] = c;
    }
    return table;
}

constexpr auto kCrcTable = MakeCrcTable();

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t byte_pos = 0;
    uint32_t bit_buf = 0;
    int bit_cnt = 0;

    bool EnsureBits(int n) {
        while (bit_cnt < n) {
            if (byte_pos >= size) return false;
            bit_buf |= static_cast<uint32_t>(data[byte_pos++]) << bit_cnt;
            bit_cnt += 8;
        }
        return true;
    }

    uint32_t PeekBits(int n) const {
        return bit_buf & ((1u << n) - 1u);
    }

    void DropBits(int n) {
        bit_buf >>= n;
        bit_cnt -= n;
    }

    bool ReadBits(int n, uint32_t& out) {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (!EnsureBits(n)) return false;
        out = PeekBits(n);
        DropBits(n);
        return true;
    }

    void AlignByte() {
        int drop = bit_cnt & 7;
        DropBits(drop);
    }
};

struct HuffTree {
    static constexpr int kMaxBits = 15;
    std::array<uint16_t, kMaxBits + 1> counts{};
    std::array<uint16_t, 320> symbols{};

    bool Build(const uint8_t* lengths, size_t num_syms) {
        counts.fill(0);
        for (size_t i = 0; i < num_syms; ++i) {
            if (lengths[i] > kMaxBits) return false;
            if (lengths[i] > 0) counts[lengths[i]]++;
        }
        std::array<uint16_t, kMaxBits + 1> offs{};
        uint16_t sum = 0;
        for (int b = 1; b <= kMaxBits; ++b) {
            offs[b] = sum;
            sum = static_cast<uint16_t>(sum + counts[b]);
        }
        for (size_t i = 0; i < num_syms; ++i) {
            uint8_t len = lengths[i];
            if (len != 0) {
                symbols[offs[len]++] = static_cast<uint16_t>(i);
            }
        }
        return true;
    }

    bool Decode(BitReader& br, uint16_t& sym) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!br.ReadBits(1, bit)) return false;
            code |= static_cast<int>(bit);
            int cnt = counts[len];
            if (code - cnt < first) {
                sym = symbols[index + (code - first)];
                return true;
            }
            index += cnt;
            first += cnt;
            first <<= 1;
            code <<= 1;
        }
        return false;
    }
};

} // namespace

PakReader::~PakReader() {
    Close();
}

PakReader::PakReader(PakReader&& other) noexcept
    : file_handle_(other.file_handle_),
      mapping_handle_(other.mapping_handle_),
      base_(other.base_),
      size_(other.size_) {
    other.file_handle_ = nullptr;
    other.mapping_handle_ = nullptr;
    other.base_ = nullptr;
    other.size_ = 0;
}

PakReader& PakReader::operator=(PakReader&& other) noexcept {
    if (this != &other) {
        Close();
        file_handle_ = other.file_handle_;
        mapping_handle_ = other.mapping_handle_;
        base_ = other.base_;
        size_ = other.size_;
        other.file_handle_ = nullptr;
        other.mapping_handle_ = nullptr;
        other.base_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

bool PakReader::OpenFile(const wchar_t* path, std::string* err) {
    Close();
    HANDLE hf = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        if (err) *err = "CreateFileW failed for pak";
        return false;
    }
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(hf, &li) || li.QuadPart < static_cast<LONGLONG>(sizeof(PakHeader))) {
        CloseHandle(hf);
        if (err) *err = "Invalid pak file size";
        return false;
    }
    HANDLE hm = CreateFileMappingW(hf, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hm) {
        CloseHandle(hf);
        if (err) *err = "CreateFileMappingW failed";
        return false;
    }
    const void* view = MapViewOfFile(hm, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(hm);
        CloseHandle(hf);
        if (err) *err = "MapViewOfFile failed";
        return false;
    }

    file_handle_ = hf;
    mapping_handle_ = hm;
    base_ = static_cast<const uint8_t*>(view);
    size_ = static_cast<size_t>(li.QuadPart);

    const auto* hdr = Header();
    if (std::memcmp(hdr->magic, kPakMagic, 4) != 0 || hdr->version != kPakVersion ||
        hdr->total_bytes != size_) {
        Close();
        if (err) *err = "MEPK header magic/version/size mismatch (expected MEPK v2)";
        return false;
    }

    const uint32_t calc_hdr_crc = ComputeCrc32(base_, offsetof(PakHeader, header_crc32));
    if (calc_hdr_crc != hdr->header_crc32) {
        Close();
        if (err) *err = "MEPK header CRC32 mismatch";
        return false;
    }
    return true;
}

void PakReader::Close() {
    if (base_) {
        UnmapViewOfFile(base_);
        base_ = nullptr;
    }
    if (mapping_handle_) {
        CloseHandle(static_cast<HANDLE>(mapping_handle_));
        mapping_handle_ = nullptr;
    }
    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    size_ = 0;
}

bool PakReader::VerifyChecksums(std::string* err) const {
    if (!IsOpen()) {
        if (err) *err = "PakReader not open";
        return false;
    }
    const auto* hdr = Header();
    const uint32_t hdr_crc = ComputeCrc32(base_, offsetof(PakHeader, header_crc32));
    if (hdr_crc != hdr->header_crc32) {
        if (err) *err = "Header CRC32 mismatch";
        return false;
    }
    const uint32_t body_crc = ComputeCrc32(base_ + sizeof(PakHeader), size_ - sizeof(PakHeader));
    if (body_crc != hdr->payload_crc32) {
        if (err) *err = "Payload CRC32 mismatch";
        return false;
    }
    return true;
}

std::string_view PakReader::Str(uint32_t offset) const noexcept {
    if (!IsOpen()) return {};
    const auto& sd = Header()->sections[kSecStrings];
    if (offset >= sd.byte_len || static_cast<size_t>(sd.offset) + sd.byte_len > size_) return {};
    const char* ptr = reinterpret_cast<const char*>(base_ + sd.offset + offset);
    const size_t max_len = sd.byte_len - offset;
    const void* nul = std::memchr(ptr, '\0', max_len);
    if (!nul) return {};
    return std::string_view(ptr, static_cast<const char*>(nul) - ptr);
}

std::span<const uint32_t> PakReader::U32Slice(uint32_t first, uint32_t count) const noexcept {
    auto all = SectionSpan<uint32_t>(kSecU32List);
    if (static_cast<size_t>(first) + count > all.size()) return {};
    return all.subspan(first, count);
}

std::span<const uint8_t> PakReader::BlobBytes(uint32_t blob_idx) const noexcept {
    auto blobs = Blobs();
    if (blob_idx >= blobs.size()) return {};
    const auto& b = blobs[blob_idx];
    const auto& data_sec = Header()->sections[kSecBlobData];
    if (static_cast<size_t>(b.data_off) + b.data_len > data_sec.byte_len) return {};
    if (static_cast<size_t>(data_sec.offset) + data_sec.byte_len > size_) return {};
    return std::span<const uint8_t>(base_ + data_sec.offset + b.data_off, b.data_len);
}

const PakNode* PakReader::FindNode(std::string_view name) const noexcept {
    auto nodes = Nodes();
    auto it = std::lower_bound(nodes.begin(), nodes.end(), name,
                               [this](const PakNode& n, std::string_view key) {
                                   return Str(n.name_s) < key;
                               });
    if (it != nodes.end() && Str(it->name_s) == name) {
        return &(*it);
    }
    return nullptr;
}

const PakImageEntry* PakReader::FindImage(std::string_view rel_path) const noexcept {
    std::string norm;
    std::string_view query = rel_path;
    if (query.starts_with("resource/image/")) {
        query.remove_prefix(15);
    } else if (query.starts_with("./resource/image/")) {
        query.remove_prefix(17);
    }
    if (query.find('\\') != std::string_view::npos) {
        norm.assign(query);
        std::replace(norm.begin(), norm.end(), '\\', '/');
        query = norm;
    }
    auto imgs = Images();
    auto it = std::lower_bound(imgs.begin(), imgs.end(), query,
                               [this](const PakImageEntry& im, std::string_view key) {
                                   return Str(im.path_s) < key;
                               });
    if (it != imgs.end() && Str(it->path_s) == query) {
        return &(*it);
    }
    return nullptr;
}

const PakTask* PakReader::FindTask(std::string_view name, uint32_t* out_idx) const noexcept {
    auto tasks = Tasks();
    for (uint32_t i = 0; i < tasks.size(); ++i) {
        if (Str(tasks[i].name_s) == name) {
            if (out_idx) *out_idx = i;
            return &tasks[i];
        }
    }
    return nullptr;
}

bool PakReader::ReadDataText(std::string_view data_key, std::string& out_utf8) const {
    out_utf8.clear();
    if (!IsOpen()) return false;

    const PakImageEntry* entry = FindImage(data_key);
    if (!entry) {
        std::string full_key;
        if (!data_key.starts_with("__data__/")) {
            full_key = "__data__/";
            full_key.append(data_key);
        } else {
            full_key.assign(data_key);
        }
        if (!full_key.ends_with(".zlib")) {
            full_key.append(".zlib");
        }
        entry = FindImage(full_key);
    }
    if (!entry || entry->format_kind != 2 || entry->blob_idx >= Blobs().size()) {
        return false;
    }
    const auto& blob = Blobs()[entry->blob_idx];
    std::vector<uint8_t> raw;
    if (!InflateZlib(BlobBytes(entry->blob_idx), blob.uncomp_len, raw)) {
        return false;
    }
    out_utf8.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    return true;
}

uint32_t PakReader::ComputeCrc32(const uint8_t* data, size_t len) noexcept {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        c = kCrcTable[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

bool PakReader::InflateZlib(std::span<const uint8_t> zbuf, size_t expected_uncomp, std::vector<uint8_t>& out) {
    if (zbuf.size() < 6) return false;
    const uint8_t cmf = zbuf[0];
    const uint8_t flg = zbuf[1];
    if ((cmf & 0x0Fu) != 8u || (((static_cast<uint32_t>(cmf) << 8) | flg) % 31u) != 0u || (flg & 0x20u) != 0u) {
        return false;
    }

    out.clear();
    out.reserve(expected_uncomp ? expected_uncomp : zbuf.size() * 4);

    BitReader br{zbuf.data() + 2, zbuf.size() - 6, 0, 0, 0};

    static constexpr int kLenBase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr int kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr int kDistBase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr int kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static constexpr int kClOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype)) return false;
        if (btype == 0) {
            br.AlignByte();
            uint32_t len = 0, nlen = 0;
            if (!br.ReadBits(16, len) || !br.ReadBits(16, nlen)) return false;
            if ((len ^ 0xFFFFu) != nlen) return false;
            if (br.byte_pos + len > br.size) return false;
            out.insert(out.end(), br.data + br.byte_pos, br.data + br.byte_pos + len);
            br.byte_pos += len;
        } else if (btype == 1 || btype == 2) {
            HuffTree lit_tree{}, dist_tree{};
            if (btype == 1) {
                std::array<uint8_t, 288> lit_lens{};
                for (int i = 0; i <= 143; ++i) lit_lens[i] = 8;
                for (int i = 144; i <= 255; ++i) lit_lens[i] = 9;
                for (int i = 256; i <= 279; ++i) lit_lens[i] = 7;
                for (int i = 280; i <= 287; ++i) lit_lens[i] = 8;
                std::array<uint8_t, 32> dist_lens{};
                dist_lens.fill(5);
                lit_tree.Build(lit_lens.data(), lit_lens.size());
                dist_tree.Build(dist_lens.data(), dist_lens.size());
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen)) return false;
                hlit += 257;
                hdist += 1;
                hclen += 4;
                std::array<uint8_t, 19> cl_lens{};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!br.ReadBits(3, v)) return false;
                    cl_lens[kClOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTree cl_tree{};
                if (!cl_tree.Build(cl_lens.data(), cl_lens.size())) return false;

                std::array<uint8_t, 320> lens{};
                uint32_t idx = 0;
                const uint32_t total = hlit + hdist;
                while (idx < total) {
                    uint16_t sym = 0;
                    if (!cl_tree.Decode(br, sym)) return false;
                    if (sym < 16) {
                        lens[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        uint32_t rep = 0;
                        if (!br.ReadBits(2, rep)) return false;
                        rep += 3;
                        const uint8_t prev = lens[idx - 1];
                        while (rep-- && idx < total) lens[idx++] = prev;
                    } else if (sym == 17 || sym == 18) {
                        uint32_t rep = 0;
                        if (!br.ReadBits(sym == 17 ? 3 : 7, rep)) return false;
                        rep += (sym == 17 ? 3 : 11);
                        while (rep-- && idx < total) lens[idx++] = 0;
                    } else {
                        return false;
                    }
                }
                if (!lit_tree.Build(lens.data(), hlit) || !dist_tree.Build(lens.data() + hlit, hdist)) {
                    return false;
                }
            }

            for (;;) {
                uint16_t sym = 0;
                if (!lit_tree.Decode(br, sym)) return false;
                if (sym < 256) {
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else {
                    const int lidx = static_cast<int>(sym) - 257;
                    if (lidx < 0 || lidx >= 29) return false;
                    uint32_t lextra = 0;
                    if (!br.ReadBits(kLenExtra[lidx], lextra)) return false;
                    const size_t match_len = static_cast<size_t>(kLenBase[lidx] + lextra);

                    uint16_t dsym = 0;
                    if (!dist_tree.Decode(br, dsym) || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (!br.ReadBits(kDistExtra[dsym], dextra)) return false;
                    const size_t dist = static_cast<size_t>(kDistBase[dsym] + dextra);
                    if (dist == 0 || dist > out.size()) return false;

                    for (size_t k = 0; k < match_len; ++k) {
                        out.push_back(out[out.size() - dist]);
                    }
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);

    return expected_uncomp == 0 || out.size() == expected_uncomp;
}

} // namespace maaend_lite
