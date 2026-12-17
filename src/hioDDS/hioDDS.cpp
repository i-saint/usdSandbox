#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <DirectXTex.h>

#pragma warning(push, 0)
#pragma warning(disable: 4244 4273 4305 4996)
#include "pxr/pxr.h"
#include "pxr/base/gf/half.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/tf/token.h"
#include "pxr/base/tf/type.h"
#include "pxr/base/vt/dictionary.h"
#include "pxr/base/vt/value.h"
#include "pxr/imaging/hio/image.h"
#include "pxr/imaging/hio/types.h"
#include "pxr/usd/ar/asset.h"
#include "pxr/usd/ar/resolvedPath.h"
#include "pxr/usd/ar/resolver.h"
#include "pxr/usd/ar/writableAsset.h"
#pragma warning(pop)

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

constexpr DirectX::DDS_FLAGS kLoadDdsFlags = DirectX::DDS_FLAGS_ALLOW_LARGE_FILES;
constexpr DirectX::TEX_FILTER_FLAGS kNonWicFilterFlags = DirectX::TEX_FILTER_FORCE_NON_WIC;

struct ResolvedFormat
{
    DXGI_FORMAT decodedDxgiFormat = DXGI_FORMAT_UNKNOWN;
    HioFormat hioFormat = HioFormatInvalid;
    bool isSRGB = false;
};

bool ResolveIsSRGB(DXGI_FORMAT srcFormat, HioImage::SourceColorSpace sourceColorSpace)
{
    if (sourceColorSpace == HioImage::SRGB) {
        return true;
    }
    if (sourceColorSpace == HioImage::Raw) {
        return false;
    }
    return DirectX::IsSRGB(srcFormat);
}

DXGI_FORMAT NormalizeTypelessFormat(DXGI_FORMAT fmt)
{
    if (!DirectX::IsTypeless(fmt, /*partialTypeless=*/false)) {
        return fmt;
    }
    const DXGI_FORMAT asUnorm = DirectX::MakeTypelessUNORM(fmt);
    if (asUnorm != fmt && !DirectX::IsTypeless(asUnorm, /*partialTypeless=*/false)) {
        return asUnorm;
    }
    const DXGI_FORMAT asFloat = DirectX::MakeTypelessFLOAT(fmt);
    if (asFloat != fmt && !DirectX::IsTypeless(asFloat, /*partialTypeless=*/false)) {
        return asFloat;
    }
    return fmt;
}

