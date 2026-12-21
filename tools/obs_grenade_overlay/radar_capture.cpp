// SPDX-License-Identifier: GPL-2.0-or-later
// 雷达抓帧、WIC JPEG 编码与私网 HTTP 上传；不依赖 OpenCV，也不进入 OBS 渲染线程。
#include "radar_capture.h"

#include <windows.h>
#include <wincodec.h>
#include <winhttp.h>
#include <objbase.h>
#include <oleauto.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

namespace xen_obs::radar {
namespace {
// 所有函数都声明为 noexcept；内部仍用 try/catch 兜住容器分配失败等标准库异常。
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;

    T* get() const noexcept { return pointer_; }
    T** put() noexcept {
        reset();
        return &pointer_;
    }
    T* operator->() const noexcept { return pointer_; }
    explicit operator bool() const noexcept { return pointer_ != nullptr; }
    void reset() noexcept {
        if (pointer_) {
            pointer_->Release();
            pointer_ = nullptr;
        }
    }

private:
    T* pointer_ = nullptr;
};

struct InternetHandle {
    HINTERNET value = nullptr;
    explicit InternetHandle(HINTERNET handle = nullptr) noexcept : value(handle) {}
    ~InternetHandle() {
        if (value) WinHttpCloseHandle(value);
    }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
};

struct ScreenDc {
    HDC value = nullptr;
    ScreenDc() = default;
    explicit ScreenDc(HDC handle) noexcept : value(handle) {}
    ~ScreenDc() {
        if (value) ReleaseDC(nullptr, value);
    }
    ScreenDc(const ScreenDc&) = delete;
    ScreenDc& operator=(const ScreenDc&) = delete;
};

struct MemoryDc {
    HDC value = nullptr;
    MemoryDc() = default;
    explicit MemoryDc(HDC handle) noexcept : value(handle) {}
    ~MemoryDc() {
        if (value) DeleteDC(value);
    }
    MemoryDc(const MemoryDc&) = delete;
    MemoryDc& operator=(const MemoryDc&) = delete;
};

struct BitmapHandle {
    HBITMAP value = nullptr;
    BitmapHandle() = default;
    explicit BitmapHandle(HBITMAP handle) noexcept : value(handle) {}
    ~BitmapHandle() {
        if (value) DeleteObject(value);
    }
    BitmapHandle(const BitmapHandle&) = delete;
    BitmapHandle& operator=(const BitmapHandle&) = delete;
};

struct ComInitialization {
    bool uninitialize = false;
    ~ComInitialization() {
        if (uninitialize) CoUninitialize();
    }
    ComInitialization(const ComInitialization&) = delete;
    ComInitialization& operator=(const ComInitialization&) = delete;
    ComInitialization() = default;
};

std::string win32_error(const char* message) {
    char suffix[64]{};
    std::snprintf(suffix, sizeof(suffix), "（Win32错误 %lu）",
                  static_cast<unsigned long>(GetLastError()));
    return std::string(message) + suffix;
}

std::string hresult_error(const char* message, HRESULT result) {
    char suffix[64]{};
    std::snprintf(suffix, sizeof(suffix), "（HRESULT 0x%08lX）",
                  static_cast<unsigned long>(result));
    return std::string(message) + suffix;
}

bool to_wide(const std::string& value, std::wstring& result, std::string& error) {
    result.clear();
    if (value.empty()) return true;
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
        error = "雷达请求文本过长";
        return false;
    }
    const int length = static_cast<int>(value.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length,
                                          nullptr, 0);
    if (count <= 0) {
        error = "雷达请求文本不是有效的 UTF-8";
        return false;
    }
    result.resize(static_cast<std::size_t>(count));
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), length, result.data(),
                            count) != count) {
        error = "雷达请求文本转换失败";
        return false;
    }
    return true;
}

std::string with_captured_at(const std::string& query, std::int64_t captured_at_ns) {
    if (query.find("captured_at_ns=") != std::string::npos) return query;
    std::string result = query;
    if (result.empty()) result = "?";
    else if (result.back() != '?' && result.back() != '&') result.push_back('&');
    result += "captured_at_ns=";
    result += std::to_string(captured_at_ns);
    return result;
}
} // namespace

