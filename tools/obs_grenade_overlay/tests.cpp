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
        // 新目标初始稳定：5~8u 不启动，必须 >8u；进入 <=5u 后停止，7u 不重启，>8u 才重新武装。
        bool settled = xen_obs::auto_walk_settled(false, true, false, 0.0);
        check(settled, "新目标初始 walk_settled 必须为 true");
        settled = xen_obs::auto_walk_settled(settled, false, true, 7.0);
        check(settled, "新目标在 7u 不能被 5u 启动阈值触发");
        settled = xen_obs::auto_walk_settled(settled, false, true, 8.01);
        check(!settled, "新目标超过 8u 才解除稳定并允许自动走位");
        settled = xen_obs::auto_walk_settled(settled, false, true, 7.0);
        check(!settled, "已启动后 7u 继续走位直到 <=5u");
        settled = xen_obs::auto_walk_settled(settled, false, true, 5.0);
        check(settled, "距离 <=5u 停止自动走位");
        settled = xen_obs::auto_walk_settled(settled, false, true, 7.0);
        check(settled, "停止后 7u 不能重新启动（8u 滞回）");
        settled = xen_obs::auto_walk_settled(settled, false, true, 8.01);
        check(!settled, "只有 >8u 才重新武装");
        check(xen_obs::auto_walk_max_distance()==200.0, "自动走位范围与页面自动推荐一致到 200u");
        check(xen_obs::auto_walk_pulse_ms(7.0)==30 && xen_obs::auto_walk_pulse_ms(20.0)==30 &&
            xen_obs::auto_walk_pulse_ms(20.01)==80, "近场缩短脉冲，远场保留 80ms");
        check(xen_obs::auto_walk_interval_ms()==120, "走位脉冲间隔缩短为 120ms");
        check(xen_obs::grenade_utility_label("smoke")=="烟雾弹" &&
            xen_obs::grenade_utility_label("flash")=="闪光弹" &&
            xen_obs::grenade_utility_label("molotov")=="燃烧弹" &&
            xen_obs::grenade_utility_label("he")=="高爆手雷" &&
            xen_obs::grenade_utility_label("decoy")=="诱饵弹" &&
            xen_obs::grenade_utility_label("").empty(),
            "自动走位标签按当前手持道具匹配目标点位道具");
        check(xen_obs::hud_position_excess(4.4)==0.0 &&
            std::abs(xen_obs::hud_position_excess(12.3)-7.3)<1e-9,
            "HUD 显示超出 5u 匹配门禁的剩余距离");

        // 道具 HUD/站位图与身法文字严格互斥，绝不能出现“身法文字盖在道具站位图上”
        {
            const auto g_near = xen_obs::resolve_hud_visibility(true, true, true, true, true, false);
            check(g_near.show_grenade_hud && g_near.show_grenade_card && !g_near.show_movement_hud,
                  "有道具方案时必须同步显示道具文字与站位图，不显示身法文字");
            const auto g_stale = xen_obs::resolve_hud_visibility(false, false, true, false, true, false);
            check(!g_stale.show_grenade_hud && !g_stale.show_grenade_card && g_stale.show_movement_hud,
                  "离开旧道具站位(display_has_plan=false)即使旧引导态未清也不得残留孤立图卡，应恢复身法文字");
            const auto g_stale_nomove = xen_obs::resolve_hud_visibility(false, false, true, false, false, false);
            check(!g_stale_nomove.show_grenade_hud && !g_stale_nomove.show_grenade_card && !g_stale_nomove.show_movement_hud,
                  "离开道具站位且无身法点位时文字与图卡必须一起隐藏，不得出现只有图卡无文字");
            const auto g_held = xen_obs::resolve_hud_visibility(false, false, false, true, true, false);
            check(!g_held.show_movement_hud && !g_held.show_grenade_card,
                  "手持道具时不得弹出未持刀身法文字");
            const auto m_idle = xen_obs::resolve_hud_visibility(false, false, false, false, true, false);
            check(m_idle.show_movement_hud && !m_idle.show_grenade_hud && !m_idle.show_grenade_card,
                  "仅身法匹配时只显示身法文字，必须隐藏下方道具站位/瞄点图卡");
            const auto m_run = xen_obs::resolve_hud_visibility(true, true, false, false, true, true);
            check(m_run.show_movement_hud && !m_run.show_grenade_hud && !m_run.show_grenade_card,
                  "身法主动执行期间切为身法文字并同步隐藏道具图卡");
        }

        // 人工速度标定钟形转向曲线（Flash & Hogan 最小加加速度）：验证单调性、峰均比与水平/垂直速度匹配
        {
            const auto py40 = xen_obs::human_turn_profile(40.0, true);
            const auto yw40 = xen_obs::human_turn_profile(40.0, false);
            const auto yw90 = xen_obs::human_turn_profile(90.0, false);
            check(py40.duration_s > yw40.duration_s && py40.duration_s > 1.20 && py40.duration_s < 1.50,
                  "40° 垂直抬头应温和且明显慢于水平转头，落在人工平静抬头 1.20–1.50s 区间");
            check(yw90.duration_s > 0.42 && yw90.duration_s < 0.58,
                  "90° 水平转头时长应落在人工 0.42–0.58s 区间");
            check(xen_obs::human_turn_progress(0.0, py40) == 0.0 &&
                  xen_obs::human_turn_progress(py40.duration_s, py40) == 1.0,
                  "钟形曲线首尾端点必须精确为 0 与 1");
            double prev = 0.0, max_v_pitch = 0.0, peak_t = 0.0;
            const int total = 1293; // ~39.8° at 32.4675 counts/deg
            int sent_counts = 0;
            for (int ms = 4; ms <= 1600; ms += 4) {
                const double t = ms * 0.001;
                const double p = xen_obs::human_turn_progress(t, py40);
                check(p >= prev - 1e-12, "钟形曲线进度必须单调不减");
                const double v_dps = (p - prev) * 40.0 / 0.004;
                if (v_dps > max_v_pitch) { max_v_pitch = v_dps; peak_t = t; }
                prev = p;
                const int target_sent = (t >= py40.duration_s) ? total
                    : static_cast<int>(std::lround(total * p));
                sent_counts += std::clamp(target_sent - sent_counts, 0, total - sent_counts);
            }
            const double mean_v_pitch = 40.0 / py40.duration_s;
            const double ratio = max_v_pitch / mean_v_pitch;
            const double peak_frac = peak_t / py40.duration_s;
            check(sent_counts == total, "4ms 离散步进必须精确守恒总 counts");
            check(max_v_pitch >= 45.0 && max_v_pitch <= 68.0,
                  "40° 垂直抬头峰值速度应落在实测人工平静抬头区间 (45–68°/s)");
            check(ratio >= 1.72 && ratio <= 2.05 && peak_frac >= 0.35 && peak_frac <= 0.48,
                  "垂直抬头峰均比与快起缓落峰值位置应符合实测与最小加加速度曲线");
        }

        // 8 方向斜走与 ±6° 滞回 + 反向急停映射 + 连续滑行刹车闭环仿真
        check(xen_obs::auto_walk_wasd_mask(0.0, 0) == 1 &&
              xen_obs::auto_walk_wasd_mask(45.0, 0) == 3 &&
              xen_obs::auto_walk_wasd_mask(-45.0, 0) == 9 &&
              xen_obs::auto_walk_wasd_mask(135.0, 0) == 6 &&
              xen_obs::auto_walk_wasd_mask(-135.0, 0) == 12,
              "8 方向 WASD 位掩码映射正确");
        check(xen_obs::auto_walk_wasd_mask(26.0, 1) == 1 &&
              xen_obs::auto_walk_wasd_mask(30.0, 1) == 3,
              "扇区边界 ±6° 滞回应避免方向抖动");
        check(xen_obs::auto_walk_opposite_mask(1) == 4 &&
              xen_obs::auto_walk_opposite_mask(3) == 12 &&
              xen_obs::auto_walk_opposite_mask(9) == 6,
              "反方向急停刹车键映射正确");
        check(xen_obs::auto_walk_micro_pulse_ms(5.5) >= 25 &&
              xen_obs::auto_walk_micro_pulse_ms(14.0) <= 85 &&
              xen_obs::auto_walk_micro_pulse_ms(14.0) > xen_obs::auto_walk_micro_pulse_ms(5.5),
              "近距比例脉宽随剩余距离单调递增并有界");

        // 端到端 120u 斜向滑行 → Shift 减速 → 反向刹车 → <=5u 停稳仿真
        {
            xen_obs::AutoWalkController ctrl;
            double sx = 0.0, sy = 0.0, vx = 0.0, vy = 0.0;
            const double tx = 85.0, ty = 85.0; // 120.2u 斜向 45°
            bool saw_diag = false, saw_shift = false, saw_brake = false, saw_fast = false;
            std::int64_t t = 1000;
            std::uint64_t seq = 1;
            for (int step = 0; step < 300; ++step, t += 10) {
                xen_obs::AutoWalkInput in;
                in.now_ms = t;
                in.eligible = true;
                in.new_target = (step == 0);
                in.radar_valid = (step != 15); // 注入单帧瞬断验证容错
                if (step % 3 == 0 && in.radar_valid) ++seq;
                in.radar_seq = seq;
                in.radar_x = sx;
                in.radar_y = sy;
                in.yaw_game_deg = 0.0;
                in.radar_age_ms = 12.0;
                in.target_x = tx;
                in.target_y = ty;
                in.max_range_u = 200.0;
                const auto out = ctrl.step(in);
                if (out.wasd_mask == 3) saw_diag = true;
                if (out.shift && out.phase == xen_obs::AutoWalkPhase::GLIDING) saw_shift = true;
                if (out.phase == xen_obs::AutoWalkPhase::BRAKING && out.wasd_mask == 12) saw_brake = true;
                if (out.fast_radar) saw_fast = true;
                // CS2 持雷物理积分（245 u/s 跑 / 127 u/s 静步）
                double wx = 0.0, wy = 0.0;
                if (out.wasd_mask & 1U) wx += 1.0;
                if (out.wasd_mask & 4U) wx -= 1.0;
                if (out.wasd_mask & 2U) wy += 1.0;
                if (out.wasd_mask & 8U) wy -= 1.0;
                const double wn = std::hypot(wx, wy);
                const double spd = out.shift ? 127.0 : 245.0;
                const double tvx = wn > 1e-6 ? (wx / wn) * spd : 0.0;
                const double tvy = wn > 1e-6 ? (wy / wn) * spd : 0.0;
                const double alpha = 1.0 - std::exp(-0.010 / (wn > 1e-6 ? 0.125 : 0.145));
                vx += (tvx - vx) * alpha;
                vy += (tvy - vy) * alpha;
                sx += vx * 0.010;
                sy += vy * 0.010;
                if (step > 10 && out.settled && out.phase == xen_obs::AutoWalkPhase::IDLE) break;
            }
            const double end_dist = std::hypot(tx - sx, ty - sy);
            check(saw_diag && saw_shift && saw_brake && saw_fast,
                  "连续滑行应覆盖 8 方向斜跑、近场 Shift、反向急停与 30ms 动态提速");
            check(ctrl.settled() && end_dist <= 5.0,
                  "丝滑走位闭环应在 <=5u 内干脆停稳");

            // 手动干预（eligible=false）必须零延迟释放按键并退出高速抓帧
            xen_obs::AutoWalkInput cancel_in;
            cancel_in.now_ms = t + 10;
            cancel_in.eligible = false;
            cancel_in.target_x = tx + 60.0;
            cancel_in.target_y = ty;
            const auto cancel_out = ctrl.step(cancel_in);
            check(cancel_out.wasd_mask == 0 && !cancel_out.shift && !cancel_out.fast_radar,
                  "手动操作或切走道具必须立即释放全部按键并关闭高速抓帧");
        }

        // 顶墙无进展保护：900ms 未拉近 3u 必须进入 STUCK_COOLDOWN 并松键
        {
            xen_obs::AutoWalkController stuck_ctrl;
            xen_obs::AutoWalkOutput last{};
            for (int step = 0; step < 120; ++step) {
                xen_obs::AutoWalkInput in;
                in.now_ms = 2000 + step * 10;
                in.eligible = true;
                in.new_target = (step == 0);
                in.radar_valid = true;
                in.radar_seq = static_cast<std::uint64_t>(step + 1);
                in.radar_x = 0.0; in.radar_y = 0.0;
                in.target_x = 80.0; in.target_y = 0.0;
                last = stuck_ctrl.step(in);
                if (last.phase == xen_obs::AutoWalkPhase::STUCK_COOLDOWN) break;
            }
            check(last.phase == xen_obs::AutoWalkPhase::STUCK_COOLDOWN &&
                  last.wasd_mask == 0 && !last.shift && !last.fast_radar,
                  "顶墙卡死 900ms 必须松键进入冷却");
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
        check(source.find("SetTimer(window, 2, 10, nullptr)") != std::string::npos &&
            source.find("message == WM_TIMER && wp == 2") != std::string::npos,
            "自动走位使用 10ms 专用定时器按真实脉冲时长释放按键");
        check(source.find("const int itemTop = positionTop + 24;") != std::string::npos &&
            source.find("const int timeTop = itemTop + 24;") != std::string::npos &&
            source.find("measuredPlanHeight") != std::string::npos,
            "HUD 按实测瞄点文本高度紧凑排列位置/道具/投掷时间");
        check(source.find("walk_controller_.step(input)") != std::string::npos &&
            source.find("grenade_walk_fast_mode_.store(out.fast_radar") != std::string::npos &&
            source.find("VK_LBUTTON") != std::string::npos &&
            source.find("/align-grenade.json") != std::string::npos &&
            source.find("smooth_obs_mouse_move_2d") != std::string::npos,
            "自动走位接入连续滑行/反向急停控制器、30ms 动态抓帧、左右键让权及到位自动视觉精对/OBS鼠标兜底");
        check(source.find("holdingTargetItem") != std::string::npos &&
            source.find("last_auto_plan_") == std::string::npos,
            "错手持/投掷后不保留旧自动瞄点，自动走位按目标道具标签再次校验");
        check(source.find("autoWalkRange") != std::string::npos &&
            source.find("spawnTarget") != std::string::npos &&
            source.find("!spawnTarget") != std::string::npos,
            "自动走位读取页面自定义范围并跳过出生点方案");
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
