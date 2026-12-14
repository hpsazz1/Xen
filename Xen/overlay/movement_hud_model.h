#ifndef MOVEMENT_HUD_MODEL_H
#define MOVEMENT_HUD_MODEL_H

#include "movement/input_motion.h"
#include "weapon/weapon_movement.h"

#include <array>
#include <chrono>
#include <cmath>
#include <string>
#include <string_view>

enum class MovementHudInputSource { NONE, MONITOR, OS_FALLBACK };

struct MovementHudInput {
    MovementHudInputSource source = MovementHudInputSource::NONE;
    // W, A, S, D, M1, M2, SHIFT, CTRL, SPACE.
    std::array<bool, 9> keys{};
    // Physical mouse left or the software trigger's left button state.
    bool fire_down = false;
    // GSI active-weapon clip decrease, used when no fire edge was observed.
    bool shot_confirmed = false;
    std::string_view weapon_id;
    std::string_view weapon_label;
};

struct MovementHudFrame {
    MovementHudInputSource source = MovementHudInputSource::NONE;
    std::array<bool, 9> keys{};
    bool horizontal_available = false;
    int horizontal_speed = 0;
    bool vertical_available = false;
    int vertical_speed = 0;
    bool walking = false;
    bool ducking = false;
    bool has_shot = false;
    bool last_shot_available = false;
    int last_shot_speed = 0;
    weapon::ShotSpeedVerdict last_shot_verdict = weapon::ShotSpeedVerdict::UNKNOWN;
    int accurate_threshold = 0;
    std::string weapon_label;
};

class MovementHudModel {
public:
    void reset() noexcept {
        motion_.reset();
        previous_keys_ = {};
        previous_keys_valid_ = false;
        pulse_until_ = {};
        have_last_time_ = false;
        have_next_display_ = false;
        displayed_horizontal_available_ = false;
        displayed_vertical_available_ = false;
        displayed_horizontal_speed_ = 0;
        displayed_vertical_speed_ = 0;
        previous_fire_down_ = false;
        previous_input_valid_ = false;
        has_shot_ = false;
        last_shot_available_ = false;
        last_shot_speed_ = 0;
        last_shot_verdict_ = weapon::ShotSpeedVerdict::UNKNOWN;
        has_last_edge_time_ = false;
        last_edge_time_ = {};
    }