bool measure_bgra(const std::uint8_t* bgra, int width, int height, CaptureStats& stats) noexcept {
    try {
        if (!bgra || width <= 0 || height <= 0) return false;
        const std::size_t w = static_cast<std::size_t>(width);
        const std::size_t h = static_cast<std::size_t>(height);
        if (w > std::numeric_limits<std::size_t>::max() / h) return false;
        const std::size_t pixels = w * h;
        std::vector<float> luma(pixels);
        double luma_sum = 0.0;
        for (std::size_t index = 0; index < pixels; ++index) {
            const std::uint8_t* pixel = bgra + index * 4;
            const float value = 0.299f * static_cast<float>(pixel[2]) +
                                0.587f * static_cast<float>(pixel[1]) +
                                0.114f * static_cast<float>(pixel[0]);
            luma[index] = value;
            luma_sum += static_cast<double>(value);
        }
        stats.mean_luma = luma_sum / static_cast<double>(pixels);
        double edge_sum = 0.0;
        std::size_t edge_count = 0;
        for (std::size_t y = 0; y < h; ++y) {
            for (std::size_t x = 0; x < w; ++x) {
                const std::size_t index = y * w + x;
                if (x + 1 < w) {
                    edge_sum += static_cast<double>(std::fabs(luma[index] - luma[index + 1]));
                    ++edge_count;
                }
                if (y + 1 < h) {
                    edge_sum += static_cast<double>(std::fabs(luma[index] - luma[index + w]));
                    ++edge_count;
                }
            }
        }
        stats.edge_energy = edge_count ? edge_sum / static_cast<double>(edge_count) : 0.0;
        return true;
    } catch (...) {
        return false;
    }
}

bool black_frame(const CaptureStats& stats) noexcept {
    return stats.mean_luma < 8.0 && stats.edge_energy < 2.0;
}

AttemptOutcome attempt_outcome(bool ok, bool black) noexcept {
    if (ok) return AttemptOutcome::success;
    return black ? AttemptOutcome::black_frame : AttemptOutcome::failure;
}

RecoveryState::RecoveryState(RecoveryPolicy policy) noexcept {
    if (policy.initial_backoff_ms < 1) policy.initial_backoff_ms = 1;
    if (policy.max_backoff_ms < policy.initial_backoff_ms)
        policy.max_backoff_ms = policy.initial_backoff_ms;
    policy_ = policy;
}

void RecoveryState::reset() noexcept {
    paused_ = false;
    black_probe_pending_ = false;
    backoff_ms_ = 0;
    retry_at_ms_ = 0;
}

bool RecoveryState::ready(std::int64_t now_ms, bool waiting_for_spawn) const noexcept {
    if (!paused_ || now_ms >= retry_at_ms_) return true;
    constexpr std::int64_t kBlackProbeDelayMs = 200;
    return waiting_for_spawn && black_probe_pending_ &&
           now_ms - (retry_at_ms_ - policy_.initial_backoff_ms) >= kBlackProbeDelayMs;
}

RecoveryUpdate RecoveryState::on_attempt(AttemptOutcome outcome,
                                         std::int64_t started_ms,
                                         std::int64_t finished_ms) noexcept {
    RecoveryUpdate update;
    update.outcome = outcome;
    if (outcome == AttemptOutcome::success) {
        // 只有从故障段恢复时才需要写一条恢复日志；正常帧保持原行为。
        update.log_recovered = paused_;
        reset();
        return update;
    }
    const bool entering = !paused_;
    const bool early_probe = black_probe_pending_ && started_ms < retry_at_ms_;
    black_probe_pending_ = entering && outcome == AttemptOutcome::black_frame;
    if (early_probe) {
        // 短转场额外检查一次。仍黑则沿用原期限，上传等错误从本次失败重新等待。
        if (outcome == AttemptOutcome::failure) retry_at_ms_ = finished_ms + policy_.initial_backoff_ms;
        update.paused = true;
        update.backoff_ms = std::max<std::int64_t>(0, retry_at_ms_ - finished_ms);
        return update;
    }
    if (entering) {
        backoff_ms_ = policy_.initial_backoff_ms;
    } else if (backoff_ms_ >= policy_.max_backoff_ms) {
        backoff_ms_ = policy_.max_backoff_ms;
    } else if (backoff_ms_ > policy_.max_backoff_ms / 2) {
        backoff_ms_ = policy_.max_backoff_ms;
    } else {
        backoff_ms_ *= 2;
    }
    paused_ = true;
    retry_at_ms_ = finished_ms + backoff_ms_;
    update.paused = true;
    update.log_failure = entering;
    update.backoff_ms = backoff_ms_;
    return update;
}

