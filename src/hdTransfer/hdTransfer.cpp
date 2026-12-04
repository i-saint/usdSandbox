#include "pxr/pxr.h"
#include "pxr/base/gf/vec4f.h"
#include "pxr/base/tf/diagnostic.h"
#include "pxr/base/vt/value.h"
#include "pxr/imaging/hd/aov.h"
#include "pxr/imaging/hd/camera.h"
#include "pxr/imaging/hd/rendererPlugin.h"
#include "pxr/imaging/hd/rendererPluginRegistry.h"
#include "pxr/imaging/hd/renderBuffer.h"
#include "pxr/imaging/hd/renderDelegate.h"
#include "pxr/imaging/hd/renderIndex.h"
#include "pxr/imaging/hd/renderPass.h"
#include "pxr/imaging/hd/renderPassState.h"
#include "pxr/imaging/hd/rprimCollection.h"
#include "pxr/imaging/hd/resourceRegistry.h"
#include "pxr/imaging/hd/tokens.h"

#include <windows.h>

#include <d3d12.h>
#include <dxgi1_6.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <wrl/client.h>

PXR_NAMESPACE_OPEN_SCOPE

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kTransferBytesPerPixel = 4u;

static UINT64 ParseUInt64(std::string const& text, UINT64 fallback)
{
    try {
        return static_cast<UINT64>(std::stoull(text, nullptr, 0));
    } catch (...) {
        return fallback;
    }
}

static std::string GetStringSetting(HdRenderSettingsMap const& settings, char const* name)
{
    auto const it = settings.find(TfToken(name));
    return it != settings.end() && it->second.IsHolding<std::string>()
        ? it->second.UncheckedGet<std::string>() : std::string();
}

static UINT64 GetUInt64Setting(HdRenderSettingsMap const& settings, char const* name, UINT64 fallback)
{
    auto const it = settings.find(TfToken(name));
    if (it == settings.end()) {
        return fallback;
    }
    if (it->second.IsHolding<std::string>()) {
        return ParseUInt64(it->second.UncheckedGet<std::string>(), fallback);
    }
    if (it->second.IsHolding<int>()) {
        return static_cast<UINT64>(it->second.UncheckedGet<int>());
    }
    if (it->second.IsHolding<long long>()) {
        return static_cast<UINT64>(it->second.UncheckedGet<long long>());
    }
    return fallback;
}

static bool GetBoolSetting(HdRenderSettingsMap const& settings, char const* name, bool fallback)
{
    auto const it = settings.find(TfToken(name));
    return it != settings.end() && it->second.IsHolding<bool>()
        ? it->second.UncheckedGet<bool>() : fallback;
}

static std::wstring Utf8ToWide(std::string const& text)
{
    if (text.empty()) {
        return {};
    }
    int const count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                          text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (count <= 0) {
        return {};
    }
    std::wstring result(static_cast<size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                        static_cast<int>(text.size()), result.data(), count);
    return result;
}

struct HdTransferConfig
{
    DWORD pid = 0;
    HWND hwnd = nullptr;
    std::wstring windowClass;
    std::wstring windowTitle;
    std::wstring resourceName;
    std::wstring fenceName;
    HANDLE resourceHandle = nullptr;
    HANDLE fenceHandle = nullptr;
    UINT64 adapterLuid = 0;
    UINT64 firstFenceValue = 1;
    DWORD waitTimeoutMs = 1000;
    bool localHandles = false;
    bool bidirectionalFence = true;
};