    MovementHudFrame update(
            const MovementHudInput& input,
            std::chrono::steady_clock::time_point now) noexcept {
        double dt = 0.0;
        if (have_last_time_) {
            dt = std::chrono::duration<double>(now - last_time_).count();
            if (!std::isfinite(dt) || dt < 0.0) dt = 0.0;
        }
        have_last_time_ = true;
        last_time_ = now;

        const bool input_valid = input.source != MovementHudInputSource::NONE;
        const int max_speed = weapon::max_player_speed(input.weapon_id);
        movement::InputMotionInput motion_input;
        motion_input.valid = input_valid;
        motion_input.forward = input.keys[0];
        motion_input.back = input.keys[2];
        motion_input.left = input.keys[1];
        motion_input.right = input.keys[3];
        motion_input.walk = input.keys[6];
        motion_input.duck = input.keys[7];
        motion_input.jump = input.keys[8];
        motion_input.max_player_speed_u_per_s = max_speed;
        const auto motion = motion_.update(dt, motion_input);

        if (!have_next_display_ || now >= next_display_ ||
            motion.horizontal_available != displayed_horizontal_available_ ||
            motion.vertical_available != displayed_vertical_available_) {
            displayed_horizontal_available_ = motion.horizontal_available;
            displayed_vertical_available_ = motion.vertical_available;
            displayed_horizontal_speed_ = js_round(motion.horizontal_speed);
            displayed_vertical_speed_ = js_round(motion.vertical_speed);
            next_display_ = now + std::chrono::milliseconds(100);
            have_next_display_ = true;
        }

        MovementHudFrame frame;
        frame.source = input.source;
        if (input_valid) {
            for (std::size_t index = 0; index < input.keys.size(); ++index) {
                if (input.keys[index] &&
                    (!previous_keys_valid_ || !previous_keys_[index])) {
                    pulse_until_[index] = now + std::chrono::milliseconds(80);
                }
                frame.keys[index] =
                    input.keys[index] || now < pulse_until_[index];
            }
            previous_keys_ = input.keys;
            previous_keys_valid_ = true;
        } else {
            previous_keys_ = {};
            previous_keys_valid_ = false;
            pulse_until_ = {};
        }

        // A physical/software fire edge is the best local estimate of the
        // shot instant. GSI ammo confirmation covers input paths where no
        // mouse/trigger edge is visible. Suppress a confirmation that follows
        // an observed edge within the existing GSI confirmation window.
        const bool fire_edge = input_valid && previous_input_valid_ &&
            input.fire_down && !previous_fire_down_;
        if (fire_edge && weapon::accurate_speed(input.weapon_id) > 0) {
            record_shot(motion, input);
            has_last_edge_time_ = true;
            last_edge_time_ = now;
        }
        if (input.shot_confirmed) {
            const bool associated_with_edge = has_last_edge_time_ &&
                now - last_edge_time_ <= std::chrono::milliseconds(300);
            if (!associated_with_edge) record_shot(motion, input);
        }
        previous_fire_down_ = input.fire_down;
        previous_input_valid_ = input_valid;

        frame.horizontal_available = displayed_horizontal_available_;
        frame.horizontal_speed = displayed_horizontal_speed_;
        frame.vertical_available = displayed_vertical_available_;
        frame.vertical_speed = displayed_vertical_speed_;
        frame.walking = motion.walking;
        frame.ducking = motion.ducking;
        frame.has_shot = has_shot_;
        frame.last_shot_available = last_shot_available_;
        frame.last_shot_speed = last_shot_speed_;
        frame.last_shot_verdict = last_shot_verdict_;
        frame.accurate_threshold = weapon::accurate_speed(input.weapon_id);
        frame.weapon_label = std::string(input.weapon_label);
        return frame;
    }

private:
    static int js_round(double value) noexcept {
        return static_cast<int>(std::floor(value + 0.5));
    }

    void record_shot(
            const movement::InputMotionSnapshot& motion,
            const MovementHudInput& input) noexcept {
        has_shot_ = true;
        const int threshold = weapon::accurate_speed(input.weapon_id);
        if (threshold <= 0 || !motion.horizontal_available) {
            last_shot_available_ = false;
            last_shot_speed_ = 0;
            last_shot_verdict_ = weapon::ShotSpeedVerdict::UNKNOWN;
            return;
        }
        last_shot_available_ = true;
        last_shot_speed_ = js_round(motion.horizontal_speed);
        last_shot_verdict_ =
            weapon::shot_speed_verdict(motion.horizontal_speed, input.weapon_id);
    }

    movement::InputMotionEstimator motion_;
    std::array<bool, 9> previous_keys_{};
    std::array<std::chrono::steady_clock::time_point, 9> pulse_until_{};
    bool previous_keys_valid_ = false;
    bool have_last_time_ = false;
    std::chrono::steady_clock::time_point last_time_{};
    bool have_next_display_ = false;
    std::chrono::steady_clock::time_point next_display_{};
    bool displayed_horizontal_available_ = false;
    bool displayed_vertical_available_ = false;
    int displayed_horizontal_speed_ = 0;
    int displayed_vertical_speed_ = 0;
    bool previous_fire_down_ = false;
    bool previous_input_valid_ = false;
    bool has_shot_ = false;
    bool last_shot_available_ = false;
    int last_shot_speed_ = 0;
    weapon::ShotSpeedVerdict last_shot_verdict_ =
        weapon::ShotSpeedVerdict::UNKNOWN;
    bool has_last_edge_time_ = false;
    std::chrono::steady_clock::time_point last_edge_time_{};
};
#endif
