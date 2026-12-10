#include "capture.h"

#include "../log.h"
#include "../win32_path.h"

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <utility>
#include <vector>

namespace wgc = winrt::Windows::Graphics::Capture;
namespace wgd = winrt::Windows::Graphics::DirectX;

namespace atrium {

struct MonitorCapture::DuplicatedEventHandle {
    HANDLE handle = nullptr;
    explicit DuplicatedEventHandle(HANDLE source)
    {
        if (source)
            DuplicateHandle(GetCurrentProcess(), source, GetCurrentProcess(), &handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    }
    DuplicatedEventHandle(const DuplicatedEventHandle&) = delete;
    DuplicatedEventHandle& operator=(const DuplicatedEventHandle&) = delete;
    ~DuplicatedEventHandle()
    {
        if (handle)
            CloseHandle(handle);
    }
};

namespace {

constexpr int kBuffers = 1;
constexpr ULONGLONG kColorRefreshIntervalMs = 1000;

// SetWindowCompositionAttribute: documented, not recommended, no header.
// WCA_EXCLUDED_FROM_DDA (Windows 10 1709): the window is left out of
// Desktop Duplication only.
struct CompositionData {
    DWORD attribute;
    PVOID data;
    SIZE_T size;
};
constexpr DWORD kExcludedFromDda = 24;
using SetCompositionFn = BOOL(WINAPI*)(HWND, CompositionData*);

SetCompositionFn SetComposition()
{
    static auto fn = reinterpret_cast<SetCompositionFn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    return fn;
}

bool RefreshCaptureColorInfo(HMONITOR monitor, bool baselineAdvancedColor, float& sdrWhiteScale, ULONGLONG& colorCheckedMs, bool& lost)
{
    if (!monitor)
        return true;
    const ULONGLONG now = GetTickCount64();
    if (now - colorCheckedMs < kColorRefreshIntervalMs)
        return true;
    colorCheckedMs = now;
    const MonitorColorInfo info = QueryMonitorColorInfo(monitor);
    sdrWhiteScale = info.sdrWhiteScale;
    if (info.advancedColor != baselineAdvancedColor) {
        lost = true;
        Log(L"capture: monitor color mode changed (advancedColor %d -> %d); restarting capture", baselineAdvancedColor ? 1 : 0, info.advancedColor ? 1 : 0);
        return false;
    }
    return true;
}

} // namespace

MonitorColorInfo QueryMonitorColorInfo(HMONITOR monitor)
{
    if (!monitor)
        return {};
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(monitor, &mi))
        return {};
    UINT32 pathCount = 0, modeCount = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS || pathCount == 0)
        return {};
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
        return {};
    for (UINT32 i = 0; i < pathCount; ++i) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || wcscmp(source.viewGdiDeviceName, mi.szDevice) != 0)
            continue;
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO adv{};
        adv.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        adv.header.size = sizeof(adv);
        adv.header.adapterId = paths[i].targetInfo.adapterId;
        adv.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&adv.header) != ERROR_SUCCESS)
            return {};
        if (adv.advancedColorEnabled && !adv.wideColorEnforced) {
            DISPLAYCONFIG_SDR_WHITE_LEVEL whiteLevel{};
            whiteLevel.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            whiteLevel.header.size = sizeof(whiteLevel);
            whiteLevel.header.adapterId = paths[i].targetInfo.adapterId;
            whiteLevel.header.id = paths[i].targetInfo.id;
            const ULONG raw = DisplayConfigGetDeviceInfo(&whiteLevel.header) == ERROR_SUCCESS ? whiteLevel.SDRWhiteLevel : 0;
            return ResolveMonitorColorInfo(true, false, raw);
        }
        return ResolveMonitorColorInfo(adv.advancedColorEnabled != 0, adv.wideColorEnforced != 0, 0);
    }
    return {};
}

bool PreferPowerSavingGpu()
{
    const std::wstring exe = ModulePath();
    if (exe.empty())
        return false;
    const wchar_t* key = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";
    DWORD size = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, exe.c_str(), RRF_RT_REG_SZ, nullptr, nullptr, &size) == ERROR_SUCCESS)
        return false; // the user chose already
    const wchar_t value[] = L"GpuPreference=1;";
    LSTATUS e = RegSetKeyValueW(HKEY_CURRENT_USER, key, exe.c_str(), REG_SZ, value, sizeof(value));
    Log(L"capture: graphics preference \"power saving\" for %s %s", exe.c_str(), e == ERROR_SUCCESS ? L"set (from the next start)" : L"could not be set");
    return e == ERROR_SUCCESS;
}

std::atomic<bool> g_remoteVisible{false};

void SetRemoteVisible(bool on) { g_remoteVisible = on; }
bool RemoteVisible() { return g_remoteVisible; }