static HdTransferConfig ReadConfig(HdRenderSettingsMap const& settings)
{
    HdTransferConfig result;
    result.pid = static_cast<DWORD>(GetUInt64Setting(settings, "hdTransfer.pid", 0));
    result.hwnd = reinterpret_cast<HWND>(static_cast<ULONG_PTR>(
        GetUInt64Setting(settings, "hdTransfer.hwnd", 0)));
    result.windowClass = Utf8ToWide(GetStringSetting(settings, "hdTransfer.windowClass"));
    result.windowTitle = Utf8ToWide(GetStringSetting(settings, "hdTransfer.windowTitle"));
    result.resourceName = Utf8ToWide(GetStringSetting(settings, "hdTransfer.sharedResourceName"));
    result.fenceName = Utf8ToWide(GetStringSetting(settings, "hdTransfer.sharedFenceName"));
    result.resourceHandle = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(
        GetUInt64Setting(settings, "hdTransfer.sharedResourceHandle", 0)));
    result.fenceHandle = reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(
        GetUInt64Setting(settings, "hdTransfer.sharedFenceHandle", 0)));
    result.adapterLuid = GetUInt64Setting(settings, "hdTransfer.adapterLuid", 0);
    result.firstFenceValue = GetUInt64Setting(settings, "hdTransfer.firstFenceValue", 1);
    result.waitTimeoutMs = static_cast<DWORD>(
        GetUInt64Setting(settings, "hdTransfer.waitTimeoutMs", 1000));
    result.localHandles = GetBoolSetting(settings, "hdTransfer.localHandles", false);
    result.bidirectionalFence = GetBoolSetting(settings, "hdTransfer.bidirectionalFence", true);
    return result;
}

class HdTransferProcessMonitor
{
public:
    void Configure(HdTransferConfig const& config)
    {
        _config = config;
        _activePid = 0;
        _activeHwnd = nullptr;
    }

    bool Refresh(bool& identityChanged)
    {
        HWND hwnd = _activeHwnd;
        if (hwnd == nullptr || !IsWindow(hwnd)) {
            hwnd = IsWindow(_config.hwnd) ? _config.hwnd : nullptr;
            if (hwnd == nullptr && (!_config.windowClass.empty() || !_config.windowTitle.empty())) {
                hwnd = FindWindowW(_config.windowClass.empty() ? nullptr : _config.windowClass.c_str(),
                                   _config.windowTitle.empty() ? nullptr : _config.windowTitle.c_str());
            }
        }

        DWORD pid = _config.pid;
        if (hwnd != nullptr) {
            GetWindowThreadProcessId(hwnd, &pid);
        }

        bool alive = false;
        if (pid != 0) {
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (process != nullptr) {
                DWORD exitCode = 0;
                alive = GetExitCodeProcess(process, &exitCode) && exitCode == STILL_ACTIVE;
                CloseHandle(process);
            }
        }

        DWORD const newPid = alive ? pid : 0;
        HWND const newHwnd = alive ? hwnd : nullptr;
        identityChanged = newPid != _activePid || newHwnd != _activeHwnd;
        _activePid = newPid;
        _activeHwnd = newHwnd;
        return alive;
    }

    DWORD Pid() const { return _activePid; }

private:
    HdTransferConfig _config;
    DWORD _activePid = 0;
    HWND _activeHwnd = nullptr;
};

class HdTransferD3D12Surface
{
public:
    ~HdTransferD3D12Surface() { Reset(); }

    void Reset()
    {
        _copyFence.Reset();
        _commandList.Reset();
        _commandAllocator.Reset();
        _commandQueue.Reset();
        _readback.Reset();
        _sharedFence.Reset();
        _sharedResource.Reset();
        _device.Reset();
        if (_copyFenceEvent != nullptr) {
            CloseHandle(_copyFenceEvent);
            _copyFenceEvent = nullptr;
        }
        if (_sharedFenceEvent != nullptr) {
            CloseHandle(_sharedFenceEvent);
            _sharedFenceEvent = nullptr;
        }
        _copyFenceValue = 0;
        _readbackSize = 0;
    }

