#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <DirectXTex.h>

#pragma warning(push, 0)
#pragma warning(disable: 4244 4273 4305 4996)
#include "pxr/pxr.h"
#include "pxr/base/gf/half.h"
#include "pxr/base/plug/registry.h"
#include "pxr/base/tf/type.h"
#include "pxr/imaging/hio/image.h"
#include "pxr/imaging/hio/types.h"
#pragma warning(pop)

#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

PXR_NAMESPACE_USING_DIRECTIVE

namespace {

int gFailureCount = 0;

bool Check(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << "[FAIL] " << message << '\n';
        ++gFailureCount;
    }
    return condition;
}

bool ApproxEqual(float a, float b, float eps = 1e-3f)
{
    return std::fabs(a - b) <= eps;
}

bool SaveScratchToDds(const DirectX::ScratchImage& image, const std::filesystem::path& path)
{
    const HRESULT hr = DirectX::SaveToDDSFile(
        image.GetImages(),
        image.GetImageCount(),
        image.GetMetadata(),
        DirectX::DDS_FLAGS_FORCE_DX10_EXT,
        path.c_str());
    return Check(SUCCEEDED(hr), "DirectX::SaveToDDSFile failed");
}

bool TestHalfFormats(const std::filesystem::path& dir)
{
    // 1) R16_FLOAT (2x2)
    {
        DirectX::ScratchImage src;
        if (!Check(SUCCEEDED(src.Initialize2D(DXGI_FORMAT_R16_FLOAT, 2, 2, 1, 1)), "init R16_FLOAT")) return false;
        const DirectX::Image* img = src.GetImage(0, 0, 0);
        const float expected[4] = { -2.5f, 0.0f, 0.75f, 12.25f };
        for (size_t y = 0; y < 2; ++y) {
            auto* row = reinterpret_cast<GfHalf*>(img->pixels + y * img->rowPitch);
            for (size_t x = 0; x < 2; ++x) {
                row[x] = GfHalf(expected[y * 2 + x]);
            }
        }
        const auto file = dir / "r16f.dds";
        if (!SaveScratchToDds(src, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open r16f.dds")) return false;
        Check(hio->GetWidth() == 2 && hio->GetHeight() == 2, "r16f dimensions");
        Check(hio->GetFormat() == HioFormatFloat16, "r16f format");
        Check(hio->GetBytesPerPixel() == 2, "r16f bpp");
        Check(!hio->IsColorSpaceSRGB(), "r16f linear");

        std::vector<GfHalf> out(4);
        HioImage::StorageSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.depth = 1;
        spec.format = HioFormatFloat16;
        spec.data = out.data();
        if (!Check(hio->Read(spec), "read r16f.dds")) return false;
        for (int i = 0; i < 4; ++i) {
            Check(ApproxEqual(static_cast<float>(out[i]), expected[i], 1e-3f), "r16f pixel match");
        }
    }

    // 2) R16G16_FLOAT (2x2)
    {
        DirectX::ScratchImage src;
        if (!Check(SUCCEEDED(src.Initialize2D(DXGI_FORMAT_R16G16_FLOAT, 2, 2, 1, 1)), "init R16G16_FLOAT")) return false;
        const DirectX::Image* img = src.GetImage(0, 0, 0);
        const float expected[8] = { 1.0f, -1.0f, 0.25f, 0.5f, 3.5f, 4.5f, -0.125f, 8.0f };
        for (size_t y = 0; y < 2; ++y) {
            auto* row = reinterpret_cast<GfHalf*>(img->pixels + y * img->rowPitch);
            for (size_t x = 0; x < 2; ++x) {
                row[x * 2 + 0] = GfHalf(expected[(y * 2 + x) * 2 + 0]);
                row[x * 2 + 1] = GfHalf(expected[(y * 2 + x) * 2 + 1]);
            }
        }
        const auto file = dir / "rg16f.dds";
        if (!SaveScratchToDds(src, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open rg16f.dds")) return false;
        Check(hio->GetFormat() == HioFormatFloat16Vec2, "rg16f format");
        Check(hio->GetBytesPerPixel() == 4, "rg16f bpp");

        std::vector<GfHalf> out(8);
        HioImage::StorageSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.depth = 1;
        spec.format = HioFormatFloat16Vec2;
        spec.data = out.data();
        if (!Check(hio->Read(spec), "read rg16f.dds")) return false;
        for (int i = 0; i < 8; ++i) {
            Check(ApproxEqual(static_cast<float>(out[i]), expected[i], 1e-3f), "rg16f pixel match");
        }
    }

    // 3) R16G16B16A16_FLOAT (4x4) + flipped + crop + format conversion to Float32Vec4 & Float16Vec3 + resize
    {
        DirectX::ScratchImage src;
        if (!Check(SUCCEEDED(src.Initialize2D(DXGI_FORMAT_R16G16B16A16_FLOAT, 4, 4, 1, 1)), "init RGBA16F")) return false;
        const DirectX::Image* img = src.GetImage(0, 0, 0);
        for (size_t y = 0; y < 4; ++y) {
            auto* row = reinterpret_cast<GfHalf*>(img->pixels + y * img->rowPitch);
            for (size_t x = 0; x < 4; ++x) {
                row[x * 4 + 0] = GfHalf(static_cast<float>(x));
                row[x * 4 + 1] = GfHalf(static_cast<float>(y));
                row[x * 4 + 2] = GfHalf(static_cast<float>(x + y) * 0.5f);
                row[x * 4 + 3] = GfHalf(1.0f);
            }
        }
        const auto file = dir / "rgba16f.dds";
        if (!SaveScratchToDds(src, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open rgba16f.dds")) return false;
        Check(hio->GetFormat() == HioFormatFloat16Vec4, "rgba16f format");
        Check(hio->GetBytesPerPixel() == 8, "rgba16f bpp");

        int dxgiFmt = 0;
        Check(hio->GetMetadata(TfToken("dxgiFormat"), &dxgiFmt) && dxgiFmt == DXGI_FORMAT_R16G16B16A16_FLOAT, "rgba16f metadata dxgiFormat");

        // Flipped read
        std::vector<GfHalf> flippedOut(4 * 4 * 4);
        HioImage::StorageSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.depth = 1;
        spec.format = HioFormatFloat16Vec4;
        spec.flipped = true;
        spec.data = flippedOut.data();
        if (!Check(hio->Read(spec), "read flipped rgba16f")) return false;
        // Row 0 of flipped should be original row 3 (y == 3)
        Check(ApproxEqual(static_cast<float>(flippedOut[0 * 4 + 1]), 3.0f), "rgba16f flipped row 0");
        Check(ApproxEqual(static_cast<float>(flippedOut[(3 * 4 + 2) * 4 + 0]), 2.0f), "rgba16f flipped x");
        Check(ApproxEqual(static_cast<float>(flippedOut[(3 * 4 + 2) * 4 + 1]), 0.0f), "rgba16f flipped row 3");

        // Cropped read (cropTop=1, cropBottom=1, cropLeft=1, cropRight=1 -> 2x2 center of unflipped: x in [1,2], y in [1,2])
        std::vector<GfHalf> croppedOut(2 * 2 * 4);
        HioImage::StorageSpec cropSpec;
        cropSpec.width = 2;
        cropSpec.height = 2;
        cropSpec.depth = 1;
        cropSpec.format = HioFormatFloat16Vec4;
        cropSpec.flipped = false;
        cropSpec.data = croppedOut.data();
        if (!Check(hio->ReadCropped(1, 1, 1, 1, cropSpec), "read cropped rgba16f")) return false;
        Check(ApproxEqual(static_cast<float>(croppedOut[0]), 1.0f) && ApproxEqual(static_cast<float>(croppedOut[1]), 1.0f), "rgba16f crop (0,0)");
        Check(ApproxEqual(static_cast<float>(croppedOut[(1 * 2 + 1) * 4 + 0]), 2.0f) && ApproxEqual(static_cast<float>(croppedOut[(1 * 2 + 1) * 4 + 1]), 2.0f), "rgba16f crop (1,1)");

        // Flipped + Cropped read (flip first: row 0 is y=3, row 1 is y=2; cropTop=1, cropBottom=2 -> only y=2)
        std::vector<GfHalf> flipCropOut(2 * 1 * 4);
        HioImage::StorageSpec flipCropSpec;
        flipCropSpec.width = 2;
        flipCropSpec.height = 1;
        flipCropSpec.depth = 1;
        flipCropSpec.format = HioFormatFloat16Vec4;
        flipCropSpec.flipped = true;
        flipCropSpec.data = flipCropOut.data();
        if (!Check(hio->ReadCropped(1, 2, 1, 1, flipCropSpec), "read flipped cropped rgba16f")) return false;
        Check(ApproxEqual(static_cast<float>(flipCropOut[0]), 1.0f) && ApproxEqual(static_cast<float>(flipCropOut[1]), 2.0f), "rgba16f flipped crop (0,0)");
        Check(ApproxEqual(static_cast<float>(flipCropOut[4]), 2.0f) && ApproxEqual(static_cast<float>(flipCropOut[5]), 2.0f), "rgba16f flipped crop (1,0)");

        // Format conversion: Float16Vec4 -> Float32Vec4
        std::vector<float> f32Out(4 * 4 * 4);
        HioImage::StorageSpec f32Spec;
        f32Spec.width = 4;
        f32Spec.height = 4;
        f32Spec.depth = 1;
        f32Spec.format = HioFormatFloat32Vec4;
        f32Spec.data = f32Out.data();
        if (!Check(hio->Read(f32Spec), "read rgba16f as float32vec4")) return false;
        Check(ApproxEqual(f32Out[(2 * 4 + 3) * 4 + 0], 3.0f) && ApproxEqual(f32Out[(2 * 4 + 3) * 4 + 1], 2.0f), "rgba16f->f32 pixel");

        // Format conversion: Float16Vec4 -> Float16Vec3 (4->3 packing)
        std::vector<GfHalf> f16v3Out(4 * 4 * 3);
        HioImage::StorageSpec f16v3Spec;
        f16v3Spec.width = 4;
        f16v3Spec.height = 4;
        f16v3Spec.depth = 1;
        f16v3Spec.format = HioFormatFloat16Vec3;
        f16v3Spec.data = f16v3Out.data();
        if (!Check(hio->Read(f16v3Spec), "read rgba16f as float16vec3")) return false;
        Check(ApproxEqual(static_cast<float>(f16v3Out[(3 * 4 + 2) * 3 + 0]), 2.0f) &&
              ApproxEqual(static_cast<float>(f16v3Out[(3 * 4 + 2) * 3 + 1]), 3.0f) &&
              ApproxEqual(static_cast<float>(f16v3Out[(3 * 4 + 2) * 3 + 2]), 2.5f), "rgba16f->f16v3 pixel");

        // Resize 4x4 -> 2x2
        std::vector<GfHalf> resizedOut(2 * 2 * 4);
        HioImage::StorageSpec resizeSpec;
        resizeSpec.width = 2;
        resizeSpec.height = 2;
        resizeSpec.depth = 1;
        resizeSpec.format = HioFormatFloat16Vec4;
        resizeSpec.data = resizedOut.data();
        if (!Check(hio->Read(resizeSpec), "resize rgba16f 4x4->2x2")) return false;
        Check(ApproxEqual(static_cast<float>(resizedOut[3]), 1.0f, 1e-2f), "resized alpha preserved");
    }

    return true;
}

bool TestMipsAndSubimages(const std::filesystem::path& dir)
{
    // Mipmap chain: 4x4 -> 2x2 -> 1x1
    {
        DirectX::ScratchImage mipImg;
        if (!Check(SUCCEEDED(mipImg.Initialize2D(DXGI_FORMAT_R16G16B16A16_FLOAT, 4, 4, 1, 3)), "init mip chain")) return false;
        for (size_t mip = 0; mip < 3; ++mip) {
            const DirectX::Image* img = mipImg.GetImage(mip, 0, 0);
            const float val = static_cast<float>((mip + 1) * 10);
            for (size_t y = 0; y < img->height; ++y) {
                auto* row = reinterpret_cast<GfHalf*>(img->pixels + y * img->rowPitch);
                for (size_t x = 0; x < img->width; ++x) {
                    row[x * 4 + 0] = GfHalf(val);
                    row[x * 4 + 1] = GfHalf(val + 1.0f);
                    row[x * 4 + 2] = GfHalf(val + 2.0f);
                    row[x * 4 + 3] = GfHalf(1.0f);
                }
            }
        }
        const auto file = dir / "mips.dds";
        if (!SaveScratchToDds(mipImg, file)) return false;

        for (int mip = 0; mip < 3; ++mip) {
            HioImageSharedPtr hio = HioImage::OpenForReading(file.string(), 0, mip);
            if (!Check(static_cast<bool>(hio), "open mip")) return false;
            const int expectedDim = 4 >> mip;
            Check(hio->GetWidth() == expectedDim && hio->GetHeight() == expectedDim, "mip dimensions");
            Check(hio->GetNumMipLevels() == 3, "mip level count");

            std::vector<GfHalf> out(static_cast<size_t>(expectedDim) * expectedDim * 4);
            HioImage::StorageSpec spec;
            spec.width = expectedDim;
            spec.height = expectedDim;
            spec.depth = 1;
            spec.format = HioFormatFloat16Vec4;
            spec.data = out.data();
            if (!Check(hio->Read(spec), "read mip")) return false;
            Check(ApproxEqual(static_cast<float>(out[0]), static_cast<float>((mip + 1) * 10)), "mip value");
        }
        Check(!HioImage::OpenForReading(file.string(), 0, 3), "out-of-range mip returns null");
    }

    // Texture array (2 slices)
    {
        DirectX::ScratchImage arrImg;
        if (!Check(SUCCEEDED(arrImg.Initialize2D(DXGI_FORMAT_R32_FLOAT, 2, 2, 2, 1)), "init array")) return false;
        for (size_t item = 0; item < 2; ++item) {
            const DirectX::Image* img = arrImg.GetImage(0, item, 0);
            for (size_t y = 0; y < 2; ++y) {
                auto* row = reinterpret_cast<float*>(img->pixels + y * img->rowPitch);
                for (size_t x = 0; x < 2; ++x) {
                    row[x] = static_cast<float>(item == 0 ? 1.5f : 9.25f);
                }
            }
        }
        const auto file = dir / "array.dds";
        if (!SaveScratchToDds(arrImg, file)) return false;

        HioImageSharedPtr s1 = HioImage::OpenForReading(file.string(), 1, 0);
        if (!Check(static_cast<bool>(s1), "open subimage 1")) return false;
        std::vector<float> out(4);
        HioImage::StorageSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.depth = 1;
        spec.format = HioFormatFloat32;
        spec.data = out.data();
        if (!Check(s1->Read(spec), "read subimage 1")) return false;
        Check(ApproxEqual(out[0], 9.25f), "subimage 1 value");
        Check(!HioImage::OpenForReading(file.string(), 2, 0), "out-of-range subimage returns null");
    }

    return true;
}

bool TestSpecialAndCompressedFormats(const std::filesystem::path& dir)
{
    // BGRA8 sRGB -> RGBA8 sRGB (exact channel swizzle, no gamma drift)
    {
        DirectX::ScratchImage src;
        if (!Check(SUCCEEDED(src.Initialize2D(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, 2, 2, 1, 1)), "init BGRA8_SRGB")) return false;
        const DirectX::Image* img = src.GetImage(0, 0, 0);
        for (size_t y = 0; y < 2; ++y) {
            uint8_t* row = img->pixels + y * img->rowPitch;
            for (size_t x = 0; x < 2; ++x) {
                row[x * 4 + 0] = 30;  // B
                row[x * 4 + 1] = 120; // G
                row[x * 4 + 2] = 210; // R
                row[x * 4 + 3] = 250; // A
            }
        }
        const auto file = dir / "bgra_srgb.dds";
        if (!SaveScratchToDds(src, file)) return false;

        HioImageSharedPtr hioAuto = HioImage::OpenForReading(file.string(), 0, 0, HioImage::Auto);
        if (!Check(static_cast<bool>(hioAuto), "open bgra_srgb Auto")) return false;
        Check(hioAuto->IsColorSpaceSRGB() && hioAuto->GetFormat() == HioFormatUNorm8Vec4srgb, "bgra_srgb Auto format");

        std::vector<uint8_t> out(16);
        HioImage::StorageSpec spec;
        spec.width = 2;
        spec.height = 2;
        spec.depth = 1;
        spec.format = HioFormatUNorm8Vec4srgb;
        spec.data = out.data();
        if (!Check(hioAuto->Read(spec), "read bgra_srgb")) return false;
        Check(out[0] == 210 && out[1] == 120 && out[2] == 30 && out[3] == 250, "bgra->rgba exact values");

        HioImageSharedPtr hioRaw = HioImage::OpenForReading(file.string(), 0, 0, HioImage::Raw);
        Check(hioRaw && !hioRaw->IsColorSpaceSRGB() && hioRaw->GetFormat() == HioFormatUNorm8Vec4, "bgra_srgb Raw override");

        // Verify Raw vs Auto conversion to Float32Vec4
        std::vector<float> autoF32(16), rawF32(16);
        HioImage::StorageSpec f32Spec;
        f32Spec.width = 2;
        f32Spec.height = 2;
        f32Spec.depth = 1;
        f32Spec.format = HioFormatFloat32Vec4;
        f32Spec.data = autoF32.data();
        Check(hioAuto->Read(f32Spec), "read bgra_srgb Auto as Float32Vec4");
        f32Spec.data = rawF32.data();
        Check(hioRaw->Read(f32Spec), "read bgra_srgb Raw as Float32Vec4");
        // Green channel = 120: raw linear ~ 120/255 = 0.4706, sRGB decoded ~ 0.1878
        Check(ApproxEqual(rawF32[1], 120.0f / 255.0f, 1e-2f), "bgra_srgb Raw->Float32 stays linear");
        Check(autoF32[1] < 0.25f && autoF32[1] > 0.15f, "bgra_srgb Auto->Float32 applies sRGB decode");
    }

    // Uppercase .DDS extension + BC4_UNORM / BC5_UNORM
    {
        DirectX::ScratchImage raw4;
        if (!Check(SUCCEEDED(raw4.Initialize2D(DXGI_FORMAT_R8_UNORM, 4, 4, 1, 1)), "init raw for BC4")) return false;
        std::memset(raw4.GetImage(0, 0, 0)->pixels, 180, raw4.GetImage(0, 0, 0)->slicePitch);
        DirectX::ScratchImage comp4;
        if (!Check(SUCCEEDED(DirectX::Compress(*raw4.GetImage(0, 0, 0), DXGI_FORMAT_BC4_UNORM,
                                               DirectX::TEX_COMPRESS_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, comp4)), "compress BC4")) return false;
        const auto file4 = dir / "BC4_UPPER.DDS";
        if (!SaveScratchToDds(comp4, file4)) return false;

        HioImageSharedPtr hio4 = HioImage::OpenForReading(file4.string());
        if (!Check(static_cast<bool>(hio4), "open uppercase .DDS (BC4)")) return false;
        Check(hio4->GetFormat() == HioFormatUNorm8, "bc4 format");
        std::vector<uint8_t> out4(16);
        HioImage::StorageSpec spec4;
        spec4.width = 4;
        spec4.height = 4;
        spec4.depth = 1;
        spec4.format = HioFormatUNorm8;
        spec4.data = out4.data();
        if (!Check(hio4->Read(spec4), "read bc4")) return false;
        Check(std::abs(int(out4[0]) - 180) < 5, "bc4 pixel value");

        DirectX::ScratchImage raw5;
        if (!Check(SUCCEEDED(raw5.Initialize2D(DXGI_FORMAT_R8G8_UNORM, 4, 4, 1, 1)), "init raw for BC5")) return false;
        const DirectX::Image* img5 = raw5.GetImage(0, 0, 0);
        for (size_t y = 0; y < 4; ++y) {
            uint8_t* row = img5->pixels + y * img5->rowPitch;
            for (size_t x = 0; x < 4; ++x) {
                row[x * 2 + 0] = 64;
                row[x * 2 + 1] = 220;
            }
        }
        DirectX::ScratchImage comp5;
        if (!Check(SUCCEEDED(DirectX::Compress(*img5, DXGI_FORMAT_BC5_UNORM,
                                               DirectX::TEX_COMPRESS_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, comp5)), "compress BC5")) return false;
        const auto file5 = dir / "bc5.dds";
        if (!SaveScratchToDds(comp5, file5)) return false;

        HioImageSharedPtr hio5 = HioImage::OpenForReading(file5.string());
        if (!Check(static_cast<bool>(hio5), "open bc5.dds")) return false;
        Check(hio5->GetFormat() == HioFormatUNorm8Vec2, "bc5 format");
        std::vector<uint8_t> out5(32);
        HioImage::StorageSpec spec5;
        spec5.width = 4;
        spec5.height = 4;
        spec5.depth = 1;
        spec5.format = HioFormatUNorm8Vec2;
        spec5.data = out5.data();
        if (!Check(hio5->Read(spec5), "read bc5")) return false;
        Check(std::abs(int(out5[0]) - 64) < 5 && std::abs(int(out5[1]) - 220) < 5, "bc5 pixel value");
    }

    // R16_UNORM -> Float32 ([0, 1])
    {
        DirectX::ScratchImage src;
        if (!Check(SUCCEEDED(src.Initialize2D(DXGI_FORMAT_R16_UNORM, 2, 1, 1, 1)), "init R16_UNORM")) return false;
        const DirectX::Image* img = src.GetImage(0, 0, 0);
        auto* row = reinterpret_cast<uint16_t*>(img->pixels);
        row[0] = 0;
        row[1] = 65535;
        const auto file = dir / "r16_unorm.dds";
        if (!SaveScratchToDds(src, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open r16_unorm")) return false;
        Check(hio->GetFormat() == HioFormatFloat32, "r16_unorm promotes to Float32");

        std::vector<float> out(2);
        HioImage::StorageSpec spec;
        spec.width = 2;
        spec.height = 1;
        spec.depth = 1;
        spec.format = HioFormatFloat32;
        spec.data = out.data();
        if (!Check(hio->Read(spec), "read r16_unorm")) return false;
        Check(ApproxEqual(out[0], 0.0f) && ApproxEqual(out[1], 1.0f), "r16_unorm normalized range");
    }

    // BC1_UNORM (4x4 compressed -> UNorm8Vec4)
    {
        DirectX::ScratchImage raw;
        if (!Check(SUCCEEDED(raw.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 1)), "init raw for BC1")) return false;
        const DirectX::Image* img = raw.GetImage(0, 0, 0);
        for (size_t y = 0; y < 4; ++y) {
            uint8_t* row = img->pixels + y * img->rowPitch;
            for (size_t x = 0; x < 4; ++x) {
                row[x * 4 + 0] = 255;
                row[x * 4 + 1] = 0;
                row[x * 4 + 2] = 0;
                row[x * 4 + 3] = 255;
            }
        }
        DirectX::ScratchImage compressed;
        if (!Check(SUCCEEDED(DirectX::Compress(*img, DXGI_FORMAT_BC1_UNORM, DirectX::TEX_COMPRESS_DEFAULT,
                                               DirectX::TEX_THRESHOLD_DEFAULT, compressed)), "compress BC1")) return false;
        const auto file = dir / "bc1.dds";
        if (!SaveScratchToDds(compressed, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open bc1.dds")) return false;
        Check(hio->GetFormat() == HioFormatUNorm8Vec4, "bc1 format");

        std::vector<uint8_t> out(4 * 4 * 4);
        HioImage::StorageSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.depth = 1;
        spec.format = HioFormatUNorm8Vec4;
        spec.flipped = true;
        spec.data = out.data();
        if (!Check(hio->Read(spec), "read bc1.dds")) return false;
        Check(out[0] > 240 && out[1] < 15 && out[2] < 15 && out[3] == 255, "bc1 decompressed red pixel");
    }

    // BC6H_UF16 (4x4 HDR compressed -> Float16Vec4)
    {
        DirectX::ScratchImage raw;
        if (!Check(SUCCEEDED(raw.Initialize2D(DXGI_FORMAT_R16G16B16A16_FLOAT, 4, 4, 1, 1)), "init raw for BC6H")) return false;
        const DirectX::Image* img = raw.GetImage(0, 0, 0);
        for (size_t y = 0; y < 4; ++y) {
            auto* row = reinterpret_cast<GfHalf*>(img->pixels + y * img->rowPitch);
            for (size_t x = 0; x < 4; ++x) {
                row[x * 4 + 0] = GfHalf(2.0f);
                row[x * 4 + 1] = GfHalf(0.5f);
                row[x * 4 + 2] = GfHalf(4.0f);
                row[x * 4 + 3] = GfHalf(1.0f);
            }
        }
        DirectX::ScratchImage compressed;
        if (!Check(SUCCEEDED(DirectX::Compress(*img, DXGI_FORMAT_BC6H_UF16, DirectX::TEX_COMPRESS_DEFAULT,
                                               DirectX::TEX_THRESHOLD_DEFAULT, compressed)), "compress BC6H")) return false;
        const auto file = dir / "bc6h.dds";
        if (!SaveScratchToDds(compressed, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open bc6h.dds")) return false;
        Check(hio->GetFormat() == HioFormatFloat16Vec4, "bc6h format");

        std::vector<GfHalf> out(4 * 4 * 4);
        HioImage::StorageSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.depth = 1;
        spec.format = HioFormatFloat16Vec4;
        spec.data = out.data();
        if (!Check(hio->Read(spec), "read bc6h.dds")) return false;
        Check(ApproxEqual(static_cast<float>(out[0]), 2.0f, 0.1f) &&
              ApproxEqual(static_cast<float>(out[1]), 0.5f, 0.1f) &&
              ApproxEqual(static_cast<float>(out[2]), 4.0f, 0.2f), "bc6h HDR values");
    }

    // BC7_UNORM (4x4)
    {
        DirectX::ScratchImage raw;
        if (!Check(SUCCEEDED(raw.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 1)), "init raw for BC7")) return false;
        const DirectX::Image* img = raw.GetImage(0, 0, 0);
        for (size_t y = 0; y < 4; ++y) {
            uint8_t* row = img->pixels + y * img->rowPitch;
            for (size_t x = 0; x < 4; ++x) {
                row[x * 4 + 0] = 0;
                row[x * 4 + 1] = 200;
                row[x * 4 + 2] = 100;
                row[x * 4 + 3] = 180;
            }
        }
        DirectX::ScratchImage compressed;
        if (!Check(SUCCEEDED(DirectX::Compress(*img, DXGI_FORMAT_BC7_UNORM, DirectX::TEX_COMPRESS_DEFAULT,
                                               DirectX::TEX_THRESHOLD_DEFAULT, compressed)), "compress BC7")) return false;
        const auto file = dir / "bc7.dds";
        if (!SaveScratchToDds(compressed, file)) return false;

        HioImageSharedPtr hio = HioImage::OpenForReading(file.string());
        if (!Check(static_cast<bool>(hio), "open bc7.dds")) return false;
        Check(hio->GetFormat() == HioFormatUNorm8Vec4, "bc7 format");

        std::vector<uint8_t> out(4 * 4 * 4);
        HioImage::StorageSpec spec;
        spec.width = 4;
        spec.height = 4;
        spec.depth = 1;
        spec.format = HioFormatUNorm8Vec4;
        spec.data = out.data();
        if (!Check(hio->Read(spec), "read bc7.dds")) return false;
        Check(out[0] < 10 && std::abs(int(out[1]) - 200) < 10 &&
              std::abs(int(out[2]) - 100) < 10 && std::abs(int(out[3]) - 180) < 10, "bc7 decompressed pixel");
    }

    return true;
}

bool TestWriteRoundTrip(const std::filesystem::path& dir)
{
    const auto file = dir / "written_half.dds";
    const std::vector<GfHalf> srcPixels = {
        GfHalf(0.25f), GfHalf(0.5f), GfHalf(0.75f), GfHalf(1.0f),
        GfHalf(-1.5f), GfHalf(2.5f), GfHalf(3.5f), GfHalf(0.5f),
    };

    HioImageSharedPtr writer = HioImage::OpenForWriting(file.string());
    if (!Check(static_cast<bool>(writer), "OpenForWriting")) return false;
    HioImage::StorageSpec writeSpec;
    writeSpec.width = 2;
    writeSpec.height = 1;
    writeSpec.depth = 1;
    writeSpec.format = HioFormatFloat16Vec4;
    writeSpec.data = const_cast<GfHalf*>(srcPixels.data());
    if (!Check(writer->Write(writeSpec), "Write Float16Vec4 DDS")) return false;

    HioImageSharedPtr reader = HioImage::OpenForReading(file.string());
    if (!Check(static_cast<bool>(reader), "OpenForReading written DDS")) return false;
    Check(reader->GetWidth() == 2 && reader->GetHeight() == 1 && reader->GetFormat() == HioFormatFloat16Vec4, "written DDS metadata");

    std::vector<GfHalf> readPixels(8);
    HioImage::StorageSpec readSpec = writeSpec;
    readSpec.data = readPixels.data();
    if (!Check(reader->Read(readSpec), "Read written DDS")) return false;
    for (size_t i = 0; i < srcPixels.size(); ++i) {
        Check(ApproxEqual(static_cast<float>(readPixels[i]), static_cast<float>(srcPixels[i])), "written DDS pixel round-trip");
    }

    // 3-channel Write (UNorm8Vec3 -> stored as RGBA8 with opaque alpha)
    const auto fileRgb = dir / "written_rgb8.dds";
    const std::vector<uint8_t> rgbPixels = { 10, 20, 30, 40, 50, 60 };
    HioImageSharedPtr rgbWriter = HioImage::OpenForWriting(fileRgb.string());
    if (!Check(static_cast<bool>(rgbWriter), "OpenForWriting rgb8")) return false;
    HioImage::StorageSpec rgbSpec;
    rgbSpec.width = 2;
    rgbSpec.height = 1;
    rgbSpec.depth = 1;
    rgbSpec.format = HioFormatUNorm8Vec3;
    rgbSpec.data = const_cast<uint8_t*>(rgbPixels.data());
    if (!Check(rgbWriter->Write(rgbSpec), "Write UNorm8Vec3 DDS")) return false;

    HioImageSharedPtr rgbReader = HioImage::OpenForReading(fileRgb.string());
    if (!Check(static_cast<bool>(rgbReader), "OpenForReading rgb8 DDS")) return false;
    std::vector<uint8_t> rgbaOut(8);
    HioImage::StorageSpec rgbaSpec;
    rgbaSpec.width = 2;
    rgbaSpec.height = 1;
    rgbaSpec.depth = 1;
    rgbaSpec.format = HioFormatUNorm8Vec4;
    rgbaSpec.data = rgbaOut.data();
    if (!Check(rgbReader->Read(rgbaSpec), "Read rgb8 DDS")) return false;
    Check(rgbaOut[0] == 10 && rgbaOut[1] == 20 && rgbaOut[2] == 30 && rgbaOut[3] == 255 &&
          rgbaOut[4] == 40 && rgbaOut[5] == 50 && rgbaOut[6] == 60 && rgbaOut[7] == 255, "rgb8->rgba8 opaque alpha");

    return true;
}

void TestErrorHandling(const std::filesystem::path& dir)
{
    Check(!HioImage::OpenForReading((dir / "does_not_exist.dds").string(), 0, 0, HioImage::Auto, true), "nonexistent file returns null");

    const auto corruptFile = dir / "corrupt.dds";
    {
        std::ofstream ofs(corruptFile, std::ios::binary);
        ofs << "NOT_A_DDS_FILE";
    }
    Check(!HioImage::OpenForReading(corruptFile.string(), 0, 0, HioImage::Auto, true), "corrupt file returns null");
}

} // anonymous namespace

int main(int argc, char** argv)
{
    std::filesystem::path pluginDir;
    if (argc >= 2) {
        pluginDir = argv[1];
    }
    else {
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        pluginDir = std::filesystem::path(exePath).parent_path() / "hioDDS";
    }

    PlugRegistry::GetInstance().RegisterPlugins(pluginDir.string());
    if (!Check(HioImage::IsSupportedImageFile("sample.dds"), "HioImage::IsSupportedImageFile('.dds')")) {
        return 1;
    }

    const TfType hioDdsType = TfType::FindByName("HioDDS");
    Check(static_cast<bool>(hioDdsType), "TfType HioDDS registered");

    const std::filesystem::path tempDir = std::filesystem::temp_directory_path() / "testHioDDS_tmp";
    std::error_code ec;
    std::filesystem::remove_all(tempDir, ec);
    std::filesystem::create_directories(tempDir, ec);

    TestHalfFormats(tempDir);
    TestMipsAndSubimages(tempDir);
    TestSpecialAndCompressedFormats(tempDir);
    TestWriteRoundTrip(tempDir);
    TestErrorHandling(tempDir);

    std::filesystem::remove_all(tempDir, ec);

    if (gFailureCount == 0) {
        std::cout << "[PASS] All HioDDS tests passed.\n";
        return 0;
    }
    std::cerr << "[FAIL] " << gFailureCount << " test(s) failed.\n";
    return 1;
}
