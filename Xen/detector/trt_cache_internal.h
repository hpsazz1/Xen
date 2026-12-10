#ifndef XEN_DETECTOR_TRT_CACHE_INTERNAL_H
#define XEN_DETECTOR_TRT_CACHE_INTERNAL_H

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <string>
#include <string_view>

namespace detector::detail {

inline constexpr std::size_t kTrtEngineCachePrefixHexChars = 16;

inline std::string sha256_prefix(std::string_view sha256,
                                 std::size_t chars = kTrtEngineCachePrefixHexChars) {
    const std::size_t count = std::min(chars, sha256.size());
    std::string prefix;
    prefix.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        prefix.push_back(static_cast<char>(
            std::tolower(static_cast<unsigned char>(sha256[i]))));
    }
    return prefix;
}

// 用模型容器 SHA-256 前 16 位隔离 TensorRT engine cache 键，
// 避免同图拓扑/同 opset 的不同权重版本静默复用旧 .engine。
inline std::string trt_engine_cache_prefix_from_sha256(std::string_view sha256) {
    if (sha256.size() < kTrtEngineCachePrefixHexChars) return {};
    for (const char ch : sha256) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) return {};
    }
    std::string prefix = sha256_prefix(sha256, kTrtEngineCachePrefixHexChars);
    prefix.push_back('_');
    return prefix;
}

} // namespace detector::detail

#endif
