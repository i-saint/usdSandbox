#include "pxr/pxr.h"
#include "hdIst_vulkan.h"
#include "pxr/base/gf/matrix4d.h"
#include "pxr/base/gf/vec3f.h"
#include "pxr/base/gf/vec4d.h"
#include "pxr/base/gf/vec4f.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/vt/array.h"
#include "pxr/imaging/hd/basisCurves.h"
#include "pxr/imaging/hd/camera.h"
#include "pxr/imaging/hd/changeTracker.h"
#include "pxr/imaging/hd/drawItem.h"
#include "pxr/imaging/hd/mesh.h"
#include "pxr/imaging/hd/points.h"
#include "pxr/imaging/hd/renderBuffer.h"
#include "pxr/imaging/hd/renderDelegate.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/renderPass.h"
#include "pxr/imaging/hd/renderPassState.h"
#include "pxr/imaging/hd/rprimCollection.h"
#include "pxr/imaging/hd/rendererPlugin.h"
#include "pxr/imaging/hd/rendererPluginRegistry.h"
#include "pxr/imaging/hd/resourceRegistry.h"
#include "pxr/imaging/hd/sprim.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/garch/glApi.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

VtVec3fArray LoadPoints(HdSceneDelegate* delegate, SdfPath const& id)
{
    VtVec3fArray points;
    VtValue value = delegate->Get(id, HdTokens->points);
    if (value.IsHolding<VtVec3fArray>()) {
        points = value.UncheckedGet<VtVec3fArray>();
    } else if (value.IsHolding<VtVec3dArray>()) {
        auto const& source = value.UncheckedGet<VtVec3dArray>();
        points.reserve(source.size());
        for (auto const& point : source) {
            points.emplace_back(static_cast<float>(point[0]),
                                static_cast<float>(point[1]),
                                static_cast<float>(point[2]));
        }
    }
    return points;
}

} // namespace

class HdIstDrawItem final : public HdDrawItem
{
public:
    explicit HdIstDrawItem(HdRprimSharedData const* sharedData)
        : HdDrawItem(sharedData)
    {
    }

    ~HdIstDrawItem() override = default;

    void SetData(VtVec3fArray const& points, GfMatrix4d const& transform)
    {
        _points = points;
        _transform = transform;
    }

    VtVec3fArray const& GetPoints() const { return _points; }
    GfMatrix4d const& GetTransform() const { return _transform; }

private:
    VtVec3fArray _points;
    GfMatrix4d _transform{1.0};
};

template<class BaseRprim>
class HdIstVertexRprim final : public BaseRprim
{
public:
    explicit HdIstVertexRprim(SdfPath const& id)
        : BaseRprim(id)
    {
    }

    ~HdIstVertexRprim() override = default;

    HdDirtyBits GetInitialDirtyBitsMask() const override
    {
        return HdChangeTracker::AllDirty;
    }

    void Sync(HdSceneDelegate* delegate,
              HdRenderParam* renderParam,
              HdDirtyBits* dirtyBits,
              TfToken const& reprToken) override
    {
        (void)renderParam;

        auto repr = this->_GetRepr(reprToken);
        if (repr) {
            auto* drawItem = static_cast<HdIstDrawItem*>(repr->GetDrawItem(0));
            if (drawItem) {
                drawItem->SetData(LoadPoints(delegate, this->GetId()),
                                  delegate->GetTransform(this->GetId()));
            }
        }

        this->_sharedData.visible = delegate->GetVisible(this->GetId());
        *dirtyBits = HdChangeTracker::Clean;
    }

protected:
    HdDirtyBits _PropagateDirtyBits(HdDirtyBits bits) const override
    {
        return bits;
    }