ResolvedFormat ResolveDdsFormat(DXGI_FORMAT rawFormat, HioImage::SourceColorSpace sourceColorSpace)
{
    const DXGI_FORMAT fmt = NormalizeTypelessFormat(rawFormat);
    const bool srgb = ResolveIsSRGB(fmt, sourceColorSpace);

    auto makeUNorm8 = [&](int channels, DXGI_FORMAT decoded) -> ResolvedFormat {
        HioFormat hio = HioFormatInvalid;
        switch (channels) {
        case 1: hio = srgb ? HioFormatUNorm8srgb : HioFormatUNorm8; break;
        case 2: hio = srgb ? HioFormatUNorm8Vec2srgb : HioFormatUNorm8Vec2; break;
        case 4: hio = srgb ? HioFormatUNorm8Vec4srgb : HioFormatUNorm8Vec4; break;
        default: break;
        }
        const DXGI_FORMAT adjustedDecoded = srgb ? DirectX::MakeSRGB(decoded) : DirectX::MakeLinear(decoded);
        return { adjustedDecoded, hio, srgb };
    };

    switch (fmt) {
    // Direct 8-bit UNorm / sRGB
    case DXGI_FORMAT_R8_UNORM:
    case DXGI_FORMAT_A8_UNORM:
        return makeUNorm8(1, fmt);
    case DXGI_FORMAT_R8G8_UNORM:
        return makeUNorm8(2, fmt);
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return makeUNorm8(4, fmt);

    // Direct 8-bit SNorm
    case DXGI_FORMAT_R8_SNORM:
        return { fmt, HioFormatSNorm8, false };
    case DXGI_FORMAT_R8G8_SNORM:
        return { fmt, HioFormatSNorm8Vec2, false };
    case DXGI_FORMAT_R8G8B8A8_SNORM:
        return { fmt, HioFormatSNorm8Vec4, false };

    // Direct 16-bit Half Float
    case DXGI_FORMAT_R16_FLOAT:
        return { fmt, HioFormatFloat16, false };
    case DXGI_FORMAT_R16G16_FLOAT:
        return { fmt, HioFormatFloat16Vec2, false };
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return { fmt, HioFormatFloat16Vec4, false };

    // Direct 32-bit Float
    case DXGI_FORMAT_R32_FLOAT:
        return { fmt, HioFormatFloat32, false };
    case DXGI_FORMAT_R32G32_FLOAT:
        return { fmt, HioFormatFloat32Vec2, false };
    case DXGI_FORMAT_R32G32B32_FLOAT:
        return { fmt, HioFormatFloat32Vec3, false };
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return { fmt, HioFormatFloat32Vec4, false };

    // Direct 16-bit Integer
    case DXGI_FORMAT_R16_UINT:
        return { fmt, HioFormatUInt16, false };
    case DXGI_FORMAT_R16G16_UINT:
        return { fmt, HioFormatUInt16Vec2, false };
    case DXGI_FORMAT_R16G16B16A16_UINT:
        return { fmt, HioFormatUInt16Vec4, false };
    case DXGI_FORMAT_R16_SINT:
        return { fmt, HioFormatInt16, false };
    case DXGI_FORMAT_R16G16_SINT:
        return { fmt, HioFormatInt16Vec2, false };
    case DXGI_FORMAT_R16G16B16A16_SINT:
        return { fmt, HioFormatInt16Vec4, false };

    // Direct 32-bit Integer
    case DXGI_FORMAT_R32_UINT:
        return { fmt, HioFormatUInt32, false };
    case DXGI_FORMAT_R32G32_UINT:
        return { fmt, HioFormatUInt32Vec2, false };
    case DXGI_FORMAT_R32G32B32_UINT:
        return { fmt, HioFormatUInt32Vec3, false };
    case DXGI_FORMAT_R32G32B32A32_UINT:
        return { fmt, HioFormatUInt32Vec4, false };
    case DXGI_FORMAT_R32_SINT:
        return { fmt, HioFormatInt32, false };
    case DXGI_FORMAT_R32G32_SINT:
        return { fmt, HioFormatInt32Vec2, false };
    case DXGI_FORMAT_R32G32B32_SINT:
        return { fmt, HioFormatInt32Vec3, false };
    case DXGI_FORMAT_R32G32B32A32_SINT:
        return { fmt, HioFormatInt32Vec4, false };

    // Block-compressed formats (decompressed via DirectXTex)
    case DXGI_FORMAT_BC1_UNORM:
    case DXGI_FORMAT_BC2_UNORM:
    case DXGI_FORMAT_BC3_UNORM:
    case DXGI_FORMAT_BC7_UNORM:
        return makeUNorm8(4, DXGI_FORMAT_R8G8B8A8_UNORM);
    case DXGI_FORMAT_BC1_UNORM_SRGB:
    case DXGI_FORMAT_BC2_UNORM_SRGB:
    case DXGI_FORMAT_BC3_UNORM_SRGB:
    case DXGI_FORMAT_BC7_UNORM_SRGB:
        return makeUNorm8(4, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
    case DXGI_FORMAT_BC4_UNORM:
        return makeUNorm8(1, DXGI_FORMAT_R8_UNORM);
    case DXGI_FORMAT_BC4_SNORM:
        return { DXGI_FORMAT_R8_SNORM, HioFormatSNorm8, false };
    case DXGI_FORMAT_BC5_UNORM:
        return makeUNorm8(2, DXGI_FORMAT_R8G8_UNORM);
    case DXGI_FORMAT_BC5_SNORM:
        return { DXGI_FORMAT_R8G8_SNORM, HioFormatSNorm8Vec2, false };
    case DXGI_FORMAT_BC6H_UF16:
    case DXGI_FORMAT_BC6H_SF16:
        return { DXGI_FORMAT_R16G16B16A16_FLOAT, HioFormatFloat16Vec4, false };

    // BGR / packed 8-bit UNorm formats
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8X8_UNORM:
    case DXGI_FORMAT_B5G6R5_UNORM:
    case DXGI_FORMAT_B5G5R5A1_UNORM:
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        return makeUNorm8(4, DXGI_FORMAT_R8G8B8A8_UNORM);
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        return makeUNorm8(4, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);

    // 16-bit normalized formats (HioFormat has no UNorm16/SNorm16; promote to Float32 to preserve precision and [0,1]/[-1,1] range)
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_SNORM:
        return { DXGI_FORMAT_R32_FLOAT, HioFormatFloat32, false };
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
        return { DXGI_FORMAT_R32G32_FLOAT, HioFormatFloat32Vec2, false };
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
        return { DXGI_FORMAT_R32G32B32A32_FLOAT, HioFormatFloat32Vec4, false };

    // High-precision / packed float & unorm formats
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        return { DXGI_FORMAT_R32G32B32A32_FLOAT, HioFormatFloat32Vec4, false };
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        return { DXGI_FORMAT_R16G16B16A16_FLOAT, HioFormatFloat16Vec4, false };

    // 8-bit integer formats (promote to 16-bit integer since HioFormat lacks UInt8/Int8 integer types)
    case DXGI_FORMAT_R8_UINT:
        return { DXGI_FORMAT_R16_UINT, HioFormatUInt16, false };
    case DXGI_FORMAT_R8G8_UINT:
        return { DXGI_FORMAT_R16G16_UINT, HioFormatUInt16Vec2, false };
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R10G10B10A2_UINT:
        return { DXGI_FORMAT_R16G16B16A16_UINT, HioFormatUInt16Vec4, false };
    case DXGI_FORMAT_R8_SINT:
        return { DXGI_FORMAT_R16_SINT, HioFormatInt16, false };
    case DXGI_FORMAT_R8G8_SINT:
        return { DXGI_FORMAT_R16G16_SINT, HioFormatInt16Vec2, false };
    case DXGI_FORMAT_R8G8B8A8_SINT:
        return { DXGI_FORMAT_R16G16B16A16_SINT, HioFormatInt16Vec4, false };

    default:
        if (DirectX::IsValid(fmt) &&
            !DirectX::IsVideo(fmt) &&
            !DirectX::IsPlanar(fmt) &&
            !DirectX::IsPalettized(fmt) &&
            !DirectX::IsDepthStencil(fmt)) {
            return { DXGI_FORMAT_R32G32B32A32_FLOAT, HioFormatFloat32Vec4, false };
        }
        return {};
    }
}

struct StorageDxgiMapping
{
    DXGI_FORMAT dxgiFormat = DXGI_FORMAT_UNKNOWN;
    bool pack4To3 = false;
    bool floatToDouble = false;
};

StorageDxgiMapping ResolveStorageDxgiFormat(HioFormat format)
{
    switch (format) {
    case HioFormatUNorm8:           return { DXGI_FORMAT_R8_UNORM, false, false };
    case HioFormatUNorm8Vec2:       return { DXGI_FORMAT_R8G8_UNORM, false, false };
    case HioFormatUNorm8Vec3:       return { DXGI_FORMAT_R8G8B8A8_UNORM, true, false };
    case HioFormatUNorm8Vec4:       return { DXGI_FORMAT_R8G8B8A8_UNORM, false, false };

    case HioFormatUNorm8srgb:       return { DXGI_FORMAT_R8_UNORM, false, false };
    case HioFormatUNorm8Vec2srgb:   return { DXGI_FORMAT_R8G8_UNORM, false, false };
    case HioFormatUNorm8Vec3srgb:   return { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true, false };
    case HioFormatUNorm8Vec4srgb:   return { DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, false, false };

    case HioFormatSNorm8:           return { DXGI_FORMAT_R8_SNORM, false, false };
    case HioFormatSNorm8Vec2:       return { DXGI_FORMAT_R8G8_SNORM, false, false };
    case HioFormatSNorm8Vec3:       return { DXGI_FORMAT_R8G8B8A8_SNORM, true, false };
    case HioFormatSNorm8Vec4:       return { DXGI_FORMAT_R8G8B8A8_SNORM, false, false };

    case HioFormatFloat16:          return { DXGI_FORMAT_R16_FLOAT, false, false };
    case HioFormatFloat16Vec2:      return { DXGI_FORMAT_R16G16_FLOAT, false, false };
    case HioFormatFloat16Vec3:      return { DXGI_FORMAT_R16G16B16A16_FLOAT, true, false };
    case HioFormatFloat16Vec4:      return { DXGI_FORMAT_R16G16B16A16_FLOAT, false, false };

    case HioFormatFloat32:          return { DXGI_FORMAT_R32_FLOAT, false, false };
    case HioFormatFloat32Vec2:      return { DXGI_FORMAT_R32G32_FLOAT, false, false };
    case HioFormatFloat32Vec3:      return { DXGI_FORMAT_R32G32B32_FLOAT, false, false };
    case HioFormatFloat32Vec4:      return { DXGI_FORMAT_R32G32B32A32_FLOAT, false, false };

    case HioFormatDouble64:         return { DXGI_FORMAT_R32_FLOAT, false, true };
    case HioFormatDouble64Vec2:     return { DXGI_FORMAT_R32G32_FLOAT, false, true };
    case HioFormatDouble64Vec3:     return { DXGI_FORMAT_R32G32B32_FLOAT, false, true };
    case HioFormatDouble64Vec4:     return { DXGI_FORMAT_R32G32B32A32_FLOAT, false, true };

    case HioFormatUInt16:           return { DXGI_FORMAT_R16_UINT, false, false };
    case HioFormatUInt16Vec2:       return { DXGI_FORMAT_R16G16_UINT, false, false };
    case HioFormatUInt16Vec3:       return { DXGI_FORMAT_R16G16B16A16_UINT, true, false };
    case HioFormatUInt16Vec4:       return { DXGI_FORMAT_R16G16B16A16_UINT, false, false };

    case HioFormatInt16:            return { DXGI_FORMAT_R16_SINT, false, false };
    case HioFormatInt16Vec2:        return { DXGI_FORMAT_R16G16_SINT, false, false };
    case HioFormatInt16Vec3:        return { DXGI_FORMAT_R16G16B16A16_SINT, true, false };
    case HioFormatInt16Vec4:        return { DXGI_FORMAT_R16G16B16A16_SINT, false, false };

    case HioFormatUInt32:           return { DXGI_FORMAT_R32_UINT, false, false };
    case HioFormatUInt32Vec2:       return { DXGI_FORMAT_R32G32_UINT, false, false };
    case HioFormatUInt32Vec3:       return { DXGI_FORMAT_R32G32B32_UINT, false, false };
    case HioFormatUInt32Vec4:       return { DXGI_FORMAT_R32G32B32A32_UINT, false, false };

    case HioFormatInt32:            return { DXGI_FORMAT_R32_SINT, false, false };
    case HioFormatInt32Vec2:        return { DXGI_FORMAT_R32G32_SINT, false, false };
    case HioFormatInt32Vec3:        return { DXGI_FORMAT_R32G32B32_SINT, false, false };
    case HioFormatInt32Vec4:        return { DXGI_FORMAT_R32G32B32A32_SINT, false, false };

    default:
        return {};
    }
}

bool LoadAssetBytes(const std::string& filename,
                    std::shared_ptr<const char>& outBuffer,
                    std::vector<uint8_t>& outOwned,
                    const uint8_t*& outPtr,
                    size_t& outSize)
{
    std::shared_ptr<ArAsset> asset = ArGetResolver().OpenAsset(ArResolvedPath(filename));
    if (!asset) {
        return false;
    }

    const size_t size = asset->GetSize();
    if (size == 0) {
        return false;
    }

    outBuffer = asset->GetBuffer();
    if (outBuffer) {
        outPtr = reinterpret_cast<const uint8_t*>(outBuffer.get());
        outSize = size;
        return true;
    }

    outOwned.resize(size);
    if (asset->Read(outOwned.data(), size, 0) != size) {
        outOwned.clear();
        return false;
    }
    outPtr = outOwned.data();
    outSize = size;
    return true;
}

bool ConvertImageToFormat(const DirectX::Image& src, DXGI_FORMAT dstFormat, DirectX::ScratchImage& out)
{
    if (src.format == dstFormat) {
        return SUCCEEDED(out.InitializeFromImage(src));
    }

    if (DirectX::IsCompressed(src.format)) {
        return SUCCEEDED(DirectX::Decompress(src, dstFormat, out));
    }

    // Preserve exact channel values without sRGB round-trip when both formats have the same sRGB state
    if (DirectX::IsSRGB(src.format) && DirectX::IsSRGB(dstFormat)) {
        DirectX::Image linearSrc = src;
        linearSrc.format = DirectX::MakeLinear(src.format);
        if (FAILED(DirectX::Convert(linearSrc, DirectX::MakeLinear(dstFormat),
                                    kNonWicFilterFlags, DirectX::TEX_THRESHOLD_DEFAULT, out))) {
            return false;
        }
        out.OverrideFormat(dstFormat);
        return true;
    }

    return SUCCEEDED(DirectX::Convert(src, dstFormat, kNonWicFilterFlags, DirectX::TEX_THRESHOLD_DEFAULT, out));
}

bool FlipAndCropImage(const DirectX::Image& src,
                      bool flipped,
                      int cropTop,
                      int cropBottom,
                      int cropLeft,
                      int cropRight,
                      DirectX::ScratchImage& out)
{
    const size_t croppedWidth = src.width - static_cast<size_t>(cropLeft + cropRight);
    const size_t croppedHeight = src.height - static_cast<size_t>(cropTop + cropBottom);
    const size_t bppBits = DirectX::BitsPerPixel(src.format);
    if (bppBits == 0 || (bppBits % 8) != 0) {
        return false;
    }
    const size_t bytesPerPixel = bppBits / 8;

    if (FAILED(out.Initialize2D(src.format, croppedWidth, croppedHeight, 1, 1))) {
        return false;
    }
    const DirectX::Image* dst = out.GetImage(0, 0, 0);
    if (!dst) {
        return false;
    }

    const size_t copyRowBytes = croppedWidth * bytesPerPixel;
    const size_t leftOffset = static_cast<size_t>(cropLeft) * bytesPerPixel;

    for (size_t y = 0; y < croppedHeight; ++y) {
        const size_t logicalY = static_cast<size_t>(cropTop) + y;
        const size_t srcY = flipped ? (src.height - 1 - logicalY) : logicalY;
        std::memcpy(dst->pixels + y * dst->rowPitch,
                    src.pixels + srcY * src.rowPitch + leftOffset,
                    copyRowBytes);
    }
    return true;
}

bool ResizeImageNearestFallback(const DirectX::Image& src,
                                size_t dstWidth,
                                size_t dstHeight,
                                DirectX::ScratchImage& out)
{
    const size_t bppBits = DirectX::BitsPerPixel(src.format);
    if (bppBits == 0 || (bppBits % 8) != 0) {
        return false;
    }
    const size_t bytesPerPixel = bppBits / 8;

    if (FAILED(out.Initialize2D(src.format, dstWidth, dstHeight, 1, 1))) {
        return false;
    }
    const DirectX::Image* dst = out.GetImage(0, 0, 0);
    if (!dst) {
        return false;
    }

    for (size_t y = 0; y < dstHeight; ++y) {
        const size_t srcY = std::min(src.height - 1, (y * src.height) / dstHeight);
        const uint8_t* srcRow = src.pixels + srcY * src.rowPitch;
        uint8_t* dstRow = dst->pixels + y * dst->rowPitch;
        for (size_t x = 0; x < dstWidth; ++x) {
            const size_t srcX = std::min(src.width - 1, (x * src.width) / dstWidth);
            std::memcpy(dstRow + x * bytesPerPixel, srcRow + srcX * bytesPerPixel, bytesPerPixel);
        }
    }
    return true;
}

void CopyImageToStorage(const DirectX::Image& src,
                        const StorageDxgiMapping& mapping,
                        HioFormat dstFormat,
                        void* dstData,
                        bool flipped)
{
    const size_t width = src.width;
    const size_t height = src.height;
    auto* dstBytes = static_cast<uint8_t*>(dstData);

    if (mapping.floatToDouble) {
        const int components = HioGetComponentCount(dstFormat);
        const size_t dstRowBytes = width * static_cast<size_t>(components) * sizeof(double);
        for (size_t y = 0; y < height; ++y) {
            const size_t srcY = flipped ? (height - 1 - y) : y;
            const auto* srcFloats = reinterpret_cast<const float*>(src.pixels + srcY * src.rowPitch);
            auto* dstDoubles = reinterpret_cast<double*>(dstBytes + y * dstRowBytes);
            const size_t count = width * static_cast<size_t>(components);
            for (size_t i = 0; i < count; ++i) {
                dstDoubles[i] = static_cast<double>(srcFloats[i]);
            }
        }
        return;
    }

    if (mapping.pack4To3) {
        const size_t elemSize = HioGetDataSizeOfType(dstFormat);
        const size_t srcPixelBytes = elemSize * 4;
        const size_t dstPixelBytes = elemSize * 3;
        const size_t dstRowBytes = width * dstPixelBytes;
        for (size_t y = 0; y < height; ++y) {
            const size_t srcY = flipped ? (height - 1 - y) : y;
            const uint8_t* srcRow = src.pixels + srcY * src.rowPitch;
            uint8_t* dstRow = dstBytes + y * dstRowBytes;
            for (size_t x = 0; x < width; ++x) {
                std::memcpy(dstRow + x * dstPixelBytes, srcRow + x * srcPixelBytes, dstPixelBytes);
            }
        }
        return;
    }

    const size_t dstRowBytes = width * HioGetDataSizeOfFormat(dstFormat);
    for (size_t y = 0; y < height; ++y) {
        const size_t srcY = flipped ? (height - 1 - y) : y;
        std::memcpy(dstBytes + y * dstRowBytes, src.pixels + srcY * src.rowPitch, dstRowBytes);
    }
}

void FillOpaqueAlpha(uint8_t* dstPixelAlpha, HioFormat format)
{
    switch (HioGetHioType(format)) {
    case HioTypeUnsignedByte:
    case HioTypeUnsignedByteSRGB:
        *dstPixelAlpha = 255;
        break;
    case HioTypeSignedByte:
        *reinterpret_cast<int8_t*>(dstPixelAlpha) = 127;
        break;
    case HioTypeHalfFloat: {
        const GfHalf one(1.0f);
        std::memcpy(dstPixelAlpha, &one, sizeof(one));
        break;
    }
    case HioTypeUnsignedShort: {
        const uint16_t maxVal = std::numeric_limits<uint16_t>::max();
        std::memcpy(dstPixelAlpha, &maxVal, sizeof(maxVal));
        break;
    }
    case HioTypeSignedShort: {
        const int16_t maxVal = std::numeric_limits<int16_t>::max();
        std::memcpy(dstPixelAlpha, &maxVal, sizeof(maxVal));
        break;
    }
    default:
        break;
    }
}

} // anonymous namespace

