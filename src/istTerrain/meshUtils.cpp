#include "pch.h"
#include "meshUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>
#include <limits>
#include <mutex>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#pragma comment(lib, "user32.lib")

#pragma warning(push, 0)
#pragma warning(disable: 4244 4273 4305 4996)
#include <pxr/base/gf/range3d.h>
#include <pxr/base/work/loops.h>
#include <pxr/base/work/reduce.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usdGeom/imageable.h>
#include <pxr/usd/usdGeom/pointInstancer.h>
#include <pxr/usd/usdGeom/xformCache.h>
#include <pxr/usd/usdSkel/animQuery.h>
#include <pxr/usd/usdSkel/binding.h>
#include <pxr/usd/usdSkel/bindingAPI.h>
#include <pxr/usd/usdSkel/blendShapeQuery.h>
#include <pxr/usd/usdSkel/cache.h>
#include <pxr/usd/usdSkel/root.h>
#include <pxr/usd/usdSkel/skeletonQuery.h>
#include <pxr/usd/usdSkel/skinningQuery.h>
#pragma warning(pop)

using float2 = GfVec2f;
using float3 = GfVec3f;

GfRange3f FastBounds(std::span<const GfVec3f> points)
{
    static_assert(sizeof(GfVec3f) == 3 * sizeof(float));
    __m256 min0 = _mm256_set1_ps(FLT_MAX);
    __m256 min1 = min0;
    __m256 min2 = min0;
    __m256 max0 = _mm256_set1_ps(-FLT_MAX);
    __m256 max1 = max0;
    __m256 max2 = max0;
    size_t i = 0;
    for (; points.size() - i >= 8; i += 8) {
        // Three contiguous loads cover eight packed xyz vertices without gathers or overreads.
        const float* p = points[i].data();
        const __m256 a = _mm256_loadu_ps(p);
        const __m256 b = _mm256_loadu_ps(p + 8);
        const __m256 c = _mm256_loadu_ps(p + 16);
        // Keep the accumulator as the second operand so NaNs do not replace valid extrema.
        min0 = _mm256_min_ps(a, min0);
        min1 = _mm256_min_ps(b, min1);
        min2 = _mm256_min_ps(c, min2);
        max0 = _mm256_max_ps(a, max0);
        max1 = _mm256_max_ps(b, max1);
        max2 = _mm256_max_ps(c, max2);
    }
    alignas(32) float minima[24];
    alignas(32) float maxima[24];
    _mm256_store_ps(minima, min0);
    _mm256_store_ps(minima + 8, min1);
    _mm256_store_ps(minima + 16, min2);
    _mm256_store_ps(maxima, max0);
    _mm256_store_ps(maxima + 8, max1);
    _mm256_store_ps(maxima + 16, max2);
    _mm256_zeroupper();

    GfVec3f lower(FLT_MAX);
    GfVec3f upper(-FLT_MAX);
    for (size_t j = 0; j < 24; ++j) {
        const size_t axis = j % 3;
        if (minima[j] < lower[axis]) lower[axis] = minima[j];
        if (maxima[j] > upper[axis]) upper[axis] = maxima[j];
    }
    GfRange3f bounds(lower, upper);
    for (; i < points.size(); ++i)
        bounds.UnionWith(points[i]);
    return bounds;
}


// Select lanes as if a, b and c were concatenated into a single 24-lane vector.
template<int... Lanes>
inline __m256 PermutePacked(__m256 a, __m256 b, __m256 c)
{
    const __m256i indices = _mm256_setr_epi32((Lanes % 8)...);
    constexpr auto mask = [](int source) {
        constexpr int lanes[] = { Lanes... };
        int result = 0;
        for (int i = 0; i < 8; ++i)
            if (lanes[i] / 8 == source) result |= 1 << i;
        return result;
        };
    constexpr int fromB = mask(1);
    constexpr int fromC = mask(2);
    return _mm256_blend_ps(
        _mm256_blend_ps(_mm256_permutevar8x32_ps(a, indices),
            _mm256_permutevar8x32_ps(b, indices), fromB),
        _mm256_permutevar8x32_ps(c, indices), fromC);
}

void NormalizeVectors(std::span<GfVec3f> output, std::span<const GfVec3f> input)
{
    static_assert(sizeof(GfVec3f) == 3 * sizeof(float));
    size_t i = 0;
    if (input.size() >= 8) {
        const __m256 epsilon = _mm256_set1_ps((float)GF_MIN_VECTOR_LENGTH);
        for (; input.size() - i >= 8; i += 8) {
            __m256 packed[3];
            std::memcpy(packed, input.data() + i, sizeof(packed));
            const __m256 x = PermutePacked<0, 3, 6, 9, 12, 15, 18, 21>(packed[0], packed[1], packed[2]);
            const __m256 y = PermutePacked<1, 4, 7, 10, 13, 16, 19, 22>(packed[0], packed[1], packed[2]);
            const __m256 z = PermutePacked<2, 5, 8, 11, 14, 17, 20, 23>(packed[0], packed[1], packed[2]);
            const __m256 lengthSquared = _mm256_add_ps(_mm256_mul_ps(x, x),
                _mm256_add_ps(_mm256_mul_ps(y, y), _mm256_mul_ps(z, z)));
            const __m256 length = _mm256_sqrt_ps(lengthSquared);
            const __m256 divisor = _mm256_max_ps(length, epsilon);
            const __m256 nx = _mm256_div_ps(x, divisor);
            const __m256 ny = _mm256_div_ps(y, divisor);
            const __m256 nz = _mm256_div_ps(z, divisor);
            packed[0] = PermutePacked<0, 8, 16, 1, 9, 17, 2, 10>(nx, ny, nz);
            packed[1] = PermutePacked<18, 3, 11, 19, 4, 12, 20, 5>(nx, ny, nz);
            packed[2] = PermutePacked<13, 21, 6, 14, 22, 7, 15, 23>(nx, ny, nz);
            std::memcpy(output.data() + i, packed, sizeof(packed));
        }
        _mm256_zeroupper();
    }

    for (; i < input.size(); ++i)
        output[i] = input[i].GetNormalized();
}


template<class T, int Components>
inline void FastLerp(std::span<T> output, std::span<const T> a, std::span<const T> b, float t)
{
    static_assert(sizeof(T) == Components * sizeof(float));
    static_assert(std::is_trivially_copyable_v<T>);
    if (a.size() != b.size() || output.size() < a.size()) {
        TF_RUNTIME_ERROR("Lerp requires equal input sizes and an output span at least as large as the inputs");
        return;
    }
    const __m256 weightB = _mm256_set1_ps(t);
    const __m256 weightA = _mm256_set1_ps(1.0f - t);
    size_t i = 0;
    for (; a.size() - i >= 8; i += 8) {
        __m256 av[Components];
        __m256 bv[Components];
        __m256 result[Components];
        std::memcpy(av, a.data() + i, sizeof(av));
        std::memcpy(bv, b.data() + i, sizeof(bv));
        for (int component = 0; component < Components; ++component)
            result[component] = _mm256_add_ps(_mm256_mul_ps(av[component], weightA),
                _mm256_mul_ps(bv[component], weightB));
        std::memcpy(output.data() + i, result, sizeof(result));
    }
    _mm256_zeroupper();

    for (; i < a.size(); ++i)
        output[i] = a[i] * (1.0f - t) + b[i] * t;
}

void Lerp(std::span<float> output, std::span<const float> a, std::span<const float> b, float t)
{
    FastLerp<float, 1>(output, a, b, t);
}

void Lerp(std::span<GfVec2f> output, std::span<const GfVec2f> a, std::span<const GfVec2f> b, float t)
{
    FastLerp<GfVec2f, 2>(output, a, b, t);
}

void Lerp(std::span<GfVec3f> output, std::span<const GfVec3f> a, std::span<const GfVec3f> b, float t)
{
    FastLerp<GfVec3f, 3>(output, a, b, t);
}


template<bool IsPoint>
inline void FastTransform(std::span<GfVec3f> output, std::span<const GfVec3f> input, const GfMatrix4f& transform)
{
    static_assert(sizeof(GfVec3f) == 3 * sizeof(float));
    static_assert(std::is_trivially_copyable_v<GfVec3f>);
    size_t i = 0;
    if (input.size() >= 8) {
        constexpr int columns = IsPoint ? 4 : 3;
        __m256 coeff[IsPoint ? 4 : 3][columns];
        for (int row = 0; row < (IsPoint ? 4 : 3); ++row)
            for (int col = 0; col < columns; ++col)
                coeff[row][col] = _mm256_set1_ps(transform[row][col]);

        for (; input.size() - i >= 8; i += 8) {
            // Load each block completely before storing, allowing exact input/output aliasing.
            __m256 packed[3];
            std::memcpy(packed, input.data() + i, sizeof(packed));
            const __m256 x = PermutePacked<0, 3, 6, 9, 12, 15, 18, 21>(packed[0], packed[1], packed[2]);
            const __m256 y = PermutePacked<1, 4, 7, 10, 13, 16, 19, 22>(packed[0], packed[1], packed[2]);
            const __m256 z = PermutePacked<2, 5, 8, 11, 14, 17, 20, 23>(packed[0], packed[1], packed[2]);

            auto transformColumn = [&](int col) {
                __m256 value = _mm256_add_ps(_mm256_mul_ps(x, coeff[0][col]),
                                             _mm256_mul_ps(y, coeff[1][col]));
                value = _mm256_add_ps(value, _mm256_mul_ps(z, coeff[2][col]));
                if constexpr (IsPoint)
                    value = _mm256_add_ps(value, coeff[3][col]);
                return value;
            };
            __m256 tx = transformColumn(0);
            __m256 ty = transformColumn(1);
            __m256 tz = transformColumn(2);
            if constexpr (IsPoint) {
                const __m256 w = transformColumn(3);
                const __m256 one = _mm256_set1_ps(1.0f);
                const __m256 zeroMask = _mm256_cmp_ps(w, _mm256_setzero_ps(), _CMP_EQ_OQ);
                // GfProject uses a reciprocal of 1 for w == 0.
                const __m256 invW = _mm256_div_ps(one, _mm256_blendv_ps(w, one, zeroMask));
                tx = _mm256_mul_ps(invW, tx);
                ty = _mm256_mul_ps(invW, ty);
                tz = _mm256_mul_ps(invW, tz);
            }

            packed[0] = PermutePacked<0, 8, 16, 1, 9, 17, 2, 10>(tx, ty, tz);
            packed[1] = PermutePacked<18, 3, 11, 19, 4, 12, 20, 5>(tx, ty, tz);
            packed[2] = PermutePacked<13, 21, 6, 14, 22, 7, 15, 23>(tx, ty, tz);
            std::memcpy(output.data() + i, packed, sizeof(packed));
        }
        _mm256_zeroupper();
    }

    for (; i < input.size(); ++i) {
        if constexpr (IsPoint)
            output[i] = transform.Transform(input[i]);
        else
            output[i] = transform.TransformDir(input[i]);
    }
}

void TransformPoints(std::span<GfVec3f> output, std::span<const GfVec3f> input, const GfMatrix4f& transform)
{
    FastTransform<true>(output, input, transform);
}

void TransformVectors(std::span<GfVec3f> output, std::span<const GfVec3f> input, const GfMatrix4f& transform)
{
    FastTransform<false>(output, input, transform);
}


