#include "../host/media/CapturePolicy.h"
#include "../host/media/Encoder.h"

#include <objbase.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace tv;

static int g_checks = 0;

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        ++g_checks;                                                                      \
        if (!(cond)) {                                                                   \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
            std::exit(1);                                                                \
        }                                                                                \
    } while (0)

struct NalSummary {
    bool hasSps = false;
    bool hasPps = false;
    bool hasIdr = false;
    bool hasNonIdr = false;
    int count = 0;
};

static NalSummary parseAnnexBNals(const uint8_t* data, size_t size) {
    NalSummary out{};
    if (!data || size < 4) return out;

    size_t i = 0;
    while (i + 3 < size) {
        size_t scLen = 0;
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
            scLen = 3;
        } else if (i + 4 <= size && data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1) {
            scLen = 4;
        }
        if (scLen == 0) {
            ++i;
            continue;
        }
        const size_t nalStart = i + scLen;
        if (nalStart >= size) break;
        const uint8_t nalType = data[nalStart] & 0x1Fu;
        ++out.count;
        if (nalType == 7) out.hasSps = true;
        else if (nalType == 8) out.hasPps = true;
        else if (nalType == 5) out.hasIdr = true;
        else if (nalType == 1) out.hasNonIdr = true;
        i = nalStart + 1;
    }
    return out;
}

static void fillPatternBgra(uint8_t* bits, int stride, int width, int height, int frameIndex) {
    for (int y = 0; y < height; ++y) {
        uint8_t* row = bits + static_cast<size_t>(y) * static_cast<size_t>(stride);
        for (int x = 0; x < width; ++x) {
            const int band = ((x / 40) + frameIndex) & 3;
            uint8_t r = 32, g = 32, b = 32;
            if (band == 0) { r = 220; g = 40; b = 40; }
            else if (band == 1) { r = 40; g = 210; b = 60; }
            else if (band == 2) { r = 50; g = 80; b = 230; }
            else { r = static_cast<uint8_t>((x + frameIndex * 17) & 0xFF); g = static_cast<uint8_t>((y * 2) & 0xFF); b = 180; }
            row[x * 4 + 0] = b;
            row[x * 4 + 1] = g;
            row[x * 4 + 2] = r;
            row[x * 4 + 3] = 255;
        }
    }
}

struct CapturedPacket {
    bool key = false;
    int64_t pts = 0;
    size_t size = 0;
    NalSummary nals{};
};

static void testGdiSoftwarePipelineEncode() {
    constexpr int kWidth = 640;
    constexpr int kHeight = 360;
    constexpr int kFps = 30;
    constexpr int kBitrate = 2000000;

    HDC memDc = CreateCompatibleDC(nullptr);
    CHECK(memDc != nullptr);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = kWidth;
    bmi.bmiHeader.biHeight = -kHeight;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* dibBits = nullptr;
    HBITMAP dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
    CHECK(dib != nullptr && dibBits != nullptr);
    HGDIOBJ oldBmp = SelectObject(memDc, dib);

    std::string impl;
    std::string err;
    auto enc = selectSoftwareEncoder(kWidth, kHeight, VideoCodec::H264, kFps, kBitrate, impl, {}, &err, H264Profile::Baseline);
    if (!enc) {
        std::fprintf(stderr, "selectSoftwareEncoder failed: %s\n", err.c_str());
    }
    CHECK(enc != nullptr);
    CHECK(impl == "h264_mf_software");

    std::string hevcErr;
    CHECK(selectSoftwareEncoder(kWidth, kHeight, VideoCodec::H265, kFps, kBitrate, impl, {}, &hevcErr) == nullptr);
    std::string failedErr;
    CHECK(selectSoftwareEncoder(kWidth, kHeight, VideoCodec::H264, kFps, kBitrate, impl, {"h264_mf_software"}, &failedErr) == nullptr);

    std::vector<uint8_t> nv12(static_cast<size_t>(kWidth * kHeight * 3 / 2), 0);
    std::vector<CapturedPacket> packets;

    auto onPacket = [&](const EncodedPacket& p) {
        CHECK(p.data != nullptr && p.size > 0);
        CapturedPacket cp{};
        cp.key = p.key;
        cp.pts = p.pts;
        cp.size = p.size;
        cp.nals = parseAnnexBNals(p.data, p.size);
        packets.push_back(cp);
    };

    const int stride = kWidth * 4;
    for (int i = 0; i < 6; ++i) {
        fillPatternBgra(static_cast<uint8_t*>(dibBits), stride, kWidth, kHeight, i);
        bgraToNv12Bt709(static_cast<const uint8_t*>(dibBits), stride, kWidth, kHeight, nv12.data());
        std::string encErr;
        const bool ok = enc->encodeNv12(nv12.data(), static_cast<int64_t>(i) * 3000, i == 0, onPacket, &encErr);
        if (!ok) {
            std::fprintf(stderr, "encodeNv12 frame %d failed: %s\n", i, encErr.c_str());
        }
        CHECK(ok);
    }

    CHECK(packets.size() >= 2);
    CHECK(packets[0].key);
    CHECK(packets[0].nals.hasSps);
    CHECK(packets[0].nals.hasPps);
    CHECK(packets[0].nals.hasIdr);

    bool sawPFrame = false;
    for (size_t i = 1; i < packets.size(); ++i) {
        if (!packets[i].key && packets[i].nals.hasNonIdr) {
            sawPFrame = true;
            break;
        }
    }
    CHECK(sawPFrame);

    const size_t beforeForceKey = packets.size();
    for (int i = 6; i < 10; ++i) {
        fillPatternBgra(static_cast<uint8_t*>(dibBits), stride, kWidth, kHeight, i);
        bgraToNv12Bt709(static_cast<const uint8_t*>(dibBits), stride, kWidth, kHeight, nv12.data());
        std::string encErr;
        CHECK(enc->encodeNv12(nv12.data(), static_cast<int64_t>(i) * 3000, i == 6, onPacket, &encErr));
    }

    bool sawForcedIdr = false;
    for (size_t i = beforeForceKey; i < packets.size(); ++i) {
        if (packets[i].key && packets[i].nals.hasIdr) {
            sawForcedIdr = true;
            break;
        }
    }
    CHECK(sawForcedIdr);

    SelectObject(memDc, oldBmp);
    DeleteObject(dib);
    DeleteDC(memDc);
}

