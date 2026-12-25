#ifndef SOURCE_CONTEXT_H
#define SOURCE_CONTEXT_H

#include <cstdint>

namespace source_context {

// 轻量焦点快照契约：源端网络焦点桥接进程已移除；生产默认视为已聚焦，
// 独立单测仍可注入失焦/换代快照验证急停、扳机、压枪与对齐的失焦即停防线。
struct SourceContextSnapshot {
    bool available = false;
    bool focused = false;
    std::uint64_t session_id = 0;
    std::uint64_t sequence = 0;
    int age_ms = -1;
    std::uint64_t control_safety_epoch = 0;
};

inline SourceContextSnapshot disabled_focused_snapshot() noexcept {
    SourceContextSnapshot snapshot;
    snapshot.available = true;
    snapshot.focused = true;
    snapshot.session_id = 1;
    snapshot.sequence = 1;
    snapshot.age_ms = -1;
    snapshot.control_safety_epoch = 1;
    return snapshot;
}

} // namespace source_context
#endif
