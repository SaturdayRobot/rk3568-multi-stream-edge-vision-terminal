#include "remote/diagnostics_collector.h"
#include "remote/paths.h"

#include <fstream>
#include <sstream>
#include <iostream>
#include <chrono>
#include <iomanip>
#include <sys/stat.h>
#include <sys/types.h>
#include <dirent.h>
#include <unistd.h>
#include <libgen.h>
#include <cstring>
#include <archive.h>
#include <archive_entry.h>

namespace remote {

// ============================================================================
// 构造函数
// ============================================================================
DiagnosticsCollector::DiagnosticsCollector()
    : output_dir_(Paths::kDiagnosticsDir) {
}

// ============================================================================
// 析构函数
// ============================================================================
DiagnosticsCollector::~DiagnosticsCollector() {
    cleanupTempDir();
}

// ============================================================================
// 初始化
// ============================================================================
bool DiagnosticsCollector::initialize(const std::string& output_dir, const std::string& device_id) {
    output_dir_ = output_dir;
    device_id_ = device_id;

    // 创建输出目录
    if (mkdir(output_dir_.c_str(), 0755) != 0 && errno != EEXIST) {
        std::cerr << "DiagnosticsCollector: failed to create output dir" << std::endl;
        return false;
    }

    std::cout << "DiagnosticsCollector: initialized" << std::endl;
    return true;
}

// ============================================================================
// 收集诊断包
// ============================================================================
void DiagnosticsCollector::collect(
    bool include_logs,
    bool include_config,
    bool include_metrics,
    ProgressCallback on_progress,
    ResultCallback on_result) {

    std::thread([=]() {
        bool success = collectSync(include_logs, include_config, include_metrics, on_progress);
        std::string message = success ? "Diagnostics collected successfully" : "Failed to collect diagnostics";
        if (on_result) on_result(success, latest_package_.path, message);
    }).detach();
}

// ============================================================================
// 同步收集
// ============================================================================
bool DiagnosticsCollector::collectSync(
    bool include_logs,
    bool include_config,
    bool include_metrics,
    ProgressCallback on_progress) {

    // 创建临时目录
    if (!createTempDir()) {
        return false;
    }

    int progress = 0;
    int step = 100 / (3 + (include_logs ? 1 : 0) + (include_config ? 1 : 0) + (include_metrics ? 1 : 0));

    // 1. 收集系统信息
    if (on_progress) on_progress(progress, "Collecting system info...");
    if (!collectSystemInfo(temp_dir_)) {
        return false;
    }
    progress += step;

    // 2. 收集应用信息
    if (on_progress) on_progress(progress, "Collecting app info...");
    if (!collectAppInfo(temp_dir_)) {
        return false;
    }
    progress += step;

    // 3. 收集日志 (可选)
    if (include_logs) {
        if (on_progress) on_progress(progress, "Collecting logs...");
        collectLogs(temp_dir_);
        progress += step;
    }

    // 4. 收集配置 (可选)
    if (include_config) {
        if (on_progress) on_progress(progress, "Collecting config...");
        collectConfig(temp_dir_);
        progress += step;
    }

    // 5. 收集指标 (可选)
    if (include_metrics) {
        if (on_progress) on_progress(progress, "Collecting metrics...");
        collectMetrics(temp_dir_);
        progress += step;
    }

    // 6. 打包
    if (on_progress) on_progress(95, "Creating archive...");

    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();
    std::ostringstream filename;
    filename << "diag_" << device_id_ << "_" << std::hex << timestamp << ".tar.gz";

    std::string output_path = output_dir_ + "/" + filename.str();

    if (!createArchive(temp_dir_, output_path)) {
        std::cerr << "DiagnosticsCollector: failed to create archive" << std::endl;
        return false;
    }

    // 更新最新包信息
    latest_package_.path = output_path;
    latest_package_.device_id = device_id_;
    latest_package_.created_at = timestamp * 1000;
    latest_package_.app_version = app_version_;

    struct stat st;
    if (stat(output_path.c_str(), &st) == 0) {
        latest_package_.size_bytes = st.st_size;
    }

    // 清理临时目录
    cleanupTempDir();

    if (on_progress) on_progress(100, "Diagnostics collected");
    return true;
}

// ============================================================================
// 获取最新诊断包
// ============================================================================
DiagnosticsCollector::DiagnosticPackage DiagnosticsCollector::getLatestPackage() const {
    return latest_package_;
}

// ============================================================================
// 列出诊断包
// ============================================================================
std::vector<DiagnosticsCollector::DiagnosticPackage> DiagnosticsCollector::listPackages(size_t max_count) const {
    std::vector<DiagnosticPackage> packages;
    DIR* dir = opendir(output_dir_.c_str());
    if (!dir) return packages;

    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        std::string name = entry->d_name;
        if (name.find("diag_") == 0 && name.find(".tar.gz") != std::string::npos) {
            std::string path = output_dir_ + "/" + name;
            struct stat st;
            if (stat(path.c_str(), &st) == 0) {
                DiagnosticPackage pkg;
                pkg.path = path;
                pkg.size_bytes = st.st_size;
                pkg.created_at = st.st_mtime * 1000;
                packages.push_back(pkg);
            }
        }
    }
    closedir(dir);