    void _InitRepr(TfToken const& reprToken, HdDirtyBits* dirtyBits) override
    {
        auto repr = std::make_shared<HdRepr>();
        repr->AddDrawItem(std::make_unique<HdIstDrawItem>(&this->_sharedData));
        this->_reprs.push_back(std::make_pair(reprToken, repr));
        if (dirtyBits) {
            *dirtyBits |= HdChangeTracker::DirtyPoints |
                          HdChangeTracker::DirtyTransform |
                          HdChangeTracker::DirtyVisibility;
        }
    }
};

class HdIstRenderBuffer final : public HdRenderBuffer
{
public:
    explicit HdIstRenderBuffer(SdfPath const& id)
        : HdRenderBuffer(id)
    {
    }

    bool Allocate(GfVec3i const& dimensions, HdFormat format,
                  bool multiSampled) override
    {
        if (dimensions[0] < 0 || dimensions[1] < 0 || dimensions[2] < 0 ||
            format == HdFormatInvalid) {
            return false;
        }

        _width = static_cast<unsigned int>(dimensions[0]);
        _height = static_cast<unsigned int>(dimensions[1]);
        _depth = static_cast<unsigned int>(dimensions[2]);
        _format = format;
        _multiSampled = multiSampled;
        _buffer.assign(static_cast<size_t>(_width) * _height * _depth *
                           HdDataSizeOfFormat(_format),
                       0);
        return true;
    }

    unsigned int GetWidth() const override { return _width; }
    unsigned int GetHeight() const override { return _height; }
    unsigned int GetDepth() const override { return _depth; }
    HdFormat GetFormat() const override { return _format; }
    bool IsMultiSampled() const override { return _multiSampled; }

    void* Map() override
    {
        ++_mappers;
        return _buffer.empty() ? nullptr : _buffer.data();
    }

    void Unmap() override { --_mappers; }
    bool IsMapped() const override { return _mappers.load() != 0; }
    void Resolve() override {}
    bool IsConverged() const override { return true; }

    void SetRgba8Pixels(std::vector<std::uint8_t> const& pixels,
                        unsigned int width, unsigned int height)
    {
        if (_format == HdFormatUNorm8Vec4 &&
            _width == width && _height == height && _depth == 1 &&
            _buffer.size() == pixels.size()) {
            _buffer = pixels;
        }
    }

protected:
    void _Deallocate() override
    {
        _buffer.clear();
        _width = 0;
        _height = 0;
        _depth = 0;
        _format = HdFormatInvalid;
        _multiSampled = false;
    }

private:
    unsigned int _width = 0;
    unsigned int _height = 0;
    unsigned int _depth = 0;
    HdFormat _format = HdFormatInvalid;
    bool _multiSampled = false;
    std::vector<std::uint8_t> _buffer;
    std::atomic<unsigned int> _mappers{0};
};

class HdIstRenderPass final : public HdRenderPass
{
public:
    HdIstRenderPass(HdRenderIndex* index, HdRprimCollection const& collection)
        : HdRenderPass(index, collection)
    {
    }

