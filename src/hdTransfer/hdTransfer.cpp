#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>
#include <GL/glew.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include "pxr/pxr.h"
#include "pxr/base/gf/half.h"
#include "pxr/base/gf/vec3i.h"
#include "pxr/base/gf/vec4d.h"
#include "pxr/base/gf/vec4f.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/vt/value.h"
#include "pxr/imaging/hd/aov.h"
#include "pxr/imaging/hd/camera.h"
#include "pxr/imaging/hd/driver.h"
#include "pxr/imaging/hd/renderBuffer.h"
#include "pxr/imaging/hd/renderDelegate.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/renderPass.h"
#include "pxr/imaging/hd/renderPassState.h"
#include "pxr/imaging/hd/rendererPlugin.h"
#include "pxr/imaging/hd/rendererPluginRegistry.h"
#include "pxr/imaging/hd/resourceRegistry.h"
#include "pxr/imaging/hd/rprimCollection.h"
#include "pxr/imaging/hd/tokens.h"
#include "pxr/imaging/hgi/hgi.h"
#include "pxr/imaging/hgi/texture.h"
#include "pxr/imaging/hgi/tokens.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

using Microsoft::WRL::ComPtr;

// -----------------------------------------------------------------------------
// Settings tokens and configuration
// -----------------------------------------------------------------------------

struct HdTransferSettingsTokensType
{
    const TfToken processId{"hdTransfer.processId"};
    const TfToken hwnd{"hdTransfer.hwnd"};
    const TfToken windowClass{"hdTransfer.windowClass"};
    const TfToken windowTitle{"hdTransfer.windowTitle"};
    const TfToken textureName{"hdTransfer.textureName"};
    const TfToken fenceName{"hdTransfer.fenceName"};
    const TfToken textureHandle{"hdTransfer.textureHandle"};
    const TfToken fenceHandle{"hdTransfer.fenceHandle"};
    const TfToken adapterLuid{"hdTransfer.adapterLuid"};
    const TfToken transferMode{"hdTransfer.transferMode"};
    const TfToken flipY{"hdTransfer.flipY"};
    const TfToken waitTimeoutMs{"hdTransfer.waitTimeoutMs"};
    const TfToken firstFenceValue{"hdTransfer.firstFenceValue"};
    const TfToken bidirectionalFence{"hdTransfer.bidirectionalFence"};
    const TfToken reconnectToken{"hdTransfer.reconnectToken"};
    const TfToken clearColor{"hdTransfer.clearColor"};
};

const HdTransferSettingsTokensType HdTransferSettingsTokens;

enum class TransferMode
{
    Auto,
    OpenGL,
    Cpu,
};

struct HdTransferConfig
{
    uint32_t processId = 0;
    uint64_t hwnd = 0;
    std::string windowClass;
    std::string windowTitle;
    std::string textureName;
    std::string fenceName;
    uint64_t textureHandle = 0;
    uint64_t fenceHandle = 0;
    uint64_t adapterLuid = 0;
    TransferMode transferMode = TransferMode::Auto;
    bool flipY = true;
    uint32_t waitTimeoutMs = 100;
    uint64_t firstFenceValue = 1;
    bool bidirectionalFence = true;
    uint64_t reconnectToken = 0;
    GfVec4f clearColor = GfVec4f(0.0f, 0.0f, 0.0f, 1.0f);

    bool operator==(HdTransferConfig const& rhs) const
    {
        return processId == rhs.processId
            && hwnd == rhs.hwnd
            && windowClass == rhs.windowClass
            && windowTitle == rhs.windowTitle
            && textureName == rhs.textureName
            && fenceName == rhs.fenceName
            && textureHandle == rhs.textureHandle
            && fenceHandle == rhs.fenceHandle
            && adapterLuid == rhs.adapterLuid
            && transferMode == rhs.transferMode
            && flipY == rhs.flipY
            && waitTimeoutMs == rhs.waitTimeoutMs
            && firstFenceValue == rhs.firstFenceValue
            && bidirectionalFence == rhs.bidirectionalFence
            && reconnectToken == rhs.reconnectToken
            && clearColor == rhs.clearColor;
    }

    bool operator!=(HdTransferConfig const& rhs) const
    {
        return !(*this == rhs);
    }
};

struct TargetIdentity
{
    DWORD pid = 0;
    HWND hwnd = nullptr;
    uint64_t creationTime = 0;
    bool alive = false;

    bool SameProcessAndWindow(TargetIdentity const& other) const
    {
        return pid == other.pid
            && hwnd == other.hwnd
            && creationTime == other.creationTime;
    }
};

enum class CaptureStatus
{
    Ok,
    Timeout,
    DeviceLostOrError,
};

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

class ScopedHandle
{
public:
    ScopedHandle() = default;
    explicit ScopedHandle(HANDLE handle) : _handle(handle) {}
    ~ScopedHandle() { Reset(); }

    ScopedHandle(ScopedHandle const&) = delete;
    ScopedHandle& operator=(ScopedHandle const&) = delete;

    ScopedHandle(ScopedHandle&& other) noexcept : _handle(other._handle)
    {
        other._handle = nullptr;
    }

    ScopedHandle& operator=(ScopedHandle&& other) noexcept
    {
        if (this != &other) {
            Reset();
            _handle = other._handle;
            other._handle = nullptr;
        }
        return *this;
    }

    void Reset(HANDLE newHandle = nullptr)
    {
        if (_handle != nullptr && _handle != INVALID_HANDLE_VALUE) {
            ::CloseHandle(_handle);
        }
        _handle = newHandle;
    }

    HANDLE Get() const { return _handle; }
    HANDLE* Put()
    {
        Reset();
        return &_handle;
    }

    bool IsValid() const
    {
        return _handle != nullptr && _handle != INVALID_HANDLE_VALUE;
    }

    explicit operator bool() const { return IsValid(); }

private:
    HANDLE _handle = nullptr;
};

std::wstring Utf8ToWide(std::string const& utf8)
{
    if (utf8.empty()) {
        return {};
    }
    int required = ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (required <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(required), L'\0');
    ::MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), required);
    return wide;
}

uint64_t LuidToUInt64(LUID luid)
{
    return (static_cast<uint64_t>(static_cast<uint32_t>(luid.HighPart)) << 32)
         | static_cast<uint64_t>(luid.LowPart);
}

uint64_t FileTimeToUInt64(FILETIME ft)
{
    ULARGE_INTEGER ui{};
    ui.LowPart = ft.dwLowDateTime;
    ui.HighPart = ft.dwHighDateTime;
    return ui.QuadPart;
}

uint64_t GetUInt64Setting(HdRenderSettingsMap const& settings, TfToken const& key, uint64_t defaultValue)
{
    auto it = settings.find(key);
    if (it == settings.end() || it->second.IsEmpty()) {
        return defaultValue;
    }
    VtValue const& v = it->second;
    if (v.IsHolding<uint64_t>()) {
        return v.UncheckedGet<uint64_t>();
    }
    if (v.IsHolding<int64_t>()) {
        int64_t val = v.UncheckedGet<int64_t>();
        return val >= 0 ? static_cast<uint64_t>(val) : defaultValue;
    }
    if (v.IsHolding<uint32_t>()) {
        return static_cast<uint64_t>(v.UncheckedGet<uint32_t>());
    }
    if (v.IsHolding<int>()) {
        int val = v.UncheckedGet<int>();
        return val >= 0 ? static_cast<uint64_t>(val) : defaultValue;
    }
    return defaultValue;
}

uint32_t GetUInt32Setting(HdRenderSettingsMap const& settings, TfToken const& key, uint32_t defaultValue)
{
    uint64_t value = GetUInt64Setting(settings, key, defaultValue);
    if (value > (std::numeric_limits<uint32_t>::max)()) {
        return (std::numeric_limits<uint32_t>::max)();
    }
    return static_cast<uint32_t>(value);
}

bool GetBoolSetting(HdRenderSettingsMap const& settings, TfToken const& key, bool defaultValue)
{
    auto it = settings.find(key);
    if (it == settings.end() || it->second.IsEmpty()) {
        return defaultValue;
    }
    VtValue const& v = it->second;
    if (v.IsHolding<bool>()) {
        return v.UncheckedGet<bool>();
    }
    if (v.IsHolding<int>()) {
        return v.UncheckedGet<int>() != 0;
    }
    return defaultValue;
}

std::string GetStringSetting(HdRenderSettingsMap const& settings, TfToken const& key, std::string const& defaultValue)
{
    auto it = settings.find(key);
    if (it == settings.end() || it->second.IsEmpty()) {
        return defaultValue;
    }
    VtValue const& v = it->second;
    if (v.IsHolding<std::string>()) {
        return v.UncheckedGet<std::string>();
    }
    if (v.IsHolding<TfToken>()) {
        return v.UncheckedGet<TfToken>().GetString();
    }
    return defaultValue;
}

GfVec4f GetVec4fSetting(HdRenderSettingsMap const& settings, TfToken const& key, GfVec4f const& defaultValue)
{
    auto it = settings.find(key);
    if (it == settings.end() || it->second.IsEmpty()) {
        return defaultValue;
    }
    VtValue const& v = it->second;
    if (v.IsHolding<GfVec4f>()) {
        return v.UncheckedGet<GfVec4f>();
    }
    if (v.IsHolding<GfVec4d>()) {
        GfVec4d d = v.UncheckedGet<GfVec4d>();
        return GfVec4f(
            static_cast<float>(d[0]),
            static_cast<float>(d[1]),
            static_cast<float>(d[2]),
            static_cast<float>(d[3]));
    }
    return defaultValue;
}

TransferMode ParseTransferMode(std::string const& mode)
{
    std::string lower;
    lower.reserve(mode.size());
    for (char c : mode) {
        if (c >= 'A' && c <= 'Z') {
            lower.push_back(static_cast<char>(c - 'A' + 'a'));
        } else {
            lower.push_back(c);
        }
    }
    if (lower == "opengl" || lower == "gl" || lower == "gpu") {
        return TransferMode::OpenGL;
    }
    if (lower == "cpu" || lower == "readback") {
        return TransferMode::Cpu;
    }
    return TransferMode::Auto;
}