int capture_interval_ms(bool game, bool fast, std::int64_t now_ms,
                        std::int64_t freeze_until_ms, int menu_interval_ms) noexcept {
    if (!game) return std::clamp(menu_interval_ms,100,2000);
    if (fast) return 14;
    return now_ms < freeze_until_ms ? 33 : 80;
}

RadarLoopAction radar_loop_action(bool stopping, bool enabled, bool triggered,
                                  bool retry_ready) noexcept {
    if (stopping) return RadarLoopAction::exit;
    if (!enabled) return RadarLoopAction::disabled;
    if (!triggered || !retry_ready) return RadarLoopAction::idle;
    return RadarLoopAction::capture;
}

bool capture_bgra(const Roi& roi, std::vector<std::uint8_t>& bgra, int& width, int& height,
                  std::string& error) noexcept {
    error.clear();
    width = 0;
    height = 0;
    bgra.clear();
    try {
        if (roi.width <= 0 || roi.height <= 0) {
            error = "雷达抓帧 ROI 尺寸必须为正数";
            return false;
        }
        const int virtual_x = GetSystemMetrics(SM_XVIRTUALSCREEN);
        const int virtual_y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int virtual_width = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        const int virtual_height = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (virtual_width <= 0 || virtual_height <= 0) {
            error = "当前会话没有可用的虚拟屏幕，无法 GDI 抓屏";
            return false;
        }
        const std::int64_t left = roi.x;
        const std::int64_t top = roi.y;
        const std::int64_t right = left + roi.width;
        const std::int64_t bottom = top + roi.height;
        const std::int64_t screen_right = static_cast<std::int64_t>(virtual_x) + virtual_width;
        const std::int64_t screen_bottom = static_cast<std::int64_t>(virtual_y) + virtual_height;
        if (left < virtual_x || top < virtual_y || right > screen_right || bottom > screen_bottom) {
            error = "雷达抓帧 ROI 超出虚拟屏幕范围";
            return false;
        }
        if (roi.width > 32768 || roi.height > 32768) {
            error = "雷达抓帧 ROI 尺寸超出上限";
            return false;
        }
        const std::size_t pixels =
            static_cast<std::size_t>(roi.width) * static_cast<std::size_t>(roi.height);
        ScreenDc screen(GetDC(nullptr));
        if (!screen.value) {
            error = win32_error("无法获取桌面设备上下文");
            return false;
        }
        MemoryDc memory(CreateCompatibleDC(screen.value));
        if (!memory.value) {
            error = win32_error("无法创建桌面兼容设备上下文");
            return false;
        }
        BitmapHandle bitmap(CreateCompatibleBitmap(screen.value, roi.width, roi.height));
        if (!bitmap.value) {
            error = win32_error("无法创建桌面兼容位图");
            return false;
        }
        const HGDIOBJ previous = SelectObject(memory.value, bitmap.value);
        if (!previous || previous == HGDI_ERROR) {
            error = win32_error("无法选择桌面兼容位图");
            return false;
        }
        const BOOL blitted = BitBlt(memory.value, 0, 0, roi.width, roi.height, screen.value,
                                    roi.x, roi.y, SRCCOPY | CAPTUREBLT);
        // GetDIBits 要求位图不处于选中状态，必须先恢复原对象。
        SelectObject(memory.value, previous);
        if (!blitted) {
            error = win32_error("桌面 BitBlt 抓取失败");
            return false;
        }
        bgra.assign(pixels * 4, 0);
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = roi.width;
        info.bmiHeader.biHeight = -roi.height; // 负高度表示自上而下的行序。
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        const int lines = GetDIBits(memory.value, bitmap.value, 0, static_cast<UINT>(roi.height),
                                    bgra.data(), &info, DIB_RGB_COLORS);
        if (lines != roi.height) {
            bgra.clear();
            error = win32_error("读取桌面像素失败");
            return false;
        }
        width = roi.width;
        height = roi.height;
        return true;
    } catch (...) {
        bgra.clear();
        width = 0;
        height = 0;
        error = "雷达抓帧发生未预期异常";
        return false;
    }
}