    ~HdIstRenderPass() override
    {
        if (wglGetCurrentContext()) {
            if (_depthBuffer) {
                glDeleteRenderbuffers(1, &_depthBuffer);
            }
            if (_colorTexture) {
                glDeleteTextures(1, &_colorTexture);
            }
            if (_framebuffer) {
                glDeleteFramebuffers(1, &_framebuffer);
            }
            if (_vertexBuffer) {
                glDeleteBuffers(1, &_vertexBuffer);
            }
            if (_vertexArray) {
                glDeleteVertexArrays(1, &_vertexArray);
            }
            if (_program) {
                glDeleteProgram(_program);
            }
        }
    }

protected:
    void _Execute(HdRenderPassStateSharedPtr const& renderPassState,
                  TfTokenVector const& renderTags) override
    {
        if (!renderPassState) {
            return;
        }

        GLint viewport[4]{};
        glGetIntegerv(GL_VIEWPORT, viewport);
        if (viewport[2] <= 0 || viewport[3] <= 0 ||
            !_EnsureFramebuffer(viewport[2], viewport[3])) {
            return;
        }

        auto drawItems = GetRenderIndex()->GetDrawItems(GetRprimCollection(), renderTags);
        VtVec3fArray vulkanPoints;
        for (HdDrawItem const* drawItem : drawItems) {
            auto const* pointItem = dynamic_cast<HdIstDrawItem const*>(drawItem);
            if (!pointItem || !pointItem->GetVisible()) {
                continue;
            }
            GfMatrix4d const transform = pointItem->GetTransform();
            for (GfVec3f const& point : pointItem->GetPoints()) {
                GfVec4d worldPoint = GfVec4d(point[0], point[1], point[2], 1.0) * transform;
                vulkanPoints.emplace_back(static_cast<float>(worldPoint[0]),
                                          static_cast<float>(worldPoint[1]),
                                          static_cast<float>(worldPoint[2]));
            }
        }
        if (!vulkanPoints.empty()) {
            if (!_vulkanRenderer) {
                _vulkanRenderer = CreateHdIstVulkanRenderer();
            }
            std::vector<std::uint8_t> pixels;
            GfMatrix4d const mvp = renderPassState->GetWorldToViewMatrix() *
                                   renderPassState->GetProjectionMatrix();
            if (_vulkanRenderer && _vulkanRenderer->Render(
                    vulkanPoints, mvp, viewport[2], viewport[3], &pixels)) {
                GLint previousTexture = 0;
                GLint previousPack = 4;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
                glGetIntegerv(GL_UNPACK_ALIGNMENT, &previousPack);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                glBindTexture(GL_TEXTURE_2D, _colorTexture);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, viewport[2], viewport[3],
                                GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                glBindTexture(GL_TEXTURE_2D, previousTexture);
                glPixelStorei(GL_UNPACK_ALIGNMENT, previousPack);
                for (HdRenderPassAovBinding const& binding : renderPassState->GetAovBindings()) {
                    if (binding.aovName == HdAovTokens->color) {
                        if (auto* buffer = dynamic_cast<HdIstRenderBuffer*>(binding.renderBuffer)) {
                            buffer->SetRgba8Pixels(pixels, viewport[2], viewport[3]);
                        }
                    }
                }
                GLint previousDrawFramebuffer = 0;
                GLint previousReadFramebuffer = 0;
                glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
                glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, _framebuffer);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
                glBlitFramebuffer(0, 0, viewport[2], viewport[3],
                                  viewport[0], viewport[1],
                                  viewport[0] + viewport[2], viewport[1] + viewport[3],
                                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
                glBindFramebuffer(GL_READ_FRAMEBUFFER, previousReadFramebuffer);
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
                return;
            }
        }
        if (!_InitializeGlResources()) {
            return;
        }

        GLint previousProgram = 0;
        GLint previousVertexArray = 0;
        GLint previousArrayBuffer = 0;
        GLint previousDepthFunc = GL_LESS;
        GLint previousBlendSrcRgb = GL_ONE;
        GLint previousBlendDstRgb = GL_ZERO;
        GLint previousBlendSrcAlpha = GL_ONE;
        GLint previousBlendDstAlpha = GL_ZERO;
        GLint previousDrawFramebuffer = 0;
        GLint previousReadFramebuffer = 0;
        GLboolean previousDepthMask = GL_TRUE;
        GLboolean depthEnabled = glIsEnabled(GL_DEPTH_TEST);
        GLboolean blendEnabled = glIsEnabled(GL_BLEND);
        GLboolean pointSizeEnabled = glIsEnabled(GL_PROGRAM_POINT_SIZE);
        glGetIntegerv(GL_CURRENT_PROGRAM, &previousProgram);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVertexArray);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousArrayBuffer);
        glGetIntegerv(GL_DEPTH_FUNC, &previousDepthFunc);
        glGetIntegerv(GL_BLEND_SRC_RGB, &previousBlendSrcRgb);
        glGetIntegerv(GL_BLEND_DST_RGB, &previousBlendDstRgb);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &previousBlendSrcAlpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &previousBlendDstAlpha);
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &previousDepthMask);

        glBindFramebuffer(GL_FRAMEBUFFER, _framebuffer);
        glViewport(0, 0, viewport[2], viewport[3]);
        constexpr GLfloat clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        glClearBufferfv(GL_COLOR, 0, clearColor);
        glClearBufferfi(GL_DEPTH_STENCIL, 0, 1.0f, 0);
        glEnable(GL_BLEND);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        glDisable(GL_DEPTH_TEST);
        glEnable(GL_PROGRAM_POINT_SIZE);
        glDepthMask(GL_FALSE);
        glUseProgram(_program);
        glBindVertexArray(_vertexArray);
        glBindBuffer(GL_ARRAY_BUFFER, _vertexBuffer);

        GfMatrix4d const worldToView = renderPassState->GetWorldToViewMatrix();
        GfMatrix4d const projection = renderPassState->GetProjectionMatrix();

        for (HdDrawItem const* drawItem : drawItems) {
            auto const* pointItem = dynamic_cast<HdIstDrawItem const*>(drawItem);
            if (!pointItem || !pointItem->GetVisible() ||
                pointItem->GetPoints().empty()) {
                continue;
            }
            GfMatrix4d const mvp =
                pointItem->GetTransform() * worldToView * projection;
            GLfloat matrix[16];
            for (int row = 0; row < 4; ++row) {
                for (int column = 0; column < 4; ++column) {
                    matrix[row * 4 + column] =
                        static_cast<GLfloat>(mvp[row][column]);
                }
            }
            glUniformMatrix4fv(_mvpLocation, 1, GL_FALSE, matrix);

            VtVec3fArray const& points = pointItem->GetPoints();
            glBufferData(GL_ARRAY_BUFFER,
                         static_cast<GLsizeiptr>(points.size() * sizeof(GfVec3f)),
                         points.data(), GL_STREAM_DRAW);
            glDrawArrays(GL_POINTS, 0, static_cast<GLsizei>(points.size()));
        }
        glBindBuffer(GL_ARRAY_BUFFER, previousArrayBuffer);
        glBindVertexArray(previousVertexArray);
        glUseProgram(previousProgram);
        glDepthFunc(previousDepthFunc);
        glDepthMask(previousDepthMask);
        glBlendFuncSeparate(previousBlendSrcRgb, previousBlendDstRgb,
                            previousBlendSrcAlpha, previousBlendDstAlpha);
        depthEnabled ? glEnable(GL_DEPTH_TEST) : glDisable(GL_DEPTH_TEST);
        blendEnabled ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
        pointSizeEnabled ? glEnable(GL_PROGRAM_POINT_SIZE)
                         : glDisable(GL_PROGRAM_POINT_SIZE);

        std::vector<std::uint8_t> pixels(
            static_cast<size_t>(viewport[2]) * viewport[3] * 4);
        GLint previousPackAlignment = 4;
        glGetIntegerv(GL_PACK_ALIGNMENT, &previousPackAlignment);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, viewport[2], viewport[3],
                     GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
        glPixelStorei(GL_PACK_ALIGNMENT, previousPackAlignment);
        for (HdRenderPassAovBinding const& binding : renderPassState->GetAovBindings()) {
            if (binding.aovName == HdAovTokens->color) {
                if (auto* buffer = dynamic_cast<HdIstRenderBuffer*>(binding.renderBuffer)) {
                    buffer->SetRgba8Pixels(pixels, viewport[2], viewport[3]);
                }
            }
        }

        glBindFramebuffer(GL_READ_FRAMEBUFFER, _framebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
        glBlitFramebuffer(0, 0, viewport[2], viewport[3],
                          viewport[0], viewport[1],
                          viewport[0] + viewport[2], viewport[1] + viewport[3],
                          GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, previousReadFramebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    }

private:
    GLuint _CompileShader(GLenum type, char const* source)
    {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);

        GLint compiled = GL_FALSE;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled == GL_TRUE) {
            return shader;
        }

        GLint logLength = 0;
        glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);
        std::vector<GLchar> log(static_cast<size_t>(logLength) + 1);
        glGetShaderInfoLog(shader, logLength, nullptr, log.data());
        TF_RUNTIME_ERROR("HdIst OpenGL shader compilation failed: %s", log.data());
        glDeleteShader(shader);
        return 0;
    }

    bool _EnsureFramebuffer(GLsizei width, GLsizei height)
    {
        if (_framebuffer && width == _framebufferWidth &&
            height == _framebufferHeight) {
            return true;
        }

        GLint previousDrawFramebuffer = 0;
        GLint previousReadFramebuffer = 0;
        GLint previousTexture = 0;
        GLint previousRenderbuffer = 0;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDrawFramebuffer);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &previousRenderbuffer);

        if (_depthBuffer) {
            glDeleteRenderbuffers(1, &_depthBuffer);
            _depthBuffer = 0;
        }
        if (_colorTexture) {
            glDeleteTextures(1, &_colorTexture);
            _colorTexture = 0;
        }
        if (!_framebuffer) {
            glGenFramebuffers(1, &_framebuffer);
        }

        glBindFramebuffer(GL_FRAMEBUFFER, _framebuffer);
        glGenTextures(1, &_colorTexture);
        glBindTexture(GL_TEXTURE_2D, _colorTexture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                               GL_TEXTURE_2D, _colorTexture, 0);

        glGenRenderbuffers(1, &_depthBuffer);
        glBindRenderbuffer(GL_RENDERBUFFER, _depthBuffer);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, width, height);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT,
                                  GL_RENDERBUFFER, _depthBuffer);
        GLenum drawBuffer = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &drawBuffer);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        bool complete =
            glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;

        glBindTexture(GL_TEXTURE_2D, previousTexture);
        glBindRenderbuffer(GL_RENDERBUFFER, previousRenderbuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, previousReadFramebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, previousDrawFramebuffer);

        if (!complete) {
            TF_RUNTIME_ERROR("HdIst failed to create an OpenGL framebuffer.");
            return false;
        }
        _framebufferWidth = width;
        _framebufferHeight = height;
        return true;
    }

    bool _InitializeGlResources()
    {
        if (_program) {
            return true;
        }

        static constexpr char vertexSource[] = R"(
#version 330 core
layout(location = 0) in vec3 position;
uniform mat4 modelViewProjection;
void main()
{
    gl_Position = modelViewProjection * vec4(position, 1.0);
    gl_PointSize = 2.0;
}
)";
        static constexpr char fragmentSource[] = R"(
