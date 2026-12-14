#ifndef MOVEMENT_INPUT_MOTION_H
#define MOVEMENT_INPUT_MOTION_H

#include <algorithm>
#include <cmath>

namespace movement {
// Display-only input model. The ground movement order follows Source's
// friction -> accelerate -> speed clamp sequence. The normal constants are
// the server convars observed in the local setpos study (5.5/5.2/80). The
// Shift/Ctrl acceleration terms are effective fits to our 240 fps cl_showpos
// calibration; they are input-only estimates, not Valve constants or a
// policy for control output. Walk/duck modifiers reduce wishspeed; they are
// not an instantaneous velocity clamp (a key transition must be treated as
// a model-uncertain interval by any future control consumer).
inline constexpr double kInputMotionAcceleration = 5.5;
inline constexpr double kInputMotionWalkAcceleration = 6.56;
inline constexpr double kInputMotionDuckAcceleration = 6.40;
inline constexpr double kInputMotionFriction = 5.2;
inline constexpr double kInputMotionStopSpeed = 80.0;
// CS2 walk/duck weapon-speed modifiers. Crouching takes precedence over
// walking; holding both does not multiply the two modifiers.
inline constexpr double kInputMotionWalkModifier = 0.52;
inline constexpr double kInputMotionDuckModifier = 0.34;
// Match the game's 64 Hz movement step when a caller supplies a longer frame
// interval. Sub-stepping keeps the estimate independent of the render rate.
inline constexpr double kInputMotionMaxStepSeconds = 1.0 / 64.0;
// CS2 defaults referenced by the setpos HUD study; used only for the
// optional vertical estimate and validated against the map's true velocity.
inline constexpr double kJumpImpulseUnitsPerSecond = 301.993;
inline constexpr double kGravityUnitsPerSecondSquared = 800.0;

struct InputMotionInput {
    bool valid = false;
    bool forward = false, back = false, left = false, right = false;
    bool walk = false, duck = false;
    bool jump = false;
    int max_player_speed_u_per_s = 0;
};

struct InputMotionSnapshot {
    bool synchronized = false;
    bool horizontal_available = false;
    bool vertical_available = false;
    bool walking = false;
    bool ducking = false;
    double forward_speed = 0.0;
    double right_speed = 0.0;
    double horizontal_speed = 0.0;
    double vertical_speed = 0.0;
    double max_player_speed = 0.0;
    double effective_max_speed = 0.0;
};

class InputMotionEstimator {
public:
    void reset() noexcept {
        forward_speed_ = 0.0;
        right_speed_ = 0.0;
        vertical_speed_ = 0.0;
        horizontal_synchronized_ = false;
        vertical_synchronized_ = false;
        jump_held_ = false;
        grounded_ = true;
    }