void SetCaptureExclusion(HWND hwnd, bool visible, bool privateWindow)
{
    if (!hwnd)
        return;
    const bool remote = g_remoteVisible;
    BOOL on = remote && !privateWindow ? FALSE : TRUE;
    CompositionData d{kExcludedFromDda, &on, sizeof(on)};
    if ((!SetComposition() || !SetComposition()(hwnd, &d)) && !remote)
        visible = false; // without it, Desktop Duplication would see the window
    if (remote)
        visible = !privateWindow;
    if (!SetWindowDisplayAffinity(hwnd, visible ? WDA_NONE : WDA_EXCLUDEFROMCAPTURE))
        Log(L"capture: SetWindowDisplayAffinity failed (%lu)", GetLastError());
}

// ---- Windows.Graphics.Capture -------------------------------------------------

MonitorCapture::MonitorCapture(Gpu gpu, HMONITOR monitor, HANDLE frameEvent) : gpu_(std::move(gpu)), monitor_(monitor), frameEvent_(frameEvent) { Start(true); }

MonitorCapture::~MonitorCapture() { Stop(); }

bool MonitorCapture::Start(bool throwOnError)
{
    try {
        auto interop = winrt::get_activation_factory<wgc::GraphicsCaptureItem, IGraphicsCaptureItemInterop>();
        wgc::GraphicsCaptureItem item{nullptr};
        HRESULT hr = interop->CreateForMonitor(monitor_, winrt::guid_of<wgc::GraphicsCaptureItem>(), winrt::put_abi(item));
        if (FAILED(hr) || !item) {
            if (throwOnError)
                winrt::check_hresult(FAILED(hr) ? hr : E_FAIL);
            Log(L"capture: CreateForMonitor failed on resume (0x%08X)", static_cast<unsigned>(hr));
            lost_ = true;
            return false;
        }

        auto dxgi = gpu_.device.as<IDXGIDevice>();
        winrt::com_ptr<::IInspectable> inspectable;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi.get(), inspectable.put());
        if (FAILED(hr)) {
            if (throwOnError)
                winrt::check_hresult(hr);
            Log(L"capture: CreateDirect3D11DeviceFromDXGIDevice failed on resume (0x%08X)", static_cast<unsigned>(hr));
            lost_ = true;
            return false;
        }
        device_ = inspectable.as<wgd::Direct3D11::IDirect3DDevice>();

        size_ = item.Size();
        if (size_.Width <= 0 || size_.Height <= 0) {
            device_ = nullptr;
            lost_ = true;
            if (throwOnError)
                winrt::check_hresult(E_FAIL);
            return false;
        }
        const MonitorColorInfo color = QueryMonitorColorInfo(monitor_);
        baselineAdvancedColor_ = color.advancedColor;
        advancedColor_ = color.advancedColor;
        sdrWhiteScale_ = color.sdrWhiteScale;
        colorCheckedMs_ = GetTickCount64();
        const auto format = advancedColor_ ? wgd::DirectXPixelFormat::R16G16B16A16Float : wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized;
        // One buffer: each frame is closed right after its ROI is copied, and a
        // full-monitor buffer costs 4 bytes per pixel (8 bytes under FP16 HDR).
        pool_ = wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(device_, format, kBuffers, size_);
        active_ = std::make_shared<std::atomic<bool>>(true);
        frameEventCopy_ = std::make_shared<DuplicatedEventHandle>(frameEvent_);
        token_ = pool_.FrameArrived([active = active_, eventHandle = frameEventCopy_](auto&&, auto&&) {
            if (active->load(std::memory_order_acquire) && eventHandle && eventHandle->handle)
                SetEvent(eventHandle->handle);
        });
        session_ = pool_.CreateCaptureSession(item);
        session_.IsCursorCaptureEnabled(false);
        try {
            session_.IsBorderRequired(false); // no yellow border
        } catch (const winrt::hresult_error& e) {
            Log(L"capture: IsBorderRequired(false) rejected: 0x%08X", static_cast<unsigned>(e.code()));
        }
        session_.StartCapture();
        Log(L"capture: monitor %dx%d started (Windows.Graphics.Capture, %s, hdr %d, sdrWhiteScale %.2f)", size_.Width, size_.Height,
            advancedColor_ ? L"R16G16B16A16F" : L"B8G8R8A8", color.hdr ? 1 : 0, sdrWhiteScale_);
        return true;
    } catch (const winrt::hresult_error& e) {
        Stop();
        lost_ = true;
        if (throwOnError)
            throw;
        Log(L"capture: MonitorCapture start failed: 0x%08X", static_cast<unsigned>(e.code()));
        return false;
    }
}

