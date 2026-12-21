// SPDX-License-Identifier: GPL-2.0-or-later
#include "model.h"
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>

int main() {
    using xen_obs::Json;
    xen_obs::Model model;
    int failures = 0;
    const auto check = [&](bool value, const char* reason) {
        if (!value) { std::cerr << reason << '\n'; ++failures; }
    };
    {
        const auto paint=xen_obs::sync_paint_packet("SYNC-obs-1-2-3","obs-1-2",
            9007199254740993LL,9007199254741093LL,1793260800000000000LL);
        check(paint["stage"]=="paint" && paint["duration_ms"]==2000 &&
            paint["source_paint_begin_steady_ns"]=="9007199254740993",
            "同步绘制保留超过JSON浮点精度的原始纳秒，固定两秒且不是视频PTS");
        auto sent=paint;
        sent["source_send_steady_ns"]="9007199254741193";
        sent["source_send_system_unix_ns"]="1793260800000000200";
        Json reply{{"state","queued"},{"marker_id","SYNC-obs-1-2-3"},
            {"aux_received_steady_ns","9007199254741243"},{"aux_replied_steady_ns","9007199254741293"}};
        check(xen_obs::sync_reply_accepted(reply,"SYNC-obs-1-2-3"),"匹配排队回执可补充四时戳");
        const auto receipt=xen_obs::sync_receipt_packet(sent,reply,9007199254741393LL);
        check(receipt["stage"]=="receipt" && receipt["source_reply_received_steady_ns"]=="9007199254741393" &&
            receipt["source_paint_begin_steady_ns"]==paint["source_paint_begin_steady_ns"] &&
            receipt["aux_replied_steady_ns"]==reply["aux_replied_steady_ns"],
            "回执包保留原绘制与发送时戳，新增匹配的辅助机时戳和源机接收时戳");
        check(!xen_obs::sync_reply_accepted(reply,"另一个标记"),"不接受错配标记的回执");
        auto corrupt=reply; corrupt["aux_replied_steady_ns"]="9007199254741200";
        check(!xen_obs::sync_reply_accepted(corrupt,"SYNC-obs-1-2-3"),"不接受辅助机时间倒退");
        corrupt=reply; corrupt["aux_received_steady_ns"]=9007199254741243LL;
        check(!xen_obs::sync_reply_accepted(corrupt,"SYNC-obs-1-2-3"),"拒绝数值型纳秒，避免静默舍入");
        corrupt=reply; corrupt["aux_replied_steady_ns"]="12junk";
        check(!xen_obs::sync_reply_accepted(corrupt,"SYNC-obs-1-2-3"),"拒绝非完整十进制时戳");
        corrupt=reply; corrupt["state"]="written";
        check(!xen_obs::sync_reply_accepted(corrupt,"SYNC-obs-1-2-3"),"不把非契约状态当作排队成功");
        bool refused=false;
        try { (void)xen_obs::sync_receipt_packet(sent,reply,9007199254741192LL); }
        catch (const std::invalid_argument&) { refused=true; }
        check(refused,"源机接收时间早于发送时拒绝构造回执");
        const xen_obs::SyncShowPermit permit{"SYNC-obs-1-2-3",7,1000000000LL};
        check(xen_obs::sync_show_current(permit,"SYNC-obs-1-2-3",7,2999999999LL),
            "同编号及设置代际的UI显示请求在两秒预算内有效");
        check(xen_obs::sync_show_expired(permit,3000000000LL) &&
            !xen_obs::sync_show_current(permit,"SYNC-obs-1-2-3",7,3000000000LL),
            "到两秒边界失效，迟到UI消息不能重新显示旧标记");
        check(!xen_obs::sync_show_current(permit,"另一编号",7,1500000000LL) &&
            !xen_obs::sync_show_current(permit,"SYNC-obs-1-2-3",8,1500000000LL),
            "新编号或设置变化拒绝旧预检查显示许可");
        check(xen_obs::sync_show_expired(permit,999999999LL),"单调时钟倒退不延长显示许可");
        check(xen_obs::sync_status_available(Json{{"available",true}}) &&
            !xen_obs::sync_status_available(Json{{"available",false}}) &&
            !xen_obs::sync_status_available(Json{{"available","bad"}}) &&
            !xen_obs::sync_status_available(Json::array()) &&
            !xen_obs::sync_status_available(Json()),
            "同步状态的缺失/类型异常安全返回关闭，不抛出到原道具publication轮询");
    }
    Json selection{{"state", "selected"}, {"generation", "g1"}, {"request_id", "1"},
        {"plan_id", "t1.json"}, {"actual_plan_id", "t1.json"},
        {"guidance", {{"state", "selected"}, {"plan_id", "t1.json"}, {"message", "已选择"}}}};
    Json reference{{"ready", true}, {"plan_id", "t1.json"}, {"revision", "r1"}};
    Json catalog = Json::array({{{"id", "t1.json"}, {"name", "T1 VIP烟"}}});
    auto view = model.update(selection, reference, catalog, "http://host:5015");
    check(!view.visible, "启动已有selected只建立隐藏基线");
    selection["request_id"] = "2";
    view = model.update(selection, reference, catalog, "http://host:5015");
    check(view.visible && view.payload["title"] == "T1 VIP烟", "实际方案有图时显示正确标题");
    check(!view.payload.contains("tactics"), "无后续打法时参考payload不虚构tactics字段");
    {
        Json context{{"valid",true},{"round_phase","freezetime"},{"map","de_ancient"},{"team","CT"}};
        Json position{{"map","de_ancient"},{"team","CT"},{"freeze_spawn",{{"slot",0}}}};
        check(xen_obs::waiting_for_spawn(context,position),"未确认的冻结期应尽快取得连续样本");
        position["freeze_spawn"]["slot"]=3;
        check(!xen_obs::waiting_for_spawn(context,position),"已确认不再加密采样");
        position["freeze_spawn"]["slot"]=0;
        position["team"]="T";
        check(!xen_obs::waiting_for_spawn(context,position),"换边后的旧快照不触发加密");
        position["team"]="CT";
        context["round_phase"]="live";
        check(!xen_obs::waiting_for_spawn(context,position),"解冻离位不再申请连续样本");
        context["round_phase"]="freezetime";
        context["valid"]=false;
        check(!xen_obs::waiting_for_spawn(context,position),"无效上下文不能提高采样频率");
        context["valid"]=true;
        check(!xen_obs::waiting_for_spawn(context,Json::object()),"无核准出生字段时保持旧节拍");
    }
    {
        Json hud{{"spawn",true},{"position_matched",true},{"confirmed_spawn","T6"},{"position_distance",nullptr}};
        check(xen_obs::hud_spawn_status(hud) == "出生点已确认 T6", "固定号位无实测距离也显示确认号位");
        hud["position_matched"] = false;
        check(xen_obs::hud_spawn_status(hud).empty(), "撤销确认后不显示旧号位");
        hud["spawn"] = false; hud["position_matched"] = true;
        check(xen_obs::hud_spawn_status(hud).empty(), "普通方案仍使用距离显示");
    }
    check(!view.payload.contains("recommended_throw_time"), "无推荐投掷时间时不虚构字段");
    check(view.payload["aim_url"] == "http://host:5015/reference/aim.png?plan_id=t1.json&revision=r1",
          "图片绑定实际方案及资源版本");
    {
        auto fixed = reference;
        fixed["spawn_map"] = "de_mirage";
        fixed["spawn_team"] = "T";
        fixed["shared_spawn"] = true;
        fixed["standing_marker"] = {{"label","T2"}};
        const auto current = model.update(selection, fixed, catalog, "http://host:5015");
        check(current.visible && current.payload.at("standing_url") == "http://host:5015/spawn-image.jpg?map=de_mirage&team=T" &&
            !current.payload.contains("standing_marker") && !current.payload.contains("standing_fallback_url") &&
            current.payload.at("aim_url") == view.payload.at("aim_url"),
            "固定站位采用菜单同一张总图，保留瞄点，不使用旧共图或标记");
        fixed["spawn_map"] = "de_ancient";
        fixed["spawn_team"] = "CT";
        fixed["shared_spawn"] = false;
        const auto independent = model.update(selection, fixed, catalog, "http://host:5015");
        check(independent.payload.at("standing_url") == "http://host:5015/spawn-image.jpg?map=de_ancient&team=CT" &&
            independent.payload.contains("standing_fallback_url") &&
            independent.payload.at("standing_fallback_url") == view.payload.at("standing_url"),
            "缺总图时可保留该方案独立站位截图");
    }
    {
        auto zh_catalog = catalog;
        zh_catalog[0]["name_zh"] = "T1 VIP烟（中文）";
        zh_catalog[0]["recommended_throw_time"] = "1:11";
        auto zh_view = model.update(selection, reference, zh_catalog, "http://host:5015");
        check(zh_view.visible && zh_view.payload["title"] == "T1 VIP烟（中文）" &&
            zh_view.payload["recommended_throw_time"] == "1:11",
            "目录中文名称和推荐投掷时间透传至右上角参考卡");
        auto zh_ref = reference;
        zh_ref["name_zh"] = "参考中文名称";
        zh_ref["recommended_throw_time"] = "1:22";
        zh_view = model.update(selection, zh_ref, zh_catalog, "http://host:5015");
        check(zh_view.visible && zh_view.payload["title"] == "参考中文名称" &&
            zh_view.payload["recommended_throw_time"] == "1:22",
            "已采图的参考名称和推荐投掷时间优先于目录旧值");
    }
    {
        auto tactic_catalog = catalog;
        tactic_catalog[0]["tactics"] = "来自目录的打法提示";
        auto unbound_ref = Json::object();
        auto tactic_view = model.update(selection, unbound_ref, tactic_catalog, "http://host:5015");
        check(tactic_view.visible && tactic_view.payload.value("tactics", std::string{}) == "来自目录的打法提示",
              "未采图时仍可从目录透传后续打法至瞄点图下方");
        auto tactic_ref = reference;
        tactic_ref["tactics"] = "来自参考的最新打法";
        tactic_view = model.update(selection, tactic_ref, tactic_catalog, "http://host:5015");
        check(tactic_view.visible && tactic_view.payload.value("tactics", std::string{}) == "来自参考的最新打法",
              "已采图时优先使用/reference.json最新后续打法");
    }
    selection["guidance"]["state"] = "aligned";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "对齐成功立即隐藏");
    selection["guidance"]["state"] = "selected";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "投掷完成selected不重弹旧提示");
    selection["request_id"] = "3";
    check(model.update(selection, reference, catalog, "http://host:5015").visible, "重新点选同方案可重新显示");
    selection["guidance"]["state"] = "hidden";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "开始投掷或取消立即隐藏");
    selection["guidance"]["state"] = "selected";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "隐藏后旧selected快照不能重弹");
    selection["request_id"] = "3b";
    check(model.update(selection, reference, catalog, "http://host:5015").visible, "隐藏后重新人工点选可显示");
    selection["guidance"]["state"] = "aligned";
    model.update(selection, reference, catalog, "http://host:5015");
    selection["guidance"]["state"] = "selected"; reference["revision"] = "r2";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "PgDn新资源不能复活已隐藏提示");
    selection["guidance"]["state"] = "aligning";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "重新找点不能替代新的人工选择");
    selection["request_id"] = "4"; selection["guidance"]["state"] = "selected";
    check(model.update(selection, reference, catalog, "http://host:5015").visible, "新人工选择重新显示");
    reference["revision"] = "r3";
    view = model.update(selection, reference, catalog, "http://host:5015");
    check(view.visible && view.payload["aim_url"].get<std::string>().ends_with("revision=r3"), "PgDn更新当前可见卡片");
    auto single = reference;
    single["ready"] = false; single["aim_ready"] = false; single["standing_ready"] = true;
    view = model.update(selection,single,catalog,"http://host:5015");
    check(view.visible && view.payload.contains("standing_url") && !view.payload.contains("aim_url"),
        "PgUp独立站位图可显示，瞄点保持待采集");
    single["ready"] = true; single["aim_ready"] = true; single["standing_ready"] = false;
    view = model.update(selection,single,catalog,"http://host:5015");
    check(view.visible && !view.payload.contains("standing_url") && view.payload.contains("aim_url"),
        "PgDn独立瞄点图可显示，不要求先采站位");
    model.reset();
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "重连不重播现存selected");
    selection["request_id"] = "5";
    view = model.update(selection, reference, catalog, "http://host:5015");
    check(view.visible, "重连后下一人工选择可以显示");
    reference["plan_id"] = "other.json";
    view = model.update(selection, reference, catalog, "http://host:5015");
    check(view.visible && !view.payload["ready"] && !view.payload.contains("aim_url"), "旧资源不能显示成当前图片");
    selection["state"] = "pending"; selection["request_id"] = "6";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "切换未提交时不显示旧方案");
    selection["state"] = "selected"; reference["plan_id"] = "t1.json";
    selection["actual_plan_id"] = "previous.json";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "新回执先到时等待实际方案发布");
    selection["actual_plan_id"] = "t1.json";
    check(model.update(selection, reference, catalog, "http://host:5015").visible, "新pending请求完成后显示");
    selection["state"] = "selected"; selection["guidance"]["plan_id"] = "other.json";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "不一致引导身份隐藏");
    selection["actual_plan_id"] = "";
    check(!model.update(selection, reference, catalog, "http://host:5015").visible, "无有效实际方案隐藏");
    model.reset();
    Json idle{{"state", "idle"}, {"generation", "g2"}, {"request_id", ""}, {"plan_id", ""}, {"actual_plan_id", ""}};
    check(!model.update(idle, reference, catalog, "http://host:5015").visible, "初始idle保持隐藏");
    selection["generation"] = "g2"; selection["actual_plan_id"] = "t1.json"; selection["guidance"]["plan_id"] = "t1.json";
    check(model.update(selection, reference, catalog, "http://host:5015").visible, "idle之后首个人工选择显示");
    check(xen_obs::percent_encode("a&b\" c") == "a%26b%22%20c", "浏览器查询参数保持数据边界");
    check(!xen_obs::valid_plan_id("../a.json") && !xen_obs::valid_plan_id("C:\\a.json"), "拒绝路径充当方案ID");
    const auto relative_page = std::filesystem::relative(std::filesystem::path(__FILE__));
    const auto page_url = xen_obs::file_url(relative_page);
    check(page_url.starts_with("file:///") && page_url.size() > 10 && page_url[9] == ':' &&
          page_url.find("/../") == std::string::npos && page_url.ends_with("/tools/obs_grenade_overlay/tests.cpp"),
          "OBS相对资源路径必须转换为带盘符的绝对文件URL");

    xen_obs::CaptureJobState capture;
    const Json sent{{"terminal", true}, {"state", "sent"}, {"message", "采集完成，已同步到辅机"}};
    check(capture.start(1000) && capture.running(), "空闲时允许一次采集");
    check(!capture.start(2000), "采集中再次按PgDn不排队、不重置超时");
    check(!capture.poll(30999, std::nullopt, sent) && capture.running(), "子进程未结束时不凭文件提前宣称完成");
    auto message = capture.poll(31000, std::nullopt, Json::object());
    check(message && message->find("超时") != std::string::npos && !capture.running(), "30秒超时结束等待");
    check(!capture.poll(32000, 0, sent), "超时后的晚到退出不重复发布成功");
    check(capture.start(33000), "上次结束后下一次PgDn可重新采集");
    message = capture.poll(34000, 0, sent);
    check(message && *message == sent["message"].get<std::string>() && !capture.running(), "退出0且sent终态才发布成功");
    capture.start(35000);
    message = capture.poll(36000, 4, sent);
    check(message && message->find("异常退出") != std::string::npos && *message != sent["message"].get<std::string>(),
          "sent文件不能覆盖子进程异常退出");
    capture.start(37000);
    message = capture.poll(38000, 0, Json{{"state", "sent"}, {"message", "成功"}});
    check(message && message->find("没有完成回执") != std::string::npos, "缺少terminal不能宣称成功");
    capture.start(39000);
    message = capture.poll(40000, 0, Json::object());
    check(message && message->find("没有完成回执") != std::string::npos, "缺少状态文件不能宣称成功");
    capture.start(41000);
    Json pending{{"terminal", true}, {"state", "pending"}, {"message", "截图已保存，辅机断线，等待重发"},
        {"package", "capture/t1.zip"}};
    const auto original_pending = pending;
    message = capture.poll(42000, 2, pending);
    check(message && *message == pending["message"].get<std::string>() && pending == original_pending && !capture.running(),
          "待发送原说明及资源数据保持，不把pending当作成功");
    capture.start(43000);
    const Json failed{{"terminal", true}, {"state", "failed"}, {"message", "未取得游戏画面"}};
    message = capture.poll(44000, 1, failed);
    check(message && *message == failed["message"].get<std::string>(), "失败保留采集工具原说明");

    xen_obs::MenuSelectionState menu;
    Json choice{{"state", "selected"}, {"generation", "menu-g1"}, {"request_id", "1"},
        {"plan_id", "t1.json"}, {"actual_plan_id", "t1.json"}, {"guidance", {{"plan_id", "t1.json"}}}};
    check(!menu.should_close(choice), "菜单未打开时不处理选择关闭");
    menu.open(choice);
    check(!menu.should_close(choice), "打开菜单不被已有选择立即关闭");
    choice["request_id"] = "2"; choice["state"] = "pending";
    check(!menu.should_close(choice), "新选择尚在载入时保持菜单");
    choice["state"] = "failed";
    check(!menu.should_close(choice), "选择失败保留菜单供重试");
    choice["state"] = "selected"; choice["actual_plan_id"] = "old.json";
    check(!menu.should_close(choice), "回执尚未匹配实际方案不关闭菜单");
    choice["actual_plan_id"] = "t1.json"; choice["guidance"]["plan_id"] = "old.json";
    check(!menu.should_close(choice), "引导仍属于旧方案不关闭菜单");
    choice["guidance"]["plan_id"] = "t1.json";
    check(menu.should_close(choice), "同方案新请求实际成功后关闭菜单");
    menu.reset();
    check(!menu.should_close(choice), "菜单重置后旧完成回执不产生关闭动作");
    menu.open(choice); choice["request_id"] = "";
    check(!menu.should_close(choice), "缺少请求身份不当作人工选择");
    menu.open(Json()); choice["request_id"] = "3";
    check(!menu.should_close(choice), "无publication打开时首个旧selected只建立基线");
    check(!menu.should_close(choice), "建立空快照基线后旧回执持续保持菜单");
    choice["request_id"] = "4";
    check(menu.should_close(choice), "空快照建立基线后新选择可关闭");
    menu.open(Json()); choice["request_id"] = "5"; choice["state"] = "pending";
    check(!menu.should_close(choice), "无publication打开后首先看到pending保持菜单");
    choice["state"] = "selected";
    check(menu.should_close(choice), "打开后首个pending以相同请求完成时可关闭");
    choice["state"] = "pending"; menu.open(choice); choice["state"] = "selected";
    check(!menu.should_close(choice), "打开之前已经存在的pending完成不能误关闭");
    {
        // 实录的到位、投后离位、同点返回和连续距离刷新只能影响显示。
        for (const double distance : {200., 34., 8.01, 7., 5., 4., 0., 0., 20., 5., 0.}) {
            check(xen_obs::hud_position_excess(distance)==std::max(0.,distance-5.),
                  "普通站位按 5u 容限提示剩余距离");
        }
        check(xen_obs::hud_position_excess(4.4)==0.0 &&
            std::abs(xen_obs::hud_position_excess(12.3)-7.3)<1e-9,
            "HUD 显示超出 5u 匹配门禁的剩余距离");

        // 道具 HUD/站位图与身法文字严格互斥，绝不能出现“身法文字盖在道具站位图上”
        {
            const auto g_near = xen_obs::resolve_hud_visibility(true, true, true, true, false);
            check(g_near.show_grenade_hud && g_near.show_grenade_card && !g_near.show_movement_hud,
                  "有道具方案时必须同步显示道具文字与站位图，不显示身法文字");
            const auto g_stale = xen_obs::resolve_hud_visibility(false, false, true, true, false);
            check(!g_stale.show_grenade_hud && !g_stale.show_grenade_card && g_stale.show_movement_hud,
                  "离开旧道具站位即使旧引导态未清也不得残留孤立图卡");
            const auto g_stale_nomove = xen_obs::resolve_hud_visibility(false, false, true, false, false);
            check(!g_stale_nomove.show_grenade_hud && !g_stale_nomove.show_grenade_card && !g_stale_nomove.show_movement_hud,
                  "离开道具站位且无身法点位时文字与图卡必须一起隐藏");
            const auto m_idle = xen_obs::resolve_hud_visibility(false, false, false, true, false);
            check(m_idle.show_movement_hud && !m_idle.show_grenade_hud && !m_idle.show_grenade_card,
                  "任意手持状态均可显示身法提示，不残留道具图卡");
            const auto m_run = xen_obs::resolve_hud_visibility(true, true, false, true, true);
            check(m_run.show_movement_hud && !m_run.show_grenade_hud && !m_run.show_grenade_card,
                  "身法主动执行期间切为身法文字并同步隐藏道具图卡");
        }
    }
    {
        // HUD 只保留自动瞄点、位置匹配/距离/还差；旧的站位行与已选中文字不再出现。
        std::ifstream overlay(std::filesystem::path(__FILE__).parent_path() / "overlay.cpp", std::ios::binary);
        const std::string source((std::istreambuf_iterator<char>(overlay)), {});
        check(source.find("label(L\"目标站位\"") == std::string::npos &&
            source.find("L\"已选中\"") == std::string::npos &&
            source.find("L\"未选中\"") == std::string::npos,
            "HUD 已移除重复站位与已选中文字");
        check(source.find("L\"自动瞄点\"") != std::string::npos &&
            source.find("L\" · 还差 \"") != std::string::npos,
            "HUD 自动瞄点块同时显示位置匹配/距离/还差");
        check(!source.empty() && source.find("SetTimer(window, 2, 10, nullptr)") == std::string::npos &&
            source.find("message == WM_TIMER && wp == 2") == std::string::npos,
            "到位计时器不得因 HUD 重绘重新启动");
        check(source.find("const int itemTop = positionTop + 24;") != std::string::npos &&
            source.find("const int timeTop = itemTop + 24;") != std::string::npos &&
            source.find("measuredPlanHeight") != std::string::npos,
            "HUD 按实测瞄点文本高度紧凑排列位置/道具/投掷时间");
        for (const char* retired : {"walk_controller_", "send_walk_keys", "grenade_walk_fast_mode_",
                 "/align-grenade.json", "AlignJob", "smooth_obs_mouse_move_2d", "MOUSEEVENTF_MOVE",
                 "autoWalkRange", "last_auto_plan_", "未持刀（请切刀）"}) {
            check(source.find(retired)==std::string::npos, "道具提示不再控制走位、转向或到位自动找点");
        }
        check(source.find("switching_knife")!=std::string::npos &&
              source.find("主键盘 3")!=std::string::npos,"HUD 必须显示切刀过程和触发提示");
    }
    {
        std::ifstream page(std::filesystem::path(__FILE__).parent_path() / "reference.html", std::ios::binary);
        const std::string html((std::istreambuf_iterator<char>(page)), {});
        check(html.find("recommended_throw_time") != std::string::npos &&
            html.find("推荐投掷时间") != std::string::npos,
            "右上角参考页必须渲染推荐投掷时间");
        check(html.find("body.images .aim-section { order:1; }") != std::string::npos &&
            html.find("body.images .standing-section { order:2; }") != std::string::npos &&
            html.find("roiHeight*1.10") != std::string::npos &&
            html.find("svg.setAttribute('viewBox'") != std::string::npos,
            "图1浮窗图像模式：瞄点图局部放大在上，站位图在下");
    }
    return failures ? 1 : 0;
}
