#include "engine/mp4_defragmenter.h"
#include "common/win_helpers.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <unordered_map>
#include <vector>

namespace velodesk {
namespace {

constexpr uint32_t FourCC(const char (&tag)[5]) noexcept {
    return (static_cast<uint32_t>(static_cast<unsigned char>(tag[0])) << 24) |
           (static_cast<uint32_t>(static_cast<unsigned char>(tag[1])) << 16) |
           (static_cast<uint32_t>(static_cast<unsigned char>(tag[2])) << 8) |
           static_cast<uint32_t>(static_cast<unsigned char>(tag[3]));
}

[[nodiscard]] inline uint16_t ReadBE16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

[[nodiscard]] inline uint32_t ReadBE32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

[[nodiscard]] inline uint64_t ReadBE64(const uint8_t* p) noexcept {
    return (static_cast<uint64_t>(ReadBE32(p)) << 32) | ReadBE32(p + 4);
}

inline void WriteBE32(uint8_t* p, uint32_t v) noexcept {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

inline void WriteBE64(uint8_t* p, uint64_t v) noexcept {
    WriteBE32(p, static_cast<uint32_t>(v >> 32));
    WriteBE32(p + 4, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

class WinFile final {
public:
    WinFile() noexcept = default;
    ~WinFile() { Close(); }

    WinFile(const WinFile&) = delete;
    WinFile& operator=(const WinFile&) = delete;

    [[nodiscard]] bool OpenRead(const std::wstring& path, std::wstring* outError = nullptr) {
        Close();
        handle_ = ::CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            if (outError) {
                *outError = L"Cannot open MP4 for reading: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
            }
            return false;
        }
        LARGE_INTEGER li{};
        if (!::GetFileSizeEx(handle_, &li) || li.QuadPart < 0) {
            if (outError) {
                *outError = L"GetFileSizeEx failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
            }
            Close();
            return false;
        }
        size_ = static_cast<uint64_t>(li.QuadPart);
        return true;
    }

    [[nodiscard]] bool OpenWrite(const std::wstring& path, std::wstring* outError = nullptr) {
        Close();
        handle_ = ::CreateFileW(
            path.c_str(),
            GENERIC_WRITE,
            0,
            nullptr,
            CREATE_ALWAYS,
            FILE_ATTRIBUTE_NORMAL,
            nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) {
            if (outError) {
                *outError = L"Cannot create output MP4: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
            }
            return false;
        }
        size_ = 0;
        return true;
    }

    void Flush() const noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::FlushFileBuffers(handle_);
        }
    }

    void Close() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
    }

    [[nodiscard]] uint64_t size() const noexcept { return size_; }

    [[nodiscard]] bool Seek(uint64_t offset) const noexcept {
        LARGE_INTEGER dist{};
        dist.QuadPart = static_cast<LONGLONG>(offset);
        return ::SetFilePointerEx(handle_, dist, nullptr, FILE_BEGIN) != FALSE;
    }