    // 按时间排序 (最新的在前)
    std::sort(packages.begin(), packages.end(), [](const auto& a, const auto& b) {
        return a.created_at > b.created_at;
    });

    if (packages.size() > max_count) {
        packages.resize(max_count);
    }

    return packages;
}

// ============================================================================
// 清理旧诊断包
// ============================================================================
void DiagnosticsCollector::cleanupOldPackages(int keep_count) {
    auto packages = listPackages(1000); // 获取所有包
    if (packages.size() <= static_cast<size_t>(keep_count)) {
        return;
    }

    // 删除多余的包
    for (size_t i = keep_count; i < packages.size(); ++i) {
        unlink(packages[i].path.c_str());
    }
}

// ============================================================================
// 获取设备信息
// ============================================================================
std::string DiagnosticsCollector::getDeviceInfo() const {
    std::ostringstream oss;
    oss << "Device ID: " << device_id_ << "\n";
    oss << "Platform: RK3568\n";
    oss << "App Version: " << app_version_ << "\n";
    return oss.str();
}

// ============================================================================
// 获取系统信息
// ============================================================================
std::string DiagnosticsCollector::getSystemInfo() const {
    std::ostringstream oss;

    // CPU信息
    oss << "=== CPU Info ===\n";
    std::ifstream cpuinfo("/proc/cpuinfo");
    if (cpuinfo.is_open()) {
        oss << cpuinfo.rdbuf();
        cpuinfo.close();
    }

    // 内存信息
    oss << "\n=== Memory Info ===\n";
    std::ifstream meminfo("/proc/meminfo");
    if (meminfo.is_open()) {
        oss << meminfo.rdbuf();
        meminfo.close();
    }

    // 版本信息
    oss << "\n=== Kernel Version ===\n";
    std::ifstream version("/proc/version");
    if (version.is_open()) {
        oss << version.rdbuf();
        version.close();
    }

    return oss.str();
}

// ============================================================================
// 获取应用日志
// ============================================================================
std::string DiagnosticsCollector::getAppLogs(int max_lines) const {
    std::ostringstream oss;
    oss << "=== Application Logs (last " << max_lines << " lines) ===\n";

    // 尝试常见的日志文件
    std::vector<std::string> log_files = {
        "/userdata/rk3568_inspection_terminal/logs/app.log",
        "/var/log/rk3568_inspection_terminal.log",
        "/tmp/app.log"
    };

    for (const auto& log_file : log_files) {
        std::ifstream ifs(log_file);
        if (!ifs.is_open()) continue;

        oss << "\n--- " << log_file << " ---\n";

        // 读取所有行
        std::vector<std::string> lines;
        std::string line;
        while (std::getline(ifs, line)) {
            lines.push_back(line);
        }
        ifs.close();

        // 取最后 max_lines 行
        int start = std::max(0, static_cast<int>(lines.size()) - max_lines);
        for (size_t i = start; i < lines.size(); ++i) {
            oss << lines[i] << "\n";
        }
    }

    // journalctl 输出 (如果有)
    FILE* pipe = popen("journalctl -n 100 --no-pager 2>/dev/null", "r");
    if (pipe) {
        oss << "\n--- journalctl (last 100 lines) ---\n";
        char buffer[512];
        int count = 0;
        while (fgets(buffer, sizeof(buffer), pipe) && count < max_lines) {
            oss << buffer;
            count++;
        }
        pclose(pipe);
    }

    return oss.str();
}

// ============================================================================
// 获取配置内容
// ============================================================================
std::string DiagnosticsCollector::getConfigContent() const {
    std::ostringstream oss;
    oss << "=== Current Configuration ===\n";

    std::ifstream ifs(Paths::kConfigFile);
    if (ifs.is_open()) {
        oss << ifs.rdbuf();
        ifs.close();
    } else {
        oss << "(Config file not found)\n";
    }

    return oss.str();
}

// ============================================================================
// 获取运行时指标
// ============================================================================
std::string DiagnosticsCollector::getRuntimeMetrics() const {
    std::ostringstream oss;
    oss << "=== Runtime Metrics ===\n";

    // uptime
    std::ifstream uptime("/proc/uptime");
    if (uptime.is_open()) {
        double up, idle;
        uptime >> up >> idle;
        oss << "Uptime: " << static_cast<int>(up) << " seconds\n";
        uptime.close();
    }

    // load average
    std::ifstream loadavg("/proc/loadavg");
    if (loadavg.is_open()) {
        oss << "Load Average: " << loadavg.rdbuf();
        loadavg.close();
    }

    // disk usage
    FILE* df = popen("df -h /userdata 2>/dev/null", "r");
    if (df) {
        oss << "\nDisk Usage:\n";
        char buffer[256];
        while (fgets(buffer, sizeof(buffer), df)) {
            oss << buffer;
        }
        pclose(df);
    }

    return oss.str();
}