HdTransferConfig ParseConfig(HdRenderSettingsMap const& settings)
{
    HdTransferConfig cfg;
    cfg.processId = GetUInt32Setting(settings, HdTransferSettingsTokens.processId, 0);
    cfg.hwnd = GetUInt64Setting(settings, HdTransferSettingsTokens.hwnd, 0);
    cfg.windowClass = GetStringSetting(settings, HdTransferSettingsTokens.windowClass, "");
    cfg.windowTitle = GetStringSetting(settings, HdTransferSettingsTokens.windowTitle, "");
    cfg.textureName = GetStringSetting(settings, HdTransferSettingsTokens.textureName, "");
    cfg.fenceName = GetStringSetting(settings, HdTransferSettingsTokens.fenceName, "");
    cfg.textureHandle = GetUInt64Setting(settings, HdTransferSettingsTokens.textureHandle, 0);
    cfg.fenceHandle = GetUInt64Setting(settings, HdTransferSettingsTokens.fenceHandle, 0);
    cfg.adapterLuid = GetUInt64Setting(settings, HdTransferSettingsTokens.adapterLuid, 0);
    cfg.transferMode = ParseTransferMode(GetStringSetting(settings, HdTransferSettingsTokens.transferMode, "auto"));
    cfg.flipY = GetBoolSetting(settings, HdTransferSettingsTokens.flipY, true);
    cfg.waitTimeoutMs = GetUInt32Setting(settings, HdTransferSettingsTokens.waitTimeoutMs, 100);
    cfg.firstFenceValue = GetUInt64Setting(settings, HdTransferSettingsTokens.firstFenceValue, 1);
    cfg.bidirectionalFence = GetBoolSetting(settings, HdTransferSettingsTokens.bidirectionalFence, true);
    cfg.reconnectToken = GetUInt64Setting(settings, HdTransferSettingsTokens.reconnectToken, 0);
    cfg.clearColor = GetVec4fSetting(settings, HdTransferSettingsTokens.clearColor, GfVec4f(0.0f, 0.0f, 0.0f, 1.0f));
    return cfg;
}

bool IsSupportedDxgiFormat(DXGI_FORMAT fmt, bool* outSwapRB)
{
    switch (fmt) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        if (outSwapRB) {
            *outSwapRB = false;
        }
        return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        if (outSwapRB) {
            *outSwapRB = true;
        }
        return true;
    default:
        return false;
    }
}

bool HdFormatToHgiColorFormat(HdFormat format, HgiFormat* outHgiFormat)
{
    switch (format) {
    case HdFormatUNorm8Vec4:
        *outHgiFormat = HgiFormatUNorm8Vec4;
        return true;
    case HdFormatFloat16Vec4:
        *outHgiFormat = HgiFormatFloat16Vec4;
        return true;
    case HdFormatFloat32Vec4:
        *outHgiFormat = HgiFormatFloat32Vec4;
        return true;
    default:
        return false;
    }
}

bool HdFormatToGlReadbackParams(HdFormat format, GLenum* outFormat, GLenum* outType)
{
    switch (format) {
    case HdFormatUNorm8Vec4:
        *outFormat = GL_RGBA;
        *outType = GL_UNSIGNED_BYTE;
        return true;
    case HdFormatFloat16Vec4:
        *outFormat = GL_RGBA;
        *outType = GL_HALF_FLOAT;
        return true;
    case HdFormatFloat32Vec4:
        *outFormat = GL_RGBA;
        *outType = GL_FLOAT;
        return true;
    default:
        return false;
    }
}

uint8_t FloatToUNorm8(float v)
{
    float clamped = (std::max)(0.0f, (std::min)(1.0f, v));
    return static_cast<uint8_t>(std::lround(clamped * 255.0f));
}

void DrainGlErrors()
{
    if (::wglGetCurrentContext() == nullptr) {
        return;
    }
    while (glGetError() != GL_NO_ERROR) {
    }
}

class ScopedGlState
{
public:
    ScopedGlState()
    {
        if (::wglGetCurrentContext() == nullptr) {
            return;
        }
        _valid = true;
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &_drawFbo);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &_readFbo);
        glGetIntegerv(GL_VIEWPORT, _viewport);
        _scissorEnabled = glIsEnabled(GL_SCISSOR_TEST);
        _depthEnabled = glIsEnabled(GL_DEPTH_TEST);
        _stencilEnabled = glIsEnabled(GL_STENCIL_TEST);
        _blendEnabled = glIsEnabled(GL_BLEND);
        _cullEnabled = glIsEnabled(GL_CULL_FACE);
        _srgbEnabled = glIsEnabled(GL_FRAMEBUFFER_SRGB);
        glGetBooleanv(GL_COLOR_WRITEMASK, _colorMask);
        glGetIntegerv(GL_CURRENT_PROGRAM, &_program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &_vao);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &_activeTexture);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &_tex2dUnit0);
        if (glBindSampler) {
            glGetIntegerv(GL_SAMPLER_BINDING, &_samplerUnit0);
        }
        glGetIntegerv(GL_PACK_ALIGNMENT, &_packAlignment);
    }

    ~ScopedGlState()
    {
        if (!_valid || ::wglGetCurrentContext() == nullptr) {
            return;
        }
        glPixelStorei(GL_PACK_ALIGNMENT, _packAlignment);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(_tex2dUnit0));
        if (glBindSampler) {
            glBindSampler(0, static_cast<GLuint>(_samplerUnit0));
        }
        glActiveTexture(static_cast<GLenum>(_activeTexture));
        glBindVertexArray(static_cast<GLuint>(_vao));
        glUseProgram(static_cast<GLuint>(_program));
        glColorMask(_colorMask[0], _colorMask[1], _colorMask[2], _colorMask[3]);
        SetEnabled(GL_FRAMEBUFFER_SRGB, _srgbEnabled);
        SetEnabled(GL_CULL_FACE, _cullEnabled);
        SetEnabled(GL_BLEND, _blendEnabled);
        SetEnabled(GL_STENCIL_TEST, _stencilEnabled);
        SetEnabled(GL_DEPTH_TEST, _depthEnabled);
        SetEnabled(GL_SCISSOR_TEST, _scissorEnabled);
        glViewport(_viewport[0], _viewport[1], _viewport[2], _viewport[3]);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(_drawFbo));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(_readFbo));
    }

    ScopedGlState(ScopedGlState const&) = delete;
    ScopedGlState& operator=(ScopedGlState const&) = delete;

private:
    static void SetEnabled(GLenum cap, GLboolean enabled)
    {
        if (enabled) {
            glEnable(cap);
        } else {
            glDisable(cap);
        }
    }

    bool _valid = false;
    GLint _drawFbo = 0;
    GLint _readFbo = 0;
    GLint _viewport[4] = {};
    GLboolean _scissorEnabled = GL_FALSE;
    GLboolean _depthEnabled = GL_FALSE;
    GLboolean _stencilEnabled = GL_FALSE;
    GLboolean _blendEnabled = GL_FALSE;
    GLboolean _cullEnabled = GL_FALSE;
    GLboolean _srgbEnabled = GL_FALSE;
    GLboolean _colorMask[4] = {GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
    GLint _program = 0;
    GLint _vao = 0;
    GLint _activeTexture = GL_TEXTURE0;
    GLint _tex2dUnit0 = 0;
    GLint _samplerUnit0 = 0;
    GLint _packAlignment = 4;
};

// -----------------------------------------------------------------------------
// Target process & window monitor (crash + restart resilient)
// -----------------------------------------------------------------------------

class HdTransferProcessMonitor
{
public:
    void Reset()
    {
        _current = TargetIdentity{};
        _hasConnectedIdentity = false;
    }

    TargetIdentity Refresh(HdTransferConfig const& cfg, bool* outIdentityChanged)
    {
        if (outIdentityChanged) {
            *outIdentityChanged = false;
        }

        TargetIdentity resolved = ResolveTarget(cfg);
        bool changed = false;

        if (!resolved.alive) {
            if (_current.alive) {
                changed = true;
            }
            _current = TargetIdentity{};
        } else {
            if (!_hasConnectedIdentity || !_current.alive || !_current.SameProcessAndWindow(resolved)) {
                changed = true;
            }
            _current = resolved;
            _hasConnectedIdentity = true;
        }

        if (outIdentityChanged) {
            *outIdentityChanged = changed;
        }
        return _current;
    }

private:
    static bool QueryProcessAliveAndCreationTime(DWORD pid, uint64_t* outCreationTime)
    {
        if (pid == 0) {
            return false;
        }
        ScopedHandle proc(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, pid));
        if (!proc) {
            return false;
        }
        DWORD waitResult = ::WaitForSingleObject(proc.Get(), 0);
        if (waitResult != WAIT_TIMEOUT) {
            return false;
        }
        FILETIME creation{}, exitTime{}, kernel{}, user{};
        if (!::GetProcessTimes(proc.Get(), &creation, &exitTime, &kernel, &user)) {
            return false;
        }
        if (outCreationTime) {
            *outCreationTime = FileTimeToUInt64(creation);
        }
        return true;
    }

    static HWND FindWindowByConfig(HdTransferConfig const& cfg)
    {
        if (cfg.windowClass.empty() && cfg.windowTitle.empty()) {
            return nullptr;
        }
        std::wstring cls = Utf8ToWide(cfg.windowClass);
        std::wstring title = Utf8ToWide(cfg.windowTitle);
        return ::FindWindowW(
            cls.empty() ? nullptr : cls.c_str(),
            title.empty() ? nullptr : title.c_str());
    }

    TargetIdentity ResolveTarget(HdTransferConfig const& cfg) const
    {
        TargetIdentity id;

        HWND candidateHwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(cfg.hwnd));
        if (candidateHwnd != nullptr && ::IsWindow(candidateHwnd)) {
            DWORD windowPid = 0;
            ::GetWindowThreadProcessId(candidateHwnd, &windowPid);
            uint64_t creationTime = 0;
            if (QueryProcessAliveAndCreationTime(windowPid, &creationTime)) {
                id.pid = windowPid;
                id.hwnd = candidateHwnd;
                id.creationTime = creationTime;
                id.alive = true;
                return id;
            }
        }

        HWND foundHwnd = FindWindowByConfig(cfg);
        if (foundHwnd != nullptr && ::IsWindow(foundHwnd)) {
            DWORD windowPid = 0;
            ::GetWindowThreadProcessId(foundHwnd, &windowPid);
            uint64_t creationTime = 0;
            if (QueryProcessAliveAndCreationTime(windowPid, &creationTime)) {
                id.pid = windowPid;
                id.hwnd = foundHwnd;
                id.creationTime = creationTime;
                id.alive = true;
                return id;
            }
        }

        if (cfg.processId != 0) {
            uint64_t creationTime = 0;
            if (QueryProcessAliveAndCreationTime(cfg.processId, &creationTime)) {
                id.pid = cfg.processId;
                id.hwnd = nullptr;
                id.creationTime = creationTime;
                id.alive = true;
                return id;
            }
        }

        if (cfg.processId == 0 && cfg.hwnd == 0
            && cfg.windowClass.empty() && cfg.windowTitle.empty()
            && !cfg.textureName.empty()) {
            id.pid = 0;
            id.hwnd = nullptr;
            id.creationTime = 0;
            id.alive = true;
            return id;
        }

        return id;
    }

    TargetIdentity _current;
    bool _hasConnectedIdentity = false;
};