inline float Dot(const GfVec3f& a, const GfVec3f& b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline GfVec3f NormalizeOrZero(const GfVec3f& value)
{
    const float length = std::sqrt(Dot(value, value));
    return length > 0.0f && std::isfinite(length) ? value / length : GfVec3f(0.0f);
}

inline float AngleBetween(const GfVec3f& a, const GfVec3f& b)
{
    return std::atan2(std::sqrt(Dot(GfCross(a, b), GfCross(a, b))), Dot(a, b));
}

inline void ComputeTriangleTangents(const GfVec3f (&vertices)[3], const GfVec2f (&uvs)[3],
    GfVec3f (&tangents)[3], GfVec3f (&binormals)[3])
{
    const GfVec3f edge1 = vertices[1] - vertices[0];
    const GfVec3f edge2 = vertices[2] - vertices[0];
    const float du1 = uvs[1][0] - uvs[0][0];
    const float du2 = uvs[2][0] - uvs[0][0];
    const float dv1 = uvs[1][1] - uvs[0][1];
    const float dv2 = uvs[2][1] - uvs[0][1];
    const float determinant = du1 * dv2 - du2 * dv1;

    GfVec3f tangent(0.0f), binormal(0.0f);
    if (std::abs(determinant) > 1e-8f) {
        tangent = NormalizeOrZero(edge1 * dv2 - edge2 * dv1) * determinant;
        binormal = NormalizeOrZero(edge2 * du1 - edge1 * du2) * determinant;
    }

    const float angles[3] = {
        AngleBetween(vertices[2] - vertices[0], vertices[1] - vertices[0]),
        AngleBetween(vertices[0] - vertices[1], vertices[2] - vertices[1]),
        AngleBetween(vertices[1] - vertices[2], vertices[0] - vertices[2])
    };
    for (int i = 0; i < 3; ++i) {
        tangents[i] = tangent * angles[i];
        binormals[i] = binormal * angles[i];
    }
}

inline GfVec4f OrthogonalizeTangent(GfVec3f tangent, GfVec3f binormal, const GfVec3f& normal)
{
    const float normalTangent = Dot(normal, tangent);
    tangent -= normal * normalTangent;
    const float tangentLength = std::sqrt(Dot(tangent, tangent));

    float binormalLength = 0.0f;
    if (tangentLength > 1e-6f && std::isfinite(tangentLength)) {
        tangent /= tangentLength;
        const float normalBinormal = Dot(normal, binormal);
        const float tangentBinormal = Dot(tangent, binormal) * tangentLength;
        binormal -= normal * normalBinormal + tangent * tangentBinormal;
        binormalLength = std::sqrt(Dot(binormal, binormal));
    }

    if (!(tangentLength > 1e-6f) || !(binormalLength > 1e-6f) ||
        !std::isfinite(tangentLength) || !std::isfinite(binormalLength)) {
        const float alignment[3] = {std::abs(normal[0]), std::abs(normal[1]), std::abs(normal[2])};
        int axes[3] = {0, 1, 2};
        std::sort(std::begin(axes), std::end(axes), [&](int a, int b) {
            return alignment[a] < alignment[b] || (alignment[a] == alignment[b] && a < b);
        });
        GfVec3f axis1(0.0f), axis2(0.0f);
        axis1[axes[0]] = 1.0f;
        axis2[axes[1]] = 1.0f;
        tangent = NormalizeOrZero(axis1 - normal * Dot(normal, axis1));
        binormal = NormalizeOrZero(axis2 - normal * Dot(normal, axis2) - tangent * Dot(tangent, axis2));
    }
    else {
        binormal /= binormalLength;
    }

    const float handedness = Dot(GfCross(normal, tangent), binormal) > 0.0f ? 1.0f : -1.0f;
    return GfVec4f(tangent[0], tangent[1], tangent[2], handedness);
}

template<class Tangent>
inline void GenerateTangentsTriangleIndexedImpl(std::span<Tangent> output,
    std::span<const GfVec3f> vertices, std::span<const GfVec2f> uvs,
    std::span<const GfVec3f> normals, std::span<const int> indices)
{
    const size_t vertexCount = output.size();
    if (vertices.size() < vertexCount || uvs.size() < vertexCount || normals.size() < vertexCount) {
        TF_RUNTIME_ERROR("Tangent generation requires vertex, UV, and normal spans to cover the output span");
        return;
    }
    if (indices.size() % 3 != 0) {
        TF_RUNTIME_ERROR("Tangent generation requires triangle indices in groups of three");
        return;
    }
    for (int index : indices) {
        if (index < 0 || static_cast<size_t>(index) >= vertexCount) {
            TF_RUNTIME_ERROR("Tangent generation received an out-of-range vertex index");
            return;
        }
    }

    std::vector<GfVec3f> tangentSums(vertexCount, GfVec3f(0.0f));
    std::vector<GfVec3f> binormalSums(vertexCount, GfVec3f(0.0f));
    size_t triangle = 0;
    alignas(32) float positions[3][3][8];
    alignas(32) float texcoords[3][2][8];
    alignas(32) float angles[3][8];
    alignas(32) float tangentContributions[3][3][8];
    alignas(32) float binormalContributions[3][3][8];

    for (; indices.size() - triangle * 3 >= 24; triangle += 8) {
        int vertexIndices[3][8];
        for (int lane = 0; lane < 8; ++lane) {
            for (int corner = 0; corner < 3; ++corner) {
                const int index = indices[(triangle + lane) * 3 + corner];
                vertexIndices[corner][lane] = index;
                for (int axis = 0; axis < 3; ++axis)
                    positions[corner][axis][lane] = vertices[index][axis];
                for (int axis = 0; axis < 2; ++axis)
                    texcoords[corner][axis][lane] = uvs[index][axis];
            }
            GfVec3f triVertices[3] = {
                vertices[vertexIndices[0][lane]], vertices[vertexIndices[1][lane]], vertices[vertexIndices[2][lane]]};
            angles[0][lane] = AngleBetween(triVertices[2] - triVertices[0], triVertices[1] - triVertices[0]);
            angles[1][lane] = AngleBetween(triVertices[0] - triVertices[1], triVertices[2] - triVertices[1]);
            angles[2][lane] = AngleBetween(triVertices[1] - triVertices[2], triVertices[0] - triVertices[2]);
        }

        const __m256 x0 = _mm256_load_ps(positions[0][0]);
        const __m256 y0 = _mm256_load_ps(positions[0][1]);
        const __m256 z0 = _mm256_load_ps(positions[0][2]);
        const __m256 x1 = _mm256_load_ps(positions[1][0]);
        const __m256 y1 = _mm256_load_ps(positions[1][1]);
        const __m256 z1 = _mm256_load_ps(positions[1][2]);
        const __m256 x2 = _mm256_load_ps(positions[2][0]);
        const __m256 y2 = _mm256_load_ps(positions[2][1]);
        const __m256 z2 = _mm256_load_ps(positions[2][2]);
        const __m256 du1 = _mm256_sub_ps(_mm256_load_ps(texcoords[1][0]), _mm256_load_ps(texcoords[0][0]));
        const __m256 du2 = _mm256_sub_ps(_mm256_load_ps(texcoords[2][0]), _mm256_load_ps(texcoords[0][0]));
        const __m256 dv1 = _mm256_sub_ps(_mm256_load_ps(texcoords[1][1]), _mm256_load_ps(texcoords[0][1]));
        const __m256 dv2 = _mm256_sub_ps(_mm256_load_ps(texcoords[2][1]), _mm256_load_ps(texcoords[0][1]));
        const __m256 determinant = _mm256_sub_ps(_mm256_mul_ps(du1, dv2), _mm256_mul_ps(du2, dv1));
        const __m256 edge1x = _mm256_sub_ps(x1, x0), edge1y = _mm256_sub_ps(y1, y0), edge1z = _mm256_sub_ps(z1, z0);
        const __m256 edge2x = _mm256_sub_ps(x2, x0), edge2y = _mm256_sub_ps(y2, y0), edge2z = _mm256_sub_ps(z2, z0);
        const __m256 rawTx = _mm256_sub_ps(_mm256_mul_ps(edge1x, dv2), _mm256_mul_ps(edge2x, dv1));
        const __m256 rawTy = _mm256_sub_ps(_mm256_mul_ps(edge1y, dv2), _mm256_mul_ps(edge2y, dv1));
        const __m256 rawTz = _mm256_sub_ps(_mm256_mul_ps(edge1z, dv2), _mm256_mul_ps(edge2z, dv1));
        const __m256 rawBx = _mm256_sub_ps(_mm256_mul_ps(edge2x, du1), _mm256_mul_ps(edge1x, du2));
        const __m256 rawBy = _mm256_sub_ps(_mm256_mul_ps(edge2y, du1), _mm256_mul_ps(edge1y, du2));
        const __m256 rawBz = _mm256_sub_ps(_mm256_mul_ps(edge2z, du1), _mm256_mul_ps(edge1z, du2));
        const __m256 validUv = _mm256_cmp_ps(_mm256_andnot_ps(_mm256_set1_ps(-0.0f), determinant),
                                              _mm256_set1_ps(1e-8f), _CMP_GT_OQ);
        const __m256 tangentLengthSq = _mm256_add_ps(_mm256_mul_ps(rawTx, rawTx),
            _mm256_add_ps(_mm256_mul_ps(rawTy, rawTy), _mm256_mul_ps(rawTz, rawTz)));
        const __m256 binormalLengthSq = _mm256_add_ps(_mm256_mul_ps(rawBx, rawBx),
            _mm256_add_ps(_mm256_mul_ps(rawBy, rawBy), _mm256_mul_ps(rawBz, rawBz)));
        const __m256 tangentValid = _mm256_and_ps(validUv, _mm256_cmp_ps(tangentLengthSq, _mm256_setzero_ps(), _CMP_GT_OQ));
        const __m256 binormalValid = _mm256_and_ps(validUv, _mm256_cmp_ps(binormalLengthSq, _mm256_setzero_ps(), _CMP_GT_OQ));
        const __m256 tangentScale = _mm256_and_ps(_mm256_mul_ps(determinant,
            _mm256_rsqrt_ps(_mm256_blendv_ps(_mm256_set1_ps(1.0f), tangentLengthSq, tangentValid))), tangentValid);
        const __m256 binormalScale = _mm256_and_ps(_mm256_mul_ps(determinant,
            _mm256_rsqrt_ps(_mm256_blendv_ps(_mm256_set1_ps(1.0f), binormalLengthSq, binormalValid))), binormalValid);
        const __m256 tangent[3] = {_mm256_mul_ps(rawTx, tangentScale), _mm256_mul_ps(rawTy, tangentScale), _mm256_mul_ps(rawTz, tangentScale)};
        const __m256 binormal[3] = {_mm256_mul_ps(rawBx, binormalScale), _mm256_mul_ps(rawBy, binormalScale), _mm256_mul_ps(rawBz, binormalScale)};
        for (int corner = 0; corner < 3; ++corner) {
            const __m256 angle = _mm256_load_ps(angles[corner]);
            for (int axis = 0; axis < 3; ++axis) {
                _mm256_store_ps(tangentContributions[corner][axis], _mm256_mul_ps(tangent[axis], angle));
                _mm256_store_ps(binormalContributions[corner][axis], _mm256_mul_ps(binormal[axis], angle));
            }
        }
        _mm256_zeroupper();

        for (int lane = 0; lane < 8; ++lane) {
            for (int corner = 0; corner < 3; ++corner) {
                const int index = vertexIndices[corner][lane];
                tangentSums[index] += GfVec3f(tangentContributions[corner][0][lane],
                    tangentContributions[corner][1][lane], tangentContributions[corner][2][lane]);
                binormalSums[index] += GfVec3f(binormalContributions[corner][0][lane],
                    binormalContributions[corner][1][lane], binormalContributions[corner][2][lane]);
            }
        }
    }

    for (; triangle < indices.size() / 3; ++triangle) {
        const size_t offset = triangle * 3;
        const int i0 = indices[offset], i1 = indices[offset + 1], i2 = indices[offset + 2];
        const GfVec3f triVertices[3] = {vertices[i0], vertices[i1], vertices[i2]};
        const GfVec2f triUvs[3] = {uvs[i0], uvs[i1], uvs[i2]};
        GfVec3f triangleTangents[3], triangleBinormals[3];
        ComputeTriangleTangents(triVertices, triUvs, triangleTangents, triangleBinormals);
        for (int corner = 0; corner < 3; ++corner) {
            tangentSums[indices[offset + corner]] += triangleTangents[corner];
            binormalSums[indices[offset + corner]] += triangleBinormals[corner];
        }
    }

    for (size_t i = 0; i < vertexCount; ++i) {
        const GfVec4f tangent = OrthogonalizeTangent(tangentSums[i], binormalSums[i], normals[i]);
        if constexpr (std::is_same_v<Tangent, GfVec4f>)
            output[i] = tangent;
        else
            output[i] = GfVec3f(tangent[0], tangent[1], tangent[2]);
    }
}

void GenerateTangentsTriangleIndexed(std::span<GfVec4f> output,
    std::span<const GfVec3f> vertices, std::span<const GfVec2f> uvs,
    std::span<const GfVec3f> normals, std::span<const int> indices)
{
    GenerateTangentsTriangleIndexedImpl(output, vertices, uvs, normals, indices);
}

void GenerateTangentsTriangleIndexed(std::span<GfVec3f> output,
    std::span<const GfVec3f> vertices, std::span<const GfVec2f> uvs,
    std::span<const GfVec3f> normals, std::span<const int> indices)
{
    GenerateTangentsTriangleIndexedImpl(output, vertices, uvs, normals, indices);
}


template<class Pixel, size_t XOffset, size_t YOffset>
inline void ReconstructNormalMap(std::span<RGBu8> output, std::span<const Pixel> input)
{
    if (output.size() < input.size()) {
        TF_RUNTIME_ERROR("Normal map output must hold at least as many pixels as the input");
        return;
    }

    const size_t count = input.size();
    const auto source = std::as_bytes(input);
    const auto destination = std::as_writable_bytes(output);
    const auto convertPixel = [&](size_t i) {
        const uint8_t x = std::to_integer<uint8_t>(source[i * sizeof(Pixel) + XOffset]);
        const uint8_t y = std::to_integer<uint8_t>(source[i * sizeof(Pixel) + YOffset]);
        const int sx = 2 * static_cast<int>(x) - 255;
        const int sy = 2 * static_cast<int>(y) - 255;
        const int squaredZ = std::max(0, 255 * 255 - sx * sx - sy * sy);
        const int z = (255 + static_cast<int>(std::sqrt(static_cast<float>(squaredZ)))) / 2;
        destination[3 * i] = static_cast<std::byte>(x);
        destination[3 * i + 1] = static_cast<std::byte>(y);
        destination[3 * i + 2] = static_cast<std::byte>(z);
        };

    const auto convertBlock = [&](size_t i) {
        __m256i pixels;
        if constexpr (sizeof(Pixel) == 2) {
            __m128i packed;
            std::memcpy(&packed, source.data() + i * 2, sizeof(packed));
            pixels = _mm256_cvtepu16_epi32(packed);
        }
        else {
            std::memcpy(&pixels, source.data() + i * 4, sizeof(pixels));
        }
        const __m256i mask = _mm256_set1_epi32(255);
        const __m256i x = _mm256_and_si256(_mm256_srli_epi32(pixels, XOffset * 8), mask);
        const __m256i y = _mm256_and_si256(_mm256_srli_epi32(pixels, YOffset * 8), mask);
        const __m256i sx = _mm256_sub_epi32(_mm256_slli_epi32(x, 1), mask);
        const __m256i sy = _mm256_sub_epi32(_mm256_slli_epi32(y, 1), mask);
        __m256i squaredZ = _mm256_sub_epi32(_mm256_set1_epi32(255 * 255), _mm256_mullo_epi32(sx, sx));
        squaredZ = _mm256_max_epi32(_mm256_sub_epi32(squaredZ, _mm256_mullo_epi32(sy, sy)), _mm256_setzero_si256());
        const __m256i root = _mm256_cvttps_epi32(_mm256_sqrt_ps(_mm256_cvtepi32_ps(squaredZ)));
        const __m256i z = _mm256_srli_epi32(_mm256_add_epi32(root, mask), 1);
        const __m256i rgb = _mm256_or_si256(x, _mm256_or_si256(_mm256_slli_epi32(y, 8), _mm256_slli_epi32(z, 16)));
        const __m128i shuffle = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
        const __m128i low = _mm_shuffle_epi8(_mm256_castsi256_si128(rgb), shuffle);
        const __m128i high = _mm_shuffle_epi8(_mm256_extracti128_si256(rgb, 1), shuffle);
        std::memcpy(destination.data() + i * 3, &low, 12);
        std::memcpy(destination.data() + i * 3 + 12, &high, 12);
        };

    if constexpr (sizeof(Pixel) < sizeof(RGBu8)) {
        if (destination.data() == source.data()) {
            size_t i = count;
            for (; i >= 8; i -= 8)
                convertBlock(i - 8);
            _mm256_zeroupper();
            while (i != 0)
                convertPixel(--i);
            return;
        }
    }
    size_t i = 0;
    for (; count - i >= 8; i += 8)
        convertBlock(i);
    _mm256_zeroupper();
    for (; i < count; ++i)
        convertPixel(i);
}

void ReconstructNormalMapRGu8(std::span<RGBu8> output, std::span<const RGu8> input)
{
    ReconstructNormalMap<RGu8, 0, 1>(output, input);
}

void ReconstructNormalMapGAu8(std::span<RGBu8> output, std::span<const RGBAu8> input)
{
    ReconstructNormalMap<RGBAu8, 1, 3>(output, input);
}

template<class Pixel, size_t XOffset, size_t YOffset>
inline void ReconstructNormalMapHalf(std::span<RGBf16> output, std::span<const Pixel> input)
{
    static_assert(std::is_trivially_copyable_v<GfHalf>);
    if (output.size() < input.size()) {
        TF_RUNTIME_ERROR("Normal map output must hold at least as many pixels as the input");
        return;
    }

    const auto source = std::as_bytes(input);
    const auto destination = std::as_writable_bytes(output);
    const auto read = [&](size_t i, size_t offset) {
        GfHalf value;
        std::memcpy(&value, source.data() + i * sizeof(Pixel) + offset * sizeof(GfHalf), sizeof(value));
        return value;
    };
    const auto store = [&](size_t i, GfHalf x, GfHalf y, GfHalf z) {
        const RGBf16 pixel{x, y, z};
        std::memcpy(destination.data() + i * sizeof(RGBf16), &pixel, sizeof(pixel));
    };
    const auto convertPixel = [&](size_t i) {
        const GfHalf x = read(i, XOffset), y = read(i, YOffset);
        const float sx = 2.0f * static_cast<float>(x) - 1.0f;
        const float sy = 2.0f * static_cast<float>(y) - 1.0f;
        const float squaredZ = std::max(0.0f, 1.0f - sx * sx - sy * sy);
        store(i, x, y, GfHalf((std::sqrt(squaredZ) + 1.0f) * 0.5f));
    };
    const auto convertBlock = [&](size_t i) {
        GfHalf x[8], y[8];
        alignas(32) float xf[8], yf[8], zf[8];
        for (size_t lane = 0; lane < 8; ++lane) {
            x[lane] = read(i + lane, XOffset);
            y[lane] = read(i + lane, YOffset);
            xf[lane] = static_cast<float>(x[lane]);
            yf[lane] = static_cast<float>(y[lane]);
        }
        const __m256 one = _mm256_set1_ps(1.0f);
        const __m256 two = _mm256_set1_ps(2.0f);
        const __m256 sx = _mm256_sub_ps(_mm256_mul_ps(_mm256_load_ps(xf), two), one);
        const __m256 sy = _mm256_sub_ps(_mm256_mul_ps(_mm256_load_ps(yf), two), one);
        const __m256 squaredZ = _mm256_sub_ps(_mm256_sub_ps(one, _mm256_mul_ps(sx, sx)), _mm256_mul_ps(sy, sy));
        const __m256 z = _mm256_mul_ps(_mm256_add_ps(_mm256_sqrt_ps(_mm256_max_ps(squaredZ, _mm256_setzero_ps())), one),
                                       _mm256_set1_ps(0.5f));
        _mm256_store_ps(zf, z);
        for (size_t lane = 0; lane < 8; ++lane)
            store(i + lane, x[lane], y[lane], GfHalf(zf[lane]));
    };

    const size_t count = input.size();
    if constexpr (sizeof(Pixel) < sizeof(RGBf16)) {
        if (destination.data() == source.data()) {
            size_t i = count;
            for (; i >= 8; i -= 8)
                convertBlock(i - 8);
            _mm256_zeroupper();
            while (i != 0)
                convertPixel(--i);
            return;
        }
    }
    size_t i = 0;
    for (; count - i >= 8; i += 8)
        convertBlock(i);
    _mm256_zeroupper();
    for (; i < count; ++i)
        convertPixel(i);
}

void ReconstructNormalMapRGf16(std::span<RGBf16> output, std::span<const RGf16> input)
{
    ReconstructNormalMapHalf<RGf16, 0, 1>(output, input);
}

void ReconstructNormalMapGAf16(std::span<RGBf16> output, std::span<const RGBAf16> input)
{
    ReconstructNormalMapHalf<RGBAf16, 1, 3>(output, input);
}


bool ExtractMeshData(const UsdGeomMesh& mesh, MeshData& dst)
{
    MeshData data;
    VtIntArray counts, indices, holes;
    if (!mesh.GetPointsAttr().Get(&data.points) || !mesh.GetFaceVertexCountsAttr().Get(&counts) ||
        !mesh.GetFaceVertexIndicesAttr().Get(&indices)) {
        TF_RUNTIME_ERROR("Missing mesh geometry on '%s'", mesh.GetPath().GetText());
        return false;
    }
    mesh.GetHoleIndicesAttr().Get(&holes);
    std::unordered_set<int> holeSet;
    for (int face : holes) {
        if (face < 0 || static_cast<size_t>(face) >= counts.size()) {
            TF_RUNTIME_ERROR("Invalid hole index on '%s'", mesh.GetPath().GetText());
            return false;
        }
        holeSet.insert(face);
    }
    data.counts.reserve(counts.size());
    data.indices.reserve(indices.size());
    size_t offset = 0;
    for (size_t face = 0; face < counts.size(); ++face) {
        const int count = counts[face];
        if (count < 3 || count > 46340 || static_cast<size_t>(count) > indices.size() - offset) {
            TF_RUNTIME_ERROR("Invalid or oversized face topology on '%s'", mesh.GetPath().GetText());
            return false;
        }
        for (size_t i = offset; i < offset + static_cast<size_t>(count); ++i) {
            if (indices[i] < 0 || static_cast<size_t>(indices[i]) >= data.points.size()) {
                TF_RUNTIME_ERROR("Invalid vertex index on '%s'", mesh.GetPath().GetText());
                return false;
            }
        }
        if (!holeSet.contains(static_cast<int>(face))) {
            data.counts.push_back(count);
            data.indices.insert(data.indices.end(), indices.begin() + offset, indices.begin() + offset + count);
        }
        offset += static_cast<size_t>(count);
    }
    if (offset != indices.size()) {
        TF_RUNTIME_ERROR("Face index count mismatch on '%s'", mesh.GetPath().GetText());
        return false;
    }
    dst = std::move(data);
    return true;
}


class MeshRefiner::IAttribute
{
public:
    virtual ~IAttribute() = default;
    virtual void Prepare(int vertexCount, int indexCount) = 0;
    virtual bool Compare(int vertexIndex, int indexIndex) const = 0;
    virtual void Emit(int indexIndex) = 0;
    virtual void Clear() = 0;
};

template<class T>
class MeshRefiner::IndexedAttribute final : public MeshRefiner::IAttribute
{
public:
    void Prepare(int /*vertexCount*/, int /*indexCount*/) override
    {
        Clear();
    }

    bool Compare(int vertexIndex, int indexIndex) const override
    {
        return (*newValues)[vertexIndex] == (*values)[(*indices)[indexIndex]];
    }

    void Emit(int indexIndex) override
    {
        const int srcIndex = (*indices)[indexIndex];
        newValues->push_back((*values)[srcIndex]);
        new2old->push_back(srcIndex);
    }

    void Clear() override
    {
        newValues->clear();
        new2old->clear();
    }

    const VtArray<T>* values = nullptr;
    const VtArray<int>* indices = nullptr;
    VtArray<T>* newValues = nullptr;
    VtArray<int>* new2old = nullptr;
};

template<class T>
class MeshRefiner::ExpandedAttribute final : public MeshRefiner::IAttribute
{
public:
    void Prepare(int /*vertexCount*/, int /*indexCount*/) override
    {
        Clear();
    }

    bool Compare(int vertexIndex, int indexIndex) const override
    {
        return (*newValues)[vertexIndex] == (*values)[indexIndex];
    }

    void Emit(int indexIndex) override
    {
        newValues->push_back((*values)[indexIndex]);
        new2old->push_back(indexIndex);
    }

    void Clear() override
    {
        newValues->clear();
        new2old->clear();
    }

    const VtArray<T>* values = nullptr;
    VtArray<T>* newValues = nullptr;
    VtArray<int>* new2old = nullptr;
};

template<class T>
void MeshRefiner::AddIndexedAttribute(const VtArray<T>& values, const VtArray<int>& attrIndices, VtArray<T>& newValues, VtArray<int>& new2old)
{
    auto attr = std::make_unique<IndexedAttribute<T>>();
    attr->values = &values;
    attr->indices = &attrIndices;
    attr->newValues = &newValues;
    attr->new2old = &new2old;
    attributes.push_back(std::move(attr));
}

template<class T>
void MeshRefiner::AddExpandedAttribute(const VtArray<T>& values, VtArray<T>& newValues, VtArray<int>& new2old)
{
    auto attr = std::make_unique<ExpandedAttribute<T>>();
    attr->values = &values;
    attr->newValues = &newValues;
    attr->new2old = &new2old;
    attributes.push_back(std::move(attr));
}

template void MeshRefiner::AddIndexedAttribute<GfVec3f>(const VtArray<GfVec3f>& values, const VtArray<int>& attrIndices, VtArray<GfVec3f>& newValues, VtArray<int>& new2old);
template void MeshRefiner::AddIndexedAttribute<GfVec4f>(const VtArray<GfVec4f>& values, const VtArray<int>& attrIndices, VtArray<GfVec4f>& newValues, VtArray<int>& new2old);
template void MeshRefiner::AddIndexedAttribute<GfVec2f>(const VtArray<GfVec2f>& values, const VtArray<int>& attrIndices, VtArray<GfVec2f>& newValues, VtArray<int>& new2old);

template void MeshRefiner::AddExpandedAttribute<GfVec3f>(const VtArray<GfVec3f>& values, VtArray<GfVec3f>& newValues, VtArray<int>& new2old);
template void MeshRefiner::AddExpandedAttribute<GfVec4f>(const VtArray<GfVec4f>& values, VtArray<GfVec4f>& newValues, VtArray<int>& new2old);
template void MeshRefiner::AddExpandedAttribute<GfVec2f>(const VtArray<GfVec2f>& values, VtArray<GfVec2f>& newValues, VtArray<int>& new2old);

void MeshRefiner::Clear()
{
    counts.clear();
    indices.clear();
    points.clear();

    old2newIndices.clear();
    new2oldPoints.clear();
    newCounts.clear();
    newIndices.clear();
    newPoints.clear();

    for (auto& attribute : attributes) {
        attribute->Clear();
    }
    attributes.clear();
}

void MeshRefiner::Refine()
{
    newCounts.clear();
    newIndices.clear();
    newPoints.clear();
    new2oldPoints.clear();

    for (auto& attribute : attributes) {
        attribute->Prepare(static_cast<int>(points.size()), static_cast<int>(indices.size()));
    }

    VtArray<int> sourceIndices = indices;
    if (sourceIndices.empty()) {
        sourceIndices.resize(points.size());
        std::iota(sourceIndices.begin(), sourceIndices.end(), 0);
    }

    old2newIndices.resize(sourceIndices.size());
    std::fill(old2newIndices.begin(), old2newIndices.end(), -1);

    std::vector<size_t> candidateCounts(points.size(), 0);
    for (int vi : sourceIndices) {
        if (vi >= 0 && static_cast<size_t>(vi) < points.size())
            ++candidateCounts[vi];
    }
    std::vector<size_t> candidateOffsets(points.size() + 1, 0);
    std::partial_sum(candidateCounts.begin(), candidateCounts.end(), candidateOffsets.begin() + 1);
    std::vector<int> vertexToNew(candidateOffsets.back());
    std::fill(candidateCounts.begin(), candidateCounts.end(), 0);

    newCounts = counts;
    newIndices.reserve(sourceIndices.size());
    newPoints.reserve(sourceIndices.size());
    new2oldPoints.reserve(sourceIndices.size());

    for (size_t ii = 0; ii < sourceIndices.size(); ++ii) {
        const int vi = sourceIndices[ii];
        if (vi < 0 || vi >= static_cast<int>(points.size())) {
            continue;
        }

        int newIndex = -1;
        const size_t candidateOffset = candidateOffsets[vi];
        for (size_t candidate = 0; candidate < candidateCounts[vi]; ++candidate) {
            const int ni = vertexToNew[candidateOffset + candidate];
            bool match = true;
            for (const auto& attribute : attributes) {
                if (!attribute->Compare(ni, static_cast<int>(ii))) {
                    match = false;
                    break;
                }
            }
            if (match) {
                newIndex = ni;
                break;
            }
        }

        if (newIndex == -1) {
            newIndex = static_cast<int>(newPoints.size());
            newPoints.push_back(points[vi]);
            new2oldPoints.push_back(vi);
            vertexToNew[candidateOffset + candidateCounts[vi]++] = newIndex;
            for (auto& attribute : attributes) {
                attribute->Emit(static_cast<int>(ii));
            }
        }

        old2newIndices[ii] = newIndex;
        newIndices.push_back(newIndex);
    }
}

#pragma region Triangulation
static float Cross2D(const float2& a, const float2& b, const float2& c)
{
    const float2 ab = b - a;
    const float2 ac = c - a;
    return ab[0] * ac[1] - ab[1] * ac[0];
}

static float SignedArea2D(std::span<const float2> points)
{
    float area = 0.0f;
    const size_t n = points.size();
    for (size_t i = 0; i < n; ++i) {
        const float2& a = points[i];
        const float2& b = points[(i + 1) % n];
        area += a[0] * b[1] - b[0] * a[1];
    }
    return area * 0.5f;
}

static bool PointInTriangle2D(const float2& p, const float2& a, const float2& b, const float2& c)
{
    constexpr float kEps = 1e-7f;
    const float c0 = Cross2D(a, b, p);
    const float c1 = Cross2D(b, c, p);
    const float c2 = Cross2D(c, a, p);
    const bool hasNeg = (c0 < -kEps) || (c1 < -kEps) || (c2 < -kEps);
    const bool hasPos = (c0 > kEps) || (c1 > kEps) || (c2 > kEps);
    return !(hasNeg && hasPos);
}

static float3 ComputePolygonNormal(std::span<const float3> points, std::span<const int> indices)
{
    float3 normal(0.0f, 0.0f, 0.0f);
    const int count = static_cast<int>(indices.size());
    for (int i = 0; i < count; ++i) {
        const int i0 = indices[i];
        const int i1 = indices[(i + 1) % count];
        const float3& p0 = points[i0];
        const float3& p1 = points[i1];
        normal[0] += (p0[1] - p1[1]) * (p0[2] + p1[2]);
        normal[1] += (p0[2] - p1[2]) * (p0[0] + p1[0]);
        normal[2] += (p0[0] - p1[0]) * (p0[1] + p1[1]);
    }
    return normal;
}

enum class ProjectionAxis
{
    kZPositive,
    kZNegative,
    kYPositive,
    kYNegative,
    kXPositive,
    kXNegative,
};

static ProjectionAxis SelectProjectionAxis(const float3& normal)
{
    enum class LongestAxis { kX, kY, kZ };
    LongestAxis longest = LongestAxis::kY;
    const float ax = std::abs(normal[0]);
    const float ay = std::abs(normal[1]);
    const float az = std::abs(normal[2]);
    constexpr float kEps = 1e-7f;

    if ((az - ay) > kEps && (az - ax) > kEps) {
        longest = LongestAxis::kZ;
    }
    else if ((ay - ax) > kEps && (ay - az) > kEps) {
        longest = LongestAxis::kY;
    }
    else if ((ax - ay) > kEps && (ax - az) > kEps) {
        longest = LongestAxis::kX;
    }
    else if ((az - ay) > kEps) {
        longest = LongestAxis::kZ;
    }
    else if ((ax - az) > kEps) {
        longest = LongestAxis::kX;
    }

    switch (longest) {
    case LongestAxis::kZ: return normal[2] < 0.0f ? ProjectionAxis::kZNegative : ProjectionAxis::kZPositive;
    case LongestAxis::kX: return normal[0] < 0.0f ? ProjectionAxis::kXNegative : ProjectionAxis::kXPositive;
    case LongestAxis::kY:
    default: return normal[1] < 0.0f ? ProjectionAxis::kYNegative : ProjectionAxis::kYPositive;
    }
}

static float2 ProjectToPolygon2D(const float3& p, ProjectionAxis axis)
{
    switch (axis) {
    case ProjectionAxis::kZPositive: return float2(p[0], p[1]);
    case ProjectionAxis::kZNegative: return float2(p[0], -p[1]);
    case ProjectionAxis::kYPositive: return float2(-p[0], p[2]);
    case ProjectionAxis::kYNegative: return float2(p[0], p[2]);
    case ProjectionAxis::kXPositive: return float2(p[1], p[2]);
    case ProjectionAxis::kXNegative: return float2(-p[1], p[2]);
    default: return float2(0.0f, 0.0f);
    }
}


bool Triangulator::DoEarClipTriangulate()
{
    result.clear();
    const int n = static_cast<int>(polygon2DVertices.size());
    if (n < 3) {
        return false;
    }
    if (n == 3) {
        result.push_back(0);
        result.push_back(1);
        result.push_back(2);
        return true;
    }

    polygon.resize(n);
    std::iota(polygon.begin(), polygon.end(), 0);

    if (SignedArea2D(polygon2DVertices) < 0.0f) {
        std::reverse(polygon.begin(), polygon.end());
    }

    constexpr float kEps = 1e-7f;
    int guard = 0;
    const int maxGuard = n * n;
    while (polygon.size() > 3 && guard < maxGuard) {
        bool earFound = false;
        const int m = static_cast<int>(polygon.size());
        for (int i = 0; i < m; ++i) {
            const int i0 = polygon[(i + m - 1) % m];
            const int i1 = polygon[i];
            const int i2 = polygon[(i + 1) % m];

            const float2& a = polygon2DVertices[i0];
            const float2& b = polygon2DVertices[i1];
            const float2& c = polygon2DVertices[i2];
            if (Cross2D(a, b, c) <= kEps) {
                continue;
            }

            bool containsOther = false;
            for (int j = 0; j < m; ++j) {
                const int ip = polygon[j];
                if (ip == i0 || ip == i1 || ip == i2) {
                    continue;
                }
                if (PointInTriangle2D(polygon2DVertices[ip], a, b, c)) {
                    containsOther = true;
                    break;
                }
            }

            if (containsOther) {
                continue;
            }

            result.push_back(i0);
            result.push_back(i1);
            result.push_back(i2);
            polygon.erase(polygon.begin() + i);
            earFound = true;
            break;
        }

        if (!earFound) {
            return false;
        }
        ++guard;
    }

    if (polygon.size() != 3) {
        return false;
    }

    result.push_back(polygon[0]);
    result.push_back(polygon[1]);
    result.push_back(polygon[2]);
    return true;
}

bool Triangulator::EarClipTriangulate(std::span<const float3> points, std::span<const int> indices)
{
    result.clear();
    if (indices.size() < 3) {
        return false;
    }

    for (int i = 0; i < indices.size(); ++i) {
        const int index = indices[i];
        if (index < 0 || index >= points.size()) {
            return false;
        }
    }

    const float3 normal = ComputePolygonNormal(points, indices);
    const ProjectionAxis axis = SelectProjectionAxis(normal);

    polygon2DVertices.clear();
    polygon2DVertices.reserve(indices.size());
    for (int i = 0; i < indices.size(); ++i) {
        polygon2DVertices.push_back(ProjectToPolygon2D(points[indices[i]], axis));
    }

    if (!DoEarClipTriangulate()) {
        return false;
    }
    return true;
}

bool Triangulator::SimpleTriangulate(std::span<const int> indices)
{
    result.clear();
    if (indices.size() < 3) {
        return false;
    }
    else if (indices.size() == 3) {
        result.push_back(0);
        result.push_back(1);
        result.push_back(2);
        return true;
    }

    int nextVertex = 3;
    int prevVertex = static_cast<int>(indices.size()) - 1;
    int lastVertex = 2;
    int firstVertex = 0;

    const int triangleCount = static_cast<int>(indices.size()) - 2;
    const int totalPoints = triangleCount * 3;
    int written = 0;

    result.push_back(0);
    result.push_back(1);
    result.push_back(2);
    written += 3;

    while (nextVertex <= prevVertex) {
        result.push_back(lastVertex);
        result.push_back(nextVertex);
        result.push_back(firstVertex);
        written += 3;

        if (written == totalPoints) {
            break;
        }

        result.push_back(firstVertex);
        result.push_back(nextVertex);
        result.push_back(prevVertex);
        written += 3;

        lastVertex = nextVertex;
        firstVertex = prevVertex;

        ++nextVertex;
        --prevVertex;
    }
    return true;
}

static bool TryBuildPolygonBoundary(std::span<const int> triangleIndices, std::vector<int>& boundary, std::vector<int>& sourceIndices)
{
    if (triangleIndices.size() < 6 || triangleIndices.size() % 3 != 0) {
        return false;
    }

    auto edgeKey = [](int from, int to) {
        return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(from)) << 32) |
            static_cast<std::uint32_t>(to);
    };
    std::vector<std::pair<int, int>> edges;
    std::vector<int> edgeSources;
    std::vector<bool> activeEdges;
    std::unordered_map<std::uint64_t, size_t> edgeIndices;
    edges.reserve(triangleIndices.size());
    edgeSources.reserve(triangleIndices.size());
    activeEdges.reserve(triangleIndices.size());
    edgeIndices.reserve(triangleIndices.size());
    for (size_t i = 0; i < triangleIndices.size(); i += 3) {
        const int triangle[] = { triangleIndices[i], triangleIndices[i + 1], triangleIndices[i + 2] };
        if (triangle[0] == triangle[1] || triangle[1] == triangle[2] || triangle[2] == triangle[0]) {
            return false;
        }

        for (int edge = 0; edge < 3; ++edge) {
            const int from = triangle[edge];
            const int to = triangle[(edge + 1) % 3];
            const std::uint64_t key = edgeKey(from, to);
            const std::uint64_t reverseKey = edgeKey(to, from);
            const auto opposite = edgeIndices.find(reverseKey);
            if (opposite != edgeIndices.end()) {
                activeEdges[opposite->second] = false;
                edgeIndices.erase(opposite);
            }
            else if (edgeIndices.contains(key)) {
                return false;
            }
            else {
                edgeIndices.emplace(key, edges.size());
                edges.emplace_back(from, to);
                edgeSources.push_back(static_cast<int>(i + static_cast<size_t>(edge)));
                activeEdges.push_back(true);
            }
        }
    }

    std::vector<std::pair<int, int>> boundaryEdges;
    std::unordered_map<int, int> boundarySourceIndices;
    boundaryEdges.reserve(edgeIndices.size());
    boundarySourceIndices.reserve(edgeIndices.size());
    for (size_t i = 0; i < edges.size(); ++i) {
        if (activeEdges[i]) {
            boundaryEdges.push_back(edges[i]);
            boundarySourceIndices.emplace(edges[i].first, edgeSources[i]);
        }
    }
    if (boundaryEdges.size() != triangleIndices.size() / 3 + 2) {
        return false;
    }

    std::unordered_map<int, int> nextVertex;
    std::unordered_set<int> incomingVertices;
    nextVertex.reserve(boundaryEdges.size());
    incomingVertices.reserve(boundaryEdges.size());
    for (const auto& [from, to] : boundaryEdges) {
        if (!nextVertex.emplace(from, to).second || !incomingVertices.insert(to).second) {
            return false;
        }
    }

    boundary.clear();
    sourceIndices.clear();
    boundary.reserve(boundaryEdges.size());
    sourceIndices.reserve(boundaryEdges.size());
    std::unordered_set<int> visited;
    visited.reserve(boundaryEdges.size());
    const int first = boundaryEdges.front().first;
    int current = first;
    do {
        if (!visited.insert(current).second) {
            return false;
        }
        boundary.push_back(current);
        const auto source = boundarySourceIndices.find(current);
        if (source == boundarySourceIndices.end()) {
            return false;
        }
        sourceIndices.push_back(source->second);
        const auto next = nextVertex.find(current);
        if (next == nextVertex.end()) {
            return false;
        }
        current = next->second;
    } while (current != first && boundary.size() <= boundaryEdges.size());

    return current == first && boundary.size() == boundaryEdges.size();
}

