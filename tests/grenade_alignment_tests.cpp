#include "grenade_alignment/grenade_alignment.h"
#include "grenade_alignment/grenade_alignment_internal.h"
#include "movement/timeline.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace {
using namespace std::chrono_literals;
using Clock=grenade_alignment::detail::Clock;
using Json=nlohmann::json;
int failures=0;
void expect(bool value,const std::string& message) {
    if (!value) {++failures;std::cerr<<"[失败] "<<message<<'\n';}
}
cv::Mat texture_size(int width,int height,std::uint64_t seed=1347) {
    cv::Mat result(height,width,CV_8UC3);
    cv::RNG random(seed);random.fill(result,cv::RNG::UNIFORM,0,255);
    cv::GaussianBlur(result,result,{3,3},0.65);
    return result;
}
cv::Mat texture(std::uint64_t seed=1347) {
    return texture_size(320,320,seed);
}
cv::Mat translated(const cv::Mat& value,double x,double y) {
    cv::Mat result;
    const cv::Mat warp=(cv::Mat_<double>(2,3)<<1,0,x,0,1,y);
    cv::warpAffine(value,result,warp,value.size(),cv::INTER_LINEAR,cv::BORDER_REFLECT_101);
    return result;
}
struct Scene {
    Clock::time_point now=Clock::time_point(10s);
    cv::Mat original=texture();
    cv::Mat full_original;
    int source_width=320, source_height=320;
    double roi_x=0, roi_y=0;
    cv::Mat observed;
    double x=0,y=0;
    // 分开表达配置换算与实际鼠标响应，覆盖实机末段的细步进和不可达量化点。
    double response_counts_per_pixel_x=0.4,response_counts_per_pixel_y=0.4;
    double configured_counts_per_pixel_x=0.4,configured_counts_per_pixel_y=0.4;
    float max_counts_per_frame=4.0f;
    std::uint64_t sequence=0;
    bool stale=false,repeated=false,geometry_change=false,receiver_change=false;
    bool no_frame=false,no_response=false,unrelated=false,network=false,source_clock_missing=false;
    bool source_context_enabled=true,clock_sync_configured=true;
    bool focus=true,moved=false,read_motion=false,command_failed=false,clock_warming=false;
    bool emergency=false,local_cancel=false,compressed=false;
    std::atomic_bool canceled{false};
    int moves=0,opened=0,closed=0;
    std::chrono::milliseconds close_delay{0};
    Clock::time_point first_frame_at{};
    int stop_after_frames=0;
    std::vector<MouseMoveCommand> commands;
    std::function<void(FrameTiming&)> transform_timing;
    bool last_clock_trusted=true;
    int untrusted_clock_moves=0;
    bool settle_before_alignment=false,transitioning=false;
    int transition_moves=0;
    std::uint64_t first_move_sequence=0;
    std::function<void(std::uint64_t)> prepare_frame;
    std::chrono::milliseconds move_effect_delay{0};
    std::vector<std::pair<Clock::time_point, MouseMoveCommand>> delayed_moves;
};
class Device final : public IMouseController {
public:
    explicit Device(Scene& scene):scene_(scene) {}
    bool open() noexcept override { return true; }
    MouseMoveReceipt move(const MouseMoveCommand& value) noexcept override {
        ++scene_.moves;scene_.commands.push_back(value);
        if (!scene_.first_move_sequence) scene_.first_move_sequence=scene_.sequence;
        if (scene_.transitioning) ++scene_.transition_moves;
        if (scene_.network&&!scene_.last_clock_trusted) ++scene_.untrusted_clock_moves;
        if (!scene_.no_response && !scene_.command_failed) {
            if (scene_.move_effect_delay > 0ms) {
                scene_.delayed_moves.push_back({scene_.now + scene_.move_effect_delay, value});
            } else {
                scene_.x-=value.dx_counts/scene_.response_counts_per_pixel_x;
                scene_.y-=value.dy_counts/scene_.response_counts_per_pixel_y;
            }
        }
        return {!scene_.command_failed,scene_.now,true,scene_.now,scene_.now,false,{}};
    }
    bool poll_input(InputSnapshot& value) noexcept override {
        value={};value.state_valid=true;value.status=InputMonitorStatus::READY;
        value.virtual_keys[0x57]=scene_.moved;
        value.virtual_keys[0x23]=scene_.emergency;value.virtual_keys[0x25]=scene_.local_cancel;
        return true;
    }
    bool output_owner_exclusive() const noexcept override {return true;}
    bool read_movement_reports(InputReportCursor& cursor,InputReportBatch& batch) noexcept override {
        batch={};batch.subscribed=scene_.read_motion;batch.epoch=1;batch.final_sequence=scene_.sequence;
        if (scene_.read_motion && cursor.sequence<scene_.sequence && scene_.sequence>1) {
            batch.count=1;auto& event=batch.events[0];event.state_valid=true;event.physical_source_verified=true;
            event.motion_semantics=InputMotionSemantics::RELATIVE_COUNTS;event.raw_x=1;
        }
        cursor={1,scene_.sequence};return true;
    }
    void close() noexcept override {}
    MouseStatus status() const noexcept override {return MouseStatus::READY;}
    std::string last_error() const override {return {};}
private:Scene& scene_;
};
class Capture final : public ICapture {
public:
    explicit Capture(Scene& scene):scene_(scene) {}
    bool open() noexcept override {++scene_.opened;return true;}
    CaptureStatus grab(CapturedFrame& frame) noexcept override {
        scene_.now+=30ms;
        if (scene_.no_frame || scene_.now<scene_.first_frame_at ||
            (scene_.stop_after_frames && scene_.sequence>=static_cast<std::uint64_t>(scene_.stop_after_frames)))
            return CaptureStatus::NO_FRAME;
        if (scene_.prepare_frame) scene_.prepare_frame(scene_.sequence+1);
        if (!scene_.delayed_moves.empty()) {
            auto it = scene_.delayed_moves.begin();
            while (it != scene_.delayed_moves.end()) {
                if (it->first <= scene_.now) {
                    scene_.x -= it->second.dx_counts / scene_.response_counts_per_pixel_x;
                    scene_.y -= it->second.dy_counts / scene_.response_counts_per_pixel_y;
                    it = scene_.delayed_moves.erase(it);
                } else {
                    ++it;
                }
            }
        }
        frame={};frame.width=frame.height=320;
        frame.source_width=scene_.source_width;
        frame.source_height=scene_.source_height;
        frame.roi_x=scene_.roi_x;
        frame.roi_y=scene_.roi_y;
        frame.encoded_width=frame.encoded_height=320;
        if (!scene_.full_original.empty()) {
            const cv::Mat warp=(cv::Mat_<double>(2,3)<<1,0,scene_.x-scene_.roi_x,
                0,1,scene_.y-scene_.roi_y);
            cv::warpAffine(scene_.full_original,frame.bgr,warp,{320,320},
                cv::INTER_LINEAR,cv::BORDER_REFLECT_101);
        } else frame.bgr=scene_.unrelated?texture(7788):translated(
            scene_.observed.empty()?scene_.original:scene_.observed,scene_.x,scene_.y);
        if(scene_.compressed) {
            std::vector<unsigned char> bytes;
            cv::imencode(".jpg",frame.bgr,bytes,{cv::IMWRITE_JPEG_QUALITY,90});
            frame.bgr=cv::imdecode(bytes,cv::IMREAD_COLOR);
        }
        // 与场景无关的屏幕准星和底边改变不能产生假匹配或强迫零位移。
        cv::rectangle(frame.bgr,{146,146,28,28},{0,255,255},-1);
        cv::rectangle(frame.bgr,{0,282,320,38},{255,0,0},-1);
        ++scene_.sequence;frame.timing.sequence=scene_.repeated?1:scene_.sequence;
        frame.timing.captured_at=scene_.now-(scene_.stale?500ms:1ms);
        frame.timing.receiver_generation=scene_.receiver_change&&scene_.sequence>1?2:1;
        if (scene_.geometry_change&&scene_.sequence>1) frame.roi_x=1;
        if (scene_.network) {
            frame.timing.source_time_timing_valid=!scene_.source_clock_missing;
            frame.timing.source_clock_status=SourceClockStatus::VALID;
            if (scene_.clock_warming&&scene_.sequence<=3) {
                frame.timing.source_time_timing_valid=false;
                frame.timing.source_clock_status=SourceClockStatus::WARMING;
            }
            frame.timing.source_timestamp_valid=true;
            frame.timing.source_timestamp=static_cast<std::int64_t>(scene_.sequence);
            frame.timing.source_clock_session_id=1;
            frame.timing.source_time_at=scene_.now-5ms;
        }
        if (scene_.transform_timing) scene_.transform_timing(frame.timing);
        const auto& timing=frame.timing;
        scene_.last_clock_trusted=timing.source_time_timing_valid&&
            timing.source_clock_status==SourceClockStatus::VALID&&timing.source_timestamp_valid&&
            timing.source_clock_session_id!=0&&std::isfinite(timing.source_clock_uncertainty_ms)&&
            timing.source_clock_uncertainty_ms>=0&&timing.source_clock_uncertainty_ms<=50;
        return CaptureStatus::FRAME;
    }
    void close() noexcept override {++scene_.closed;scene_.now+=scene_.close_delay;}
    CaptureStatus status() const noexcept override {return CaptureStatus::READY;}
    std::string last_error() const override {return {};}
private:Scene& scene_;
};
grenade_alignment::Reference reference(const Scene& scene) {
    grenade_alignment::Reference result;
    result.aim_image=(scene.full_original.empty()?scene.original:scene.full_original).clone();
    result.standing_image=result.aim_image.clone();
    result.geometry={scene.source_width,scene.source_height,scene.roi_x,scene.roi_y,320,320,1,1};
    result.revision="synthetic-reference";
    return result;
}
AppConfig config(const Scene& scene) {
    AppConfig result;result.capture.backend=scene.network?CaptureBackend::NDI:CaptureBackend::DESKTOP_DUPLICATION;
    if (scene.network && scene.clock_sync_configured) result.capture.ndi_clock_sync_url="udp://127.0.0.1:5011";
    result.mouse.backend=MouseBackend::KMBOX_NET;result.mouse.allow_send_input=true;
    result.keyboard.grenade_assist_enabled=scene.local_cancel;
    result.aim.counts_per_pixel_x=static_cast<float>(scene.configured_counts_per_pixel_x);
    result.aim.counts_per_pixel_y=static_cast<float>(scene.configured_counts_per_pixel_y);
    result.aim.max_counts_per_frame=scene.max_counts_per_frame;result.aim.control_delay_ms=15;
    return result;
}
grenade_alignment::Result run(Scene& scene,bool verify=false,std::function<bool()> permission={}) {
    grenade_alignment::detail::Dependencies dependencies{
        [&](const CaptureConfig&){return std::make_unique<Capture>(scene);},[&]{return scene.now;},
        [&](std::chrono::milliseconds duration){scene.now+=duration;},
        [&]{return source_context::SourceContextSnapshot{true,scene.focus,1,scene.sequence,0,1};},scene.settle_before_alignment};
    if (!permission) permission=[] {return true;};
    return grenade_alignment::detail::run_with_dependencies(reference(scene),config(scene),
        std::make_shared<Device>(scene),scene.canceled,verify,std::move(permission),dependencies);
}
grenade_alignment::ImageProbe probe_scene(Scene& scene) {
    scene.now=std::chrono::steady_clock::now()-100ms;
    Capture capture(scene);
    capture.open();
    grenade_alignment::SharedStream stream;
    stream.grab=[&](CapturedFrame& frame){return capture.grab(frame);};
    return grenade_alignment::probe_image(reference(scene),config(scene),stream);
}
void image_probe_unit() {
    Scene scene;scene.x=20;scene.y=-15;
    const auto probe=probe_scene(scene);
    expect(probe.valid&&std::abs(probe.error.x-scene.x)<=0.5&&
        std::abs(probe.error.y-scene.y)<=0.5,
        "只读图像预匹配必须给出与真实画面一致的X/Y偏移");
    expect(scene.moves==0,"只读图像预匹配不得输出鼠标");
    Scene too_far;too_far.x=150;
    expect(!probe_scene(too_far).valid,"超出局部/宽搜范围的画面不得被预匹配冒充可用");
}
void rotated_view_coarse_match() {
    const auto make_reference=[] {
        // 连续的建筑纹理比逐像素噪声更能在旋转后保留相关峰。
        auto result=texture();
        cv::GaussianBlur(result,result,{7,7},1.1);
        result.convertTo(result,-1,3.0,-255);
        return result;
    };
    const auto rotated=[](const cv::Mat& input, cv::Point2d offset, double angle) {
        auto transform=cv::getRotationMatrix2D({160,160},angle,1.0);
        transform.at<double>(0,2)+=offset.x;
        transform.at<double>(1,2)+=offset.y;
        cv::Mat frame;
        cv::warpAffine(input,frame,transform,{320,320},cv::INTER_LINEAR,cv::BORDER_CONSTANT);
        return frame;
    };
    for (const auto& offset : {cv::Point2d(-51,5),cv::Point2d(71,-37)}) {
        Scene scene;
        scene.original=make_reference();
        // 斜向抬头时局部视野会绕视轴旋转，参考中心的位移仍可独立验证。
        const auto rotation = offset.x < 0 ? -3.2 : 3.3;
        scene.observed=rotated(scene.original,offset,rotation);
        const auto probe=probe_scene(scene);
        expect(probe.valid && cv::norm(probe.error-offset)<1.5 && probe.patch_mode=="rotation_coarse",
            "分散纹理的小角度旋转须恢复参考中心粗偏差，避免误用局部平移："+probe.patch_mode);
        expect(!run(scene,true).aligned && scene.moves==0,"旋转粗定位不能放行投前复核");
        scene.x=offset.x;scene.y=offset.y;
        scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=2;
        scene.prepare_frame=[&](std::uint64_t) {
            scene.observed=rotated(scene.original,{},rotation*scene.x/offset.x);
        };
        const auto result=run(scene);
        expect(result.aligned && scene.moves>0 && std::max(std::abs(scene.x),std::abs(scene.y))<=0.35 &&
            result.evidence.at("match").value("patch_mode",std::string{})!="rotation_coarse",
            "旋转视野须交回局部精对并满足真实残差："+result.error);
    }
    Scene conflict;
    conflict.original=make_reference();
    const auto left=rotated(conflict.original,{-30,20},-3.2);
    const auto right=rotated(conflict.original,{35,-20},3.3);
    conflict.observed=left.clone();
    right.colRange(160,320).copyTo(conflict.observed.colRange(160,320));
    expect(!probe_scene(conflict).valid,"两侧反向旋转不能伪装成共同旋转");
    conflict.observed=translated(conflict.original,-30,20);
    translated(conflict.original,35,-20).colRange(160,320).copyTo(conflict.observed.colRange(160,320));
    expect(!probe_scene(conflict).valid,"两侧各自平移不能伪装成共同旋转");
}
void orthogonal_motion_rejected() {
    Scene scene;
    // 首三帧只在垂直方向收敛。第四帧水平偏差突增，不能让先前的纵向误差掩盖它。
    scene.prepare_frame=[&](std::uint64_t sequence) {
        scene.x=sequence<4 ? 0.3 : 8.6;
        scene.y=sequence<4 ? -6.0+0.5*(sequence-1) : -6.3;
    };
    scene.stop_after_frames=4;
    const auto result=run(scene);
    expect(!result.aligned && scene.moves==3 && scene.sequence==4 &&
        std::all_of(scene.commands.begin(),scene.commands.end(),[](const auto& c){return c.dx_counts==0;}) &&
        result.error.find("对齐误差反向增大")!=std::string::npos,
        "仅纵向修正时，异常横移必须在追加输出前停止："+result.error);
}
void aligned_and_control() {
    for (const auto offset:std::array<cv::Point2d,6>{{{0,0},{24,-17},{-13,29},{1.1,-1.2},{1.5,0.5},{-0.5,1.5}}}) {
        Scene scene;scene.x=offset.x;scene.y=offset.y;
        scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=2.5;
        scene.configured_counts_per_pixel_x=scene.configured_counts_per_pixel_y=2.5;
        const auto result=run(scene);
        expect(result.aligned&&!result.canceled,"局部平移必须通过真实匹配及闭环收敛：起点="+
            std::to_string(offset.x)+","+std::to_string(offset.y)+" 最终="+std::to_string(scene.x)+","+
            std::to_string(scene.y)+" commands="+std::to_string(scene.moves)+" "+result.error);
        expect(std::max(std::abs(scene.x),std::abs(scene.y))<=0.4,
            "成功必须实际接近目标，不能只检查aligned标志");
        expect(scene.opened==1&&scene.closed==1,"采集器须成对关闭");
        for (const auto& command:scene.commands) expect(std::hypot(command.dx_counts,command.dy_counts)<=4,
            "每步输出不得超过现有向量上限");
        expect(result.evidence.value("frames",0)>=3,"对齐结果必须包含多个新鲜帧");
        expect(result.evidence.value("elapsed_ms",9999.0)<=5000,"合成时钟任务不得超过五秒");
    }
    Scene scene;const auto result=run(scene,true);
    expect(result.aligned&&scene.moves==0,"下键复核不得发鼠标命令");
    Scene delayed;delayed.network=true;delayed.close_delay=150ms;
    const auto delayed_result=run(delayed,true);
    expect(delayed_result.aligned&&delayed_result.verified_at==delayed.now-150ms-5ms,
        "验证时间须绑定实际源帧，采集关闭耗时不得刷新其年龄");
    Scene shifted;shifted.x=10;const auto rejected=run(shifted,true);
    expect(!rejected.aligned&&shifted.moves==0,"下键复核偏移应拒绝投掷且不自动对齐");
}
Json precision_control(const cv::Mat& original=texture()) {
    Json evidence=Json::array();
    // 来自Run20/25/29的末端误差；实际原帧未保存，此处以相同残差构造图像输入。
    for (const auto offset:std::array<cv::Point2d,4>{{{-1.3812,0.2678},{-1.4888,-1.1924},
                                                    {-1.0364,-0.6857},{0.8,0}}}) {
        Scene verify;verify.original=original;verify.x=offset.x;verify.y=offset.y;
        const auto before=run(verify,true);
        expect(!before.aligned&&verify.moves==0,"下键不能把一像素以上的剩余偏差当作精确对齐");
        Scene scene;scene.original=original;scene.x=offset.x;scene.y=offset.y;
        scene.response_counts_per_pixel_x=1/0.38;scene.response_counts_per_pixel_y=1/0.55;
        scene.configured_counts_per_pixel_x=0.425;scene.configured_counts_per_pixel_y=0.4;
        const auto result=run(scene);
        expect(result.aligned&&scene.moves>0&&std::max(std::abs(scene.x),std::abs(scene.y))<=0.4,
            "上键须继续消除已记录末段残差："+result.error);
        const auto move_count=scene.moves;
        const auto after=run(scene,true);
        expect(after.aligned&&scene.moves==move_count,"完成细调后下键复核仍为零鼠标输出");
        evidence.push_back({{"initial_x",offset.x},{"initial_y",offset.y},
            {"final_x",scene.x},{"final_y",scene.y},{"moves",move_count},
            {"old_residual_verified",before.aligned},{"alignment",result.evidence},
            {"prethrow",after.evidence}});
    }
    Scene coarse;coarse.original=original;coarse.x=1.1;coarse.y=-1.2;
    const auto unreachable=run(coarse);
    expect(!unreachable.aligned&&coarse.moves>0&&coarse.moves<=48,
        "单count为2.5像素的不可达目标须有界结束，不能虚报精确完成");
    evidence.push_back({{"quantized_unreachable",unreachable.evidence}});
    return evidence;
}
void coupled_subpixel_precision() {
    Scene scene;
    const cv::Mat diagonal=(cv::Mat_<float>(3,3)<<1.f/3,0,0,0,1.f/3,0,0,0,1.f/3);
    cv::filter2D(scene.original,scene.original,-1,diagonal);
    scene.x=-0.4;scene.y=-0.25;
    scene.response_counts_per_pixel_x=1/0.38;scene.response_counts_per_pixel_y=1/0.55;
    scene.configured_counts_per_pixel_x=0.425;scene.configured_counts_per_pixel_y=0.4;
    expect(!run(scene,true).aligned&&scene.moves==0,
        "斜向纹理的相关峰不能低估两轴残差并提前通过");
    const auto aligned=run(scene);
    expect(aligned.aligned&&scene.moves>0&&std::abs(scene.x)<0.1&&std::abs(scene.y)<=0.35,
        "精修须消除可达的水平残差，保持原量化容差："+aligned.error);
    const auto moves=scene.moves;
    expect(run(scene,true).aligned&&scene.moves==moves,"精细对齐后复核不得再发鼠标命令");
}
Json image_coverage(const cv::Mat& original) {
    Json evidence=Json::array();
    for (const bool compressed:{false,true})
        for (const auto offset:std::array<cv::Point2d,7>{{{0,0},{0.8,0},{-1.4,0.3},
                                                     {12,-8},{-12,8},{24,-18},{-24,18}}}) {
            Scene scene;scene.original=original;scene.x=offset.x;scene.y=offset.y;
            scene.compressed=compressed;
            scene.response_counts_per_pixel_x=1/0.38;scene.response_counts_per_pixel_y=1/0.55;
            scene.configured_counts_per_pixel_x=0.425;scene.configured_counts_per_pixel_y=0.4;
            const auto started=Clock::now();
            const auto result=run(scene);
            const auto elapsed=std::chrono::duration<double,std::milli>(Clock::now()-started).count();
            expect(result.aligned&&std::max(std::abs(scene.x),std::abs(scene.y))<=0.4,
                "已采图局部偏移须精确收敛 x="+std::to_string(offset.x)+" y="+std::to_string(offset.y)+
                " compressed="+std::to_string(compressed)+" final="+std::to_string(scene.x)+","+
                std::to_string(scene.y)+" "+result.error);
            const auto moves=scene.moves;
            const auto checked=run(scene,true);
            expect(checked.aligned&&scene.moves==moves,"已采图收敛后应通过零位移复核");
            evidence.push_back({{"initial_x",offset.x},{"initial_y",offset.y},{"compressed",compressed},
                {"final_x",scene.x},{"final_y",scene.y},{"wall_ms",elapsed},
                {"alignment",result.evidence},{"prethrow",checked.evidence}});
        }
    return evidence;
}
Json paired_precision(const cv::Mat& original,const cv::Mat& observed) {
    Scene scene;scene.original=original;scene.observed=observed;
    scene.response_counts_per_pixel_x=1/0.38;scene.response_counts_per_pixel_y=1/0.55;
    scene.configured_counts_per_pixel_x=0.425;scene.configured_counts_per_pixel_y=0.4;
    const auto before=run(scene,true);
    expect(!before.aligned&&scene.moves==0,"T4实际停住画面仍有约0.4像素残差，不能提前通过");
    const auto result=run(scene);
    expect(result.aligned&&scene.moves==1&&scene.commands.front().dx_counts==-1&&
        scene.commands.front().dy_counts==0,"实际停点须继续一格水平细调，不能改变垂直轴："+result.error);
    const auto after=run(scene,true);
    expect(after.aligned&&scene.moves==1,"实际停点细调后须通过零输出复核");
    return {{"before",before.evidence},{"alignment",result.evidence},{"prethrow",after.evidence},
        {"simulated_correction_x",scene.x},{"simulated_correction_y",scene.y}};
}
void image_failures() {
    Scene flat;flat.original.setTo(cv::Scalar::all(100));
    expect(!run(flat).aligned&&flat.moves==0,"低纹理画面不能冒充对齐");
    Scene foreign;foreign.unrelated=true;
    expect(!run(foreign).aligned&&foreign.moves==0,"无共同纹理不得输出");
    Scene ambiguous;
    const auto tile=texture()(cv::Rect(0,0,8,8)).clone();
    cv::repeat(tile,40,40,ambiguous.original);
    expect(!run(ambiguous).aligned&&ambiguous.moves==0,"重复纹理的多个相关峰不得被平滑或亚像素处理掩盖");
    Scene outside;outside.x=100;
    expect(!run(outside).aligned&&outside.moves==0,"大幅超出局部搜索范围应失败");
    Scene stuck;stuck.x=20;stuck.no_response=true;
    const auto result=run(stuck);
    expect(!result.aligned&&stuck.moves>0&&stuck.moves<=48,"没有视角响应不得无限输出");
    Scene failure;failure.x=20;failure.command_failed=true;
    expect(!run(failure).aligned&&failure.moves==1,"设备命令失败不得重试");
}
void wide_reference_vertical() {
    Scene scene;
    scene.full_original=texture_size(960,720,20261214);
    scene.source_width=960;scene.source_height=720;
    scene.roi_x=320;scene.roi_y=200;
    scene.original=scene.full_original(cv::Rect(320,200,320,320)).clone();
    scene.x=0;scene.y=180;
    scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=0.4;
    scene.configured_counts_per_pixel_x=scene.configured_counts_per_pixel_y=0.4;
    const auto result=run(scene);
    expect(result.aligned&&!result.canceled,
        "超出局部范围的纵向偏差必须由全屏参考图匹配接管并收敛："+result.error);
    expect(std::max(std::abs(scene.x),std::abs(scene.y))<=0.4,
        "全屏参考纵向收敛后必须实际到达目标，不能只报告aligned");
    const auto& samples=result.evidence["samples"];
    expect(samples.is_array()&&!samples.empty()&&
        samples.front().value("patch_mode",std::string{})=="wide_reference",
        "首帧必须由全屏参考图宽范围匹配建立纵向偏移");
}
void smooth_large_move() {
    Scene scene;
    scene.x=60;scene.y=0;
    scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=0.4;
    scene.configured_counts_per_pixel_x=scene.configured_counts_per_pixel_y=0.4;
    const auto result=run(scene);
    expect(result.aligned&&!result.canceled,
        "大范围图像移动必须保持原有闭环收敛："+result.error);
    expect(scene.moves>result.evidence.value("commands",0),
        "大范围图像移动必须拆成多片小步，不能每帧一次大跳");
    // 实测人手包络模式（max_counts_per_frame=13.5）：大偏移须在极少闭环步数内完成平滑人手轨迹收敛，且单包不越限。
    {
        Scene fast;
        fast.x=80;fast.y=-40;
        fast.response_counts_per_pixel_x=fast.response_counts_per_pixel_y=0.4;
        fast.configured_counts_per_pixel_x=fast.configured_counts_per_pixel_y=0.4;
        fast.max_counts_per_frame=13.5f;
        const auto fast_result=run(fast);
        expect(fast_result.aligned&&!fast_result.canceled,
            "人手轨迹加速模式必须稳定收敛至精对精度："+fast_result.error);
        expect(fast_result.evidence.value("commands",99)<=6,
            "人手轨迹加速模式 72px 偏移闭环帧数应显著压缩（<=6 帧）");
        for (const auto& cmd:fast.commands)
            expect(std::hypot(cmd.dx_counts,cmd.dy_counts)<=13.0+1e-6,
                "人手轨迹单次微步不得超出 max_counts_per_frame");
    }
}
void sparse_texture_coverage() {
    // 两处地图细节都落在原六块固定取样之间；模拟天空中天线/屋檐等稀疏纹理。
    Scene scene;scene.original.setTo(cv::Scalar::all(90));
    const auto detail=texture(219);
    detail(cv::Rect(0,0,24,24)).copyTo(scene.original(cv::Rect(100,220,24,24)));
    detail(cv::Rect(32,0,24,24)).copyTo(scene.original(cv::Rect(224,232,24,24)));
    scene.x=8.4;scene.y=-6.4;
    scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=2.5;
    scene.configured_counts_per_pixel_x=scene.configured_counts_per_pixel_y=2.5;
    const auto result=run(scene);
    expect(result.aligned&&scene.moves>0&&std::max(std::abs(scene.x),std::abs(scene.y))<=0.4,
        "稀疏有效纹理落在固定取样之间仍须找点收敛："+result.error);
    const auto moves=scene.moves;
    expect(run(scene,true).aligned&&scene.moves==moves,"稀疏纹理完成后复核不产生位移");
    Scene edge;
    for(int y=0;y<320;++y) for(int x=0;x<320;++x)
        edge.original.at<cv::Vec3b>(y,x)=cv::Vec3b::all(x<110?60:180);
    expect(!run(edge).aligned&&edge.moves==0,"只有一条直边不能提供二维对齐证据");
}
Json clock_recovery() {
    Json evidence=Json::array();
    const auto record=[&](const char* name,const Scene& scene,const grenade_alignment::Result& result) {
        evidence.push_back({{"case",name},{"result",result.evidence},{"grabbed_frames",scene.sequence},
            {"untrusted_clock_moves",scene.untrusted_clock_moves}});
    };
    const auto invalidate=[](FrameTiming& timing,SourceClockStatus status=SourceClockStatus::INVALID) {
        timing.source_time_timing_valid=false;timing.source_clock_status=status;
        timing.source_clock_mapping_age_ms=1234.5;timing.source_clock_uncertainty_ms=7.25;
        timing.source_clock_round_trip_ms=3.5;timing.source_clock_sample_count=8;
    };
    Scene initial;initial.network=true;initial.x=8.4;initial.y=-6.4;
    initial.response_counts_per_pixel_x=initial.response_counts_per_pixel_y=2.5;
    initial.configured_counts_per_pixel_x=initial.configured_counts_per_pixel_y=2.5;
    initial.transform_timing=[&](FrameTiming& timing) {if(initial.sequence<=2) invalidate(timing);};
    const auto initial_result=run(initial);
    expect(initial_result.aligned&&initial.moves>0,"首帧源时钟无效时应回退本地时间继续找点并收敛："+initial_result.error);
    record("initial_invalid_fallback",initial,initial_result);

    Scene moving;moving.network=true;moving.x=20;
    moving.response_counts_per_pixel_x=moving.response_counts_per_pixel_y=2.5;
    moving.configured_counts_per_pixel_x=moving.configured_counts_per_pixel_y=2.5;
    moving.transform_timing=[&](FrameTiming& timing) {
        if(moving.sequence>=3&&moving.sequence<=5) invalidate(timing,SourceClockStatus::STALE);
    };
    const auto moving_result=run(moving);
    expect(moving_result.aligned&&moving.moves>0,
        "中途源时钟STALE时回退本地时间，恢复后继续同次找点："+moving_result.error);
    record("midrun_stale_fallback",moving,moving_result);

    Scene stable;stable.network=true;Clock::time_point recovered_at{};
    stable.transform_timing=[&](FrameTiming& timing) {
        if(stable.sequence==3) invalidate(timing);
        if(stable.sequence==4) recovered_at=timing.source_time_at;
    };
    const auto stable_result=run(stable,true);
    expect(stable_result.aligned&&stable.moves==0&&recovered_at!=Clock::time_point{}&&
        stable_result.verified_at-recovered_at>=80ms&&stable.sequence>=7,
        "时间基准切换必须清空稳定累计，恢复源时钟后重新满足三帧与80ms");
    record("stable_window_reset",stable,stable_result);

    Scene no_clock_url;no_clock_url.network=true;no_clock_url.clock_sync_configured=false;
    no_clock_url.source_clock_missing=true;no_clock_url.x=8.4;no_clock_url.y=-6.4;
    no_clock_url.response_counts_per_pixel_x=no_clock_url.response_counts_per_pixel_y=2.5;
    no_clock_url.configured_counts_per_pixel_x=no_clock_url.configured_counts_per_pixel_y=2.5;
    const auto no_clock_result=run(no_clock_url);
    expect(no_clock_result.aligned&&no_clock_url.moves>0,
        "未配置ndi_clock_sync_url时网络采集应自动回退本地captured_at并完成对齐："+no_clock_result.error);
    record("no_clock_url_fallback",no_clock_url,no_clock_result);

    Scene stale_fallback;stale_fallback.network=true;stale_fallback.clock_sync_configured=false;
    stale_fallback.source_clock_missing=true;stale_fallback.stale=true;
    const auto stale_fallback_result=run(stale_fallback);
    expect(!stale_fallback_result.aligned&&stale_fallback.moves==0&&
        stale_fallback_result.error=="道具画面已陈旧，不能用于鼠标输出",
        "回退本地时间后仍必须保留200ms本地帧新鲜度校验");
    record("fallback_stale_rejected",stale_fallback,stale_fallback_result);

    Scene session;session.network=true;
    session.transform_timing=[&](FrameTiming& timing) {
        if(session.sequence==2) {invalidate(timing,SourceClockStatus::WARMING);timing.source_clock_session_id=2;}
    };
    const auto session_result=run(session);
    expect(!session_result.aligned&&session.sequence==2&&session_result.error=="画面源时钟会话已变化",
        "已知非零源会话变化须立即停止，WARMING不能掩盖换代");
    record("session_change_during_warming",session,session_result);

    Scene missing_session;missing_session.network=true;
    missing_session.transform_timing=[&](FrameTiming& timing) {
        if(missing_session.sequence==2) {invalidate(timing);timing.source_clock_session_id=0;}
        if(missing_session.sequence>2) timing.source_clock_session_id=2;
    };
    const auto missing_result=run(missing_session);
    expect(!missing_result.aligned&&missing_session.sequence==3&&missing_result.error=="画面源时钟会话已变化",
        "未知会话0不得覆盖已确认会话，恢复时仍须识别换代");
    record("unknown_session_preserves_baseline",missing_session,missing_result);

    for(const bool future:{false,true}) {
        Scene age;age.network=true;age.x=20;
        int moves_before_frame2=-1;
        age.transform_timing=[&](FrameTiming& timing) {
            if(age.sequence==1) invalidate(timing);
            else {
                moves_before_frame2=age.moves;
                timing.source_time_at=age.now+(future?1ms:-500ms);
            }
        };
        const auto result=run(age);
        expect(!result.aligned&&age.sequence==2&&age.moves==moves_before_frame2&&
            result.error=="道具画面已陈旧，不能用于鼠标输出",
            "时钟状态恢复不能放过未来或陈旧源帧");
        record(future?"recovery_future_frame":"recovery_stale_frame",age,result);
    }
    return evidence;
}
void posture_startup_stability() {
    const auto setup=[](Scene& scene,bool initial_mismatch) {
        scene.settle_before_alignment=true;
        scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=2.5;
        scene.configured_counts_per_pixel_x=scene.configured_counts_per_pixel_y=2.5;
        scene.prepare_frame=[&,initial_mismatch](std::uint64_t sequence) {
            scene.unrelated=initial_mismatch&&sequence<=2;
            scene.transitioning=sequence<12;
            if (sequence<=8) {scene.x=8.4;scene.y=24-static_cast<double>(sequence)*2;}
            else if (sequence==9) {scene.x=8.4;scene.y=6.4;}
        };
    };
    for (const bool initial_mismatch:{true,false}) {
        Scene settling;setup(settling,initial_mismatch);
        const auto result=run(settling);
        expect(result.aligned&&settling.moves>0&&settling.transition_moves==0&&settling.first_move_sequence>=12&&
            std::max(std::abs(settling.x),std::abs(settling.y))<=0.35,
            "蹲姿初始不匹配或持续移动先零输出，稳定后沿原精度完成："+result.error);
    }
    Scene never_stable;never_stable.settle_before_alignment=true;
    never_stable.prepare_frame=[&](std::uint64_t sequence) {
        never_stable.x=8.4;never_stable.y=sequence%2?12:18;never_stable.transitioning=true;
    };
    const auto timeout=run(never_stable);
    expect(!timeout.aligned&&never_stable.moves==0&&timeout.evidence.value("elapsed_ms",0.0)>=5000&&
        timeout.evidence.value("elapsed_ms",9999.0)<5100,
        "蹲姿画面永不稳定时保持零输出并沿原5秒预算结束");
    for (const bool lose_focus:{false,true}) {
        Scene interrupted;setup(interrupted,false);
        const auto prepare=interrupted.prepare_frame;
        interrupted.prepare_frame=[&,prepare](std::uint64_t sequence) {
            prepare(sequence);
            if (sequence==5) {if(lose_focus) interrupted.focus=false;else interrupted.canceled=true;}
        };
        const auto result=run(interrupted);
        expect(!result.aligned&&interrupted.moves==0&&interrupted.sequence<=5&&
            (lose_focus||result.canceled),"蹲姿稳定等待期间失焦或取消仍立即零输出结束");
    }
    Scene clock_reset;clock_reset.settle_before_alignment=true;clock_reset.network=true;
    clock_reset.x=8.4;clock_reset.y=6.4;
    clock_reset.response_counts_per_pixel_x=clock_reset.response_counts_per_pixel_y=2.5;
    clock_reset.configured_counts_per_pixel_x=clock_reset.configured_counts_per_pixel_y=2.5;
    clock_reset.transform_timing=[&](FrameTiming& timing) {
        if(clock_reset.sequence==3) {timing.source_time_timing_valid=false;timing.source_clock_status=SourceClockStatus::INVALID;}
    };
    const auto recovered=run(clock_reset);
    expect(recovered.aligned&&clock_reset.first_move_sequence>=7,
        "蹲姿稳定窗口发生时间基准切换须重算三帧和80ms，不提前输出");
    Scene interrupted_stream;interrupted_stream.settle_before_alignment=true;interrupted_stream.stop_after_frames=1;
    const auto disconnected=run(interrupted_stream);
    expect(!disconnected.aligned&&interrupted_stream.moves==0&&disconnected.evidence.value("elapsed_ms",9999.0)<600,
        "蹲姿稳定等待不能延长原350ms断流预算");
    Scene standing;setup(standing,true);standing.settle_before_alignment=false;
    expect(!run(standing).aligned&&standing.sequence==1&&standing.moves==0,
        "站姿起步不放宽首帧匹配失败行为");
    Scene verify;setup(verify,true);
    expect(!run(verify,true).aligned&&verify.sequence==1&&verify.moves==0,
        "投前只读复核忽略蹲姿起步稳定选项且保留首帧失败行为");
}
void timing_geometry_and_cancellation() {
    Scene cold;cold.network=true;cold.clock_warming=true;cold.first_frame_at=cold.now+2500ms;
    const auto cold_result=run(cold);
    expect(cold_result.aligned&&cold.moves==0,"NDI冷启动首帧晚于两秒后仍可暖机对齐："+cold_result.error);
    Scene interrupted;interrupted.stop_after_frames=1;
    const auto interrupted_result=run(interrupted);
    expect(!interrupted_result.aligned&&interrupted.moves==0&&
        interrupted_result.evidence.value("elapsed_ms",9999.0)<600,
        "已出帧后的断流仍应在原期限内停止");
    Scene stale;stale.stale=true;
    expect(!run(stale).aligned&&stale.moves==0,"陈旧帧不得输出");
    Scene repeated;repeated.repeated=true;
    expect(!run(repeated).aligned&&repeated.moves==0,"重复帧不能累计稳定帧数");
    Scene geometry;geometry.geometry_change=true;
    expect(!run(geometry).aligned&&geometry.moves==0,"几何变化必须终止");
    Scene receiver;receiver.receiver_change=true;
    expect(!run(receiver).aligned,"采集器换代必须终止");
    Scene network;network.network=true;
    expect(run(network).aligned,"可信网络源时钟可用于复核");
    Scene warming;warming.network=true;warming.clock_warming=true;
    expect(run(warming).aligned&&warming.moves==0,"新NDI采集器可有界等待三次时钟交换且不提前输出");
    Scene clock;clock.network=true;clock.source_clock_missing=true;
    expect(run(clock).aligned,"缺失网络源时间时自动回退本机接收时间完成复核");
    Scene no_focus_bridge;no_focus_bridge.source_context_enabled=false;no_focus_bridge.focus=true;
    expect(run(no_focus_bridge).aligned,"默认视作已聚焦并允许对齐");
    Scene no_frame;no_frame.no_frame=true;
    expect(!run(no_frame).aligned&&no_frame.moves==0,"断流应有界结束");
    Scene canceled;canceled.canceled=true;
    expect(run(canceled).canceled&&canceled.moves==0,"显式取消不得输出");
    Scene emergency;emergency.emergency=true;
    const auto emergency_result=run(emergency);
    expect(emergency_result.canceled&&emergency_result.emergency_stop&&emergency.moves==0&&
        emergency_result.evidence.value("emergency_stop",false),"End须返回全局急停标志且零输出");
    Scene local_cancel;local_cancel.local_cancel=true;
    const auto local_result=run(local_cancel);
    expect(local_result.canceled&&!local_result.emergency_stop&&local_cancel.moves==0&&
        !local_result.evidence.value("emergency_stop",true),"方向左只取消本次操作，不冒充全局急停");
    Scene revoked;revoked.x=20;
    expect(run(revoked,false,[]{return false;}).canceled&&revoked.moves==0,"已撤回许可不得输出");
    Scene focus;focus.focus=false;
    expect(!run(focus).aligned&&focus.moves==0,"失焦不得输出");
    Scene moved;moved.moved=true;
    expect(run(moved).canceled&&moved.moves==0,"手动WASD必须取消");
    Scene physical;physical.read_motion=true;
    expect(run(physical).canceled&&physical.moves==0,"可信物理鼠标流必须取消");
}
void delayed_network_response_no_pingpong() {
    // 复现 R23 Mirage T2 VIP 烟（M1 debug-5/8、M2 debug-3）：
    // NDI 闭环响应延迟(50ms)大于 aim.control_delay_ms(15ms) 时，
    // 在途指令落定前不得补发第二条重复 count，避免 -0.40 <-> +0.67 乒乓死循环。
    Scene near_edge;
    near_edge.network = true;
    near_edge.clock_sync_configured = false;
    near_edge.source_context_enabled = false;
    near_edge.source_clock_missing = true;
    near_edge.move_effect_delay = 50ms;
    near_edge.response_counts_per_pixel_x = 1.0 / 0.43;
    near_edge.response_counts_per_pixel_y = 1.0 / 0.52;
    near_edge.configured_counts_per_pixel_x = 0.425;
    near_edge.configured_counts_per_pixel_y = 0.4;
    near_edge.x = -0.073;
    near_edge.y = -0.400;
    const auto near_result = run(near_edge);
    expect(near_result.aligned && near_edge.moves == 1 && std::abs(near_edge.y) <= 0.25,
           "NDI 50ms 异步响应下从 -0.40px 细调必须单步落至最优格点而不得双发乒乓：" + near_result.error +
           " moves=" + std::to_string(near_edge.moves) + " final_y=" + std::to_string(near_edge.y));
    const auto near_verify = run(near_edge, true);
    expect(near_verify.aligned && near_edge.moves == 1,
           "单步落至最优格点后下键投前复核必须零输出稳定通过：" + near_verify.error);

    // 复现大偏移收敛（M1 debug-3）：50ms 异步延迟下末段同样不双发踢到 -0.35px 悬崖边。
    Scene full_run;
    full_run.network = true;
    full_run.clock_sync_configured = false;
    full_run.source_context_enabled = false;
    full_run.source_clock_missing = true;
    full_run.move_effect_delay = 50ms;
    full_run.response_counts_per_pixel_x = 1.0 / 0.43;
    full_run.response_counts_per_pixel_y = 1.0 / 0.52;
    full_run.configured_counts_per_pixel_x = 0.425;
    full_run.configured_counts_per_pixel_y = 0.4;
    full_run.x = 10.405;
    full_run.y = 2.233;
    const auto full_result = run(full_run);
    expect(full_result.aligned && std::max(std::abs(full_run.x), std::abs(full_run.y)) <= 0.35,
           "NDI 50ms 异步响应下大偏移对齐必须无过冲收敛：" + full_result.error +
           " final=" + std::to_string(full_run.x) + "," + std::to_string(full_run.y));
    const int full_moves = full_run.moves;
    const auto full_verify = run(full_run, true);
    expect(full_verify.aligned && full_run.moves == full_moves,
           "大偏移收敛后下键复核必须零输出稳定通过：" + full_verify.error);

    // 第 24 轮悬崖带单步试探（M2 debug-25/27）：起始位于 -0.349px（(0.28, 0.35] 悬崖带）时，
    // 主动对齐应尝试一次 1-count 步进落至 +0.171px 舒适区，避免 0.05px 噪声导致投前复核越线失败。
    Scene cliff_escape;
    cliff_escape.network = true;
    cliff_escape.clock_sync_configured = false;
    cliff_escape.source_context_enabled = false;
    cliff_escape.source_clock_missing = true;
    cliff_escape.move_effect_delay = 50ms;
    cliff_escape.response_counts_per_pixel_x = 1.0 / 0.43;
    cliff_escape.response_counts_per_pixel_y = 1.0 / 0.52;
    cliff_escape.configured_counts_per_pixel_x = 0.425;
    cliff_escape.configured_counts_per_pixel_y = 0.4;
    cliff_escape.x = -0.09;
    cliff_escape.y = -0.345;
    const auto cliff_res = run(cliff_escape);
    expect(cliff_res.aligned && cliff_escape.moves == 1 && std::abs(cliff_escape.y) <= 0.25,
           "位于(0.28,0.35]悬崖带时主动对齐必须单步试探落入更稳格点：" + cliff_res.error +
           " moves=" + std::to_string(cliff_escape.moves) + " final_y=" + std::to_string(cliff_escape.y));

    // 高敏对照（1 count = 0.66px）：从 -0.31px 单步试探至 +0.35px 附近后，无论接受或回退至 -0.31px
    // 都必须在 <= 2 步内稳态收敛，不得陷入乒乓。
    Scene high_sens;
    high_sens.network = true;
    high_sens.clock_sync_configured = false;
    high_sens.source_context_enabled = false;
    high_sens.source_clock_missing = true;
    high_sens.move_effect_delay = 50ms;
    high_sens.response_counts_per_pixel_x = 1.0 / 0.66;
    high_sens.response_counts_per_pixel_y = 1.0 / 0.66;
    high_sens.configured_counts_per_pixel_x = 0.425;
    high_sens.configured_counts_per_pixel_y = 0.4;
    high_sens.x = 0.0;
    high_sens.y = -0.31;
    const auto high_res = run(high_sens);
    expect(high_res.aligned && high_sens.moves >= 1 && high_sens.moves <= 2 && std::abs(high_sens.y) <= 0.355,
           "高敏悬崖试探后必须在<=2步内收敛而不得乒乓：" + high_res.error +
           " moves=" + std::to_string(high_sens.moves) + " final_y=" + std::to_string(high_sens.y));

    // 保留无响应有界停止契约。
    Scene net_stuck;
    net_stuck.network = true;
    net_stuck.clock_sync_configured = false;
    net_stuck.source_context_enabled = false;
    net_stuck.source_clock_missing = true;
    net_stuck.x = 20.0;
    net_stuck.no_response = true;
    const auto stuck_res = run(net_stuck);
    expect(!stuck_res.aligned && net_stuck.moves > 0 && net_stuck.moves <= 48,
           "网络在途等待门不得破坏无响应有界停止契约");
}
cv::Mat cloud_layer(std::uint64_t seed) {
    // 独立云层：大尺度柔和亮度起伏，不含建筑级高频边缘。
    cv::Mat coarse(8,8,CV_8U);
    cv::RNG random(seed);
    random.fill(coarse,cv::RNG::UNIFORM,70,240);
    cv::Mat gray;
    cv::resize(coarse,gray,{320,320},0,0,cv::INTER_CUBIC);
    cv::GaussianBlur(gray,gray,{31,31},0);
    cv::Mat color;
    cv::cvtColor(gray,color,cv::COLOR_GRAY2BGR);
    return color;
}
cv::Mat building_layer(std::uint64_t seed) {
    // 两块建筑纹理落在两个不同象限；用高对比矩形/砖缝模拟屋檐和墙角，
    // 比纯噪声更接近真实硬边缘，云层覆盖后仍保留唯一相关峰。
    cv::Mat result(320,320,CV_8UC3,cv::Scalar::all(70));
    cv::RNG random(seed);
    for (const auto& region : {cv::Rect(24,160,104,80),cv::Rect(192,24,104,80)}) {
        cv::rectangle(result,region,cv::Scalar::all(130),-1);
        for (int index=0;index<28;++index) {
            const int width=random.uniform(6,26),height=random.uniform(6,26);
            const int x=region.x+random.uniform(0,region.width-width);
            const int y=region.y+random.uniform(0,region.height-height);
            const int value=random.uniform(0,2)?random.uniform(10,70):random.uniform(180,250);
            cv::rectangle(result,{x,y,width,height},cv::Scalar::all(value),-1);
        }
    }
    return result;
}
cv::Mat building_with_clouds(const cv::Mat& building,const cv::Mat& clouds) {
    // 线性混合避免加法饱和：饱和裁剪会在纯云区制造假硬边缘，偏离真实现场。
    cv::Mat result;
    cv::addWeighted(building,0.78,clouds,0.22,0,result);
    return result;
}
void synthetic_cloud_consensus() {
    const std::array<cv::Point2d,20> offsets{{
        {0,0},{6,-4},{10,7},{-8,5},{14,-11},{-16,9},{20,12},{-20,-14},{12,18},{-12,-18},
        {3.4,-2.6},{-5.2,7.1},{18.3,-9.4},{-18.1,13.7},{8.8,8.8},{-8.8,-8.8},{0.8,-0.4},
        {22,-6},{-22,6},{9,-15}}};
    int passed=0;
    for (std::size_t index=0;index<offsets.size();++index) {
        Scene scene;
        const auto building=building_layer(5000+index);
        // 云层在两帧间整体平移，且平移量与建筑位移不同：旧版中位数会被云块拖偏，
        // 新版高频选块只保留建筑块。云层平移比独立随机云更接近真实飘云。
        const auto cloud=cloud_layer(9000+index);
        const double cloud_x=11.0+static_cast<double>(index%5),cloud_y=-8.0-static_cast<double>(index%7);
        scene.original=building_with_clouds(building,cloud);
        scene.observed=building_with_clouds(building,translated(cloud,cloud_x,cloud_y));
        scene.x=offsets[index].x;scene.y=offsets[index].y;
        scene.response_counts_per_pixel_x=scene.response_counts_per_pixel_y=2.5;
        scene.configured_counts_per_pixel_x=scene.configured_counts_per_pixel_y=2.5;
        const auto result=run(scene);
        const auto match=result.evidence.contains("match")?result.evidence["match"]:Json::object();
        const auto mode=match.value("patch_mode",std::string{});
        const auto inliers=match.value("inlier_count",0);
        const auto candidates=match.value("candidate_count",0);
        const auto selected=match.value("selected_count",0);
        const auto patches=match.value("patch_count",0);
        const auto hf=match.value("hf_mean",0.0);
        const bool ok=result.aligned&&std::max(std::abs(scene.x),std::abs(scene.y))<=0.4&&
            mode=="hf_consensus"&&inliers>=2;
        expect(ok,"合成建筑+独立云层必须按建筑位移对齐：起点="+std::to_string(offsets[index].x)+","+
            std::to_string(offsets[index].y)+" 最终="+std::to_string(scene.x)+","+std::to_string(scene.y)+
            " mode="+mode+" candidates="+std::to_string(candidates)+" selected="+std::to_string(selected)+
            " patches="+std::to_string(patches)+" inliers="+std::to_string(inliers)+" hf="+std::to_string(hf)+
            " "+result.error);
        if (ok) ++passed;
    }
    expect(passed==20,"云彩合成样本必须 20/20 通过，实际="+std::to_string(passed));
}
void pure_sky_rejected() {
    Scene scene;
    const auto cloud=cloud_layer(1234);
    scene.original=cloud;
    scene.observed=translated(cloud,26,-19);
    const auto result=run(scene);
    const auto match=result.evidence.contains("match")?result.evidence["match"]:Json::object();
    expect(!result.aligned&&scene.moves==0&&result.error=="画面缺少稳定硬边缘，请手动靠近参考瞄点"&&
        match.value("patch_mode",std::string{})=="pure_sky",
        "纯天空/纯云彩画面必须明确失败且零鼠标输出："+result.error+
        " mode="+match.value("patch_mode",std::string{})+
        " hf="+std::to_string(match.value("hf_mean",0.0))+
        " candidates="+std::to_string(match.value("candidate_count",0))+
        " selected="+std::to_string(match.value("selected_count",0)));
}
std::string digest(const std::vector<unsigned char>& bytes) {
    BCRYPT_ALG_HANDLE handle=nullptr;BCryptOpenAlgorithmProvider(&handle,BCRYPT_SHA256_ALGORITHM,nullptr,0);
    std::array<unsigned char,32> value{};
    BCryptHash(handle,nullptr,0,const_cast<PUCHAR>(bytes.data()),static_cast<ULONG>(bytes.size()),value.data(),32);
    BCryptCloseAlgorithmProvider(handle,0);
    std::ostringstream out;out<<std::hex<<std::setfill('0');
    for (auto byte:value) out<<std::setw(2)<<static_cast<unsigned>(byte);
    return out.str();
}
void save(const std::filesystem::path& path,const std::string& text) {
    std::ofstream out(path,std::ios::binary);out<<text;
}
void reference_resources(const std::filesystem::path& root) {
    const auto plans=root/"plans", directory=root/"references"/"sample";
    std::filesystem::create_directories(plans);std::filesystem::create_directories(directory);
    movement::timeline::Plan plan;plan.name="已验证烟雾";plan.map="de_mirage";
    movement::timeline::Action action;action.kind=movement::timeline::ActionKind::BUTTON;
    plan.actions.push_back(action);
    const auto expected=movement::timeline::plan_json(plan);
    save(plans/"sample.json",expected.dump());
    std::vector<unsigned char> image;cv::imencode(".png",texture(),image);
    for (const auto name:{"standing.png","aim.png"}) {
        std::ofstream output(directory/name,std::ios::binary);
        output.write(reinterpret_cast<const char*>(image.data()),image.size());
    }
    Json manifest={{"schema_version",1},{"plan",expected},{"manual_throw_verified",true},
        {"standing_image","standing.png"},{"aim_image","aim.png"},
        {"geometry",{{"source_width",320},{"source_height",320},{"roi_width",320},{"roi_height",320},
            {"roi_x",0},{"roi_y",0},{"scale_x",1},{"scale_y",1}}},
        {"image_sha256",{{"standing_image",digest(image)},{"aim_image",digest(image)}}}};
    save(directory/"reference.json",manifest.dump());
    const auto loaded=grenade_alignment::load_reference(plans/"sample.json",expected);
    expect(loaded.revision.size()==64&&loaded.target.x==160&&loaded.aim_image.cols==320,
        "真实资源加载须规范化方案并计算原图摘要");
    {
        auto legacy = expected; legacy["name"] = "Mirage T1 VIP烟";
        auto legacy_manifest = manifest;
        legacy_manifest["plan"] = legacy; legacy_manifest["aim_plan"] = legacy;
        save(directory/"reference.json",legacy_manifest.dump());
        save(plans/"sample.json",legacy.dump());
        const auto prior = grenade_alignment::load_reference(plans/"sample.json",legacy);
        auto explicit_t = legacy; explicit_t["team"] = "T";
        save(plans/"sample.json",explicit_t.dump());
        bool same_team_loaded = false;
        try {
            const auto saved = grenade_alignment::load_reference(plans/"sample.json",explicit_t);
            same_team_loaded = saved.plan.value("team",std::string{}) == "T" && saved.revision == prior.revision &&
                cv::norm(saved.aim_image,prior.aim_image,cv::NORM_INF) == 0 &&
                cv::norm(saved.standing_image,prior.standing_image,cv::NORM_INF) == 0;
        } catch (const std::exception&) {}
        expect(same_team_loaded,"旧T1参考及瞄点绑定在保存显式同阵营后仍可加载且原图摘要保持");
        {
            auto with_tactics = explicit_t;
            with_tactics["tactics"] = "封死VIP后配合过点烟抢中路，常见转打A区。";
            save(plans/"sample.json",with_tactics.dump());
            bool tactics_loaded = false;
            try {
                const auto saved = grenade_alignment::load_reference(plans/"sample.json",with_tactics);
                tactics_loaded = saved.revision == prior.revision && !saved.plan.contains("tactics") &&
                    cv::norm(saved.aim_image,prior.aim_image,cv::NORM_INF) == 0;
            } catch (const std::exception&) {}
            expect(tactics_loaded,"补充或修改纯展示后续打法不使既有已采瞄点图失效");
        }
        {
            auto with_metadata = explicit_t;
            with_metadata["name_zh"] = "测试烟中文名";
            with_metadata["sybz"] = 1;
            with_metadata["standing_image_file"] = "images/standing/mirage/sample.webp";
            with_metadata["usage_count_3m"] = 12;
            with_metadata["usage_rate_3m"] = 2.5;
            save(plans/"sample.json",with_metadata.dump());
            bool metadata_loaded = false;
            try {
                const auto saved = grenade_alignment::load_reference(plans/"sample.json",with_metadata);
                metadata_loaded = saved.revision == prior.revision &&
                    !saved.plan.contains("name_zh") && !saved.plan.contains("sybz") &&
                    cv::norm(saved.aim_image,prior.aim_image,cv::NORM_INF) == 0;
            } catch (const std::exception&) {}
            expect(metadata_loaded,"by-map来源元数据不使既有已采瞄点图失效且不进入规范化方案");
        }
        const auto reject_saved = [&](const Json& saved, const char* message) {
            save(plans/"sample.json",saved.dump());
            bool rejected = false;
            try { grenade_alignment::load_reference(plans/"sample.json",saved); }
            catch (const std::exception&) { rejected = true; }
            expect(rejected,message);
        };
        auto changed = explicit_t; changed["team"] = "CT";
        reject_saved(changed,"显式改为CT不能沿用旧T1参考");
        changed = explicit_t; changed["map"] = "de_nuke";
        reject_saved(changed,"阵营语义规范化不能放宽地图绑定");
        changed = explicit_t; changed["actions"][0]["duration_ms"] = 123;
        reject_saved(changed,"阵营语义规范化不能放宽动作绑定");
        save(plans/"sample.json",explicit_t.dump());
        legacy_manifest["aim_plan"]["team"] = "CT";
        save(directory/"reference.json",legacy_manifest.dump());
        bool aim_rejected = false;
        try { grenade_alignment::load_reference(plans/"sample.json",explicit_t); }
        catch (const std::exception&) { aim_rejected = true; }
        expect(aim_rejected,"当前参考同为T时仍拒绝原瞄点的显式CT阵营");
        save(plans/"sample.json",expected.dump());
        save(directory/"reference.json",manifest.dump());
    }
    const auto rejects=[&](const std::string& message) {
        bool rejected=false;try {grenade_alignment::load_reference(plans/"sample.json",expected);}
        catch (const std::exception&) {rejected=true;}expect(rejected,message);
    };
    std::vector<unsigned char> shared_standing;
    cv::imencode(".png",cv::Mat(360,640,CV_8UC3,cv::Scalar(30,60,90)),shared_standing);
    {
        std::ofstream output(directory/"standing.png",std::ios::binary);
        output.write(reinterpret_cast<const char*>(shared_standing.data()),shared_standing.size());
    }
    manifest["image_sha256"]["standing_image"]=digest(shared_standing);
    manifest["standing_marker"]={{"x",0.25},{"y",0.5},{"label","T1"}};
    save(directory/"reference.json",manifest.dump());
    const auto shared_loaded=grenade_alignment::load_reference(plans/"sample.json",expected);
    expect(shared_loaded.standing_image.size()==cv::Size(640,360)&&shared_loaded.aim_image.size()==cv::Size(320,320),
        "共用站位图可独立分辨率，瞄点图仍绑定采集几何");
    auto single = manifest;
    single.erase("standing_image"); single.erase("standing_marker"); single["image_sha256"].erase("standing_image");
    single["capture_complete"] = false;
    save(directory/"reference.json",single.dump());
    const auto aim_only = grenade_alignment::load_reference(plans/"sample.json",expected);
    expect(aim_only.standing_image.empty() && aim_only.aim_image.cols == 320,
        "F10独立首采不要求站位图，残留未声明PNG不能被拼入");
    single = manifest;
    single.erase("aim_image"); single.erase("geometry"); single["image_sha256"].erase("aim_image");
    single["capture_complete"] = false; single["manual_throw_verified"] = false;
    save(directory/"reference.json",single.dump());
    const auto standing_only = grenade_alignment::load_reference(plans/"sample.json",expected,true);
    expect(standing_only.standing_image.cols == 640 && standing_only.aim_image.empty(),
        "F9独立首采可用于参考展示，不伪造瞄点和试投确认");
    rejects("站位图不能被当作瞄点执行自动找点");
    single["image_sha256"]["standing_image"] = std::string(64,'0');
    save(directory/"reference.json",single.dump());
    bool partial_rejected = false;
    try { grenade_alignment::load_reference(plans/"sample.json",expected,true); }
    catch (const std::exception&) { partial_rejected = true; }
    expect(partial_rejected,"独立站位展示同样核对原图摘要");
    single = manifest; single["aim_plan"] = expected;
    single["aim_plan"]["name"] = "旧瞄点所属方案";
    save(directory/"reference.json",single.dump());
    const auto prior_aim = grenade_alignment::load_reference(plans/"sample.json",expected,true);
    expect(!prior_aim.aim_image.empty() && !prior_aim.standing_image.empty(),
        "F9保留旧方案瞄点图仍可展示两张原图");
    rejects("F9不能把保留的旧瞄点重新绑定为当前方案");
    single["aim_plan"] = expected; save(directory/"reference.json",single.dump());
    expect(!grenade_alignment::load_reference(plans/"sample.json",expected).aim_image.empty(),
        "F10更新瞄点与所属方案后恢复用于找点");
    auto changed=manifest;changed["standing_marker"]["x"]=-0.01;save(directory/"reference.json",changed.dump());
    rejects("站位标记越界必须拒绝");
    changed=manifest;changed["standing_marker"]["x"]=true;save(directory/"reference.json",changed.dump());
    rejects("站位标记不能把布尔值当坐标");
    changed=manifest;changed["standing_marker"]["label"]="T1\n";save(directory/"reference.json",changed.dump());
    rejects("站位标记名称不能包含控制字符");
    {
        std::ofstream output(directory/"aim.png",std::ios::binary);
        output.write(reinterpret_cast<const char*>(shared_standing.data()),shared_standing.size());
    }
    changed=manifest;changed["image_sha256"]["aim_image"]=digest(shared_standing);
    save(directory/"reference.json",changed.dump());
    rejects("允许站位图尺寸独立不能放宽瞄点图几何约束");
    {
        std::ofstream output(directory/"aim.png",std::ios::binary);
        output.write(reinterpret_cast<const char*>(image.data()),image.size());
    }
    changed=manifest;changed["manual_throw_verified"]=false;save(directory/"reference.json",changed.dump());
    rejects("未人工通过的资源不得加载");
    changed=manifest;changed["plan"]["name"]="另一方案";save(directory/"reference.json",changed.dump());
    rejects("参考资源不能绑定到不同方案");
    changed=manifest;changed["image_sha256"]["aim_image"]=std::string(64,'0');save(directory/"reference.json",changed.dump());
    rejects("图像字节变化必须拒绝");
    changed=manifest;changed["aim_image"]="../aim.png";save(directory/"reference.json",changed.dump());
    rejects("参考资源不得逃出固定目录");
    changed=manifest;changed["geometry"]["scale_x"]=2;save(directory/"reference.json",changed.dump());
    rejects("资源几何越界必须拒绝");
    save(directory/"reference.json",manifest.dump());
    auto disk=expected;disk["actions"][0]["duration_ms"]=123;save(plans/"sample.json",disk.dump());
    rejects("磁盘方案变化不能沿用旧资源");
}
void human_envelope_profile_loading(const std::filesystem::path& root) {
    using grenade_alignment::detail::kDefaultHumanVelocityEnvelope;
    using grenade_alignment::detail::parse_human_velocity_envelope;
    using grenade_alignment::detail::load_human_velocity_envelope;
    using grenade_alignment::detail::human_envelope_cdf;

    // 1) Schema 2 优先读取 grenade_alignment.velocity_envelope_10bins
    const Json s2 = {
        {"schema", 2},
        {"grenade_alignment", {{"velocity_envelope_10bins", {0.1, 0.2, 0.3, 0.5, 0.8, 0.8, 0.5, 0.3, 0.2, 0.1}}}},
        {"metrics", {{"normalized_velocity_envelope_10bins", {0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5, 0.5}}}}
    };
    const auto env_s2 = parse_human_velocity_envelope(s2);
    expect(std::abs(env_s2[0] - 0.1) < 1e-6 && std::abs(env_s2[4] - 0.8) < 1e-6,
           "Schema 2 必须优先加载 grenade_alignment.velocity_envelope_10bins");

    // 2) Schema 1 向后兼容读取 metrics.normalized_velocity_envelope_10bins
    const Json s1 = {
        {"schema", 1},
        {"metrics", {{"normalized_velocity_envelope_10bins", {0.2, 0.3, 0.4, 0.5, 0.6, 0.5, 0.4, 0.3, 0.2, 0.1}}}}
    };
    const auto env_s1 = parse_human_velocity_envelope(s1);
    expect(std::abs(env_s1[4] - 0.6) < 1e-6,
           "Schema 1 必须向后兼容读取 metrics.normalized_velocity_envelope_10bins");

    // 3) 非法长度/负值/缺失文件必须安全回退默认包络
    const Json bad_len = {{"grenade_alignment", {{"velocity_envelope_10bins", {0.2, 0.3}}}}};
    const Json bad_neg = {{"grenade_alignment", {{"velocity_envelope_10bins", {0.2, -0.1, 0.4, 0.5, 0.6, 0.5, 0.4, 0.3, 0.2, 0.1}}}}};
    expect(parse_human_velocity_envelope(bad_len) == kDefaultHumanVelocityEnvelope &&
               parse_human_velocity_envelope(bad_neg) == kDefaultHumanVelocityEnvelope &&
               load_human_velocity_envelope(root / "nonexistent-profile.json") == kDefaultHumanVelocityEnvelope,
           "非法或缺失的人手包络配置必须安全回退默认曲线");

    // 4) 落盘文件加载与单调 CDF 验证
    const auto prof_path = root / "human-profile-test.json";
    save(prof_path, s2.dump());
    const auto loaded = load_human_velocity_envelope(prof_path);
    expect(loaded == env_s2 &&
               human_envelope_cdf(0.0, loaded) == 0.0 &&
               human_envelope_cdf(1.0, loaded) == 1.0 &&
               human_envelope_cdf(0.3, loaded) < human_envelope_cdf(0.5, loaded) &&
               human_envelope_cdf(0.5, loaded) < human_envelope_cdf(0.7, loaded),
           "磁盘加载的人手包络必须严格单调归一化到 [0, 1]");
}
}