// -----------------------------------------------------------------------------
// OpenGL / D3D12 Interop (GL_EXT_memory_object_win32 & GL_EXT_semaphore_win32)
// -----------------------------------------------------------------------------

class HdTransferOpenGLInterop
{
public:
    ~HdTransferOpenGLInterop()
    {
        Reset();
    }

    bool QueryContextLuid(uint64_t* outLuid)
    {
        if (outLuid) {
            *outLuid = 0;
        }
        if (!EnsureGlReady()) {
            return false;
        }
        if (!glGetUnsignedBytevEXT) {
            return false;
        }
        DrainGlErrors();
        GLubyte luidBytes[GL_LUID_SIZE_EXT] = {};
        glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT, luidBytes);
        if (glGetError() != GL_NO_ERROR) {
            return false;
        }
        LUID luid{};
        std::memcpy(&luid, luidBytes, sizeof(LUID));
        uint64_t value = LuidToUInt64(luid);
        if (value == 0) {
            return false;
        }
        if (outLuid) {
            *outLuid = value;
        }
        return true;
    }

    bool IsImported() const
    {
        return _memoryObject != 0 && _importedTexture != 0;
    }

    bool IsSupported()
    {
        return EnsureGlReady();
    }

    bool HasSemaphore() const
    {
        return _hasSemaphore;
    }

    void Reset()
    {
        HGLRC curCtx = ::wglGetCurrentContext();
        bool canCallGl = (curCtx != nullptr && curCtx == _context);
        if (canCallGl) {
            if (_internalColorTex != 0) {
                glDeleteTextures(1, &_internalColorTex);
            }
            if (_importedTexture != 0) {
                glDeleteTextures(1, &_importedTexture);
            }
            if (_memoryObject != 0 && glDeleteMemoryObjectsEXT) {
                glDeleteMemoryObjectsEXT(1, &_memoryObject);
            }
            if (_semaphore != 0 && glDeleteSemaphoresEXT) {
                glDeleteSemaphoresEXT(1, &_semaphore);
            }
            if (_fbo != 0 && glDeleteFramebuffers) {
                glDeleteFramebuffers(1, &_fbo);
            }
            if (_vao != 0 && glDeleteVertexArrays) {
                glDeleteVertexArrays(1, &_vao);
            }
            if (_program != 0 && glDeleteProgram) {
                glDeleteProgram(_program);
            }
        }

        _internalColorTex = 0;
        _internalTexW = 0;
        _internalTexH = 0;
        _importedTexture = 0;
        _memoryObject = 0;
        _semaphore = 0;
        _fbo = 0;
        _vao = 0;
        _program = 0;
        _uTexLoc = -1;
        _uFlipYLoc = -1;
        _uSwapRBLoc = -1;
        _srcWidth = 0;
        _srcHeight = 0;
        _swapRB = false;
        _hasSemaphore = false;
        _context = nullptr;
        _glChecked = false;
        _glSupported = false;
    }

    bool ImportSharedResources(
        HANDLE textureNtHandle,
        UINT64 allocationSize,
        uint32_t width,
        uint32_t height,
        bool swapRB,
        HANDLE fenceNtHandle)
    {
        if (textureNtHandle == nullptr || textureNtHandle == INVALID_HANDLE_VALUE
            || allocationSize == 0 || width == 0 || height == 0) {
            return false;
        }
        if (!EnsureGlReady()) {
            return false;
        }

        ReleaseImportedResourcesOnly();

        ScopedGlState stateGuard;
        DrainGlErrors();

        glCreateMemoryObjectsEXT(1, &_memoryObject);
        if (_memoryObject == 0 || glGetError() != GL_NO_ERROR) {
            TF_WARN("hdTransfer: glCreateMemoryObjectsEXT failed.");
            ReleaseImportedResourcesOnly();
            return false;
        }

        GLint dedicated = GL_TRUE;
        glMemoryObjectParameterivEXT(_memoryObject, GL_DEDICATED_MEMORY_OBJECT_EXT, &dedicated);
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            TF_WARN("hdTransfer: glMemoryObjectParameterivEXT(GL_DEDICATED_MEMORY_OBJECT_EXT) failed (0x%x).", err);
            ReleaseImportedResourcesOnly();
            return false;
        }

        glImportMemoryWin32HandleEXT(
            _memoryObject,
            static_cast<GLuint64>(allocationSize),
            GL_HANDLE_TYPE_D3D12_RESOURCE_EXT,
            textureNtHandle);
        err = glGetError();
        if (err != GL_NO_ERROR) {
            TF_WARN("hdTransfer: glImportMemoryWin32HandleEXT(D3D12_RESOURCE) failed (0x%x).", err);
            ReleaseImportedResourcesOnly();
            return false;
        }

        glGenTextures(1, &_importedTexture);
        glBindTexture(GL_TEXTURE_2D, _importedTexture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_TILING_EXT, GL_OPTIMAL_TILING_EXT);
        glTexStorageMem2DEXT(
            GL_TEXTURE_2D,
            1,
            GL_RGBA8,
            static_cast<GLsizei>(width),
            static_cast<GLsizei>(height),
            _memoryObject,
            0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        err = glGetError();
        if (err != GL_NO_ERROR) {
            TF_WARN("hdTransfer: glTexStorageMem2DEXT failed (0x%x).", err);
            ReleaseImportedResourcesOnly();
            return false;
        }

        if (fenceNtHandle != nullptr && fenceNtHandle != INVALID_HANDLE_VALUE) {
            glGenSemaphoresEXT(1, &_semaphore);
            glImportSemaphoreWin32HandleEXT(
                _semaphore,
                GL_HANDLE_TYPE_D3D12_FENCE_EXT,
                fenceNtHandle);
            err = glGetError();
            if (_semaphore == 0 || err != GL_NO_ERROR) {
                TF_WARN("hdTransfer: glImportSemaphoreWin32HandleEXT(D3D12_FENCE) failed (0x%x).", err);
                ReleaseImportedResourcesOnly();
                return false;
            }
            _hasSemaphore = true;
        }

        if (!EnsureCopyPipeline()) {
            ReleaseImportedResourcesOnly();
            return false;
        }

        _srcWidth = width;
        _srcHeight = height;
        _swapRB = swapRB;
        return true;
    }

    bool CopyToTexture(
        GLuint dstTexture,
        uint32_t dstWidth,
        uint32_t dstHeight,
        bool flipY,
        uint64_t waitFenceValue,
        bool signalAfterCopy,
        uint64_t signalFenceValue)
    {
        if (!IsImported() || dstTexture == 0 || dstWidth == 0 || dstHeight == 0) {
            return false;
        }
        if (::wglGetCurrentContext() != _context) {
            return false;
        }

        ScopedGlState stateGuard;
        DrainGlErrors();

        if (_hasSemaphore && waitFenceValue > 0) {
            GLuint64 waitVal = static_cast<GLuint64>(waitFenceValue);
            glSemaphoreParameterui64vEXT(_semaphore, GL_D3D12_FENCE_VALUE_EXT, &waitVal);
            GLenum srcLayout = GL_LAYOUT_GENERAL_EXT;
            glWaitSemaphoreEXT(_semaphore, 0, nullptr, 1, &_importedTexture, &srcLayout);
            GLenum waitErr = glGetError();
            if (waitErr != GL_NO_ERROR) {
                TF_WARN("hdTransfer: glWaitSemaphoreEXT failed (0x%x).", waitErr);
                return false;
            }
        }

        glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dstTexture, 0);
        GLenum fbStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (fbStatus != GL_FRAMEBUFFER_COMPLETE) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            TF_WARN("hdTransfer: destination FBO incomplete (0x%x).", fbStatus);
            return false;
        }

        glViewport(0, 0, static_cast<GLsizei>(dstWidth), static_cast<GLsizei>(dstHeight));
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_BLEND);
        glDisable(GL_CULL_FACE);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glUseProgram(_program);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, _importedTexture);
        if (glBindSampler) {
            glBindSampler(0, 0);
        }
        GLint filter = (dstWidth == _srcWidth && dstHeight == _srcHeight) ? GL_NEAREST : GL_LINEAR;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);

        glUniform1i(_uTexLoc, 0);
        glUniform1i(_uFlipYLoc, flipY ? 1 : 0);
        glUniform1i(_uSwapRBLoc, _swapRB ? 1 : 0);

        glBindVertexArray(_vao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);

        if (_hasSemaphore && signalAfterCopy) {
            GLuint64 signalVal = static_cast<GLuint64>(signalFenceValue);
            glSemaphoreParameterui64vEXT(_semaphore, GL_D3D12_FENCE_VALUE_EXT, &signalVal);
            GLenum dstLayout = GL_LAYOUT_GENERAL_EXT;
            glSignalSemaphoreEXT(_semaphore, 0, nullptr, 1, &_importedTexture, &dstLayout);
            GLenum sigErr = glGetError();
            if (sigErr != GL_NO_ERROR) {
                TF_WARN("hdTransfer: glSignalSemaphoreEXT failed (0x%x).", sigErr);
                return false;
            }
        }

        glFlush();

        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            TF_WARN("hdTransfer: OpenGL interop copy encountered GL error 0x%x.", err);
            return false;
        }
        return true;
    }

    bool ClearTexture(GLuint dstTexture, uint32_t dstWidth, uint32_t dstHeight, GfVec4f const& color)
    {
        if (dstTexture == 0 || dstWidth == 0 || dstHeight == 0) {
            return false;
        }
        if (!EnsureGlReady() || !EnsureCopyPipeline()) {
            return false;
        }

        ScopedGlState stateGuard;
        DrainGlErrors();

        glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dstTexture, 0);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
            return false;
        }
        glViewport(0, 0, static_cast<GLsizei>(dstWidth), static_cast<GLsizei>(dstHeight));
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_FRAMEBUFFER_SRGB);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(color[0], color[1], color[2], color[3]);
        glClear(GL_COLOR_BUFFER_BIT);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
        return glGetError() == GL_NO_ERROR;
    }

    GLuint EnsureInternalColorTexture(uint32_t width, uint32_t height)
    {
        if (width == 0 || height == 0 || !EnsureGlReady()) {
            return 0;
        }
        if (_internalColorTex != 0 && _internalTexW == width && _internalTexH == height) {
            return _internalColorTex;
        }

        ScopedGlState stateGuard;
        DrainGlErrors();
        if (_internalColorTex != 0) {
            glDeleteTextures(1, &_internalColorTex);
            _internalColorTex = 0;
        }
        glGenTextures(1, &_internalColorTex);
        glBindTexture(GL_TEXTURE_2D, _internalColorTex);
        glTexImage2D(
            GL_TEXTURE_2D,
            0,
            GL_RGBA8,
            static_cast<GLsizei>(width),
            static_cast<GLsizei>(height),
            0,
            GL_RGBA,
            GL_UNSIGNED_BYTE,
            nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        if (glGetError() != GL_NO_ERROR) {
            if (_internalColorTex != 0) {
                glDeleteTextures(1, &_internalColorTex);
                _internalColorTex = 0;
            }
            return 0;
        }
        _internalTexW = width;
        _internalTexH = height;
        return _internalColorTex;
    }

    static bool ReadbackGlTexture(
        GLuint texture,
        HdFormat format,
        uint32_t width,
        uint32_t height,
        std::vector<uint8_t>* outBuffer)
    {
        if (texture == 0 || width == 0 || height == 0 || outBuffer == nullptr) {
            return false;
        }
        if (::wglGetCurrentContext() == nullptr) {
            return false;
        }
        GLenum glFormat = 0;
        GLenum glType = 0;
        if (!HdFormatToGlReadbackParams(format, &glFormat, &glType)) {
            return false;
        }

        size_t expectedBytes = static_cast<size_t>(width) * static_cast<size_t>(height) * HdDataSizeOfFormat(format);
        outBuffer->resize(expectedBytes);

        ScopedGlState stateGuard;
        DrainGlErrors();
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glGetTexImage(GL_TEXTURE_2D, 0, glFormat, glType, outBuffer->data());
        return glGetError() == GL_NO_ERROR;
    }

private:
    bool EnsureGlReady()
    {
        HGLRC curCtx = ::wglGetCurrentContext();
        if (curCtx == nullptr) {
            return false;
        }
        if (_context != nullptr && _context != curCtx) {
            Reset();
        }
        if (_glChecked && _context == curCtx) {
            return _glSupported;
        }

        _context = curCtx;
        _glChecked = true;
        _glSupported = false;

        glewExperimental = GL_TRUE;
        GLenum glewErr = glewInit();
        DrainGlErrors();
        if (glewErr != GLEW_OK) {
            TF_WARN("hdTransfer: glewInit failed (%s).",
                reinterpret_cast<char const*>(glewGetErrorString(glewErr)));
            return false;
        }

        bool hasMemoryObj = (GLEW_EXT_memory_object != GL_FALSE)
            && (GLEW_EXT_memory_object_win32 != GL_FALSE)
            && glCreateMemoryObjectsEXT != nullptr
            && glDeleteMemoryObjectsEXT != nullptr
            && glMemoryObjectParameterivEXT != nullptr
            && glImportMemoryWin32HandleEXT != nullptr
            && glTexStorageMem2DEXT != nullptr;

        bool hasSemaphore = (GLEW_EXT_semaphore != GL_FALSE)
            && (GLEW_EXT_semaphore_win32 != GL_FALSE)
            && glGenSemaphoresEXT != nullptr
            && glDeleteSemaphoresEXT != nullptr
            && glImportSemaphoreWin32HandleEXT != nullptr
            && glSemaphoreParameterui64vEXT != nullptr
            && glWaitSemaphoreEXT != nullptr
            && glSignalSemaphoreEXT != nullptr;

        bool hasCorePipeline = glGenFramebuffers != nullptr
            && glBindFramebuffer != nullptr
            && glFramebufferTexture2D != nullptr
            && glCheckFramebufferStatus != nullptr
            && glDeleteFramebuffers != nullptr
            && glGenVertexArrays != nullptr
            && glBindVertexArray != nullptr
            && glDeleteVertexArrays != nullptr
            && glCreateShader != nullptr
            && glShaderSource != nullptr
            && glCompileShader != nullptr
            && glGetShaderiv != nullptr
            && glDeleteShader != nullptr
            && glCreateProgram != nullptr
            && glAttachShader != nullptr
            && glLinkProgram != nullptr
            && glGetProgramiv != nullptr
            && glDeleteProgram != nullptr
            && glUseProgram != nullptr
            && glGetUniformLocation != nullptr
            && glUniform1i != nullptr
            && glActiveTexture != nullptr;

        if (!hasMemoryObj || !hasSemaphore || !hasCorePipeline) {
            TF_WARN("hdTransfer: OpenGL context lacks required D3D12 interop extensions "
                    "(GL_EXT_memory_object_win32 / GL_EXT_semaphore_win32).");
            return false;
        }

        _glSupported = true;
        return true;
    }

    void ReleaseImportedResourcesOnly()
    {
        HGLRC curCtx = ::wglGetCurrentContext();
        bool canCallGl = (curCtx != nullptr && curCtx == _context);
        if (canCallGl) {
            if (_importedTexture != 0) {
                glDeleteTextures(1, &_importedTexture);
            }
            if (_memoryObject != 0 && glDeleteMemoryObjectsEXT) {
                glDeleteMemoryObjectsEXT(1, &_memoryObject);
            }
            if (_semaphore != 0 && glDeleteSemaphoresEXT) {
                glDeleteSemaphoresEXT(1, &_semaphore);
            }
        }
        _importedTexture = 0;
        _memoryObject = 0;
        _semaphore = 0;
        _srcWidth = 0;
        _srcHeight = 0;
        _swapRB = false;
        _hasSemaphore = false;
    }

    static GLuint CompileShader(GLenum type, char const* source)
    {
        GLuint shader = glCreateShader(type);
        if (shader == 0) {
            return 0;
        }
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint compiled = GL_FALSE;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled != GL_TRUE) {
            char log[512] = {};
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            TF_WARN("hdTransfer: GLSL shader compile failed: %s", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    bool EnsureCopyPipeline()
    {
        if (_fbo != 0 && _vao != 0 && _program != 0) {
            return true;
        }

        if (_fbo == 0) {
            glGenFramebuffers(1, &_fbo);
        }
        if (_vao == 0) {
            glGenVertexArrays(1, &_vao);
        }
        if (_program == 0) {
            static char const* kVsSource = R"GLSL(
#version 330 core
out vec2 vUv;
void main() {
    vec2 p = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    vUv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
}
)GLSL";
            static char const* kFsSource = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uTex;
uniform int uFlipY;
uniform int uSwapRB;
out vec4 oColor;
void main() {
    vec2 uv = vec2(vUv.x, (uFlipY != 0) ? (1.0 - vUv.y) : vUv.y);
    vec4 c = texture(uTex, uv);
    oColor = (uSwapRB != 0) ? c.bgra : c;
}
)GLSL";
            GLuint vs = CompileShader(GL_VERTEX_SHADER, kVsSource);
            GLuint fs = CompileShader(GL_FRAGMENT_SHADER, kFsSource);
            if (vs == 0 || fs == 0) {
                if (vs != 0) glDeleteShader(vs);
                if (fs != 0) glDeleteShader(fs);
                return false;
            }
            GLuint prog = glCreateProgram();
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glLinkProgram(prog);
            glDeleteShader(vs);
            glDeleteShader(fs);

            GLint linked = GL_FALSE;
            glGetProgramiv(prog, GL_LINK_STATUS, &linked);
            if (linked != GL_TRUE) {
                char log[512] = {};
                glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
                TF_WARN("hdTransfer: GLSL program link failed: %s", log);
                glDeleteProgram(prog);
                return false;
            }
            _program = prog;
            _uTexLoc = glGetUniformLocation(_program, "uTex");
            _uFlipYLoc = glGetUniformLocation(_program, "uFlipY");
            _uSwapRBLoc = glGetUniformLocation(_program, "uSwapRB");
        }

        return _fbo != 0 && _vao != 0 && _program != 0;
    }

    HGLRC _context = nullptr;
    bool _glChecked = false;
    bool _glSupported = false;

    GLuint _memoryObject = 0;
    GLuint _importedTexture = 0;
    GLuint _semaphore = 0;
    GLuint _fbo = 0;
    GLuint _vao = 0;
    GLuint _program = 0;
    GLint _uTexLoc = -1;
    GLint _uFlipYLoc = -1;
    GLint _uSwapRBLoc = -1;

    GLuint _internalColorTex = 0;
    uint32_t _internalTexW = 0;
    uint32_t _internalTexH = 0;

    uint32_t _srcWidth = 0;
    uint32_t _srcHeight = 0;
    bool _swapRB = false;
    bool _hasSemaphore = false;
};