static bool MatchesEarClipSequence(std::span<const int> triangleIndices, const std::vector<int>& boundary)
{
    const int firstVertex = triangleIndices[0];
    const auto start = std::find(boundary.begin(), boundary.end(), firstVertex);
    if (start == boundary.end()) {
        return false;
    }

    std::vector<int> polygon;
    polygon.reserve(boundary.size());
    const size_t startIndex = static_cast<size_t>(start - boundary.begin());
    for (size_t i = 0; i < boundary.size(); ++i) {
        polygon.push_back(boundary[(startIndex + i) % boundary.size()]);
    }

    std::unordered_map<int, int> nextVertex;
    nextVertex.reserve(polygon.size());
    for (size_t i = 0; i < polygon.size(); ++i) {
        nextVertex.emplace(polygon[i], polygon[(i + 1) % polygon.size()]);
    }

    const size_t triangleCount = triangleIndices.size() / 3;
    for (size_t triangle = 0; triangle + 1 < triangleCount; ++triangle) {
        const int a = triangleIndices[triangle * 3];
        const int b = triangleIndices[triangle * 3 + 1];
        const int c = triangleIndices[triangle * 3 + 2];
        const auto aNext = nextVertex.find(a);
        const auto bNext = nextVertex.find(b);
        if (aNext == nextVertex.end() || bNext == nextVertex.end() || aNext->second != b || bNext->second != c) {
            return false;
        }
        aNext->second = c;
        nextVertex.erase(bNext);
    }

    const int a = triangleIndices[triangleIndices.size() - 3];
    const int b = triangleIndices[triangleIndices.size() - 2];
    const int c = triangleIndices[triangleIndices.size() - 1];
    const auto aNext = nextVertex.find(a);
    const auto bNext = nextVertex.find(b);
    return nextVertex.size() == 3 && aNext != nextVertex.end() && bNext != nextVertex.end() &&
        aNext->second == b && bNext->second == c;
}

static bool MatchesSimpleTriangulation(std::span<const int> triangleIndices, const std::vector<int>& boundary)
{
    const auto start = std::find(boundary.begin(), boundary.end(), triangleIndices[0]);
    if (start == boundary.end()) {
        return false;
    }

    std::vector<int> polygon;
    polygon.reserve(boundary.size());
    const size_t startIndex = static_cast<size_t>(start - boundary.begin());
    for (size_t i = 0; i < boundary.size(); ++i) {
        polygon.push_back(boundary[(startIndex + i) % boundary.size()]);
    }

    Triangulator triangulator;
    if (!triangulator.SimpleTriangulate(polygon)) {
        return false;
    }
    const std::span<const int> result = triangulator.GetResult();
    if (result.size() != triangleIndices.size()) {
        return false;
    }
    for (size_t i = 0; i < result.size(); ++i) {
        if (polygon[result[i]] != triangleIndices[i]) {
            return false;
        }
    }
    return true;
}

void Detriangulator::Clear()
{
    counts.clear();
    indices.clear();
    new2oldIndices.clear();
}

