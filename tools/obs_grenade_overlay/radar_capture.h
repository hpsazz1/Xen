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
// GDI 抓取桌面左上(或配置)ROI，输出 BGRA。失败填 error（中文），不抛异常。
bool capture_bgra(const Roi& roi,std::vector<std::uint8_t>& bgra,int& width,int& height,std::string& error) noexcept;
// WIC 将 BGRA 编码为 JPEG（质量1..100）。失败填 error。
bool encode_jpeg(const std::vector<std::uint8_t>& bgra,int width,int height,int quality,
                 std::vector<std::uint8_t>& jpeg,std::string& error) noexcept;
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
}
#endif