void MonitorCapture::Stop()
{
    if (active_)
        active_->store(false, std::memory_order_release);
    MonitorCapture::Release();
    try {
        if (pool_)
            pool_.FrameArrived(token_);
        if (session_)
            session_.Close();
        if (pool_)
            pool_.Close();
    } catch (const winrt::hresult_error&) {
    }
    session_ = nullptr;
    pool_ = nullptr;
    device_ = nullptr;
    token_ = {};
    frameEventCopy_.reset();
    active_.reset();
}

void MonitorCapture::SetPaused(bool paused)
{
    if (paused == paused_)
        return;
    paused_ = paused;
    if (paused_) {
        Stop();
        Log(L"capture: paused (Windows.Graphics.Capture)");
        return;
    }
    if (!Start(false))
        lost_ = true;
}

ID3D11Texture2D* MonitorCapture::Acquire()
{
    Release();
    if (paused_ || !pool_)
        return nullptr;
    wgc::Direct3D11CaptureFrame latest{nullptr};
    try {
        while (auto f = pool_.TryGetNextFrame()) {
            if (latest)
                latest.Close();
            latest = f;
        }
        if (!latest)
            return nullptr;
        if (!RefreshCaptureColorInfo(monitor_, baselineAdvancedColor_, sdrWhiteScale_, colorCheckedMs_, lost_)) {
            latest.Close();
            return nullptr;
        }
        auto cs = latest.ContentSize();
        if (cs.Width <= 0 || cs.Height <= 0) {
            latest.Close();
            return nullptr;
        }
        if (cs.Width != size_.Width || cs.Height != size_.Height) {
            // Resolution changed: later frames come at the new size.
            size_ = cs;
            const auto format = advancedColor_ ? wgd::DirectXPixelFormat::R16G16B16A16Float : wgd::DirectXPixelFormat::B8G8R8A8UIntNormalized;
            pool_.Recreate(device_, format, kBuffers, size_);
            Log(L"capture: monitor resized to %dx%d", size_.Width, size_.Height);
        }
        frame_ = latest;
        auto access = frame_.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
        winrt::check_hresult(access->GetInterface(IID_PPV_ARGS(texture_.put())));
        return texture_.get();
    } catch (const winrt::hresult_error&) {
        if (latest)
            latest.Close();
        Release();
        lost_ = true;
        return nullptr;
    }
}

void MonitorCapture::Release()
{
    texture_ = nullptr;
    if (frame_) {
        frame_.Close();
        frame_ = nullptr;
    }
}

// ---- DXGI Desktop Duplication -------------------------------------------------

bool DuplicationCapture::Temporary(HRESULT why)
{
    // The secure desktop (UAC, lock) or a disconnected session: it comes back.
    return why == E_ACCESSDENIED || why == DXGI_ERROR_SESSION_DISCONNECTED || why == DXGI_ERROR_ACCESS_LOST;
}