bool Detriangulator::Detriangulate(std::span<const int> triangleIndices)
{
    Clear();
    if (triangleIndices.size() % 3 != 0) {
        return false;
    }

    size_t triangle = 0;
    const size_t triangleCount = triangleIndices.size() / 3;
    while (triangle < triangleCount) {
        size_t recoveredEnd = triangle;
        std::vector<int> recoveredBoundary;
        std::vector<int> recoveredSourceIndices;

        for (size_t end = triangle + 2; end < triangleCount; ++end) {
            const std::span<const int> candidate{ triangleIndices.data() + triangle * 3, (end - triangle + 1) * 3 };
            std::vector<int> boundary;
            std::vector<int> sourceIndices;
            if (!TryBuildPolygonBoundary(candidate, boundary, sourceIndices)) {
                break;
            }
            if (MatchesEarClipSequence(candidate, boundary) || MatchesSimpleTriangulation(candidate, boundary)) {
                recoveredEnd = end;
                recoveredBoundary = std::move(boundary);
                recoveredSourceIndices = std::move(sourceIndices);
            }
        }

        if (recoveredEnd > triangle) {
            counts.push_back(static_cast<int>(recoveredBoundary.size()));
            indices.insert(indices.end(), recoveredBoundary.begin(), recoveredBoundary.end());
            for (int sourceIndex : recoveredSourceIndices) {
                new2oldIndices.push_back(static_cast<int>(triangle * 3) + sourceIndex);
            }
            triangle = recoveredEnd + 1;
        }
        else {
            counts.push_back(3);
            for (size_t corner = 0; corner < 3; ++corner) {
                indices.push_back(triangleIndices[triangle * 3 + corner]);
                new2oldIndices.push_back(static_cast<int>(triangle * 3 + corner));
            }
            ++triangle;
        }
    }
    return true;
}


bool RefineMesh(const MeshData& src, MeshData& dst)
{
    VtArray<int> sourceIndices = src.indices;
    if (sourceIndices.empty()) {
        sourceIndices.resize(src.points.size());
        std::iota(sourceIndices.begin(), sourceIndices.end(), 0);
    }

    size_t totalCount = 0;
    for (int count : src.counts) {
        if (count <= 0) {
            return false;
        }
        totalCount += static_cast<size_t>(count);
    }
    if (totalCount > sourceIndices.size()) {
        return false;
    }

    const int jointsPerVertex = src.jointsPerVertex;
    if (jointsPerVertex < 0) {
        return false;
    }
    if (jointsPerVertex > 0) {
        const size_t jointElementCount = static_cast<size_t>(src.points.size()) * static_cast<size_t>(jointsPerVertex);
        if (src.jointIndices.size() != jointElementCount || src.jointWeights.size() != jointElementCount) {
            return false;
        }
    }
    else if (!src.jointIndices.empty() || !src.jointWeights.empty()) {
        return false;
    }

    MeshRefiner refiner;
    refiner.counts = src.counts;
    refiner.indices = sourceIndices;
    refiner.points = src.points;

    VtArray<int> primvarNew2OldNormals;
    VtArray<int> primvarNew2OldBinormals;
    VtArray<int> primvarNew2OldTangents;
    VtArray<int> primvarNew2OldColors;
    VtArray<int> primvarNew2OldUvs[kMaxUvSets];

    auto bindPrimvar = [&]<typename T>(const PrimvarData<T>& srcPrimvar, PrimvarData<T>& dstPrimvar, VtArray<int>& new2old) {
        dstPrimvar.indices.clear();
        dstPrimvar.values.clear();
        new2old.clear();

        if (srcPrimvar.values.empty()) {
            return true;
        }

        if (!srcPrimvar.indices.empty()) {
            if (srcPrimvar.indices.size() < totalCount) {
                return false;
            }
            refiner.AddIndexedAttribute(srcPrimvar.values, srcPrimvar.indices, dstPrimvar.values, new2old);
            return true;
        }

        if (srcPrimvar.values.size() == totalCount) {
            refiner.AddExpandedAttribute(srcPrimvar.values, dstPrimvar.values, new2old);
            return true;
        }

        if (srcPrimvar.values.size() == src.points.size()) {
            refiner.AddIndexedAttribute(srcPrimvar.values, sourceIndices, dstPrimvar.values, new2old);
            return true;
        }

        return false;
    };

    if (!bindPrimvar(src.normals, dst.normals, primvarNew2OldNormals)) return false;
    if (!bindPrimvar(src.binormals, dst.binormals, primvarNew2OldBinormals)) return false;
    if (!bindPrimvar(src.tangents, dst.tangents, primvarNew2OldTangents)) return false;
    if (!bindPrimvar(src.colors, dst.colors, primvarNew2OldColors)) return false;
    for (int i = 0; i < kMaxUvSets; ++i) {
        if (!bindPrimvar(src.uvs[i], dst.uvs[i], primvarNew2OldUvs[i])) return false;
    }

    refiner.Refine();

    dst.counts = refiner.newCounts;
    dst.indices = refiner.newIndices;
    dst.points = refiner.newPoints;

    dst.jointsPerVertex = jointsPerVertex;
    if (jointsPerVertex > 0) {
        const size_t jointElementCount = static_cast<size_t>(refiner.newPoints.size()) * static_cast<size_t>(jointsPerVertex);
        dst.jointIndices.resize(jointElementCount);
        dst.jointWeights.resize(jointElementCount);

        for (size_t newPointIndex = 0; newPointIndex < refiner.new2oldPoints.size(); ++newPointIndex) {
            const int oldPointIndex = refiner.new2oldPoints[newPointIndex];
            const size_t srcOffset = static_cast<size_t>(oldPointIndex) * static_cast<size_t>(jointsPerVertex);
            const size_t dstOffset = newPointIndex * static_cast<size_t>(jointsPerVertex);
            for (int j = 0; j < jointsPerVertex; ++j) {
                const size_t jj = static_cast<size_t>(j);
                dst.jointIndices[dstOffset + jj] = src.jointIndices[srcOffset + jj];
                dst.jointWeights[dstOffset + jj] = src.jointWeights[srcOffset + jj];
            }
        }
    }
    else {
        dst.jointIndices.clear();
        dst.jointWeights.clear();
    }

    return true;
}

bool TriangulateMesh(const MeshData& src, MeshData& dst)
{
    size_t totalCount = 0;
    size_t totalTriangles = 0;
    for (int count : src.counts) {
        // count == 1 (points), count == 2 (lines) は無視
        if (count <= 0) {
            return false;
        }
        else if (count >= 3) {
            totalCount += count;
            totalTriangles += count - 2;
        }
    }

    if (totalTriangles == 0 || totalCount > src.indices.size()) {
        return false;
    }
    else if (totalTriangles == src.counts.size() && totalCount == src.indices.size()) {
        // 既に全て三角形
        dst = src;
        return true;
    }

    VtArray<int> baseIndices = src.indices;
    VtArray<float3> basePoints = src.points;
    if (baseIndices.empty()) {
        baseIndices.resize(src.points.size(), [](int* begin, int* end) { std::iota(begin, end, 0); });
    }

    dst.indices.clear();
    dst.indices.reserve(totalTriangles * 3);
    dst.counts.clear();
    dst.counts.resize(totalTriangles, 3);
    dst.points = basePoints;

    if (src.jointsPerVertex < 0) {
        return false;
    }
    if (src.jointsPerVertex > 0) {
        const size_t jointElementCount = static_cast<size_t>(basePoints.size()) * static_cast<size_t>(src.jointsPerVertex);
        if (src.jointIndices.size() != jointElementCount || src.jointWeights.size() != jointElementCount) {
            return false;
        }
        dst.jointsPerVertex = src.jointsPerVertex;
        dst.jointIndices = src.jointIndices;
        dst.jointWeights = src.jointWeights;
    }
    else {
        if (!src.jointIndices.empty() || !src.jointWeights.empty()) {
            return false;
        }
        dst.jointsPerVertex = 0;
        dst.jointIndices.clear();
        dst.jointWeights.clear();
    }

    auto initializePrimvar = [&]<typename T>(const PrimvarData<T>&srcPV, PrimvarData<T>&dstPV) {
        dstPV.indices.clear();
        dstPV.values.clear();

        if (!srcPV.indices.empty()) {
            dstPV.indices.reserve(totalTriangles * 3);
            dstPV.values = srcPV.values;
        }
        else if (srcPV.values.size() == basePoints.size()) {
            dstPV.values = srcPV.values;
        }
        else if (srcPV.values.size() == baseIndices.size()) {
            dstPV.values.reserve(totalTriangles * 3);
        }
    };
#define Action(name) initializePrimvar(src.name, dst.name);
    EachMeshPrimvar(Action);
#undef Action

    Triangulator ctx;
    size_t offset = 0;
    for (int count : src.counts) {
        std::span<const int> indices{ baseIndices.data() + offset, static_cast<size_t>(count) };

        if (count == 3) {
            for (int i = 0; i < 3; ++i) {
                dst.indices.push_back(indices[i]);
            }

            auto triangulatePrimvar = [&]<typename T>(const PrimvarData<T>&srcPV, PrimvarData<T>&dstPV) {
                if (!srcPV.indices.empty()) {
                    for (int i = 0; i < 3; ++i) {
                        dstPV.indices.push_back(srcPV.indices[offset + i]);
                    }
                }
                else if (srcPV.values.size() == baseIndices.size() && !dstPV.values.IsIdentical(srcPV.values)) {
                    for (int i = 0; i < 3; ++i) {
                        dstPV.values.push_back(srcPV.values[offset + i]);
                    }
                }
            };
#define Action(name) triangulatePrimvar(src.name, dst.name);
            EachMeshPrimvar(Action);
#undef Action
        }
        else if (count > 3 && (ctx.EarClipTriangulate(basePoints, indices) || ctx.SimpleTriangulate(indices))) {
            std::span<const int> triangulated = ctx.GetResult();
            for (int ii : triangulated) {
                dst.indices.push_back(indices[ii]);
            }

            auto triangulatePrimvar = [&]<typename T>(const PrimvarData<T>&srcPV, PrimvarData<T>&dstPV) {
                if (!srcPV.indices.empty()) {
                    for (int ii : triangulated) {
                        dstPV.indices.push_back(srcPV.indices[offset + ii]);
                    }
                }
                else if (srcPV.values.size() == baseIndices.size() && !dstPV.values.IsIdentical(srcPV.values)) {
                    for (int ii : triangulated) {
                        dstPV.values.push_back(srcPV.values[offset + ii]);
                    }
                }
            };
#define Action(name) triangulatePrimvar(src.name, dst.name);
            EachMeshPrimvar(Action);
#undef Action
        }

        offset += count;
    }

    return true;
}

bool DetriangulateMesh(const MeshData& src, MeshData& dst)
{
    if (src.counts.empty()) {
        return false;
    }

    size_t cornerCount = 0;
    for (int count : src.counts) {
        if (count != 3) {
            return false;
        }
        cornerCount += 3;
    }

    VtArray<int> sourceIndices = src.indices;
    if (sourceIndices.empty()) {
        if (cornerCount != src.points.size()) {
            return false;
        }
        sourceIndices.resize(cornerCount, [](int* begin, int* end) { std::iota(begin, end, 0); });
    }
    else if (sourceIndices.size() != cornerCount) {
        return false;
    }

    for (int pointIndex : sourceIndices) {
        if (pointIndex < 0 || pointIndex >= static_cast<int>(src.points.size())) {
            return false;
        }
    }

    Detriangulator detriangulator;
    if (!detriangulator.Detriangulate(sourceIndices)) {
        return false;
    }

    MeshData result;
    result.counts = detriangulator.counts;
    result.indices = detriangulator.indices;
    result.points = src.points;

    if (src.jointsPerVertex < 0) {
        return false;
    }
    if (src.jointsPerVertex > 0) {
        const size_t jointElementCount = src.points.size() * static_cast<size_t>(src.jointsPerVertex);
        if (src.jointIndices.size() != jointElementCount || src.jointWeights.size() != jointElementCount) {
            return false;
        }
        result.jointsPerVertex = src.jointsPerVertex;
        result.jointIndices = src.jointIndices;
        result.jointWeights = src.jointWeights;
    }
    else {
        if (!src.jointIndices.empty() || !src.jointWeights.empty()) {
            return false;
        }
        result.jointsPerVertex = 0;
    }

    auto detriangulatePrimvar = [&]<typename T>(const PrimvarData<T>& srcPV, PrimvarData<T>& dstPV) {
        dstPV.indices.clear();
        dstPV.values.clear();
        if (srcPV.values.empty()) {
            return srcPV.indices.empty();
        }

        if (!srcPV.indices.empty()) {
            if (srcPV.indices.size() != cornerCount) {
                return false;
            }
            for (int index : srcPV.indices) {
                if (index < 0 || index >= static_cast<int>(srcPV.values.size())) {
                    return false;
                }
            }
            dstPV.values = srcPV.values;
            dstPV.indices.reserve(detriangulator.new2oldIndices.size());
            for (int oldIndex : detriangulator.new2oldIndices) {
                dstPV.indices.push_back(srcPV.indices[oldIndex]);
            }
        }
        else if (srcPV.values.size() == src.points.size()) {
            dstPV.values = srcPV.values;
        }
        else if (srcPV.values.size() == cornerCount) {
            dstPV.values.reserve(detriangulator.new2oldIndices.size());
            for (int oldIndex : detriangulator.new2oldIndices) {
                dstPV.values.push_back(srcPV.values[oldIndex]);
            }
        }
        else {
            return false;
        }
        return true;
    };

#define Action(name) if (!detriangulatePrimvar(src.name, result.name)) return false;
    EachMeshPrimvar(Action);
#undef Action

    dst = std::move(result);
    return true;
}
#pragma endregion Triangulation

bool SetJointsPerVertex(MeshData& dst, int n)
{
    const int oldN = dst.jointsPerVertex;
    if (n < 0 || oldN < 0) {
        return false;
    }

    const size_t vertexCount = dst.points.size();
    const size_t oldElementCount = vertexCount * static_cast<size_t>(oldN);
    if (dst.jointIndices.size() != oldElementCount || dst.jointWeights.size() != oldElementCount) {
        return false;
    }
    if (n == oldN) {
        return true;
    }

    if (n == 0) {
        dst.jointIndices.clear();
        dst.jointWeights.clear();
        dst.jointsPerVertex = 0;
        return true;
    }

    const size_t newElementCount = vertexCount * static_cast<size_t>(n);
    VtArray<int> newIndices(newElementCount, 0);
    VtArray<float> newWeights(newElementCount, 0.0f);

    if (n > oldN) {
        for (size_t vi = 0; vi < vertexCount; ++vi) {
            const size_t srcOffset = vi * static_cast<size_t>(oldN);
            const size_t dstOffset = vi * static_cast<size_t>(n);
            for (int j = 0; j < oldN; ++j) {
                newIndices[dstOffset + j] = dst.jointIndices[srcOffset + j];
                newWeights[dstOffset + j] = dst.jointWeights[srcOffset + j];
            }
        }
    }
    else {
        std::vector<int> order(static_cast<size_t>(oldN));
        for (size_t vi = 0; vi < vertexCount; ++vi) {
            const size_t srcOffset = vi * static_cast<size_t>(oldN);
            const size_t dstOffset = vi * static_cast<size_t>(n);

            std::iota(order.begin(), order.end(), 0);
            std::stable_sort(order.begin(), order.end(), [&](int a, int b) {
                return dst.jointWeights[srcOffset + a] > dst.jointWeights[srcOffset + b];
            });

            float total = 0.0f;
            for (int j = 0; j < n; ++j) {
                const size_t si = srcOffset + order[j];
                newIndices[dstOffset + j] = dst.jointIndices[si];
                newWeights[dstOffset + j] = dst.jointWeights[si];
                total += dst.jointWeights[si];
            }

            if (total > 0.0f) {
                const float rcp = 1.0f / total;
                for (int j = 0; j < n; ++j) {
                    newWeights[dstOffset + j] *= rcp;
                }
            }
        }
    }

    dst.jointIndices = std::move(newIndices);
    dst.jointWeights = std::move(newWeights);
    dst.jointsPerVertex = n;
    return true;
}

namespace {

struct alignas(32) TrianglePacket8
{
    float v0x[8];
    float v0y[8];
    float v0z[8];
    float e1x[8];
    float e1y[8];
    float e1z[8];
    float e2x[8];
    float e2y[8];
    float e2z[8];
};
static_assert(alignof(TrianglePacket8) == 32);

struct alignas(32) BoundsPacket4
{
    double minX[4];
    double minY[4];
    double minZ[4];
    double maxX[4];
    double maxY[4];
    double maxZ[4];
};
static_assert(alignof(BoundsPacket4) == 32);

struct RaycastCandidate
{
    size_t instanceArrayIndex = 0;
    double enterT = 0.0;
};

enum class MeshTopologyKind : uint8_t
{
    General,
    AllTriangles,
    AllQuads,
};

// USD の VtArray (COW 共有参照) のみを保持し、三角形配列や SIMD パケットは事前確保しない。
// スキニング／ブレンドシェイプ対象の Mesh のみデフォーム後の points をキャッシュする。
struct CachedMesh
{
    VtArray<GfVec3f> points;
    VtIntArray faceVertexCounts;
    VtIntArray faceVertexIndices;
    std::vector<uint8_t> holeMask; // 穴がある Mesh のみ face 数分確保する
    GfMatrix4d rigidSkinTransform{ 1.0 };
    GfRange3f localBounds;
    MeshTopologyKind topology = MeshTopologyKind::General;
    bool isLeftHanded = false;
    bool isSkinnedToSkeletonSpace = false;
    bool hasRigidSkinTransform = false;
    bool valid = false;
};

struct SkeletonSkinningData
{
    UsdSkelSkeletonQuery skelQuery;
    VtMatrix4dArray skinningXforms;
    VtFloatArray animBlendShapeWeights;
    bool used = false;
    bool hasSkinningXforms = false;
    bool hasBlendShapeWeights = false;
};

struct MeshSkinningBinding
{
    UsdSkelSkinningQuery skinningQuery;
    size_t skeletonIndex = 0;
    SdfPath skeletonPath;
    bool hasJointInfluences = false;
    bool isRigid = false;
    bool hasBlendShapes = false;
};

struct SourceMeshEntry
{
    UsdGeomMesh mesh;
    MeshSkinningBinding skinning;
    bool hasSkinning = false;
};

struct MeshInstance
{
    size_t meshIndex = 0;
    GfMatrix4d meshToWorld{ 1.0 };
    GfMatrix4d skelToWorld{ 1.0 };
    GfMatrix4d worldToLocal{ 1.0 };
    GfMatrix4d normalMatrix{ 1.0 };
    GfRange3d worldBounds;
    SdfPath primPath;
    SdfPath instancerPath;
    int instanceIndex = -1;
    bool hasSkelToWorld = false;
    bool valid = false;
};

struct PrototypeMeshEntry
{
    SdfPath primPath;
    size_t meshIndex = 0;
    GfMatrix4d relativeTransform{ 1.0 };
    GfMatrix4d skelRelativeTransform{ 1.0 };
    bool resetsXformStack = false;
    bool hasSkelTransform = false;
    bool skelResetsXformStack = false;
};

struct PrototypeInstancerEntry
{
    UsdGeomPointInstancer instancer;
    GfMatrix4d relativeTransform{ 1.0 };
    UsdGeomImageable::PurposeInfo purposeInfo;
    bool resetsXformStack = false;
};

struct PrototypeCacheKey
{
    SdfPath protoPath;
    TfToken inheritablePurpose;

