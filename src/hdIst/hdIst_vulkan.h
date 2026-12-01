#pragma once

#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/vt/array.h"

#include <cstdint>
#include <memory>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

class HdIstVulkanRenderer
{
public:
    virtual ~HdIstVulkanRenderer() = default;
    virtual bool Render(VtVec3fArray const& points,
                        GfMatrix4d const& modelViewProjection,
                        std::uint32_t width,
                        std::uint32_t height,
                        std::vector<std::uint8_t>* rgba) = 0;
};

std::shared_ptr<HdIstVulkanRenderer> CreateHdIstVulkanRenderer();

PXR_NAMESPACE_CLOSE_SCOPE