int main(int argc,char** argv) {
    try {
        if (argc==7&&std::string(argv[1])=="--reference-image"&&
            std::string(argv[3])=="--observed-image"&&std::string(argv[5])=="--report") {
            const auto roi=[](const char* path) {
                const auto image=cv::imread(path);
                if(image.size()==cv::Size(320,320)) return image;
                if(image.size()==cv::Size(2560,1440)) return image(cv::Rect(1120,560,320,320)).clone();
                throw std::runtime_error("实际停点回放要求320 ROI或2560×1440原图");
            };
            save(argv[6],paired_precision(roi(argv[2]),roi(argv[4])).dump(2));
            return failures?1:0;
        }
        if (argc==5&&std::string(argv[1])=="--precision-image"&&std::string(argv[3])=="--report") {
            const auto image=cv::imread(argv[2]);
            if (image.cols!=2560||image.rows!=1440) throw std::runtime_error("实图精度回放要求本次2560×1440原图");
            const auto report=precision_control(image(cv::Rect(1120,560,320,320)).clone());
            save(argv[4],report.dump(2));
            return failures?1:0;
        }
        if (argc==5&&std::string(argv[1])=="--coverage-image"&&std::string(argv[3])=="--report") {
            const auto image=cv::imread(argv[2]);
            if (image.cols!=2560||image.rows!=1440) throw std::runtime_error("实图覆盖回放要求本次2560×1440原图");
            save(argv[4],image_coverage(image(cv::Rect(1120,560,320,320)).clone()).dump(2));
            return failures?1:0;
        }
        aligned_and_control();precision_control();coupled_subpixel_precision();image_failures();image_probe_unit();wide_reference_vertical();smooth_large_move();sparse_texture_coverage();timing_geometry_and_cancellation();posture_startup_stability();delayed_network_response_no_pingpong();
        synthetic_cloud_consensus();pure_sky_rejected();rotated_view_coarse_match();orthogonal_motion_rejected();
        const auto clock_evidence=clock_recovery();
        const auto root=argc==2?std::filesystem::path(argv[1]):
            argc==3&&std::string(argv[1])=="--output-root"?std::filesystem::path(argv[2]):
            (std::filesystem::temp_directory_path() / "xen-grenade-alignment-tests");
        reference_resources(root);
        human_envelope_profile_loading(root);
        save(root/"clock-recovery.json",clock_evidence.dump(2));
    } catch (const std::exception& error) {++failures;std::cerr<<"[异常] "<<error.what()<<'\n';}
    if (!failures) std::cout<<"grenade alignment tests passed\n";
    return failures?1:0;
}