    bool operator==(const PrototypeCacheKey& rhs) const
    {
        return protoPath == rhs.protoPath && inheritablePurpose == rhs.inheritablePurpose;
    }
};

struct PrototypeCacheKeyHash
{
    size_t operator()(const PrototypeCacheKey& key) const
    {
        size_t h = SdfPath::Hash{}(key.protoPath);
        h ^= TfToken::HashFunctor{}(key.inheritablePurpose) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

struct CachedPrototype
{
    std::vector<PrototypeMeshEntry> meshes;
    std::vector<PrototypeInstancerEntry> nestedInstancers;
};

static bool IsPurposeIncluded(const TfToken& purpose, std::span<const TfToken> includedPurposes)
{
    for (const TfToken& allowed : includedPurposes) {
        if (allowed == purpose) {
            return true;
        }
    }
    return false;
}

static UsdGeomImageable::PurposeInfo ComputePrimPurposeInfo(
    const UsdPrim& prim,
    const UsdGeomImageable::PurposeInfo& parentPurposeInfo)
{
    if (const UsdGeomImageable imageable{ prim }) {
        return imageable.ComputePurposeInfo(parentPurposeInfo);
    }
    return parentPurposeInfo;
}

struct PrecomputedRay
{
    GfVec3d origin;
    GfVec3d dir;
    GfVec3d invDir;
    bool isParallel[3] = { false, false, false };
};

static PrecomputedRay MakePrecomputedRay(const GfVec3d& origin, const GfVec3d& dir)
{
    PrecomputedRay r;
    r.origin = origin;
    r.dir = dir;
    constexpr double kDirEps = 1e-12;
    for (int axis = 0; axis < 3; ++axis) {
        if (std::abs(dir[axis]) < kDirEps) {
            r.isParallel[axis] = true;
            r.invDir[axis] = 0.0;
        }
        else {
            r.isParallel[axis] = false;
            r.invDir[axis] = 1.0 / dir[axis];
        }
    }
    return r;
}

static bool IsPathIgnored(const SdfPath& path, std::span<const SdfPath> ignorePaths)
{
    if (path.IsEmpty()) {
        return false;
    }
    for (const SdfPath& ignore : ignorePaths) {
        if (!ignore.IsEmpty() && path.HasPrefix(ignore)) {
            return true;
        }
    }
    return false;
}

static bool IsPrimLocallyInvisible(const UsdPrim& prim, UsdTimeCode time)
{
    if (const UsdGeomImageable imageable{ prim }) {
        TfToken visibility;
        if (imageable.GetVisibilityAttr().Get(&visibility, time) && visibility == UsdGeomTokens->invisible) {
            return true;
        }
    }
    return false;
}

static SdfPath ResolveMeshCacheKey(const UsdPrim& prim)
{
    UsdPrim resolved = prim;
    while (resolved.IsInstanceProxy()) {
        resolved = resolved.GetPrimInPrototype();
    }
    return resolved.GetPath();
}

static GfRange3d ComputeWorldBounds(const GfRange3f& localBounds, const GfMatrix4d& localToWorld)
{
    const GfVec3d localMin(localBounds.GetMin());
    const GfVec3d localMax(localBounds.GetMax());
    const GfVec3d center = (localMin + localMax) * 0.5;
    const GfVec3d half = (localMax - localMin) * 0.5;
    const GfVec3d worldCenter = localToWorld.Transform(center);
    GfVec3d worldHalf(0.0);
    for (int col = 0; col < 3; ++col) {
        worldHalf[col] =
            std::abs(localToWorld[0][col]) * half[0] +
            std::abs(localToWorld[1][col]) * half[1] +
            std::abs(localToWorld[2][col]) * half[2];
    }
    return GfRange3d(worldCenter - worldHalf, worldCenter + worldHalf);
}

static bool IntersectRayRangeD(const PrecomputedRay& ray, const GfRange3d& range, double maxT, double& outEnterT)
{
    if (range.IsEmpty()) {
        return false;
    }

    const GfVec3d& minPt = range.GetMin();
    const GfVec3d& maxPt = range.GetMax();

    double tMin = 0.0;
    double tMax = maxT;
    constexpr double kBoundEps = 1e-6;

    for (int axis = 0; axis < 3; ++axis) {
        const double bMin = minPt[axis] - kBoundEps;
        const double bMax = maxPt[axis] + kBoundEps;
        const double o = ray.origin[axis];
        if (ray.isParallel[axis]) {
            if (o < bMin || o > bMax) {
                return false;
            }
        }
        else {
            double t0 = (bMin - o) * ray.invDir[axis];
            double t1 = (bMax - o) * ray.invDir[axis];
            if (t0 > t1) {
                std::swap(t0, t1);
            }
            tMin = std::max(tMin, t0);
            tMax = std::min(tMax, t1);
            if (tMin > tMax) {
                return false;
            }
        }
    }
    outEnterT = tMin;
    return true;
}

static bool IntersectRayRangeF(const GfVec3d& origin, const GfVec3d& direction, const GfRange3f& range, double maxT)
{
    if (range.IsEmpty()) {
        return false;
    }

    const GfVec3f& minPt = range.GetMin();
    const GfVec3f& maxPt = range.GetMax();

    double tMin = 0.0;
    double tMax = maxT;
    constexpr double kDirEps = 1e-12;
    constexpr double kBoundEps = 1e-6;

    for (int axis = 0; axis < 3; ++axis) {
        const double bMin = static_cast<double>(minPt[axis]) - kBoundEps;
        const double bMax = static_cast<double>(maxPt[axis]) + kBoundEps;
        const double d = direction[axis];
        const double o = origin[axis];
        if (std::abs(d) < kDirEps) {
            if (o < bMin || o > bMax) {
                return false;
            }
        }
        else {
            const double invD = 1.0 / d;
            double t0 = (bMin - o) * invD;
            double t1 = (bMax - o) * invD;
            if (t0 > t1) {
                std::swap(t0, t1);
            }
            tMin = std::max(tMin, t0);
            tMax = std::min(tMax, t1);
            if (tMin > tMax) {
                return false;
            }
        }
    }
    return true;
}

template<typename EmitFn>
static void ForEachSimpleTriangle(const int* faceIndices, int count, EmitFn&& emit)
{
    if (count == 3) {
        emit(faceIndices[0], faceIndices[1], faceIndices[2]);
        return;
    }
    if (count == 4) {
        emit(faceIndices[0], faceIndices[1], faceIndices[2]);
        emit(faceIndices[0], faceIndices[2], faceIndices[3]);
        return;
    }
    if (count < 3) {
        return;
    }

    // Triangulator::SimpleTriangulate と同一のジグザグ三角形分割
    int nextVertex = 3;
    int prevVertex = count - 1;
    int lastVertex = 2;
    int firstVertex = 0;
    const int triangleCount = count - 2;
    int emitted = 0;

    emit(faceIndices[0], faceIndices[1], faceIndices[2]);
    ++emitted;

    while (nextVertex <= prevVertex && emitted < triangleCount) {
        emit(faceIndices[lastVertex], faceIndices[nextVertex], faceIndices[firstVertex]);
        ++emitted;
        if (emitted >= triangleCount) {
            break;
        }
        emit(faceIndices[firstVertex], faceIndices[nextVertex], faceIndices[prevVertex]);
        ++emitted;

        lastVertex = nextVertex;
        firstVertex = prevVertex;
        ++nextVertex;
        --prevVertex;
    }
}

static void ApplyBlendShapesIfNeeded(
    const MeshSkinningBinding& skinning,
    const SkeletonSkinningData& skelData,
    VtArray<GfVec3f>& points)
{
    if (!skinning.hasBlendShapes || !skelData.hasBlendShapeWeights || skelData.animBlendShapeWeights.empty()) {
        return;
    }

    const UsdSkelBlendShapeQuery blendShapeQuery(UsdSkelBindingAPI(skinning.skinningQuery.GetPrim()));
    if (!blendShapeQuery.IsValid()) {
        return;
    }

    VtFloatArray weights;
    if (const UsdSkelAnimMapperRefPtr& mapper = skinning.skinningQuery.GetBlendShapeMapper()) {
        const float defaultWeight = 0.0f;
        if (!mapper->Remap(skelData.animBlendShapeWeights, &weights, 1, &defaultWeight)) {
            return;
        }
    }
    else {
        weights = skelData.animBlendShapeWeights;
    }

    VtFloatArray subShapeWeights;
    VtUIntArray blendShapeIndices;
    VtUIntArray subShapeIndices;
    if (!blendShapeQuery.ComputeSubShapeWeights(weights, &subShapeWeights, &blendShapeIndices, &subShapeIndices) ||
        subShapeWeights.empty()) {
        return;
    }

    const std::vector<VtIntArray> pointIndices = blendShapeQuery.ComputeBlendShapePointIndices();
    const std::vector<VtVec3fArray> pointOffsets = blendShapeQuery.ComputeSubShapePointOffsets();
    blendShapeQuery.ComputeDeformedPoints(
        subShapeWeights,
        blendShapeIndices,
        subShapeIndices,
        pointIndices,
        pointOffsets,
        TfSpan<GfVec3f>(points.data(), points.size()));
}

static void BuildCachedMesh(
    const SourceMeshEntry& entry,
    const std::vector<SkeletonSkinningData>& skeletons,
    UsdTimeCode time,
    CachedMesh& cached)
{
    const UsdGeomMesh& mesh = entry.mesh;
    if (!mesh.GetPointsAttr().Get(&cached.points, time) ||
        !mesh.GetFaceVertexCountsAttr().Get(&cached.faceVertexCounts, time) ||
        !mesh.GetFaceVertexIndicesAttr().Get(&cached.faceVertexIndices, time) ||
        cached.points.empty() || cached.faceVertexCounts.empty() || cached.faceVertexIndices.empty()) {
        return;
    }

    const size_t faceCount = cached.faceVertexCounts.size();
    VtIntArray holes;
    if (mesh.GetHoleIndicesAttr().Get(&holes, time) && !holes.empty()) {
        bool hasValidHole = false;
        for (int face : holes) {
            if (face >= 0 && static_cast<size_t>(face) < faceCount) {
                hasValidHole = true;
                break;
            }
        }
        if (hasValidHole) {
            cached.holeMask.assign(faceCount, 0);
            for (int face : holes) {
                if (face >= 0 && static_cast<size_t>(face) < faceCount) {
                    cached.holeMask[static_cast<size_t>(face)] = 1;
                }
            }
        }
    }

    TfToken orientation;
    if (mesh.GetOrientationAttr().Get(&orientation, time) && orientation == UsdGeomTokens->leftHanded) {
        cached.isLeftHanded = true;
    }

    const int* counts = cached.faceVertexCounts.cdata();
    const int* indices = cached.faceVertexIndices.cdata();
    const size_t indexCount = cached.faceVertexIndices.size();
    const uint32_t pointCount = static_cast<uint32_t>(cached.points.size());
    const bool hasHoles = !cached.holeMask.empty();

    bool allTris = !hasHoles;
    bool allQuads = !hasHoles;
    bool hasValidFace = false;
    size_t offset = 0;

    for (size_t face = 0; face < faceCount; ++face) {
        const int count = counts[face];
        if (count <= 0 || static_cast<size_t>(count) > indexCount - offset) {
            allTris = false;
            allQuads = false;
            break;
        }

        if (count != 3) {
            allTris = false;
        }
        if (count != 4) {
            allQuads = false;
        }

        if (count >= 3 && (!hasHoles || !cached.holeMask[face])) {
            bool faceValid = true;
            for (int k = 0; k < count; ++k) {
                if (static_cast<uint32_t>(indices[offset + k]) >= pointCount) {
                    faceValid = false;
                    break;
                }
            }
            if (faceValid) {
                hasValidFace = true;
            }
            else {
                allTris = false;
                allQuads = false;
            }
        }

        offset += static_cast<size_t>(count);
    }

    if (!hasValidFace) {
        return;
    }

    if (allTris) {
        cached.topology = MeshTopologyKind::AllTriangles;
    }
    else if (allQuads) {
        cached.topology = MeshTopologyKind::AllQuads;
    }
    else {
        cached.topology = MeshTopologyKind::General;
    }

    if (entry.hasSkinning && entry.skinning.skeletonIndex < skeletons.size()) {
        const SkeletonSkinningData& skelData = skeletons[entry.skinning.skeletonIndex];
        ApplyBlendShapesIfNeeded(entry.skinning, skelData, cached.points);

        if (entry.skinning.hasJointInfluences && skelData.hasSkinningXforms) {
            if (entry.skinning.isRigid) {
                // Rigid スキニングは頂点コピー不要で行列合成のみで評価できる。
                GfMatrix4d rigidXform(1.0);
                if (entry.skinning.skinningQuery.ComputeSkinnedTransform(skelData.skinningXforms, &rigidXform, time)) {
                    cached.rigidSkinTransform = rigidXform;
                    cached.hasRigidSkinTransform = true;
                }
            }
            else if (entry.skinning.skinningQuery.ComputeSkinnedPoints(skelData.skinningXforms, &cached.points, time)) {
                cached.isSkinnedToSkeletonSpace = true;
            }
        }
    }

    cached.localBounds = FastBounds(cached.points);
    cached.valid = !cached.localBounds.IsEmpty();
}

struct TriangleHit
{
    double t = std::numeric_limits<double>::infinity();
    GfVec3f localNormal{ 0.0f, 0.0f, 0.0f };
    bool hit = false;
};

// 参考用スカラー実装（元の交差判定）
[[maybe_unused]] static TriangleHit IntersectMeshFacesScalar(
    const CachedMesh& mesh,
    const GfVec3f& localOrigin,
    const GfVec3f& localDir,
    size_t faceBegin,
    size_t faceEnd,
    double maxT)
{
    const GfVec3f* points = mesh.points.cdata();
    const int* counts = mesh.faceVertexCounts.cdata();
    const int* indices = mesh.faceVertexIndices.cdata();
    const size_t indexCount = mesh.faceVertexIndices.size();
    const uint32_t pointCount = static_cast<uint32_t>(mesh.points.size());
    const bool hasHoles = !mesh.holeMask.empty();

    constexpr float kDetEps = 1e-12f;
    constexpr float kBaryEps = 1e-6f;

    TriangleHit result;
    result.t = maxT;

    auto testTriangle = [&](int i0, int i1, int i2) {
        const GfVec3f& v0 = points[i0];
        const GfVec3f& v1 = points[i1];
        const GfVec3f& v2 = points[i2];

        const GfVec3f e1 = v1 - v0;
        const GfVec3f e2 = v2 - v0;
        const GfVec3f pvec = GfCross(localDir, e2);
        const float triDet = GfDot(e1, pvec);
        if (std::abs(triDet) < kDetEps) {
            return;
        }

        const float invDet = 1.0f / triDet;
        const GfVec3f tvec = localOrigin - v0;
        const float u = GfDot(tvec, pvec) * invDet;
        if (u < -kBaryEps || u > 1.0f + kBaryEps) {
            return;
        }

        const GfVec3f qvec = GfCross(tvec, e1);
        const float v = GfDot(localDir, qvec) * invDet;
        if (v < -kBaryEps || u + v > 1.0f + kBaryEps) {
            return;
        }

        const float t = GfDot(e2, qvec) * invDet;
        const double td = static_cast<double>(t);
        if (t >= 0.0f && (result.hit ? (td < result.t) : (td <= maxT))) {
            result.t = td;
            result.localNormal = GfCross(e1, e2);
            result.hit = true;
        }
    };

    if (mesh.topology == MeshTopologyKind::AllTriangles) {
        for (size_t f = faceBegin; f < faceEnd; ++f) {
            const size_t off = f * 3;
            testTriangle(indices[off], indices[off + 1], indices[off + 2]);
        }
        return result;
    }

    if (mesh.topology == MeshTopologyKind::AllQuads) {
        for (size_t f = faceBegin; f < faceEnd; ++f) {
            const size_t off = f * 4;
            const int i0 = indices[off];
            const int i1 = indices[off + 1];
            const int i2 = indices[off + 2];
            const int i3 = indices[off + 3];
            testTriangle(i0, i1, i2);
            testTriangle(i0, i2, i3);
        }
        return result;
    }

    size_t offset = 0;
    for (size_t f = 0; f < faceBegin; ++f) {
        const int c = counts[f];
        if (c <= 0 || static_cast<size_t>(c) > indexCount - offset) {
            return result;
        }
        offset += static_cast<size_t>(c);
    }

    for (size_t f = faceBegin; f < faceEnd; ++f) {
        const int count = counts[f];
        if (count <= 0 || static_cast<size_t>(count) > indexCount - offset) {
            break;
        }
        if (count >= 3 && (!hasHoles || !mesh.holeMask[f])) {
            const int* faceIdx = indices + offset;
            bool faceValid = true;
            for (int k = 0; k < count; ++k) {
                if (static_cast<uint32_t>(faceIdx[k]) >= pointCount) {
                    faceValid = false;
                    break;
                }
            }
            if (faceValid) {
                ForEachSimpleTriangle(faceIdx, count, testTriangle);
            }
        }
        offset += static_cast<size_t>(count);
    }

    return result;
}

// Requires AVX2. 8 三角形パケットに対する Möller-Trumbore 交差判定の状態。
struct Avx2TriangleIntersector
{
    __m256 ox, oy, oz;
    __m256 dx, dy, dz;
    __m256 detEps, baryMin, baryMax, zero, absMask, signMask;
    __m256 bestT;
    double maxT;
    TriangleHit result;

    Avx2TriangleIntersector(const GfVec3f& localOrigin, const GfVec3f& localDir, double maxTIn)
        : ox(_mm256_set1_ps(localOrigin[0]))
        , oy(_mm256_set1_ps(localOrigin[1]))
        , oz(_mm256_set1_ps(localOrigin[2]))
        , dx(_mm256_set1_ps(localDir[0]))
        , dy(_mm256_set1_ps(localDir[1]))
        , dz(_mm256_set1_ps(localDir[2]))
        , detEps(_mm256_set1_ps(1e-12f))
        , baryMin(_mm256_set1_ps(-1e-6f))
        , baryMax(_mm256_set1_ps(1.0f + 1e-6f))
        , zero(_mm256_setzero_ps())
        , absMask(_mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF)))
        , signMask(_mm256_castsi256_ps(_mm256_set1_epi32(static_cast<int>(0x80000000u))))
        , maxT(maxTIn)
    {
        result.t = maxTIn;
        const float maxTFloat = std::isinf(maxTIn)
            ? std::numeric_limits<float>::infinity()
            : std::nextafter(static_cast<float>(maxTIn), std::numeric_limits<float>::infinity());
        bestT = _mm256_set1_ps(maxTFloat);
    }

