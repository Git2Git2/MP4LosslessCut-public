#pragma once
#include "boundary_search.h"
#include <atomic>
#include <string>

struct LosslessExportResult {
    bool success = false;
    bool cancelled = false;
    std::wstring error;
};

LosslessExportResult SaveMp4Lossless(
    const std::wstring& inputPath,
    const std::wstring& outputPath,
    const BoundaryPoint& start,
    const BoundaryPoint& end,
    const std::atomic_bool& cancelled);
