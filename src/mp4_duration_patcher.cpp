#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "mp4_duration_patcher.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <vector>

namespace
{
    struct Box
    {
        std::uint64_t start = 0;
        std::uint64_t size = 0;
        std::uint64_t header = 0;
        std::array<char, 4> type{};
        std::uint64_t End() const { return start + size; }
        std::uint64_t Payload() const { return start + header; }
    };

    struct Patch
    {
        std::uint64_t offset = 0;
        std::uint64_t value = 0;
        bool wide = false;
    };

    bool ReadAt(HANDLE file, std::uint64_t offset, void* data, DWORD size)
    {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
            return false;
        DWORD read = 0;
        return ReadFile(file, data, size, &read, nullptr) && read == size;
    }

    bool WriteAt(HANDLE file, std::uint64_t offset, const void* data, DWORD size)
    {
        LARGE_INTEGER position{};
        position.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
            return false;
        DWORD written = 0;
        return WriteFile(file, data, size, &written, nullptr) && written == size;
    }

    std::uint32_t ReadU32(const std::uint8_t* p)
    {
        return (static_cast<std::uint32_t>(p[0]) << 24) |
            (static_cast<std::uint32_t>(p[1]) << 16) |
            (static_cast<std::uint32_t>(p[2]) << 8) |
            static_cast<std::uint32_t>(p[3]);
    }

    std::uint64_t ReadU64(const std::uint8_t* p)
    {
        return (static_cast<std::uint64_t>(ReadU32(p)) << 32) |
            ReadU32(p + 4);
    }

    void StoreU32(std::uint8_t* p, std::uint32_t value)
    {
        p[0] = static_cast<std::uint8_t>(value >> 24);
        p[1] = static_cast<std::uint8_t>(value >> 16);
        p[2] = static_cast<std::uint8_t>(value >> 8);
        p[3] = static_cast<std::uint8_t>(value);
    }

    void StoreU64(std::uint8_t* p, std::uint64_t value)
    {
        StoreU32(p, static_cast<std::uint32_t>(value >> 32));
        StoreU32(p + 4, static_cast<std::uint32_t>(value));
    }

    bool ReadBox(HANDLE file, std::uint64_t position,
        std::uint64_t parentEnd, Box& box)
    {
        if (position > parentEnd || parentEnd - position < 8)
            return false;

        std::array<std::uint8_t, 16> header{};
        if (!ReadAt(file, position, header.data(), 8))
            return false;

        const std::uint32_t size32 = ReadU32(header.data());
        box.start = position;
        for (std::size_t i = 0; i < box.type.size(); ++i)
            box.type[i] = static_cast<char>(header[4 + i]);

        if (size32 == 1)
        {
            if (parentEnd - position < 16 ||
                !ReadAt(file, position + 8, header.data() + 8, 8))
                return false;
            box.size = ReadU64(header.data() + 8);
            box.header = 16;
        }
        else
        {
            box.size = size32 == 0 ? parentEnd - position : size32;
            box.header = 8;
        }

        return box.size >= box.header &&
            box.size <= parentEnd - position;
    }

    bool IsType(const Box& box, const char (&type)[5])
    {
        return box.type[0] == type[0] && box.type[1] == type[1] &&
            box.type[2] == type[2] && box.type[3] == type[3];
    }

    bool FindUniqueChild(HANDLE file, const Box& parent,
        const char (&type)[5], Box& found)
    {
        bool haveFound = false;
        std::uint64_t position = parent.Payload();
        while (position < parent.End())
        {
            Box child;
            if (!ReadBox(file, position, parent.End(), child))
                return false;
            if (IsType(child, type))
            {
                if (haveFound)
                    return false;
                found = child;
                haveFound = true;
            }
            position = child.End();
        }
        return haveFound;
    }

    bool ReadVersion(HANDLE file, const Box& box, std::uint8_t& version)
    {
        return ReadAt(file, box.Payload(), &version, 1) &&
            (version == 0 || version == 1);
    }