    inline void TestPacket(const TrianglePacket8& pkt)
    {
        const __m256 e2x = _mm256_load_ps(pkt.e2x);
        const __m256 e2y = _mm256_load_ps(pkt.e2y);
        const __m256 e2z = _mm256_load_ps(pkt.e2z);

        // pvec = cross(localDir, e2)
        const __m256 px = _mm256_sub_ps(_mm256_mul_ps(dy, e2z), _mm256_mul_ps(dz, e2y));
        const __m256 py = _mm256_sub_ps(_mm256_mul_ps(dz, e2x), _mm256_mul_ps(dx, e2z));
        const __m256 pz = _mm256_sub_ps(_mm256_mul_ps(dx, e2y), _mm256_mul_ps(dy, e2x));

        const __m256 e1x = _mm256_load_ps(pkt.e1x);
        const __m256 e1y = _mm256_load_ps(pkt.e1y);
        const __m256 e1z = _mm256_load_ps(pkt.e1z);

        // det = dot(e1, pvec)
        const __m256 det = _mm256_add_ps(
            _mm256_mul_ps(e1x, px),
            _mm256_add_ps(_mm256_mul_ps(e1y, py), _mm256_mul_ps(e1z, pz)));
        const __m256 absDet = _mm256_and_ps(det, absMask);
        __m256 mask = _mm256_cmp_ps(absDet, detEps, _CMP_GE_OQ);
        if (_mm256_movemask_ps(mask) == 0) {
            return;
        }

        // tvec = localOrigin - v0
        const __m256 tx = _mm256_sub_ps(ox, _mm256_load_ps(pkt.v0x));
        const __m256 ty = _mm256_sub_ps(oy, _mm256_load_ps(pkt.v0y));
        const __m256 tz = _mm256_sub_ps(oz, _mm256_load_ps(pkt.v0z));

        // 除算を避けるため det の符号を揃えて重心座標 u を判定する。
        const __m256 signBit = _mm256_and_ps(det, signMask);
        const __m256 uNum = _mm256_add_ps(
            _mm256_mul_ps(tx, px),
            _mm256_add_ps(_mm256_mul_ps(ty, py), _mm256_mul_ps(tz, pz)));
        const __m256 signedU = _mm256_xor_ps(uNum, signBit);
        const __m256 baryMinScaled = _mm256_mul_ps(baryMin, absDet);
        const __m256 baryMaxScaled = _mm256_mul_ps(baryMax, absDet);

        mask = _mm256_and_ps(mask, _mm256_cmp_ps(signedU, baryMinScaled, _CMP_GE_OQ));
        mask = _mm256_and_ps(mask, _mm256_cmp_ps(signedU, baryMaxScaled, _CMP_LE_OQ));
        if (_mm256_movemask_ps(mask) == 0) {
            return;
        }

        // qvec = cross(tvec, e1)
        const __m256 qx = _mm256_sub_ps(_mm256_mul_ps(ty, e1z), _mm256_mul_ps(tz, e1y));
        const __m256 qy = _mm256_sub_ps(_mm256_mul_ps(tz, e1x), _mm256_mul_ps(tx, e1z));
        const __m256 qz = _mm256_sub_ps(_mm256_mul_ps(tx, e1y), _mm256_mul_ps(ty, e1x));

        const __m256 vNum = _mm256_add_ps(
            _mm256_mul_ps(dx, qx),
            _mm256_add_ps(_mm256_mul_ps(dy, qy), _mm256_mul_ps(dz, qz)));
        const __m256 signedV = _mm256_xor_ps(vNum, signBit);

        mask = _mm256_and_ps(mask, _mm256_cmp_ps(signedV, baryMinScaled, _CMP_GE_OQ));
        mask = _mm256_and_ps(mask, _mm256_cmp_ps(_mm256_add_ps(signedU, signedV), baryMaxScaled, _CMP_LE_OQ));
        if (_mm256_movemask_ps(mask) == 0) {
            return;
        }

        // u, v を通過したレーンがある場合のみ t = dot(e2, qvec) / det を計算する。
        const __m256 tNum = _mm256_add_ps(
            _mm256_mul_ps(e2x, qx),
            _mm256_add_ps(_mm256_mul_ps(e2y, qy), _mm256_mul_ps(e2z, qz)));
        const __m256 tVec = _mm256_div_ps(tNum, det);

        mask = _mm256_and_ps(mask, _mm256_cmp_ps(tVec, zero, _CMP_GE_OQ));
        mask = _mm256_and_ps(mask, _mm256_cmp_ps(tVec, bestT, _CMP_LE_OQ));
        const int hitMask = _mm256_movemask_ps(mask);
        if (hitMask != 0) {
            alignas(32) float tVals[8];
            _mm256_store_ps(tVals, tVec);
            for (int lane = 0; lane < 8; ++lane) {
                if ((hitMask & (1 << lane)) == 0) {
                    continue;
                }
                const double td = static_cast<double>(tVals[lane]);
                if (result.hit ? (td < result.t) : (td <= maxT)) {
                    result.t = td;
                    const GfVec3f e1(pkt.e1x[lane], pkt.e1y[lane], pkt.e1z[lane]);
                    const GfVec3f e2(pkt.e2x[lane], pkt.e2y[lane], pkt.e2z[lane]);
                    result.localNormal = GfCross(e1, e2);
                    result.hit = true;
                    bestT = _mm256_set1_ps(tVals[lane]);
                }
            }
        }
    }
};

// Requires AVX2. VtArray から都度 8 三角形ずつパックして Möller-Trumbore 交差判定を行う。
static TriangleHit IntersectMeshFacesAVX2(
    const CachedMesh& mesh,
    const GfVec3f& localOrigin,
    const GfVec3f& localDir,
    size_t faceBegin,
    size_t faceEnd,
    double maxT)
{
    if (faceBegin >= faceEnd) {
        TriangleHit empty;
        empty.t = maxT;
        return empty;
    }

    Avx2TriangleIntersector intersector(localOrigin, localDir, maxT);
    const GfVec3f* points = mesh.points.cdata();
    const int* indices = mesh.faceVertexIndices.cdata();
    TrianglePacket8 pkt;

    if (mesh.topology == MeshTopologyKind::AllTriangles) {
        size_t f = faceBegin;
        for (; f + 8 <= faceEnd; f += 8) {
            for (int lane = 0; lane < 8; ++lane) {
                const size_t off = (f + lane) * 3;
                const GfVec3f& v0 = points[indices[off]];
                const GfVec3f e1 = points[indices[off + 1]] - v0;
                const GfVec3f e2 = points[indices[off + 2]] - v0;
                pkt.v0x[lane] = v0[0]; pkt.v0y[lane] = v0[1]; pkt.v0z[lane] = v0[2];
                pkt.e1x[lane] = e1[0]; pkt.e1y[lane] = e1[1]; pkt.e1z[lane] = e1[2];
                pkt.e2x[lane] = e2[0]; pkt.e2y[lane] = e2[1]; pkt.e2z[lane] = e2[2];
            }
            intersector.TestPacket(pkt);
        }
        if (f < faceEnd) {
            pkt = TrianglePacket8{};
            int lane = 0;
            for (; f < faceEnd; ++f, ++lane) {
                const size_t off = f * 3;
                const GfVec3f& v0 = points[indices[off]];
                const GfVec3f e1 = points[indices[off + 1]] - v0;
                const GfVec3f e2 = points[indices[off + 2]] - v0;
                pkt.v0x[lane] = v0[0]; pkt.v0y[lane] = v0[1]; pkt.v0z[lane] = v0[2];
                pkt.e1x[lane] = e1[0]; pkt.e1y[lane] = e1[1]; pkt.e1z[lane] = e1[2];
                pkt.e2x[lane] = e2[0]; pkt.e2y[lane] = e2[1]; pkt.e2z[lane] = e2[2];
            }
            intersector.TestPacket(pkt);
        }
        _mm256_zeroupper();
        return intersector.result;
    }

    if (mesh.topology == MeshTopologyKind::AllQuads) {
        // 4 quad = 8 三角形を 1 パケットとして処理する。
        size_t f = faceBegin;
        for (; f + 4 <= faceEnd; f += 4) {
            for (int q = 0; q < 4; ++q) {
                const size_t off = (f + q) * 4;
                const GfVec3f& v0 = points[indices[off]];
                const GfVec3f e01 = points[indices[off + 1]] - v0;
                const GfVec3f e02 = points[indices[off + 2]] - v0;
                const GfVec3f e03 = points[indices[off + 3]] - v0;
                const int l0 = q * 2;
                const int l1 = l0 + 1;
                pkt.v0x[l0] = v0[0]; pkt.v0y[l0] = v0[1]; pkt.v0z[l0] = v0[2];
                pkt.e1x[l0] = e01[0]; pkt.e1y[l0] = e01[1]; pkt.e1z[l0] = e01[2];
                pkt.e2x[l0] = e02[0]; pkt.e2y[l0] = e02[1]; pkt.e2z[l0] = e02[2];
                pkt.v0x[l1] = v0[0]; pkt.v0y[l1] = v0[1]; pkt.v0z[l1] = v0[2];
                pkt.e1x[l1] = e02[0]; pkt.e1y[l1] = e02[1]; pkt.e1z[l1] = e02[2];
                pkt.e2x[l1] = e03[0]; pkt.e2y[l1] = e03[1]; pkt.e2z[l1] = e03[2];
            }
            intersector.TestPacket(pkt);
        }
        if (f < faceEnd) {
            pkt = TrianglePacket8{};
            int lane = 0;
            for (; f < faceEnd; ++f) {
                const size_t off = f * 4;
                const GfVec3f& v0 = points[indices[off]];
                const GfVec3f e01 = points[indices[off + 1]] - v0;
                const GfVec3f e02 = points[indices[off + 2]] - v0;
                const GfVec3f e03 = points[indices[off + 3]] - v0;
                pkt.v0x[lane] = v0[0]; pkt.v0y[lane] = v0[1]; pkt.v0z[lane] = v0[2];
                pkt.e1x[lane] = e01[0]; pkt.e1y[lane] = e01[1]; pkt.e1z[lane] = e01[2];
                pkt.e2x[lane] = e02[0]; pkt.e2y[lane] = e02[1]; pkt.e2z[lane] = e02[2];
                ++lane;
                pkt.v0x[lane] = v0[0]; pkt.v0y[lane] = v0[1]; pkt.v0z[lane] = v0[2];
                pkt.e1x[lane] = e02[0]; pkt.e1y[lane] = e02[1]; pkt.e1z[lane] = e02[2];
                pkt.e2x[lane] = e03[0]; pkt.e2y[lane] = e03[1]; pkt.e2z[lane] = e03[2];
                ++lane;
            }
            intersector.TestPacket(pkt);
        }
        _mm256_zeroupper();
        return intersector.result;
    }

    // 混在ポリゴン / 穴あり Mesh 向け汎用パス
    const int* counts = mesh.faceVertexCounts.cdata();
    const size_t indexCount = mesh.faceVertexIndices.size();
    const uint32_t pointCount = static_cast<uint32_t>(mesh.points.size());
    const bool hasHoles = !mesh.holeMask.empty();

    size_t offset = 0;
    for (size_t f = 0; f < faceBegin; ++f) {
        const int c = counts[f];
        if (c <= 0 || static_cast<size_t>(c) > indexCount - offset) {
            _mm256_zeroupper();
            return intersector.result;
        }
        offset += static_cast<size_t>(c);
    }

    int lane = 0;
    auto pushTriangle = [&](int i0, int i1, int i2) {
        const GfVec3f& v0 = points[i0];
        const GfVec3f e1 = points[i1] - v0;
        const GfVec3f e2 = points[i2] - v0;
        pkt.v0x[lane] = v0[0]; pkt.v0y[lane] = v0[1]; pkt.v0z[lane] = v0[2];
        pkt.e1x[lane] = e1[0]; pkt.e1y[lane] = e1[1]; pkt.e1z[lane] = e1[2];
        pkt.e2x[lane] = e2[0]; pkt.e2y[lane] = e2[1]; pkt.e2z[lane] = e2[2];
        ++lane;
        if (lane == 8) {
            intersector.TestPacket(pkt);
            lane = 0;
        }
    };

    for (size_t f = faceBegin; f < faceEnd; ++f) {
        const int count = counts[f];
        if (count <= 0 || static_cast<size_t>(count) > indexCount - offset) {
            break;
        }
        if (count >= 3 && (!hasHoles || !mesh.holeMask[f])) {
            const int* faceIdx = indices + offset;
            bool faceValid = true;
            for (int k = 0; k < count; ++k) {
                if (static_cast<uint32_t>(faceIdx[k]) >= pointCount) {
                    faceValid = false;
                    break;
                }
            }
            if (faceValid) {
                ForEachSimpleTriangle(faceIdx, count, pushTriangle);
            }
        }
        offset += static_cast<size_t>(count);
    }

    if (lane > 0) {
        for (int l = lane; l < 8; ++l) {
            pkt.v0x[l] = pkt.v0y[l] = pkt.v0z[l] = 0.0f;
            pkt.e1x[l] = pkt.e1y[l] = pkt.e1z[l] = 0.0f;
            pkt.e2x[l] = pkt.e2y[l] = pkt.e2z[l] = 0.0f;
        }
        intersector.TestPacket(pkt);
    }

    _mm256_zeroupper();
    return intersector.result;
}

// 参考用スカラー実装（元のワールド AABB ブロードフェーズ）
[[maybe_unused]] static void CollectCandidatesScalar(
    const PrecomputedRay& preRay,
    const std::vector<MeshInstance>& instances,
    std::vector<RaycastCandidate>& outCandidates)
{
    const double infT = std::numeric_limits<double>::infinity();

    for (size_t i = 0; i < instances.size(); ++i) {
        double enterT = 0.0;
        if (IntersectRayRangeD(preRay, instances[i].worldBounds, infT, enterT)) {
            outCandidates.push_back(RaycastCandidate{ i, enterT });
        }
    }
}

// Requires AVX2. 4 インスタンス同時にワールド AABB スラブ判定を行う。
static void CollectCandidatesAVX2(
    const PrecomputedRay& preRay,
    size_t instanceCount,
    const std::vector<BoundsPacket4>& boundsPackets,
    std::vector<RaycastCandidate>& outCandidates)
{
    if (boundsPackets.empty()) {
        return;
    }

    const __m256d ox = _mm256_set1_pd(preRay.origin[0]);
    const __m256d oy = _mm256_set1_pd(preRay.origin[1]);
    const __m256d oz = _mm256_set1_pd(preRay.origin[2]);
    const __m256d invX = _mm256_set1_pd(preRay.invDir[0]);
    const __m256d invY = _mm256_set1_pd(preRay.invDir[1]);
    const __m256d invZ = _mm256_set1_pd(preRay.invDir[2]);
    const __m256d zero = _mm256_setzero_pd();
    const __m256d inf = _mm256_set1_pd(std::numeric_limits<double>::infinity());
    const __m256d allTrue = _mm256_cmp_pd(zero, zero, _CMP_EQ_OQ);

    const size_t packetCount = boundsPackets.size();

    for (size_t p = 0; p < packetCount; ++p) {
        const size_t baseIdx = p * 4;
        const size_t laneCount = std::min<size_t>(4, instanceCount - baseIdx);
        const int activeMask = (1 << laneCount) - 1;

        const BoundsPacket4& pkt = boundsPackets[p];
        __m256d tMin = zero;
        __m256d tMax = inf;
        __m256d valid = allTrue;

        // X 軸
        {
            const __m256d bMin = _mm256_load_pd(pkt.minX);
            const __m256d bMax = _mm256_load_pd(pkt.maxX);
            if (preRay.isParallel[0]) {
                valid = _mm256_and_pd(valid, _mm256_cmp_pd(ox, bMin, _CMP_GE_OQ));
                valid = _mm256_and_pd(valid, _mm256_cmp_pd(ox, bMax, _CMP_LE_OQ));
            }
            else {
                const __m256d t0 = _mm256_mul_pd(_mm256_sub_pd(bMin, ox), invX);
                const __m256d t1 = _mm256_mul_pd(_mm256_sub_pd(bMax, ox), invX);
                tMin = _mm256_max_pd(tMin, _mm256_min_pd(t0, t1));
                tMax = _mm256_min_pd(tMax, _mm256_max_pd(t0, t1));
            }
        }
        // Y 軸
        {
            const __m256d bMin = _mm256_load_pd(pkt.minY);
            const __m256d bMax = _mm256_load_pd(pkt.maxY);
            if (preRay.isParallel[1]) {
                valid = _mm256_and_pd(valid, _mm256_cmp_pd(oy, bMin, _CMP_GE_OQ));
                valid = _mm256_and_pd(valid, _mm256_cmp_pd(oy, bMax, _CMP_LE_OQ));
            }
            else {
                const __m256d t0 = _mm256_mul_pd(_mm256_sub_pd(bMin, oy), invY);
                const __m256d t1 = _mm256_mul_pd(_mm256_sub_pd(bMax, oy), invY);
                tMin = _mm256_max_pd(tMin, _mm256_min_pd(t0, t1));
                tMax = _mm256_min_pd(tMax, _mm256_max_pd(t0, t1));
            }
        }
        // Z 軸
        {
            const __m256d bMin = _mm256_load_pd(pkt.minZ);
            const __m256d bMax = _mm256_load_pd(pkt.maxZ);
            if (preRay.isParallel[2]) {
                valid = _mm256_and_pd(valid, _mm256_cmp_pd(oz, bMin, _CMP_GE_OQ));
                valid = _mm256_and_pd(valid, _mm256_cmp_pd(oz, bMax, _CMP_LE_OQ));
            }
            else {
                const __m256d t0 = _mm256_mul_pd(_mm256_sub_pd(bMin, oz), invZ);
                const __m256d t1 = _mm256_mul_pd(_mm256_sub_pd(bMax, oz), invZ);
                tMin = _mm256_max_pd(tMin, _mm256_min_pd(t0, t1));
                tMax = _mm256_min_pd(tMax, _mm256_max_pd(t0, t1));
            }
        }

        valid = _mm256_and_pd(valid, _mm256_cmp_pd(tMin, tMax, _CMP_LE_OQ));
        const int hitMask = _mm256_movemask_pd(valid) & activeMask;
        if (hitMask != 0) {
            alignas(32) double enterTs[4];
            _mm256_store_pd(enterTs, tMin);
            for (size_t lane = 0; lane < laneCount; ++lane) {
                if (hitMask & (1 << lane)) {
                    outCandidates.push_back(RaycastCandidate{ baseIdx + lane, enterTs[lane] });
                }
            }
        }
    }

    _mm256_zeroupper();
}

class RaycastContext final : public IRaycastContext
{
public:
    void Build(
        const UsdStage& stage,
        UsdTimeCode time,
        std::span<const SdfPath> ignorePaths,
        std::span<const TfToken> includedPurposes)
    {
        meshes.clear();
        instances.clear();
        worldBoundsPackets.clear();

        const UsdPrim pseudoRoot = stage.GetPseudoRoot();
        if (!pseudoRoot) {
            return;
        }

        const std::array<TfToken, 2> defaultPurposes{
            UsdGeomTokens->default_,
            UsdGeomTokens->render,
        };
        const std::span<const TfToken> effectivePurposes =
            includedPurposes.empty() ? std::span<const TfToken>(defaultPurposes) : includedPurposes;

        BuilderState state(stage, time, ignorePaths, effectivePurposes, instances);
        std::vector<UsdGeomImageable::PurposeInfo> purposeStack;
        purposeStack.reserve(32);
        purposeStack.emplace_back(UsdGeomTokens->default_, false);

        UsdPrimRange range = UsdPrimRange::PreAndPostVisit(pseudoRoot, UsdTraverseInstanceProxies());
        for (auto it = range.begin(); it != range.end(); ++it) {
            if (it.IsPostVisit()) {
                purposeStack.pop_back();
                continue;
            }

            const UsdPrim& prim = *it;
            const UsdGeomImageable::PurposeInfo& parentPurpose = purposeStack.back();
            if (prim.IsPseudoRoot()) {
                purposeStack.push_back(parentPurpose);
                continue;
            }

            const UsdGeomImageable::PurposeInfo currentPurpose = ComputePrimPurposeInfo(prim, parentPurpose);
            purposeStack.push_back(currentPurpose);

            if (IsPathIgnored(prim.GetPath(), ignorePaths) || IsPrimLocallyInvisible(prim, time)) {
                it.PruneChildren();
                continue;
            }

            if (const UsdSkelRoot skelRoot{ prim }) {
                state.EnsureSkelRootPopulated(skelRoot);
            }

            if (const UsdGeomPointInstancer instancer{ prim }) {
                // PointInstancer の子孫はプロトタイプ定義なので直接の走査対象から除外する。
                it.PruneChildren();
                const GfMatrix4d instancerToWorld = state.xformCache.GetLocalToWorldTransform(prim);
                state.CollectPointInstancer(instancer, instancerToWorld, currentPurpose, 0);
            }
            else if (const UsdGeomMesh mesh{ prim }) {
                if (!IsPurposeIncluded(currentPurpose.purpose, effectivePurposes)) {
                    continue;
                }
                const MeshSkinningBinding* skinning = state.FindSkinningBinding(prim.GetPath());
                const SdfPath cacheKey = skinning ? prim.GetPath() : ResolveMeshCacheKey(prim);
                const size_t meshIndex = state.RegisterMesh(mesh, cacheKey, skinning);
                MeshInstance inst;
                inst.meshIndex = meshIndex;
                inst.meshToWorld = state.xformCache.GetLocalToWorldTransform(prim);
                if (skinning && skinning->hasJointInfluences) {
                    if (const UsdPrim skelPrim = stage.GetPrimAtPath(skinning->skeletonPath)) {
                        inst.skelToWorld = state.xformCache.GetLocalToWorldTransform(skelPrim);
                        inst.hasSkelToWorld = true;
                    }
                }
                inst.primPath = prim.GetPath();
                instances.push_back(std::move(inst));
            }
        }

        // 各バインド済み Skeleton のスキニング行列・ブレンドシェイプウェイトを並列計算する。
        const size_t skeletonCount = state.skeletons.size();
        if (skeletonCount > 0) {
            WorkParallelForN(skeletonCount, [&](size_t begin, size_t end) {
                for (size_t i = begin; i < end; ++i) {
                    SkeletonSkinningData& skel = state.skeletons[i];
                    if (!skel.used) {
                        continue;
                    }
                    skel.hasSkinningXforms =
                        skel.skelQuery.ComputeSkinningTransforms(&skel.skinningXforms, time) &&
                        !skel.skinningXforms.empty();
                    if (const UsdSkelAnimQuery animQuery = skel.skelQuery.GetAnimQuery()) {
                        skel.hasBlendShapeWeights =
                            animQuery.ComputeBlendShapeWeights(&skel.animBlendShapeWeights, time);
                    }
                }
            }, 1);
        }

        // 各共有 Mesh の VtArray 参照取得・スキニング適用・トポロジ検証・ローカル AABB 計算を並列実行する。
        const size_t meshCount = state.sourceMeshes.size();
        meshes.resize(meshCount);
        WorkParallelForN(meshCount, [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                BuildCachedMesh(state.sourceMeshes[i], state.skeletons, time, meshes[i]);
            }
        }, 1);

