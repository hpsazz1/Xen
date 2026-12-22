#ifndef MODEL_WORKSPACE_LOADED_MODEL_SCHEMA_H
#define MODEL_WORKSPACE_LOADED_MODEL_SCHEMA_H

// 已加载 ONNX 类别元数据的纯解析与采集身份比对；不访问磁盘、不依赖 Python，
// 供采集页在 Runtime 运行中直接复用内存中的 names 与模型 SHA-256。

#include <cctype>
#include <cstddef>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace model_workspace {

namespace detail {

inline void skip_space(std::string_view text, std::size_t& at) noexcept {
    while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at;
}

inline std::optional<std::string> parse_quoted(std::string_view text, std::size_t& at) {
    if (at >= text.size() || (text[at] != '\'' && text[at] != '"')) return std::nullopt;
    const char quote = text[at++];
    std::string value;
    while (at < text.size()) {
        const char ch = text[at++];
        if (ch == quote) return value;
        if (ch == '\\') {
            if (at >= text.size()) return std::nullopt;
            const char escaped = text[at++];
            switch (escaped) {
                case 'n': value.push_back('\n'); break;
                case 't': value.push_back('\t'); break;
                case '\\': case '\'': case '"': case '/': value.push_back(escaped); break;
                default: return std::nullopt;  // 不猜测 \uXXXX 等复杂转义
            }
            continue;
        }
        value.push_back(ch);
    }
    return std::nullopt;
}

inline std::optional<int> parse_index_key(std::string_view text, std::size_t& at) {
    std::string digits;
    if (at < text.size() && (text[at] == '\'' || text[at] == '"')) {
        auto quoted = parse_quoted(text, at);
        if (!quoted) return std::nullopt;
        digits = *quoted;
    } else {
        while (at < text.size() && std::isdigit(static_cast<unsigned char>(text[at]))) digits.push_back(text[at++]);
    }
    if (digits.empty() || digits.size() > 4) return std::nullopt;
    for (const char ch : digits) if (!std::isdigit(static_cast<unsigned char>(ch))) return std::nullopt;
    return std::stoi(digits);
}

} // namespace detail

// 与 model_data_pipeline.py inspect 同口径：接受 JSON/Python 列表，或键为 0..N-1
// 连续整数（可带引号）的字典；空名、重名、含逗号或 ID 不连续一律拒绝，不猜类别。
inline std::optional<std::vector<std::string>> parse_model_class_names(std::string_view text) {
    try {
        std::size_t at = 0;
        detail::skip_space(text, at);
        if (at >= text.size()) return std::nullopt;
        std::vector<std::string> names;
        if (text[at] == '[') {
            ++at;
            detail::skip_space(text, at);
            if (at < text.size() && text[at] == ']') return std::nullopt;
            while (true) {
                detail::skip_space(text, at);
                auto name = detail::parse_quoted(text, at);
                if (!name) return std::nullopt;
                names.push_back(std::move(*name));
                detail::skip_space(text, at);
                if (at < text.size() && text[at] == ',') { ++at; continue; }
                if (at < text.size() && text[at] == ']') { ++at; break; }
                return std::nullopt;
            }
        } else if (text[at] == '{') {
            ++at;
            std::map<int, std::string> indexed;
            while (true) {
                detail::skip_space(text, at);
                auto key = detail::parse_index_key(text, at);
                if (!key) return std::nullopt;
                detail::skip_space(text, at);
                if (at >= text.size() || text[at] != ':') return std::nullopt;
                ++at;
                detail::skip_space(text, at);
                auto name = detail::parse_quoted(text, at);
                if (!name || !indexed.emplace(*key, std::move(*name)).second) return std::nullopt;
                detail::skip_space(text, at);
                if (at < text.size() && text[at] == ',') { ++at; continue; }
                if (at < text.size() && text[at] == '}') { ++at; break; }
                return std::nullopt;
            }
            int expected = 0;
            for (auto& [index, name] : indexed) {
                if (index != expected++) return std::nullopt;
                names.push_back(std::move(name));
            }
        } else {
            return std::nullopt;
        }
        detail::skip_space(text, at);
        if (at != text.size() || names.empty() || names.size() > 256) return std::nullopt;
        for (std::size_t i = 0; i < names.size(); ++i) {
            const auto& name = names[i];
            if (name.empty() || name.find(',') != std::string::npos ||
                std::isspace(static_cast<unsigned char>(name.front())) ||
                std::isspace(static_cast<unsigned char>(name.back()))) return std::nullopt;
            for (std::size_t j = 0; j < i; ++j) if (names[j] == name) return std::nullopt;
        }
        return names;
    } catch (...) {
        return std::nullopt;
    }
}