// -----------------------------------------------------------------------------
// D3D12 shared resource backend (shared metadata, fence check, and CPU readback)
// -----------------------------------------------------------------------------

class HdTransferD3D12Backend
{
public:
    ~HdTransferD3D12Backend()
    {
        Reset();
    }

    void Reset()
    {
        if (_queue && _internalFence && _internalFenceEvent) {
            UINT64 flushVal = ++_internalFenceValue;
            if (SUCCEEDED(_queue->Signal(_internalFence.Get(), flushVal))) {
                if (_internalFence->GetCompletedValue() < flushVal) {
                    if (SUCCEEDED(_internalFence->SetEventOnCompletion(flushVal, _internalFenceEvent.Get()))) {
                        ::WaitForSingleObject(_internalFenceEvent.Get(), 1000);
                    }
                }
            }
        }
        _readbackBuffer.Reset();
        _commandList.Reset();
        _commandAllocator.Reset();
        _queue.Reset();
        _internalFence.Reset();
        _sharedFence.Reset();
        _sharedTexture.Reset();
        _device.Reset();
        _internalFenceEvent.Reset();
        _sharedFenceEvent.Reset();

        _adapterLuid = 0;
        _width = 0;
        _height = 0;
        _allocationSize = 0;
        _swapRB = false;
        _readbackFootprint = {};
        _readbackTotalBytes = 0;
        _internalFenceValue = 0;
    }

    bool IsConnected() const
    {
        return _device != nullptr && _sharedTexture != nullptr;
    }

    uint64_t GetAdapterLuid() const { return _adapterLuid; }
    uint32_t GetWidth() const { return _width; }
    uint32_t GetHeight() const { return _height; }
    UINT64 GetAllocationSize() const { return _allocationSize; }
    bool NeedsSwapRB() const { return _swapRB; }
    bool HasSharedFence() const { return _sharedFence != nullptr; }

    bool CheckDeviceAndFenceHealthy() const
    {
        if (!_device || !_sharedTexture) {
            return false;
        }
        if (FAILED(_device->GetDeviceRemovedReason())) {
            return false;
        }
        if (_sharedFence && _sharedFence->GetCompletedValue() == UINT64_MAX) {
            return false;
        }
        return true;
    }

    UINT64 GetSharedFenceCompletedValue() const
    {
        return _sharedFence ? _sharedFence->GetCompletedValue() : 0;
    }