        // 各インスタンスの最終ワールド変換・逆行列・法線変換行列・ワールド AABB を並列計算する。
        const size_t instanceCount = instances.size();
        WorkParallelForN(instanceCount, [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                MeshInstance& inst = instances[i];
                const CachedMesh& mesh = meshes[inst.meshIndex];
                if (!mesh.valid) {
                    continue;
                }
                if (inst.hasSkelToWorld) {
                    if (mesh.isSkinnedToSkeletonSpace) {
                        inst.meshToWorld = inst.skelToWorld;
                    }
                    else if (mesh.hasRigidSkinTransform) {
                        inst.meshToWorld = mesh.rigidSkinTransform * inst.skelToWorld;
                    }
                }
                double det = 0.0;
                inst.worldToLocal = inst.meshToWorld.GetInverse(&det);
                if (!std::isfinite(det) || std::abs(det) <= 1e-18) {
                    continue;
                }
                inst.normalMatrix = inst.worldToLocal.GetTranspose();
                inst.worldBounds = ComputeWorldBounds(mesh.localBounds, inst.meshToWorld);
                inst.valid = !inst.worldBounds.IsEmpty();
            }
        });

        instances.erase(
            std::remove_if(instances.begin(), instances.end(), [](const MeshInstance& inst) { return !inst.valid; }),
            instances.end());

        // AVX2 ブロードフェーズ用に 4 インスタンス単位のワールド AABB パケットを構築する。
        const size_t validInstanceCount = instances.size();
        const size_t boundsPacketCount = (validInstanceCount + 3) / 4;
        worldBoundsPackets.assign(boundsPacketCount, BoundsPacket4{});
        constexpr double kBoundEps = 1e-6;
        for (size_t p = 0; p < boundsPacketCount; ++p) {
            BoundsPacket4& pkt = worldBoundsPackets[p];
            const size_t baseIdx = p * 4;
            const size_t laneCount = std::min<size_t>(4, validInstanceCount - baseIdx);
            for (size_t lane = 0; lane < laneCount; ++lane) {
                const GfRange3d& r = instances[baseIdx + lane].worldBounds;
                const GfVec3d& minPt = r.GetMin();
                const GfVec3d& maxPt = r.GetMax();
                pkt.minX[lane] = minPt[0] - kBoundEps;
                pkt.minY[lane] = minPt[1] - kBoundEps;
                pkt.minZ[lane] = minPt[2] - kBoundEps;
                pkt.maxX[lane] = maxPt[0] + kBoundEps;
                pkt.maxY[lane] = maxPt[1] + kBoundEps;
                pkt.maxZ[lane] = maxPt[2] + kBoundEps;
            }
        }
    }

    bool Raycast(const GfRay& ray, RaycastHit& dst) const override
    {
        const GfVec3d rayOrigin = ray.GetStartPoint();
        const GfVec3d rayDir = ray.GetDirection();
        if (instances.empty() ||
            rayDir.GetLengthSq() <= 0.0 ||
            !std::isfinite(rayDir[0]) || !std::isfinite(rayDir[1]) || !std::isfinite(rayDir[2]) ||
            !std::isfinite(rayOrigin[0]) || !std::isfinite(rayOrigin[1]) || !std::isfinite(rayOrigin[2])) {
            return false;
        }

        const PrecomputedRay preRay = MakePrecomputedRay(rayOrigin, rayDir);

        std::vector<RaycastCandidate> candidates;
        const double infT = std::numeric_limits<double>::infinity();
        CollectCandidatesAVX2(preRay, instances.size(), worldBoundsPackets, candidates);

        if (candidates.empty()) {
            return false;
        }

        if (candidates.size() > 1) {
            std::sort(candidates.begin(), candidates.end(), [](const RaycastCandidate& a, const RaycastCandidate& b) {
                if (a.enterT != b.enterT) {
                    return a.enterT < b.enterT;
                }
                return a.instanceArrayIndex < b.instanceArrayIndex;
            });
        }

        struct InstanceHit
        {
            double t = std::numeric_limits<double>::infinity();
            GfVec3f localNormal{ 0.0f, 0.0f, 0.0f };
            size_t instanceArrayIndex = 0;
            bool hit = false;
        };

        auto isBetter = [](const InstanceHit& a, const InstanceHit& b) {
            if (!a.hit) return false;
            if (!b.hit) return true;
            if (a.t != b.t) return a.t < b.t;
            return a.instanceArrayIndex < b.instanceArrayIndex;
        };

        InstanceHit best;
        if (candidates.size() == 1) {
            const size_t instIdx = candidates[0].instanceArrayIndex;
            const MeshInstance& inst = instances[instIdx];
            const CachedMesh& mesh = meshes[inst.meshIndex];
            const GfVec3d localOriginD = inst.worldToLocal.Transform(rayOrigin);
            const GfVec3d localDirD = inst.worldToLocal.TransformDir(rayDir);
            if (IntersectRayRangeF(localOriginD, localDirD, mesh.localBounds, infT)) {
                const GfVec3f localOrigin(localOriginD);
                const GfVec3f localDir(localDirD);
                const size_t faceCount = mesh.faceVertexCounts.size();
                const bool canParallelFaces =
                    (mesh.topology == MeshTopologyKind::AllTriangles && faceCount >= 8192) ||
                    (mesh.topology == MeshTopologyKind::AllQuads && faceCount >= 4096);
                TriangleHit triHit;
                if (canParallelFaces) {
                    const size_t grainSize = (mesh.topology == MeshTopologyKind::AllQuads) ? 1024 : 2048;
                    std::atomic<double> sharedBestT(infT);
                    triHit = WorkParallelReduceN(
                        TriangleHit{},
                        faceCount,
                        [&](size_t begin, size_t end, const TriangleHit& init) {
                            const double limit = std::min(init.t, sharedBestT.load(std::memory_order_relaxed));
                            TriangleHit local = IntersectMeshFacesAVX2(mesh, localOrigin, localDir, begin, end, limit);
                            if (local.hit) {
                                double prev = sharedBestT.load(std::memory_order_relaxed);
                                while (local.t < prev && !sharedBestT.compare_exchange_weak(prev, local.t, std::memory_order_relaxed)) {
                                }
                            }
                            return (local.hit && (!init.hit || local.t < init.t)) ? local : init;
                        },
                        [](const TriangleHit& a, const TriangleHit& b) {
                            if (!a.hit) return b;
                            if (!b.hit) return a;
                            return a.t <= b.t ? a : b;
                        },
                        grainSize);
                }
                else {
                    triHit = IntersectMeshFacesAVX2(mesh, localOrigin, localDir, 0, faceCount, infT);
                }
                if (triHit.hit) {
                    best.hit = true;
                    best.t = triHit.t;
                    best.localNormal = triHit.localNormal;
                    best.instanceArrayIndex = instIdx;
                }
            }
        }
        else {
            // 候補 Mesh 毎に並列で交差判定し、最短距離を atomic で共有して奥の候補を枝刈りする。
            std::atomic<double> sharedBestT(infT);
            best = WorkParallelReduceN(
                InstanceHit{},
                candidates.size(),
                [&](size_t begin, size_t end, const InstanceHit& init) {
                    InstanceHit localBest = init;
                    for (size_t c = begin; c < end; ++c) {
                        const RaycastCandidate& cand = candidates[c];
                        const double currentLimit = std::min(
                            localBest.t,
                            sharedBestT.load(std::memory_order_relaxed));
                        if (cand.enterT > currentLimit) {
                            continue;
                        }

                        const MeshInstance& inst = instances[cand.instanceArrayIndex];
                        const CachedMesh& mesh = meshes[inst.meshIndex];
                        const GfVec3d localOriginD = inst.worldToLocal.Transform(rayOrigin);
                        const GfVec3d localDirD = inst.worldToLocal.TransformDir(rayDir);
                        if (!IntersectRayRangeF(localOriginD, localDirD, mesh.localBounds, currentLimit)) {
                            continue;
                        }

                        const GfVec3f localOrigin(localOriginD);
                        const GfVec3f localDir(localDirD);
                        const TriangleHit triHit = IntersectMeshFacesAVX2(
                            mesh, localOrigin, localDir, 0, mesh.faceVertexCounts.size(), currentLimit);
                        if (triHit.hit) {
                            InstanceHit candidateHit;
                            candidateHit.hit = true;
                            candidateHit.t = triHit.t;
                            candidateHit.localNormal = triHit.localNormal;
                            candidateHit.instanceArrayIndex = cand.instanceArrayIndex;
                            if (isBetter(candidateHit, localBest)) {
                                localBest = candidateHit;
                                double prev = sharedBestT.load(std::memory_order_relaxed);
                                while (localBest.t < prev && !sharedBestT.compare_exchange_weak(prev, localBest.t, std::memory_order_relaxed)) {
                                }
                            }
                        }
                    }
                    return localBest;
                },
                [&](const InstanceHit& a, const InstanceHit& b) {
                    return isBetter(a, b) ? a : b;
                },
                1);
        }

        if (!best.hit) {
            return false;
        }

        const MeshInstance& hitInst = instances[best.instanceArrayIndex];
        const CachedMesh& hitMesh = meshes[hitInst.meshIndex];
        GfVec3d localNormal = GfVec3d(best.localNormal);
        if (hitMesh.isLeftHanded) {
            localNormal = -localNormal;
        }
        GfVec3d worldNormal = hitInst.normalMatrix.TransformDir(localNormal);
        worldNormal.Normalize();

        dst.position = GfVec3f(ray.GetPoint(best.t));
        dst.normal = GfVec3f(worldNormal);
        dst.distance = static_cast<float>(best.t);
        dst.primPath = hitInst.primPath;
        dst.instancerPath = hitInst.instancerPath;
        dst.instanceIndex = hitInst.instanceIndex;
        return true;
    }