#version 330 core
out vec4 color;
void main()
{
    color = vec4(0.15, 0.3, 1.0, 0.025);
}
)";

        GLuint vertexShader = _CompileShader(GL_VERTEX_SHADER, vertexSource);
        GLuint fragmentShader = _CompileShader(GL_FRAGMENT_SHADER, fragmentSource);
        if (!vertexShader || !fragmentShader) {
            if (vertexShader) {
                glDeleteShader(vertexShader);
            }
            if (fragmentShader) {
                glDeleteShader(fragmentShader);
            }
            return false;
        }

        _program = glCreateProgram();
        glAttachShader(_program, vertexShader);
        glAttachShader(_program, fragmentShader);
        glLinkProgram(_program);
        glDeleteShader(vertexShader);
        glDeleteShader(fragmentShader);

        GLint linked = GL_FALSE;
        glGetProgramiv(_program, GL_LINK_STATUS, &linked);
        if (linked != GL_TRUE) {
            GLint logLength = 0;
            glGetProgramiv(_program, GL_INFO_LOG_LENGTH, &logLength);
            std::vector<GLchar> log(static_cast<size_t>(logLength) + 1);
            glGetProgramInfoLog(_program, logLength, nullptr, log.data());
            TF_RUNTIME_ERROR("HdIst OpenGL program link failed: %s", log.data());
            glDeleteProgram(_program);
            _program = 0;
            return false;
        }

        _mvpLocation = glGetUniformLocation(_program, "modelViewProjection");
        if (_mvpLocation < 0) {
            TF_RUNTIME_ERROR("HdIst OpenGL program has no MVP uniform.");
            glDeleteProgram(_program);
            _program = 0;
            return false;
        }

        GLint previousVertexArray = 0;
        GLint previousArrayBuffer = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousVertexArray);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &previousArrayBuffer);
        glGenVertexArrays(1, &_vertexArray);
        glGenBuffers(1, &_vertexBuffer);
        glBindVertexArray(_vertexArray);
        glBindBuffer(GL_ARRAY_BUFFER, _vertexBuffer);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GfVec3f), nullptr);
        glBindBuffer(GL_ARRAY_BUFFER, previousArrayBuffer);
        glBindVertexArray(previousVertexArray);
        return true;
    }

    GLuint _program = 0;
    GLuint _vertexArray = 0;
    GLuint _vertexBuffer = 0;
    GLuint _framebuffer = 0;
    GLuint _colorTexture = 0;
    GLuint _depthBuffer = 0;
    GLint _mvpLocation = -1;
    GLsizei _framebufferWidth = 0;
    GLsizei _framebufferHeight = 0;
    std::shared_ptr<HdIstVulkanRenderer> _vulkanRenderer;
};

