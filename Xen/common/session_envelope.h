#ifndef XEN_COMMON_SESSION_ENVELOPE_H
#define XEN_COMMON_SESSION_ENVELOPE_H

#include "common/timing.h"

#include <cstdint>
#include <string>
#include <utility>

namespace xen::common {

// 跨归档统一会话信封：用于将辅机 SessionArchive、RecoilArchive、InputTraining、
// Movement 日志与主机 XenRecorder (.sync.jsonl) 映射到同一时间轴。
struct SessionEnvelope {
    std::string run_id;
    std::string segment_id;
    std::int64_t steady_ns = 0;
    std::int64_t system_unix_ns = 0;
};

inline SessionEnvelope capture_session_envelope(
        std::string run_id, std::string segment_id = {}) noexcept {
    SessionEnvelope envelope;
    envelope.run_id = std::move(run_id);
    envelope.segment_id = std::move(segment_id);
    envelope.steady_ns = timing::steady_now_ns();
    envelope.system_unix_ns = timing::system_unix_now_ns();
    return envelope;
}

} // namespace xen::common

#endif // XEN_COMMON_SESSION_ENVELOPE_H