    bool Connect(
        HdTransferConfig const& cfg,
        TargetIdentity const& target,
        uint64_t preferredAdapterLuid,
        ScopedHandle* outTextureNtHandle,
        ScopedHandle* outFenceNtHandle)
    {
        Reset();
        if (outTextureNtHandle) {
            outTextureNtHandle->Reset();
        }
        if (outFenceNtHandle) {
            outFenceNtHandle->Reset();
        }

        uint64_t desiredLuid = (cfg.adapterLuid != 0) ? cfg.adapterLuid : preferredAdapterLuid;
        if (!CreateDevice(desiredLuid)) {
            return false;
        }

        ScopedHandle texHandle;
        if (!AcquireSharedNtHandle(cfg.textureName, cfg.textureHandle, target.pid, &texHandle)) {
            Reset();
            return false;
        }

        HRESULT hr = _device->OpenSharedHandle(texHandle.Get(), IID_PPV_ARGS(&_sharedTexture));
        if (FAILED(hr) || !_sharedTexture) {
            TF_WARN("hdTransfer: ID3D12Device::OpenSharedHandle(texture) failed (0x%08x).",
                static_cast<unsigned>(hr));
            Reset();
            return false;
        }

        D3D12_RESOURCE_DESC desc = _sharedTexture->GetDesc();
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D
            || desc.Width == 0
            || desc.Height == 0
            || desc.SampleDesc.Count != 1) {
            TF_WARN("hdTransfer: shared texture must be a non-MSAA 2D texture.");
            Reset();
            return false;
        }
        if (!IsSupportedDxgiFormat(desc.Format, &_swapRB)) {
            TF_WARN("hdTransfer: unsupported shared DXGI_FORMAT (%d). Expected R8G8B8A8 or B8G8R8A8.",
                static_cast<int>(desc.Format));
            Reset();
            return false;
        }

        _width = static_cast<uint32_t>(desc.Width);
        _height = static_cast<uint32_t>(desc.Height);
        D3D12_RESOURCE_ALLOCATION_INFO allocInfo = _device->GetResourceAllocationInfo(0, 1, &desc);
        _allocationSize = allocInfo.SizeInBytes;

        ScopedHandle fenceHandle;
        bool hasFenceConfig = !cfg.fenceName.empty() || cfg.fenceHandle != 0;
        if (hasFenceConfig) {
            if (!AcquireSharedNtHandle(cfg.fenceName, cfg.fenceHandle, target.pid, &fenceHandle)) {
                Reset();
                return false;
            }
            hr = _device->OpenSharedHandle(fenceHandle.Get(), IID_PPV_ARGS(&_sharedFence));
            if (FAILED(hr) || !_sharedFence) {
                TF_WARN("hdTransfer: ID3D12Device::OpenSharedHandle(fence) failed (0x%08x).",
                    static_cast<unsigned>(hr));
                Reset();
                return false;
            }
        }

        if (outTextureNtHandle) {
            *outTextureNtHandle = std::move(texHandle);
        }
        if (outFenceNtHandle) {
            *outFenceNtHandle = std::move(fenceHandle);
        }
        return true;
    }

    CaptureStatus CaptureToCpuRgba8(
        uint64_t waitFenceValue,
        uint32_t waitTimeoutMs,
        bool signalAfterCopy,
        uint64_t signalFenceValue,
        bool flipY,
        std::vector<uint8_t>* outRgba8)
    {
        if (!CheckDeviceAndFenceHealthy() || outRgba8 == nullptr) {
            return CaptureStatus::DeviceLostOrError;
        }
        if (!EnsureReadbackPipeline()) {
            return CaptureStatus::DeviceLostOrError;
        }

        if (_sharedFence && waitFenceValue > 0) {
            UINT64 completed = _sharedFence->GetCompletedValue();
            if (completed == UINT64_MAX) {
                return CaptureStatus::DeviceLostOrError;
            }
            if (completed < waitFenceValue) {
                if (waitTimeoutMs == 0) {
                    return CaptureStatus::Timeout;
                }
                ::ResetEvent(_sharedFenceEvent.Get());
                HRESULT hr = _sharedFence->SetEventOnCompletion(waitFenceValue, _sharedFenceEvent.Get());
                if (FAILED(hr)) {
                    return CaptureStatus::DeviceLostOrError;
                }
                DWORD waitRes = ::WaitForSingleObject(_sharedFenceEvent.Get(), waitTimeoutMs);
                if (waitRes == WAIT_TIMEOUT) {
                    return CaptureStatus::Timeout;
                }
                if (waitRes != WAIT_OBJECT_0) {
                    return CaptureStatus::DeviceLostOrError;
                }
                if (_sharedFence->GetCompletedValue() == UINT64_MAX) {
                    return CaptureStatus::DeviceLostOrError;
                }
            }
        }

        if (FAILED(_commandAllocator->Reset())
            || FAILED(_commandList->Reset(_commandAllocator.Get(), nullptr))) {
            return CaptureStatus::DeviceLostOrError;
        }

        D3D12_TEXTURE_COPY_LOCATION srcLoc{};
        srcLoc.pResource = _sharedTexture.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        srcLoc.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION dstLoc{};
        dstLoc.pResource = _readbackBuffer.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstLoc.PlacedFootprint = _readbackFootprint;

        _commandList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        if (FAILED(_commandList->Close())) {
            return CaptureStatus::DeviceLostOrError;
        }

        ID3D12CommandList* lists[] = {_commandList.Get()};
        _queue->ExecuteCommandLists(1, lists);

        if (_sharedFence && signalAfterCopy) {
            if (FAILED(_queue->Signal(_sharedFence.Get(), signalFenceValue))) {
                return CaptureStatus::DeviceLostOrError;
            }
        }

        UINT64 copyDoneValue = ++_internalFenceValue;
        if (FAILED(_queue->Signal(_internalFence.Get(), copyDoneValue))) {
            return CaptureStatus::DeviceLostOrError;
        }
        if (_internalFence->GetCompletedValue() < copyDoneValue) {
            ::ResetEvent(_internalFenceEvent.Get());
            if (FAILED(_internalFence->SetEventOnCompletion(copyDoneValue, _internalFenceEvent.Get()))) {
                return CaptureStatus::DeviceLostOrError;
            }
            DWORD waitRes = ::WaitForSingleObject(_internalFenceEvent.Get(), 5000);
            if (waitRes != WAIT_OBJECT_0) {
                return CaptureStatus::DeviceLostOrError;
            }
        }

        D3D12_RANGE readRange{0, static_cast<SIZE_T>(_readbackTotalBytes)};
        void* mapped = nullptr;
        if (FAILED(_readbackBuffer->Map(0, &readRange, &mapped)) || mapped == nullptr) {
            return CaptureStatus::DeviceLostOrError;
        }

        size_t rowBytes = static_cast<size_t>(_width) * 4;
        outRgba8->resize(rowBytes * static_cast<size_t>(_height));

        auto const* srcBase = static_cast<uint8_t const*>(mapped);
        size_t srcPitch = static_cast<size_t>(_readbackFootprint.Footprint.RowPitch);

        for (uint32_t y = 0; y < _height; ++y) {
            uint32_t dstY = flipY ? (_height - 1 - y) : y;
            uint8_t const* srcRow = srcBase + static_cast<size_t>(y) * srcPitch;
            uint8_t* dstRow = outRgba8->data() + static_cast<size_t>(dstY) * rowBytes;

            if (!_swapRB) {
                std::memcpy(dstRow, srcRow, rowBytes);
            } else {
                for (uint32_t x = 0; x < _width; ++x) {
                    dstRow[x * 4 + 0] = srcRow[x * 4 + 2];
                    dstRow[x * 4 + 1] = srcRow[x * 4 + 1];
                    dstRow[x * 4 + 2] = srcRow[x * 4 + 0];
                    dstRow[x * 4 + 3] = srcRow[x * 4 + 3];
                }
            }
        }

        D3D12_RANGE emptyWritten{0, 0};
        _readbackBuffer->Unmap(0, &emptyWritten);
        return CaptureStatus::Ok;
    }

