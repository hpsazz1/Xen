#ifndef MOVEMENT_HUD_H
#define MOVEMENT_HUD_H

#include "overlay/movement_hud_model.h"

#include <memory>

// Native, topmost, click-through movement display. It is a read-only view of
// MovementHudFrame and never owns input, control output or configuration.
class MovementHud {
public:
    MovementHud();
    ~MovementHud();
    MovementHud(const MovementHud&) = delete;
    MovementHud& operator=(const MovementHud&) = delete;

    bool set_visible(bool visible) noexcept;
    void set_position(int x, int y) noexcept;
    void update(const MovementHudFrame& frame) noexcept;
    void shutdown() noexcept;
    bool failed() const noexcept;
    const char* last_error() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

#endif