static void testOddDimensionsSoftwarePipeline() {
    constexpr int kSrcW = 323;
    constexpr int kSrcH = 181;
    constexpr int kEncW = kSrcW & ~1;
    constexpr int kEncH = kSrcH & ~1;
    constexpr int kStride = kSrcW * 4;
    constexpr size_t kNv12Size = static_cast<size_t>(kEncW * kEncH * 3 / 2);

    std::vector<uint8_t> bgra(static_cast<size_t>(kStride) * static_cast<size_t>(kSrcH), 0);
    std::vector<uint8_t> nv12(kNv12Size + 32, 0xA5);

    std::string impl;
    std::string err;
    auto enc = selectSoftwareEncoder(kEncW, kEncH, VideoCodec::H264, 30, 1000000, impl, {}, &err, H264Profile::Baseline);
    CHECK(enc != nullptr);
    CHECK(impl == "h264_mf_software");

    std::vector<CapturedPacket> packets;
    auto onPacket = [&](const EncodedPacket& p) {
        CHECK(p.data != nullptr && p.size > 0);
        CapturedPacket cp{};
        cp.key = p.key;
        cp.pts = p.pts;
        cp.size = p.size;
        cp.nals = parseAnnexBNals(p.data, p.size);
        packets.push_back(cp);
    };

    for (int i = 0; i < 4; ++i) {
        fillPatternBgra(bgra.data(), kStride, kSrcW, kSrcH, i + 10);
        bgraToNv12Bt709(bgra.data(), kStride, kSrcW, kSrcH, nv12.data());
        for (size_t g = kNv12Size; g < nv12.size(); ++g) {
            CHECK(nv12[g] == 0xA5);
        }
        std::string encErr;
        CHECK(enc->encodeNv12(nv12.data(), static_cast<int64_t>(i) * 3000, i == 0, onPacket, &encErr));
    }

    CHECK(!packets.empty());
    CHECK(packets[0].key);
    CHECK(packets[0].nals.hasSps);
    CHECK(packets[0].nals.hasPps);
    CHECK(packets[0].nals.hasIdr);
}

int main() {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CHECK(SUCCEEDED(comHr) || comHr == RPC_E_CHANGED_MODE);

    testGdiSoftwarePipelineEncode();
    testOddDimensionsSoftwarePipeline();

    if (SUCCEEDED(comHr)) CoUninitialize();
    std::printf("PASS test_software_pipeline (%d checks)\n", g_checks);
    return 0;
}