    bool Configure(HdTransferConfig const& config, DWORD sourcePid)
    {
        Reset();
        _config = config;
        _nextProducerFenceValue = config.firstFenceValue;

        ComPtr<IDXGIAdapter1> adapter;
        if (config.adapterLuid != 0) {
            ComPtr<IDXGIFactory6> factory;
            LUID const luid{static_cast<DWORD>(config.adapterLuid),
                            static_cast<LONG>(config.adapterLuid >> 32)};
            if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) ||
                FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter)))) {
                TF_RUNTIME_ERROR("HdTransfer: configured D3D12 adapter LUID was not found.");
                return false;
            }
        }

        if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                                     IID_PPV_ARGS(&_device)))) {
            TF_RUNTIME_ERROR("HdTransfer: D3D12CreateDevice failed.");
            return false;
        }

        if (!_OpenSharedObjects(config, sourcePid)) {
            Reset();
            return false;
        }

        D3D12_RESOURCE_DESC const desc = _sharedResource->GetDesc();
        bool const rgba = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM ||
                          desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        bool const bgra = desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                          desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 ||
            desc.DepthOrArraySize != 1 || desc.Width == 0 || desc.Height == 0 || (!rgba && !bgra)) {
            TF_RUNTIME_ERROR("HdTransfer: shared resource must be a single-sample RGBA8 or BGRA8 Texture2D.");
            Reset();
            return false;
        }
        _isBgra = bgra;

        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(_device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&_commandQueue))) ||
            FAILED(_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                   IID_PPV_ARGS(&_commandAllocator))) ||
            FAILED(_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                              _commandAllocator.Get(), nullptr,
                                              IID_PPV_ARGS(&_commandList))) ||
            FAILED(_commandList->Close()) ||
            FAILED(_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&_copyFence)))) {
            TF_RUNTIME_ERROR("HdTransfer: failed to create D3D12 copy objects.");
            Reset();
            return false;
        }
        _copyFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        _sharedFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (_copyFenceEvent == nullptr || _sharedFenceEvent == nullptr) {
            TF_RUNTIME_ERROR("HdTransfer: failed to create synchronization events.");
            Reset();
            return false;
        }
        return _CreateReadback(desc);
    }

    bool Capture(std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height)
    {
        if (!_sharedResource ||
            FAILED(_sharedFence->SetEventOnCompletion(_nextProducerFenceValue, _sharedFenceEvent))) {
            return false;
        }
        if (WaitForSingleObject(_sharedFenceEvent, _config.waitTimeoutMs) != WAIT_OBJECT_0) {
            return false;
        }

        if (FAILED(_commandAllocator->Reset()) ||
            FAILED(_commandList->Reset(_commandAllocator.Get(), nullptr))) {
            return false;
        }

        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = _readback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = _footprint;
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = _sharedResource.Get();
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        source.SubresourceIndex = 0;
        _commandList->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        if (FAILED(_commandList->Close())) {
            return false;
        }

        ID3D12CommandList* lists[] = {_commandList.Get()};
        _commandQueue->ExecuteCommandLists(1, lists);
        if (_config.bidirectionalFence &&
            FAILED(_commandQueue->Signal(_sharedFence.Get(), _nextProducerFenceValue + 1))) {
            return false;
        }
        UINT64 const copyValue = ++_copyFenceValue;
        if (FAILED(_commandQueue->Signal(_copyFence.Get(), copyValue)) ||
            FAILED(_copyFence->SetEventOnCompletion(copyValue, _copyFenceEvent)) ||
            WaitForSingleObject(_copyFenceEvent, _config.waitTimeoutMs) != WAIT_OBJECT_0) {
            return false;
        }

        D3D12_RESOURCE_DESC const desc = _sharedResource->GetDesc();
        width = static_cast<std::uint32_t>(desc.Width);
        height = desc.Height;
        pixels.resize(static_cast<size_t>(width) * height * kTransferBytesPerPixel);
        D3D12_RANGE const readRange{static_cast<SIZE_T>(_footprint.Offset),
                                    static_cast<SIZE_T>(_footprint.Offset + _readbackSize)};
        void* mapped = nullptr;
        if (FAILED(_readback->Map(0, &readRange, &mapped))) {
            return false;
        }
        auto const* base = static_cast<std::uint8_t const*>(mapped) + _footprint.Offset;
        for (std::uint32_t y = 0; y < height; ++y) {
            auto const* src = base + static_cast<size_t>(y) * _footprint.Footprint.RowPitch;
            auto* dst = pixels.data() + static_cast<size_t>(y) * width * kTransferBytesPerPixel;
            std::memcpy(dst, src, static_cast<size_t>(width) * kTransferBytesPerPixel);
            if (_isBgra) {
                for (std::uint32_t x = 0; x < width; ++x) {
                    std::swap(dst[x * 4], dst[x * 4 + 2]);
                }
            }
        }
        D3D12_RANGE const writtenRange{0, 0};
        _readback->Unmap(0, &writtenRange);
        _nextProducerFenceValue += _config.bidirectionalFence ? 2 : 1;
        return true;
    }

