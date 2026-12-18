#ifndef OVERLAY_GRENADE_IMPORT_INTERNAL_H
#define OVERLAY_GRENADE_IMPORT_INTERNAL_H

#include "movement/timeline.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <optional>
#include <regex>
#include <string>
#include <string_view>

namespace overlay::grenade_import {

enum class Grip { LEFT, RIGHT, BOTH };
enum class Travel { STILL, STEP, WALK, RUN };

struct GrenadePreset {
    const char* name;
    bool jump, crouch;
    Grip grip;
    Travel travel;
};

inline constexpr std::array<GrenadePreset, 24> kGrenadePresets{{
    {"左键投掷", false, false, Grip::LEFT, Travel::STILL},
    {"左键跳投", true, false, Grip::LEFT, Travel::STILL},
    {"W 跳投", true, false, Grip::LEFT, Travel::STEP},
    {"蹲跳投", true, true, Grip::LEFT, Travel::STILL},
    {"蹲 W 跳投", true, true, Grip::LEFT, Travel::STEP},
    {"左右双键 W 跳投", true, false, Grip::BOTH, Travel::STEP},
    {"右键投掷", false, false, Grip::RIGHT, Travel::STILL},
    {"左右双键投掷", false, false, Grip::BOTH, Travel::STILL},
    {"右键跳投", true, false, Grip::RIGHT, Travel::STILL},
    {"左右双键跳投", true, false, Grip::BOTH, Travel::STILL},
    {"W 前移投掷", false, false, Grip::LEFT, Travel::STEP},
    {"蹲投掷", false, true, Grip::LEFT, Travel::STILL},
    {"蹲 W 前移投掷", false, true, Grip::LEFT, Travel::STEP},
    {"静步 W 投掷", false, false, Grip::LEFT, Travel::WALK},
    {"静步 W 跳投", true, false, Grip::LEFT, Travel::WALK},
    {"助跑 W 投掷", false, false, Grip::LEFT, Travel::RUN},
    {"助跑 W 跳投", true, false, Grip::LEFT, Travel::RUN},
    {"右键静步 W 投掷", false, false, Grip::RIGHT, Travel::WALK},
    {"右键静步 W 跳投", true, false, Grip::RIGHT, Travel::WALK},
    {"左右双键静步 W 投掷", false, false, Grip::BOTH, Travel::WALK},
    {"左右双键静步 W 跳投", true, false, Grip::BOTH, Travel::WALK},
    {"右键助跑 W 跳投", true, false, Grip::RIGHT, Travel::RUN},
    {"左右双键助跑 W 跳投", true, false, Grip::BOTH, Travel::RUN},
    {"蹲静步 W 跳投", true, true, Grip::LEFT, Travel::WALK}
}};

inline void apply_grenade_preset(movement::timeline::Plan& plan, const GrenadePreset& preset) {
    // 原六套参数保持；新增组合只提供可微调初稿，不推断任何地图点位的已验时序。
    using movement::timeline::ActionKind;
    using movement::timeline::Button;
    using movement::timeline::Key;
    plan.actions.clear();
    const auto button = [&](Button value, int duration) {
        movement::timeline::Action action;
        action.kind = ActionKind::BUTTON;
        action.button = value;
        action.duration_ms = duration;
        plan.actions.push_back(action);
    };
    if (preset.grip != Grip::LEFT) button(Button::RIGHT, 1000);
    if (preset.grip != Grip::RIGHT) button(Button::LEFT, preset.grip == Grip::BOTH ? 1001 : 1000);
    if (preset.jump) plan.actions.push_back({ActionKind::KEY, Key::SPACE, 1000, 40, 0});
    const bool moving = preset.travel != Travel::STILL;
    if (moving) {
        const int start = preset.travel == Travel::WALK ? 800 : preset.travel == Travel::RUN ? 700 : 1000;
        plan.actions.push_back({ActionKind::KEY, Key::W, start, 1100 - start, 0});
    }
    if (preset.crouch) plan.actions.push_back({ActionKind::KEY, Key::CTRL, 0, moving ? 1100 : 1040, 0});
    if (preset.travel == Travel::WALK) plan.actions.push_back({ActionKind::KEY, Key::SHIFT, 0, 1100, 0});
    plan.mask = {true, 15, 0, 0};
}

inline std::string extract_console_command(const std::string& text) {
    // 只提取六个数字组成的定位命令，不把备注中的后续文本或其他命令复制到控制台。
    static const std::regex expression([] {
        const std::string number = R"([+-]?(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)(?:[eE][+-]?[0-9]+)?)";
        return "\\bsetpos[ \\t]+" + number + "[ \\t]+" + number + "[ \\t]+" + number +
            "[ \\t]*;[ \\t]*setang[ \\t]+" + number + "[ \\t]+" + number + "[ \\t]+" + number;
    }());
    std::smatch match;
    return std::regex_search(text, match, expression) ? match.str() : std::string{};
}

namespace detail {
inline std::string trim_copy(std::string_view value) {
    std::size_t begin = 0, end = value.size();
    while (begin < end && (value[begin] == ' ' || value[begin] == '\t' || value[begin] == '\r' || value[begin] == '\n')) ++begin;
    while (end > begin && (value[end - 1] == ' ' || value[end - 1] == '\t' || value[end - 1] == '\r' || value[end - 1] == '\n')) --end;
    return std::string(value.substr(begin, end - begin));
}

inline std::string ascii_lower(std::string_view value) {
    std::string out(value);
    for (auto& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    }
    return out;
}

inline bool contains_any(std::string_view text, std::initializer_list<std::string_view> needles) {
    for (const auto needle : needles) {
        if (!needle.empty() && text.find(needle) != std::string_view::npos) return true;
    }
    return false;
}

inline bool has_standalone_w_token(std::string_view lower) {
    for (std::size_t i = 0; i < lower.size(); ++i) {
        if (lower[i] != 'w') continue;
        const bool left_ok = i == 0 || !std::isalnum(static_cast<unsigned char>(lower[i - 1]));
        const bool right_ok = i + 1 >= lower.size() || !std::isalnum(static_cast<unsigned char>(lower[i + 1]));
        if (left_ok && right_ok) return true;
    }
    return false;
}

inline std::string normalize_map(std::string_view raw) {
    auto trimmed = trim_copy(raw);
    if (const auto slash = trimmed.find_last_of("/\\"); slash != std::string::npos) {
        trimmed = trimmed.substr(slash + 1);
    }
    auto lower = ascii_lower(trimmed);
    if (lower.ends_with(".bsp")) lower.resize(lower.size() - 4);
    if (lower == "mirage" || lower == "荒漠迷城") return "de_mirage";
    if (lower == "dust2" || lower == "dust 2" || lower == "dust ii" || lower == "炙热沙城" || lower == "沙二") return "de_dust2";
    if (lower == "inferno" || lower == "炼狱小镇" || lower == "小镇") return "de_inferno";
    if (lower == "ancient" || lower == "ancient_night" || lower == "de_ancient_night" ||
        lower == "远古遗迹" || lower == "遗迹" || lower == "远古遗迹夜晚" ||
        lower == "远古遗迹(夜晚)" || lower == "远古遗迹（夜晚）") return "de_ancient";
    if (lower == "ar_shoots_night") return "ar_shoots";
    if (lower == "anubis" || lower == "阿努比斯") return "de_anubis";
    if (lower == "nuke" || lower == "核子危机") return "de_nuke";
    if (lower == "overpass" || lower == "死亡游乐园") return "de_overpass";
    if (lower == "train" || lower == "列车停放站") return "de_train";
    if (lower == "vertigo" || lower == "殒命大厦") return "de_vertigo";
    if (lower == "cache" || lower == "死城之谜") return "de_cache";
    if (lower == "office") return "cs_office";
    if (lower == "italy") return "cs_italy";
    if (!lower.empty() && lower.size() <= 83 && lower.front() >= 'a' && lower.front() <= 'z' &&
        std::all_of(lower.begin(), lower.end(), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
        }) &&
        (lower.starts_with("de_") || lower.starts_with("cs_") || lower.starts_with("ar_"))) {
        return lower;
    }
    return {};
}

inline std::string normalize_team(std::string_view raw) {
    const auto trimmed = trim_copy(raw);
    const auto lower = ascii_lower(trimmed);
    if (lower == "t" || lower == "t / 匪" || lower == "匪" || lower == "进攻" || lower == "terrorist") return "T";
    if (lower == "ct" || lower == "ct / 警" || lower == "警" || lower == "防守" || lower == "counter-terrorist") return "CT";
    return {};
}

inline bool strip_key_prefix(std::string_view line, std::initializer_list<std::string_view> keys, std::string& value) {
    auto s = trim_copy(line);
    if (s.starts_with("- ") || s.starts_with("* ")) s = trim_copy(std::string_view(s).substr(2));
    for (const auto key : keys) {
        if (s.size() < key.size()) continue;
        if (ascii_lower(std::string_view(s).substr(0, key.size())) != ascii_lower(key)) continue;
        auto rest = trim_copy(std::string_view(s).substr(key.size()));
        if (rest.starts_with(":")) {
            value = trim_copy(std::string_view(rest).substr(1));
            return true;
        }
        if (rest.starts_with("：")) {
            value = trim_copy(std::string_view(rest).substr(std::string_view("：").size()));
            return true;
        }
    }
    return false;
}
} // namespace detail

