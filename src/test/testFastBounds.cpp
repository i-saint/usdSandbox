#include "../istTerrain/pch.h"
#include "../istTerrain/meshUtils.h"

#include <pxr/base/gf/rotation.h>
#include <pxr/base/tf/errorMark.h>
#include <pxr/usd/usdGeom/cube.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/scope.h>
#include <pxr/usd/usdGeom/sphere.h>
#include <pxr/usd/usdGeom/xform.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdGeom/xformCommonAPI.h>
#include <pxr/usd/usdSkel/animation.h>
#include <pxr/usd/usdSkel/bakeSkinning.h>
#include <pxr/usd/usdSkel/bindingAPI.h>
#include <pxr/usd/usdSkel/blendShape.h>
#include <pxr/usd/usdSkel/root.h>
#include <pxr/usd/usdSkel/skeleton.h>
#include <pxr/usd/usdSkel/tokens.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <random>

__declspec(noinline) static GfRange3f ReferenceBounds(std::span<const GfVec3f> points)
{
    GfRange3f bounds;
    for (const GfVec3f& point : points)
        bounds.UnionWith(point);
    return bounds;
}

static bool Verify(std::span<const GfVec3f> points)
{
    const GfRange3f expected = ReferenceBounds(points);
    const GfRange3f actual = FastBounds(points);
    if (expected.GetMin() != actual.GetMin() || expected.GetMax() != actual.GetMax()) {
        std::cerr << "Bounds mismatch for " << points.size() << " points\n";
        return false;
    }
    return true;
}

static const GfMatrix4f kProjective(
     2.0f,  1.0f, -3.0f, 1.0f,
    -1.0f,  3.0f,  2.0f, 0.0f,
     4.0f, -2.0f,  0.5f, 0.0f,
     5.0f,  7.0f, -9.0f, 0.0f);

static bool VerifyTransforms(std::span<GfVec3f> points, const GfMatrix4f& transform)
{
    const std::vector<GfVec3f> original(points.begin(), points.end());
    std::vector<GfVec3f> output(points.size());
    const auto verify = [&](std::span<const GfVec3f> expectedInput, std::span<const GfVec3f> actual,
                            bool isPoint, const char* mode) {
        for (size_t i = 0; i < actual.size(); ++i) {
            const GfVec3f expected = isPoint ? transform.Transform(expectedInput[i]) : transform.TransformDir(expectedInput[i]);
            for (size_t axis = 0; axis < 3; ++axis) {
                if (actual[i][axis] != expected[axis] &&
                    !(std::isnan(actual[i][axis]) && std::isnan(expected[axis]))) {
                    std::cerr << (isPoint ? "Point" : "Vector") << " transform mismatch (" << mode << ") at vertex "
                              << i << ", axis " << axis << " for " << actual.size() << " vertices\n";
                    return false;
                }
            }
        }
        return true;
    };

    for (bool isPoint : {true, false}) {
        if (isPoint)
            TransformPoints(output, original, transform);
        else
            TransformVectors(output, original, transform);
        if (!verify(original, output, isPoint, "separate buffers")) return false;

        std::copy(original.begin(), original.end(), points.begin());
        const std::span<const GfVec3f> input(points.data(), points.size());
        if (isPoint)
            TransformPoints(points, input, transform);
        else
            TransformVectors(points, input, transform);
        if (!verify(original, points, isPoint, "aliased buffers")) return false;
    }
    std::copy(original.begin(), original.end(), points.begin());
    return true;
}

template<class Pixel>
__declspec(noinline) static void ReferenceNormalMap(std::span<RGBu8> output, std::span<const Pixel> input)
{
    for (size_t i = 0; i < input.size(); ++i) {
        uint8_t x, y;
        if constexpr (std::is_same_v<Pixel, RGu8>) {
            x = input[i].r;
            y = input[i].g;
        }
        else {
            x = input[i].g;
            y = input[i].a;
        }
        const int sx = 2 * static_cast<int>(x) - 255;
        const int sy = 2 * static_cast<int>(y) - 255;
        const int squaredZ = std::max(0, 255 * 255 - sx * sx - sy * sy);
        output[i] = {x, y, static_cast<uint8_t>((255 + static_cast<int>(std::sqrt(static_cast<float>(squaredZ)))) / 2)};
    }
}

static bool TestNormalMaps()
{
    constexpr size_t count = 256 * 256;
    std::vector<RGu8> rg(count);
    std::vector<RGBAu8> rgba(count);
    for (size_t i = 0; i < count; ++i) {
        rg[i] = {static_cast<uint8_t>(i / 256), static_cast<uint8_t>(i % 256)};
        rgba[i] = {17, rg[i].r, 239, rg[i].g};
    }

    const auto verify = [&](std::span<const RGBu8> result) {
        for (size_t i = 0; i < count; ++i) {
            const int sx = 2 * static_cast<int>(rg[i].r) - 255;
            const int sy = 2 * static_cast<int>(rg[i].g) - 255;
            const int remaining = std::max(0, 65025 - sx * sx - sy * sy);
            const int expectedZ = static_cast<int>((255.0 + std::sqrt(static_cast<double>(remaining))) / 2.0);
            if (result[i].r != rg[i].r || result[i].g != rg[i].g || result[i].b != expectedZ) {
                std::cerr << "Normal map mismatch at " << i << "\n";
                return false;
            }
        }
        return true;
    };

    std::vector<RGBu8> output(count + 1, {42, 43, 44});
    ReconstructNormalMapRGu8(output, rg);
    if (!verify(output) || output.back().r != 42 || output.back().g != 43 || output.back().b != 44) return false;
    ReconstructNormalMapGAu8(output, rgba);
    if (!verify(output) || output.back().r != 42 || output.back().g != 43 || output.back().b != 44) return false;

    std::vector<RGBu8> inPlaceRG(count);
    std::memcpy(inPlaceRG.data(), rg.data(), count * sizeof(RGu8));
    ReconstructNormalMapRGu8(inPlaceRG, {reinterpret_cast<const RGu8*>(inPlaceRG.data()), count});
    if (!verify(inPlaceRG)) return false;
    std::vector<RGBAu8> inPlaceGA = rgba;
    auto* inPlaceGAOutput = reinterpret_cast<RGBu8*>(inPlaceGA.data());
    ReconstructNormalMapGAu8({inPlaceGAOutput, count}, inPlaceGA);
    std::memcpy(output.data(), inPlaceGA.data(), count * sizeof(RGBu8));
    if (!verify(output)) return false;

    for (size_t n = 0; n <= 33; ++n) {
        std::vector<RGBu8> expected(n + 1, {91, 92, 93});
        const std::span<const RGu8> src(rg.data() + 127, n);
        ReconstructNormalMapRGu8(expected, src);
        std::vector<RGBu8> expanded(n + 1, {91, 92, 93});
        std::memcpy(expanded.data(), src.data(), n * sizeof(RGu8));
        ReconstructNormalMapRGu8(std::span<RGBu8>(expanded.data(), n),
            {reinterpret_cast<const RGu8*>(expanded.data()), n});
        if (std::memcmp(expected.data(), expanded.data(), (n + 1) * sizeof(RGBu8)) != 0) {
            std::cerr << "In-place RG mismatch for " << n << " pixels\n";
            return false;
        }
        std::vector<RGBAu8> compressed(rgba.begin() + 127, rgba.begin() + 127 + n);
        auto* dst = reinterpret_cast<RGBu8*>(compressed.data());
        ReconstructNormalMapGAu8({dst, n}, compressed);
        if (n != 0 && std::memcmp(expected.data(), compressed.data(), n * sizeof(RGBu8)) != 0) {
            std::cerr << "In-place GA mismatch for " << n << " pixels\n";
            return false;
        }
    }

    ReconstructNormalMapRGu8({}, {});
    ReconstructNormalMapGAu8({}, {});
    for (bool ga : {false, true}) {
        RGBu8 result[] = {{91, 92, 93}};
        const RGu8 rgInput[] = {{1, 2}, {3, 4}};
        const RGBAu8 rgbaInput[] = {{1, 2, 3, 4}, {5, 6, 7, 8}};
        TfErrorMark errors;
        if (ga)
            ReconstructNormalMapGAu8(result, rgbaInput);
        else
            ReconstructNormalMapRGu8(result, rgInput);
        if (errors.IsClean() || result[0].r != 91 || result[0].g != 92 || result[0].b != 93) {
            std::cerr << "Insufficient normal map output was not rejected\n";
            return false;
        }
        errors.Clear();
    }

    const auto benchmark = [&](auto function, auto input) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 128; ++i)
            function(std::span<RGBu8>(output.data(), count), input);
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    const std::span<const RGu8> rgInput = rg;
    const std::span<const RGBAu8> rgbaInput = rgba;
    const double rgReference = benchmark(ReferenceNormalMap<RGu8>, rgInput);
    const double rgAvx = benchmark(ReconstructNormalMapRGu8, rgInput);
    const double gaReference = benchmark(ReferenceNormalMap<RGBAu8>, rgbaInput);
    const double gaAvx = benchmark(ReconstructNormalMapGAu8, rgbaInput);
    std::cout << "Normal maps, scalar / AVX2: RG " << rgReference << " / " << rgAvx
              << " ms, GA " << gaReference << " / " << gaAvx << " ms\n";
    return true;
}

static bool TestHalfNormalMaps()
{
    constexpr size_t count = 65536;
    std::vector<RGf16> rg(count);
    std::vector<RGBAf16> rgba(count);
    for (size_t i = 0; i < count; ++i) {
        rg[i] = {GfHalf(static_cast<float>(i / 256) / 255.0f), GfHalf(static_cast<float>(i % 256) / 255.0f)};
        rgba[i] = {GfHalf(0.25f), rg[i].r, GfHalf(0.75f), rg[i].g};
    }
    const auto verify = [&](std::span<const RGBf16> result, std::span<const RGf16> source) {
        for (size_t i = 0; i < source.size(); ++i) {
            const float x = 2.0f * static_cast<float>(source[i].r) - 1.0f;
            const float y = 2.0f * static_cast<float>(source[i].g) - 1.0f;
            const float squaredZ = std::max(0.0f, 1.0f - x * x - y * y);
            const GfHalf z((std::sqrt(squaredZ) + 1.0f) * 0.5f);
            if (result[i].r.bits() != source[i].r.bits() || result[i].g.bits() != source[i].g.bits() ||
                result[i].b.bits() != z.bits()) {
                std::cerr << "Half normal map mismatch at " << i << " of " << source.size() << "\n";
                return false;
            }
        }
        return true;
    };
    std::vector<RGBf16> result(count + 1, {GfHalf(0.25f), GfHalf(0.5f), GfHalf(0.75f)});
    ReconstructNormalMapRGf16(result, rg);
    if (!verify(result, rg) || result.back().b != GfHalf(0.75f)) return false;
    ReconstructNormalMapGAf16(result, rgba);
    if (!verify(result, rg) || result.back().b != GfHalf(0.75f)) return false;

    for (size_t n = 0; n <= 33; ++n) {
        const std::span<const RGf16> source(rg.data() + 257, n);
        std::vector<RGBf16> expanded(n + 1, {GfHalf(0.25f), GfHalf(0.5f), GfHalf(0.75f)});
        std::memcpy(expanded.data(), source.data(), n * sizeof(RGf16));
        ReconstructNormalMapRGf16({expanded.data(), n}, {reinterpret_cast<const RGf16*>(expanded.data()), n});
        if (!verify(expanded, source) || expanded.back().b != GfHalf(0.75f)) return false;
        std::vector<RGBAf16> compressed(rgba.begin() + 257, rgba.begin() + 257 + n);
        ReconstructNormalMapGAf16({reinterpret_cast<RGBf16*>(compressed.data()), n}, compressed);
        std::vector<RGBf16> decoded(n);
        if (n != 0) std::memcpy(decoded.data(), compressed.data(), n * sizeof(RGBf16));
        if (!verify(decoded, source)) return false;
        ReconstructNormalMapRGf16({result.data(), n}, source);
        if (!verify({result.data(), n}, source)) return false;
    }
    ReconstructNormalMapRGf16({}, {});
    ReconstructNormalMapGAf16({}, {});
    for (bool ga : {false, true}) {
        RGBf16 output[] = {{GfHalf(0.25f), GfHalf(0.5f), GfHalf(0.75f)}};
        TfErrorMark errors;
        if (ga)
            ReconstructNormalMapGAf16(output, {rgba.data(), 2});
        else
            ReconstructNormalMapRGf16(output, {rg.data(), 2});
        if (errors.IsClean() || output[0].r != GfHalf(0.25f) || output[0].g != GfHalf(0.5f) || output[0].b != GfHalf(0.75f)) {
            std::cerr << "Insufficient half normal map output was not rejected\n";
            return false;
        }
        errors.Clear();
    }
    return true;
}

static bool TestNormalizeVectors()
{
    std::vector<GfVec3f> original = {
        GfVec3f(0.0f), GfVec3f(1e-8f, -2e-8f, 3e-8f), GfVec3f(1.0f, 2.0f, 3.0f),
        GfVec3f(-4.0f, 5.0f, -6.0f), GfVec3f(7.0f, 0.0f, 0.0f), GfVec3f(0.0f, -8.0f, 0.0f),
        GfVec3f(0.0f, 0.0f, 9.0f), GfVec3f(-1.0f, -2.0f, -3.0f), GfVec3f(12.0f, 5.0f, 0.0f),
        GfVec3f(0.25f, -0.5f, 1.0f), GfVec3f(3.0f, 4.0f, 12.0f)
    };
    std::vector<GfVec3f> output(original.size());
    for (size_t count = 0; count <= original.size(); ++count) {
        NormalizeVectors(std::span<GfVec3f>(output.data(), count), std::span<const GfVec3f>(original.data(), count));
        for (size_t i = 0; i < count; ++i) {
            const GfVec3f expected = original[i].GetNormalized();
            for (size_t axis = 0; axis < 3; ++axis) {
                if (std::abs(output[i][axis] - expected[axis]) > 1e-6f) {
                    std::cerr << "Normalize mismatch at vertex " << i << ", axis " << axis << "\n";
                    return false;
                }
            }
        }
    }

    std::vector<GfVec3f> inPlace = original;
    NormalizeVectors(inPlace, std::span<const GfVec3f>(inPlace.data(), inPlace.size()));
    for (size_t i = 0; i < inPlace.size(); ++i) {
        const GfVec3f expected = original[i].GetNormalized();
        for (size_t axis = 0; axis < 3; ++axis) {
            if (std::abs(inPlace[i][axis] - expected[axis]) > 1e-6f) {
                std::cerr << "In-place normalize mismatch at vertex " << i << ", axis " << axis << "\n";
                return false;
            }
        }
    }
    return true;
}

