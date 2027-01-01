#include "config/config.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <chrono>
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
int main() {
    auto path = std::filesystem::temp_directory_path() / ("xen-recoil-config-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".ini");
    try {
        AppConfig config; std::string error;
        // 本专项验证 KMBOX 压枪配置合同，不依赖便携入口的 Win32 默认。
        config.mouse.backend = MouseBackend::KMBOX_NET;
        config.mouse.kmbox_ip = "127.0.0.1";
        config.mouse.kmbox_port = 32123;
        config.mouse.kmbox_uuid = "12345678";
        config.recoil.enabled = true;
        check(!validate_app_config(config, error), "缺GSI不能启用压枪");
        config.gsi.enabled = true;
        config.recoil.sensitivity = 1.25; config.recoil.game_build = "synthetic"; config.recoil.conditions = "synthetic_standing";
        check(validate_app_config(config, error), error.c_str());
        auto missing = config;
        missing.recoil.game_build.clear(); missing.recoil.conditions.clear();
        check(validate_app_config(missing, error), "精简后不再要求填写游戏版本与适用条件");
        missing.recoil.sensitivity = 0;
        check(!validate_app_config(missing, error) && error.find("游戏灵敏度") != std::string::npos,
            "移除可选字段不放宽真实灵敏度要求");
        check(save_app_config(path.string(), config, error), error.c_str());
        AppConfig loaded;
        check(load_app_config(path.string(), loaded, error), error.c_str());
        check(loaded.recoil.enabled && loaded.gsi.enabled && loaded.recoil.sensitivity == 1.25 &&
            loaded.recoil.conditions == config.recoil.conditions, "压枪配置无GSI令牌往返");
        std::ifstream input(path); std::string text((std::istreambuf_iterator<char>(input)), {}); input.close();
        check(text.find("XEN_GSI_TOKEN") == std::string::npos, "配置不生成GSI环境变量要求");
        config.recoil.hold_virtual_key = 0x23;
        check(validate_app_config(config, error), "生产压枪忽略校准链的额外许可键");
        { std::ofstream old(path); old << "[recoil]\nhold_virtual_key=invalid\n"; }
        check(load_app_config(path.string(), loaded, error) && loaded.recoil.hold_virtual_key == 0,
            "旧额外许可不解析且归零");
        check(save_app_config(path.string(), loaded, error), error.c_str());
        { std::ifstream migrated(path); std::string bytes((std::istreambuf_iterator<char>(migrated)), {});
          const auto section = bytes.find("[recoil]");
          const auto end = bytes.find('[', section + 1);
          check(section != std::string::npos && bytes.substr(section, end - section).find("hold_virtual_key") == std::string::npos,
              "保存移除压枪额外许可"); }
        config.recoil.hold_virtual_key = 0;
        { std::ofstream old(path); old << "[recoil]\nuse_trial=invalid\ntrial_file=old.json\ninput_path=other\n"; }
        check(load_app_config(path.string(), loaded, error) && loaded.recoil.input_path == "kmbox_net",
            "旧覆盖选项停用且普通输入路径固定KMBOX");
        check(save_app_config(path.string(), loaded, error), error.c_str());
        { std::ifstream migrated(path); std::string bytes((std::istreambuf_iterator<char>(migrated)), {});
          check(bytes.find("use_trial") == std::string::npos && bytes.find("trial_file") == std::string::npos &&
              bytes.find("input_path") == std::string::npos, "保存移除旧覆盖和可编辑输入路径"); }
        { std::ofstream old(path); old << "[recoil]\nenabled=invalid\n"; }
        check(!load_app_config(path.string(), loaded, error), "坏类型不能默默转换");
        { std::ofstream old(path); old << "[ui]\nwidth=900\n"; }
        check(load_app_config(path.string(), loaded, error) && !loaded.recoil.enabled && !loaded.gsi.enabled, "旧配置关闭新模块");
        // 蹲姿自适应缩放：解析/保存/越界拦截/关闭态放行
        {
            AppConfig crouch_cfg;
            crouch_cfg.recoil.enabled = false;
            crouch_cfg.recoil.crouch_scale_enabled = true;
            crouch_cfg.recoil.crouch_scale = 0.80;
            crouch_cfg.recoil.crouch_virtual_key = 0xA2;
            check(validate_app_config(crouch_cfg, error), "压枪总开关关闭时合法蹲姿参数必须放行");
            check(save_app_config(path.string(), crouch_cfg, error), error.c_str());
            AppConfig crouch_loaded;
            check(load_app_config(path.string(), crouch_loaded, error), error.c_str());
            check(crouch_loaded.recoil.crouch_scale_enabled &&
                  std::abs(crouch_loaded.recoil.crouch_scale - 0.80) < 1e-6 &&
                  crouch_loaded.recoil.crouch_virtual_key == 0xA2,
                  "蹲姿缩放参数必须完整往返");
            crouch_cfg.recoil.crouch_scale = 0.49;
            check(!validate_app_config(crouch_cfg, error), "蹲姿缩放低于0.50必须拦截");
            crouch_cfg.recoil.crouch_scale = 1.05;
            check(!validate_app_config(crouch_cfg, error), "蹲姿缩放高于1.00必须拦截");
            crouch_cfg.recoil.crouch_scale = 0.85;
            crouch_cfg.recoil.crouch_virtual_key = 0;
            check(!validate_app_config(crouch_cfg, error), "蹲姿键码0必须拦截");
        }
        std::filesystem::remove(path);
        std::cout << "recoil_config_tests passed\n";
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