    bool ReadTrackDurationField(HANDLE file, const Box& trackHeader,
        std::uint64_t& offset, bool& wide)
    {
        std::uint8_t version = 0;
        if (!ReadVersion(file, trackHeader, version))
            return false;

        wide = version == 1;
        offset = trackHeader.Payload() + (wide ? 28u : 20u);
        const std::uint64_t fieldSize = wide ? 8u : 4u;
        return offset <= trackHeader.End() &&
            fieldSize <= trackHeader.End() - offset;
    }

    bool ReadMovieTimescale(HANDLE file, const Box& movieHeader,
        std::uint32_t& timescale, std::uint64_t& durationOffset,
        bool& durationWide)
    {
        std::uint8_t version = 0;
        if (!ReadVersion(file, movieHeader, version))
            return false;

        const std::uint64_t payload = movieHeader.Payload();
        const std::uint64_t timescaleOffset = payload + (version == 0 ? 12u : 20u);
        durationOffset = payload + (version == 0 ? 16u : 24u);
        durationWide = version == 1;

        const std::uint64_t durationSize = durationWide ? 8u : 4u;
        if (timescaleOffset > movieHeader.End() ||
            4u > movieHeader.End() - timescaleOffset ||
            durationOffset > movieHeader.End() ||
            durationSize > movieHeader.End() - durationOffset)
            return false;
        std::array<std::uint8_t, 4> bytes{};
        if (!ReadAt(file, timescaleOffset, bytes.data(), 4))
            return false;
        timescale = ReadU32(bytes.data());
        return timescale > 0;
    }

    bool ReadDurationValue(HANDLE file, std::uint64_t offset,
        bool wide, std::uint64_t& value)
    {
        std::array<std::uint8_t, 8> bytes{};
        const DWORD size = wide ? 8u : 4u;
        if (!ReadAt(file, offset, bytes.data(), size))
            return false;
        value = wide ? ReadU64(bytes.data()) : ReadU32(bytes.data());
        return true;
    }

    bool ReadHandlerType(HANDLE file, const Box& media, std::array<char, 4>& type)
    {
        Box handler;
        if (!FindUniqueChild(file, media, "hdlr", handler))
            return false;

        std::array<std::uint8_t, 4> bytes{};
        const std::uint64_t handlerOffset = handler.Payload() + 8u;
        if (handlerOffset > handler.End() || 4u > handler.End() - handlerOffset ||
            !ReadAt(file, handlerOffset, bytes.data(), 4))
            return false;
        for (std::size_t i = 0; i < type.size(); ++i)
            type[i] = static_cast<char>(bytes[i]);
        return true;
    }

    bool ReadEditList(HANDLE file, const Box& editList,
        std::uint64_t& totalDuration, std::uint64_t& emptyDuration,
        std::uint64_t& mediaDurationOffset, bool& mediaDurationWide)
    {
        std::uint8_t version = 0;
        if (!ReadVersion(file, editList, version))
            return false;

        std::array<std::uint8_t, 8> header{};
        if (!ReadAt(file, editList.Payload(), header.data(), header.size()))
            return false;
        const std::uint32_t count = ReadU32(header.data() + 4);
        const std::uint64_t entrySize = version == 0 ? 12u : 20u;
        if (count == 0 || count > 2 ||
            editList.size != editList.header + 8u +
                static_cast<std::uint64_t>(count) * entrySize)
            return false;

        totalDuration = 0;
        emptyDuration = 0;
        unsigned int mediaEntries = 0;
        const std::uint64_t entries = editList.Payload() + 8u;

        for (std::uint32_t i = 0; i < count; ++i)
        {
            const std::uint64_t entry = entries +
                static_cast<std::uint64_t>(i) * entrySize;
            std::array<std::uint8_t, 20> bytes{};
            if (!ReadAt(file, entry, bytes.data(),
                static_cast<DWORD>(entrySize)))
                return false;

            const std::uint64_t duration = version == 0
                ? ReadU32(bytes.data()) : ReadU64(bytes.data());
            const std::int64_t mediaTime = version == 0
                ? static_cast<std::int32_t>(ReadU32(bytes.data() + 4))
                : static_cast<std::int64_t>(ReadU64(bytes.data() + 8));
            const std::uint32_t mediaRate = version == 0
                ? ReadU32(bytes.data() + 8) : ReadU32(bytes.data() + 16);

            if (mediaRate != 0x00010000u ||
                duration > std::numeric_limits<std::uint64_t>::max() - totalDuration)
                return false;
            totalDuration += duration;

            if (mediaTime == -1)
            {
                if (duration > std::numeric_limits<std::uint64_t>::max() - emptyDuration)
                    return false;
                emptyDuration += duration;
            }
            else
            {
                if (mediaTime < 0 || ++mediaEntries != 1)
                    return false;
                mediaDurationOffset = entry;
                mediaDurationWide = version == 1;
            }
        }

        return mediaEntries == 1 && totalDuration >= emptyDuration;
    }

