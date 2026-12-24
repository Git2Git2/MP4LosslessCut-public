#pragma once
#include "boundary_interval.h"
#include <atomic>
#include <cstdint>
#include <string>

struct LosslessSourceIdentity {
    bool valid = false;
    std::uint64_t size = 0;
    std::uint64_t lastWrite = 0;
    std::uint64_t volumeSerial = 0;
    std::uint64_t fileIndex = 0;
};

bool CaptureLosslessSourceIdentity(const std::wstring& path, LosslessSourceIdentity& identity);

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
    const LosslessSourceIdentity& sourceIdentity,
    const std::atomic_bool& cancelled);