class HioDDS final : public HioImage
{
public:
    using Base = HioImage;

    HioDDS() = default;
    ~HioDDS() override = default;

    bool Read(StorageSpec const& storage) override;
    bool ReadCropped(int const cropTop,
                     int const cropBottom,
                     int const cropLeft,
                     int const cropRight,
                     StorageSpec const& storage) override;
    bool Write(StorageSpec const& storage,
               VtDictionary const& metadata) override;

    std::string const& GetFilename() const override { return _filename; }
    int GetWidth() const override { return _width; }
    int GetHeight() const override { return _height; }
    HioFormat GetFormat() const override { return _format; }
    int GetBytesPerPixel() const override { return static_cast<int>(HioGetDataSizeOfFormat(_format)); }
    int GetNumMipLevels() const override { return _numMipLevels; }
    bool IsColorSpaceSRGB() const override { return _isSRGB; }

    bool GetMetadata(TfToken const& key, VtValue* value) const override;
    bool GetSamplerMetadata(HioAddressDimension dim, HioAddressMode* param) const override;

protected:
    bool _OpenForReading(std::string const& filename,
                         int subimage,
                         int mip,
                         SourceColorSpace sourceColorSpace,
                         bool suppressErrors) override;
    bool _OpenForWriting(std::string const& filename) override;

private:
    std::string _filename;
    int _width = 0;
    int _height = 0;
    int _subimage = 0;
    int _mip = 0;
    int _numMipLevels = 0;
    HioFormat _format = HioFormatInvalid;
    DXGI_FORMAT _srcDxgiFormat = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT _decodedDxgiFormat = DXGI_FORMAT_UNKNOWN;
    DirectX::TexMetadata _metadata{};
    SourceColorSpace _sourceColorSpace = SourceColorSpace::Auto;
    bool _isSRGB = false;
    bool _openedForReading = false;
    bool _openedForWriting = false;
};

