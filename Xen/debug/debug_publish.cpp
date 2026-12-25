#define NOMINMAX
#define WIN32_LEAN_AND_MEAN

#include <Windows.h>

#ifdef ERROR
#undef ERROR
#endif

#include "debug/debug_internal.h"

#include <filesystem>
#include <fstream>
#include <system_error>

namespace xen::debug::detail {

void set_error(std::string& output, const std::string& value) noexcept {
    try {
        output = value;
    } catch (...) {
    }
}

std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.u8string();
    return std::string(encoded.begin(), encoded.end());
}

bool write_atomically(const std::string& path,
                      const std::string& content,
                      std::string& error) noexcept {
    try {
        if (path.empty()) {
            set_error(error, "Debug 报告路径不能为空");
            return false;
        }
        // 配置与 Benchmark 传入 UTF-8；所有临时文件和 W API 路径从同一原生路径派生。
        const auto target = std::filesystem::u8path(path);
        const auto parent = target.parent_path();
        if (!parent.empty()) std::filesystem::create_directories(parent);

        std::filesystem::path temporary = target;
        temporary += ".tmp." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId()));
        {
            std::ofstream stream(temporary,
                                 std::ios::binary | std::ios::trunc);
            if (!stream) {
                set_error(error, "无法创建 Debug 报告临时文件: " +
                                  path_to_utf8(temporary));
                return false;
            }
            stream.write(content.data(),
                         static_cast<std::streamsize>(content.size()));
            stream.flush();
            // flush成功不代表关闭成功；显式关闭也使失败清理不再持有文件。
            stream.close();
            if (!stream) {
                std::error_code ignored;
                std::filesystem::remove(temporary, ignored);
                set_error(error, "Debug 报告临时文件写入失败: " +
                                  path_to_utf8(temporary));
                return false;
            }
        }
        const std::wstring source_name = temporary.wstring();
        const std::wstring target_name = target.wstring();
        if (!MoveFileExW(source_name.c_str(), target_name.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            const DWORD code = GetLastError();
            std::error_code ignored;
            std::filesystem::remove(temporary, ignored);
            set_error(error, "Debug 报告原子发布失败，Win32Error=" +
                              std::to_string(code));
            return false;
        }
        return true;
    } catch (const std::exception& exception) {
        set_error(error, std::string("Debug 报告发布异常: ") +
                          exception.what());
        return false;
    } catch (...) {
        set_error(error, "Debug 报告发布时发生未知异常");
        return false;
    }
}

struct ReportCsvRollback {
    std::filesystem::path path;
    std::wstring target_name;
    std::wstring path_name;
    bool had_previous = false;
    bool owned = false;
    bool csv_published = false;
};

DWORD restore_report_csv(ReportCsvRollback& rollback) noexcept {
    if (!rollback.csv_published) return ERROR_SUCCESS;
    if (rollback.had_previous) {
        if (!MoveFileExW(rollback.path_name.c_str(),
                         rollback.target_name.c_str(),
                         MOVEFILE_REPLACE_EXISTING |
                             MOVEFILE_WRITE_THROUGH)) {
            return GetLastError();
        }
        rollback.owned = false;
    } else if (!DeleteFileW(rollback.target_name.c_str())) {
        const DWORD win32_error = GetLastError();
        if (win32_error != ERROR_FILE_NOT_FOUND &&
            win32_error != ERROR_PATH_NOT_FOUND) {
            return win32_error;
        }
    }
    rollback.csv_published = false;
    return ERROR_SUCCESS;
}

DWORD cleanup_report_csv_rollback(ReportCsvRollback& rollback) noexcept {
    if (!rollback.owned) return ERROR_SUCCESS;
    if (!DeleteFileW(rollback.path_name.c_str())) {
        const DWORD win32_error = GetLastError();
        if (win32_error != ERROR_FILE_NOT_FOUND &&
            win32_error != ERROR_PATH_NOT_FOUND) {
            return win32_error;
        }
    }
    rollback.owned = false;
    return ERROR_SUCCESS;
}

