// 离线视频采集入口：把已录制视频按运行时中心 ROI 送检，写出与 data_collection
// 完全同构的 session（images/*.png + samples/*.json + session.json），可直接交给
// model_workspace 的 prelabel/review/export/train 流程。
#include <detector/detector.h>
#include <nlohmann/json.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/videoio.hpp>
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {

std::string sha256_hex(const void* data, std::size_t size) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> object;
    std::vector<unsigned char> digest;
    DWORD object_size = 0, result_size = 0, digest_size = 0;
    std::string text;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return text;
    if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_size),
                          sizeof(object_size), &result_size, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&digest_size),
                          sizeof(digest_size), &result_size, 0) >= 0) {
        object.resize(object_size);
        digest.resize(digest_size);
        if (BCryptCreateHash(algorithm, &hash, object.data(), object_size, nullptr, 0, 0) >= 0 &&
            BCryptHashData(hash, static_cast<PUCHAR>(const_cast<void*>(data)),
                           static_cast<ULONG>(size), 0) >= 0 &&
            BCryptFinishHash(hash, digest.data(), digest_size, 0) >= 0) {
            static constexpr char kHex[] = "0123456789abcdef";
            text.reserve(digest_size * 2);
            for (const unsigned char byte : digest) {
                text.push_back(kHex[byte >> 4]);
                text.push_back(kHex[byte & 0x0F]);
            }
        }
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return text;
}

bool write_file(const fs::path& path, const void* data, std::size_t size) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) return false;
    output.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
    return static_cast<bool>(output);
}

std::string lower(std::string value) {
    for (char& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return value;
}

std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::string current;
    for (const char ch : text) {
        if (ch == separator) { parts.push_back(current); current.clear(); }
        else current.push_back(ch);
    }
    parts.push_back(current);
    return parts;
}

bool parse_backend(const std::string& name, BackendType& backend) {
    const auto value = lower(name);
    if (value == "cpu") backend = BackendType::CPU;
    else if (value == "cuda") backend = BackendType::CUDA;
    else if (value == "tensorrt") backend = BackendType::TENSORRT;
    else if (value == "directml") backend = BackendType::DIRECTML;
    else if (value == "openvino") backend = BackendType::OPENVINO;
    else return false;
    return true;
}

void usage() {
    std::cout <<
        "用法: xen_video_collect --model <onnx> --video <文件或目录> --output <根目录> "
        "--class-names <a,b,c,...> [--backend cpu|cuda|tensorrt|directml|openvino] "
        "[--stride N] [--max-samples N] [--conf 0.10] [--require-detections] "
        "[--start-seconds S] [--session-id ID] [--device 0]\n";
}

} // namespace