std::unique_ptr<DuplicationCapture> DuplicationCapture::Create(const Gpu& gpu, HMONITOR monitor, HRESULT& why, bool& elsewhere)
{
    why = DXGI_ERROR_NOT_FOUND;
    elsewhere = false;
    // The monitor's output as DXGI lists it (on hybrid laptops only under the
    // GPU the process runs on); it must be on the device's adapter.
    winrt::com_ptr<IDXGIDevice> dxgi = gpu.device.as<IDXGIDevice>();
    winrt::com_ptr<IDXGIAdapter> mine;
    why = dxgi->GetAdapter(mine.put());
    if (FAILED(why))
        return nullptr;
    DXGI_ADAPTER_DESC md{};
    mine->GetDesc(&md);
    winrt::com_ptr<IDXGIOutput> output, o;
    for (UINT i = 0; !output && mine->EnumOutputs(i, o.put()) == S_OK; ++i, o = nullptr) {
        DXGI_OUTPUT_DESC d{};
        if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == monitor)
            output = o;
    }
    if (!output) {
        // Where DXGI lists it instead (the process was placed on another GPU).
        winrt::com_ptr<IDXGIAdapter1> adapter;
        for (UINT a = 0; !elsewhere && gpu.factory.as<IDXGIFactory1>()->EnumAdapters1(a, adapter.put()) == S_OK; ++a, adapter = nullptr) {
            DXGI_ADAPTER_DESC1 ad{};
            adapter->GetDesc1(&ad);
            for (UINT i = 0; adapter->EnumOutputs(i, o.put()) == S_OK; ++i, o = nullptr) {
                DXGI_OUTPUT_DESC d{};
                if (SUCCEEDED(o->GetDesc(&d)) && d.Monitor == monitor) {
                    elsewhere = true;
                    Log(L"capture: DXGI lists the bar's monitor under %s, not under %s that drives it", ad.Description, md.Description);
                    break;
                }
            }
        }
    }
    if (!output) {
        why = DXGI_ERROR_NOT_FOUND;
        return nullptr;
    }
    MonitorColorInfo color = QueryMonitorColorInfo(monitor);
    const bool baselineAdvancedColor = color.advancedColor;
    if (auto o6 = output.try_as<IDXGIOutput6>()) {
        DXGI_OUTPUT_DESC1 d1{};
        if (SUCCEEDED(o6->GetDesc1(&d1))) {
            if (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                color.advancedColor = true;
                color.hdr = true;
            } else if (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
                color.advancedColor = true;
            }
        }
    }
    // Capture FP16 linear scRGB on HDR / Advanced Color displays so Desktop
    // Duplication does not hard-clip highlights or apply uncalibrated SDR scaling;
    // keep plain SDR displays on 8-bit BGRA.
    winrt::com_ptr<IDXGIOutputDuplication> dup;
    if (auto o5 = output.try_as<IDXGIOutput5>()) {
        if (color.advancedColor) {
            const DXGI_FORMAT formats[] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_B8G8R8A8_UNORM};
            why = o5->DuplicateOutput1(gpu.device.get(), 0, static_cast<UINT>(std::size(formats)), formats, dup.put());
        } else {
            const DXGI_FORMAT formats[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
            why = o5->DuplicateOutput1(gpu.device.get(), 0, 1, formats, dup.put());
        }
    } else {
        why = output.as<IDXGIOutput1>()->DuplicateOutput(gpu.device.get(), dup.put());
    }
    if (FAILED(why))
        return nullptr;
    DXGI_OUTDUPL_DESC desc{};
    dup->GetDesc(&desc);
    if (desc.Rotation != DXGI_MODE_ROTATION_IDENTITY && desc.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
        why = DXGI_ERROR_UNSUPPORTED; // a rotated screen comes unrotated; the capture's frames fit the glass as they are
        return nullptr;
    }
    auto c = std::make_unique<DuplicationCapture>(Tag{});
    c->dup_ = std::move(dup);
    c->monitor_ = monitor;
    c->baselineAdvancedColor_ = baselineAdvancedColor;
    c->sdrWhiteScale_ = color.sdrWhiteScale;
    c->colorCheckedMs_ = GetTickCount64();
    const wchar_t* fmtName = desc.ModeDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT ? L"R16G16B16A16F" : L"B8G8R8A8";
    Log(L"capture: monitor %ux%u started (DXGI Desktop Duplication, %s, hdr %d, sdrWhiteScale %.2f)", desc.ModeDesc.Width, desc.ModeDesc.Height, fmtName,
        color.hdr ? 1 : 0, c->sdrWhiteScale_);
    why = S_OK;
    return c;
}

DuplicationCapture::~DuplicationCapture() { DuplicationCapture::Release(); }

void DuplicationCapture::SetPaused(bool paused)
{
    if (paused == paused_)
        return;
    paused_ = paused;
    if (paused_) {
        Release();
        if (dup_) {
            dup_ = nullptr;
            Log(L"capture: paused (DXGI Desktop Duplication)");
        }
        lost_ = false;
        return;
    }
    if (!dup_)
        lost_ = true;
}

ID3D11Texture2D* DuplicationCapture::Acquire()
{
    Release();
    if (paused_ || lost_ || !dup_)
        return nullptr;

    DXGI_OUTDUPL_FRAME_INFO info{};
    winrt::com_ptr<IDXGIResource> resource;
    // Keep acquisition and release on the thread that presents with this device.
    HRESULT hr = dup_->AcquireNextFrame(0, &info, resource.put());
    if (hr == DXGI_ERROR_WAIT_TIMEOUT)
        return nullptr;
    if (FAILED(hr)) {
        lost_ = true;
        Log(L"capture: duplication stopped (0x%08X)", static_cast<unsigned>(hr));
        return nullptr;
    }

    acquired_ = true;
    if (info.LastPresentTime.QuadPart != 0)
        texture_ = resource.try_as<ID3D11Texture2D>();
    if (!texture_) {
        Release(); // Pointer-only updates also own a frame.
        return nullptr;
    }
    if (!RefreshCaptureColorInfo(monitor_, baselineAdvancedColor_, sdrWhiteScale_, colorCheckedMs_, lost_)) {
        Release();
        return nullptr;
    }
    return texture_.get();
}

void DuplicationCapture::Release()
{
    if (!acquired_)
        return;
    texture_ = nullptr;
    acquired_ = false;
    if (!dup_)
        return;
    HRESULT hr = dup_->ReleaseFrame();
    if (FAILED(hr)) {
        lost_ = true;
        Log(L"capture: duplication release failed (0x%08X)", static_cast<unsigned>(hr));
    }
}

} // namespace atrium
