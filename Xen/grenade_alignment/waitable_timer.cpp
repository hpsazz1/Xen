#include "grenade_alignment/waitable_timer.h"
#include "common/timing.h"

namespace grenade_alignment::detail {
void wait_high_resolution(std::chrono::microseconds duration) {
    xen::common::timing::wait_high_resolution(duration);
}
}