private:
    bool CreateDevice(uint64_t desiredAdapterLuid)
    {
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(::CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) {
            return false;
        }

        ComPtr<IDXGIAdapter1> selectedAdapter;
        if (desiredAdapterLuid != 0) {
            LUID luid{};
            luid.LowPart = static_cast<DWORD>(desiredAdapterLuid & 0xffffffffull);
            luid.HighPart = static_cast<LONG>((desiredAdapterLuid >> 32) & 0xffffffffull);
            if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&selectedAdapter)))) {
                TF_WARN("hdTransfer: failed to find DXGI adapter matching LUID 0x%llx.",
                    static_cast<unsigned long long>(desiredAdapterLuid));
                return false;
            }
        } else {
            for (UINT i = 0; factory->EnumAdapters1(i, &selectedAdapter) != DXGI_ERROR_NOT_FOUND; ++i) {
                DXGI_ADAPTER_DESC1 desc{};
                selectedAdapter->GetDesc1(&desc);
                if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
                    selectedAdapter.Reset();
                    continue;
                }
                if (SUCCEEDED(::D3D12CreateDevice(selectedAdapter.Get(), D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), nullptr))) {
                    break;
                }
                selectedAdapter.Reset();
            }
            if (!selectedAdapter) {
                factory->EnumWarpAdapter(IID_PPV_ARGS(&selectedAdapter));
            }
        }

        if (!selectedAdapter) {
            return false;
        }

        HRESULT hr = ::D3D12CreateDevice(selectedAdapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&_device));
        if (FAILED(hr) || !_device) {
            return false;
        }
        _adapterLuid = LuidToUInt64(_device->GetAdapterLuid());
        return true;
    }

    bool AcquireSharedNtHandle(
        std::string const& name,
        uint64_t remoteHandleValue,
        DWORD targetPid,
        ScopedHandle* outHandle) const
    {
        if (!name.empty()) {
            std::wstring wideName = Utf8ToWide(name);
            HANDLE h = nullptr;
            HRESULT hr = _device->OpenSharedHandleByName(wideName.c_str(), GENERIC_ALL, &h);
            if (SUCCEEDED(hr) && h != nullptr) {
                outHandle->Reset(h);
                return true;
            }
        }

        if (remoteHandleValue != 0 && targetPid != 0) {
            ScopedHandle srcProc(::OpenProcess(PROCESS_DUP_HANDLE, FALSE, targetPid));
            if (srcProc) {
                HANDLE localHandle = nullptr;
                HANDLE srcHandle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(remoteHandleValue));
                if (::DuplicateHandle(
                        srcProc.Get(),
                        srcHandle,
                        ::GetCurrentProcess(),
                        &localHandle,
                        0,
                        FALSE,
                        DUPLICATE_SAME_ACCESS)) {
                    outHandle->Reset(localHandle);
                    return true;
                }
            }
        }

        return false;
    }

    bool EnsureReadbackPipeline()
    {
        if (_queue && _commandAllocator && _commandList && _readbackBuffer && _internalFence) {
            return true;
        }
        if (!_device || !_sharedTexture) {
            return false;
        }

        D3D12_COMMAND_QUEUE_DESC qdesc{};
        qdesc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
        if (FAILED(_device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&_queue)))) {
            qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(_device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&_queue)))) {
                return false;
            }
        }

        if (FAILED(_device->CreateCommandAllocator(qdesc.Type, IID_PPV_ARGS(&_commandAllocator)))) {
            return false;
        }
        if (FAILED(_device->CreateCommandList(0, qdesc.Type, _commandAllocator.Get(), nullptr, IID_PPV_ARGS(&_commandList)))) {
            return false;
        }
        _commandList->Close();

        if (FAILED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_internalFence)))) {
            return false;
        }

        if (!_internalFenceEvent) {
            _internalFenceEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        }
        if (!_sharedFenceEvent) {
            _sharedFenceEvent.Reset(::CreateEventW(nullptr, TRUE, FALSE, nullptr));
        }
        if (!_internalFenceEvent || !_sharedFenceEvent) {
            return false;
        }

        D3D12_RESOURCE_DESC texDesc = _sharedTexture->GetDesc();
        UINT numRows = 0;
        UINT64 rowSizeInBytes = 0;
        _device->GetCopyableFootprints(&texDesc, 0, 1, 0, &_readbackFootprint, &numRows, &rowSizeInBytes, &_readbackTotalBytes);

        D3D12_HEAP_PROPERTIES heapProps{};
        heapProps.Type = D3D12_HEAP_TYPE_READBACK;

        D3D12_RESOURCE_DESC bufDesc{};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = _readbackTotalBytes;
        bufDesc.Height = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels = 1;
        bufDesc.Format = DXGI_FORMAT_UNKNOWN;
        bufDesc.SampleDesc.Count = 1;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        if (FAILED(_device->CreateCommittedResource(
                &heapProps,
                D3D12_HEAP_FLAG_NONE,
                &bufDesc,
                D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr,
                IID_PPV_ARGS(&_readbackBuffer)))) {
            return false;
        }
        return true;
    }

    ComPtr<ID3D12Device> _device;
    ComPtr<ID3D12Resource> _sharedTexture;
    ComPtr<ID3D12Fence> _sharedFence;

    ComPtr<ID3D12CommandQueue> _queue;
    ComPtr<ID3D12CommandAllocator> _commandAllocator;
    ComPtr<ID3D12GraphicsCommandList> _commandList;
    ComPtr<ID3D12Resource> _readbackBuffer;
    ComPtr<ID3D12Fence> _internalFence;
    ScopedHandle _internalFenceEvent;
    ScopedHandle _sharedFenceEvent;

    uint64_t _adapterLuid = 0;
    uint32_t _width = 0;
    uint32_t _height = 0;
    UINT64 _allocationSize = 0;
    bool _swapRB = false;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT _readbackFootprint{};
    UINT64 _readbackTotalBytes = 0;
    UINT64 _internalFenceValue = 0;
};

// -----------------------------------------------------------------------------
// Hydra RenderBuffer (supports HgiTextureHandle GPU path + CPU Map() fallback)
// -----------------------------------------------------------------------------

class HdTransferRenderBuffer final : public HdRenderBuffer
{
public:
    HdTransferRenderBuffer(SdfPath const& id, Hgi* hgi)
        : HdRenderBuffer(id)
        , _hgi(hgi)
    {}

    ~HdTransferRenderBuffer() override
    {
        _Deallocate();
    }

    void SetHgi(Hgi* hgi)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_hgi == hgi) {
            return;
        }
        DestroyHgiTextureLocked();
        _hgi = hgi;
    }

    bool Allocate(GfVec3i const& dimensions, HdFormat format, bool multiSampled) override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _DeallocateLocked();

        if (dimensions[0] <= 0 || dimensions[1] <= 0 || dimensions[2] <= 0 || format == HdFormatInvalid) {
            return false;
        }

        _width = static_cast<unsigned int>(dimensions[0]);
        _height = static_cast<unsigned int>(dimensions[1]);
        _depth = static_cast<unsigned int>(dimensions[2]);
        _format = format;
        _multiSampled = multiSampled;

        size_t bytes = static_cast<size_t>(_width)
            * static_cast<size_t>(_height)
            * static_cast<size_t>(_depth)
            * HdDataSizeOfFormat(_format);
        _buffer.assign(bytes, 0);
        _gpuTextureValid = false;
        _cpuDirtyFromGpu = false;
        _fallbackGlTex = 0;
        _converged.store(true);
        return true;
    }

    unsigned int GetWidth() const override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _width;
    }

    unsigned int GetHeight() const override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _height;
    }

    unsigned int GetDepth() const override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _depth;
    }

    HdFormat GetFormat() const override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _format;
    }

    bool IsMultiSampled() const override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _multiSampled;
    }

    bool IsConverged() const override
    {
        return _converged.load();
    }

    void SetConverged(bool cv)
    {
        _converged.store(cv);
    }

    void* Map() override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        ++_mappers;
        if (_gpuTextureValid && _cpuDirtyFromGpu) {
            GLuint glTex = 0;
            if (_hgiTexture) {
                glTex = static_cast<GLuint>(_hgiTexture->GetRawResource());
            } else if (_fallbackGlTex != 0) {
                glTex = _fallbackGlTex;
            }
            if (glTex != 0
                && HdTransferOpenGLInterop::ReadbackGlTexture(glTex, _format, _width, _height, &_buffer)) {
                _cpuDirtyFromGpu = false;
            }
        }
        return _buffer.empty() ? nullptr : _buffer.data();
    }

    void Unmap() override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_mappers > 0) {
            --_mappers;
        }
    }

    bool IsMapped() const override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        return _mappers > 0;
    }

    void Resolve() override
    {
    }

    VtValue GetResource(bool multiSampled) const override
    {
        (void)multiSampled;
        std::lock_guard<std::mutex> lock(_mutex);
        if (_gpuTextureValid && _hgiTexture) {
            return VtValue(_hgiTexture);
        }
        return VtValue();
    }

    GLuint PrepareHgiOpenGLTexture()
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_hgi == nullptr || _hgi->GetAPIName() != HgiTokens->OpenGL) {
            return 0;
        }
        if (_width == 0 || _height == 0 || ::wglGetCurrentContext() == nullptr) {
            return 0;
        }
        HgiFormat hgiFormat = HgiFormatInvalid;
        if (!HdFormatToHgiColorFormat(_format, &hgiFormat)) {
            return 0;
        }

        if (_hgiTexture) {
            HgiTextureDesc const& desc = _hgiTexture->GetDescriptor();
            if (desc.dimensions[0] == static_cast<int>(_width)
                && desc.dimensions[1] == static_cast<int>(_height)
                && desc.format == hgiFormat) {
                return static_cast<GLuint>(_hgiTexture->GetRawResource());
            }
            DestroyHgiTextureLocked();
        }

        HgiTextureDesc desc;
        desc.debugName = "HdTransferColor";
        desc.type = HgiTextureType2D;
        desc.dimensions = GfVec3i(static_cast<int>(_width), static_cast<int>(_height), 1);
        desc.format = hgiFormat;
        desc.layerCount = 1;
        desc.mipLevels = 1;
        desc.sampleCount = HgiSampleCount1;
        desc.usage = HgiTextureUsageBitsColorTarget | HgiTextureUsageBitsShaderRead;

        _hgiTexture = _hgi->CreateTexture(desc);
        if (!_hgiTexture) {
            return 0;
        }
        return static_cast<GLuint>(_hgiTexture->GetRawResource());
    }

    void MarkUpdatedFromGpu(GLuint fallbackGlTex = 0)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _gpuTextureValid = true;
        _cpuDirtyFromGpu = true;
        _fallbackGlTex = fallbackGlTex;
        _converged.store(true);
    }

    void SetCpuRgba8Pixels(uint8_t const* srcRgba8, uint32_t srcWidth, uint32_t srcHeight)
    {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_width == 0 || _height == 0 || srcRgba8 == nullptr || srcWidth == 0 || srcHeight == 0) {
            return;
        }

        _gpuTextureValid = false;
        _cpuDirtyFromGpu = false;
        _fallbackGlTex = 0;

        size_t dstBytes = static_cast<size_t>(_width)
            * static_cast<size_t>(_height)
            * static_cast<size_t>(_depth)
            * HdDataSizeOfFormat(_format);
        if (_buffer.size() != dstBytes) {
            _buffer.resize(dstBytes);
        }

        for (uint32_t y = 0; y < _height; ++y) {
            uint32_t sy = (srcHeight == _height)
                ? y
                : static_cast<uint32_t>((static_cast<uint64_t>(y) * srcHeight) / _height);
            uint8_t const* srcRow = srcRgba8 + static_cast<size_t>(sy) * srcWidth * 4;

            if (_format == HdFormatUNorm8Vec4) {
                uint8_t* dstRow = _buffer.data() + static_cast<size_t>(y) * _width * 4;
                if (srcWidth == _width) {
                    std::memcpy(dstRow, srcRow, static_cast<size_t>(_width) * 4);
                } else {
                    for (uint32_t x = 0; x < _width; ++x) {
                        uint32_t sx = static_cast<uint32_t>((static_cast<uint64_t>(x) * srcWidth) / _width);
                        std::memcpy(dstRow + x * 4, srcRow + sx * 4, 4);
                    }
                }
            } else if (_format == HdFormatFloat16Vec4) {
                auto* dstRow = reinterpret_cast<GfHalf*>(_buffer.data()) + static_cast<size_t>(y) * _width * 4;
                for (uint32_t x = 0; x < _width; ++x) {
                    uint32_t sx = (srcWidth == _width)
                        ? x
                        : static_cast<uint32_t>((static_cast<uint64_t>(x) * srcWidth) / _width);
                    uint8_t const* p = srcRow + sx * 4;
                    dstRow[x * 4 + 0] = GfHalf(p[0] / 255.0f);
                    dstRow[x * 4 + 1] = GfHalf(p[1] / 255.0f);
                    dstRow[x * 4 + 2] = GfHalf(p[2] / 255.0f);
                    dstRow[x * 4 + 3] = GfHalf(p[3] / 255.0f);
                }
            } else if (_format == HdFormatFloat32Vec4) {
                auto* dstRow = reinterpret_cast<float*>(_buffer.data()) + static_cast<size_t>(y) * _width * 4;
                for (uint32_t x = 0; x < _width; ++x) {
                    uint32_t sx = (srcWidth == _width)
                        ? x
                        : static_cast<uint32_t>((static_cast<uint64_t>(x) * srcWidth) / _width);
                    uint8_t const* p = srcRow + sx * 4;
                    dstRow[x * 4 + 0] = p[0] / 255.0f;
                    dstRow[x * 4 + 1] = p[1] / 255.0f;
                    dstRow[x * 4 + 2] = p[2] / 255.0f;
                    dstRow[x * 4 + 3] = p[3] / 255.0f;
                }
            }
        }
        _converged.store(true);
    }

    void ClearColor(GfVec4f const& color, HdTransferOpenGLInterop* glInterop)
    {
        GLuint hgiGlTex = PrepareHgiOpenGLTexture();
        if (hgiGlTex != 0 && glInterop != nullptr
            && glInterop->ClearTexture(hgiGlTex, GetWidth(), GetHeight(), color)) {
            MarkUpdatedFromGpu();
            return;
        }

        std::lock_guard<std::mutex> lock(_mutex);
        _gpuTextureValid = false;
        _cpuDirtyFromGpu = false;
        _fallbackGlTex = 0;

        size_t pixelCount = static_cast<size_t>(_width) * static_cast<size_t>(_height);
        if (pixelCount == 0) {
            return;
        }

        if (_format == HdFormatUNorm8Vec4) {
            uint8_t rgba[4] = {
                FloatToUNorm8(color[0]),
                FloatToUNorm8(color[1]),
                FloatToUNorm8(color[2]),
                FloatToUNorm8(color[3]),
            };
            for (size_t i = 0; i < pixelCount; ++i) {
                std::memcpy(_buffer.data() + i * 4, rgba, 4);
            }
        } else if (_format == HdFormatFloat16Vec4) {
            auto* dst = reinterpret_cast<GfHalf*>(_buffer.data());
            GfHalf h[4] = {GfHalf(color[0]), GfHalf(color[1]), GfHalf(color[2]), GfHalf(color[3])};
            for (size_t i = 0; i < pixelCount; ++i) {
                dst[i * 4 + 0] = h[0];
                dst[i * 4 + 1] = h[1];
                dst[i * 4 + 2] = h[2];
                dst[i * 4 + 3] = h[3];
            }
        } else if (_format == HdFormatFloat32Vec4) {
            auto* dst = reinterpret_cast<float*>(_buffer.data());
            for (size_t i = 0; i < pixelCount; ++i) {
                dst[i * 4 + 0] = color[0];
                dst[i * 4 + 1] = color[1];
                dst[i * 4 + 2] = color[2];
                dst[i * 4 + 3] = color[3];
            }
        }
        _converged.store(true);
    }