    InputMotionSnapshot update(double dt_seconds, const InputMotionInput& input) noexcept {
        if (!input.valid || !std::isfinite(dt_seconds) || dt_seconds < 0.0) {
            reset();
            return snapshot(input, 0.0);
        }
        const int forward = (input.forward ? 1 : 0) - (input.back ? 1 : 0);
        const int right = (input.right ? 1 : 0) - (input.left ? 1 : 0);
        const double base_max =
            input.max_player_speed_u_per_s > 0
                ? static_cast<double>(input.max_player_speed_u_per_s)
                : 0.0;
        double effective_max = base_max;
        if (input.walk) effective_max *= kInputMotionWalkModifier;
        if (input.duck) {
            effective_max = std::min(effective_max,
                base_max * kInputMotionDuckModifier);
        }

        if (base_max <= 0.0) {
            forward_speed_ = 0.0;
            right_speed_ = 0.0;
            horizontal_synchronized_ = false;
        } else if (!horizontal_synchronized_) {
            // A healthy state needs an observed neutral input before speed can
            // be claimed; otherwise a newly attached monitor can invent a
            // standing start while keys were already held.
            if (forward == 0 && right == 0) {
                forward_speed_ = 0.0;
                right_speed_ = 0.0;
                horizontal_synchronized_ = true;
            }
        } else {
            double wish_forward = 0.0;
            double wish_right = 0.0;
            double wish_speed = 0.0;
            if ((forward != 0 || right != 0) && effective_max > 0.0) {
                const double magnitude = std::hypot(
                    static_cast<double>(forward), static_cast<double>(right));
                wish_forward = static_cast<double>(forward) / magnitude;
                wish_right = static_cast<double>(right) / magnitude;
                wish_speed = effective_max;
            }
            const double acceleration = input.duck ? kInputMotionDuckAcceleration :
                (input.walk ? kInputMotionWalkAcceleration : kInputMotionAcceleration);
            double remaining = dt_seconds;
            while (remaining > 0.0) {
                const double step =
                    std::min(remaining, kInputMotionMaxStepSeconds);
                advance_ground(wish_forward, wish_right, wish_speed,
                               base_max, acceleration, step);
                remaining -= step;
            }
        }

        if (!vertical_synchronized_) {
            if (!input.jump) {
                vertical_speed_ = 0.0;
                grounded_ = true;
                jump_held_ = false;
                vertical_synchronized_ = true;
            }
        } else {
            const bool jump_edge = input.jump && !jump_held_;
            jump_held_ = input.jump;
            if (!grounded_) {
                vertical_speed_ -= kGravityUnitsPerSecondSquared * dt_seconds;
                if (vertical_speed_ <= 0.0) {
                    vertical_speed_ = 0.0;
                    grounded_ = true;
                }
            }
            if (jump_edge && grounded_) {
                vertical_speed_ = kJumpImpulseUnitsPerSecond;
                grounded_ = false;
            }
        }
        return snapshot(input, effective_max);
    }

private:
    void advance_ground(double wish_forward, double wish_right,
                        double wish_speed, double clamp_speed,
                        double acceleration, double dt) noexcept {
        // Ground friction: apply on the whole horizontal vector, then the
        // Source Accelerate projection and the game's ground speed clamp.
        const double speed = std::hypot(forward_speed_, right_speed_);
        if (speed > 0.0) {
            const double control = std::max(speed, kInputMotionStopSpeed);
            const double newspeed = std::max(
                speed - control * kInputMotionFriction * dt, 0.0);
            const double scale = speed > 0.1 ? newspeed / speed : 0.0;
            forward_speed_ *= scale;
            right_speed_ *= scale;
        }
        if (wish_speed > 0.0) {
            const double current =
                forward_speed_ * wish_forward + right_speed_ * wish_right;
            const double add = wish_speed - current;
            if (add > 0.0) {
                const double amount = std::min(
                    acceleration * dt * wish_speed, add);
                forward_speed_ += amount * wish_forward;
                right_speed_ += amount * wish_right;
            }
        }
        const double magnitude = std::hypot(forward_speed_, right_speed_);
        if (magnitude > clamp_speed) {
            const double scale = clamp_speed / magnitude;
            forward_speed_ *= scale;
            right_speed_ *= scale;
        }
    }

    InputMotionSnapshot snapshot(
            const InputMotionInput& input, double effective_max) const noexcept {
        InputMotionSnapshot value;
        value.synchronized = horizontal_synchronized_ || vertical_synchronized_;
        value.horizontal_available =
            input.valid && input.max_player_speed_u_per_s > 0 &&
            horizontal_synchronized_;
        value.vertical_available =
            input.valid && vertical_synchronized_;
        value.walking = input.valid && input.walk;
        value.ducking = input.valid && input.duck;
        value.forward_speed = value.horizontal_available ? forward_speed_ : 0.0;
        value.right_speed = value.horizontal_available ? right_speed_ : 0.0;
        value.horizontal_speed =
            value.horizontal_available ? std::hypot(forward_speed_, right_speed_) : 0.0;
        value.vertical_speed = value.vertical_available ? vertical_speed_ : 0.0;
        value.max_player_speed = value.horizontal_available
            ? static_cast<double>(input.max_player_speed_u_per_s) : 0.0;
        value.effective_max_speed =
            value.horizontal_available ? effective_max : 0.0;
        return value;
    }

    double forward_speed_ = 0.0;
    double right_speed_ = 0.0;
    double vertical_speed_ = 0.0;
    bool horizontal_synchronized_ = false;
    bool vertical_synchronized_ = false;
    bool jump_held_ = false;
    bool grounded_ = true;
};
} // namespace movement
#endif