    bool AddDurationPatch(std::vector<Patch>& patches,
        std::uint64_t offset, bool wide, std::uint64_t value)
    {
        if (!wide && value > UINT32_MAX)
            return false;
        patches.push_back({ offset, value, wide });
        return true;
    }

    bool PatchFile(HANDLE file, std::uint32_t expectedMovieTimescale,
        std::uint64_t targetDuration, std::wstring& error)
    {
        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart <= 0)
        {
            error = L"一時MP4のファイルサイズを取得できません。";
            return false;
        }

        const std::uint64_t endOfFile =
            static_cast<std::uint64_t>(fileSize.QuadPart);
        Box movie;
        bool haveMovie = false;
        std::uint64_t position = 0;
        while (position < endOfFile)
        {
            Box top;
            if (!ReadBox(file, position, endOfFile, top))
            {
                error = L"MP4のトップレベル構造を解析できません。";
                return false;
            }
            if (IsType(top, "moov"))
            {
                if (haveMovie)
                {
                    error = L"MP4に複数のmoovボックスがあります。";
                    return false;
                }
                movie = top;
                haveMovie = true;
            }
            position = top.End();
        }
        if (!haveMovie)
        {
            error = L"MP4のmoovボックスが見つかりません。";
            return false;
        }

        Box movieHeader;
        if (!FindUniqueChild(file, movie, "mvhd", movieHeader))
        {
            error = L"MP4のmvhdボックスを確認できません。";
            return false;
        }

        std::uint32_t movieTimescale = 0;
        std::uint64_t movieDurationOffset = 0;
        bool movieDurationWide = false;
        if (!ReadMovieTimescale(file, movieHeader, movieTimescale,
            movieDurationOffset, movieDurationWide) ||
            movieTimescale != expectedMovieTimescale)
        {
            error = L"MP4の映画時間単位が想定と一致しません。";
            return false;
        }

        std::vector<Patch> patches;
        std::uint64_t maximumTrackDuration = 0;
        unsigned int videoTracks = 0;
        unsigned int audioTracks = 0;
        position = movie.Payload();

