#pragma once

#include <cstdint>
#include <string>

bool PatchMp4PresentationDuration(
    const std::wstring& path,
    std::uint32_t expectedMovieTimescale,
    std::uint64_t targetDuration,
    std::wstring& error);