protected:
    void _Deallocate() override
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _DeallocateLocked();
    }

private:
    void DestroyHgiTextureLocked()
    {
        if (_hgiTexture && _hgi != nullptr) {
            if (_hgi->GetAPIName() != HgiTokens->OpenGL || ::wglGetCurrentContext() != nullptr) {
                _hgi->DestroyTexture(&_hgiTexture);
            } else {
                _hgiTexture = HgiTextureHandle();
            }
        }
    }

    void _DeallocateLocked()
    {
        DestroyHgiTextureLocked();
        _buffer.clear();
        _width = 0;
        _height = 0;
        _depth = 0;
        _format = HdFormatInvalid;
        _multiSampled = false;
        _gpuTextureValid = false;
        _cpuDirtyFromGpu = false;
        _fallbackGlTex = 0;
    }

    mutable std::mutex _mutex;
    Hgi* _hgi = nullptr;
    HgiTextureHandle _hgiTexture;
    GLuint _fallbackGlTex = 0;

    unsigned int _width = 0;
    unsigned int _height = 0;
    unsigned int _depth = 0;
    HdFormat _format = HdFormatInvalid;
    bool _multiSampled = false;
    bool _gpuTextureValid = false;
    bool _cpuDirtyFromGpu = false;
    unsigned int _mappers = 0;
    std::atomic<bool> _converged{true};
    std::vector<uint8_t> _buffer;
};

// -----------------------------------------------------------------------------
// Transfer engine (coordinates process monitor, D3D12 backend, and OpenGL interop)
// -----------------------------------------------------------------------------

class HdTransferEngine
{
public:
    ~HdTransferEngine()
    {
        ResetConnection();
    }

    void SetConfig(HdTransferConfig const& cfg)
    {
        std::lock_guard<std::mutex> lock(_configMutex);
        if (_pendingConfig != cfg) {
            _pendingConfig = cfg;
            _configDirty = true;
        }
    }

    void RenderToBuffer(HdTransferRenderBuffer* colorBuffer)
    {
        if (colorBuffer == nullptr || colorBuffer->GetWidth() == 0 || colorBuffer->GetHeight() == 0) {
            return;
        }

        bool configChanged = false;
        {
            std::lock_guard<std::mutex> lock(_configMutex);
            if (_configDirty) {
                _activeConfig = _pendingConfig;
                _configDirty = false;
                configChanged = true;
            }
        }
        if (configChanged) {
            ResetConnection();
            _monitor.Reset();
            _hasFrame = false;
        }

        bool identityChanged = false;
        TargetIdentity target = _monitor.Refresh(_activeConfig, &identityChanged);
        if (identityChanged) {
            ResetConnection();
            _hasFrame = false;
        }

        if (!target.alive) {
            if (_d3d12.IsConnected() || _glInterop.IsImported()) {
                ResetConnection();
            }
            if (!_hasFrame) {
                colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
            }
            return;
        }

        if (!_d3d12.IsConnected()) {
            if (!TryConnect(target)) {
                if (!_hasFrame) {
                    colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
                }
                return;
            }
        }

        if (!_d3d12.CheckDeviceAndFenceHealthy()) {
            ResetConnection();
            if (!_hasFrame) {
                colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
            }
            return;
        }

        uint64_t waitFenceValue = _d3d12.HasSharedFence() ? _nextProducerFenceValue : 0;
        bool signalAfterCopy = _d3d12.HasSharedFence() && _activeConfig.bidirectionalFence && waitFenceValue > 0;
        uint64_t signalFenceValue = waitFenceValue + 1;

        if (_usingOpenGL && _glInterop.IsImported()) {
            if (waitFenceValue > 0 && _activeConfig.waitTimeoutMs == 0
                && _d3d12.GetSharedFenceCompletedValue() < waitFenceValue) {
                if (!_hasFrame) {
                    colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
                }
                return;
            }

            GLuint dstGlTex = colorBuffer->PrepareHgiOpenGLTexture();
            bool usingHgiTex = (dstGlTex != 0);
            if (!usingHgiTex) {
                dstGlTex = _glInterop.EnsureInternalColorTexture(colorBuffer->GetWidth(), colorBuffer->GetHeight());
            }

            if (dstGlTex != 0 && _glInterop.CopyToTexture(
                    dstGlTex,
                    colorBuffer->GetWidth(),
                    colorBuffer->GetHeight(),
                    _activeConfig.flipY,
                    waitFenceValue,
                    signalAfterCopy,
                    signalFenceValue)) {
                colorBuffer->MarkUpdatedFromGpu(usingHgiTex ? 0 : dstGlTex);
                AdvanceFenceValue();
                _hasFrame = true;
                return;
            }

            if (_activeConfig.transferMode == TransferMode::OpenGL) {
                ResetConnection();
                if (!_hasFrame) {
                    colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
                }
                return;
            }

            TF_WARN("hdTransfer: OpenGL interop copy failed; falling back to CPU readback.");
            _glInterop.Reset();
            _usingOpenGL = false;
            _glDisabledForSession = true;
        }

        if (_activeConfig.transferMode == TransferMode::OpenGL) {
            if (!_hasFrame) {
                colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
            }
            return;
        }

        CaptureStatus status = _d3d12.CaptureToCpuRgba8(
            waitFenceValue,
            _activeConfig.waitTimeoutMs,
            signalAfterCopy,
            signalFenceValue,
            _activeConfig.flipY,
            &_cpuScratch);

        if (status == CaptureStatus::Ok) {
            colorBuffer->SetCpuRgba8Pixels(_cpuScratch.data(), _d3d12.GetWidth(), _d3d12.GetHeight());
            AdvanceFenceValue();
            _hasFrame = true;
        } else if (status == CaptureStatus::Timeout) {
            if (!_hasFrame) {
                colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
            }
        } else {
            ResetConnection();
            if (!_hasFrame) {
                colorBuffer->ClearColor(_activeConfig.clearColor, &_glInterop);
            }
        }
    }

private:
    void ResetConnection()
    {
        _glInterop.Reset();
        _d3d12.Reset();
        _usingOpenGL = false;
        _glDisabledForSession = false;
        _nextProducerFenceValue = _activeConfig.firstFenceValue;
    }

    void AdvanceFenceValue()
    {
        if (!_d3d12.HasSharedFence() || _nextProducerFenceValue == 0) {
            return;
        }
        _nextProducerFenceValue += _activeConfig.bidirectionalFence ? 2 : 1;
    }

    bool TryConnect(TargetIdentity const& target)
    {
        bool wantsOpenGL = (_activeConfig.transferMode != TransferMode::Cpu) && !_glDisabledForSession;
        uint64_t glLuid = 0;

        if (wantsOpenGL) {
            if (_glInterop.IsSupported()) {
                _glInterop.QueryContextLuid(&glLuid);
            } else if (_activeConfig.transferMode == TransferMode::OpenGL) {
                return false;
            } else {
                _glDisabledForSession = true;
                wantsOpenGL = false;
            }
        }

        if (wantsOpenGL && _activeConfig.adapterLuid != 0 && glLuid != 0 && _activeConfig.adapterLuid != glLuid) {
            TF_WARN("hdTransfer: configured adapterLuid (0x%llx) does not match OpenGL context LUID (0x%llx).",
                static_cast<unsigned long long>(_activeConfig.adapterLuid),
                static_cast<unsigned long long>(glLuid));
            if (_activeConfig.transferMode == TransferMode::OpenGL) {
                ResetConnection();
                return false;
            }
            _glDisabledForSession = true;
            wantsOpenGL = false;
        }

        ScopedHandle textureNtHandle;
        ScopedHandle fenceNtHandle;
        if (!_d3d12.Connect(
                _activeConfig,
                target,
                wantsOpenGL ? glLuid : 0,
                wantsOpenGL ? &textureNtHandle : nullptr,
                wantsOpenGL ? &fenceNtHandle : nullptr)) {
            return false;
        }

        _nextProducerFenceValue = _activeConfig.firstFenceValue;
        _usingOpenGL = false;

        if (wantsOpenGL) {
            if (glLuid != 0 && _d3d12.GetAdapterLuid() != glLuid) {
                TF_WARN("hdTransfer: D3D12 adapter LUID (0x%llx) differs from OpenGL LUID (0x%llx).",
                    static_cast<unsigned long long>(_d3d12.GetAdapterLuid()),
                    static_cast<unsigned long long>(glLuid));
                if (_activeConfig.transferMode == TransferMode::OpenGL) {
                    ResetConnection();
                    return false;
                }
                _glDisabledForSession = true;
            } else if (_glInterop.ImportSharedResources(
                           textureNtHandle.Get(),
                           _d3d12.GetAllocationSize(),
                           _d3d12.GetWidth(),
                           _d3d12.GetHeight(),
                           _d3d12.NeedsSwapRB(),
                           fenceNtHandle.Get())) {
                _usingOpenGL = true;
            } else if (_activeConfig.transferMode == TransferMode::OpenGL) {
                ResetConnection();
                return false;
            } else {
                TF_WARN("hdTransfer: failed to import D3D12 shared objects into OpenGL; using CPU readback.");
                _glDisabledForSession = true;
            }
        }

        return true;
    }