// ============================================================================
// 创建临时目录
// ============================================================================
bool DiagnosticsCollector::createTempDir() {
    auto now = std::chrono::system_clock::now();
    auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

    std::ostringstream path;
    path << "/tmp/diag_" << device_id_ << "_" << std::hex << timestamp;

    temp_dir_ = path.str();

    if (mkdir(temp_dir_.c_str(), 0755) != 0) {
        std::cerr << "DiagnosticsCollector: failed to create temp dir: " << temp_dir_ << std::endl;
        return false;
    }

    return true;
}

// ============================================================================
// 收集系统信息
// ============================================================================
bool DiagnosticsCollector::collectSystemInfo(const std::string& dir) {
    std::string output = dir + "/system_info.txt";
    std::ofstream ofs(output);
    if (!ofs.is_open()) return false;

    ofs << getSystemInfo();
    ofs.close();
    return true;
}

// ============================================================================
// 收集应用信息
// ============================================================================
bool DiagnosticsCollector::collectAppInfo(const std::string& dir) {
    std::string output = dir + "/app_info.txt";
    std::ofstream ofs(output);
    if (!ofs.is_open()) return false;

    ofs << getDeviceInfo() << "\n";
    ofs << "\n=== Process Info ===\n";

    // 进程信息
    FILE* ps = popen("ps aux 2>/dev/null | grep -E '(rk_video|rknn|mpp|rga)' | grep -v grep", "r");
    if (ps) {
        char buffer[512];
        while (fgets(buffer, sizeof(buffer), ps)) {
            ofs << buffer;
        }
        pclose(ps);
    }

    ofs.close();
    return true;
}

// ============================================================================
// 收集日志
// ============================================================================
bool DiagnosticsCollector::collectLogs(const std::string& dir) {
    std::string output = dir + "/app_logs.txt";
    std::ofstream ofs(output);
    if (!ofs.is_open()) return false;

    ofs << getAppLogs(500);
    ofs.close();
    return true;
}

// ============================================================================
// 收集配置
// ============================================================================
bool DiagnosticsCollector::collectConfig(const std::string& dir) {
    std::string output = dir + "/config.ini";
    std::ifstream ifs(Paths::kConfigFile);
    if (!ifs.is_open()) return false;

    std::ofstream ofs(output);
    if (!ofs.is_open()) return false;

    ofs << ifs.rdbuf();
    ifs.close();
    ofs.close();
    return true;
}

// ============================================================================
// 收集指标
// ============================================================================
bool DiagnosticsCollector::collectMetrics(const std::string& dir) {
    std::string output = dir + "/metrics.txt";
    std::ofstream ofs(output);
    if (!ofs.is_open()) return false;

    ofs << getRuntimeMetrics();
    ofs.close();

    // 模型信息
    std::string model_info = dir + "/models.txt";
    std::ofstream mfs(model_info);
    if (mfs.is_open()) {
        FILE* ls = popen("ls -la /userdata/rk3568_inspection_terminal/models/ 2>/dev/null", "r");
        if (ls) {
            char buffer[512];
            while (fgets(buffer, sizeof(buffer), ls)) {
                mfs << buffer;
            }
            pclose(ls);
        }
        mfs.close();
    }

    return true;
}

// ============================================================================
// 收集模型信息
// ============================================================================
bool DiagnosticsCollector::collectModelInfo(const std::string& dir) {
    std::string model_dir = dir + "/models";
    if (mkdir(model_dir.c_str(), 0755) != 0 && errno != EEXIST) return false;

    // 复制模型文件信息 (不复制实际文件)
    std::string output = model_dir + "/model_list.txt";
    FILE* ls = popen("find /userdata/rk3568_inspection_terminal/models -name '*.rknn' -exec ls -la {} \\; 2>/dev/null", "r");
    if (!ls) return false;

    std::ofstream ofs(output);
    if (!ofs.is_open()) {
        pclose(ls);
        return false;
    }

    char buffer[512];
    while (fgets(buffer, sizeof(buffer), ls)) {
        ofs << buffer;
    }
    pclose(ls);
    ofs.close();

    return true;
}

// ============================================================================
// 打包
// ============================================================================
bool DiagnosticsCollector::createArchive(const std::string& dir, const std::string& output_path) {
    // 使用 tar 命令打包
    std::string cmd = "tar -czf " + output_path + " -C " + dir + " . 2>/dev/null";
    int ret = system(cmd.c_str());
    return ret == 0;
}

// ============================================================================
// 清理临时目录
// ============================================================================
void DiagnosticsCollector::cleanupTempDir() {
    if (temp_dir_.empty()) return;

    std::string cmd = "rm -rf " + temp_dir_;
    system(cmd.c_str());
    temp_dir_.clear();
}

// ============================================================================
// 执行命令
// ============================================================================
std::string DiagnosticsCollector::execCommand(const std::string& cmd) const {
    FILE* pipe = popen(cmd.c_str(), "r");
    if (!pipe) return "";

    std::ostringstream oss;
    char buffer[256];
    while (fgets(buffer, sizeof(buffer), pipe)) {
        oss << buffer;
    }
    pclose(pipe);
    return oss.str();
}

} // namespace remote