class HdIstRenderDelegate final : public HdRenderDelegate
{
public:
    HdIstRenderDelegate()
    {
        _ConfigureRepresentations();
    }

    explicit HdIstRenderDelegate(HdRenderSettingsMap const& settingsMap)
        : HdRenderDelegate()
    {
        (void)settingsMap;
        _ConfigureRepresentations();
    }

    ~HdIstRenderDelegate() override = default;

    const TfTokenVector& GetSupportedRprimTypes() const override
    {
        static const TfTokenVector supported = {
            HdPrimTypeTokens->mesh,
            HdPrimTypeTokens->basisCurves,
            HdPrimTypeTokens->points,
        };
        return supported;
    }

    const TfTokenVector& GetSupportedSprimTypes() const override
    {
        static const TfTokenVector supported = {HdPrimTypeTokens->camera};
        return supported;
    }

    const TfTokenVector& GetSupportedBprimTypes() const override
    {
        static const TfTokenVector supported = {HdPrimTypeTokens->renderBuffer};
        return supported;
    }

    HdAovDescriptor GetDefaultAovDescriptor(TfToken const& name) const override
    {
        if (name == HdAovTokens->color) {
            return HdAovDescriptor(HdFormatUNorm8Vec4, false,
                                   VtValue(GfVec4f(0.0f)));
        }
        return HdRenderDelegate::GetDefaultAovDescriptor(name);
    }