    std::mutex _configMutex;
    HdTransferConfig _pendingConfig;
    HdTransferConfig _activeConfig;
    bool _configDirty = true;

    HdTransferProcessMonitor _monitor;
    HdTransferD3D12Backend _d3d12;
    HdTransferOpenGLInterop _glInterop;

    bool _usingOpenGL = false;
    bool _glDisabledForSession = false;
    bool _hasFrame = false;
    uint64_t _nextProducerFenceValue = 1;
    std::vector<uint8_t> _cpuScratch;
};

// -----------------------------------------------------------------------------
// Hydra RenderPass & RenderDelegate
// -----------------------------------------------------------------------------

class HdTransferRenderPass final : public HdRenderPass
{
public:
    HdTransferRenderPass(
        HdRenderIndex* index,
        HdRprimCollection const& collection,
        std::shared_ptr<HdTransferEngine> engine)
        : HdRenderPass(index, collection)
        , _engine(std::move(engine))
    {}

protected:
    void _Execute(HdRenderPassStateSharedPtr const& renderPassState, TfTokenVector const& renderTags) override
    {
        (void)renderTags;
        if (!renderPassState || !_engine) {
            return;
        }

        HdRenderPassAovBindingVector const& aovBindings = renderPassState->GetAovBindings();
        for (HdRenderPassAovBinding const& binding : aovBindings) {
            if (binding.aovName != HdAovTokens->color) {
                continue;
            }
            auto* colorBuffer = dynamic_cast<HdTransferRenderBuffer*>(binding.renderBuffer);
            if (colorBuffer != nullptr) {
                _engine->RenderToBuffer(colorBuffer);
            }
        }
    }

private:
    std::shared_ptr<HdTransferEngine> _engine;
};

class HdTransferRenderDelegate final : public HdRenderDelegate
{
public:
    HdTransferRenderDelegate()
        : HdTransferRenderDelegate(HdRenderSettingsMap())
    {}

    explicit HdTransferRenderDelegate(HdRenderSettingsMap const& settingsMap)
        : HdRenderDelegate(settingsMap)
        , _engine(std::make_shared<HdTransferEngine>())
    {
        _InitializeDefaultSettings(settingsMap);
        _engine->SetConfig(ParseConfig(_settingsMap));
    }

    ~HdTransferRenderDelegate() override = default;

    void SetDrivers(HdDriverVector const& drivers) override
    {
        HdRenderDelegate::SetDrivers(drivers);
        _hgi = nullptr;
        for (HdDriver* driver : drivers) {
            if (driver != nullptr
                && driver->name == HgiTokens->renderDriver
                && driver->driver.IsHolding<Hgi*>()) {
                _hgi = driver->driver.UncheckedGet<Hgi*>();
                break;
            }
        }
        std::lock_guard<std::mutex> lock(_buffersMutex);
        for (HdTransferRenderBuffer* rb : _renderBuffers) {
            rb->SetHgi(_hgi);
        }
    }

    TfTokenVector const& GetSupportedRprimTypes() const override
    {
        static TfTokenVector const empty;
        return empty;
    }

    TfTokenVector const& GetSupportedSprimTypes() const override
    {
        static TfTokenVector const types{HdPrimTypeTokens->camera};
        return types;
    }

    TfTokenVector const& GetSupportedBprimTypes() const override
    {
        static TfTokenVector const types{HdPrimTypeTokens->renderBuffer};
        return types;
    }

    HdResourceRegistrySharedPtr GetResourceRegistry() const override
    {
        return _resourceRegistry;
    }

    HdRenderSettingDescriptorList GetRenderSettingDescriptors() const override
    {
        return {
            {"Target Process ID", HdTransferSettingsTokens.processId, VtValue(0)},
            {"Target HWND", HdTransferSettingsTokens.hwnd, VtValue(uint64_t(0))},
            {"Target Window Class", HdTransferSettingsTokens.windowClass, VtValue(std::string())},
            {"Target Window Title", HdTransferSettingsTokens.windowTitle, VtValue(std::string())},
            {"Shared Texture Name", HdTransferSettingsTokens.textureName, VtValue(std::string())},
            {"Shared Fence Name", HdTransferSettingsTokens.fenceName, VtValue(std::string())},
            {"Shared Texture Handle", HdTransferSettingsTokens.textureHandle, VtValue(uint64_t(0))},
            {"Shared Fence Handle", HdTransferSettingsTokens.fenceHandle, VtValue(uint64_t(0))},
            {"D3D12 Adapter LUID", HdTransferSettingsTokens.adapterLuid, VtValue(uint64_t(0))},
            {"Transfer Mode (auto/opengl/cpu)", HdTransferSettingsTokens.transferMode, VtValue(std::string("auto"))},
            {"Flip Y (D3D12 top-left to Hydra bottom-left)", HdTransferSettingsTokens.flipY, VtValue(true)},
            {"Fence Wait Timeout (ms)", HdTransferSettingsTokens.waitTimeoutMs, VtValue(100)},
            {"First Producer Fence Value", HdTransferSettingsTokens.firstFenceValue, VtValue(uint64_t(1))},
            {"Bidirectional Fence", HdTransferSettingsTokens.bidirectionalFence, VtValue(true)},
            {"Reconnect Token", HdTransferSettingsTokens.reconnectToken, VtValue(uint64_t(0))},
            {"Clear Color", HdTransferSettingsTokens.clearColor, VtValue(GfVec4f(0.0f, 0.0f, 0.0f, 1.0f))},
        };
    }

    void SetRenderSetting(TfToken const& key, VtValue const& value) override
    {
        HdRenderDelegate::SetRenderSetting(key, value);
        _engine->SetConfig(ParseConfig(_settingsMap));
    }

    HdRenderPassSharedPtr CreateRenderPass(HdRenderIndex* index, HdRprimCollection const& collection) override
    {
        return std::make_shared<HdTransferRenderPass>(index, collection, _engine);
    }

    HdInstancer* CreateInstancer(HdSceneDelegate* delegate, SdfPath const& id) override
    {
        (void)delegate;
        (void)id;
        return nullptr;
    }

    void DestroyInstancer(HdInstancer* instancer) override
    {
        (void)instancer;
    }

    HdRprim* CreateRprim(TfToken const& typeId, SdfPath const& rprimId) override
    {
        (void)typeId;
        (void)rprimId;
        return nullptr;
    }

    void DestroyRprim(HdRprim* rprim) override
    {
        (void)rprim;
    }

    HdSprim* CreateSprim(TfToken const& typeId, SdfPath const& sprimId) override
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

    HdBprim* CreateBprim(TfToken const& typeId, SdfPath const& bprimId) override
    {
        if (typeId == HdPrimTypeTokens->renderBuffer) {
            auto* rb = new HdTransferRenderBuffer(bprimId, _hgi);
            std::lock_guard<std::mutex> lock(_buffersMutex);
            _renderBuffers.push_back(rb);
            return rb;
        }
        return nullptr;
    }

    HdBprim* CreateFallbackBprim(TfToken const& typeId) override
    {
        return CreateBprim(typeId, SdfPath::EmptyPath());
    }

    void DestroyBprim(HdBprim* bprim) override
    {
        if (auto* rb = dynamic_cast<HdTransferRenderBuffer*>(bprim)) {
            std::lock_guard<std::mutex> lock(_buffersMutex);
            _renderBuffers.erase(
                std::remove(_renderBuffers.begin(), _renderBuffers.end(), rb),
                _renderBuffers.end());
        }
        delete bprim;
    }

    HdAovDescriptor GetDefaultAovDescriptor(TfToken const& name) const override
    {
        if (name == HdAovTokens->color) {
            return HdAovDescriptor(
                HdFormatUNorm8Vec4,
                false,
                VtValue(GfVec4f(0.0f, 0.0f, 0.0f, 1.0f)));
        }
        return HdAovDescriptor();
    }

    void CommitResources(HdChangeTracker* tracker) override
    {
        (void)tracker;
    }

private:
    void _InitializeDefaultSettings(HdRenderSettingsMap const& initial)
    {
        for (HdRenderSettingDescriptor const& desc : GetRenderSettingDescriptors()) {
            if (initial.find(desc.key) == initial.end()) {
                _settingsMap[desc.key] = desc.defaultValue;
            }
        }
    }

    HdResourceRegistrySharedPtr _resourceRegistry = std::make_shared<HdResourceRegistry>();
    std::shared_ptr<HdTransferEngine> _engine;
    Hgi* _hgi = nullptr;
    std::mutex _buffersMutex;
    std::vector<HdTransferRenderBuffer*> _renderBuffers;
};

} // namespace

// -----------------------------------------------------------------------------
// Hydra RendererPlugin (must be outside anonymous namespace for TfType matching)
// -----------------------------------------------------------------------------

class HdTransferRendererPlugin final : public HdRendererPlugin
{
public:
    HdTransferRendererPlugin() = default;
    ~HdTransferRendererPlugin() override = default;

    HdRenderDelegate* CreateRenderDelegate() override
    {
        return new HdTransferRenderDelegate();
    }

    HdRenderDelegate* CreateRenderDelegate(HdRenderSettingsMap const& settingsMap) override
    {
        return new HdTransferRenderDelegate(settingsMap);
    }

    void DeleteRenderDelegate(HdRenderDelegate* renderDelegate) override
    {
        delete renderDelegate;
    }

    bool IsSupported(
        HdRendererCreateArgs const& rendererCreateArgs,
        std::string* reasonWhyNot = nullptr) const override
    {
        (void)rendererCreateArgs;
        (void)reasonWhyNot;
        return true;
    }
};

TF_REGISTRY_FUNCTION(TfType)
{
    HdRendererPluginRegistry::Define<HdTransferRendererPlugin>();
}

PXR_NAMESPACE_CLOSE_SCOPE