template<class T, int Components>
static float LerpComponent(const T& value, size_t component)
{
    if constexpr (std::is_same_v<T, float>)
        return value;
    else
        return value[component];
}

template<class T, int Components>
static bool TestLerpType()
{
    constexpr size_t testSize = 19;
    constexpr float weight = 0.37f;
    std::vector<T> a(testSize), b(testSize), output(testSize);
    for (size_t i = 0; i < testSize; ++i) {
        for (int component = 0; component < Components; ++component) {
            const float av = static_cast<float>(i * 3 + component) - 12.0f;
            const float bv = 20.0f - static_cast<float>(i * 2 + component * 4);
            if constexpr (std::is_same_v<T, float>) {
                a[i] = av;
                b[i] = bv;
            }
            else {
                a[i][component] = av;
                b[i][component] = bv;
            }
        }
    }

    const auto verify = [&](std::span<const T> srcA, std::span<const T> srcB,
                            std::span<const T> actual, const char* mode) {
        for (size_t i = 0; i < actual.size(); ++i) {
            for (int component = 0; component < Components; ++component) {
                const float expected = LerpComponent<T, Components>(srcA[i], component) * (1.0f - weight) +
                    LerpComponent<T, Components>(srcB[i], component) * weight;
                if (std::abs(LerpComponent<T, Components>(actual[i], component) - expected) > 1e-5f) {
                    std::cerr << "Lerp mismatch (" << mode << ") at item " << i << ", component " << component << "\n";
                    return false;
                }
            }
        }
        return true;
    };

    for (size_t count = 0; count <= testSize; ++count) {
        const std::span<const T> srcA(a.data(), count), srcB(b.data(), count);
        std::span<T> dst(output.data(), count);
        Lerp(dst, srcA, srcB, weight);
        if (!verify(srcA, srcB, dst, "separate buffers")) return false;

        std::vector<T> aliasA(a.begin(), a.begin() + count);
        Lerp(std::span<T>(aliasA), std::span<const T>(aliasA), srcB, weight);
        if (!verify(srcA, srcB, aliasA, "first input alias")) return false;

        std::vector<T> aliasB(b.begin(), b.begin() + count);
        Lerp(std::span<T>(aliasB), srcA, std::span<const T>(aliasB), weight);
        if (!verify(srcA, srcB, aliasB, "second input alias")) return false;
    }
    return true;
}

static bool TestLerp()
{
    return TestLerpType<float, 1>() && TestLerpType<GfVec2f, 2>() && TestLerpType<GfVec3f, 3>();
}

static bool TestTransforms()
{
    GfMatrix4f affine = kProjective;
    affine[0][3] = 0.0f;
    affine[3][3] = 1.0f;
    GfVec3f points[25];
    for (int i = 0; i < 25; ++i)
        points[i] = GfVec3f(float(i % 7 - 3), float(i - 8), float(i % 5 - 2));
    points[2][0] = std::numeric_limits<float>::infinity();
    points[10][1] = std::numeric_limits<float>::quiet_NaN();
    for (const GfMatrix4f& transform : {GfMatrix4f(1.0f), affine, kProjective}) {
        for (size_t count = 0; count <= 24; ++count) {
            if (!VerifyTransforms({points + 1, count}, transform)) return false;
        }
    }
    return true;
}

static bool TestTangents()
{
    constexpr size_t triangleCount = 10;
    std::vector<GfVec3f> vertices;
    std::vector<GfVec2f> uvs;
    std::vector<GfVec3f> normals;
    std::vector<int> indices;
    vertices.emplace_back(0.0f, 0.0f, 0.0f);
    uvs.emplace_back(0.0f, 0.0f);
    normals.emplace_back(0.0f, 0.0f, 1.0f);
    constexpr float tau = 6.28318530718f;
    for (size_t i = 0; i < triangleCount; ++i) {
        const float angle = tau * static_cast<float>(i) / static_cast<float>(triangleCount);
        const float x = std::cos(angle), y = std::sin(angle);
        vertices.emplace_back(x, y, 0.0f);
        uvs.emplace_back(x, y);
        normals.emplace_back(0.0f, 0.0f, 1.0f);
    }
    for (size_t triangle = 0; triangle < triangleCount; ++triangle) {
        indices.insert(indices.end(), {0, static_cast<int>(triangle + 1),
            static_cast<int>((triangle + 1) % triangleCount + 1)});
    }
    vertices.emplace_back(100.0f, 100.0f, 0.0f);
    uvs.emplace_back(0.0f, 0.0f);
    normals.emplace_back(0.0f, 0.0f, 1.0f);

    std::vector<GfVec4f> tangents4(vertices.size());
    std::vector<GfVec3f> tangents3(vertices.size());
    GenerateTangentsTriangleIndexed(tangents4, vertices, uvs, normals, indices);
    GenerateTangentsTriangleIndexed(tangents3, vertices, uvs, normals, indices);
    for (size_t i = 0; i <= triangleCount; ++i) {
        if (std::abs(tangents4[i][0] - 1.0f) > 1e-5f || std::abs(tangents4[i][1]) > 1e-5f ||
            std::abs(tangents4[i][2]) > 1e-5f || tangents4[i][3] != 1.0f ||
            tangents3[i] != GfVec3f(tangents4[i][0], tangents4[i][1], tangents4[i][2])) {
            std::cerr << "Indexed tangent mismatch at vertex " << i << "\n";
            return false;
        }
    }
    if (std::abs(tangents4.back()[0] - 1.0f) > 1e-5f || tangents4.back()[3] != 1.0f) {
        std::cerr << "Unused vertex tangent fallback mismatch\n";
        return false;
    }

    std::vector<GfVec3f> triangleVertices = {GfVec3f(0, 0, 0), GfVec3f(1, 0, 0), GfVec3f(0, 1, 0)};
    std::vector<GfVec3f> triangleNormals(3, GfVec3f(0, 0, 1));
    const int triangleIndices[] = {0, 1, 2};
    std::vector<GfVec2f> mirroredUvs = {GfVec2f(0, 0), GfVec2f(1, 0), GfVec2f(0, -1)};
    GfVec4f mirrored[3];
    GenerateTangentsTriangleIndexed(mirrored, triangleVertices, mirroredUvs, triangleNormals, triangleIndices);
    for (const GfVec4f& tangent : mirrored) {
        if (std::abs(tangent[0] - 1.0f) > 1e-5f || tangent[3] != -1.0f) {
            std::cerr << "Mirrored-UV tangent handedness mismatch\n";
            return false;
        }
    }

    std::vector<GfVec2f> degenerateUvs(3, GfVec2f(0.0f));
    GfVec4f fallback[3];
    GenerateTangentsTriangleIndexed(fallback, triangleVertices, degenerateUvs, triangleNormals, triangleIndices);
    for (const GfVec4f& tangent : fallback) {
        if (std::abs(tangent[0] - 1.0f) > 1e-5f || std::abs(tangent[1]) > 1e-5f ||
            std::abs(tangent[2]) > 1e-5f || tangent[3] != 1.0f) {
            std::cerr << "Degenerate-UV tangent fallback mismatch\n";
            return false;
        }
    }
    return true;
}

static bool TestNormalMapPageBoundary()
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const size_t pageSize = info.dwPageSize;
    auto* memory = static_cast<unsigned char*>(VirtualAlloc(nullptr, pageSize * 4, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!memory) { std::cerr << "VirtualAlloc failed\n"; return false; }
    DWORD previous;
    if (!VirtualProtect(memory + pageSize, pageSize, PAGE_NOACCESS, &previous) ||
        !VirtualProtect(memory + pageSize * 3, pageSize, PAGE_NOACCESS, &previous)) {
        std::cerr << "VirtualProtect failed\n";
        VirtualFree(memory, 0, MEM_RELEASE);
        return false;
    }
    auto* sourceEnd = memory + pageSize;
    auto* outputEnd = memory + pageSize * 3;
    bool ok = true;
    for (size_t count = 0; count <= 33 && ok; ++count) {
        auto* output = reinterpret_cast<RGBu8*>(outputEnd - count * sizeof(RGBu8));
        auto* rg = reinterpret_cast<RGu8*>(sourceEnd - count * sizeof(RGu8));
        for (size_t i = 0; i < count; ++i)
            new (rg + i) RGu8{static_cast<uint8_t>(i * 7), static_cast<uint8_t>(255 - i * 5)};
        std::vector<RGBu8> expected(count);
        ReferenceNormalMap<RGu8>(expected, {rg, count});
        ReconstructNormalMapRGu8({output, count}, {rg, count});
        ok = count == 0 || std::memcmp(output, expected.data(), count * sizeof(RGBu8)) == 0;

        auto* rgba = reinterpret_cast<RGBAu8*>(sourceEnd - count * sizeof(RGBAu8));
        for (size_t i = 0; i < count; ++i)
            new (rgba + i) RGBAu8{0, static_cast<uint8_t>(i * 7), 0, static_cast<uint8_t>(255 - i * 5)};
        ReconstructNormalMapGAu8({output, count}, {rgba, count});
        ok = ok && (count == 0 || std::memcmp(output, expected.data(), count * sizeof(RGBu8)) == 0);

        auto* halfOutput = reinterpret_cast<RGBf16*>(outputEnd - count * sizeof(RGBf16));
        auto* halfRg = reinterpret_cast<RGf16*>(sourceEnd - count * sizeof(RGf16));
        std::vector<RGBf16> halfExpected(count);
        for (size_t i = 0; i < count; ++i) {
            const GfHalf x(static_cast<float>(i) / 64.0f);
            const GfHalf y(0.5f);
            new (halfRg + i) RGf16{x, y};
            const float sx = 2.0f * static_cast<float>(x) - 1.0f;
            const float sy = 2.0f * static_cast<float>(y) - 1.0f;
            halfExpected[i] = {x, y, GfHalf((std::sqrt(std::max(0.0f, 1.0f - sx * sx - sy * sy)) + 1.0f) * 0.5f)};
        }
        ReconstructNormalMapRGf16({halfOutput, count}, {halfRg, count});
        ok = ok && (count == 0 || std::memcmp(halfOutput, halfExpected.data(), count * sizeof(RGBf16)) == 0);
        auto* halfRgba = reinterpret_cast<RGBAf16*>(sourceEnd - count * sizeof(RGBAf16));
        for (size_t i = 0; i < count; ++i)
            new (halfRgba + i) RGBAf16{GfHalf(0.0f), GfHalf(static_cast<float>(i) / 64.0f), GfHalf(0.0f), GfHalf(0.5f)};
        ReconstructNormalMapGAf16({halfOutput, count}, {halfRgba, count});
        ok = ok && (count == 0 || std::memcmp(halfOutput, halfExpected.data(), count * sizeof(RGBf16)) == 0);
    }
    if (!VirtualFree(memory, 0, MEM_RELEASE)) {
        std::cerr << "VirtualFree failed\n";
        return false;
    }
    if (!ok) std::cerr << "Normal map page boundary mismatch\n";
    return ok;
}

static bool TestPageBoundary()
{
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const size_t pageSize = info.dwPageSize;
    void* memory = VirtualAlloc(nullptr, pageSize * 2, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!memory) { std::cerr << "VirtualAlloc failed\n"; return false; }
    auto* boundary = static_cast<unsigned char*>(memory) + pageSize;
    DWORD previous;
    if (!VirtualProtect(boundary, pageSize, PAGE_NOACCESS, &previous)) {
        std::cerr << "VirtualProtect failed\n";
        VirtualFree(memory, 0, MEM_RELEASE);
        return false;
    }
    bool ok = true;
    for (size_t count = 0; count <= 64 && ok; ++count) {
        auto* points = reinterpret_cast<GfVec3f*>(boundary - count * sizeof(GfVec3f));
        for (size_t i = 0; i < count; ++i)
            new (points + i) GfVec3f(float(i), -float(i), float(i % 7));
        ok = Verify({points, count}) && VerifyTransforms({points, count}, kProjective);
        for (size_t i = 0; i < count; ++i)
            points[i].~GfVec3f();
    }
    if (!VirtualFree(memory, 0, MEM_RELEASE)) {
        std::cerr << "VirtualFree failed\n";
        return false;
    }
    return ok;
}

static bool NearVec3f(const GfVec3f& a, const GfVec3f& b, float eps = 1e-4f)
{
    return (a - b).GetLength() <= eps;
}

static UsdGeomMesh DefineQuadMesh(const UsdStageRefPtr& stage, const SdfPath& path, float halfSize = 1.0f)
{
    UsdGeomMesh mesh = UsdGeomMesh::Define(stage, path);
    mesh.CreatePointsAttr().Set(VtArray<GfVec3f>{
        { -halfSize, -halfSize, 0.0f },
        {  halfSize, -halfSize, 0.0f },
        {  halfSize,  halfSize, 0.0f },
        { -halfSize,  halfSize, 0.0f },
    });
    mesh.CreateFaceVertexCountsAttr().Set(VtIntArray{ 4 });
    mesh.CreateFaceVertexIndicesAttr().Set(VtIntArray{ 0, 1, 2, 3 });
    return mesh;
}