    HdResourceRegistrySharedPtr GetResourceRegistry() const override
    {
        return _resourceRegistry;
    }

    HdRenderPassSharedPtr CreateRenderPass(HdRenderIndex* index,
                                          HdRprimCollection const& collection) override
    {
        return std::make_shared<HdIstRenderPass>(index, collection);
    }

    HdInstancer* CreateInstancer(HdSceneDelegate* delegate,
                                SdfPath const& id) override
    {
        (void)delegate;
        (void)id;
        return nullptr;
    }

    void DestroyInstancer(HdInstancer* instancer) override
    {
        (void)instancer;
    }

    HdRprim* CreateRprim(TfToken const& typeId,
                          SdfPath const& rprimId) override
    {
        if (typeId == HdPrimTypeTokens->mesh) {
            return new HdIstVertexRprim<HdMesh>(rprimId);
        }
        if (typeId == HdPrimTypeTokens->basisCurves) {
            return new HdIstVertexRprim<HdBasisCurves>(rprimId);
        }
        if (typeId == HdPrimTypeTokens->points) {
            return new HdIstVertexRprim<HdPoints>(rprimId);
        }
        return nullptr;
    }

    void DestroyRprim(HdRprim* rPrim) override
    {
        delete rPrim;
    }

    HdSprim* CreateSprim(TfToken const& typeId,
                         SdfPath const& sprimId) override
    {
        if (typeId == HdPrimTypeTokens->camera) {
            return new HdCamera(sprimId);
        }
        return nullptr;
    }