TF_REGISTRY_FUNCTION(TfType)
{
    using Image = HioDDS;
    TfType t = TfType::Define<Image, TfType::Bases<Image::Base>>();
    t.SetFactory<HioImageFactory<Image>>();
}

bool HioDDS::_OpenForReading(std::string const& filename,
                             int subimage,
                             int mip,
                             SourceColorSpace sourceColorSpace,
                             bool suppressErrors)
{
    _openedForReading = false;
    _openedForWriting = false;
    _filename = filename;
    _subimage = subimage;
    _mip = mip;
    _sourceColorSpace = sourceColorSpace;

    if (subimage < 0 || mip < 0) {
        return false;
    }

    std::shared_ptr<const char> assetBuffer;
    std::vector<uint8_t> ownedBuffer;
    const uint8_t* dataPtr = nullptr;
    size_t dataSize = 0;
    if (!LoadAssetBytes(_filename, assetBuffer, ownedBuffer, dataPtr, dataSize)) {
        if (!suppressErrors) {
            TF_WARN("HioDDS: Failed to open asset '%s'", _filename.c_str());
        }
        return false;
    }

    DirectX::TexMetadata metadata{};
    const HRESULT hr = DirectX::GetMetadataFromDDSMemory(dataPtr, dataSize, kLoadDdsFlags, metadata);
    if (FAILED(hr)) {
        if (!suppressErrors) {
            TF_WARN("HioDDS: Failed to parse DDS header '%s' (HRESULT=0x%08lx)", _filename.c_str(), static_cast<unsigned long>(hr));
        }
        return false;
    }

    if (static_cast<size_t>(mip) >= metadata.mipLevels) {
        return false;
    }

    if (metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE3D) {
        const size_t mipDepth = std::max<size_t>(1, metadata.depth >> mip);
        if (static_cast<size_t>(subimage) >= mipDepth) {
            return false;
        }
    }
    else {
        if (static_cast<size_t>(subimage) >= metadata.arraySize) {
            return false;
        }
    }

    const size_t mipWidth = std::max<size_t>(1, metadata.width >> mip);
    const size_t mipHeight = std::max<size_t>(1, metadata.height >> mip);
    if (mipWidth == 0 || mipHeight == 0 ||
        mipWidth > static_cast<size_t>(std::numeric_limits<int>::max()) ||
        mipHeight > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return false;
    }

    const ResolvedFormat resolved = ResolveDdsFormat(metadata.format, sourceColorSpace);
    if (resolved.hioFormat == HioFormatInvalid || resolved.decodedDxgiFormat == DXGI_FORMAT_UNKNOWN) {
        if (!suppressErrors) {
            TF_WARN("HioDDS: Unsupported DXGI_FORMAT (%d) in '%s'", static_cast<int>(metadata.format), _filename.c_str());
        }
        return false;
    }

    _metadata = metadata;
    _width = static_cast<int>(mipWidth);
    _height = static_cast<int>(mipHeight);
    _numMipLevels = static_cast<int>(metadata.mipLevels);
    _srcDxgiFormat = metadata.format;
    _decodedDxgiFormat = resolved.decodedDxgiFormat;
    _format = resolved.hioFormat;
    _isSRGB = resolved.isSRGB;
    _openedForReading = true;
    return true;
}