        while (position < movie.End())
        {
            Box child;
            if (!ReadBox(file, position, movie.End(), child))
            {
                error = L"MP4のmoov内部を解析できません。";
                return false;
            }
            position = child.End();
            if (!IsType(child, "trak"))
                continue;

            Box trackHeader, media, editBox, editList;
            if (!FindUniqueChild(file, child, "tkhd", trackHeader) ||
                !FindUniqueChild(file, child, "mdia", media) ||
                !FindUniqueChild(file, child, "edts", editBox) ||
                !FindUniqueChild(file, editBox, "elst", editList))
            {
                error = L"映像または音声トラックの編集情報が不足しています。";
                return false;
            }

            std::array<char, 4> handler{};
            if (!ReadHandlerType(file, media, handler))
            {
                error = L"MP4トラックの種類を確認できません。";
                return false;
            }

            std::uint64_t existingDuration = 0;
            std::uint64_t emptyDuration = 0;
            std::uint64_t mediaDurationOffset = 0;
            bool mediaDurationWide = false;
            if (!ReadEditList(file, editList, existingDuration, emptyDuration,
                mediaDurationOffset, mediaDurationWide))
            {
                error = L"MP4の編集リスト形式が想定外です。";
                return false;
            }

            std::uint64_t desiredDuration = 0;
            if (handler == std::array<char, 4>{ 'v', 'i', 'd', 'e' })
            {
                ++videoTracks;
                desiredDuration = targetDuration;
            }
            else if (handler == std::array<char, 4>{ 's', 'o', 'u', 'n' })
            {
                ++audioTracks;
                desiredDuration = std::min(existingDuration, targetDuration);
            }
            else
            {
                error = L"想定外のMP4トラックが含まれています。";
                return false;
            }

            if (desiredDuration <= emptyDuration)
            {
                error = L"MP4の編集リストに有効な再生区間がありません。";
                return false;
            }

            const std::uint64_t mediaDuration = desiredDuration - emptyDuration;
            std::uint64_t trackDurationOffset = 0;
            bool trackDurationWide = false;
            if (!ReadTrackDurationField(file, trackHeader,
                trackDurationOffset, trackDurationWide) ||
                !AddDurationPatch(patches, mediaDurationOffset,
                    mediaDurationWide, mediaDuration) ||
                !AddDurationPatch(patches, trackDurationOffset,
                    trackDurationWide, desiredDuration))
            {
                error = L"MP4トラックの再生時間を安全に表現できません。";
                return false;
            }

            maximumTrackDuration = std::max(maximumTrackDuration, desiredDuration);
        }

        if (videoTracks != 1 || audioTracks > 1 || maximumTrackDuration == 0 ||
            !AddDurationPatch(patches, movieDurationOffset,
                movieDurationWide, maximumTrackDuration))
        {
            error = L"MP4の映像・音声トラック構成が想定と一致しません。";
            return false;
        }

        for (const Patch& patch : patches)
        {
            std::array<std::uint8_t, 8> bytes{};
            if (patch.wide)
                StoreU64(bytes.data(), patch.value);
            else
                StoreU32(bytes.data(), static_cast<std::uint32_t>(patch.value));

            if (!WriteAt(file, patch.offset, bytes.data(), patch.wide ? 8u : 4u))
            {
                error = L"MP4の再生時間情報を書き換えられません。";
                return false;
            }
        }