    HdSprim* CreateFallbackSprim(TfToken const& typeId) override
    {
        if (typeId == HdPrimTypeTokens->camera) {
            return new HdCamera(SdfPath::EmptyPath());
        }
        return nullptr;
    }

    void DestroySprim(HdSprim* sprim) override
    {
        delete sprim;
    }

    HdBprim* CreateBprim(TfToken const& typeId,
                          SdfPath const& bprimId) override
    {
        if (typeId == HdPrimTypeTokens->renderBuffer) {
            return new HdIstRenderBuffer(bprimId);
        }
        return nullptr;
    }

    HdBprim* CreateFallbackBprim(TfToken const& typeId) override
    {
        if (typeId == HdPrimTypeTokens->renderBuffer) {
            return new HdIstRenderBuffer(SdfPath::EmptyPath());
        }
        return nullptr;
    }

    void DestroyBprim(HdBprim* bprim) override
    {
        delete bprim;
    }

    void CommitResources(HdChangeTracker* tracker) override
    {
        (void)tracker;
    }

private:
    static void _ConfigureRepresentations()
    {
        static bool configured = false;
        if (configured) {
            return;
        }
        configured = true;

        HdMeshReprDesc meshPoints(HdMeshGeomStylePoints);
        HdMesh::ConfigureRepr(HdReprTokens->hull, meshPoints);
        HdMesh::ConfigureRepr(HdReprTokens->smoothHull, meshPoints);
        HdMesh::ConfigureRepr(HdReprTokens->points, meshPoints);
        HdMesh::ConfigureRepr(HdReprTokens->refined, meshPoints);
        HdMesh::ConfigureRepr(HdReprTokens->wire, meshPoints);

        HdBasisCurves::ConfigureRepr(
            HdReprTokens->wire,
            HdBasisCurvesReprDesc(HdBasisCurvesGeomStylePoints));
        HdBasisCurves::ConfigureRepr(
            HdReprTokens->points,
            HdBasisCurvesReprDesc(HdBasisCurvesGeomStylePoints));
        HdPoints::ConfigureRepr(
            HdReprTokens->points,
            HdPointsReprDesc(HdPointsGeomStylePoints));
    }

    HdResourceRegistrySharedPtr _resourceRegistry = std::make_shared<HdResourceRegistry>();
};

class HdIstRendererPlugin final : public HdRendererPlugin
{
public:
    HdIstRendererPlugin() = default;
    ~HdIstRendererPlugin() override = default;

    HdRenderDelegate* CreateRenderDelegate() override
    {
        return new HdIstRenderDelegate();
    }

    HdRenderDelegate* CreateRenderDelegate(HdRenderSettingsMap const& settingsMap) override
    {
        return new HdIstRenderDelegate(settingsMap);
    }

    void DeleteRenderDelegate(HdRenderDelegate* renderDelegate) override
    {
        delete renderDelegate;
    }

    bool IsSupported(HdRendererCreateArgs const& rendererCreateArgs,
                     std::string* reasonWhyNot = nullptr) const override
    {
        (void)rendererCreateArgs;
        (void)reasonWhyNot;
        return true;
    }
};

TF_REGISTRY_FUNCTION(TfType)
{
    HdRendererPluginRegistry::Define<HdIstRendererPlugin>();
}

PXR_NAMESPACE_CLOSE_SCOPE