int main(int argc, char** argv) {
    std::string model, video, output, class_names_arg, backend_name = "tensorrt", session_id;
    int stride = 6, max_samples = 2000, device = 0;
    float confidence = 0.10f;
    double start_seconds = 0.0;
    double end_seconds = -1.0;
    bool require_detections = false;
    for (int index = 1; index < argc; ++index) {
        const std::string option = argv[index];
        const auto value = [&](const char* name) -> std::string {
            if (index + 1 >= argc) { std::cerr << name << " 缺少参数\n"; std::exit(2); }
            return argv[++index];
        };
        if (option == "--model") model = value("--model");
        else if (option == "--video") video = value("--video");
        else if (option == "--output") output = value("--output");
        else if (option == "--class-names") class_names_arg = value("--class-names");
        else if (option == "--backend") backend_name = value("--backend");
        else if (option == "--stride") stride = std::max(1, std::stoi(value("--stride")));
        else if (option == "--max-samples") max_samples = std::max(1, std::stoi(value("--max-samples")));
        else if (option == "--conf") confidence = std::stof(value("--conf"));
        else if (option == "--start-seconds") start_seconds = std::stod(value("--start-seconds"));
        else if (option == "--end-seconds") end_seconds = std::stod(value("--end-seconds"));
        else if (option == "--session-id") session_id = value("--session-id");
        else if (option == "--device") device = std::stoi(value("--device"));
        else if (option == "--require-detections") require_detections = true;
        else if (option == "--help" || option == "-h") { usage(); return 0; }
        else { std::cerr << "未知参数: " << option << "\n"; usage(); return 2; }
    }
    if (model.empty() || video.empty() || output.empty() || class_names_arg.empty()) {
        usage();
        return 2;
    }
    std::vector<std::string> class_names = split(class_names_arg, ',');
    for (auto& name : class_names) {
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) name.erase(name.begin());
        while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) name.pop_back();
        if (name.empty()) { std::cerr << "类别名不可为空\n"; return 2; }
    }

    DetectorConfig config;
    config.model_path = model;
    if (!parse_backend(backend_name, config.backend)) { std::cerr << "未知后端: " << backend_name << "\n"; return 2; }
    config.device_id = device;
    config.conf_threshold = confidence;
    Detector detector(config);
    if (!detector.load()) { std::cerr << "模型加载失败: " << model << "\n"; return 1; }
    const int input_width = detector.input_width();
    const int input_height = detector.input_height();
    if (input_width <= 0 || input_height <= 0) { std::cerr << "模型输入尺寸无效\n"; return 1; }

    std::vector<fs::path> videos;
    if (fs::is_directory(video)) {
        for (const auto& entry : fs::directory_iterator(video)) {
            if (!entry.is_regular_file()) continue;
            const auto ext = lower(entry.path().extension().string());
            if (ext == ".mkv" || ext == ".mp4" || ext == ".mov" || ext == ".avi") videos.push_back(entry.path());
        }
        std::sort(videos.begin(), videos.end());
    } else {
        videos.push_back(video);
    }
    if (videos.empty()) { std::cerr << "未找到视频文件\n"; return 1; }

    fs::create_directories(output);
    if (session_id.empty()) {
        const auto now = std::chrono::system_clock::now().time_since_epoch().count();
        session_id = "video-" + std::to_string(now) + "-" + std::to_string(GetCurrentProcessId());
    }
    const fs::path session = fs::absolute(output) / session_id;
    if (fs::exists(session)) { std::cerr << "session 已存在，拒绝覆盖: " << session.string() << "\n"; return 1; }
    fs::create_directories(session / "images");
    fs::create_directories(session / "samples");

    std::size_t saved = 0;
    std::size_t scanned = 0;
    for (const auto& path : videos) {
        if (saved >= static_cast<std::size_t>(max_samples)) break;
        cv::VideoCapture capture(path.string(), cv::CAP_FFMPEG);
        if (!capture.isOpened()) { std::cerr << "无法打开视频: " << path.string() << "\n"; continue; }
        const double fps = capture.get(cv::CAP_PROP_FPS);
        const std::int64_t total = static_cast<std::int64_t>(capture.get(cv::CAP_PROP_FRAME_COUNT));
        const int width = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_WIDTH));
        const int height = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_HEIGHT));
        if (start_seconds > 0.0) capture.set(cv::CAP_PROP_POS_MSEC, start_seconds * 1000.0);
        std::int64_t index = static_cast<std::int64_t>(capture.get(cv::CAP_PROP_POS_FRAMES));
        cv::Mat frame;
        while (saved < static_cast<std::size_t>(max_samples) && capture.read(frame)) {
            ++scanned;
            if (!frame.empty() && (frame.cols != width || frame.rows != height)) {
                std::cerr << "视频尺寸变化，停止: " << path.string() << "\n";
                break;
            }
            if (index % stride != 0) { ++index; continue; }
            const double seconds = fps > 1.0 ? static_cast<double>(index) / fps : 0.0;
            if (end_seconds > 0.0 && seconds > end_seconds) break;
            if (frame.cols < input_width || frame.rows < input_height) {
                std::cerr << "视频小于模型输入，跳过: " << path.string() << "\n";
                break;
            }
            cv::Mat roi = frame(cv::Rect((frame.cols - input_width) / 2,
                                         (frame.rows - input_height) / 2,
                                         input_width, input_height));
            const auto detections = detector.detect(roi);
            if (require_detections && detections.empty()) { ++index; continue; }
            std::vector<unsigned char> encoded;
            if (!cv::imencode(".png", roi, encoded)) { std::cerr << "PNG 编码失败\n"; return 1; }

            char id_buffer[32];
            std::snprintf(id_buffer, sizeof(id_buffer), "%08zu", saved);
            const std::string sample_id = id_buffer;
            const fs::path image_relative = fs::path("images") / (sample_id + ".png");
            const fs::path sample_relative = fs::path("samples") / (sample_id + ".json");
            const auto image_hash = sha256_hex(encoded.data(), encoded.size());
            if (image_hash.empty()) { std::cerr << "SHA-256 计算失败\n"; return 1; }

            Json boxes = Json::array();
            for (const auto& box : detections) {
                boxes.push_back({{"class_id", box.class_id}, {"x1", box.x1}, {"y1", box.y1},
                                 {"x2", box.x2}, {"y2", box.y2}, {"confidence", box.confidence}});
            }
            const auto steady_ns = static_cast<std::int64_t>(seconds * 1e9);
            const auto source_timestamp = static_cast<std::int64_t>(seconds * 1000.0);
            Json record = {
                {"schema_version", 1}, {"sample_id", sample_id}, {"session_id", session_id},
                {"image", image_relative.generic_string()}, {"image_sha256", image_hash},
                {"width", input_width}, {"height", input_height},
                {"sequence", static_cast<std::uint64_t>(index)},
                {"runtime_generation", 0}, {"detector_generation", 0},
                {"detection_status", "SUCCESS"}, {"reason", "offline_video"},
                {"automatic_allowed", true}, {"review_state", "PRELABELED"},
                {"detections", boxes},
                {"geometry", {{"roi_x", (width - input_width) / 2}, {"roi_y", (height - input_height) / 2},
                              {"source_width", width}, {"source_height", height},
                              {"encoded_width", width}, {"encoded_height", height},
                              {"source_pixels_per_pixel_x", 1.0}, {"source_pixels_per_pixel_y", 1.0}}},
                {"timing", {{"captured_steady_ns", steady_ns},
                            {"source_sequence", static_cast<std::uint64_t>(index)},
                            {"source_sequence_valid", true},
                            {"source_timestamp", source_timestamp}, {"source_timestamp_valid", true},
                            {"source_time_basis", "VIDEO_FILE"}, {"source_clock_status", "SYNTHETIC"}}},
                {"video", {{"file", path.filename().generic_string()}, {"fps", fps}, {"frame_index", index},
                           {"total_frames", total}}}};
            const std::string record_text = record.dump(2);
            if (!write_file(session / image_relative, encoded.data(), encoded.size()) ||
                !write_file(session / sample_relative, record_text.data(), record_text.size())) {
                std::cerr << "写入样本失败: " << sample_id << "\n";
                return 1;
            }
            ++saved;
            ++index;
            if (saved % 100 == 0) std::cout << "已保存 " << saved << " 帧\n";
        }
    }

    Json header = {
        {"schema_version", 1}, {"session_id", session_id}, {"class_names", class_names},
        {"model_path", fs::absolute(model).string()}, {"model_sha256", detector.model_sha256()},
        {"runtime_generation", 0}, {"detector_generation", 0},
        {"policy", {{"version", 3}, {"mode", "offline_video"}, {"stride", stride},
                    {"max_samples", max_samples}, {"confidence", confidence},
                    {"require_detections", require_detections}, {"start_seconds", start_seconds},
                    {"end_seconds", end_seconds}}}};
    const auto text = header.dump(2);
    if (!write_file(session / "session.json", text.data(), text.size())) {
        std::cerr << "写入 session.json 失败\n";
        return 1;
    }
    std::cout << "完成: session=" << session.string() << " samples=" << saved
              << " scanned=" << scanned << "\n";
    return saved ? 0 : 1;
}