bool encode_jpeg(const std::vector<std::uint8_t>& bgra, int width, int height, int quality,
                 std::vector<std::uint8_t>& jpeg, std::string& error) noexcept {
    error.clear();
    jpeg.clear();
    try {
        if (width <= 0 || height <= 0) {
            error = "雷达 JPEG 尺寸必须为正数";
            return false;
        }
        if (width > 32768 || height > 32768) {
            error = "雷达 JPEG 尺寸超出上限";
            return false;
        }
        const std::size_t pixels =
            static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        if (bgra.size() < pixels * 4) {
            error = "雷达 JPEG 输入 BGRA 数据长度不足";
            return false;
        }
        const int clamped_quality = std::clamp(quality, 1, 100);
        struct ThreadWic {
            bool com_init = false;
            bool com_uninit = false;
            IWICImagingFactory* factory = nullptr;
            ~ThreadWic() {
                if (factory) { factory->Release(); factory = nullptr; }
                if (com_uninit) CoUninitialize();
            }
            IWICImagingFactory* get(std::string& err) {
                if (!com_init) {
                    const HRESULT com_result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                    if (SUCCEEDED(com_result)) {
                        com_init = true;
                        com_uninit = true;
                    } else if (com_result == RPC_E_CHANGED_MODE) {
                        com_init = true;
                    } else {
                        err = hresult_error("初始化 WIC COM 环境失败", com_result);
                        return nullptr;
                    }
                }
                if (!factory) {
                    const HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                                        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
                    if (FAILED(hr)) {
                        err = hresult_error("创建 WIC 图像工厂失败", hr);
                        factory = nullptr;
                        return nullptr;
                    }
                }
                return factory;
            }
        };
        thread_local ThreadWic wic;
        IWICImagingFactory* factory = wic.get(error);
        if (!factory) return false;
        ComPtr<IStream> memory_stream;
        HRESULT result = CreateStreamOnHGlobal(nullptr, TRUE, memory_stream.put());
        if (FAILED(result)) {
            error = hresult_error("创建 JPEG 内存流失败", result);
            return false;
        }
        ComPtr<IWICStream> stream;
        result = factory->CreateStream(stream.put());
        if (FAILED(result)) {
            error = hresult_error("创建 WIC 流失败", result);
            return false;
        }
        result = stream->InitializeFromIStream(memory_stream.get());
        if (FAILED(result)) {
            error = hresult_error("初始化 WIC 内存流失败", result);
            return false;
        }
        ComPtr<IWICBitmapEncoder> encoder;
        result = factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.put());
        if (FAILED(result)) {
            error = hresult_error("创建 JPEG 编码器失败", result);
            return false;
        }
        result = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
        if (FAILED(result)) {
            error = hresult_error("初始化 JPEG 编码器失败", result);
            return false;
        }
        ComPtr<IWICBitmapFrameEncode> frame;
        ComPtr<IPropertyBag2> properties;
        result = encoder->CreateNewFrame(frame.put(), properties.put());
        if (FAILED(result)) {
            error = hresult_error("创建 JPEG 帧失败", result);
            return false;
        }
        if (properties) {
            PROPBAG2 option{};
            option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
            VARIANT value;
            VariantInit(&value);
            value.vt = VT_R4;
            value.fltVal = static_cast<float>(clamped_quality) / 100.0f;
            const HRESULT quality_result = properties->Write(1, &option, &value);
            VariantClear(&value);
            if (FAILED(quality_result)) {
                error = hresult_error("设置 JPEG 质量失败", quality_result);
                return false;
            }
        }
        result = frame->Initialize(properties.get());
        if (FAILED(result)) {
            error = hresult_error("初始化 JPEG 帧失败", result);
            return false;
        }
        result = frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height));
        if (FAILED(result)) {
            error = hresult_error("设置 JPEG 尺寸失败", result);
            return false;
        }
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGR;
        result = frame->SetPixelFormat(&format);
        if (SUCCEEDED(result) && IsEqualGUID(format, GUID_WICPixelFormat32bppBGR)) {
            const UINT stride = static_cast<UINT>(width) * 4;
            const UINT buffer_size = stride * static_cast<UINT>(height);
            result = frame->WritePixels(static_cast<UINT>(height), stride, buffer_size,
                                        const_cast<std::uint8_t*>(bgra.data()));
        } else {
            format = GUID_WICPixelFormat24bppBGR;
            result = frame->SetPixelFormat(&format);
            if (FAILED(result) || !IsEqualGUID(format, GUID_WICPixelFormat24bppBGR)) {
                error = "JPEG 编码器不接受 32/24 位 BGR 像素格式";
                return false;
            }
            const std::size_t stride = static_cast<std::size_t>(width) * 3;
            std::vector<std::uint8_t> bgr(stride * static_cast<std::size_t>(height));
            for (int y = 0; y < height; ++y) {
                const std::uint8_t* source = bgra.data() + static_cast<std::size_t>(y) *
                                                             static_cast<std::size_t>(width) * 4;
                std::uint8_t* target = bgr.data() + static_cast<std::size_t>(y) * stride;
                for (int x = 0; x < width; ++x) {
                    target[0] = source[0];
                    target[1] = source[1];
                    target[2] = source[2];
                    source += 4;
                    target += 3;
                }
            }
            const UINT buffer_size = static_cast<UINT>(bgr.size());
            result = frame->WritePixels(static_cast<UINT>(height), static_cast<UINT>(stride),
                                        buffer_size, bgr.data());
        }
        if (FAILED(result)) {
            error = hresult_error("写入 JPEG 像素失败", result);
            return false;
        }
        result = frame->Commit();
        if (FAILED(result)) {
            error = hresult_error("提交 JPEG 帧失败", result);
            return false;
        }
        result = encoder->Commit();
        if (FAILED(result)) {
            error = hresult_error("提交 JPEG 编码失败", result);
            return false;
        }
        LARGE_INTEGER start{};
        result = memory_stream->Seek(start, STREAM_SEEK_SET, nullptr);
        if (FAILED(result)) {
            error = hresult_error("定位 JPEG 内存流失败", result);
            return false;
        }
        for (;;) {
            std::uint8_t buffer[8192];
            ULONG received = 0;
            result = memory_stream->Read(buffer, static_cast<ULONG>(sizeof(buffer)), &received);
            if (received > 0) jpeg.insert(jpeg.end(), buffer, buffer + received);
            if (result == S_FALSE) break;
            if (FAILED(result)) {
                jpeg.clear();
                error = hresult_error("读取 JPEG 内存流失败", result);
                return false;
            }
            if (received == 0) break;
        }
        if (jpeg.size() < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8 ||
            jpeg[jpeg.size() - 2] != 0xFF || jpeg[jpeg.size() - 1] != 0xD9) {
            jpeg.clear();
            error = "JPEG 编码输出不是有效的 JPEG 数据";
            return false;
        }
        return true;
    } catch (...) {
        jpeg.clear();
        error = "雷达 JPEG 编码发生未预期异常";
        return false;
    }
}