private:
    bool _OpenOne(std::wstring const& name, HANDLE value, DWORD sourcePid, REFIID iid, void** object)
    {
        HANDLE handle = nullptr;
        bool closeHandle = false;
        if (!name.empty()) {
            if (FAILED(_device->OpenSharedHandleByName(name.c_str(), GENERIC_ALL, &handle))) {
                return false;
            }
            closeHandle = true;
        } else if (_config.localHandles) {
            handle = value;
        } else if (value != nullptr && sourcePid != 0) {
            HANDLE process = OpenProcess(PROCESS_DUP_HANDLE, FALSE, sourcePid);
            if (process == nullptr || !DuplicateHandle(process, value, GetCurrentProcess(), &handle,
                                                       0, FALSE, DUPLICATE_SAME_ACCESS)) {
                if (process != nullptr) CloseHandle(process);
                return false;
            }
            CloseHandle(process);
            closeHandle = true;
        }
        HRESULT const hr = handle != nullptr ? _device->OpenSharedHandle(handle, iid, object) : E_INVALIDARG;
        if (closeHandle && handle != nullptr) {
            CloseHandle(handle);
        }
        return SUCCEEDED(hr);
    }

    bool _OpenSharedObjects(HdTransferConfig const& config, DWORD sourcePid)
    {
        if (!_OpenOne(config.resourceName, config.resourceHandle, sourcePid,
                      __uuidof(ID3D12Resource),
                      reinterpret_cast<void**>(_sharedResource.GetAddressOf())) ||
            !_OpenOne(config.fenceName, config.fenceHandle, sourcePid,
                      __uuidof(ID3D12Fence),
                      reinterpret_cast<void**>(_sharedFence.GetAddressOf()))) {
            TF_RUNTIME_ERROR("HdTransfer: failed to open shared D3D12 texture or fence.");
            return false;
        }
        return true;
    }

    bool _CreateReadback(D3D12_RESOURCE_DESC const& textureDesc)
    {
        UINT rows = 0;
        UINT64 rowBytes = 0;
        _device->GetCopyableFootprints(&textureDesc, 0, 1, 0, &_footprint,
                                       &rows, &rowBytes, &_readbackSize);
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = _readbackSize;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(_device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                                                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&_readback)))) {
            TF_RUNTIME_ERROR("HdTransfer: failed to create the readback buffer.");
            return false;
        }
        return true;
    }

    HdTransferConfig _config;
    ComPtr<ID3D12Device> _device;
    ComPtr<ID3D12Resource> _sharedResource;
    ComPtr<ID3D12Fence> _sharedFence;
    ComPtr<ID3D12Resource> _readback;
    ComPtr<ID3D12CommandQueue> _commandQueue;
    ComPtr<ID3D12CommandAllocator> _commandAllocator;
    ComPtr<ID3D12GraphicsCommandList> _commandList;
    ComPtr<ID3D12Fence> _copyFence;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT _footprint{};
    HANDLE _copyFenceEvent = nullptr;
    HANDLE _sharedFenceEvent = nullptr;
    UINT64 _readbackSize = 0;
    UINT64 _copyFenceValue = 0;
    UINT64 _nextProducerFenceValue = 1;
    bool _isBgra = false;
};

class HdTransferSource
{
public:
    void Configure(HdRenderSettingsMap const& settings)
    {
        std::lock_guard lock(_mutex);
        _config = ReadConfig(settings);
        _monitor.Configure(_config);
        _surface.Reset();
        _surfaceConfigured = false;
    }