    [[nodiscard]] bool ReadExact(uint64_t offset, void* dst, size_t bytes) const noexcept {
        if (!Seek(offset)) return false;
        auto* out = static_cast<uint8_t*>(dst);
        size_t remaining = bytes;
        while (remaining > 0) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 16u * 1024u * 1024u));
            DWORD read = 0;
            if (!::ReadFile(handle_, out, chunk, &read, nullptr) || read == 0) {
                return false;
            }
            out += read;
            remaining -= read;
        }
        return true;
    }

    [[nodiscard]] bool WriteExact(const void* src, size_t bytes) const noexcept {
        const auto* in = static_cast<const uint8_t*>(src);
        size_t remaining = bytes;
        while (remaining > 0) {
            const DWORD chunk = static_cast<DWORD>(std::min<size_t>(remaining, 16u * 1024u * 1024u));
            DWORD written = 0;
            if (!::WriteFile(handle_, in, chunk, &written, nullptr) || written == 0) {
                return false;
            }
            in += written;
            remaining -= written;
        }
        return true;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

struct BoxHeader {
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t headerSize = 0;
    uint32_t type = 0;

    [[nodiscard]] uint64_t payloadOffset() const noexcept { return offset + headerSize; }
    [[nodiscard]] uint64_t payloadSize() const noexcept { return size >= headerSize ? (size - headerSize) : 0; }
    [[nodiscard]] uint64_t endOffset() const noexcept { return offset + size; }
};

[[nodiscard]] bool ReadFileBoxHeader(const WinFile& file, uint64_t offset, uint64_t limit, BoxHeader& out) noexcept {
    if (offset + 8 > limit) return false;
    uint8_t hdr[16]{};
    if (!file.ReadExact(offset, hdr, 8)) return false;

    const uint32_t size32 = ReadBE32(hdr);
    out.offset = offset;
    out.type = ReadBE32(hdr + 4);
    out.headerSize = 8;

    if (size32 == 1) {
        if (offset + 16 > limit || !file.ReadExact(offset + 8, hdr + 8, 8)) return false;
        out.size = ReadBE64(hdr + 8);
        out.headerSize = 16;
    } else if (size32 == 0) {
        out.size = limit - offset;
    } else {
        out.size = size32;
    }

    return out.size >= out.headerSize && offset <= limit - out.size;
}

[[nodiscard]] bool ReadMemBoxHeader(
    const uint8_t* base,
    size_t offset,
    size_t limit,
    BoxHeader& out) noexcept {

    if (offset + 8 > limit) return false;
    const uint32_t size32 = ReadBE32(base + offset);
    out.offset = offset;
    out.type = ReadBE32(base + offset + 4);
    out.headerSize = 8;

    if (size32 == 1) {
        if (offset + 16 > limit) return false;
        out.size = ReadBE64(base + offset + 8);
        out.headerSize = 16;
    } else if (size32 == 0) {
        out.size = limit - offset;
    } else {
        out.size = size32;
    }

    return out.size >= out.headerSize && out.size <= (limit - offset);
}

class BoxWriter final {
public:
    void WriteBytes(const void* data, size_t len) {
        const auto* ptr = static_cast<const uint8_t*>(data);
        buf_.insert(buf_.end(), ptr, ptr + len);
    }

    void WriteU8(uint8_t v) { buf_.push_back(v); }

    void WriteU32(uint32_t v) {
        uint8_t tmp[4]{};
        WriteBE32(tmp, v);
        WriteBytes(tmp, sizeof(tmp));
    }

    void WriteI32(int32_t v) { WriteU32(static_cast<uint32_t>(v)); }

    void WriteU64(uint64_t v) {
        uint8_t tmp[8]{};
        WriteBE64(tmp, v);
        WriteBytes(tmp, sizeof(tmp));
    }

    void WriteFullBoxHeader(uint8_t version, uint32_t flags) {
        WriteU32((static_cast<uint32_t>(version) << 24) | (flags & 0x00FFFFFFu));
    }

    [[nodiscard]] size_t BeginBox(uint32_t type) {
        const size_t start = buf_.size();
        WriteU32(0);
        WriteU32(type);
        return start;
    }

    void PatchU32(size_t offset, uint32_t v) noexcept {
        WriteBE32(buf_.data() + offset, v);
    }

    void PatchU64(size_t offset, uint64_t v) noexcept {
        WriteBE64(buf_.data() + offset, v);
    }

    void EndBox(size_t startOffset) noexcept {
        const uint32_t sz = static_cast<uint32_t>(buf_.size() - startOffset);
        PatchU32(startOffset, sz);
    }

    [[nodiscard]] const std::vector<uint8_t>& data() const noexcept { return buf_; }
    [[nodiscard]] size_t size() const noexcept { return buf_.size(); }

private:
    std::vector<uint8_t> buf_;
};

struct TrexDefaults {
    uint32_t trackId = 0;
    uint32_t defaultSampleDescIdx = 1;
    uint32_t defaultSampleDuration = 0;
    uint32_t defaultSampleSize = 0;
    uint32_t defaultSampleFlags = 0;
};

struct SampleEntry {
    uint32_t size = 0;
    uint32_t duration = 0;
    int32_t cto = 0;
    bool isSync = false;
};

struct ChunkRun {
    uint64_t srcOffset = 0;
    uint64_t totalBytes = 0;
    uint32_t sampleCount = 0;
};

struct TrackInfo {
    uint32_t trackId = 0;
    uint32_t mdhdTimescale = 1;
    uint32_t handlerType = 0;
    uint32_t defaultSampleDescIdx = 1;

    std::vector<uint8_t> tkhdBox;
    std::vector<uint8_t> mdhdBox;
    std::vector<uint8_t> hdlrBox;
    std::vector<uint8_t> mediaHeaderBox;  // vmhd / smhd / hmhd / nmhd
    std::vector<uint8_t> dinfBox;
    std::vector<uint8_t> stsdBox;

    std::vector<SampleEntry> samples;
    std::vector<ChunkRun> chunks;
    uint64_t totalDuration = 0;
};

struct MvhdInfo {
    uint32_t timescale = 1000;
    std::vector<uint8_t> rawBox;
};

void PatchFullBoxDuration(
    std::vector<uint8_t>& box,
    size_t v0Offset,
    size_t v1Offset,
    uint64_t duration) noexcept {

    if (box.size() < 12) return;
    const uint8_t version = box[8];
    if (version == 0 && box.size() >= v0Offset + 4) {
        const uint32_t d32 = static_cast<uint32_t>(std::min<uint64_t>(duration, std::numeric_limits<uint32_t>::max()));
        WriteBE32(box.data() + v0Offset, d32);
    } else if (version == 1 && box.size() >= v1Offset + 8) {
        WriteBE64(box.data() + v1Offset, duration);
    }
}

[[nodiscard]] bool ParseMoov(
    const uint8_t* moovData,
    size_t moovSize,
    MvhdInfo& outMvhd,
    std::vector<TrackInfo>& outTracks,
    std::unordered_map<uint32_t, TrexDefaults>& outTrex,
    std::wstring* outError) {

    BoxHeader hdr{};
    size_t pos = 0;
    while (pos < moovSize && ReadMemBoxHeader(moovData, pos, moovSize, hdr)) {
        const uint8_t* p = moovData + hdr.payloadOffset();
        const size_t pLen = static_cast<size_t>(hdr.payloadSize());

        if (hdr.type == FourCC("mvhd") && pLen >= 20) {
            outMvhd.rawBox.assign(moovData + hdr.offset, moovData + hdr.endOffset());
            const uint8_t version = p[0];
            if (version == 0 && pLen >= 16) {
                outMvhd.timescale = ReadBE32(p + 12);
            } else if (version == 1 && pLen >= 24) {
                outMvhd.timescale = ReadBE32(p + 20);
            }
            if (outMvhd.timescale == 0) outMvhd.timescale = 1000;
        } else if (hdr.type == FourCC("mvex")) {
            size_t mPos = 0;
            BoxHeader mHdr{};
            while (mPos < pLen && ReadMemBoxHeader(p, mPos, pLen, mHdr)) {
                if (mHdr.type == FourCC("trex") && mHdr.payloadSize() >= 24) {
                    const uint8_t* tp = p + mHdr.payloadOffset();
                    TrexDefaults td{};
                    td.trackId = ReadBE32(tp + 4);
                    td.defaultSampleDescIdx = ReadBE32(tp + 8);
                    td.defaultSampleDuration = ReadBE32(tp + 12);
                    td.defaultSampleSize = ReadBE32(tp + 16);
                    td.defaultSampleFlags = ReadBE32(tp + 20);
                    outTrex[td.trackId] = td;
                }
                mPos = static_cast<size_t>(mHdr.endOffset());
            }
        } else if (hdr.type == FourCC("trak")) {
            TrackInfo tr{};
            size_t tPos = 0;
            BoxHeader tHdr{};
            while (tPos < pLen && ReadMemBoxHeader(p, tPos, pLen, tHdr)) {
                const uint8_t* tp = p + tHdr.payloadOffset();
                const size_t tpLen = static_cast<size_t>(tHdr.payloadSize());

                if (tHdr.type == FourCC("tkhd") && tpLen >= 24) {
                    tr.tkhdBox.assign(p + tHdr.offset, p + tHdr.endOffset());
                    const uint8_t version = tp[0];
                    if (version == 0 && tpLen >= 16) {
                        tr.trackId = ReadBE32(tp + 12);
                    } else if (version == 1 && tpLen >= 24) {
                        tr.trackId = ReadBE32(tp + 20);
                    }
                } else if (tHdr.type == FourCC("mdia")) {
                    size_t dPos = 0;
                    BoxHeader dHdr{};
                    while (dPos < tpLen && ReadMemBoxHeader(tp, dPos, tpLen, dHdr)) {
                        const uint8_t* dp = tp + dHdr.payloadOffset();
                        const size_t dpLen = static_cast<size_t>(dHdr.payloadSize());

                        if (dHdr.type == FourCC("mdhd") && dpLen >= 20) {
                            tr.mdhdBox.assign(tp + dHdr.offset, tp + dHdr.endOffset());
                            const uint8_t version = dp[0];
                            if (version == 0 && dpLen >= 16) {
                                tr.mdhdTimescale = ReadBE32(dp + 12);
                            } else if (version == 1 && dpLen >= 24) {
                                tr.mdhdTimescale = ReadBE32(dp + 20);
                            }
                            if (tr.mdhdTimescale == 0) tr.mdhdTimescale = 1;
                        } else if (dHdr.type == FourCC("hdlr") && dpLen >= 12) {
                            tr.hdlrBox.assign(tp + dHdr.offset, tp + dHdr.endOffset());
                            tr.handlerType = ReadBE32(dp + 8);
                        } else if (dHdr.type == FourCC("minf")) {
                            size_t nPos = 0;
                            BoxHeader nHdr{};
                            while (nPos < dpLen && ReadMemBoxHeader(dp, nPos, dpLen, nHdr)) {
                                if (nHdr.type == FourCC("vmhd") ||
                                    nHdr.type == FourCC("smhd") ||
                                    nHdr.type == FourCC("hmhd") ||
                                    nHdr.type == FourCC("nmhd")) {
                                    tr.mediaHeaderBox.assign(dp + nHdr.offset, dp + nHdr.endOffset());
                                } else if (nHdr.type == FourCC("dinf")) {
                                    tr.dinfBox.assign(dp + nHdr.offset, dp + nHdr.endOffset());
                                } else if (nHdr.type == FourCC("stbl")) {
                                    const uint8_t* sp = dp + nHdr.payloadOffset();
                                    const size_t spLen = static_cast<size_t>(nHdr.payloadSize());
                                    size_t sPos = 0;
                                    BoxHeader sHdr{};
                                    while (sPos < spLen && ReadMemBoxHeader(sp, sPos, spLen, sHdr)) {
                                        if (sHdr.type == FourCC("stsd")) {
                                            tr.stsdBox.assign(sp + sHdr.offset, sp + sHdr.endOffset());
                                        }
                                        sPos = static_cast<size_t>(sHdr.endOffset());
                                    }
                                }
                                nPos = static_cast<size_t>(nHdr.endOffset());
                            }
                        }
                        dPos = static_cast<size_t>(dHdr.endOffset());
                    }
                }
                tPos = static_cast<size_t>(tHdr.endOffset());
            }

            if (tr.trackId != 0 && !tr.stsdBox.empty() && !tr.tkhdBox.empty() && !tr.mdhdBox.empty() && !tr.hdlrBox.empty()) {
                outTracks.push_back(std::move(tr));
            }
        }

        pos = static_cast<size_t>(hdr.endOffset());
    }

    if (outMvhd.rawBox.empty() || outTracks.empty()) {
        if (outError) *outError = L"Invalid fragmented MP4 moov header.";
        return false;
    }
    return true;
}

[[nodiscard]] bool ParseMoofBox(
    const uint8_t* moofData,
    size_t moofSize,
    uint64_t moofFileOffset,
    uint64_t fileSize,
    const std::unordered_map<uint32_t, TrexDefaults>& trexMap,
    std::vector<TrackInfo>& tracks,
    std::vector<std::pair<size_t, ChunkRun>>& outGlobalChunks,
    std::wstring* outError) {

    auto findTrackIndex = [&](uint32_t trackId) -> int {
        for (size_t i = 0; i < tracks.size(); ++i) {
            if (tracks[i].trackId == trackId) return static_cast<int>(i);
        }
        return -1;
    };

    uint64_t implicitTrafOffset = moofFileOffset;
    size_t pos = 0;
    BoxHeader hdr{};
    while (pos < moofSize && ReadMemBoxHeader(moofData, pos, moofSize, hdr)) {
        if (hdr.type == FourCC("traf")) {
            const uint8_t* trafData = moofData + hdr.payloadOffset();
            const size_t trafLen = static_cast<size_t>(hdr.payloadSize());

            int trackIdx = -1;
            uint64_t baseDataOffset = implicitTrafOffset;
            uint32_t defDur = 0;
            uint32_t defSize = 0;
            uint32_t defFlags = 0;
            bool parsedTfhd = false;

            size_t tPos = 0;
            BoxHeader tHdr{};
            uint64_t trunCursor = baseDataOffset;

            while (tPos < trafLen && ReadMemBoxHeader(trafData, tPos, trafLen, tHdr)) {
                const uint8_t* p = trafData + tHdr.payloadOffset();
                const size_t pLen = static_cast<size_t>(tHdr.payloadSize());

                if (tHdr.type == FourCC("tfhd") && pLen >= 8) {
                    const uint32_t flags = ReadBE32(p) & 0x00FFFFFFu;
                    const uint32_t trackId = ReadBE32(p + 4);
                    trackIdx = findTrackIndex(trackId);
                    if (trackIdx >= 0) {
                        auto it = trexMap.find(trackId);
                        if (it != trexMap.end()) {
                            defDur = it->second.defaultSampleDuration;
                            defSize = it->second.defaultSampleSize;
                            defFlags = it->second.defaultSampleFlags;
                        }
                    }

                    size_t off = 8;
                    if (flags & 0x000001u) {
                        if (off + 8 > pLen) return false;
                        baseDataOffset = ReadBE64(p + off);
                        off += 8;
                    } else if (flags & 0x020000u) {
                        baseDataOffset = moofFileOffset;
                    } else {
                        baseDataOffset = implicitTrafOffset;
                    }

                    if (flags & 0x000002u) {
                        if (off + 4 > pLen) return false;
                        const uint32_t descIdx = ReadBE32(p + off);
                        if (trackIdx >= 0 && descIdx != 0) {
                            tracks[static_cast<size_t>(trackIdx)].defaultSampleDescIdx = descIdx;
                        }
                        off += 4;
                    } else if (trackIdx >= 0) {
                        auto it = trexMap.find(trackId);
                        if (it != trexMap.end() && it->second.defaultSampleDescIdx != 0) {
                            tracks[static_cast<size_t>(trackIdx)].defaultSampleDescIdx = it->second.defaultSampleDescIdx;
                        }
                    }
                    if (flags & 0x000008u) {
                        if (off + 4 > pLen) return false;
                        defDur = ReadBE32(p + off);
                        off += 4;
                    }
                    if (flags & 0x000010u) {
                        if (off + 4 > pLen) return false;
                        defSize = ReadBE32(p + off);
                        off += 4;
                    }
                    if (flags & 0x000020u) {
                        if (off + 4 > pLen) return false;
                        defFlags = ReadBE32(p + off);
                        off += 4;
                    }

                    trunCursor = baseDataOffset;
                    parsedTfhd = true;
                } else if (tHdr.type == FourCC("trun") && parsedTfhd && trackIdx >= 0 && pLen >= 8) {
                    const uint8_t version = p[0];
                    const uint32_t flags = ReadBE32(p) & 0x00FFFFFFu;
                    const uint32_t sampleCount = ReadBE32(p + 4);
                    size_t off = 8;

                    uint64_t sampleOffset = trunCursor;
                    if (flags & 0x000001u) {
                        if (off + 4 > pLen) return false;
                        const int32_t relOffset = static_cast<int32_t>(ReadBE32(p + off));
                        off += 4;
                        const int64_t signedTarget = static_cast<int64_t>(baseDataOffset) + static_cast<int64_t>(relOffset);
                        if (signedTarget < 0) {
                            if (outError) *outError = L"Invalid negative MP4 sample data offset.";
                            return false;
                        }
                        sampleOffset = static_cast<uint64_t>(signedTarget);
                    }

                    uint32_t firstSampleFlags = defFlags;
                    const bool hasFirstFlags = (flags & 0x000004u) != 0;
                    if (hasFirstFlags) {
                        if (off + 4 > pLen) return false;
                        firstSampleFlags = ReadBE32(p + off);
                        off += 4;
                    }

                    TrackInfo& tr = tracks[static_cast<size_t>(trackIdx)];
                    ChunkRun chunk{};
                    chunk.srcOffset = sampleOffset;
                    chunk.sampleCount = sampleCount;

                    const bool isVideo = (tr.handlerType == FourCC("vide"));
                    for (uint32_t i = 0; i < sampleCount; ++i) {
                        uint32_t dur = defDur;
                        uint32_t sz = defSize;
                        uint32_t sFlags = (i == 0 && hasFirstFlags) ? firstSampleFlags : defFlags;
                        int32_t cto = 0;

                        if (flags & 0x000100u) {
                            if (off + 4 > pLen) return false;
                            dur = ReadBE32(p + off);
                            off += 4;
                        }
                        if (flags & 0x000200u) {
                            if (off + 4 > pLen) return false;
                            sz = ReadBE32(p + off);
                            off += 4;
                        }
                        if (flags & 0x000400u) {
                            if (off + 4 > pLen) return false;
                            sFlags = ReadBE32(p + off);
                            off += 4;
                        }
                        if (flags & 0x000800u) {
                            if (off + 4 > pLen) return false;
                            static_cast<void>(version);
                            cto = static_cast<int32_t>(ReadBE32(p + off));
                            off += 4;
                        }

                        if (sampleOffset > fileSize || sz > (fileSize - sampleOffset)) {
                            if (outError) *outError = L"Truncated or out-of-range MP4 fragment data.";
                            return false;
                        }

                        const bool isSync = !isVideo || ((sFlags & 0x00010000u) == 0);
                        tr.samples.push_back(SampleEntry{sz, dur, cto, isSync});
                        tr.totalDuration += dur;
                        chunk.totalBytes += sz;
                        sampleOffset += sz;
                    }

                    if (chunk.sampleCount > 0 && chunk.totalBytes > 0) {
                        tr.chunks.push_back(chunk);
                        outGlobalChunks.emplace_back(static_cast<size_t>(trackIdx), chunk);
                    }
                    trunCursor = sampleOffset;
                    implicitTrafOffset = sampleOffset;
                }
                tPos = static_cast<size_t>(tHdr.endOffset());
            }
        }
        pos = static_cast<size_t>(hdr.endOffset());
    }

    return true;
}

void BuildStandardMoov(
    const MvhdInfo& mvhd,
    const std::vector<TrackInfo>& tracks,
    bool useCo64,
    BoxWriter& outMoov,
    std::vector<size_t>& outChunkOffsetTablePos) {

    outChunkOffsetTablePos.assign(tracks.size(), 0);

    uint64_t maxScaledDuration = 0;
    for (const auto& tr : tracks) {
        const uint64_t scaled = (tr.totalDuration * mvhd.timescale + (tr.mdhdTimescale / 2)) / tr.mdhdTimescale;
        maxScaledDuration = std::max(maxScaledDuration, scaled);
    }

    const size_t moovBox = outMoov.BeginBox(FourCC("moov"));

    std::vector<uint8_t> patchedMvhd = mvhd.rawBox;
    PatchFullBoxDuration(patchedMvhd, 24, 32, maxScaledDuration);
    outMoov.WriteBytes(patchedMvhd.data(), patchedMvhd.size());

    for (size_t ti = 0; ti < tracks.size(); ++ti) {
        const TrackInfo& tr = tracks[ti];
        const size_t trakBox = outMoov.BeginBox(FourCC("trak"));

        std::vector<uint8_t> patchedTkhd = tr.tkhdBox;
        const uint64_t scaledTrackDur =
            (tr.totalDuration * mvhd.timescale + (tr.mdhdTimescale / 2)) / tr.mdhdTimescale;
        PatchFullBoxDuration(patchedTkhd, 28, 36, scaledTrackDur);
        outMoov.WriteBytes(patchedTkhd.data(), patchedTkhd.size());

        const size_t mdiaBox = outMoov.BeginBox(FourCC("mdia"));

        std::vector<uint8_t> patchedMdhd = tr.mdhdBox;
        PatchFullBoxDuration(patchedMdhd, 24, 32, tr.totalDuration);
        outMoov.WriteBytes(patchedMdhd.data(), patchedMdhd.size());
        outMoov.WriteBytes(tr.hdlrBox.data(), tr.hdlrBox.size());

        const size_t minfBox = outMoov.BeginBox(FourCC("minf"));
        if (!tr.mediaHeaderBox.empty()) {
            outMoov.WriteBytes(tr.mediaHeaderBox.data(), tr.mediaHeaderBox.size());
        } else if (tr.handlerType == FourCC("vide")) {
            const size_t vmhd = outMoov.BeginBox(FourCC("vmhd"));
            outMoov.WriteFullBoxHeader(0, 1);
            uint8_t zeros[8]{};
            outMoov.WriteBytes(zeros, sizeof(zeros));
            outMoov.EndBox(vmhd);
        } else if (tr.handlerType == FourCC("soun")) {
            const size_t smhd = outMoov.BeginBox(FourCC("smhd"));
            outMoov.WriteFullBoxHeader(0, 0);
            outMoov.WriteU32(0);
            outMoov.EndBox(smhd);
        }

        if (!tr.dinfBox.empty()) {
            outMoov.WriteBytes(tr.dinfBox.data(), tr.dinfBox.size());
        } else {
            const size_t dinf = outMoov.BeginBox(FourCC("dinf"));
            const size_t dref = outMoov.BeginBox(FourCC("dref"));
            outMoov.WriteFullBoxHeader(0, 0);
            outMoov.WriteU32(1);
            const size_t url = outMoov.BeginBox(FourCC("url "));
            outMoov.WriteFullBoxHeader(0, 1);
            outMoov.EndBox(url);
            outMoov.EndBox(dref);
            outMoov.EndBox(dinf);
        }

        const size_t stblBox = outMoov.BeginBox(FourCC("stbl"));
        outMoov.WriteBytes(tr.stsdBox.data(), tr.stsdBox.size());

        // stts (run-length encoded sample durations)
        {
            std::vector<std::pair<uint32_t, uint32_t>> runs;
            for (const auto& s : tr.samples) {
                if (!runs.empty() && runs.back().second == s.duration) {
                    runs.back().first++;
                } else {
                    runs.emplace_back(1u, s.duration);
                }
            }
            const size_t stts = outMoov.BeginBox(FourCC("stts"));
            outMoov.WriteFullBoxHeader(0, 0);
            outMoov.WriteU32(static_cast<uint32_t>(runs.size()));
            for (const auto& [cnt, delta] : runs) {
                outMoov.WriteU32(cnt);
                outMoov.WriteU32(delta);
            }
            outMoov.EndBox(stts);
        }

        // ctts (only if non-zero composition time offsets exist)
        {
            bool hasCto = false;
            bool hasNegativeCto = false;
            for (const auto& s : tr.samples) {
                if (s.cto != 0) hasCto = true;
                if (s.cto < 0) hasNegativeCto = true;
            }
            if (hasCto) {
                std::vector<std::pair<uint32_t, int32_t>> runs;
                for (const auto& s : tr.samples) {
                    if (!runs.empty() && runs.back().second == s.cto) {
                        runs.back().first++;
                    } else {
                        runs.emplace_back(1u, s.cto);
                    }
                }
                const size_t ctts = outMoov.BeginBox(FourCC("ctts"));
                outMoov.WriteFullBoxHeader(hasNegativeCto ? 1 : 0, 0);
                outMoov.WriteU32(static_cast<uint32_t>(runs.size()));
                for (const auto& [cnt, cto] : runs) {
                    outMoov.WriteU32(cnt);
                    outMoov.WriteI32(cto);
                }
                outMoov.EndBox(ctts);
            }
        }

        // stss (sync/IDR keyframes for video track)
        if (tr.handlerType == FourCC("vide")) {
            std::vector<uint32_t> syncIndices;
            bool allSync = true;
            for (size_t i = 0; i < tr.samples.size(); ++i) {
                if (tr.samples[i].isSync) {
                    syncIndices.push_back(static_cast<uint32_t>(i + 1));
                } else {
                    allSync = false;
                }
            }
            if (!allSync && !syncIndices.empty()) {
                const size_t stss = outMoov.BeginBox(FourCC("stss"));
                outMoov.WriteFullBoxHeader(0, 0);
                outMoov.WriteU32(static_cast<uint32_t>(syncIndices.size()));
                for (uint32_t idx : syncIndices) {
                    outMoov.WriteU32(idx);
                }
                outMoov.EndBox(stss);
            }
        }

        // stsc (sample-to-chunk, run-length collapsed by sampleCount)
        {
            std::vector<std::pair<uint32_t, uint32_t>> entries;
            for (size_t ci = 0; ci < tr.chunks.size(); ++ci) {
                const uint32_t cnt = tr.chunks[ci].sampleCount;
                if (entries.empty() || entries.back().second != cnt) {
                    entries.emplace_back(static_cast<uint32_t>(ci + 1), cnt);
                }
            }
            const size_t stsc = outMoov.BeginBox(FourCC("stsc"));
            outMoov.WriteFullBoxHeader(0, 0);
            outMoov.WriteU32(static_cast<uint32_t>(entries.size()));
            for (const auto& [firstChunk, samplesPerChunk] : entries) {
                outMoov.WriteU32(firstChunk);
                outMoov.WriteU32(samplesPerChunk);
                outMoov.WriteU32(tr.defaultSampleDescIdx != 0 ? tr.defaultSampleDescIdx : 1u);
            }
            outMoov.EndBox(stsc);
        }

        // stsz (sample sizes)
        {
            const uint32_t firstSz = tr.samples.empty() ? 0 : tr.samples.front().size;
            const bool uniform = (firstSz > 0) && std::all_of(
                tr.samples.begin(), tr.samples.end(), [firstSz](const SampleEntry& s) { return s.size == firstSz; });

            const size_t stsz = outMoov.BeginBox(FourCC("stsz"));
            outMoov.WriteFullBoxHeader(0, 0);
            outMoov.WriteU32(uniform ? firstSz : 0);
            outMoov.WriteU32(static_cast<uint32_t>(tr.samples.size()));
            if (!uniform) {
                for (const auto& s : tr.samples) {
                    outMoov.WriteU32(s.size);
                }
            }
            outMoov.EndBox(stsz);
        }

        // stco / co64 (chunk offsets, patched in-place once mdat offset is known)
        {
            const size_t stco = outMoov.BeginBox(useCo64 ? FourCC("co64") : FourCC("stco"));
            outMoov.WriteFullBoxHeader(0, 0);
            outMoov.WriteU32(static_cast<uint32_t>(tr.chunks.size()));
            outChunkOffsetTablePos[ti] = outMoov.size();
            for (size_t ci = 0; ci < tr.chunks.size(); ++ci) {
                if (useCo64) {
                    outMoov.WriteU64(0);
                } else {
                    outMoov.WriteU32(0);
                }
            }
            outMoov.EndBox(stco);
        }

        outMoov.EndBox(stblBox);
        outMoov.EndBox(minfBox);
        outMoov.EndBox(mdiaBox);
        outMoov.EndBox(trakBox);
    }

    outMoov.EndBox(moovBox);
}

}  // namespace