RadarUploader::~RadarUploader() noexcept {
    reset();
}

void RadarUploader::reset() noexcept {
    if (connection_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(connection_));
        connection_ = nullptr;
    }
    if (session_) {
        WinHttpCloseHandle(static_cast<HINTERNET>(session_));
        session_ = nullptr;
    }
    connected_base_.clear();
    connected_timeout_ms_ = 0;
}

bool RadarUploader::post_jpeg(const std::string& base_url, const std::string& query,
                              const std::vector<std::uint8_t>& jpeg, int timeout_ms,
                              std::string& reply, std::string& error) noexcept {
    reply.clear();
    error.clear();
    try {
        if (base_url.empty()) {
            error = "雷达上传地址为空";
            return false;
        }
        if (base_url.size() > 512) {
            error = "雷达上传地址过长";
            return false;
        }
        if (jpeg.empty()) {
            error = "雷达帧数据为空";
            return false;
        }
        if (timeout_ms <= 0) {
            error = "雷达上传超时必须为正数";
            return false;
        }
        if (!query.empty() && query.front() != '?') {
            error = "雷达上传查询参数必须以 ? 开头";
            return false;
        }
        if (query.size() > 4096) {
            error = "雷达上传查询参数过长";
            return false;
        }
        if (jpeg.size() > static_cast<std::size_t>(std::numeric_limits<DWORD>::max())) {
            error = "雷达帧数据超出 WinHTTP 单次发送上限";
            return false;
        }
        std::string stripped = base_url;
        while (!stripped.empty() && stripped.back() == '/') stripped.pop_back();
        if (stripped.empty() || stripped.find('?') != std::string::npos ||
            stripped.find('#') != std::string::npos) {
            error = "雷达上传地址必须为 http://主机:端口，不能带路径、查询、账号或片段";
            return false;
        }
        std::wstring wide_base;
        if (!to_wide(stripped, wide_base, error)) return false;

        URL_COMPONENTS parts{};
        parts.dwStructSize = sizeof(parts);
        parts.dwHostNameLength = DWORD(-1);
        parts.dwUrlPathLength = DWORD(-1);
        parts.dwExtraInfoLength = DWORD(-1);
        parts.dwUserNameLength = DWORD(-1);
        parts.dwPasswordLength = DWORD(-1);
        if (!WinHttpCrackUrl(wide_base.c_str(), static_cast<DWORD>(wide_base.size()), 0, &parts)) {
            error = win32_error("雷达上传地址无法解析");
            return false;
        }
        const bool root_path = parts.dwUrlPathLength == 0 ||
            (parts.dwUrlPathLength == 1 && parts.lpszUrlPath && parts.lpszUrlPath[0] == L'/');
        if (parts.nScheme != INTERNET_SCHEME_HTTP || parts.dwHostNameLength == 0 ||
            parts.dwUserNameLength != 0 || parts.dwPasswordLength != 0 ||
            parts.dwExtraInfoLength != 0 || !root_path || parts.nPort == 0) {
            error = "雷达上传地址必须为 http://主机:端口，不能带路径、查询、账号或片段";
            return false;
        }
        const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
        std::wstring path;
        if (!to_wide("/radar/frame" + query, path, error)) return false;

        const auto ensure_connection = [&]() -> bool {
            if (session_ && connection_ && connected_base_ == stripped &&
                connected_timeout_ms_ == timeout_ms) {
                return true;
            }
            reset();
            HINTERNET ses = WinHttpOpen(L"XenObsRadar/1", WINHTTP_ACCESS_TYPE_NO_PROXY,
                                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
            if (!ses) {
                error = win32_error("雷达上传 HTTP 会话初始化失败");
                return false;
            }
            if (!WinHttpSetTimeouts(ses, timeout_ms, timeout_ms, timeout_ms, timeout_ms)) {
                WinHttpCloseHandle(ses);
                error = win32_error("雷达上传超时设置失败");
                return false;
            }
            HINTERNET conn = WinHttpConnect(ses, host.c_str(), parts.nPort, 0);
            if (!conn) {
                WinHttpCloseHandle(ses);
                error = win32_error("雷达上传连接初始化失败");
                return false;
            }
            session_ = ses;
            connection_ = conn;
            connected_base_ = stripped;
            connected_timeout_ms_ = timeout_ms;
            return true;
        };

        const auto send_once = [&]() -> bool {
            if (!ensure_connection()) return false;
            InternetHandle request(WinHttpOpenRequest(
                static_cast<HINTERNET>(connection_), L"POST", path.c_str(), nullptr,
                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, 0));
            if (!request.value) {
                error = win32_error("雷达上传请求创建失败");
                return false;
            }
            DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
            if (!WinHttpSetOption(request.value, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy,
                                  sizeof(redirect_policy))) {
                error = win32_error("雷达上传禁止重定向设置失败");
                return false;
            }
            DWORD disable_cookies = WINHTTP_DISABLE_COOKIES;
            WinHttpSetOption(request.value, WINHTTP_OPTION_DISABLE_FEATURE, &disable_cookies,
                             sizeof(disable_cookies));
            if (!WinHttpSendRequest(request.value,
                                    L"Content-Type: image/jpeg\r\nConnection: keep-alive\r\n",
                                    DWORD(-1),
                                    const_cast<std::uint8_t*>(jpeg.data()),
                                    static_cast<DWORD>(jpeg.size()),
                                    static_cast<DWORD>(jpeg.size()), 0)) {
                error = win32_error("雷达帧上传发送失败");
                return false;
            }
            if (!WinHttpReceiveResponse(request.value, nullptr)) {
                error = win32_error("雷达帧上传未收到响应");
                return false;
            }
            DWORD status = 0;
            DWORD status_length = sizeof(status);
            if (!WinHttpQueryHeaders(request.value,
                                     WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                     WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_length,
                                     WINHTTP_NO_HEADER_INDEX)) {
                error = win32_error("雷达帧上传状态码不可用");
                return false;
            }
            if (status != 200) {
                error = "雷达帧上传返回 HTTP 状态 " + std::to_string(status);
                return false;
            }
            for (;;) {
                if (reply.size() >= 4096) break;
                DWORD available = 0;
                if (!WinHttpQueryDataAvailable(request.value, &available)) {
                    error = win32_error("读取雷达上传响应失败");
                    return false;
                }
                if (available == 0) break;
                const DWORD wanted = static_cast<DWORD>(
                    std::min<std::size_t>(available, 4096 - reply.size()));
                if (wanted == 0) break;
                const std::size_t offset = reply.size();
                reply.resize(offset + wanted);
                DWORD received = 0;
                if (!WinHttpReadData(request.value, reply.data() + offset, wanted, &received)) {
                    reply.resize(offset);
                    error = win32_error("读取雷达上传响应失败");
                    return false;
                }
                reply.resize(offset + received);
                if (received == 0) break;
            }
            return true;
        };

        // 复用长连接遇到对端关闭时自动重建连接重试一次。
        const bool had_connection = (connection_ != nullptr && connected_base_ == stripped);
        if (send_once()) return true;
        if (had_connection) {
            reply.clear();
            error.clear();
            reset();
            return send_once();
        }
        reset();
        return false;
    } catch (...) {
        reply.clear();
        error = "雷达上传发生未预期异常";
        reset();
        return false;
    }
}

bool post_jpeg(const std::string& base_url, const std::string& query,
               const std::vector<std::uint8_t>& jpeg, int timeout_ms, std::string& reply,
               std::string& error) noexcept {
    RadarUploader uploader;
    return uploader.post_jpeg(base_url, query, jpeg, timeout_ms, reply, error);
}

UploadResult capture_and_upload(RadarUploader& uploader, const Roi& roi,
                                const std::string& base_url, const std::string& query,
                                int jpeg_quality, int timeout_ms,
                                std::int64_t captured_at_ns) noexcept {
    UploadResult result;
    try {
        std::vector<std::uint8_t> bgra;
        int width = 0;
        int height = 0;
        if (!capture_bgra(roi, bgra, width, height, result.error)) return result;
        if (!measure_bgra(bgra.data(), width, height, result.stats)) {
            result.error = "雷达抓帧像素亮度测量失败";
            return result;
        }
        if (black_frame(result.stats)) {
            result.black = true;
            result.error = "雷达抓帧黑屏：画面亮度或边缘过低，未上传";
            return result;
        }
        std::vector<std::uint8_t> jpeg;
        if (!encode_jpeg(bgra, width, height, jpeg_quality, jpeg, result.error)) return result;
        if (jpeg.size() > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
            result.error = "雷达 JPEG 数据超出计数上限";
            return result;
        }
        result.jpeg_bytes = static_cast<int>(jpeg.size());
        const std::string final_query = with_captured_at(query, captured_at_ns);
        if (!uploader.post_jpeg(base_url, final_query, jpeg, timeout_ms, result.reply, result.error))
            return result;
        result.ok = true;
        return result;
    } catch (...) {
        result.ok = false;
        result.error = "雷达抓帧上传发生未预期异常";
        return result;
    }
}

UploadResult capture_and_upload(const Roi& roi, const std::string& base_url,
                                const std::string& query, int jpeg_quality, int timeout_ms,
                                std::int64_t captured_at_ns) noexcept {
    RadarUploader uploader;
    return capture_and_upload(uploader, roi, base_url, query, jpeg_quality, timeout_ms,
                              captured_at_ns);
}
} // namespace xen_obs::radar
