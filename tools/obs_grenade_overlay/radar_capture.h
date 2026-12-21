// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef XEN_OBS_RADAR_CAPTURE_H
#define XEN_OBS_RADAR_CAPTURE_H
#include <cstdint>
#include <string>
#include <vector>
namespace xen_obs::radar {
struct Roi { int x=10,y=10,width=479,height=479; };
struct CaptureStats { double mean_luma=0; double edge_energy=0; };
// 纯函数：BGRA(4字节/像素，行优先) 的亮度均值与相邻像素平均绝对差；空/尺寸非法返回false。
bool measure_bgra(const std::uint8_t* bgra,int width,int height,CaptureStats& stats) noexcept;
// 纯函数：mean_luma < 8 且 edge_energy < 2 视为黑屏/无效帧。
bool black_frame(const CaptureStats& stats) noexcept;
// 抓帧尝试结果分类：黑帧单独分类，既不算上传成功，也不进入上传失败统计。
enum class AttemptOutcome { success, black_frame, failure };
AttemptOutcome attempt_outcome(bool ok, bool black) noexcept;
// 有界恢复参数：失败后首 1 秒、上限 4 秒，连续失败按 2 倍递增。
constexpr std::int64_t kRecoveryInitialBackoffMs = 1000;
constexpr std::int64_t kRecoveryMaxBackoffMs = 4000;
struct RecoveryPolicy {
    std::int64_t initial_backoff_ms = kRecoveryInitialBackoffMs;
    std::int64_t max_backoff_ms = kRecoveryMaxBackoffMs;
};
// 一次尝试结果对恢复状态的影响。log_failure/log_recovered 只在状态切换时置 true，
// 因此同一故障段内连续黑帧/上传失败不会重复刷日志。
struct RecoveryUpdate {
    AttemptOutcome outcome = AttemptOutcome::success;
    bool paused = false;
    bool log_failure = false;
    bool log_recovered = false;
    std::int64_t backoff_ms = 0;
};
// 纯逻辑有界退避状态机，供独立雷达线程和专项测试共用；不访问系统、网络或线程。
class RecoveryState {
public:
    explicit RecoveryState(RecoveryPolicy policy = {}) noexcept;
    // 设置/配置变化或重新启用后复位到正常状态。
    void reset() noexcept;
    // 等待出生号位时，首次黑帧允许一次提前抓帧。仍黑时保留原定重试时间。
    bool ready(std::int64_t now_ms, bool waiting_for_spawn = false) const noexcept;
    // 按开始时刻区分提前与常规尝试，从返回时刻计算新的退避。
    RecoveryUpdate on_attempt(AttemptOutcome outcome, std::int64_t started_ms,
                              std::int64_t finished_ms) noexcept;
    RecoveryUpdate on_attempt(AttemptOutcome outcome, std::int64_t now_ms) noexcept {
        return on_attempt(outcome, now_ms, now_ms);
    }
    bool paused() const noexcept { return paused_; }
    std::int64_t backoff_ms() const noexcept { return backoff_ms_; }
    std::int64_t retry_at_ms() const noexcept { return retry_at_ms_; }

private:
    RecoveryPolicy policy_;
    bool paused_ = false;
    bool black_probe_pending_ = false;
    std::int64_t backoff_ms_ = 0;
    std::int64_t retry_at_ms_ = 0;
};
int capture_interval_ms(bool game, bool fast, std::int64_t now_ms,
                        std::int64_t freeze_until_ms, int menu_interval_ms) noexcept;
// 雷达线程单步动作：停止请求优先；设置关闭返回 disabled（不抓帧、不保留退避）；
// 没有触发或仍在退避期返回 idle；触发且退避结束才返回 capture。
enum class RadarLoopAction { exit, disabled, idle, capture };
RadarLoopAction radar_loop_action(bool stopping, bool enabled, bool triggered,
                                  bool retry_ready) noexcept;
// GDI 抓取桌面左上(或配置)ROI，输出 BGRA。失败填 error（中文），不抛异常。
bool capture_bgra(const Roi& roi,std::vector<std::uint8_t>& bgra,int& width,int& height,std::string& error) noexcept;
// WIC 将 BGRA 编码为 JPEG（质量1..100）。失败填 error。
bool encode_jpeg(const std::vector<std::uint8_t>& bgra,int width,int height,int quality,
                 std::vector<std::uint8_t>& jpeg,std::string& error) noexcept;
// 持久 WinHTTP 长连接复用器（HTTP/1.1 Keep-Alive）：仅单线程使用，避免每帧新建/销毁会话与 TCP 握手。
class RadarUploader {
public:
    RadarUploader() noexcept = default;
    ~RadarUploader() noexcept;
    RadarUploader(const RadarUploader&) = delete;
    RadarUploader& operator=(const RadarUploader&) = delete;

    void reset() noexcept;
    bool post_jpeg(const std::string& base_url, const std::string& query,
                   const std::vector<std::uint8_t>& jpeg, int timeout_ms,
                   std::string& reply, std::string& error) noexcept;

private:
    void* session_ = nullptr;
    void* connection_ = nullptr;
    std::string connected_base_;
    int connected_timeout_ms_ = 0;
};
// WinHTTP 二进制 POST 到 {base_url}/radar/frame{query}；query 以 '?' 开头或为空。
// Content-Type: image/jpeg；超时 timeout_ms；只允许 http、不允许重定向、不代理。
// 返回 HTTP 200 且响应体可读为成功；reply 限 4096 字节。失败填 error。
bool post_jpeg(const std::string& base_url,const std::string& query,
               const std::vector<std::uint8_t>& jpeg,int timeout_ms,
               std::string& reply,std::string& error) noexcept;
// 组合：抓帧→measure→black_frame→encode→post；black=true 时返回 false 并给出“雷达抓帧黑屏”错误。
// captured_at_ns 写入 query 的 captured_at_ns 参数。
struct UploadResult { bool ok=false; bool black=false; CaptureStats stats; int jpeg_bytes=0; std::string reply,error; };
UploadResult capture_and_upload(const Roi& roi,const std::string& base_url,const std::string& query,
                                int jpeg_quality,int timeout_ms,std::int64_t captured_at_ns) noexcept;
UploadResult capture_and_upload(RadarUploader& uploader,const Roi& roi,const std::string& base_url,
                                const std::string& query,int jpeg_quality,int timeout_ms,
                                std::int64_t captured_at_ns) noexcept;
}
#endif
