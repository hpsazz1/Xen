#ifndef RADAR_ANCHORS_H
#define RADAR_ANCHORS_H

#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace radar {
// 三态：-1=null（没有该数据）、0=false、1=true；null 不能当 false。
struct Anchor {
    std::string id, source, map, team, utility_type, verification, destination_name, plan_id;
    double x = 0, y = 0, z = 0;
    double yaw = 0, pitch = 0;
    bool has_angles = false;
    int spawn_slot = 0;
    int spawn_priority = -1;
    bool verified = false;
    bool valid = false;
};
struct SpawnPoint {
    int slot = 0;
    double x = 0, y = 0, z = 0;
    int samples = 0;
    bool verified = false;
    std::string confidence;
};
struct Nearby {
    std::string id, name, utility_type, source, plan_id;
    double distance_units = 0;
    double z = 0;
    int spawn_slot = 0;
    bool same_slot = false;
    bool different_layer = false;
    bool verified = false;
};
struct SpawnMatch {
    bool valid = false;
    int slot = 0;
    double distance_units = 0;
    double margin_units = 0;
    std::string confidence;
    std::string reason;
};
struct Library {
    std::vector<Anchor> anchors;
    // map -> team -> slot -> 出生点
    std::map<std::string,std::map<std::string,std::map<int,SpawnPoint>>> spawns;
    std::string error;
};

bool load_library(const std::filesystem::path& cache_root, Library& library, std::string& error);

SpawnMatch match_spawn(const Library& library, const std::string& map, const std::string& team,
                       double x, double y, double radius_units = 80.0,
                       double margin_units = 25.0);
std::vector<Nearby> find_nearby(const Library& library, const std::string& map,
                                const std::string& team, double x, double y, double z,
                                int spawn_slot, double radius_units = 150.0, int limit = 5);
}

#endif
