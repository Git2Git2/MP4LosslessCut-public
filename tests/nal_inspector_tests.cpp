#include "nal_inspector.h"
#include "access_unit_inspector.h"
#include "boundary_interval.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>
#include <libavutil/mem.h>
}

#include <array>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <initializer_list>
#include <vector>

namespace
{
    int failures = 0;
    void Check(bool condition, const char* name)
    {
        if (!condition) { std::cerr << "FAIL: " << name << '\n'; ++failures; }
    }

    NalInspection Inspect(NalCodec codec, std::initializer_list<std::uint8_t> bytes,
        unsigned int lengthBytes = 4)
    {
        std::array<std::uint8_t, 32> data{};
        std::size_t i = 0;
        for (auto byte : bytes) data[i++] = byte;
        return InspectLengthPrefixedNals(codec, data.data(), bytes.size(), lengthBytes);
    }

    AVCodecParameters* MakeParameters(AVCodecID codecId)
    {
        AVCodecParameters* parameters = avcodec_parameters_alloc();
        if (!parameters) return nullptr;
        parameters->codec_id = codecId;

        if (codecId == AV_CODEC_ID_H264)
        {
            const std::uint8_t avcc[] = {1,66,0,30,0xff,0xe0,0};
            parameters->extradata = static_cast<std::uint8_t*>(
                av_mallocz(sizeof(avcc) + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!parameters->extradata) { avcodec_parameters_free(&parameters); return nullptr; }
            std::memcpy(parameters->extradata, avcc, sizeof(avcc));
            parameters->extradata_size = static_cast<int>(sizeof(avcc));
        }
        else if (codecId == AV_CODEC_ID_HEVC)
        {
            std::array<std::uint8_t, 23> hvcc{};
            hvcc[0] = 1;
            hvcc[21] = 0xff;
            hvcc[22] = 0;
            parameters->extradata = static_cast<std::uint8_t*>(
                av_mallocz(hvcc.size() + AV_INPUT_BUFFER_PADDING_SIZE));
            if (!parameters->extradata) { avcodec_parameters_free(&parameters); return nullptr; }
            std::memcpy(parameters->extradata, hvcc.data(), hvcc.size());
            parameters->extradata_size = static_cast<int>(hvcc.size());
        }
        return parameters;
    }

    std::vector<std::uint8_t> MakeSample(
        std::initializer_list<std::vector<std::uint8_t>> nals)
    {
        std::vector<std::uint8_t> sample;
        for (const auto& nal : nals)
        {
            const auto length = static_cast<std::uint32_t>(nal.size());
            sample.push_back(static_cast<std::uint8_t>(length >> 24));
            sample.push_back(static_cast<std::uint8_t>(length >> 16));
            sample.push_back(static_cast<std::uint8_t>(length >> 8));
            sample.push_back(static_cast<std::uint8_t>(length));
            sample.insert(sample.end(), nal.begin(), nal.end());
        }
        return sample;
    }

    AccessUnitInspection InspectSample(
        const AVCodecParameters* parameters,
        const std::vector<std::uint8_t>& sample)
    {
        AccessUnitInspection failed;
        AVPacket* packet = av_packet_alloc();
        if (!packet || sample.empty() ||
            av_new_packet(packet, static_cast<int>(sample.size())) < 0)
        {
            av_packet_free(&packet);
            failed.error = "Test packet allocation failed.";
            return failed;
        }
        std::memcpy(packet->data, sample.data(), sample.size());
        auto result = InspectMp4VideoPacket(parameters, packet);
        av_packet_free(&packet);
        return result;
    }
}

int main()
{
    auto h264Idr = Inspect(NalCodec::H264, {0,0,0,2,0x65,0x88});
    Check(h264Idr.valid && h264Idr.hasVcl && h264Idr.allVclAreApprovedIdr &&
        h264Idr.vclNalCount == 1, "H.264 IDR");
    auto h264I = Inspect(NalCodec::H264, {0,0,0,2,0x41,0x88});
    Check(h264I.valid && h264I.hasVcl && !h264I.allVclAreApprovedIdr, "H.264 non-IDR VCL");
    auto h264Slices = Inspect(NalCodec::H264,
        {0,0,0,2,0x65,0x88,0,0,0,2,0x65,0x99});
    Check(h264Slices.valid && h264Slices.allVclAreApprovedIdr &&
        h264Slices.vclNalCount == 2, "multiple H.264 IDR slices");
    Check(!Inspect(NalCodec::H264, {0,0,0,1,0x05}).valid,
        "H.264 IDR with zero nal_ref_idc rejected");

    auto hevc19 = Inspect(NalCodec::Hevc, {0,0,0,2,0x26,0x01});
    Check(hevc19.valid && hevc19.allVclAreApprovedIdr, "HEVC IDR_W_RADL");
    auto hevc20 = Inspect(NalCodec::Hevc, {0,0,0,2,0x28,0x01});
    Check(hevc20.valid && hevc20.allVclAreApprovedIdr, "HEVC IDR_N_LP");
    auto cra = Inspect(NalCodec::Hevc, {0,0,0,2,0x2a,0x01});
    Check(cra.valid && cra.hasVcl && !cra.allVclAreApprovedIdr, "HEVC CRA rejected");
    auto bla = Inspect(NalCodec::Hevc, {0,0,0,2,0x20,0x01});
    Check(bla.valid && bla.hasVcl && !bla.allVclAreApprovedIdr, "HEVC BLA rejected");
    Check(!Inspect(NalCodec::Hevc, {0,0,0,2,0x27,0x01}).valid,
        "HEVC nonzero high layer id rejected");
    Check(!Inspect(NalCodec::Hevc, {0,0,0,2,0x26,0x09}).valid,
        "HEVC nonzero low layer id rejected");

    Check(!Inspect(NalCodec::H264, {0,0,0}).valid, "truncated length");
    Check(!Inspect(NalCodec::H264, {0,0,0,3,0x65,0x88}).valid, "truncated NAL");
    Check(!Inspect(NalCodec::H264, {0,0,0,0}).valid, "zero-length NAL");
    Check(!Inspect(NalCodec::H264, {0,0,0,1,0xe5}).valid, "forbidden_zero_bit");
    auto nonVcl = Inspect(NalCodec::H264, {0,0,0,1,0x06});
    Check(nonVcl.valid && !nonVcl.hasVcl && !nonVcl.allVclAreApprovedIdr, "non-VCL");

    AVCodecParameters* missingParameters = avcodec_parameters_alloc();
    AVPacket* malformedPacket = av_packet_alloc();
    Check(missingParameters != nullptr && malformedPacket != nullptr,
        "allocate malformed-sample test objects");
    if (missingParameters && malformedPacket)
    {
        missingParameters->codec_id = AV_CODEC_ID_H264;
        const std::uint8_t malformedSample[] = {0,0,0,3,0x65,0x88};
        Check(av_new_packet(malformedPacket, static_cast<int>(sizeof(malformedSample))) == 0,
            "allocate malformed MP4 sample");
        if (malformedPacket->data)
        {
            std::memcpy(malformedPacket->data, malformedSample, sizeof(malformedSample));
            auto missingConfig = InspectMp4VideoPacket(missingParameters, malformedPacket);
            Check(!missingConfig.valid, "missing AVC configuration rejected");
        }
    }
    av_packet_free(&malformedPacket);
    avcodec_parameters_free(&missingParameters);

    AVCodecParameters* h264Parameters = MakeParameters(AV_CODEC_ID_H264);
    Check(h264Parameters != nullptr, "create AVC configuration");
    if (h264Parameters)
    {
        const std::vector<std::uint8_t> firstSlice{0x65,0xb8,0,0,0,0};
        const std::vector<std::uint8_t> continuationSlice{0x65,0x4e,0,0,0,0};
        auto oneAccessUnit = InspectSample(h264Parameters,
            MakeSample({firstSlice, continuationSlice}));
        Check(oneAccessUnit.valid && oneAccessUnit.singleAccessUnit &&
            oneAccessUnit.approvedIdr && oneAccessUnit.parsedAccessUnitCount == 1,
            "H.264 multi-slice single access unit accepted");

        auto twoAccessUnits = InspectSample(h264Parameters,
            MakeSample({firstSlice, continuationSlice, firstSlice}));
        Check(!twoAccessUnits.valid && twoAccessUnits.parsedAccessUnitCount > 1,
            "H.264 multiple access units in one sample rejected");
        avcodec_parameters_free(&h264Parameters);
    }

    AVCodecParameters* hevcParameters = MakeParameters(AV_CODEC_ID_HEVC);
    Check(hevcParameters != nullptr, "create HEVC configuration");
    if (hevcParameters)
    {
        const std::vector<std::uint8_t> firstSlice{0x26,0x01,0x80,0,0,0};
        const std::vector<std::uint8_t> continuationSlice{0x26,0x01,0x00,0,0,0};
        auto oneAccessUnit = InspectSample(hevcParameters,
            MakeSample({firstSlice, continuationSlice}));
        Check(oneAccessUnit.valid && oneAccessUnit.singleAccessUnit &&
            oneAccessUnit.approvedIdr && oneAccessUnit.parsedAccessUnitCount == 1,
            "HEVC multi-slice single access unit accepted");

        auto twoAccessUnits = InspectSample(hevcParameters,
            MakeSample({firstSlice, continuationSlice, firstSlice}));
        Check(!twoAccessUnits.valid && twoAccessUnits.parsedAccessUnitCount > 1,
            "HEVC multiple access units in one sample rejected");
        avcodec_parameters_free(&hevcParameters);
    }

    BoundaryPoint startPoint{ true, 90000, AVRational{1, 90000}, 1.0 };
    BoundaryPoint endPoint{ true, 180000, AVRational{1, 90000}, 2.0 };
    BoundaryPoint equalPoint{ true, 90000, AVRational{1, 90000}, 1.0 };
    BoundaryPoint earlierPoint{ true, 500, AVRational{1, 1000}, 0.5 };
    Check(IsValidBoundaryInterval(startPoint, endPoint), "A before B");
    Check(!IsValidBoundaryInterval(endPoint, startPoint), "B before A rejected");
    Check(!IsValidBoundaryInterval(startPoint, equalPoint), "equal A/B rejected");
    Check(IsValidBoundaryInterval(earlierPoint, endPoint),
        "boundary comparison supports different time bases");
    BoundaryPoint invalidPoint{};
    Check(!IsValidBoundaryInterval(invalidPoint, endPoint), "unset boundary rejected");

    if (failures) return EXIT_FAILURE;
    std::cout << "All NAL and access-unit inspector tests passed.\n";
    return EXIT_SUCCESS;
}
