#include "remote/diagnostics/diagnostics_collector.h"  // 诊断收集器头文件
#include "remote/paths.h"  // 路径常量

#include <fstream>  // 文件输入输出
#include <sstream>  // 字符串流
#include <iostream>  // 标准输入输出
#include <chrono>  // 时间库
#include <iomanip>  // 流格式化
#include <sys/stat.h>  // 文件状态
#include <sys/types.h>  // POSIX类型
#include <dirent.h>  // 目录操作
#include <unistd.h>  // POSIX API
#include <libgen.h>  // 路径操作
#include <cstring>  // C字符串
#include <archive.h>  // 归档库（libarchive）
#include <archive_entry.h>  // 归档条目

namespace remote {  // 远程管理模块命名空间

// ============================================================================
// 构造函数：使用默认诊断输出目录初始化
// ============================================================================
DiagnosticsCollector::DiagnosticsCollector()  // 诊断收集器构造函数
    : output_dir_(Paths::kDiagnosticsDir) {  // 初始化输出目录为默认路径
}

// ============================================================================
// 析构函数：清理临时目录
// ============================================================================
DiagnosticsCollector::~DiagnosticsCollector() {  // 析构函数，清理临时文件
    cleanupTempDir();  // 删除临时目录
}

// ============================================================================
// 初始化：设置输出目录和设备ID
// ============================================================================
// @param output_dir 诊断包输出目录
// @param device_id 设备唯一标识符
// @return true: 初始化成功; false: 创建目录失败
bool DiagnosticsCollector::initialize(  // 初始化诊断收集器
    const std::string& output_dir,  // 输出目录路径
    const std::string& device_id  // 设备ID
) {
    output_dir_ = output_dir;  // 设置输出目录
    device_id_ = device_id;  // 设置设备ID

    // 创建输出目录
    if (mkdir(output_dir_.c_str(), 0755) != 0 && errno != EEXIST) {  // 创建目录，忽略已存在错误
        std::cerr << "DiagnosticsCollector: failed to create output dir" << std::endl;  // 输出错误日志
        return false;  // 返回失败
    }

    std::cout << "DiagnosticsCollector: initialized" << std::endl;  // 输出初始化成功日志
    return true;  // 返回成功
}

// ============================================================================
// 收集诊断包：异步收集接口
// ============================================================================
// @param include_logs 是否包含日志
// @param include_config 是否包含配置
// @param include_metrics 是否包含指标
// @param on_progress 进度回调（percent, status）
// @param on_result 结果回调（success, path, message）
void DiagnosticsCollector::collect(  // 异步收集诊断包
    bool include_logs,  // 是否收集日志
    bool include_config,  // 是否收集配置
    bool include_metrics,  // 是否收集指标
    ProgressCallback on_progress,  // 进度回调
    ResultCallback on_result  // 结果回调
) {
    std::thread([=]() {  // 在新线程中执行异步收集
        bool success = collectSync(include_logs, include_config, include_metrics, on_progress);  // 同步收集
        std::string message = success ? "Diagnostics collected successfully" : "Failed to collect diagnostics";  // 结果消息
        if (on_result) on_result(success, latest_package_.path, message);  // 调用结果回调
    }).detach();  // 分离线程，不阻塞主线程
}

// ============================================================================
// 同步收集：执行完整的诊断包收集流程
// ============================================================================
// @param include_logs 是否包含日志
// @param include_config 是否包含配置
// @param include_metrics 是否包含指标
// @param on_progress 进度回调
// @return true: 收集成功; false: 收集失败
bool DiagnosticsCollector::collectSync(  // 同步收集诊断包
    bool include_logs,  // 是否收集日志
    bool include_config,  // 是否收集配置
    bool include_metrics,  // 是否收集指标
    ProgressCallback on_progress  // 进度回调
) {
    // 创建临时目录
    if (!createTempDir()) {  // 创建临时目录用于存放收集的数据
        return false;  // 创建失败返回
    }

    int progress = 0;  // 当前进度
    // 计算每个步骤的进度增量（根据启用的选项数量动态计算）
    int step = 100 / (3 + (include_logs ? 1 : 0) + (include_config ? 1 : 0) + (include_metrics ? 1 : 0));

    // 1. 收集系统信息（CPU、内存、内核版本等）
    if (on_progress) on_progress(progress, "Collecting system info...");  // 报告进度
    if (!collectSystemInfo(temp_dir_)) {  // 收集系统信息到临时目录
        return false;  // 收集失败返回
    }
    progress += step;  // 更新进度

    // 2. 收集应用信息（设备信息、进程列表等）
    if (on_progress) on_progress(progress, "Collecting app info...");  // 报告进度
    if (!collectAppInfo(temp_dir_)) {  // 收集应用信息
        return false;  // 收集失败返回
    }
    progress += step;  // 更新进度

    // 3. 收集日志 (可选)
    if (include_logs) {  // 如果启用日志收集
        if (on_progress) on_progress(progress, "Collecting logs...");  // 报告进度
        collectLogs(temp_dir_);  // 收集应用日志
        progress += step;  // 更新进度
    }

    // 4. 收集配置 (可选)
    if (include_config) {  // 如果启用配置收集
        if (on_progress) on_progress(progress, "Collecting config...");  // 报告进度
        collectConfig(temp_dir_);  // 收集配置文件
        progress += step;  // 更新进度
    }

    // 5. 收集指标 (可选)
    if (include_metrics) {  // 如果启用指标收集
        if (on_progress) on_progress(progress, "Collecting metrics...");  // 报告进度
        collectMetrics(temp_dir_);  // 收集运行时指标
        progress += step;  // 更新进度
    }

    // 6. 打包成 tar.gz 归档
    if (on_progress) on_progress(95, "Creating archive...");  // 报告进度

    // 生成文件名：diag_{device_id}_{timestamp}.tar.gz
    auto now = std::chrono::system_clock::now();  // 获取当前时间
    auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();  // 转换为时间戳
    std::ostringstream filename;  // 文件名流
    filename << "diag_" << device_id_ << "_" << std::hex << timestamp << ".tar.gz";  // 十六进制时间戳

    std::string output_path = output_dir_ + "/" + filename.str();  // 完整输出路径

    if (!createArchive(temp_dir_, output_path)) {  // 创建tar.gz归档
        std::cerr << "DiagnosticsCollector: failed to create archive" << std::endl;  // 输出错误
        return false;  // 创建失败返回
    }

    // 更新最新包信息
    latest_package_.path = output_path;  // 设置包路径
    latest_package_.device_id = device_id_;  // 设置设备ID
    latest_package_.created_at = timestamp * 1000;  // 设置创建时间（毫秒）
    latest_package_.app_version = app_version_;  // 设置应用版本

    struct stat st;  // 文件状态结构
    if (stat(output_path.c_str(), &st) == 0) {  // 获取文件状态
        latest_package_.size_bytes = st.st_size;  // 设置文件大小
    }

    // 清理临时目录
    cleanupTempDir();  // 删除临时目录

    if (on_progress) on_progress(100, "Diagnostics collected");  // 报告完成
    return true;  // 返回成功
}

// ============================================================================
// 获取最新诊断包：返回最近一次收集的诊断包信息
// ============================================================================
// @return 诊断包信息结构
DiagnosticsCollector::DiagnosticPackage DiagnosticsCollector::getLatestPackage() const {  // 获取最新诊断包
    return latest_package_;  // 返回最新包信息
}

// ============================================================================
// 列出诊断包：列出输出目录中的所有诊断包
// ============================================================================
// @param max_count 最大返回数量
// @return 诊断包列表（按时间倒序）
std::vector<DiagnosticsCollector::DiagnosticPackage> DiagnosticsCollector::listPackages(  // 列出诊断包
    size_t max_count  // 最大返回数量
) const {
    std::vector<DiagnosticPackage> packages;  // 诊断包列表
    DIR* dir = opendir(output_dir_.c_str());  // 打开输出目录
    if (!dir) return packages;  // 打开失败返回空列表

    struct dirent* entry;  // 目录项结构
    while ((entry = readdir(dir)) != nullptr) {  // 遍历目录项
        std::string name = entry->d_name;  // 获取文件名
        // 检查是否是诊断包文件（diag_xxx_timestamp.tar.gz）
        if (name.find("diag_") == 0 && name.find(".tar.gz") != std::string::npos) {
            std::string path = output_dir_ + "/" + name;  // 完整路径
            struct stat st;  // 文件状态
            if (stat(path.c_str(), &st) == 0) {  // 获取文件状态成功
                DiagnosticPackage pkg;  // 创建诊断包结构
                pkg.path = path;  // 设置路径
                pkg.size_bytes = st.st_size;  // 设置大小
                pkg.created_at = st.st_mtime * 1000;  // 设置创建时间
                packages.push_back(pkg);  // 添加到列表
            }
        }
    }
    closedir(dir);  // 关闭目录

    // 按时间排序 (最新的在前)
    std::sort(packages.begin(), packages.end(), [](const auto& a, const auto& b) {  // 按时间倒序排序
        return a.created_at > b.created_at;  // 新的在前
    });

    if (packages.size() > max_count) {  // 限制返回数量
        packages.resize(max_count);  // 截断列表
    }

    return packages;  // 返回诊断包列表
}

// ============================================================================
// 清理旧诊断包：删除多余的诊断包，保留最新的N个
// ============================================================================
// @param keep_count 保留的诊断包数量
void DiagnosticsCollector::cleanupOldPackages(  // 清理旧诊断包
    int keep_count  // 保留数量
) {
    auto packages = listPackages(1000);  // 获取所有包（最多1000个）
    if (packages.size() <= static_cast<size_t>(keep_count)) {  // 数量未超过保留数
        return;  // 无需清理
    }

    // 删除多余的包（从第keep_count个开始删除）
    for (size_t i = keep_count; i < packages.size(); ++i) {  // 遍历需要删除的包
        unlink(packages[i].path.c_str());  // 删除文件
    }
}

// ============================================================================
// 获取设备信息：生成设备基本信息文本
// ============================================================================
// @return 设备信息字符串
std::string DiagnosticsCollector::getDeviceInfo() const {  // 获取设备信息
    std::ostringstream oss;  // 字符串流
    oss << "Device ID: " << device_id_ << "\n";  // 设备ID
    oss << "Platform: RK3568\n";  // 平台信息
    oss << "App Version: " << app_version_ << "\n";  // 应用版本
    return oss.str();  // 返回设备信息字符串
}

// ============================================================================
// 获取系统信息：收集CPU、内存、内核版本等信息
// ============================================================================
// @return 系统信息字符串
std::string DiagnosticsCollector::getSystemInfo() const {  // 获取系统信息
    std::ostringstream oss;  // 字符串流

    // CPU信息
    oss << "=== CPU Info ===\n";  // CPU信息标题
    std::ifstream cpuinfo("/proc/cpuinfo");  // 打开CPU信息文件
    if (cpuinfo.is_open()) {  // 文件存在
        oss << cpuinfo.rdbuf();  // 读取并写入输出
        cpuinfo.close();  // 关闭文件
    }

    // 内存信息
    oss << "\n=== Memory Info ===\n";  // 内存信息标题
    std::ifstream meminfo("/proc/meminfo");  // 打开内存信息文件
    if (meminfo.is_open()) {  // 文件存在
        oss << meminfo.rdbuf();  // 读取并写入输出
        meminfo.close();  // 关闭文件
    }

    // 版本信息
    oss << "\n=== Kernel Version ===\n";  // 内核版本标题
    std::ifstream version("/proc/version");  // 打开版本文件
    if (version.is_open()) {  // 文件存在
        oss << version.rdbuf();  // 读取并写入输出
        version.close();  // 关闭文件
    }

    return oss.str();  // 返回系统信息字符串
}

// ============================================================================
// 获取应用日志：读取应用日志文件和journalctl输出
// ============================================================================
// @param max_lines 最大读取行数
// @return 日志内容字符串
std::string DiagnosticsCollector::getAppLogs(  // 获取应用日志
    int max_lines  // 最大行数
) const {
    std::ostringstream oss;  // 字符串流
    oss << "=== Application Logs (last " << max_lines << " lines) ===\n";  // 日志标题

    // 尝试常见的日志文件路径
    std::vector<std::string> log_files = {  // 日志文件路径列表
        "/userdata/rk3568_inspection_terminal/logs/app.log",  // 应用日志
        "/var/log/rk3568_inspection_terminal.log",  // 系统日志
        "/tmp/app.log"  // 临时日志
    };

    for (const auto& log_file : log_files) {  // 遍历日志文件
        std::ifstream ifs(log_file);  // 打开文件
        if (!ifs.is_open()) continue;  // 文件不存在则跳过

        oss << "\n--- " << log_file << " ---\n";  // 文件分隔标题

        // 读取所有行
        std::vector<std::string> lines;  // 行列表
        std::string line;  // 单行内容
        while (std::getline(ifs, line)) {  // 逐行读取
            lines.push_back(line);  // 添加到列表
        }
        ifs.close();  // 关闭文件

        // 取最后 max_lines 行
        int start = std::max(0, static_cast<int>(lines.size()) - max_lines);  // 计算起始位置
        for (size_t i = start; i < lines.size(); ++i) {  // 遍历最后N行
            oss << lines[i] << "\n";  // 写入输出
        }
    }

    // journalctl 输出 (如果有 systemd)
    FILE* pipe = popen("journalctl -n 100 --no-pager 2>/dev/null", "r");  // 执行journalctl命令
    if (pipe) {  // 命令执行成功
        oss << "\n--- journalctl (last 100 lines) ---\n";  // 分隔标题
        char buffer[512];  // 缓冲区
        int count = 0;  // 行计数器
        while (fgets(buffer, sizeof(buffer), pipe) && count < max_lines) {  // 读取输出
            oss << buffer;  // 写入输出
            count++;  // 更新计数器
        }
        pclose(pipe);  // 关闭管道
    }

    return oss.str();  // 返回日志内容
}

// ============================================================================
// 获取配置内容：读取当前配置文件内容
// ============================================================================
// @return 配置内容字符串
std::string DiagnosticsCollector::getConfigContent() const {  // 获取配置内容
    std::ostringstream oss;  // 字符串流
    oss << "=== Current Configuration ===\n";  // 配置标题

    std::ifstream ifs(Paths::kConfigFile);  // 打开配置文件
    if (ifs.is_open()) {  // 文件存在
        oss << ifs.rdbuf();  // 读取全部内容
        ifs.close();  // 关闭文件
    } else {
        oss << "(Config file not found)\n";  // 文件不存在提示
    }

    return oss.str();  // 返回配置内容
}

// ============================================================================
// 获取运行时指标：收集uptime、负载、磁盘使用等信息
// ============================================================================
// @return 运行时指标字符串
std::string DiagnosticsCollector::getRuntimeMetrics() const {  // 获取运行时指标
    std::ostringstream oss;  // 字符串流
    oss << "=== Runtime Metrics ===\n";  // 指标标题

    // uptime：系统运行时间
    std::ifstream uptime("/proc/uptime");  // 打开uptime文件
    if (uptime.is_open()) {  // 文件存在
        double up, idle;  // 运行时间和空闲时间
        uptime >> up >> idle;  // 解析数据
        oss << "Uptime: " << static_cast<int>(up) << " seconds\n";  // 输出运行时间
        uptime.close();  // 关闭文件
    }

    // load average：系统负载
    std::ifstream loadavg("/proc/loadavg");  // 打开负载文件
    if (loadavg.is_open()) {  // 文件存在
        oss << "Load Average: " << loadavg.rdbuf();  // 输出负载信息
        loadavg.close();  // 关闭文件
    }

    // disk usage：磁盘使用情况
    FILE* df = popen("df -h /userdata 2>/dev/null", "r");  // 执行df命令
    if (df) {  // 命令执行成功
        oss << "\nDisk Usage:\n";  // 磁盘使用标题
        char buffer[256];  // 缓冲区
        while (fgets(buffer, sizeof(buffer), df)) {  // 读取输出
            oss << buffer;  // 写入输出
        }
        pclose(df);  // 关闭管道
    }

    return oss.str();  // 返回指标字符串
}

// ============================================================================
// 创建临时目录：用于存放收集的诊断数据
// ============================================================================
// @return true: 创建成功; false: 创建失败
bool DiagnosticsCollector::createTempDir() {  // 创建临时目录
    auto now = std::chrono::system_clock::now();  // 获取当前时间
    auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();  // 转换为时间戳

    std::ostringstream path;  // 路径流
    path << "/tmp/diag_" << device_id_ << "_" << std::hex << timestamp;  // 生成临时目录路径

    temp_dir_ = path.str();  // 保存临时目录路径

    if (mkdir(temp_dir_.c_str(), 0755) != 0) {  // 创建目录
        std::cerr << "DiagnosticsCollector: failed to create temp dir: " << temp_dir_ << std::endl;  // 输出错误
        return false;  // 创建失败返回
    }

    return true;  // 创建成功返回
}

// ============================================================================
// 收集系统信息：将系统信息写入文件
// ============================================================================
// @param dir 输出目录
// @return true: 成功; false: 失败
bool DiagnosticsCollector::collectSystemInfo(  // 收集系统信息
    const std::string& dir  // 输出目录
) {
    std::string output = dir + "/system_info.txt";  // 输出文件路径
    std::ofstream ofs(output);  // 打开输出文件
    if (!ofs.is_open()) return false;  // 打开失败返回

    ofs << getSystemInfo();  // 写入系统信息
    ofs.close();  // 关闭文件
    return true;  // 返回成功
}

// ============================================================================
// 收集应用信息：将应用信息写入文件
// ============================================================================
// @param dir 输出目录
// @return true: 成功; false: 失败
bool DiagnosticsCollector::collectAppInfo(  // 收集应用信息
    const std::string& dir  // 输出目录
) {
    std::string output = dir + "/app_info.txt";  // 输出文件路径
    std::ofstream ofs(output);  // 打开输出文件
    if (!ofs.is_open()) return false;  // 打开失败返回

    ofs << getDeviceInfo() << "\n";  // 写入设备信息
    ofs << "\n=== Process Info ===\n";  // 进程信息标题

    // 进程信息：查找相关进程
    FILE* ps = popen("ps aux 2>/dev/null | grep -E '(rk_video|rknn|mpp|rga)' | grep -v grep", "r");  // 执行ps命令
    if (ps) {  // 命令执行成功
        char buffer[512];  // 缓冲区
        while (fgets(buffer, sizeof(buffer), ps)) {  // 读取输出
            ofs << buffer;  // 写入文件
        }
        pclose(ps);  // 关闭管道
    }

    ofs.close();  // 关闭文件
    return true;  // 返回成功
}

// ============================================================================
// 收集日志：将应用日志写入文件
// ============================================================================
// @param dir 输出目录
// @return true: 成功; false: 失败
bool DiagnosticsCollector::collectLogs(  // 收集日志
    const std::string& dir  // 输出目录
) {
    std::string output = dir + "/app_logs.txt";  // 输出文件路径
    std::ofstream ofs(output);  // 打开输出文件
    if (!ofs.is_open()) return false;  // 打开失败返回

    ofs << getAppLogs(500);  // 写入最近500行日志
    ofs.close();  // 关闭文件
    return true;  // 返回成功
}

// ============================================================================
// 收集配置：将配置文件复制到输出目录
// ============================================================================
// @param dir 输出目录
// @return true: 成功; false: 失败
bool DiagnosticsCollector::collectConfig(  // 收集配置
    const std::string& dir  // 输出目录
) {
    std::string output = dir + "/config.ini";  // 输出文件路径
    std::ifstream ifs(Paths::kConfigFile);  // 打开源配置文件
    if (!ifs.is_open()) return false;  // 打开失败返回

    std::ofstream ofs(output);  // 打开输出文件
    if (!ofs.is_open()) return false;  // 打开失败返回

    ofs << ifs.rdbuf();  // 复制配置内容
    ifs.close();  // 关闭源文件
    ofs.close();  // 关闭输出文件
    return true;  // 返回成功
}

// ============================================================================
// 收集指标：将运行时指标写入文件
// ============================================================================
// @param dir 输出目录
// @return true: 成功; false: 失败
bool DiagnosticsCollector::collectMetrics(  // 收集指标
    const std::string& dir  // 输出目录
) {
    std::string output = dir + "/metrics.txt";  // 输出文件路径
    std::ofstream ofs(output);  // 打开输出文件
    if (!ofs.is_open()) return false;  // 打开失败返回

    ofs << getRuntimeMetrics();  // 写入运行时指标
    ofs.close();  // 关闭文件

    // 模型信息
    std::string model_info = dir + "/models.txt";  // 模型信息文件路径
    std::ofstream mfs(model_info);  // 打开模型信息文件
    if (mfs.is_open()) {  // 文件打开成功
        FILE* ls = popen("ls -la /userdata/rk3568_inspection_terminal/models/ 2>/dev/null", "r");  // 列出模型目录
        if (ls) {  // 命令执行成功
            char buffer[512];  // 缓冲区
            while (fgets(buffer, sizeof(buffer), ls)) {  // 读取输出
                mfs << buffer;  // 写入文件
            }
            pclose(ls);  // 关闭管道
        }
        mfs.close();  // 关闭文件
    }

    return true;  // 返回成功
}

// ============================================================================
// 收集模型信息：将模型文件列表写入文件
// ============================================================================
// @param dir 输出目录
// @return true: 成功; false: 失败
bool DiagnosticsCollector::collectModelInfo(  // 收集模型信息
    const std::string& dir  // 输出目录
) {
    std::string model_dir = dir + "/models";  // 模型目录路径
    if (mkdir(model_dir.c_str(), 0755) != 0 && errno != EEXIST) return false;  // 创建目录

    // 复制模型文件信息 (不复制实际文件)
    std::string output = model_dir + "/model_list.txt";  // 输出文件路径
    FILE* ls = popen("find /userdata/rk3568_inspection_terminal/models -name '*.rknn' -exec ls -la {} \\; 2>/dev/null", "r");  // 查找rknn文件
    if (!ls) return false;  // 命令执行失败返回

    std::ofstream ofs(output);  // 打开输出文件
    if (!ofs.is_open()) {  // 打开失败
        pclose(ls);  // 关闭管道
        return false;  // 返回失败
    }

    char buffer[512];  // 缓冲区
    while (fgets(buffer, sizeof(buffer), ls)) {  // 读取输出
        ofs << buffer;  // 写入文件
    }
    pclose(ls);  // 关闭管道
    ofs.close();  // 关闭文件

    return true;  // 返回成功
}

// ============================================================================
// 打包：使用tar命令将临时目录打包成tar.gz
// ============================================================================
// @param dir 待打包的目录
// @param output_path 输出归档文件路径
// @return true: 打包成功; false: 打包失败
bool DiagnosticsCollector::createArchive(  // 创建归档
    const std::string& dir,  // 源目录
    const std::string& output_path  // 输出路径
) {
    // 使用 tar 命令打包
    std::string cmd = "tar -czf " + output_path + " -C " + dir + " . 2>/dev/null";  // tar命令
    int ret = system(cmd.c_str());  // 执行命令
    return ret == 0;  // 返回执行结果
}

// ============================================================================
// 清理临时目录：递归删除临时目录
// ============================================================================
void DiagnosticsCollector::cleanupTempDir() {  // 清理临时目录
    if (temp_dir_.empty()) return;  // 目录为空则返回

    std::string cmd = "rm -rf " + temp_dir_;  // 删除命令
    system(cmd.c_str());  // 执行删除
    temp_dir_.clear();  // 清空路径变量
}

// ============================================================================
// 执行命令：执行shell命令并返回输出
// ============================================================================
// @param cmd 待执行的命令
// @return 命令输出字符串
std::string DiagnosticsCollector::execCommand(  // 执行命令
    const std::string& cmd  // 命令字符串
) const {
    FILE* pipe = popen(cmd.c_str(), "r");  // 打开管道
    if (!pipe) return "";  // 执行失败返回空

    std::ostringstream oss;  // 字符串流
    char buffer[256];  // 缓冲区
    while (fgets(buffer, sizeof(buffer), pipe)) {  // 读取输出
        oss << buffer;  // 写入流
    }
    pclose(pipe);  // 关闭管道
    return oss.str();  // 返回输出
}

} // namespace remote  // 结束远程管理命名空间
