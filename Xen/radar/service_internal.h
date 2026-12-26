#ifndef XEN_RADAR_SERVICE_INTERNAL_H
#define XEN_RADAR_SERVICE_INTERNAL_H

#include "radar/service.h"

#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>

namespace radar::service_detail {

using Json = nlohmann::json;

struct PlayerColor {
    std::string_view name;
    cv::Vec3d bgr;
};

inline const std::array<PlayerColor, 5> kPlayerColors{{
    {"yellow", {73, 230, 230}},
    {"blue", {235, 204, 139}},
    {"green", {124, 170, 15}},
    {"orange", {45, 119, 210}},
    {"purple", {142, 22, 170}},
}};

struct BombMarker {
    cv::Point center;
    cv::Vec3d color{};
    double contrast = 0;
    bool ground = false;
};

struct SpawnEvidence {
    int best = 0, second = 0, slot = 0;
    void observe(int id, int support) {
        if (support > best) {
            second = best;
            best = support;
            slot = id;
        } else {
            second = std::max(second, support);
        }
    }
    bool distinct() const { return best >= 80 && best - second >= std::max(10, best / 10); }
};

struct DenseIdentity {
    bool dense = false;
    const PlayerColor* color = nullptr;
    cv::Point2d center{};
    int cone_slot = 0;
};

const PlayerColor* player_color(std::string_view name);
BombMarker bomb_near(const cv::Mat& frame, cv::Point origin, int range);
int spawn_color_support(const cv::Mat& frame, double x, double y, const cv::Vec3d& color);
DenseIdentity dense_identity(const cv::Mat& frame, const cv::Mat& background,
                             const std::vector<std::pair<int, cv::Point2d>>& points);
Json nearby_json(const std::vector<Nearby>& values);
Json position_fields_json(const Position& position);
bool replace_file(const std::filesystem::path& source, const std::filesystem::path& target);

} // namespace radar::service_detail

#endif // XEN_RADAR_SERVICE_INTERNAL_H