struct ThrowMatch {
    std::optional<std::size_t> preset_index;
    std::optional<bool> crouch;
    bool crouch_via_pose = false;
};

inline ThrowMatch match_throw_preset(std::string_view text) {
    std::string body(text);
    if (const auto command = extract_console_command(body); !command.empty()) {
        if (const auto pos = body.find(command); pos != std::string::npos) {
            body = body.substr(pos + command.size());
        }
    }
    body = detail::trim_copy(body);
    if (body.empty()) return {};
    const auto lower = detail::ascii_lower(body);
    const bool has_signal =
        detail::contains_any(lower, {"throw", "jump", "jt", "left", "right", "both", "middle", "click", "walk", "run", "crouch", "duck", "standing"}) ||
        detail::contains_any(body, {"投", "跳", "左键", "右键", "双键", "蹲", "静步", "助跑", "前移"});
    if (!has_signal) return {};

    Grip grip = Grip::LEFT;
    const bool has_left = detail::contains_any(lower, {"left"}) || detail::contains_any(body, {"左键", "左+"});
    const bool has_right = detail::contains_any(lower, {"right"}) || detail::contains_any(body, {"右键", "+右"});
    if (detail::contains_any(lower, {"left + right", "left+right", "left & right", "both", "middle"}) ||
        detail::contains_any(body, {"双键", "左右"}) || (has_left && has_right)) {
        grip = Grip::BOTH;
    } else if (has_right) {
        grip = Grip::RIGHT;
    }

    const bool jump = detail::contains_any(lower, {"jumpthrow", "jump throw", "jump-throw", "jump", "jt"}) ||
        detail::contains_any(body, {"跳投", "跳"});

    ThrowMatch match;
    if (detail::contains_any(lower, {"crouching", "crouch", "duck"}) || detail::contains_any(body, {"蹲"})) {
        match.crouch = true;
    } else if (detail::contains_any(lower, {"standing"}) || detail::contains_any(body, {"站姿", "站立", "原地"})) {
        match.crouch = false;
    }

    Travel travel = Travel::STILL;
    if (detail::contains_any(lower, {"walk", "shift"}) || detail::contains_any(body, {"静步"})) {
        travel = Travel::WALK;
    } else if (detail::contains_any(lower, {"run"}) || detail::contains_any(body, {"助跑", "跑"})) {
        travel = Travel::RUN;
    } else if (detail::contains_any(lower, {"w jump", "w+jump", "w-jump", "step"}) ||
               detail::contains_any(body, {"W 跳", "W跳", "w 跳", "w跳", "前移"}) ||
               detail::has_standalone_w_token(lower)) {
        travel = Travel::STEP;
    }

    const bool want_crouch = match.crouch.value_or(false);
    const auto find_preset = [&](bool crouch_flag) -> std::optional<std::size_t> {
        for (std::size_t i = 0; i < kGrenadePresets.size(); ++i) {
            const auto& p = kGrenadePresets[i];
            if (p.jump == jump && p.crouch == crouch_flag && p.grip == grip && p.travel == travel) return i;
        }
        return std::nullopt;
    };
    if (auto exact = find_preset(want_crouch)) {
        match.preset_index = exact;
    } else if (want_crouch) {
        if (auto fallback = find_preset(false)) {
            match.preset_index = fallback;
            match.crouch_via_pose = true;
        }
    }
    return match;
}