    bool Capture(std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height)
    {
        std::lock_guard lock(_mutex);
        bool identityChanged = false;
        if (!_monitor.Refresh(identityChanged)) {
            _surface.Reset();
            _surfaceConfigured = false;
            return false;
        }
        if (identityChanged) {
            _surface.Reset();
            _surfaceConfigured = false;
        }
        if (!_surfaceConfigured) {
            _surfaceConfigured = _surface.Configure(_config, _monitor.Pid());
        }
        if (!_surfaceConfigured) {
            return false;
        }
        if (!_surface.Capture(pixels, width, height)) {
            _surface.Reset();
            _surfaceConfigured = false;
            return false;
        }
        return true;
    }

private:
    std::mutex _mutex;
    HdTransferConfig _config;
    HdTransferProcessMonitor _monitor;
    HdTransferD3D12Surface _surface;
    bool _surfaceConfigured = false;
};

class HdTransferRenderBuffer final : public HdRenderBuffer
{
public:
    explicit HdTransferRenderBuffer(SdfPath const& id)
        : HdRenderBuffer(id)
    {
    }

    bool Allocate(GfVec3i const& dimensions, HdFormat format, bool multiSampled) override
    {
        if (dimensions[0] <= 0 || dimensions[1] <= 0 || dimensions[2] < 0 ||
            format != HdFormatUNorm8Vec4) {
            return false;
        }
        _width = static_cast<unsigned int>(dimensions[0]);
        _height = static_cast<unsigned int>(dimensions[1]);
        _depth = static_cast<unsigned int>(dimensions[2]);
        _format = format;
        _multiSampled = multiSampled;
        _buffer.resize(static_cast<size_t>(_width) * _height * 4u, 0);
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
                        unsigned int width,
                        unsigned int height)
    {
        if (width == 0 || height == 0 || pixels.size() != static_cast<size_t>(width) * height * 4u) {
            return;
        }
        _width = width;
        _height = height;
        _buffer = pixels;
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

class HdTransferRenderPass final : public HdRenderPass
{
public:
    HdTransferRenderPass(HdRenderIndex* index,
                         HdRprimCollection const& collection,
                         std::shared_ptr<HdTransferSource> const& source)
        : HdRenderPass(index, collection),
          _source(source)
    {
    }

protected:
    void _Execute(HdRenderPassStateSharedPtr const& renderPassState,
                  TfTokenVector const& renderTags) override
    {
        (void)renderTags;
        if (!renderPassState) {
            return;
        }

        std::vector<std::uint8_t> pixels;
        std::uint32_t width = 0;
        std::uint32_t height = 0;

        if (!_source || !_source->Capture(pixels, width, height)) {
            return;
        }
        for (HdRenderPassAovBinding const& binding : renderPassState->GetAovBindings()) {
            if (binding.aovName == HdAovTokens->color) {
                if (auto* buffer = dynamic_cast<HdTransferRenderBuffer*>(binding.renderBuffer)) {
                    buffer->SetRgba8Pixels(pixels, width, height);
                }
            }
        }
    }

private:
    std::shared_ptr<HdTransferSource> _source;
};

class HdTransferRenderDelegate final : public HdRenderDelegate
{
public:
    HdTransferRenderDelegate()
    {
        _PopulateDefaultSettings(_GetSettingDescriptors());
        _source = std::make_shared<HdTransferSource>();
        _source->Configure(_settingsMap);
    }

    explicit HdTransferRenderDelegate(HdRenderSettingsMap const& settingsMap)
        : HdRenderDelegate(settingsMap)
    {
        _PopulateDefaultSettings(_GetSettingDescriptors());
        _source = std::make_shared<HdTransferSource>();
        _source->Configure(_settingsMap);
    }

    ~HdTransferRenderDelegate() override = default;

    HdRenderSettingDescriptorList GetRenderSettingDescriptors() const override
    {
        return _GetSettingDescriptors();
    }

    void SetRenderSetting(TfToken const& key, VtValue const& value) override
    {
        HdRenderDelegate::SetRenderSetting(key, value);
        _source->Configure(_settingsMap);
    }

    const TfTokenVector& GetSupportedRprimTypes() const override
    {
        static const TfTokenVector supported;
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
            return HdAovDescriptor(HdFormatUNorm8Vec4, false, VtValue(GfVec4f(0.0f, 0.0f, 0.0f, 1.0f)));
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
        return std::make_shared<HdTransferRenderPass>(index, collection, _source);
    }

    HdInstancer* CreateInstancer(HdSceneDelegate* delegate, SdfPath const& id) override
    {
        (void)delegate;
        (void)id;
        return nullptr;
    }

    void DestroyInstancer(HdInstancer* instancer) override { (void)instancer; }

    HdRprim* CreateRprim(TfToken const& typeId, SdfPath const& rprimId) override
    {
        (void)typeId;
        (void)rprimId;
        return nullptr;
    }

    void DestroyRprim(HdRprim* rprim) override { (void)rprim; }

    HdSprim* CreateSprim(TfToken const& typeId, SdfPath const& sprimId) override
    {
        return typeId == HdPrimTypeTokens->camera ? new HdCamera(sprimId) : nullptr;
    }

    HdSprim* CreateFallbackSprim(TfToken const& typeId) override
    {
        return typeId == HdPrimTypeTokens->camera
            ? new HdCamera(SdfPath::EmptyPath()) : nullptr;
    }

    void DestroySprim(HdSprim* sprim) override { delete sprim; }

    HdBprim* CreateBprim(TfToken const& typeId, SdfPath const& bprimId) override
    {
        if (typeId == HdPrimTypeTokens->renderBuffer) {
            return new HdTransferRenderBuffer(bprimId);
        }
        return nullptr;
    }

    HdBprim* CreateFallbackBprim(TfToken const& typeId) override
    {
        if (typeId == HdPrimTypeTokens->renderBuffer) {
            return new HdTransferRenderBuffer(SdfPath::EmptyPath());
        }
        return nullptr;
    }

    void DestroyBprim(HdBprim* bprim) override { delete bprim; }

    void CommitResources(HdChangeTracker* tracker) override { (void)tracker; }

private:
    static HdRenderSettingDescriptorList const& _GetSettingDescriptors()
    {
        static HdRenderSettingDescriptorList const descriptors = {
            {"Source process id", TfToken("hdTransfer.pid"), VtValue(0)},
            {"Source window handle", TfToken("hdTransfer.hwnd"), VtValue(std::string("0"))},
            {"Window class for restart discovery", TfToken("hdTransfer.windowClass"), VtValue(std::string())},
            {"Window title for restart discovery", TfToken("hdTransfer.windowTitle"), VtValue(std::string())},
            {"Named shared texture", TfToken("hdTransfer.sharedResourceName"), VtValue(std::string())},
            {"Named shared fence", TfToken("hdTransfer.sharedFenceName"), VtValue(std::string())},
            {"Source-process texture handle", TfToken("hdTransfer.sharedResourceHandle"), VtValue(std::string("0"))},
            {"Source-process fence handle", TfToken("hdTransfer.sharedFenceHandle"), VtValue(std::string("0"))},
            {"Handles already belong to this process", TfToken("hdTransfer.localHandles"), VtValue(false)},
            {"D3D12 adapter LUID", TfToken("hdTransfer.adapterLuid"), VtValue(std::string("0"))},
            {"First producer fence value", TfToken("hdTransfer.firstFenceValue"), VtValue(std::string("1"))},
            {"Fence wait timeout in milliseconds", TfToken("hdTransfer.waitTimeoutMs"), VtValue(1000)},
            {"Signal consumer completion on the shared fence", TfToken("hdTransfer.bidirectionalFence"), VtValue(true)},
        };
        return descriptors;
    }

    std::shared_ptr<HdTransferSource> _source;
    HdResourceRegistrySharedPtr _resourceRegistry = std::make_shared<HdResourceRegistry>();
};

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
    HdRendererPluginRegistry::Define<HdTransferRendererPlugin>();
}

} // namespace

PXR_NAMESPACE_CLOSE_SCOPE