// 页面和采集提交统一去除逗号两侧空白，保留空字段供工作区拒绝。
inline std::vector<std::string> split_class_names(std::string_view text) {
    std::vector<std::string> names;
    for (;;) {
        const auto comma = text.find(',');
        const auto field = text.substr(0, comma);
        const auto first = field.find_first_not_of(" \t\r\n");
        const auto last = field.find_last_not_of(" \t\r\n");
        names.emplace_back(first == std::string_view::npos ? std::string_view{} :
            field.substr(first, last - first + 1));
        if (comma == std::string_view::npos) return names;
        text.remove_prefix(comma + 1);
    }
}

inline std::string join_class_names(const std::vector<std::string>& names) {
    std::string joined;
    for (const auto& name : names) {
        if (!joined.empty()) joined.push_back(',');
        joined += name;
    }
    return joined;
}

inline std::string lower_ascii_copy(std::string value) {
    for (auto& ch : value) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    return value;
}

// 仅做词法级绝对路径比较（Windows 大小写不敏感）；采集提交仍由生产门做 equivalent 与字节核验。
inline bool same_model_path(const std::string& left, const std::string& right) {
    if (left.empty() || right.empty()) return false;
    try {
        const auto a = std::filesystem::absolute(std::filesystem::u8path(left)).lexically_normal().u8string();
        const auto b = std::filesystem::absolute(std::filesystem::u8path(right)).lexically_normal().u8string();
        if (a.size() != b.size()) return false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const auto x = static_cast<unsigned char>(a[i]);
            const auto y = static_cast<unsigned char>(b[i]);
            if (std::tolower(x) != std::tolower(y)) return false;
        }
        return true;
    } catch (...) {
        return false;
    }
}

enum class LoadedSchemaState {
    UNAVAILABLE,      // Runtime 未加载模型或无 SHA-256
    NAMES_INVALID,    // 已加载模型的 names 元数据缺失或无法安全解析
    NOT_CONFIRMED,    // 三字段均一致但尚未确认
    PATH_MISMATCH,    // 确认路径与已加载模型路径不同
    HASH_MISMATCH,    // 路径相同但确认 SHA-256 与已加载模型不同
    NAMES_MISMATCH,   // 身份一致但类别顺序/名称与模型元数据不同
    MATCHED,
};

inline LoadedSchemaState loaded_schema_state(
        const std::string& schema_path, const std::string& schema_sha256,
        const std::string& class_names, bool confirmed,
        const std::string& loaded_path, const std::string& loaded_sha256,
        const std::string& loaded_names_metadata) {
    if (loaded_path.empty() || loaded_sha256.empty()) return LoadedSchemaState::UNAVAILABLE;
    const auto names = parse_model_class_names(loaded_names_metadata);
    if (!names) return LoadedSchemaState::NAMES_INVALID;
    if (!same_model_path(schema_path, loaded_path)) return LoadedSchemaState::PATH_MISMATCH;
    if (lower_ascii_copy(schema_sha256) != lower_ascii_copy(loaded_sha256)) return LoadedSchemaState::HASH_MISMATCH;
    if (split_class_names(class_names) != *names) return LoadedSchemaState::NAMES_MISMATCH;
    return confirmed ? LoadedSchemaState::MATCHED : LoadedSchemaState::NOT_CONFIRMED;
}

inline const char* loaded_schema_state_text(LoadedSchemaState state) noexcept {
    switch (state) {
        case LoadedSchemaState::UNAVAILABLE: return "Runtime 未加载模型，无法读取类别";
        case LoadedSchemaState::NAMES_INVALID: return "已加载模型缺少可安全解析的 names 元数据，请核对原训练 data.yaml";
        case LoadedSchemaState::NOT_CONFIRMED: return "类别与已加载模型一致，尚未确认";
        case LoadedSchemaState::PATH_MISMATCH: return "类别确认路径与已加载模型不同";
        case LoadedSchemaState::HASH_MISMATCH: return "类别确认 SHA-256 与已加载模型不同";
        case LoadedSchemaState::NAMES_MISMATCH: return "类别名称/顺序与已加载模型元数据不同";
        case LoadedSchemaState::MATCHED: return "类别与已加载模型一致并已确认";
    }
    return "未知状态";
}

} // namespace model_workspace

#endif