static bool TestRaycastMesh()
{
    auto fail = [](const char* msg) {
        std::cerr << "TestRaycastMesh failed: " << msg << "\n";
        return false;
    };

    // 1. Empty stage & invalid rays
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        RaycastHit hit;
        if (RaycastMesh(*stage, GfRay(GfVec3d(0, 0, 5), GfVec3d(0, 0, -1)), hit))
            return fail("empty stage should not hit");
        if (RaycastMesh(*stage, GfRay(GfVec3d(0, 0, 5), GfVec3d(0, 0, 0)), hit))
            return fail("zero direction ray should not hit");
        const double nan = std::numeric_limits<double>::quiet_NaN();
        if (RaycastMesh(*stage, GfRay(GfVec3d(nan, 0, 5), GfVec3d(0, 0, -1)), hit))
            return fail("NaN ray should not hit");
    }

    // 2. Basic quad / polygon (SimpleTriangulate), closest hit, non-Mesh ignored, holes, visibility, inactive, leftHanded
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();

        // Non-Mesh primitives placed closer than the meshes must be ignored.
        UsdGeomSphere sphere = UsdGeomSphere::Define(stage, SdfPath("/World/BlockingSphere"));
        UsdGeomXformCommonAPI(sphere).SetTranslate(GfVec3d(0, 0, 4));
        UsdGeomCube cube = UsdGeomCube::Define(stage, SdfPath("/World/BlockingCube"));
        UsdGeomXformCommonAPI(cube).SetTranslate(GfVec3d(0, 0, 3));

        // Back quad at z = 0 (pentagon to exercise SimpleTriangulate on >4-gon)
        UsdGeomMesh backMesh = UsdGeomMesh::Define(stage, SdfPath("/World/BackPentagon"));
        backMesh.CreatePointsAttr().Set(VtArray<GfVec3f>{
            { -2.0f, -2.0f, 0.0f },
            {  2.0f, -2.0f, 0.0f },
            {  2.5f,  0.0f, 0.0f },
            {  2.0f,  2.0f, 0.0f },
            { -2.0f,  2.0f, 0.0f },
        });
        backMesh.CreateFaceVertexCountsAttr().Set(VtIntArray{ 5 });
        backMesh.CreateFaceVertexIndicesAttr().Set(VtIntArray{ 0, 1, 2, 3, 4 });

        // Closer quad at z = 2
        UsdGeomMesh frontMesh = DefineQuadMesh(stage, SdfPath("/World/FrontQuad"), 1.0f);
        UsdGeomXformCommonAPI(frontMesh).SetTranslate(GfVec3d(0, 0, 2));

        // Hole quad at z = 2.5 covering origin (face 0 is a hole, must pass through)
        UsdGeomMesh holeMesh = DefineQuadMesh(stage, SdfPath("/World/HoleQuad"), 1.0f);
        UsdGeomXformCommonAPI(holeMesh).SetTranslate(GfVec3d(0, 0, 2.5));
        holeMesh.CreateHoleIndicesAttr().Set(VtIntArray{ 0 });

        // Invisible quad at z = 2.8 (must be ignored)
        UsdGeomMesh invisMesh = DefineQuadMesh(stage, SdfPath("/World/InvisQuad"), 1.0f);
        UsdGeomXformCommonAPI(invisMesh).SetTranslate(GfVec3d(0, 0, 2.8));
        invisMesh.CreateVisibilityAttr().Set(UsdGeomTokens->invisible);

        // Inactive quad at z = 2.9 (must be ignored)
        UsdGeomMesh inactiveMesh = DefineQuadMesh(stage, SdfPath("/World/InactiveQuad"), 1.0f);
        UsdGeomXformCommonAPI(inactiveMesh).SetTranslate(GfVec3d(0, 0, 2.9));
        inactiveMesh.GetPrim().SetActive(false);

        // Degenerate zero-scale mesh (must not crash or hit)
        UsdGeomMesh zeroScale = DefineQuadMesh(stage, SdfPath("/World/ZeroScale"), 1.0f);
        UsdGeomXformCommonAPI(zeroScale).SetScale(GfVec3f(0.0f, 0.0f, 0.0f));

        // Hit front quad at (0.25, -0.25, 2)
        RaycastHit hit;
        if (!RaycastMesh(*stage, GfRay(GfVec3d(0.25, -0.25, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on FrontQuad");
        if (hit.primPath != SdfPath("/World/FrontQuad"))
            return fail("expected primPath /World/FrontQuad");
        if (!NearVec3f(hit.position, GfVec3f(0.25f, -0.25f, 2.0f)))
            return fail("wrong hit position on FrontQuad");
        if (!NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f)))
            return fail("wrong hit normal on FrontQuad");
        if (std::abs(hit.distance - 8.0f) > 1e-4f || !hit.instancerPath.IsEmpty() || hit.instanceIndex != -1)
            return fail("wrong hit distance or instancer info on FrontQuad");

        // Hit back pentagon outside front quad bounds at (1.5, 0.0, 0)
        if (!RaycastMesh(*stage, GfRay(GfVec3d(1.5, 0.0, 10.0), GfVec3d(0, 0, -2.0)), hit))
            return fail("expected hit on BackPentagon with non-unit ray dir");
        if (hit.primPath != SdfPath("/World/BackPentagon"))
            return fail("expected primPath /World/BackPentagon");
        if (!NearVec3f(hit.position, GfVec3f(1.5f, 0.0f, 0.0f)) || std::abs(hit.distance - 5.0f) > 1e-4f)
            return fail("wrong parametric distance or position for non-unit ray");

        // Ray behind all meshes must miss
        if (RaycastMesh(*stage, GfRay(GfVec3d(0, 0, -1), GfVec3d(0, 0, -1)), hit))
            return fail("ray pointing away should not hit");

        // Left-handed orientation flips normal
        frontMesh.CreateOrientationAttr().Set(UsdGeomTokens->leftHanded);
        if (!RaycastMesh(*stage, GfRay(GfVec3d(0, 0, 10), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on leftHanded FrontQuad");
        if (!NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, -1.0f)))
            return fail("wrong normal on leftHanded mesh");
    }

    // 3. Non-uniform scale and negative scale (mirror) normal transform
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        // Diagonal triangle with local normal (1, 0, 1) / sqrt(2)
        UsdGeomMesh sloped = UsdGeomMesh::Define(stage, SdfPath("/World/Sloped"));
        sloped.CreatePointsAttr().Set(VtArray<GfVec3f>{
            { 0.0f, -1.0f, 1.0f },
            { 1.0f, -1.0f, 0.0f },
            { 0.0f,  1.0f, 1.0f },
            { 1.0f,  1.0f, 0.0f },
        });
        sloped.CreateFaceVertexCountsAttr().Set(VtIntArray{ 4 });
        sloped.CreateFaceVertexIndicesAttr().Set(VtIntArray{ 0, 1, 3, 2 });
        // Scale X by 2 -> plane becomes x/2 + z = 1 -> normal proportional to (0.5, 0, 1)
        UsdGeomXformCommonAPI(sloped).SetScale(GfVec3f(2.0f, 1.0f, 1.0f));

        RaycastHit hit;
        if (!RaycastMesh(*stage, GfRay(GfVec3d(1.0, 0.0, 5.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on non-uniformly scaled mesh");
        const GfVec3f expectedNormal = GfVec3f(0.5f, 0.0f, 1.0f).GetNormalized();
        if (!NearVec3f(hit.position, GfVec3f(1.0f, 0.0f, 0.5f)) || !NearVec3f(hit.normal, expectedNormal))
            return fail("wrong position or normal under non-uniform scale");

        // Negative Z scale flips +Z normal to -Z
        UsdGeomMesh mirrored = DefineQuadMesh(stage, SdfPath("/World/Mirrored"), 1.0f);
        UsdGeomXformCommonAPI(mirrored).SetTranslate(GfVec3d(10.0, 0.0, 0.0));
        UsdGeomXformCommonAPI(mirrored).SetScale(GfVec3f(1.0f, 1.0f, -1.0f));
        if (!RaycastMesh(*stage, GfRay(GfVec3d(10.0, 0.0, 5.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on mirrored mesh");
        if (!NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, -1.0f)))
            return fail("wrong normal under negative Z scale");
    }

    // 4. Native instancing (instanceable = true on parent Xform and directly on Mesh)
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        UsdPrim assetRoot = stage->CreateClassPrim(SdfPath("/_Asset"));
        UsdGeomXform assetXform = UsdGeomXform::Define(stage, SdfPath("/_Asset/Group"));
        DefineQuadMesh(stage, SdfPath("/_Asset/Group/LeafMesh"), 1.0f);

        // Two instanceable Xform instances referencing /_Asset/Group
        UsdGeomXform instA = UsdGeomXform::Define(stage, SdfPath("/World/InstA"));
        instA.GetPrim().GetReferences().AddInternalReference(SdfPath("/_Asset/Group"));
        instA.GetPrim().SetInstanceable(true);
        UsdGeomXformCommonAPI(instA).SetTranslate(GfVec3d(10.0, 0.0, 0.0));

        UsdGeomXform instB = UsdGeomXform::Define(stage, SdfPath("/World/InstB"));
        instB.GetPrim().GetReferences().AddInternalReference(SdfPath("/_Asset/Group"));
        instB.GetPrim().SetInstanceable(true);
        UsdGeomXformCommonAPI(instB).SetTranslate(GfVec3d(20.0, 0.0, 3.0));
        UsdGeomXformCommonAPI(instB).SetRotate(GfVec3f(180.0f, 0.0f, 0.0f));

        // Invisible instanceable parent must be skipped
        UsdGeomXform instHidden = UsdGeomXform::Define(stage, SdfPath("/World/InstHidden"));
        instHidden.GetPrim().GetReferences().AddInternalReference(SdfPath("/_Asset/Group"));
        instHidden.GetPrim().SetInstanceable(true);
        UsdGeomXformCommonAPI(instHidden).SetTranslate(GfVec3d(10.0, 0.0, 5.0));
        instHidden.CreateVisibilityAttr().Set(UsdGeomTokens->invisible);

        // Directly instanceable Mesh prim
        UsdGeomMesh directInst = UsdGeomMesh::Define(stage, SdfPath("/World/DirectInstMesh"));
        directInst.GetPrim().GetReferences().AddInternalReference(SdfPath("/_Asset/Group/LeafMesh"));
        directInst.GetPrim().SetInstanceable(true);
        UsdGeomXformCommonAPI(directInst).SetTranslate(GfVec3d(30.0, 0.0, 1.0));

        RaycastHit hit;
        if (!RaycastMesh(*stage, GfRay(GfVec3d(10.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on InstA");
        if (hit.primPath != SdfPath("/World/InstA/LeafMesh") || !NearVec3f(hit.position, GfVec3f(10.0f, 0.0f, 0.0f)) ||
            !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f)))
            return fail("wrong hit on InstA");

        if (!RaycastMesh(*stage, GfRay(GfVec3d(20.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on InstB");
        if (hit.primPath != SdfPath("/World/InstB/LeafMesh") || !NearVec3f(hit.position, GfVec3f(20.0f, 0.0f, 3.0f)) ||
            !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, -1.0f)))
            return fail("wrong hit on rotated InstB");

        if (!RaycastMesh(*stage, GfRay(GfVec3d(30.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on DirectInstMesh");
        if (hit.primPath != SdfPath("/World/DirectInstMesh") || !NearVec3f(hit.position, GfVec3f(30.0f, 0.0f, 1.0f)))
            return fail("wrong hit on DirectInstMesh");
    }

    // 5. PointInstancer (child prototypes, external hidden prototypes, proto root xform, mask, nested PointInstancer, instanceable inside prototype)
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();

        // Reusable class mesh for testing instanceable prim inside a PointInstancer prototype
        stage->CreateClassPrim(SdfPath("/_Shared"));
        UsdGeomXform sharedGroup = UsdGeomXform::Define(stage, SdfPath("/_Shared/Tile"));
        DefineQuadMesh(stage, SdfPath("/_Shared/Tile/Quad"), 1.0f);

        // External hidden prototype container (invisible group, prototype itself inherits)
        UsdGeomScope hiddenProtos = UsdGeomScope::Define(stage, SdfPath("/HiddenProtos"));
        hiddenProtos.CreateVisibilityAttr().Set(UsdGeomTokens->invisible);
        UsdGeomMesh extProto = DefineQuadMesh(stage, SdfPath("/HiddenProtos/ExtQuad"), 1.0f);

        UsdGeomPointInstancer instancer = UsdGeomPointInstancer::Define(stage, SdfPath("/World/Instancer"));
        UsdGeomXformCommonAPI(instancer).SetTranslate(GfVec3d(100.0, 0.0, 0.0));

        // Prototype 0: child Xform with proto root transform (0,0,1) + child Mesh transform (0,0,2) -> local z = 3
        UsdGeomXform proto0 = UsdGeomXform::Define(stage, SdfPath("/World/Instancer/Protos/Proto0"));
        UsdGeomXformCommonAPI(proto0).SetTranslate(GfVec3d(0.0, 0.0, 1.0));
        UsdGeomMesh proto0Mesh = DefineQuadMesh(stage, SdfPath("/World/Instancer/Protos/Proto0/ChildMesh"), 1.0f);
        UsdGeomXformCommonAPI(proto0Mesh).SetTranslate(GfVec3d(0.0, 0.0, 2.0));

        // Prototype 1: external hidden prototype
        // Prototype 2: prototype containing an instanceable child
        UsdGeomXform proto2 = UsdGeomXform::Define(stage, SdfPath("/World/Instancer/Protos/Proto2"));
        UsdGeomXform proto2Inst = UsdGeomXform::Define(stage, SdfPath("/World/Instancer/Protos/Proto2/InstChild"));
        proto2Inst.GetPrim().GetReferences().AddInternalReference(SdfPath("/_Shared/Tile"));
        proto2Inst.GetPrim().SetInstanceable(true);

        instancer.CreatePrototypesRel().SetTargets(SdfPathVector{
            SdfPath("/World/Instancer/Protos/Proto0"),
            SdfPath("/HiddenProtos/ExtQuad"),
            SdfPath("/World/Instancer/Protos/Proto2"),
        });
        instancer.CreateProtoIndicesAttr().Set(VtIntArray{ 0, 1, 0, 2 });
        instancer.CreatePositionsAttr().Set(VtArray<GfVec3f>{
            {  0.0f, 0.0f, 0.0f },  // idx 0 -> world (100, 0, 3)
            { 10.0f, 0.0f, 0.0f },  // idx 1 -> world (110, 0, 0), ExtQuad
            { 20.0f, 0.0f, 0.0f },  // idx 2 -> masked invisible
            { 30.0f, 0.0f, 0.0f },  // idx 3 -> world (130, 0, 0), instanceable child
        });
        instancer.CreateOrientationsAttr().Set(VtArray<GfQuath>{
            GfQuath::GetIdentity(),
            GfQuath(GfRotation(GfVec3d(1, 0, 0), 180.0).GetQuat()),
            GfQuath::GetIdentity(),
            GfQuath::GetIdentity(),
        });
        instancer.CreateInvisibleIdsAttr().Set(VtArray<int64_t>{ 2 });

        RaycastHit hit;
        // Origin of external hidden prototype must NOT hit directly
        if (RaycastMesh(*stage, GfRay(GfVec3d(0.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("hidden external prototype should not be hit directly");

        // Instance 0: proto0 root (z+1) + child (z+2) + instancer (x+100) -> (100, 0, 3)
        if (!RaycastMesh(*stage, GfRay(GfVec3d(100.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on PointInstancer instance 0");
        if (hit.primPath != SdfPath("/World/Instancer/Protos/Proto0/ChildMesh") ||
            hit.instancerPath != SdfPath("/World/Instancer") || hit.instanceIndex != 0 ||
            !NearVec3f(hit.position, GfVec3f(100.0f, 0.0f, 3.0f)) ||
            !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f)))
            return fail("wrong hit on PointInstancer instance 0");

        // Instance 1: external hidden prototype rotated 180 deg around X -> normal (0, 0, -1)
        if (!RaycastMesh(*stage, GfRay(GfVec3d(110.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on PointInstancer instance 1 (external prototype)");
        if (hit.primPath != SdfPath("/HiddenProtos/ExtQuad") ||
            hit.instancerPath != SdfPath("/World/Instancer") || hit.instanceIndex != 1 ||
            !NearVec3f(hit.position, GfVec3f(110.0f, 0.0f, 0.0f)) ||
            !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, -1.0f)))
            return fail("wrong hit on PointInstancer instance 1");

        // Instance 2: masked invisible -> must miss
        if (RaycastMesh(*stage, GfRay(GfVec3d(120.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("masked PointInstancer instance 2 should not hit");

        // Instance 3: instanceable child inside PointInstancer prototype
        if (!RaycastMesh(*stage, GfRay(GfVec3d(130.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on PointInstancer instance 3 (instanceable child)");
        if (hit.primPath != SdfPath("/World/Instancer/Protos/Proto2/InstChild/Quad") ||
            hit.instancerPath != SdfPath("/World/Instancer") || hit.instanceIndex != 3 ||
            !NearVec3f(hit.position, GfVec3f(130.0f, 0.0f, 0.0f)))
            return fail("wrong hit on PointInstancer instance 3");

        // Prototype child under PointInstancer must NOT produce a ghost hit if moved to another spot
        UsdGeomPointInstancer ghostCheck = UsdGeomPointInstancer::Define(stage, SdfPath("/World/GhostCheck"));
        DefineQuadMesh(stage, SdfPath("/World/GhostCheck/Proto"), 1.0f);
        ghostCheck.CreatePrototypesRel().SetTargets(SdfPathVector{ SdfPath("/World/GhostCheck/Proto") });
        ghostCheck.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        ghostCheck.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 50.0f, 0.0f, 0.0f } });
        if (RaycastMesh(*stage, GfRay(GfVec3d(0.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("PointInstancer child prototype produced ghost hit at origin");
        if (!RaycastMesh(*stage, GfRay(GfVec3d(50.0, 0.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on GhostCheck instance at x=50");

        // Nested PointInstancer
        UsdGeomPointInstancer outer = UsdGeomPointInstancer::Define(stage, SdfPath("/World/OuterInstancer"));
        UsdGeomPointInstancer inner = UsdGeomPointInstancer::Define(stage, SdfPath("/World/OuterInstancer/InnerInstancer"));
        DefineQuadMesh(stage, SdfPath("/World/OuterInstancer/InnerInstancer/Leaf"), 1.0f);
        inner.CreatePrototypesRel().SetTargets(SdfPathVector{ SdfPath("/World/OuterInstancer/InnerInstancer/Leaf") });
        inner.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        inner.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 0.0f, 5.0f, 0.0f } });
        outer.CreatePrototypesRel().SetTargets(SdfPathVector{ SdfPath("/World/OuterInstancer/InnerInstancer") });
        outer.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        outer.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 200.0f, 0.0f, 1.0f } });

        if (!RaycastMesh(*stage, GfRay(GfVec3d(200.0, 5.0, 10.0), GfVec3d(0, 0, -1)), hit))
            return fail("expected hit on nested PointInstancer");
        if (hit.primPath != SdfPath("/World/OuterInstancer/InnerInstancer/Leaf") ||
            !NearVec3f(hit.position, GfVec3f(200.0f, 5.0f, 1.0f)))
            return fail("wrong hit on nested PointInstancer");
    }

    // 6. Time-sampled transform and points
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        UsdGeomMesh animMesh = DefineQuadMesh(stage, SdfPath("/World/AnimMesh"), 1.0f);
        UsdGeomXformOp translateOp = animMesh.AddTranslateOp();
        translateOp.Set(GfVec3d(0.0, 0.0, 0.0), UsdTimeCode(0.0));
        translateOp.Set(GfVec3d(0.0, 0.0, 4.0), UsdTimeCode(10.0));

        RaycastHit hit;
        if (!RaycastMesh(*stage, GfRay(GfVec3d(0, 0, 10), GfVec3d(0, 0, -1)), hit, UsdTimeCode(10.0)))
            return fail("expected hit on animated mesh at time 10");
        if (!NearVec3f(hit.position, GfVec3f(0.0f, 0.0f, 4.0f)))
            return fail("wrong hit position on animated mesh at time 10");
    }

    // 7. Reusable IRaycastContext + build-time ignorePaths
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();

        // Shared asset & external hidden prototype
        stage->CreateClassPrim(SdfPath("/_Lib"));
        UsdGeomXform libAsset = UsdGeomXform::Define(stage, SdfPath("/_Lib/Asset"));
        DefineQuadMesh(stage, SdfPath("/_Lib/Asset/Quad"), 1.0f);

        UsdGeomScope sharedProtos = UsdGeomScope::Define(stage, SdfPath("/SharedProtos"));
        sharedProtos.CreateVisibilityAttr().Set(UsdGeomTokens->invisible);
        DefineQuadMesh(stage, SdfPath("/SharedProtos/Rock"), 1.0f);

        // Ground mesh at z = 0
        DefineQuadMesh(stage, SdfPath("/World/Ground"), 100.0f);

        // Real PointInstancer using /SharedProtos/Rock at (30, 0, 2)
        UsdGeomPointInstancer realInst = UsdGeomPointInstancer::Define(stage, SdfPath("/World/RealInstancer"));
        realInst.CreatePrototypesRel().SetTargets(SdfPathVector{ SdfPath("/SharedProtos/Rock") });
        realInst.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        realInst.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 30.0f, 0.0f, 2.0f } });

        // Drag-and-drop preview hierarchy at /World/__Preview containing:
        // - Direct mesh at (0, 0, 5)
        // - Instanceable child at (10, 0, 5)
        // - PointInstancer referencing external /SharedProtos/Rock at (20, 0, 5)
        UsdGeomXform::Define(stage, SdfPath("/World/__Preview"));
        UsdGeomMesh previewMesh = DefineQuadMesh(stage, SdfPath("/World/__Preview/Body"), 1.0f);
        UsdGeomXformCommonAPI(previewMesh).SetTranslate(GfVec3d(0.0, 0.0, 5.0));

        UsdGeomXform previewInst = UsdGeomXform::Define(stage, SdfPath("/World/__Preview/InstPart"));
        previewInst.GetPrim().GetReferences().AddInternalReference(SdfPath("/_Lib/Asset"));
        previewInst.GetPrim().SetInstanceable(true);
        UsdGeomXformCommonAPI(previewInst).SetTranslate(GfVec3d(10.0, 0.0, 5.0));

        UsdGeomPointInstancer previewPI = UsdGeomPointInstancer::Define(stage, SdfPath("/World/__Preview/Scatter"));
        previewPI.CreatePrototypesRel().SetTargets(SdfPathVector{ SdfPath("/SharedProtos/Rock") });
        previewPI.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        previewPI.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 20.0f, 0.0f, 5.0f } });

        const SdfPath previewRoot("/World/__Preview");
        const std::array<SdfPath, 1> previewIgnore{ previewRoot };
        const GfRay rayBody(GfVec3d(0.0, 0.0, 10.0), GfVec3d(0, 0, -1));
        const GfRay rayInst(GfVec3d(10.0, 0.0, 10.0), GfVec3d(0, 0, -1));
        const GfRay rayPI(GfVec3d(20.0, 0.0, 10.0), GfVec3d(0, 0, -1));
        const GfRay rayRealPI(GfVec3d(30.0, 0.0, 10.0), GfVec3d(0, 0, -1));

        // 7a. Build-time ignorePaths excludes preview subtree completely
        {
            IRaycastContextPtr ctx = CreateRaycastContext(*stage, UsdTimeCode::Default(), previewIgnore);
            RaycastHit hit;
            if (!ctx->Raycast(rayBody, hit) || hit.primPath != SdfPath("/World/Ground"))
                return fail("build-time ignore should skip preview direct mesh");
            if (!ctx->Raycast(rayInst, hit) || hit.primPath != SdfPath("/World/Ground"))
                return fail("build-time ignore should skip preview instanceable mesh");
            if (!ctx->Raycast(rayPI, hit) || hit.primPath != SdfPath("/World/Ground"))
                return fail("build-time ignore should skip preview PointInstancer");
            if (!ctx->Raycast(rayRealPI, hit) || hit.instancerPath != SdfPath("/World/RealInstancer"))
                return fail("build-time ignore must not affect RealInstancer sharing external prototype");
        }

        // 7b. Without ignorePaths, retained context hits preview meshes and RealInstancer
        {
            IRaycastContextPtr ctx = CreateRaycastContext(*stage);
            RaycastHit hit;

            if (!ctx->Raycast(rayBody, hit) || hit.primPath != SdfPath("/World/__Preview/Body"))
                return fail("without ignore, should hit preview body");
            if (!ctx->Raycast(rayInst, hit) || hit.primPath != SdfPath("/World/__Preview/InstPart/Quad"))
                return fail("without ignore, should hit preview instanceable mesh");
            if (!ctx->Raycast(rayPI, hit) || hit.instancerPath != SdfPath("/World/__Preview/Scatter"))
                return fail("without ignore, should hit preview PointInstancer");
            if (!ctx->Raycast(rayRealPI, hit) || hit.instancerPath != SdfPath("/World/RealInstancer"))
                return fail("without ignore, should hit RealInstancer");
        }
    }

    // 8. Parallel multi-mesh + single dense mesh raycast & timing check
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();

        // Build a single dense grid mesh (128x128 quads = 32768 triangles) at z = 0
        constexpr int kGridN = 128;
        VtArray<GfVec3f> gridPoints;
        gridPoints.reserve((kGridN + 1) * (kGridN + 1));
        for (int y = 0; y <= kGridN; ++y) {
            for (int x = 0; x <= kGridN; ++x) {
                gridPoints.push_back(GfVec3f(
                    static_cast<float>(x) - kGridN * 0.5f,
                    static_cast<float>(y) - kGridN * 0.5f,
                    0.0f));
            }
        }
        VtIntArray gridCounts(kGridN * kGridN, 4);
        VtIntArray gridIndices;
        gridIndices.reserve(kGridN * kGridN * 4);
        for (int y = 0; y < kGridN; ++y) {
            for (int x = 0; x < kGridN; ++x) {
                const int i0 = y * (kGridN + 1) + x;
                gridIndices.push_back(i0);
                gridIndices.push_back(i0 + 1);
                gridIndices.push_back(i0 + (kGridN + 1) + 1);
                gridIndices.push_back(i0 + (kGridN + 1));
            }
        }
        UsdGeomMesh terrain = UsdGeomMesh::Define(stage, SdfPath("/World/DenseTerrain"));
        terrain.CreatePointsAttr().Set(gridPoints);
        terrain.CreateFaceVertexCountsAttr().Set(gridCounts);
        terrain.CreateFaceVertexIndicesAttr().Set(gridIndices);

        // Single dense mesh raycast test (exercises parallel triangle reduction)
        {
            IRaycastContextPtr denseCtx = CreateRaycastContext(*stage);
            RaycastHit hit;
            if (!denseCtx->Raycast(GfRay(GfVec3d(12.3, -7.6, 50.0), GfVec3d(0, 0, -1)), hit))
                return fail("expected hit on DenseTerrain");
            if (hit.primPath != SdfPath("/World/DenseTerrain") ||
                !NearVec3f(hit.position, GfVec3f(12.3f, -7.6f, 0.0f)) ||
                !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f)))
                return fail("wrong hit on DenseTerrain");

            constexpr int kDenseQueries = 200;
            const auto denseStart = std::chrono::steady_clock::now();
            for (int q = 0; q < kDenseQueries; ++q) {
                const double x = -50.0 + 100.0 * (static_cast<double>(q) / kDenseQueries);
                if (!denseCtx->Raycast(GfRay(GfVec3d(x, -7.6, 50.0), GfVec3d(0, 0, -1)), hit))
                    return fail("expected hit on DenseTerrain sweep");
            }
            const double denseMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - denseStart).count();
            std::cout << "DenseTerrain (32768 tris) " << kDenseQueries << " queries: "
                      << denseMs << " ms (" << (denseMs / kDenseQueries) << " ms/ray)\n";
        }

        // Stack 32 overlapping meshes along Z to exercise parallel per-mesh raycast & deterministic closest selection
        for (int k = 0; k < 32; ++k) {
            UsdGeomMesh layer = DefineQuadMesh(stage, SdfPath("/World/Layer_" + std::to_string(k)), 5.0f);
            UsdGeomXformCommonAPI(layer).SetTranslate(GfVec3d(0.0, 0.0, static_cast<double>(k + 1)));
        }

        const auto buildStart = std::chrono::steady_clock::now();
        IRaycastContextPtr ctx = CreateRaycastContext(*stage);
        const double buildMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - buildStart).count();

        const auto queryStart = std::chrono::steady_clock::now();
        constexpr int kQueries = 200;
        for (int q = 0; q < kQueries; ++q) {
            const double x = -2.0 + 4.0 * (static_cast<double>(q) / kQueries);
            RaycastHit hit;
            if (!ctx->Raycast(GfRay(GfVec3d(x, 0.0, 100.0), GfVec3d(0, 0, -1)), hit))
                return fail("expected hit on stacked layers");
            if (hit.primPath != SdfPath("/World/Layer_31") ||
                !NearVec3f(hit.position, GfVec3f(static_cast<float>(x), 0.0f, 32.0f)))
                return fail("wrong closest hit on stacked layers");
        }
        const double queryMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - queryStart).count();
        std::cout << "RaycastContext build: " << buildMs << " ms, " << kQueries << " queries: "
                  << queryMs << " ms (" << (queryMs / kQueries) << " ms/ray)\n";
    }

    // 9. SIMD packet tail sizes (triangle counts 1..17, degenerate triangles, instance counts 1..9)
    {
        for (int triCount : { 1, 2, 7, 8, 9, 15, 16, 17 }) {
            UsdStageRefPtr stage = UsdStage::CreateInMemory();
            VtArray<GfVec3f> pts;
            VtIntArray counts;
            VtIntArray indices;
            for (int t = 0; t < triCount; ++t) {
                const float x0 = static_cast<float>(t) * 2.0f;
                const int base = static_cast<int>(pts.size());
                if (t == 3 && triCount > 5) {
                    // Degenerate triangle in the middle of a packet
                    pts.push_back(GfVec3f(x0, 0.0f, 0.0f));
                    pts.push_back(GfVec3f(x0, 0.0f, 0.0f));
                    pts.push_back(GfVec3f(x0 + 1.0f, 0.0f, 0.0f));
                }
                else {
                    pts.push_back(GfVec3f(x0, -0.5f, static_cast<float>(t)));
                    pts.push_back(GfVec3f(x0 + 1.0f, -0.5f, static_cast<float>(t)));
                    pts.push_back(GfVec3f(x0 + 0.5f, 0.5f, static_cast<float>(t)));
                }
                counts.push_back(3);
                indices.push_back(base);
                indices.push_back(base + 1);
                indices.push_back(base + 2);
            }
            UsdGeomMesh mesh = UsdGeomMesh::Define(stage, SdfPath("/World/Strip"));
            mesh.CreatePointsAttr().Set(pts);
            mesh.CreateFaceVertexCountsAttr().Set(counts);
            mesh.CreateFaceVertexIndicesAttr().Set(indices);

            IRaycastContextPtr ctx = CreateRaycastContext(*stage);
            for (int t = 0; t < triCount; ++t) {
                const double x = static_cast<double>(t) * 2.0 + 0.5;
                RaycastHit hit;
                const bool expectHit = !(t == 3 && triCount > 5);
                const bool didHit = ctx->Raycast(GfRay(GfVec3d(x, 0.0, 100.0), GfVec3d(0, 0, -1)), hit);
                if (didHit != expectHit)
                    return fail("SIMD packet tail hit mismatch");
                if (expectHit && !NearVec3f(hit.position, GfVec3f(static_cast<float>(x), 0.0f, static_cast<float>(t))))
                    return fail("SIMD packet tail hit position mismatch");
                // Also test backside hit (ray from below)
                const bool didHitBack = ctx->Raycast(GfRay(GfVec3d(x, 0.0, -100.0), GfVec3d(0, 0, 1)), hit);
                if (didHitBack != expectHit)
                    return fail("SIMD packet tail backside hit mismatch");
            }
        }

        // Instance counts across 4-wide AABB packet boundaries (1..9) + selective ignore
        for (int instCount : { 1, 3, 4, 5, 7, 9 }) {
            UsdStageRefPtr stage = UsdStage::CreateInMemory();
            for (int i = 0; i < instCount; ++i) {
                UsdGeomMesh m = DefineQuadMesh(stage, SdfPath("/World/Box_" + std::to_string(i)), 0.5f);
                UsdGeomXformCommonAPI(m).SetTranslate(GfVec3d(static_cast<double>(i) * 4.0, 0.0, static_cast<double>(i)));
            }
            IRaycastContextPtr ctx = CreateRaycastContext(*stage);
            for (int i = 0; i < instCount; ++i) {
                RaycastHit hit;
                const double x = static_cast<double>(i) * 4.0;
                if (!ctx->Raycast(GfRay(GfVec3d(x, 0.0, 50.0), GfVec3d(0, 0, -1)), hit))
                    return fail("expected hit on 4-wide AABB tail instance");
                if (hit.primPath != SdfPath("/World/Box_" + std::to_string(i)) ||
                    !NearVec3f(hit.position, GfVec3f(static_cast<float>(x), 0.0f, static_cast<float>(i))))
                    return fail("wrong hit on 4-wide AABB tail instance");
            }
            // Miss outside all instances
            RaycastHit missHit;
            if (ctx->Raycast(GfRay(GfVec3d(-10.0, 0.0, 50.0), GfVec3d(0, 0, -1)), missHit))
                return fail("expected miss outside 4-wide AABB tail instances");
        }

        // AllQuads fast-path tail sizes (1..9 quads -> 2..18 tris)
        for (int quadCount : { 1, 2, 3, 4, 5, 7, 9 }) {
            UsdStageRefPtr stage = UsdStage::CreateInMemory();
            VtArray<GfVec3f> pts;
            VtIntArray counts(quadCount, 4);
            VtIntArray indices;
            for (int q = 0; q < quadCount; ++q) {
                const float x0 = static_cast<float>(q) * 3.0f;
                const int base = static_cast<int>(pts.size());
                pts.push_back(GfVec3f(x0, -0.5f, static_cast<float>(q)));
                pts.push_back(GfVec3f(x0 + 1.0f, -0.5f, static_cast<float>(q)));
                pts.push_back(GfVec3f(x0 + 1.0f, 0.5f, static_cast<float>(q)));
                pts.push_back(GfVec3f(x0, 0.5f, static_cast<float>(q)));
                indices.push_back(base);
                indices.push_back(base + 1);
                indices.push_back(base + 2);
                indices.push_back(base + 3);
            }
            UsdGeomMesh mesh = UsdGeomMesh::Define(stage, SdfPath("/World/QuadStrip"));
            mesh.CreatePointsAttr().Set(pts);
            mesh.CreateFaceVertexCountsAttr().Set(counts);
            mesh.CreateFaceVertexIndicesAttr().Set(indices);

            IRaycastContextPtr ctx = CreateRaycastContext(*stage);
            for (int q = 0; q < quadCount; ++q) {
                const double x = static_cast<double>(q) * 3.0 + 0.5;
                RaycastHit hit;
                if (!ctx->Raycast(GfRay(GfVec3d(x, 0.0, 50.0), GfVec3d(0, 0, -1)), hit))
                    return fail("AllQuads tail should hit");
                if (!NearVec3f(hit.position, GfVec3f(static_cast<float>(x), 0.0f, static_cast<float>(q))))
                    return fail("AllQuads tail position mismatch");
            }
        }

        // General mixed-topology path (tri + quad + hexagon + hole + out-of-range face, > 8 triangles)
        {
            UsdStageRefPtr stage = UsdStage::CreateInMemory();
            VtArray<GfVec3f> pts;
            VtIntArray counts;
            VtIntArray indices;
            // Face 0: triangle at x = 0, z = 1
            pts.push_back(GfVec3f(-0.5f, -0.5f, 1.0f));
            pts.push_back(GfVec3f(0.5f, -0.5f, 1.0f));
            pts.push_back(GfVec3f(0.0f, 0.5f, 1.0f));
            counts.push_back(3);
            indices.push_back(0); indices.push_back(1); indices.push_back(2);
            // Face 1: quad (marked as hole) at x = 4, z = 2
            int b1 = static_cast<int>(pts.size());
            pts.push_back(GfVec3f(3.5f, -0.5f, 2.0f));
            pts.push_back(GfVec3f(4.5f, -0.5f, 2.0f));
            pts.push_back(GfVec3f(4.5f, 0.5f, 2.0f));
            pts.push_back(GfVec3f(3.5f, 0.5f, 2.0f));
            counts.push_back(4);
            indices.push_back(b1); indices.push_back(b1 + 1); indices.push_back(b1 + 2); indices.push_back(b1 + 3);
            // Face 2 & 3: two hexagons (4 tris each -> total 9 valid tris > 8 packet boundary)
            for (int h = 0; h < 2; ++h) {
                const float cx = 8.0f + h * 4.0f;
                const float z = 3.0f + h;
                const int base = static_cast<int>(pts.size());
                for (int k = 0; k < 6; ++k) {
                    const float ang = static_cast<float>(k) * (3.14159265f * 2.0f / 6.0f);
                    pts.push_back(GfVec3f(cx + std::cos(ang), std::sin(ang), z));
                    indices.push_back(base + k);
                }
                counts.push_back(6);
            }
            // Face 4: invalid out-of-range index face (must be skipped safely)
            counts.push_back(3);
            indices.push_back(0); indices.push_back(9999); indices.push_back(2);

            UsdGeomMesh mesh = UsdGeomMesh::Define(stage, SdfPath("/World/Mixed"));
            mesh.CreatePointsAttr().Set(pts);
            mesh.CreateFaceVertexCountsAttr().Set(counts);
            mesh.CreateFaceVertexIndicesAttr().Set(indices);
            mesh.CreateHoleIndicesAttr().Set(VtIntArray{ 1 });

            IRaycastContextPtr ctx = CreateRaycastContext(*stage);
            RaycastHit hit;
            if (!ctx->Raycast(GfRay(GfVec3d(0.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
                !NearVec3f(hit.position, GfVec3f(0.0f, 0.0f, 1.0f)))
                return fail("General path triangle face failed");
            if (ctx->Raycast(GfRay(GfVec3d(4.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit))
                return fail("General path hole face should not hit");
            if (!ctx->Raycast(GfRay(GfVec3d(8.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
                !NearVec3f(hit.position, GfVec3f(8.0f, 0.0f, 3.0f)) ||
                !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f)))
                return fail("General path hexagon 0 failed");
            if (!ctx->Raycast(GfRay(GfVec3d(12.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
                !NearVec3f(hit.position, GfVec3f(12.0f, 0.0f, 4.0f)) ||
                !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f)))
                return fail("General path hexagon 1 failed");
        }
    }

    // 12. LBS スキニング（SkelRoot/Skeleton/Mesh の各 Xform・geomBindTransform・複数ジョイントブレンド・タイムサンプル・非表示 Skeleton）
    //     UsdSkelBakeSkinning でベイクした ground truth との一致を検証する
    {
        auto buildSkinnedStage = [](const TfToken& skinningMethod, bool hideSkeleton, bool withBlendShape) {
            UsdStageRefPtr stage = UsdStage::CreateInMemory();
            UsdSkelRoot root = UsdSkelRoot::Define(stage, SdfPath("/World/Char"));
            UsdGeomXformCommonAPI(root).SetTranslate(GfVec3d(10.0, 2.0, 0.0));

            UsdSkelSkeleton skel = UsdSkelSkeleton::Define(stage, SdfPath("/World/Char/Skel"));
            UsdGeomXformCommonAPI(skel).SetTranslate(GfVec3d(5.0, 0.0, 1.0));
            if (hideSkeleton) {
                UsdGeomImageable(skel).MakeInvisible();
            }

            VtTokenArray joints{ TfToken("Root"), TfToken("Root/Tip") };
            VtMatrix4dArray bindXforms{
                GfMatrix4d(1.0),
                GfMatrix4d(1.0).SetTranslate(GfVec3d(2.0, 0.0, 0.0)),
            };
            VtMatrix4dArray restXforms{
                GfMatrix4d(1.0),
                GfMatrix4d(1.0).SetTranslate(GfVec3d(2.0, 0.0, 0.0)),
            };
            skel.CreateJointsAttr().Set(joints);
            skel.CreateBindTransformsAttr().Set(bindXforms);
            skel.CreateRestTransformsAttr().Set(restXforms);

            UsdSkelAnimation anim = UsdSkelAnimation::Define(stage, SdfPath("/World/Char/Anim"));
            anim.CreateJointsAttr().Set(joints);
            // t=0: Root を (+0, +4, +2) 移動、Tip を Z 軸回り 90 度回転
            anim.CreateTranslationsAttr().Set(VtVec3fArray{ GfVec3f(0.0f, 4.0f, 2.0f), GfVec3f(2.0f, 0.0f, 0.0f) }, UsdTimeCode(0.0));
            anim.CreateRotationsAttr().Set(VtQuatfArray{
                GfQuatf(1.0f),
                GfQuatf(GfRotation(GfVec3d(0.0, 0.0, 1.0), 90.0).GetQuat()),
            }, UsdTimeCode(0.0));
            anim.CreateScalesAttr().Set(VtVec3hArray{ GfVec3h(1.0f), GfVec3h(1.0f) }, UsdTimeCode(0.0));
            // t=10: Root を (+0, -6, +5) 移動、Tip を X 軸回り 45 度回転
            anim.CreateTranslationsAttr().Set(VtVec3fArray{ GfVec3f(0.0f, -6.0f, 5.0f), GfVec3f(2.0f, 0.0f, 0.0f) }, UsdTimeCode(10.0));
            anim.CreateRotationsAttr().Set(VtQuatfArray{
                GfQuatf(1.0f),
                GfQuatf(GfRotation(GfVec3d(1.0, 0.0, 0.0), 45.0).GetQuat()),
            }, UsdTimeCode(10.0));
            anim.CreateScalesAttr().Set(VtVec3hArray{ GfVec3h(1.0f), GfVec3h(1.0f) }, UsdTimeCode(10.0));

            if (withBlendShape) {
                anim.CreateBlendShapesAttr().Set(VtTokenArray{ TfToken("Lift") });
                anim.CreateBlendShapeWeightsAttr().Set(VtFloatArray{ 0.5f }, UsdTimeCode(0.0));
                anim.CreateBlendShapeWeightsAttr().Set(VtFloatArray{ 1.0f }, UsdTimeCode(10.0));
            }

            UsdSkelBindingAPI skelBinding = UsdSkelBindingAPI::Apply(skel.GetPrim());
            skelBinding.CreateAnimationSourceRel().SetTargets(SdfPathVector{ anim.GetPath() });

            UsdGeomMesh mesh = UsdGeomMesh::Define(stage, SdfPath("/World/Char/Mesh"));
            // Mesh 自身にダミーの平行移動 Xform を付けても、スキニング時は Skeleton の空間で評価されることを確認する。
            UsdGeomXformCommonAPI(mesh).SetTranslate(GfVec3d(-100.0, -100.0, -100.0));
            // ローカル x=[0..4], y=[-1..1], z=0 の 2x1 クワッドストリップ
            VtVec3fArray pts{
                GfVec3f(0.0f, -1.0f, 0.0f), GfVec3f(2.0f, -1.0f, 0.0f), GfVec3f(4.0f, -1.0f, 0.0f),
                GfVec3f(0.0f,  1.0f, 0.0f), GfVec3f(2.0f,  1.0f, 0.0f), GfVec3f(4.0f,  1.0f, 0.0f),
            };
            mesh.CreatePointsAttr().Set(pts);
            mesh.CreateFaceVertexCountsAttr().Set(VtIntArray{ 4, 4 });
            mesh.CreateFaceVertexIndicesAttr().Set(VtIntArray{ 0, 1, 4, 3, 1, 2, 5, 4 });

            UsdSkelBindingAPI meshBinding = UsdSkelBindingAPI::Apply(mesh.GetPrim());
            meshBinding.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
            meshBinding.CreateSkinningMethodAttr().Set(skinningMethod);
            // 非自明な geomBindTransform を設定
            meshBinding.CreateGeomBindTransformAttr().Set(GfMatrix4d(1.0).SetTranslate(GfVec3d(0.0, 0.5, 0.0)));
            meshBinding.CreateJointIndicesPrimvar(false, 2).Set(VtIntArray{
                0, 1,  0, 1,  1, 0,
                0, 1,  0, 1,  1, 0,
            });
            meshBinding.CreateJointWeightsPrimvar(false, 2).Set(VtFloatArray{
                1.0f, 0.0f,  0.5f, 0.5f,  1.0f, 0.0f,
                1.0f, 0.0f,  0.5f, 0.5f,  1.0f, 0.0f,
            });

            if (withBlendShape) {
                UsdSkelBlendShape bs = UsdSkelBlendShape::Define(stage, SdfPath("/World/Char/Mesh/LiftShape"));
                bs.CreateOffsetsAttr().Set(VtVec3fArray(6, GfVec3f(0.0f, 0.0f, 3.0f)));
                meshBinding.CreateBlendShapesAttr().Set(VtTokenArray{ TfToken("Lift") });
                meshBinding.CreateBlendShapeTargetsRel().SetTargets(SdfPathVector{ bs.GetPath() });
            }
            return stage;
        };

        auto verifyAgainstBake = [&](const TfToken& method, bool hideSkeleton, bool withBlendShape, const char* label) -> bool {
            UsdStageRefPtr liveStage = buildSkinnedStage(method, hideSkeleton, withBlendShape);
            UsdStageRefPtr bakedStage = buildSkinnedStage(method, hideSkeleton, withBlendShape);
            if (!UsdSkelBakeSkinning(UsdSkelRoot::Get(bakedStage, SdfPath("/World/Char")))) {
                return fail((std::string(label) + ": UsdSkelBakeSkinning failed").c_str());
            }

            // ベイク済みステージから SkelRoot 配下のスキニングバインドを無効化する必要はないが、
            // ベイク済み頂点のワールド座標を直接参照して地面真値レイを作る。
            for (double tVal : { 0.0, 10.0 }) {
                const UsdTimeCode tc(tVal);
                IRaycastContextPtr liveCtx = CreateRaycastContext(*liveStage, tc);
                // ベイク済み Mesh を純粋な非スキニングステージへコピーして ground truth とする
                UsdStageRefPtr gtStage = UsdStage::CreateInMemory();
                UsdGeomMesh gtMesh = UsdGeomMesh::Define(gtStage, SdfPath("/World/Char/Mesh"));
                const UsdGeomMesh bakedMesh = UsdGeomMesh::Get(bakedStage, SdfPath("/World/Char/Mesh"));
                VtVec3fArray bakedPts;
                VtIntArray bakedCounts, bakedIndices;
                bakedMesh.GetPointsAttr().Get(&bakedPts, tc);
                bakedMesh.GetFaceVertexCountsAttr().Get(&bakedCounts, tc);
                bakedMesh.GetFaceVertexIndicesAttr().Get(&bakedIndices, tc);
                UsdGeomXformCache bakedXf(tc);
                const GfMatrix4d bakedToWorld = bakedXf.GetLocalToWorldTransform(bakedMesh.GetPrim());
                for (GfVec3f& p : bakedPts) {
                    p = GfVec3f(bakedToWorld.Transform(GfVec3d(p)));
                }
                gtMesh.CreatePointsAttr().Set(bakedPts);
                gtMesh.CreateFaceVertexCountsAttr().Set(bakedCounts);
                gtMesh.CreateFaceVertexIndicesAttr().Set(bakedIndices);

                IRaycastContextPtr gtCtx = CreateRaycastContext(*gtStage, UsdTimeCode::Default());

                // バインドポーズ（Skel/Mesh のデフォーム前位置）では当たらないこと
                RaycastHit dummyHit;
                if (liveCtx->Raycast(GfRay(GfVec3d(-85.0, -98.0, 20.0), GfVec3d(0, 0, -1)), dummyHit)) {
                    return fail((std::string(label) + ": should not hit unskinned mesh xform position").c_str());
                }

                // 複数レイで ground truth と位置・法線・ヒット有無が完全一致すること
                const GfRange3f gtBounds = FastBounds(bakedPts);
                const GfVec3f mn = gtBounds.GetMin();
                const GfVec3f mx = gtBounds.GetMax();
                int hitCount = 0;
                for (int iy = 0; iy < 5; ++iy) {
                    for (int ix = 0; ix < 5; ++ix) {
                        // クワッド共有辺 (0.5) 上のタイブレーク差を避けるため非対称にサンプルする
                        const double fx = mn[0] + (mx[0] - mn[0]) * ((ix + 0.37) / 5.0);
                        const double fy = mn[1] + (mx[1] - mn[1]) * ((iy + 0.41) / 5.0);
                        const GfRay ray(GfVec3d(fx, fy, mx[2] + 30.0), GfVec3d(0.0, 0.0, -1.0));
                        RaycastHit hLive, hGt;
                        const bool liveHit = liveCtx->Raycast(ray, hLive);
                        const bool gtHit = gtCtx->Raycast(ray, hGt);
                        if (liveHit != gtHit) {
                            return fail((std::string(label) + ": hit/miss mismatch vs baked ground truth").c_str());
                        }
                        if (liveHit) {
                            ++hitCount;
                            if (!NearVec3f(hLive.position, hGt.position, 2e-3f) ||
                                !NearVec3f(hLive.normal, hGt.normal, 2e-3f) ||
                                hLive.primPath != SdfPath("/World/Char/Mesh")) {
                                std::cerr << "  t=" << tVal << " livePos=" << hLive.position << " gtPos=" << hGt.position
                                          << " liveN=" << hLive.normal << " gtN=" << hGt.normal << "\n";
                                return fail((std::string(label) + ": hit position/normal mismatch vs baked ground truth").c_str());
                            }
                        }
                    }
                }
                if (hitCount < 4) {
                    return fail((std::string(label) + ": expected multiple hits on deformed mesh").c_str());
                }
            }
            return true;
        };

        if (!verifyAgainstBake(UsdSkelTokens->classicLinear, true, false, "LBS skinning (hidden skeleton)")) return false;
        if (!verifyAgainstBake(UsdSkelTokens->dualQuaternion, false, false, "DualQuaternion skinning")) return false;
        if (!verifyAgainstBake(UsdSkelTokens->classicLinear, false, true, "LBS + BlendShape")) return false;
    }

    // 13. Rigid スキニング (constant interpolation) vs UsdSkelBakeSkinning
    {
        auto buildRigidStage = []() {
            UsdStageRefPtr stage = UsdStage::CreateInMemory();
            UsdSkelRoot root = UsdSkelRoot::Define(stage, SdfPath("/World/RigidChar"));
            UsdGeomXformCommonAPI(root).SetTranslate(GfVec3d(3.0, 0.0, 0.0));

            UsdSkelSkeleton skel = UsdSkelSkeleton::Define(stage, SdfPath("/World/RigidChar/Skel"));
            skel.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
            skel.CreateBindTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
            skel.CreateRestTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });

            UsdSkelAnimation anim = UsdSkelAnimation::Define(stage, SdfPath("/World/RigidChar/Anim"));
            anim.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
            anim.CreateTranslationsAttr().Set(VtVec3fArray{ GfVec3f(7.0f, 5.0f, 2.0f) });
            anim.CreateRotationsAttr().Set(VtQuatfArray{ GfQuatf(GfRotation(GfVec3d(0, 1, 0), 30.0).GetQuat()) });
            anim.CreateScalesAttr().Set(VtVec3hArray{ GfVec3h(1.0f) });
            UsdSkelBindingAPI::Apply(skel.GetPrim()).CreateAnimationSourceRel().SetTargets(SdfPathVector{ anim.GetPath() });

            UsdGeomMesh mesh = DefineQuadMesh(stage, SdfPath("/World/RigidChar/Mesh"), 1.0f);
            UsdGeomXformCommonAPI(mesh).SetTranslate(GfVec3d(-50.0, 0.0, 0.0));
            UsdSkelBindingAPI mb = UsdSkelBindingAPI::Apply(mesh.GetPrim());
            mb.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
            mb.CreateGeomBindTransformAttr().Set(GfMatrix4d(1.0).SetTranslate(GfVec3d(0.0, 1.0, 0.0)));
            mb.CreateJointIndicesPrimvar(true, 1).Set(VtIntArray{ 0 });
            mb.CreateJointWeightsPrimvar(true, 1).Set(VtFloatArray{ 1.0f });
            return stage;
        };

        UsdStageRefPtr liveStage = buildRigidStage();
        UsdStageRefPtr bakedStage = buildRigidStage();
        if (!UsdSkelBakeSkinning(UsdSkelRoot::Get(bakedStage, SdfPath("/World/RigidChar")))) {
            return fail("Rigid skinning bake failed");
        }
        const UsdGeomMesh bakedMesh = UsdGeomMesh::Get(bakedStage, SdfPath("/World/RigidChar/Mesh"));
        VtVec3fArray bakedPts;
        bakedMesh.GetPointsAttr().Get(&bakedPts);
        UsdGeomXformCache xf;
        const GfMatrix4d m = xf.GetLocalToWorldTransform(bakedMesh.GetPrim());
        GfVec3d center(0.0);
        for (const GfVec3f& p : bakedPts) center += m.Transform(GfVec3d(p));
        center /= static_cast<double>(bakedPts.size());

        RaycastHit hit;
        if (!RaycastMesh(*liveStage, GfRay(center + GfVec3d(0.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit)) {
            return fail("Rigid skinned mesh should hit at deformed center");
        }
        if (!NearVec3f(hit.position, GfVec3f(center), 2e-3f) || hit.primPath != SdfPath("/World/RigidChar/Mesh")) {
            return fail("Rigid skinned mesh hit mismatch vs baked ground truth");
        }
        // 元の未スキニング位置には当たらないこと
        if (RaycastMesh(*liveStage, GfRay(GfVec3d(-47.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit)) {
            return fail("Rigid skinned mesh should not hit unskinned position");
        }
    }

    // 14. BlendShape 単体（ジョイントインフルエンスなし）
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        UsdSkelRoot root = UsdSkelRoot::Define(stage, SdfPath("/World/BsOnly"));
        UsdSkelSkeleton skel = UsdSkelSkeleton::Define(stage, SdfPath("/World/BsOnly/Skel"));
        skel.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
        skel.CreateBindTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
        skel.CreateRestTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });

        UsdSkelAnimation anim = UsdSkelAnimation::Define(stage, SdfPath("/World/BsOnly/Anim"));
        anim.CreateBlendShapesAttr().Set(VtTokenArray{ TfToken("PushZ") });
        anim.CreateBlendShapeWeightsAttr().Set(VtFloatArray{ 1.0f });
        UsdSkelBindingAPI::Apply(skel.GetPrim()).CreateAnimationSourceRel().SetTargets(SdfPathVector{ anim.GetPath() });

        UsdGeomMesh mesh = DefineQuadMesh(stage, SdfPath("/World/BsOnly/Mesh"), 1.0f);
        UsdGeomXformCommonAPI(mesh).SetTranslate(GfVec3d(20.0, 0.0, 0.0));
        UsdSkelBlendShape bs = UsdSkelBlendShape::Define(stage, SdfPath("/World/BsOnly/Mesh/PushZ"));
        bs.CreateOffsetsAttr().Set(VtVec3fArray(4, GfVec3f(0.0f, 0.0f, 6.0f)));
        UsdSkelBindingAPI mb = UsdSkelBindingAPI::Apply(mesh.GetPrim());
        mb.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
        mb.CreateBlendShapesAttr().Set(VtTokenArray{ TfToken("PushZ") });
        mb.CreateBlendShapeTargetsRel().SetTargets(SdfPathVector{ bs.GetPath() });

        RaycastHit hit;
        if (!RaycastMesh(*stage, GfRay(GfVec3d(20.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
            !NearVec3f(hit.position, GfVec3f(20.0f, 0.0f, 6.0f)) ||
            !NearVec3f(hit.normal, GfVec3f(0.0f, 0.0f, 1.0f))) {
            return fail("BlendShape-only mesh raycast mismatch");
        }
    }

    // 15. instanceable SkelRoot 2 体 + PointInstancer プロトタイプ内 SkelRoot
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        UsdStageRefPtr assetStage = UsdStage::CreateInMemory();
        {
            UsdSkelRoot root = UsdSkelRoot::Define(assetStage, SdfPath("/CharAsset"));
            UsdSkelSkeleton skel = UsdSkelSkeleton::Define(assetStage, SdfPath("/CharAsset/Skel"));
            skel.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
            skel.CreateBindTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
            skel.CreateRestTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });

            UsdSkelAnimation anim = UsdSkelAnimation::Define(assetStage, SdfPath("/CharAsset/Anim"));
            anim.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
            anim.CreateTranslationsAttr().Set(VtVec3fArray{ GfVec3f(0.0f, 0.0f, 5.0f) });
            anim.CreateRotationsAttr().Set(VtQuatfArray{ GfQuatf(1.0f) });
            anim.CreateScalesAttr().Set(VtVec3hArray{ GfVec3h(1.0f) });
            UsdSkelBindingAPI::Apply(skel.GetPrim()).CreateAnimationSourceRel().SetTargets(SdfPathVector{ anim.GetPath() });

            UsdGeomMesh mesh = DefineQuadMesh(assetStage, SdfPath("/CharAsset/Mesh"), 1.0f);
            UsdSkelBindingAPI mb = UsdSkelBindingAPI::Apply(mesh.GetPrim());
            mb.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
            mb.CreateJointIndicesPrimvar(false, 1).Set(VtIntArray(4, 0));
            mb.CreateJointWeightsPrimvar(false, 1).Set(VtFloatArray(4, 1.0f));
        }

        // instanceable SkelRoot x2
        const SdfPath instPaths[2] = { SdfPath("/World/InstA"), SdfPath("/World/InstB") };
        const double instX[2] = { 0.0, 20.0 };
        for (int i = 0; i < 2; ++i) {
            UsdPrim p = stage->DefinePrim(instPaths[i]);
            p.GetReferences().AddReference(assetStage->GetRootLayer()->GetIdentifier(), SdfPath("/CharAsset"));
            p.SetInstanceable(true);
            UsdGeomXformCommonAPI(p).SetTranslate(GfVec3d(instX[i], 0.0, 0.0));
        }

        // PointInstancer プロトタイプ内 SkelRoot
        UsdGeomPointInstancer pi = UsdGeomPointInstancer::Define(stage, SdfPath("/World/SkelPI"));
        UsdPrim protoPrim = stage->DefinePrim(SdfPath("/World/SkelPI/Protos/CharProto"));
        protoPrim.GetReferences().AddReference(assetStage->GetRootLayer()->GetIdentifier(), SdfPath("/CharAsset"));
        pi.CreatePrototypesRel().SetTargets(SdfPathVector{ protoPrim.GetPath() });
        pi.CreateProtoIndicesAttr().Set(VtIntArray{ 0, 0 });
        pi.CreatePositionsAttr().Set(VtVec3fArray{ GfVec3f(40.0f, 0.0f, 0.0f), GfVec3f(60.0f, 0.0f, 2.0f) });

        IRaycastContextPtr ctx = CreateRaycastContext(*stage);
        RaycastHit hit;
        if (!ctx->Raycast(GfRay(GfVec3d(0.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
            !NearVec3f(hit.position, GfVec3f(0.0f, 0.0f, 5.0f)) ||
            hit.primPath != SdfPath("/World/InstA/Mesh")) {
            return fail("instanceable SkelRoot A failed");
        }
        if (!ctx->Raycast(GfRay(GfVec3d(20.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
            !NearVec3f(hit.position, GfVec3f(20.0f, 0.0f, 5.0f)) ||
            hit.primPath != SdfPath("/World/InstB/Mesh")) {
            return fail("instanceable SkelRoot B failed");
        }
        if (!ctx->Raycast(GfRay(GfVec3d(40.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
            !NearVec3f(hit.position, GfVec3f(40.0f, 0.0f, 5.0f)) ||
            hit.instancerPath != SdfPath("/World/SkelPI") ||
            hit.instanceIndex != 0) {
            return fail("PointInstancer SkelRoot instance 0 failed");
        }
        if (!ctx->Raycast(GfRay(GfVec3d(60.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
            !NearVec3f(hit.position, GfVec3f(60.0f, 0.0f, 7.0f)) ||
            hit.instancerPath != SdfPath("/World/SkelPI") ||
            hit.instanceIndex != 1) {
            return fail("PointInstancer SkelRoot instance 1 failed");
        }
    }

    // 16. SkelRoot 外の Mesh は SkelBindingAPI があってもスキニングされない (OpenUSD 仕様)
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();
        UsdGeomXform scope = UsdGeomXform::Define(stage, SdfPath("/World/NoSkelRoot"));
        UsdSkelSkeleton skel = UsdSkelSkeleton::Define(stage, SdfPath("/World/NoSkelRoot/Skel"));
        skel.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
        skel.CreateBindTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
        skel.CreateRestTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
        UsdSkelAnimation anim = UsdSkelAnimation::Define(stage, SdfPath("/World/NoSkelRoot/Anim"));
        anim.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
        anim.CreateTranslationsAttr().Set(VtVec3fArray{ GfVec3f(0.0f, 0.0f, 10.0f) });
        anim.CreateRotationsAttr().Set(VtQuatfArray{ GfQuatf(1.0f) });
        anim.CreateScalesAttr().Set(VtVec3hArray{ GfVec3h(1.0f) });
        UsdSkelBindingAPI::Apply(skel.GetPrim()).CreateAnimationSourceRel().SetTargets(SdfPathVector{ anim.GetPath() });

        UsdGeomMesh mesh = DefineQuadMesh(stage, SdfPath("/World/NoSkelRoot/Mesh"), 1.0f);
        UsdSkelBindingAPI mb = UsdSkelBindingAPI::Apply(mesh.GetPrim());
        mb.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
        mb.CreateJointIndicesPrimvar(false, 1).Set(VtIntArray(4, 0));
        mb.CreateJointWeightsPrimvar(false, 1).Set(VtFloatArray(4, 1.0f));

        RaycastHit hit;
        if (!RaycastMesh(*stage, GfRay(GfVec3d(0.0, 0.0, 20.0), GfVec3d(0, 0, -1)), hit) ||
            !NearVec3f(hit.position, GfVec3f(0.0f, 0.0f, 0.0f))) {
            return fail("Mesh outside SkelRoot should remain unskinned");
        }
    }

    // 17. Purpose filtering (default={default, render}, explicit purpose lists, inheritance/override, instanceable, PointInstancer, UsdSkel)
    {
        UsdStageRefPtr stage = UsdStage::CreateInMemory();

        // x=0: default (unset) at z=0, render at z=2, proxy at z=4, guide at z=6
        UsdGeomMesh mDefault = DefineQuadMesh(stage, SdfPath("/World/DefaultMesh"), 1.0f);
        UsdGeomXformCommonAPI(mDefault).SetTranslate(GfVec3d(0.0, 0.0, 0.0));

        UsdGeomMesh mRender = DefineQuadMesh(stage, SdfPath("/World/RenderMesh"), 1.0f);
        UsdGeomXformCommonAPI(mRender).SetTranslate(GfVec3d(0.0, 0.0, 2.0));
        mRender.CreatePurposeAttr().Set(UsdGeomTokens->render);

        UsdGeomMesh mProxy = DefineQuadMesh(stage, SdfPath("/World/ProxyMesh"), 1.0f);
        UsdGeomXformCommonAPI(mProxy).SetTranslate(GfVec3d(0.0, 0.0, 4.0));
        mProxy.CreatePurposeAttr().Set(UsdGeomTokens->proxy);

        UsdGeomMesh mGuide = DefineQuadMesh(stage, SdfPath("/World/GuideMesh"), 1.0f);
        UsdGeomXformCommonAPI(mGuide).SetTranslate(GfVec3d(0.0, 0.0, 6.0));
        mGuide.CreatePurposeAttr().Set(UsdGeomTokens->guide);

        // x=10: default only (purpose unset) at z=1
        UsdGeomMesh mUnsetOnly = DefineQuadMesh(stage, SdfPath("/World/UnsetOnly"), 1.0f);
        UsdGeomXformCommonAPI(mUnsetOnly).SetTranslate(GfVec3d(10.0, 0.0, 1.0));

        // x=20, x=25: Parent Xform has purpose="proxy".
        // In OpenUSD, inheritable parent purpose applies to descendants without authored purpose (ChildInherited -> proxy),
        // while a descendant with its own authored purpose overrides it (ChildOverrideRender -> render).
        UsdGeomXform proxyGroup = UsdGeomXform::Define(stage, SdfPath("/World/ProxyGroup"));
        proxyGroup.CreatePurposeAttr().Set(UsdGeomTokens->proxy);
        UsdGeomMesh childInherited = DefineQuadMesh(stage, SdfPath("/World/ProxyGroup/ChildInherited"), 1.0f);
        UsdGeomXformCommonAPI(childInherited).SetTranslate(GfVec3d(20.0, 0.0, 1.0));
        UsdGeomMesh childOverrideRender = DefineQuadMesh(stage, SdfPath("/World/ProxyGroup/ChildOverrideRender"), 1.0f);
        UsdGeomXformCommonAPI(childOverrideRender).SetTranslate(GfVec3d(25.0, 0.0, 3.0));
        childOverrideRender.CreatePurposeAttr().Set(UsdGeomTokens->render);

        if (childInherited.ComputePurpose() != UsdGeomTokens->proxy ||
            childOverrideRender.ComputePurpose() != UsdGeomTokens->render) {
            return fail("unexpected OpenUSD ComputePurpose baseline");
        }

        // x=30, x=40: instanceable prims
        stage->CreateClassPrim(SdfPath("/_PurposeLib"));
        UsdGeomXform libGroup = UsdGeomXform::Define(stage, SdfPath("/_PurposeLib/Asset"));
        DefineQuadMesh(stage, SdfPath("/_PurposeLib/Asset/Body"), 1.0f);
        UsdGeomMesh libGuide = DefineQuadMesh(stage, SdfPath("/_PurposeLib/Asset/Cage"), 1.0f);
        UsdGeomXformCommonAPI(libGuide).SetTranslate(GfVec3d(0.0, 0.0, 2.0));
        libGuide.CreatePurposeAttr().Set(UsdGeomTokens->guide);

        UsdGeomXform instDefault = UsdGeomXform::Define(stage, SdfPath("/World/InstDefault"));
        instDefault.GetPrim().GetReferences().AddInternalReference(SdfPath("/_PurposeLib/Asset"));
        instDefault.GetPrim().SetInstanceable(true);
        UsdGeomXformCommonAPI(instDefault).SetTranslate(GfVec3d(30.0, 0.0, 1.0));

        UsdGeomXform instProxy = UsdGeomXform::Define(stage, SdfPath("/World/InstProxy"));
        instProxy.GetPrim().GetReferences().AddInternalReference(SdfPath("/_PurposeLib/Asset"));
        instProxy.GetPrim().SetInstanceable(true);
        instProxy.CreatePurposeAttr().Set(UsdGeomTokens->proxy);
        UsdGeomXformCommonAPI(instProxy).SetTranslate(GfVec3d(40.0, 0.0, 1.0));

        if (UsdGeomImageable(stage->GetPrimAtPath(SdfPath("/World/InstProxy/Body"))).ComputePurpose() != UsdGeomTokens->proxy ||
            UsdGeomImageable(stage->GetPrimAtPath(SdfPath("/World/InstProxy/Cage"))).ComputePurpose() != UsdGeomTokens->guide) {
            return fail("unexpected OpenUSD instanceable ComputePurpose baseline");
        }

        // x=50, x=60: PointInstancers sharing the same prototype containing Base(unset, z=0), HiRes(render, z=1), LoRes(proxy, z=3)
        UsdGeomScope piProtos = UsdGeomScope::Define(stage, SdfPath("/PurposeProtos"));
        piProtos.CreateVisibilityAttr().Set(UsdGeomTokens->invisible);
        UsdGeomXform piProto = UsdGeomXform::Define(stage, SdfPath("/PurposeProtos/Asset"));
        DefineQuadMesh(stage, SdfPath("/PurposeProtos/Asset/Base"), 1.0f);
        UsdGeomMesh piProtoRender = DefineQuadMesh(stage, SdfPath("/PurposeProtos/Asset/HiRes"), 1.0f);
        UsdGeomXformCommonAPI(piProtoRender).SetTranslate(GfVec3d(0.0, 0.0, 1.0));
        piProtoRender.CreatePurposeAttr().Set(UsdGeomTokens->render);
        UsdGeomMesh piProtoProxy = DefineQuadMesh(stage, SdfPath("/PurposeProtos/Asset/LoRes"), 1.0f);
        UsdGeomXformCommonAPI(piProtoProxy).SetTranslate(GfVec3d(0.0, 0.0, 3.0));
        piProtoProxy.CreatePurposeAttr().Set(UsdGeomTokens->proxy);

        UsdGeomPointInstancer piDefault = UsdGeomPointInstancer::Define(stage, SdfPath("/World/PIDefault"));
        piDefault.CreatePrototypesRel().SetTargets(SdfPathVector{ piProto.GetPath() });
        piDefault.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        piDefault.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 50.0f, 0.0f, 0.0f } });

        UsdGeomPointInstancer piProxy = UsdGeomPointInstancer::Define(stage, SdfPath("/World/PIProxy"));
        piProxy.CreatePurposeAttr().Set(UsdGeomTokens->proxy);
        piProxy.CreatePrototypesRel().SetTargets(SdfPathVector{ piProto.GetPath() });
        piProxy.CreateProtoIndicesAttr().Set(VtIntArray{ 0 });
        piProxy.CreatePositionsAttr().Set(VtArray<GfVec3f>{ { 60.0f, 0.0f, 0.0f } });

        // x=70: SkelRoot with Skeleton (schema fallback purpose="guide") and render/proxy skinned meshes shifted by z=+4
        UsdSkelRoot skelRoot = UsdSkelRoot::Define(stage, SdfPath("/World/PurposeSkelRoot"));
        UsdGeomXformCommonAPI(skelRoot).SetTranslate(GfVec3d(70.0, 0.0, 0.0));
        UsdSkelSkeleton skel = UsdSkelSkeleton::Define(stage, SdfPath("/World/PurposeSkelRoot/Skel"));
        skel.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
        skel.CreateBindTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
        skel.CreateRestTransformsAttr().Set(VtMatrix4dArray{ GfMatrix4d(1.0) });
        UsdSkelAnimation anim = UsdSkelAnimation::Define(stage, SdfPath("/World/PurposeSkelRoot/Anim"));
        anim.CreateJointsAttr().Set(VtTokenArray{ TfToken("Root") });
        anim.CreateTranslationsAttr().Set(VtVec3fArray{ GfVec3f(0.0f, 0.0f, 4.0f) });
        anim.CreateRotationsAttr().Set(VtQuatfArray{ GfQuatf::GetIdentity() });
        anim.CreateScalesAttr().Set(VtVec3hArray{ GfVec3h(1.0f, 1.0f, 1.0f) });
        UsdSkelBindingAPI::Apply(skel.GetPrim()).CreateAnimationSourceRel().SetTargets(SdfPathVector{ anim.GetPath() });

        UsdGeomMesh skelRender = DefineQuadMesh(stage, SdfPath("/World/PurposeSkelRoot/SkinnedRender"), 1.0f);
        skelRender.CreatePurposeAttr().Set(UsdGeomTokens->render);
        UsdSkelBindingAPI srb = UsdSkelBindingAPI::Apply(skelRender.GetPrim());
        srb.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
        srb.CreateJointIndicesPrimvar(false, 1).Set(VtIntArray(4, 0));
        srb.CreateJointWeightsPrimvar(false, 1).Set(VtFloatArray(4, 1.0f));

        UsdGeomMesh skelProxy = DefineQuadMesh(stage, SdfPath("/World/PurposeSkelRoot/SkinnedProxy"), 1.0f);
        UsdGeomXformCommonAPI(skelProxy).SetTranslate(GfVec3d(0.0, 0.0, 2.0));
        skelProxy.CreatePurposeAttr().Set(UsdGeomTokens->proxy);
        UsdSkelBindingAPI spb = UsdSkelBindingAPI::Apply(skelProxy.GetPrim());
        spb.CreateSkeletonRel().SetTargets(SdfPathVector{ skel.GetPath() });
        spb.CreateJointIndicesPrimvar(false, 1).Set(VtIntArray(4, 0));
        spb.CreateJointWeightsPrimvar(false, 1).Set(VtFloatArray(4, 1.0f));

        auto rayAtX = [](double x) { return GfRay(GfVec3d(x, 0.0, 20.0), GfVec3d(0.0, 0.0, -1.0)); };
        RaycastHit hit;

        // Default purposes ({ default, render }): ignores proxy & guide
        {
            IRaycastContextPtr ctx = CreateRaycastContext(*stage);
            // At x=0, guide(z=6) and proxy(z=4) are ignored -> hits render(z=2)
            if (!ctx->Raycast(rayAtX(0.0), hit) || hit.primPath != SdfPath("/World/RenderMesh"))
                return fail("default purpose filter should hit render and skip proxy/guide");
            // At x=10, hits default (unset) mesh
            if (!ctx->Raycast(rayAtX(10.0), hit) || hit.primPath != SdfPath("/World/UnsetOnly"))
                return fail("default purpose filter should hit unset-purpose mesh");
            // At x=20, unset child inherits proxy from ancestor -> must miss
            if (ctx->Raycast(rayAtX(20.0), hit))
                return fail("default purpose filter should skip child inheriting proxy");
            // At x=25, child with authored purpose=render overrides ancestor proxy -> must hit
            if (!ctx->Raycast(rayAtX(25.0), hit) || hit.primPath != SdfPath("/World/ProxyGroup/ChildOverrideRender"))
                return fail("default purpose filter should hit child overriding ancestor proxy with render");
            // At x=30, instanceable default hits Body(z=1), skips guide Cage(z=3)
            if (!ctx->Raycast(rayAtX(30.0), hit) ||
                hit.primPath != SdfPath("/World/InstDefault/Body") ||
                !NearVec3f(hit.position, GfVec3f(30.0f, 0.0f, 1.0f)))
                return fail("default purpose filter should hit instanceable Body and skip guide Cage");
            // At x=40, InstProxy makes Body inherit proxy and Cage is guide -> must miss
            if (ctx->Raycast(rayAtX(40.0), hit))
                return fail("default purpose filter should skip InstProxy (proxy Body & guide Cage)");
            // At x=50, PointInstancer hits HiRes (render, z=1) and skips LoRes (proxy, z=3)
            if (!ctx->Raycast(rayAtX(50.0), hit) ||
                hit.primPath != SdfPath("/PurposeProtos/Asset/HiRes") ||
                !NearVec3f(hit.position, GfVec3f(50.0f, 0.0f, 1.0f)))
                return fail("default purpose filter should hit PointInstancer render mesh and skip proxy mesh");
            // At x=70, SkelRoot hits SkinnedRender at deformed z=4 (even though Skeleton has guide purpose) and skips SkinnedProxy
            if (!ctx->Raycast(rayAtX(70.0), hit) ||
                hit.primPath != SdfPath("/World/PurposeSkelRoot/SkinnedRender") ||
                !NearVec3f(hit.position, GfVec3f(70.0f, 0.0f, 4.0f)))
                return fail("default purpose filter should hit skinned render mesh and skip skinned proxy mesh");
        }

        // Explicit { proxy } only (via CreateRaycastContext and RaycastMesh)
        {
            const std::array<TfToken, 1> proxyOnly{ UsdGeomTokens->proxy };
            IRaycastContextPtr ctx = CreateRaycastContext(*stage, UsdTimeCode::Default(), {}, proxyOnly);
            if (!ctx->Raycast(rayAtX(0.0), hit) || hit.primPath != SdfPath("/World/ProxyMesh"))
                return fail("proxy-only filter should hit ProxyMesh");
            if (ctx->Raycast(rayAtX(10.0), hit))
                return fail("proxy-only filter should skip default-purpose mesh");
            if (!ctx->Raycast(rayAtX(20.0), hit) || hit.primPath != SdfPath("/World/ProxyGroup/ChildInherited"))
                return fail("proxy-only filter should hit child inheriting proxy from ancestor");
            if (ctx->Raycast(rayAtX(25.0), hit))
                return fail("proxy-only filter should skip child overriding proxy with render");
            if (ctx->Raycast(rayAtX(30.0), hit))
                return fail("proxy-only filter should skip default instanceable prim");
            // At x=40, InstProxy makes unset Body inherit proxy (z=1), while guide Cage(z=3) is skipped
            if (!ctx->Raycast(rayAtX(40.0), hit) ||
                hit.primPath != SdfPath("/World/InstProxy/Body") ||
                !NearVec3f(hit.position, GfVec3f(40.0f, 0.0f, 1.0f)))
                return fail("proxy-only filter should hit InstProxy/Body inheriting proxy");
            // At x=50, PIDefault selects LoRes (proxy, z=3)
            if (!ctx->Raycast(rayAtX(50.0), hit) ||
                hit.primPath != SdfPath("/PurposeProtos/Asset/LoRes") ||
                !NearVec3f(hit.position, GfVec3f(50.0f, 0.0f, 3.0f)))
                return fail("proxy-only filter should hit PointInstancer proxy mesh");
            // At x=60, PIProxy selects LoRes(z=3); when LoRes is ignored, Base(z=0) also hits via inherited proxy
            if (!ctx->Raycast(rayAtX(60.0), hit) ||
                hit.primPath != SdfPath("/PurposeProtos/Asset/LoRes") ||
                hit.instancerPath != SdfPath("/World/PIProxy"))
                return fail("proxy-only filter should hit PIProxy LoRes");
            const std::array<SdfPath, 1> ignoreLoRes{ SdfPath("/PurposeProtos/Asset/LoRes") };
            if (!RaycastMesh(*stage, rayAtX(60.0), hit, UsdTimeCode::Default(), ignoreLoRes, proxyOnly) ||
                hit.primPath != SdfPath("/PurposeProtos/Asset/Base") ||
                hit.instancerPath != SdfPath("/World/PIProxy"))
                return fail("proxy-only filter should hit PIProxy Base inheriting proxy from instancer");
            // At x=70, SkinnedProxy hits at deformed z=4 (geomBindTransform is identity, translated by joint z=+4)
            if (!ctx->Raycast(rayAtX(70.0), hit) ||
                hit.primPath != SdfPath("/World/PurposeSkelRoot/SkinnedProxy") ||
                !NearVec3f(hit.position, GfVec3f(70.0f, 0.0f, 4.0f)))
                return fail("proxy-only filter should hit SkinnedProxy");

            // RaycastMesh() single-shot overload
            if (!RaycastMesh(*stage, rayAtX(0.0), hit, UsdTimeCode::Default(), {}, proxyOnly) ||
                hit.primPath != SdfPath("/World/ProxyMesh"))
                return fail("RaycastMesh proxy-only filter failed");
        }

        // Explicit { default } only: verifies shared prototype cache separates PIDefault (Base=default) vs PIProxy (Base=proxy)
        {
            const std::array<TfToken, 1> defaultOnly{ UsdGeomTokens->default_ };
            IRaycastContextPtr ctx = CreateRaycastContext(*stage, UsdTimeCode::Default(), {}, defaultOnly);
            if (!ctx->Raycast(rayAtX(50.0), hit) ||
                hit.primPath != SdfPath("/PurposeProtos/Asset/Base") ||
                hit.instancerPath != SdfPath("/World/PIDefault"))
                return fail("default-only filter should hit PIDefault Base");
            if (ctx->Raycast(rayAtX(60.0), hit))
                return fail("default-only filter should miss PIProxy where Base inherits proxy");
        }

        // Explicit { guide } only
        {
            const std::array<TfToken, 1> guideOnly{ UsdGeomTokens->guide };
            IRaycastContextPtr ctx = CreateRaycastContext(*stage, UsdTimeCode::Default(), {}, guideOnly);
            if (!ctx->Raycast(rayAtX(0.0), hit) || hit.primPath != SdfPath("/World/GuideMesh"))
                return fail("guide-only filter should hit GuideMesh");
            if (!ctx->Raycast(rayAtX(30.0), hit) ||
                hit.primPath != SdfPath("/World/InstDefault/Cage") ||
                !NearVec3f(hit.position, GfVec3f(30.0f, 0.0f, 3.0f)))
                return fail("guide-only filter should hit instanceable guide Cage");
            if (!ctx->Raycast(rayAtX(40.0), hit) ||
                hit.primPath != SdfPath("/World/InstProxy/Cage") ||
                !NearVec3f(hit.position, GfVec3f(40.0f, 0.0f, 3.0f)))
                return fail("guide-only filter should hit InstProxy/Cage whose authored guide overrides proxy");
        }

        // Explicit { render } only (excludes default/unset)
        {
            const std::array<TfToken, 1> renderOnly{ UsdGeomTokens->render };
            if (!RaycastMesh(*stage, rayAtX(0.0), hit, UsdTimeCode::Default(), {}, renderOnly) ||
                hit.primPath != SdfPath("/World/RenderMesh"))
                return fail("render-only filter should hit RenderMesh");
            if (RaycastMesh(*stage, rayAtX(10.0), hit, UsdTimeCode::Default(), {}, renderOnly))
                return fail("render-only filter should exclude unset (default) mesh");
            if (!RaycastMesh(*stage, rayAtX(25.0), hit, UsdTimeCode::Default(), {}, renderOnly) ||
                hit.primPath != SdfPath("/World/ProxyGroup/ChildOverrideRender"))
                return fail("render-only filter should hit ChildOverrideRender");
        }

        // Explicit { default, proxy } (excludes render & guide)
        {
            const std::array<TfToken, 2> defaultAndProxy{ UsdGeomTokens->default_, UsdGeomTokens->proxy };
            IRaycastContextPtr ctx = CreateRaycastContext(*stage, UsdTimeCode::Default(), {}, defaultAndProxy);
            if (!ctx->Raycast(rayAtX(0.0), hit) || hit.primPath != SdfPath("/World/ProxyMesh"))
                return fail("default+proxy filter should hit ProxyMesh over DefaultMesh and skip GuideMesh");
            if (!ctx->Raycast(rayAtX(10.0), hit) || hit.primPath != SdfPath("/World/UnsetOnly"))
                return fail("default+proxy filter should hit UnsetOnly");
            // When ProxyMesh is ignored, falls through to DefaultMesh (z=0), skipping RenderMesh (z=2)
            const std::array<SdfPath, 1> ignoreProxy{ SdfPath("/World/ProxyMesh") };
            if (!RaycastMesh(*stage, rayAtX(0.0), hit, UsdTimeCode::Default(), ignoreProxy, defaultAndProxy) ||
                hit.primPath != SdfPath("/World/DefaultMesh"))
                return fail("default+proxy with ProxyMesh ignored should skip RenderMesh and hit DefaultMesh");
        }
    }

    return true;
}

int main()
{
    if (!TestNormalMaps() || !TestHalfNormalMaps() || !TestNormalMapPageBoundary() || !TestNormalizeVectors() || !TestLerp() ||
        !TestTransforms() || !TestTangents() || !TestRaycastMesh() || !Verify({}) || !TestPageBoundary()) return 1;
    std::mt19937 random(0x4132);
    std::uniform_real_distribution<float> distribution(-10000.0f, 10000.0f);
    std::vector<GfVec3f> points(1024 * 1024);
    for (GfVec3f& point : points)
        point = GfVec3f(distribution(random), distribution(random), distribution(random));
    for (size_t offset = 0; offset < 8; ++offset) {
        for (size_t count = 0; count <= 257; ++count) {
            if (!Verify(std::span<const GfVec3f>(points.data() + offset, count))) return 1;
        }
    }
    if (!Verify(points)) return 1;
    for (size_t axis = 0; axis < 3; ++axis) {
        for (size_t lane = 0; lane < 24; ++lane) {
            std::vector<GfVec3f> extrema(33, GfVec3f(2.0f));
            extrema[lane][axis] = -100.0f;
            extrema[32 - lane][axis] = 100.0f;
            if (!Verify(extrema)) return 1;
        }
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    for (const GfVec3f& value : {GfVec3f(5.0f), GfVec3f(-5.0f), GfVec3f(0.0f), GfVec3f(nan), GfVec3f(infinity), GfVec3f(-infinity)}) {
        for (size_t count : {size_t(1), size_t(7), size_t(8), size_t(9), size_t(32)}) {
            std::vector<GfVec3f> special(count, value);
            if (!Verify(special)) return 1;
        }
    }
    std::vector<GfVec3f> mixed(37, GfVec3f(1, 2, 3));
    for (size_t i = 0; i < mixed.size(); ++i) {
        mixed[i][i % 3] = nan;
        if (!Verify(mixed)) return 1;
    }
    using BoundsFunction = GfRange3f(*)(std::span<const GfVec3f>);
    volatile float sink = 0;
    auto benchmark = [&](BoundsFunction function) {
        const auto start = std::chrono::steady_clock::now();
        for (int i = 0; i < 32; ++i)
            sink = sink + function(points).GetMin()[0];
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    };
    const double referenceMs = benchmark(ReferenceBounds);
    const double fastMs = benchmark(FastBounds);
    std::cout << "FastBounds, FastTransform, and tangent tests passed\nReference: " << referenceMs
              << " ms, FastBounds: " << fastMs << " ms\n";
    return 0;
}