bool HioDDS::_OpenForWriting(std::string const& filename)
{
    _openedForReading = false;
    _openedForWriting = true;
    _filename = filename;
    return true;
}

bool HioDDS::Read(StorageSpec const& storage)
{
    return ReadCropped(0, 0, 0, 0, storage);
}

bool HioDDS::ReadCropped(int const cropTop,
                         int const cropBottom,
                         int const cropLeft,
                         int const cropRight,
                         StorageSpec const& storage)
{
    if (!_openedForReading || !storage.data || storage.width <= 0 || storage.height <= 0) {
        return false;
    }

    if (cropTop < 0 || cropBottom < 0 || cropLeft < 0 || cropRight < 0) {
        return false;
    }

    const int croppedWidth = _width - cropLeft - cropRight;
    const int croppedHeight = _height - cropTop - cropBottom;
    if (croppedWidth <= 0 || croppedHeight <= 0) {
        return false;
    }

    const StorageDxgiMapping storageMapping = ResolveStorageDxgiFormat(storage.format);
    if (storageMapping.dxgiFormat == DXGI_FORMAT_UNKNOWN) {
        TF_WARN("HioDDS: Unsupported destination HioFormat (%d) for '%s'",
                static_cast<int>(storage.format), _filename.c_str());
        return false;
    }

    std::shared_ptr<const char> assetBuffer;
    std::vector<uint8_t> ownedBuffer;
    const uint8_t* dataPtr = nullptr;
    size_t dataSize = 0;
    if (!LoadAssetBytes(_filename, assetBuffer, ownedBuffer, dataPtr, dataSize)) {
        TF_WARN("HioDDS: Failed to open asset '%s'", _filename.c_str());
        return false;
    }

    DirectX::TexMetadata metadata{};
    DirectX::ScratchImage loaded;
    const HRESULT hr = DirectX::LoadFromDDSMemory(dataPtr, dataSize, kLoadDdsFlags, &metadata, loaded);
    if (FAILED(hr)) {
        TF_WARN("HioDDS: Failed to load DDS '%s' (HRESULT=0x%08lx)", _filename.c_str(), static_cast<unsigned long>(hr));
        return false;
    }

    const size_t item = (metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE3D) ? 0 : static_cast<size_t>(_subimage);
    const size_t slice = (metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE3D) ? static_cast<size_t>(_subimage) : 0;
    const DirectX::Image* srcImage = loaded.GetImage(static_cast<size_t>(_mip), item, slice);
    if (!srcImage || !srcImage->pixels) {
        return false;
    }

    // Handle typeless images and sourceColorSpace overrides before decompression/conversion
    DirectX::Image concreteSrc = *srcImage;
    concreteSrc.format = NormalizeTypelessFormat(concreteSrc.format);
    if (_sourceColorSpace == SourceColorSpace::Raw) {
        concreteSrc.format = DirectX::MakeLinear(concreteSrc.format);
    }
    else if (_sourceColorSpace == SourceColorSpace::SRGB) {
        concreteSrc.format = DirectX::MakeSRGB(concreteSrc.format);
    }

    const DirectX::Image* current = &concreteSrc;
    DirectX::ScratchImage decodedScratch;
    if (current->format != _decodedDxgiFormat) {
        if (!ConvertImageToFormat(*current, _decodedDxgiFormat, decodedScratch)) {
            TF_WARN("HioDDS: Failed to decode format (%d -> %d) for '%s'",
                    static_cast<int>(current->format), static_cast<int>(_decodedDxgiFormat), _filename.c_str());
            return false;
        }
        current = decodedScratch.GetImage(0, 0, 0);
        if (!current) {
            return false;
        }
    }

    const bool needsCrop = (cropTop != 0 || cropBottom != 0 || cropLeft != 0 || cropRight != 0);
    const bool needsResize = (croppedWidth != storage.width || croppedHeight != storage.height);
    const bool sameFormat = (storage.format == _format && !storageMapping.pack4To3 && !storageMapping.floatToDouble);

    // Fast path: no crop, no resize, no format conversion -> copy directly to caller buffer
    if (!needsCrop && !needsResize && sameFormat) {
        CopyImageToStorage(*current, storageMapping, storage.format, storage.data, storage.flipped);
        return true;
    }

    // Step 1 & 2: Flip and/or crop into an intermediate ScratchImage (matching HioOIIO / Hio_StbImage order: flip then crop)
    DirectX::ScratchImage croppedScratch;
    bool alreadyFlipped = false;
    if (needsCrop || (storage.flipped && needsResize)) {
        if (!FlipAndCropImage(*current, storage.flipped, cropTop, cropBottom, cropLeft, cropRight, croppedScratch)) {
            return false;
        }
        current = croppedScratch.GetImage(0, 0, 0);
        if (!current) {
            return false;
        }
        alreadyFlipped = storage.flipped;
    }

    // Step 3: Resize if requested dimensions differ from cropped dimensions
    DirectX::ScratchImage resizedScratch;
    if (needsResize) {
        const HRESULT resizeHr = DirectX::Resize(
            *current,
            static_cast<size_t>(storage.width),
            static_cast<size_t>(storage.height),
            DirectX::TEX_FILTER_DEFAULT | kNonWicFilterFlags,
            resizedScratch);
        if (FAILED(resizeHr)) {
            if (!ResizeImageNearestFallback(*current,
                                            static_cast<size_t>(storage.width),
                                            static_cast<size_t>(storage.height),
                                            resizedScratch)) {
                TF_WARN("HioDDS: Failed to resize '%s' (HRESULT=0x%08lx)",
                        _filename.c_str(), static_cast<unsigned long>(resizeHr));
                return false;
            }
        }
        current = resizedScratch.GetImage(0, 0, 0);
        if (!current) {
            return false;
        }
    }

    // Step 4: Convert format if storage.format differs from current image format
    DirectX::ScratchImage convertedScratch;
    if (!sameFormat && current->format != storageMapping.dxgiFormat) {
        if (!ConvertImageToFormat(*current, storageMapping.dxgiFormat, convertedScratch)) {
            TF_WARN("HioDDS: Failed to convert format (%d -> %d) for '%s'",
                    static_cast<int>(current->format), static_cast<int>(storageMapping.dxgiFormat), _filename.c_str());
            return false;
        }
        current = convertedScratch.GetImage(0, 0, 0);
        if (!current) {
            return false;
        }
    }

    const bool applyFlipOnCopy = storage.flipped && !alreadyFlipped;
    CopyImageToStorage(*current, storageMapping, storage.format, storage.data, applyFlipOnCopy);
    return true;
}