bool IsFragmentedMp4(const std::wstring& inputMp4Path) noexcept {
    WinFile file;
    if (!file.OpenRead(inputMp4Path)) {
        return false;
    }

    uint64_t pos = 0;
    const uint64_t fileSize = file.size();
    BoxHeader hdr{};
    bool sawMoof = false;

    while (pos < fileSize && ReadFileBoxHeader(file, pos, fileSize, hdr)) {
        if (hdr.type == FourCC("moof")) {
            sawMoof = true;
            break;
        }
        pos = hdr.endOffset();
    }
    return sawMoof;
}

bool DefragmentMp4Lossless(
    const std::wstring& inputMp4Path,
    const std::wstring& outputMp4Path,
    std::wstring* outError) {

    WinFile inFile;
    if (!inFile.OpenRead(inputMp4Path, outError)) {
        return false;
    }

    const uint64_t fileSize = inFile.size();
    uint64_t pos = 0;
    BoxHeader hdr{};

    MvhdInfo mvhd{};
    std::vector<TrackInfo> tracks;
    std::unordered_map<uint32_t, TrexDefaults> trexMap;
    std::vector<std::pair<size_t, ChunkRun>> globalChunks;
    std::vector<uint8_t> scratchBox;
    bool parsedMoov = false;

    while (pos < fileSize && ReadFileBoxHeader(inFile, pos, fileSize, hdr)) {
        if (hdr.type == FourCC("moov")) {
            if (hdr.size > 64ULL * 1024ULL * 1024ULL) {
                if (outError) *outError = L"MP4 moov header unexpectedly large.";
                return false;
            }
            scratchBox.resize(static_cast<size_t>(hdr.payloadSize()));
            if (!inFile.ReadExact(hdr.payloadOffset(), scratchBox.data(), scratchBox.size())) {
                if (outError) *outError = L"Failed reading MP4 moov header.";
                return false;
            }
            if (!ParseMoov(scratchBox.data(), scratchBox.size(), mvhd, tracks, trexMap, outError)) {
                return false;
            }
            parsedMoov = true;
        } else if (hdr.type == FourCC("moof")) {
            if (!parsedMoov) {
                if (outError) *outError = L"MP4 moof encountered before moov.";
                return false;
            }
            if (hdr.size > 32ULL * 1024ULL * 1024ULL) {
                if (outError) *outError = L"MP4 moof fragment unexpectedly large.";
                return false;
            }
            scratchBox.resize(static_cast<size_t>(hdr.payloadSize()));
            if (!inFile.ReadExact(hdr.payloadOffset(), scratchBox.data(), scratchBox.size())) {
                if (outError) *outError = L"Failed reading MP4 moof fragment.";
                return false;
            }
            if (!ParseMoofBox(
                    scratchBox.data(),
                    scratchBox.size(),
                    hdr.offset,
                    fileSize,
                    trexMap,
                    tracks,
                    globalChunks,
                    outError)) {
                return false;
            }
        }
        pos = hdr.endOffset();
    }

    if (!parsedMoov || globalChunks.empty()) {
        if (outError) *outError = L"No fragmented media chunks found in MP4.";
        return false;
    }

    // Build standard non-fragmented ftyp box ("isom", "iso2", "avc1", "mp41").
    BoxWriter ftypWriter;
    {
        const size_t ftyp = ftypWriter.BeginBox(FourCC("ftyp"));
        ftypWriter.WriteU32(FourCC("isom"));
        ftypWriter.WriteU32(512);
        ftypWriter.WriteU32(FourCC("isom"));
        ftypWriter.WriteU32(FourCC("iso2"));
        ftypWriter.WriteU32(FourCC("avc1"));
        ftypWriter.WriteU32(FourCC("mp41"));
        ftypWriter.EndBox(ftyp);
    }

    uint64_t totalMdatPayload = 0;
    for (const auto& [ti, chunk] : globalChunks) {
        static_cast<void>(ti);
        totalMdatPayload += chunk.totalBytes;
    }

    const bool use64BitMdat = (totalMdatPayload + 8ULL) > std::numeric_limits<uint32_t>::max();
    const uint64_t mdatHeaderSize = use64BitMdat ? 16ULL : 8ULL;

    // Build moov once and patch chunk offsets in-place (rebuilding only if >4GB requires co64).
    BoxWriter moovWriter;
    std::vector<size_t> chunkTableOffsets;
    BuildStandardMoov(mvhd, tracks, false, moovWriter, chunkTableOffsets);
    const uint64_t maxOffset32 = ftypWriter.size() + moovWriter.size() + mdatHeaderSize + totalMdatPayload;
    const bool useCo64 = maxOffset32 > std::numeric_limits<uint32_t>::max();

    if (useCo64) {
        moovWriter = BoxWriter{};
        BuildStandardMoov(mvhd, tracks, true, moovWriter, chunkTableOffsets);
    }

    const uint64_t mdatPayloadStart = ftypWriter.size() + moovWriter.size() + mdatHeaderSize;
    std::vector<size_t> trackEntryIdx(tracks.size(), 0);
    uint64_t chunkCursor = mdatPayloadStart;
    for (const auto& [ti, chunk] : globalChunks) {
        const size_t entryOff = chunkTableOffsets[ti] + trackEntryIdx[ti] * (useCo64 ? 8u : 4u);
        if (useCo64) {
            moovWriter.PatchU64(entryOff, chunkCursor);
        } else {
            moovWriter.PatchU32(entryOff, static_cast<uint32_t>(chunkCursor));
        }
        ++trackEntryIdx[ti];
        chunkCursor += chunk.totalBytes;
    }

    const std::filesystem::path outPath(outputMp4Path);
    if (outPath.has_parent_path()) {
        std::error_code ec;
        std::filesystem::create_directories(outPath.parent_path(), ec);
    }
    const std::wstring tmpPath = outPath.wstring() + L".tmp";

    {
        WinFile outFile;
        if (!outFile.OpenWrite(tmpPath, outError)) {
            return false;
        }

        if (!outFile.WriteExact(ftypWriter.data().data(), ftypWriter.size()) ||
            !outFile.WriteExact(moovWriter.data().data(), moovWriter.size())) {
            if (outError) *outError = L"Failed writing MP4 headers.";
            outFile.Close();
            ::DeleteFileW(tmpPath.c_str());
            return false;
        }

        if (use64BitMdat) {
            uint8_t mdatHdr[16]{};
            WriteBE32(mdatHdr, 1);
            WriteBE32(mdatHdr + 4, FourCC("mdat"));
            WriteBE64(mdatHdr + 8, totalMdatPayload + 16ULL);
            if (!outFile.WriteExact(mdatHdr, sizeof(mdatHdr))) {
                if (outError) *outError = L"Failed writing 64-bit mdat header.";
                outFile.Close();
                ::DeleteFileW(tmpPath.c_str());
                return false;
            }
        } else {
            uint8_t mdatHdr[8]{};
            WriteBE32(mdatHdr, static_cast<uint32_t>(totalMdatPayload + 8ULL));
            WriteBE32(mdatHdr + 4, FourCC("mdat"));
            if (!outFile.WriteExact(mdatHdr, sizeof(mdatHdr))) {
                if (outError) *outError = L"Failed writing mdat header.";
                outFile.Close();
                ::DeleteFileW(tmpPath.c_str());
                return false;
            }
        }

        // Stream media chunks via reusable 1MB buffer to keep memory flat.
        std::vector<uint8_t> copyBuf(1024u * 1024u);
        for (const auto& [ti, chunk] : globalChunks) {
            static_cast<void>(ti);
            uint64_t remaining = chunk.totalBytes;
            uint64_t srcOff = chunk.srcOffset;
            while (remaining > 0) {
                const size_t block = static_cast<size_t>(std::min<uint64_t>(remaining, copyBuf.size()));
                if (!inFile.ReadExact(srcOff, copyBuf.data(), block) ||
                    !outFile.WriteExact(copyBuf.data(), block)) {
                    if (outError) *outError = L"Failed copying MP4 media chunk.";
                    outFile.Close();
                    ::DeleteFileW(tmpPath.c_str());
                    return false;
                }
                srcOff += block;
                remaining -= block;
            }
        }
        outFile.Flush();
    }

    if (!::MoveFileExW(tmpPath.c_str(), outPath.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = ::GetLastError();
        ::DeleteFileW(tmpPath.c_str());
        if (outError) *outError = L"MoveFileExW failed: " + FormatHResult(HRESULT_FROM_WIN32(err));
        return false;
    }

    return true;
}

}  // namespace velodesk