        if (!FlushFileBuffers(file))
        {
            error = L"MP4の再生時間情報をディスクへ確定できません。";
            return false;
        }
        return true;
    }

    bool VerifyPatchedFile(HANDLE file, std::uint32_t expectedMovieTimescale,
        std::uint64_t targetDuration, std::wstring& error)
    {
        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(file, &fileSize) || fileSize.QuadPart <= 0) {
            error = L"保存後のMP4サイズを取得できません。";
            return false;
        }
        const std::uint64_t endOfFile = static_cast<std::uint64_t>(fileSize.QuadPart);
        Box movie;
        bool haveMovie = false;
        for (std::uint64_t position = 0; position < endOfFile;) {
            Box top;
            if (!ReadBox(file, position, endOfFile, top)) {
                error = L"保存後のMP4構造を再確認できません。";
                return false;
            }
            if (IsType(top, "moov")) {
                if (haveMovie) {
                    error = L"保存後のMP4に複数のmoovボックスがあります。";
                    return false;
                }
                movie = top;
                haveMovie = true;
            }
            position = top.End();
        }
        if (!haveMovie) {
            error = L"保存後のMP4にmoovボックスがありません。";
            return false;
        }

        Box movieHeader;
        std::uint32_t movieTimescale = 0;
        std::uint64_t movieDurationOffset = 0, movieDuration = 0;
        bool movieDurationWide = false;
        if (!FindUniqueChild(file, movie, "mvhd", movieHeader) ||
            !ReadMovieTimescale(file, movieHeader, movieTimescale,
                movieDurationOffset, movieDurationWide) ||
            movieTimescale != expectedMovieTimescale ||
            !ReadDurationValue(file, movieDurationOffset,
                movieDurationWide, movieDuration)) {
            error = L"保存後のMP4全体の再生時間情報を確認できません。";
            return false;
        }

        std::uint64_t maximumTrackDuration = 0;
        unsigned int videoTracks = 0, audioTracks = 0;
        for (std::uint64_t position = movie.Payload(); position < movie.End();) {
            Box child;
            if (!ReadBox(file, position, movie.End(), child)) {
                error = L"保存後のMP4トラック構造を解析できません。";
                return false;
            }
            position = child.End();
            if (!IsType(child, "trak"))
                continue;

            Box trackHeader, media, editBox, editList;
            std::array<char, 4> handler{};
            std::uint64_t editDuration = 0, emptyDuration = 0;
            std::uint64_t mediaDurationOffset = 0, trackDurationOffset = 0;
            std::uint64_t trackDuration = 0, mediaDuration = 0;
            bool mediaDurationWide = false, trackDurationWide = false;
            if (!FindUniqueChild(file, child, "tkhd", trackHeader) ||
                !FindUniqueChild(file, child, "mdia", media) ||
                !FindUniqueChild(file, child, "edts", editBox) ||
                !FindUniqueChild(file, editBox, "elst", editList) ||
                !ReadHandlerType(file, media, handler) ||
                !ReadEditList(file, editList, editDuration, emptyDuration,
                    mediaDurationOffset, mediaDurationWide) ||
                !ReadTrackDurationField(file, trackHeader,
                    trackDurationOffset, trackDurationWide) ||
                !ReadDurationValue(file, trackDurationOffset,
                    trackDurationWide, trackDuration) ||
                !ReadDurationValue(file, mediaDurationOffset,
                    mediaDurationWide, mediaDuration)) {
                error = L"保存後の映像・音声トラックの再生時間情報を確認できません。";
                return false;
            }

            if (editDuration == 0 || emptyDuration >= editDuration ||
                trackDuration != editDuration ||
                mediaDuration != editDuration - emptyDuration) {
                error = L"保存後のトラック再生時間と編集リストが一致しません。";
                return false;
            }

            if (handler == std::array<char, 4>{ 'v', 'i', 'd', 'e' }) {
                ++videoTracks;
                if (editDuration != targetDuration) {
                    error = L"保存後の映像再生時間がA/B区間と一致しません。";
                    return false;
                }
            } else if (handler == std::array<char, 4>{ 's', 'o', 'u', 'n' }) {
                ++audioTracks;
                if (editDuration > targetDuration) {
                    error = L"保存後の音声再生時間が映像区間を超えています。";
                    return false;
                }
            } else {
                error = L"保存後に想定外のMP4トラックが見つかりました。";
                return false;
            }
            maximumTrackDuration = std::max(maximumTrackDuration, editDuration);
        }

        if (videoTracks != 1 || audioTracks > 1 ||
            maximumTrackDuration != movieDuration) {
            error = L"保存後のMP4全体と各トラックの再生時間が一致しません。";
            return false;
        }
        return true;
    }
}

bool PatchMp4PresentationDuration(
    const std::wstring& path,
    std::uint32_t expectedMovieTimescale,
    std::uint64_t targetDuration,
    std::wstring& error)
{
    error.clear();
    if (expectedMovieTimescale == 0 || targetDuration == 0)
    {
        error = L"指定されたMP4再生時間が不正です。";
        return false;
    }

    HANDLE file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
    {
        error = L"一時MP4を再度開けません。";
        return false;
    }

    bool success = PatchFile(file, expectedMovieTimescale,
        targetDuration, error);
    if (success)
        success = VerifyPatchedFile(file, expectedMovieTimescale,
            targetDuration, error);
    CloseHandle(file);
    return success;
}