bool HioDDS::Write(StorageSpec const& storage, VtDictionary const&)
{
    if (!_openedForWriting || !storage.data || storage.width <= 0 || storage.height <= 0) {
        return false;
    }

    const StorageDxgiMapping mapping = ResolveStorageDxgiFormat(storage.format);
    if (mapping.dxgiFormat == DXGI_FORMAT_UNKNOWN) {
        TF_WARN("HioDDS: Unsupported HioFormat (%d) for writing '%s'",
                static_cast<int>(storage.format), _filename.c_str());
        return false;
    }

    DirectX::ScratchImage scratch;
    if (FAILED(scratch.Initialize2D(mapping.dxgiFormat,
                                    static_cast<size_t>(storage.width),
                                    static_cast<size_t>(storage.height),
                                    1, 1))) {
        return false;
    }
    const DirectX::Image* dst = scratch.GetImage(0, 0, 0);
    if (!dst || !dst->pixels) {
        return false;
    }

    const auto* srcBytes = static_cast<const uint8_t*>(storage.data);
    const size_t width = static_cast<size_t>(storage.width);
    const size_t height = static_cast<size_t>(storage.height);

    if (mapping.floatToDouble) {
        const int components = HioGetComponentCount(storage.format);
        const size_t srcRowBytes = width * static_cast<size_t>(components) * sizeof(double);
        for (size_t y = 0; y < height; ++y) {
            const size_t srcY = storage.flipped ? (height - 1 - y) : y;
            const auto* srcDoubles = reinterpret_cast<const double*>(srcBytes + srcY * srcRowBytes);
            auto* dstFloats = reinterpret_cast<float*>(dst->pixels + y * dst->rowPitch);
            const size_t count = width * static_cast<size_t>(components);
            for (size_t i = 0; i < count; ++i) {
                dstFloats[i] = static_cast<float>(srcDoubles[i]);
            }
        }
    }
    else if (mapping.pack4To3) {
        const size_t elemSize = HioGetDataSizeOfType(storage.format);
        const size_t srcPixelBytes = elemSize * 3;
        const size_t dstPixelBytes = elemSize * 4;
        const size_t srcRowBytes = width * srcPixelBytes;
        for (size_t y = 0; y < height; ++y) {
            const size_t srcY = storage.flipped ? (height - 1 - y) : y;
            const uint8_t* srcRow = srcBytes + srcY * srcRowBytes;
            uint8_t* dstRow = dst->pixels + y * dst->rowPitch;
            for (size_t x = 0; x < width; ++x) {
                uint8_t* dstPx = dstRow + x * dstPixelBytes;
                std::memcpy(dstPx, srcRow + x * srcPixelBytes, srcPixelBytes);
                FillOpaqueAlpha(dstPx + srcPixelBytes, storage.format);
            }
        }
    }
    else {
        const size_t srcRowBytes = width * HioGetDataSizeOfFormat(storage.format);
        for (size_t y = 0; y < height; ++y) {
            const size_t srcY = storage.flipped ? (height - 1 - y) : y;
            std::memcpy(dst->pixels + y * dst->rowPitch, srcBytes + srcY * srcRowBytes, srcRowBytes);
        }
    }

    DirectX::Blob blob;
    const HRESULT hr = DirectX::SaveToDDSMemory(*dst, DirectX::DDS_FLAGS_FORCE_DX10_EXT, blob);
    if (FAILED(hr)) {
        TF_WARN("HioDDS: Failed to encode DDS '%s' (HRESULT=0x%08lx)",
                _filename.c_str(), static_cast<unsigned long>(hr));
        return false;
    }

    ArResolver& resolver = ArGetResolver();
    const ArResolvedPath resolved = resolver.ResolveForNewAsset(_filename);
    std::shared_ptr<ArWritableAsset> writable = resolver.OpenAssetForWrite(
        resolved.empty() ? ArResolvedPath(_filename) : resolved,
        ArResolver::WriteMode::Replace);
    if (!writable) {
        TF_WARN("HioDDS: Failed to open '%s' for writing", _filename.c_str());
        return false;
    }

    const size_t written = writable->Write(blob.GetConstBufferPointer(), blob.GetBufferSize(), 0);
    if (written != blob.GetBufferSize() || !writable->Close()) {
        TF_WARN("HioDDS: Failed to write DDS '%s'", _filename.c_str());
        return false;
    }

    _width = storage.width;
    _height = storage.height;
    _format = storage.format;
    _numMipLevels = 1;
    _isSRGB = (HioGetHioType(storage.format) == HioTypeUnsignedByteSRGB);
    return true;
}

bool HioDDS::GetMetadata(TfToken const& key, VtValue* value) const
{
    if (!_openedForReading || !value) {
        return false;
    }
    if (key == "dxgiFormat") {
        *value = static_cast<int>(_srcDxgiFormat);
        return true;
    }
    if (key == "mipLevels") {
        *value = _numMipLevels;
        return true;
    }
    if (key == "arraySize") {
        *value = static_cast<int>(_metadata.arraySize);
        return true;
    }
    if (key == "depth") {
        *value = static_cast<int>(_metadata.depth);
        return true;
    }
    if (key == "isCubemap") {
        *value = _metadata.IsCubemap();
        return true;
    }
    return false;
}

bool HioDDS::GetSamplerMetadata(HioAddressDimension, HioAddressMode*) const
{
    return false;
}

PXR_NAMESPACE_CLOSE_SCOPE