bool publish_report_pair(const std::string& csv_path,
                         const std::string& csv_content,
                         const std::string& json_path,
                         const std::string& json_content,
                         std::string& error) noexcept {
    ReportCsvRollback rollback;
    try {
        const auto csv_target = std::filesystem::u8path(csv_path);
        rollback.path = csv_target;
        rollback.path += ".rollback." +
            std::to_string(static_cast<unsigned long long>(
                GetCurrentProcessId())) + "." +
            std::to_string(static_cast<unsigned long long>(GetTickCount64()));
        rollback.target_name = csv_target.wstring();
        rollback.path_name = rollback.path.wstring();

        const DWORD csv_attributes =
            GetFileAttributesW(rollback.target_name.c_str());
        rollback.had_previous =
            csv_attributes != INVALID_FILE_ATTRIBUTES;
        if (!rollback.had_previous) {
            const DWORD probe_error = GetLastError();
            if (probe_error != ERROR_FILE_NOT_FOUND &&
                probe_error != ERROR_PATH_NOT_FOUND) {
                set_error(error,
                          "无法检查旧 Debug CSV，Win32Error=" +
                              std::to_string(probe_error));
                return false;
            }
        } else {
            if ((csv_attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
                set_error(error, "Debug CSV 目标不能是目录");
                return false;
            }
            if (!CopyFileW(rollback.target_name.c_str(),
                           rollback.path_name.c_str(), TRUE)) {
                const DWORD copy_error = GetLastError();
                DWORD cleanup_error = ERROR_SUCCESS;
                if (copy_error != ERROR_FILE_EXISTS &&
                    copy_error != ERROR_ALREADY_EXISTS &&
                    GetFileAttributesW(rollback.path_name.c_str()) !=
                        INVALID_FILE_ATTRIBUTES &&
                    !DeleteFileW(rollback.path_name.c_str())) {
                    cleanup_error = GetLastError();
                }
                set_error(error, cleanup_error == ERROR_SUCCESS
                    ? "无法创建 Debug CSV 同目录回滚文件，Win32Error=" +
                          std::to_string(copy_error)
                    : "Debug CSV 回滚复制与清理均失败，CopyError=" +
                          std::to_string(copy_error) + ", CleanupError=" +
                          std::to_string(cleanup_error) + ", path=" +
                          path_to_utf8(rollback.path));
                return false;
            }
            rollback.owned = true;
        }

        std::string publish_error;
        if (!write_atomically(csv_path, csv_content, publish_error)) {
            const DWORD cleanup_error =
                cleanup_report_csv_rollback(rollback);
            set_error(error, cleanup_error == ERROR_SUCCESS
                ? publish_error
                : publish_error +
                      "; Debug CSV 回滚文件清理失败，Win32Error=" +
                      std::to_string(cleanup_error) + ", path=" +
                      path_to_utf8(rollback.path));
            return false;
        }
        rollback.csv_published = true;

        if (!write_atomically(json_path, json_content, publish_error)) {
            const DWORD rollback_error = restore_report_csv(rollback);
            if (rollback_error != ERROR_SUCCESS) {
                set_error(error, publish_error +
                    "; Debug CSV 回滚失败，Win32Error=" +
                    std::to_string(rollback_error) + ", path=" +
                    path_to_utf8(rollback.path));
                return false;
            }
            set_error(error, publish_error);
            return false;
        }

        // 本实现未把两个固定路径纳入同一事务。旧 CSV 只作为同卷、拒绝覆盖的
        // 回滚所有者；补偿只覆盖单写者进程内且恢复成功的第二步发布失败，不提供
        // 并发读取隔离，也不承诺进程崩溃或断电持久性。
        rollback.csv_published = false;
        const DWORD cleanup_error = cleanup_report_csv_rollback(rollback);
        if (cleanup_error != ERROR_SUCCESS) {
            set_error(error,
                      "Debug report pair 已提交，但回滚文件清理失败，Win32Error=" +
                          std::to_string(cleanup_error) + ", path=" +
                          path_to_utf8(rollback.path));
            return false;
        }
        return true;
    } catch (...) {
        const DWORD rollback_error = restore_report_csv(rollback);
        const DWORD cleanup_error = rollback_error == ERROR_SUCCESS
            ? cleanup_report_csv_rollback(rollback)
            : ERROR_SUCCESS;
        set_error(error, rollback_error != ERROR_SUCCESS
            ? "Debug report pair 发布异常且 CSV 回滚失败，Win32Error=" +
                  std::to_string(rollback_error) + ", path=" +
                  path_to_utf8(rollback.path)
            : cleanup_error != ERROR_SUCCESS
                ? "Debug report pair 发布异常且回滚文件清理失败，Win32Error=" +
                      std::to_string(cleanup_error) + ", path=" +
                      path_to_utf8(rollback.path)
                : "Debug report pair 发布时发生未知异常");
        return false;
    }
}

} // namespace xen::debug::detail