private:
    static constexpr int kMaxInstancerDepth = 16;

    struct BuilderState
    {
        BuilderState(
            const UsdStage& stage,
            UsdTimeCode time,
            std::span<const SdfPath> ignorePaths,
            std::span<const TfToken> includedPurposes,
            std::vector<MeshInstance>& instances)
            : stage(stage)
            , time(time)
            , ignorePaths(ignorePaths)
            , includedPurposes(includedPurposes)
            , xformCache(time)
            , instances(instances)
        {
        }

        void EnsureSkelRootPopulated(const UsdSkelRoot& skelRoot)
        {
            if (!skelRoot) {
                return;
            }
            const SdfPath rootPath = skelRoot.GetPath();
            if (!populatedSkelRoots.insert(rootPath).second) {
                return;
            }

            const auto predicate = UsdTraverseInstanceProxies(UsdPrimIsActive && UsdPrimIsDefined && UsdPrimIsLoaded);
            skelCache.Populate(skelRoot, predicate);

            std::vector<UsdSkelBinding> bindings;
            if (!skelCache.ComputeSkelBindings(skelRoot, &bindings, predicate)) {
                return;
            }

            for (const UsdSkelBinding& binding : bindings) {
                const UsdSkelSkeleton& skel = binding.GetSkeleton();
                const UsdSkelSkeletonQuery skelQuery = skelCache.GetSkelQuery(skel);
                if (!skelQuery.IsValid()) {
                    continue;
                }

                const SdfPath skelPath = skel.GetPath();
                size_t skelIndex = std::numeric_limits<size_t>::max();

                for (const UsdSkelSkinningQuery& sq : binding.GetSkinningTargets()) {
                    const UsdPrim& targetPrim = sq.GetPrim();
                    if (!targetPrim || !targetPrim.IsA<UsdGeomMesh>() ||
                        IsPathIgnored(targetPrim.GetPath(), ignorePaths)) {
                        continue;
                    }
                    const bool hasJoints = sq.HasJointInfluences();
                    const bool hasBlend = sq.HasBlendShapes();
                    if (!hasJoints && !hasBlend) {
                        continue;
                    }

                    if (skelIndex == std::numeric_limits<size_t>::max()) {
                        auto [skelIt, skelInserted] = skeletonIndexByPath.try_emplace(skelPath, skeletons.size());
                        if (skelInserted) {
                            SkeletonSkinningData data;
                            data.skelQuery = skelQuery;
                            skeletons.push_back(std::move(data));
                        }
                        skelIndex = skelIt->second;
                    }

                    MeshSkinningBinding mb;
                    mb.skinningQuery = sq;
                    mb.skeletonIndex = skelIndex;
                    mb.skeletonPath = skelPath;
                    mb.hasJointInfluences = hasJoints;
                    mb.isRigid = hasJoints && sq.IsRigidlyDeformed();
                    mb.hasBlendShapes = hasBlend;
                    skinningBindingsByMeshPath[targetPrim.GetPath()] = std::move(mb);
                }
            }
        }

        const MeshSkinningBinding* FindSkinningBinding(const SdfPath& meshPath) const
        {
            if (skinningBindingsByMeshPath.empty()) {
                return nullptr;
            }
            const auto it = skinningBindingsByMeshPath.find(meshPath);
            return it != skinningBindingsByMeshPath.end() ? &it->second : nullptr;
        }

        size_t RegisterMesh(const UsdGeomMesh& mesh, const SdfPath& cacheKey, const MeshSkinningBinding* skinning)
        {
            auto [it, inserted] = meshIndexByKey.try_emplace(cacheKey, sourceMeshes.size());
            if (inserted) {
                SourceMeshEntry entry;
                entry.mesh = mesh;
                if (skinning) {
                    entry.skinning = *skinning;
                    entry.hasSkinning = true;
                    if (skinning->skeletonIndex < skeletons.size()) {
                        skeletons[skinning->skeletonIndex].used = true;
                    }
                }
                sourceMeshes.push_back(std::move(entry));
            }
            return it->second;
        }

        const CachedPrototype& GetOrBuildPrototype(
            const SdfPath& protoPath,
            const UsdGeomImageable::PurposeInfo& inheritedPurpose)
        {
            const PrototypeCacheKey cacheKey{ protoPath, inheritedPurpose.GetInheritablePurpose() };
            auto [it, inserted] = prototypeCache.try_emplace(cacheKey);
            if (!inserted) {
                return *it->second;
            }

            it->second = std::make_unique<CachedPrototype>();
            CachedPrototype& proto = *it->second;

            if (IsPathIgnored(protoPath, ignorePaths)) {
                return proto;
            }

            const UsdPrim protoRoot = stage.GetPrimAtPath(protoPath);
            if (!protoRoot || !protoRoot.IsActive()) {
                return proto;
            }

            if (const UsdSkelRoot ancestorSkelRoot = UsdSkelRoot::Find(protoRoot)) {
                EnsureSkelRootPopulated(ancestorSkelRoot);
            }

            std::vector<UsdGeomImageable::PurposeInfo> purposeStack;
            purposeStack.reserve(16);
            purposeStack.push_back(inheritedPurpose);

            const auto predicate = UsdTraverseInstanceProxies(UsdPrimIsActive && UsdPrimIsDefined && UsdPrimIsLoaded);
            UsdPrimRange range = UsdPrimRange::PreAndPostVisit(protoRoot, predicate);
            for (auto iter = range.begin(); iter != range.end(); ++iter) {
                if (iter.IsPostVisit()) {
                    purposeStack.pop_back();
                    continue;
                }

                const UsdPrim& prim = *iter;
                const UsdGeomImageable::PurposeInfo currentPurpose = ComputePrimPurposeInfo(prim, purposeStack.back());
                purposeStack.push_back(currentPurpose);

                if (IsPathIgnored(prim.GetPath(), ignorePaths) || IsPrimLocallyInvisible(prim, time)) {
                    iter.PruneChildren();
                    continue;
                }

                if (const UsdSkelRoot skelRoot{ prim }) {
                    EnsureSkelRootPopulated(skelRoot);
                }

                GfMatrix4d relativeTransform(1.0);
                bool resetsXformStack = false;
                if (prim != protoRoot) {
                    relativeTransform = xformCache.ComputeRelativeTransform(prim, protoRoot, &resetsXformStack);
                }

                if (const UsdGeomPointInstancer nestedInstancer{ prim }) {
                    iter.PruneChildren();
                    proto.nestedInstancers.push_back(PrototypeInstancerEntry{
                        nestedInstancer,
                        relativeTransform,
                        currentPurpose,
                        resetsXformStack
                    });
                }
                else if (const UsdGeomMesh mesh{ prim }) {
                    if (!IsPurposeIncluded(currentPurpose.purpose, includedPurposes)) {
                        continue;
                    }
                    const MeshSkinningBinding* skinning = FindSkinningBinding(prim.GetPath());
                    const SdfPath meshKey = skinning ? prim.GetPath() : ResolveMeshCacheKey(prim);
                    PrototypeMeshEntry entry;
                    entry.primPath = prim.GetPath();
                    entry.meshIndex = RegisterMesh(mesh, meshKey, skinning);
                    entry.relativeTransform = relativeTransform;
                    entry.resetsXformStack = resetsXformStack;
                    if (skinning && skinning->hasJointInfluences) {
                        if (const UsdPrim skelPrim = stage.GetPrimAtPath(skinning->skeletonPath)) {
                            if (skelPrim == protoRoot) {
                                entry.skelRelativeTransform = GfMatrix4d(1.0);
                                entry.skelResetsXformStack = false;
                                entry.hasSkelTransform = true;
                            }
                            else if (skelPrim.GetPath().HasPrefix(protoRoot.GetPath())) {
                                entry.skelRelativeTransform = xformCache.ComputeRelativeTransform(
                                    skelPrim, protoRoot, &entry.skelResetsXformStack);
                                entry.hasSkelTransform = true;
                            }
                            else {
                                entry.skelRelativeTransform = xformCache.GetLocalToWorldTransform(skelPrim);
                                entry.skelResetsXformStack = true;
                                entry.hasSkelTransform = true;
                            }
                        }
                    }
                    proto.meshes.push_back(std::move(entry));
                }
            }
            return proto;
        }

        void CollectPointInstancer(
            const UsdGeomPointInstancer& instancer,
            const GfMatrix4d& instancerToWorld,
            const UsdGeomImageable::PurposeInfo& instancerPurpose,
            int depth)
        {
            if (depth > kMaxInstancerDepth) {
                return;
            }

            SdfPathVector protoPaths;
            if (!instancer.GetPrototypesRel().GetTargets(&protoPaths) || protoPaths.empty()) {
                return;
            }

            VtIntArray protoIndices;
            if (!instancer.GetProtoIndicesAttr().Get(&protoIndices, time) || protoIndices.empty()) {
                return;
            }

            VtArray<GfMatrix4d> instanceXforms;
            if (!instancer.ComputeInstanceTransformsAtTime(
                    &instanceXforms, time, time,
                    UsdGeomPointInstancer::IncludeProtoXform,
                    UsdGeomPointInstancer::IgnoreMask)) {
                return;
            }

            const std::vector<bool> mask = instancer.ComputeMaskAtTime(time);
            const size_t instanceCount = std::min(protoIndices.size(), instanceXforms.size());
            const SdfPath instancerPath = instancer.GetPath();

            for (size_t i = 0; i < instanceCount; ++i) {
                if (!mask.empty() && i < mask.size() && !mask[i]) {
                    continue;
                }

                const int protoIndex = protoIndices[i];
                if (protoIndex < 0 || static_cast<size_t>(protoIndex) >= protoPaths.size()) {
                    continue;
                }

                const CachedPrototype& proto = GetOrBuildPrototype(protoPaths[protoIndex], instancerPurpose);
                if (proto.meshes.empty() && proto.nestedInstancers.empty()) {
                    continue;
                }

                const GfMatrix4d instanceToWorld = instanceXforms[i] * instancerToWorld;
                const int instanceIndex = static_cast<int>(i);

                for (const PrototypeMeshEntry& entry : proto.meshes) {
                    MeshInstance inst;
                    inst.meshIndex = entry.meshIndex;
                    inst.meshToWorld = entry.resetsXformStack
                        ? entry.relativeTransform
                        : entry.relativeTransform * instanceToWorld;
                    if (entry.hasSkelTransform) {
                        inst.skelToWorld = entry.skelResetsXformStack
                            ? entry.skelRelativeTransform
                            : entry.skelRelativeTransform * instanceToWorld;
                        inst.hasSkelToWorld = true;
                    }
                    inst.primPath = entry.primPath;
                    inst.instancerPath = instancerPath;
                    inst.instanceIndex = instanceIndex;
                    instances.push_back(std::move(inst));
                }

                if (depth < kMaxInstancerDepth && !proto.nestedInstancers.empty()) {
                    for (const PrototypeInstancerEntry& nested : proto.nestedInstancers) {
                        const GfMatrix4d nestedToWorld = nested.resetsXformStack
                            ? nested.relativeTransform
                            : nested.relativeTransform * instanceToWorld;
                        CollectPointInstancer(nested.instancer, nestedToWorld, nested.purposeInfo, depth + 1);
                    }
                }
            }
        }

        const UsdStage& stage;
        UsdTimeCode time;
        std::span<const SdfPath> ignorePaths;
        std::span<const TfToken> includedPurposes;
        UsdGeomXformCache xformCache;
        UsdSkelCache skelCache;
        std::vector<MeshInstance>& instances;
        std::vector<SourceMeshEntry> sourceMeshes;
        std::vector<SkeletonSkinningData> skeletons;
        std::unordered_set<SdfPath, SdfPath::Hash> populatedSkelRoots;
        std::unordered_map<SdfPath, size_t, SdfPath::Hash> skeletonIndexByPath;
        std::unordered_map<SdfPath, MeshSkinningBinding, SdfPath::Hash> skinningBindingsByMeshPath;
        std::unordered_map<SdfPath, size_t, SdfPath::Hash> meshIndexByKey;
        std::unordered_map<PrototypeCacheKey, std::unique_ptr<CachedPrototype>, PrototypeCacheKeyHash> prototypeCache;
    };

    std::vector<CachedMesh> meshes;
    std::vector<MeshInstance> instances;
    std::vector<BoundsPacket4> worldBoundsPackets;
};

} // namespace

IRaycastContextPtr CreateRaycastContext(
    const UsdStage& stage,
    UsdTimeCode time,
    std::span<const SdfPath> ignorePaths,
    std::span<const TfToken> includedPurposes)
{
    auto context = std::make_shared<RaycastContext>();
    context->Build(stage, time, ignorePaths, includedPurposes);
    return context;
}

bool RaycastMesh(
    const UsdStage& stage,
    const GfRay& ray,
    RaycastHit& dst,
    UsdTimeCode time,
    std::span<const SdfPath> ignorePaths,
    std::span<const TfToken> includedPurposes)
{
    const IRaycastContextPtr context = CreateRaycastContext(stage, time, ignorePaths, includedPurposes);
    return context ? context->Raycast(ray, dst) : false;
}



namespace {

class RawMouseMonitor
{
public:
    static RawMouseMonitor& Instance()
    {
        static RawMouseMonitor instance;
        return instance;
    }

    bool Start()
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);
        if (started.load(std::memory_order_acquire)) {
            return true;
        }

        {
            std::lock_guard<std::mutex> stateLock(stateMutex);
            moveDeltaX = 0;
            moveDeltaY = 0;
            vWheelDelta = 0;
            hWheelDelta = 0;
            vWheelTotal = 0;
            hWheelTotal = 0;
        }

        readyEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!readyEvent) {
            return false;
        }
        initSucceeded = false;

        workerThread = CreateThread(nullptr, 0, &RawMouseMonitor::ThreadProc, this, 0, nullptr);
        if (!workerThread) {
            CloseHandle(readyEvent);
            readyEvent = nullptr;
            return false;
        }

        WaitForSingleObject(readyEvent, INFINITE);
        CloseHandle(readyEvent);
        readyEvent = nullptr;

        if (!initSucceeded) {
            WaitForSingleObject(workerThread, INFINITE);
            CloseHandle(workerThread);
            workerThread = nullptr;
            return false;
        }

        started.store(true, std::memory_order_release);
        return true;
    }

    void Stop()
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex);
        StopLocked(INFINITE);
    }

    MouseState GetState(bool consumeDeltas)
    {
        if (!started.load(std::memory_order_acquire)) {
            Start();
        }

        MouseState out{};
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            out.moveDeltaX = moveDeltaX;
            out.moveDeltaY = moveDeltaY;
            out.vWheelDelta = vWheelDelta;
            out.hWheelDelta = hWheelDelta;
            out.vWheelTotal = vWheelTotal;
            out.hWheelTotal = hWheelTotal;

            if (consumeDeltas) {
                moveDeltaX = 0;
                moveDeltaY = 0;
                vWheelDelta = 0;
                hWheelDelta = 0;
            }
        }

        POINT pt{};
        if (GetCursorPos(&pt)) {
            out.posX = pt.x;
            out.posY = pt.y;
        }

        uint32_t buttons = 0;
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0) buttons |= MouseButton_Left;
        if ((GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0) buttons |= MouseButton_Right;
        if ((GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0) buttons |= MouseButton_Middle;
        if ((GetAsyncKeyState(VK_XBUTTON1) & 0x8000) != 0) buttons |= MouseButton_X1;
        if ((GetAsyncKeyState(VK_XBUTTON2) & 0x8000) != 0) buttons |= MouseButton_X2;
        out.buttons = buttons;

        return out;
    }

private:
    static constexpr wchar_t kWindowClassName[] = L"IstTerrainRawMouseInputWindow";
    static constexpr USHORT kUsagePageGenericDesktop = 0x01;
    static constexpr USHORT kUsageMouse = 0x02;

    RawMouseMonitor() = default;

    ~RawMouseMonitor()
    {
        // DLL_PROCESS_DETACH 中のローダーロックによるデッドロックを避けるため短い待機に留める。
        if (started.load(std::memory_order_acquire)) {
            StopLocked(200);
        }
    }

    void StopLocked(DWORD waitTimeoutMs)
    {
        started.store(false, std::memory_order_release);

        HWND hwnd = messageHwnd.exchange(nullptr, std::memory_order_acq_rel);
        if (hwnd) {
            PostMessageW(hwnd, WM_CLOSE, 0, 0);
        }

        if (workerThread) {
            WaitForSingleObject(workerThread, waitTimeoutMs);
            CloseHandle(workerThread);
            workerThread = nullptr;
        }
    }

    static HMODULE GetCurrentModule()
    {
        HMODULE hMod = nullptr;
        GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&RawMouseMonitor::GetCurrentModule),
            &hMod);
        return hMod;
    }

    static DWORD WINAPI ThreadProc(LPVOID param)
    {
        auto* self = static_cast<RawMouseMonitor*>(param);
        self->RunMessageLoop();
        return 0;
    }

    void RunMessageLoop()
    {
        HMODULE hMod = GetCurrentModule();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &RawMouseMonitor::WndProc;
        wc.hInstance = hMod;
        wc.lpszClassName = kWindowClassName;

        bool registeredClass = false;
        if (RegisterClassExW(&wc) != 0) {
            registeredClass = true;
        }
        else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            SetEvent(readyEvent);
            return;
        }

        HWND hwnd = CreateWindowExW(
            0, kWindowClassName, L"", 0,
            0, 0, 0, 0,
            HWND_MESSAGE, nullptr, hMod, this);
        if (!hwnd) {
            if (registeredClass) {
                UnregisterClassW(kWindowClassName, hMod);
            }
            SetEvent(readyEvent);
            return;
        }

        RAWINPUTDEVICE rid{};
        rid.usUsagePage = kUsagePageGenericDesktop;
        rid.usUsage = kUsageMouse;
        rid.dwFlags = RIDEV_INPUTSINK;
        rid.hwndTarget = hwnd;

        if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
            DestroyWindow(hwnd);
            if (registeredClass) {
                UnregisterClassW(kWindowClassName, hMod);
            }
            SetEvent(readyEvent);
            return;
        }

        messageHwnd.store(hwnd, std::memory_order_release);
        initSucceeded = true;
        SetEvent(readyEvent);

        MSG msg{};
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            DispatchMessageW(&msg);
        }

        RAWINPUTDEVICE removeRid{};
        removeRid.usUsagePage = kUsagePageGenericDesktop;
        removeRid.usUsage = kUsageMouse;
        removeRid.dwFlags = RIDEV_REMOVE;
        removeRid.hwndTarget = nullptr;
        RegisterRawInputDevices(&removeRid, 1, sizeof(removeRid));

        messageHwnd.store(nullptr, std::memory_order_release);
        if (IsWindow(hwnd)) {
            DestroyWindow(hwnd);
        }
        if (registeredClass) {
            UnregisterClassW(kWindowClassName, hMod);
        }
    }

    void HandleRawInput(HRAWINPUT hRawInput)
    {
        alignas(RAWINPUT) BYTE stackBuf[128];
        UINT size = sizeof(stackBuf);
        const RAWINPUT* raw = nullptr;
        std::vector<BYTE> heapBuf;

        const UINT copied = GetRawInputData(hRawInput, RID_INPUT, stackBuf, &size, sizeof(RAWINPUTHEADER));
        if (copied != static_cast<UINT>(-1)) {
            raw = reinterpret_cast<const RAWINPUT*>(stackBuf);
        }
        else {
            UINT needed = 0;
            if (GetRawInputData(hRawInput, RID_INPUT, nullptr, &needed, sizeof(RAWINPUTHEADER)) != 0 || needed == 0) {
                return;
            }
            heapBuf.resize(needed);
            if (GetRawInputData(hRawInput, RID_INPUT, heapBuf.data(), &needed, sizeof(RAWINPUTHEADER)) != needed) {
                return;
            }
            raw = reinterpret_cast<const RAWINPUT*>(heapBuf.data());
        }

        if (raw->header.dwType != RIM_TYPEMOUSE) {
            return;
        }

        const RAWMOUSE& m = raw->data.mouse;
        const bool isRelative = (m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0;
        const int32_t dx = isRelative ? static_cast<int32_t>(m.lLastX) : 0;
        const int32_t dy = isRelative ? static_cast<int32_t>(m.lLastY) : 0;

        int32_t vDelta = 0;
        int32_t hDelta = 0;
        if ((m.usButtonFlags & RI_MOUSE_WHEEL) != 0) {
            vDelta = static_cast<int16_t>(m.usButtonData);
        }
        if ((m.usButtonFlags & RI_MOUSE_HWHEEL) != 0) {
            hDelta = static_cast<int16_t>(m.usButtonData);
        }

        if (dx == 0 && dy == 0 && vDelta == 0 && hDelta == 0) {
            return;
        }

        std::lock_guard<std::mutex> lock(stateMutex);
        moveDeltaX += dx;
        moveDeltaY += dy;
        vWheelDelta += vDelta;
        hWheelDelta += hDelta;
        vWheelTotal += vDelta;
        hWheelTotal += hDelta;
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        auto* self = reinterpret_cast<RawMouseMonitor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg) {
        case WM_INPUT:
            if (self) {
                self->HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
            }
            return 0;

        case WM_CLOSE:
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
    }

    std::mutex lifecycleMutex;
    HANDLE workerThread = nullptr;
    HANDLE readyEvent = nullptr;
    bool initSucceeded = false;
    std::atomic<bool> started{ false };
    std::atomic<HWND> messageHwnd{ nullptr };

    std::mutex stateMutex;
    int32_t moveDeltaX = 0;
    int32_t moveDeltaY = 0;
    int32_t vWheelDelta = 0;
    int32_t hWheelDelta = 0;
    int64_t vWheelTotal = 0;
    int64_t hWheelTotal = 0;
};

} // namespace

bool StartRawMouseInput()
{
    return RawMouseMonitor::Instance().Start();
}

void StopRawMouseInput()
{
    RawMouseMonitor::Instance().Stop();
}

MouseState GetRawMouseState(bool consumeDeltas)
{
    return RawMouseMonitor::Instance().GetState(consumeDeltas);
}