struct ParsedGrenadeImport {
    std::string name, map, team, command, tactics;
    ThrowMatch throw_match;
    bool has_any() const {
        return !name.empty() || !map.empty() || !team.empty() || !command.empty() ||
            !tactics.empty() || throw_match.preset_index.has_value();
    }
};

inline ParsedGrenadeImport parse_grenade_import(std::string_view text) {
    ParsedGrenadeImport out;
    std::string explicit_throw;
    std::string command_line_raw;
    bool reading_tactics = false;

    std::size_t start = 0;
    while (start <= text.size()) {
        const auto end = text.find('\n', start);
        const auto raw_line = end == std::string_view::npos ? text.substr(start) : text.substr(start, end - start);
        const auto line = detail::trim_copy(raw_line);
        std::string value;
        if (detail::strip_key_prefix(line, {"名称", "点位名称", "点位", "name"}, value)) {
            reading_tactics = false;
            if (!value.empty()) out.name = value;
        } else if (detail::strip_key_prefix(line, {"地图", "map"}, value)) {
            reading_tactics = false;
            if (const auto normalized = detail::normalize_map(value); !normalized.empty()) out.map = normalized;
        } else if (detail::strip_key_prefix(line, {"阵营", "team", "side"}, value)) {
            reading_tactics = false;
            if (const auto normalized = detail::normalize_team(value); !normalized.empty()) out.team = normalized;
        } else if (detail::strip_key_prefix(line, {"指令", "定位指令", "定位与瞄角指令", "坐标", "定位", "command"}, value)) {
            reading_tactics = false;
            command_line_raw = value;
            if (const auto cmd = extract_console_command(value); !cmd.empty()) out.command = cmd;
        } else if (detail::strip_key_prefix(line, {"投法", "投掷方式", "投掷动作", "投掷", "throw", "technique"}, value)) {
            reading_tactics = false;
            if (!value.empty()) explicit_throw = value;
        } else if (detail::strip_key_prefix(line, {"打法", "后续打法", "攻防建议", "战术", "tactics"}, value)) {
            reading_tactics = true;
            if (!value.empty()) out.tactics = value;
        } else {
            const auto cmd = extract_console_command(line);
            if (!cmd.empty()) {
                reading_tactics = false;
                if (out.command.empty()) out.command = cmd;
                if (command_line_raw.empty()) command_line_raw = line;
            } else if (reading_tactics && !line.empty()) {
                if (!out.tactics.empty()) out.tactics += "\n";
                out.tactics += line;
            }
        }
        if (end == std::string_view::npos) break;
        start = end + 1;
    }

    if (!explicit_throw.empty()) {
        out.throw_match = match_throw_preset(explicit_throw);
    }
    if (!out.throw_match.preset_index.has_value() && !command_line_raw.empty()) {
        out.throw_match = match_throw_preset(command_line_raw);
    }
    if (!out.throw_match.preset_index.has_value()) {
        out.throw_match = match_throw_preset(text);
    }
    if (out.name.size() > 256) out.name.resize(256);
    if (out.tactics.size() > 2048) out.tactics.resize(2048);
    return out;
}

} // namespace overlay::grenade_import
#endif
