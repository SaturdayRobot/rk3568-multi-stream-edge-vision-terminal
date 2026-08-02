/**
 * @file board_status_collector.cpp
 * @brief 板端硬件状态采集器实现
 *
 * 负责采集 RK3568 板端的各类硬件状态指标：
 * - CPU 使用率（从 /proc/stat 计算）
 * - 内存使用（从 /proc/meminfo 读取）
 * - 磁盘使用（df 命令）
 * - DMA-BUF 缓冲（从 /sys/kernel/dmabuf/heaps 读取）
 * - CMA 内存（从 /proc/meminfo）
 * - 网络状态（检查默认路由 /proc/net/route）
 * - NPU 温度（从 /sys/class/thermal 读取）
 *
 * 设计特点：
 * - 采集与报告分离（sample() 采集，toJson() 报告）
 * - 使用单调时钟避免时间回跳
 * - 异常值处理（内存为负时报告 0）
 */

#include "monitoring/board_status_collector.h"

#include <cstring>
#include <dlfcn.h>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <limits>
#include <malloc.h>
#include <sstream>
#include <string>
#include <sys/statvfs.h>

namespace {
uint64_t readUintFile(const std::filesystem::path& path) {
    std::ifstream input(path);
    uint64_t value = 0;
    input >> value;
    return value;
}

double readTemperature() {
    double maximum = -1.0;
    std::error_code error;
    const std::filesystem::path root("/sys/class/thermal");
    if (!std::filesystem::exists(root, error)) return maximum;
    for (const auto& entry : std::filesystem::directory_iterator(root, error)) {
        if (entry.path().filename().string().find("thermal_zone") != 0) continue;
        const uint64_t raw = readUintFile(entry.path() / "temp");
        const double value = raw > 1000 ? raw / 1000.0 : static_cast<double>(raw);
        if (value > -40.0 && value < 200.0 && value > maximum) maximum = value;
    }
    return maximum;
}

void readNetwork(bool& online, uint64_t& rx, uint64_t& tx) {
    online = false; rx = 0; tx = 0;
    std::error_code error;
    const std::filesystem::path root("/sys/class/net");
    if (!std::filesystem::exists(root, error)) return;
    for (const auto& entry : std::filesystem::directory_iterator(root, error)) {
        const std::string name = entry.path().filename().string();
        if (name == "lo") continue;
        std::ifstream state_file(entry.path() / "operstate");
        std::string state; state_file >> state;
        online = online || state == "up" || state == "unknown";
        rx += readUintFile(entry.path() / "statistics/rx_bytes");
        tx += readUintFile(entry.path() / "statistics/tx_bytes");
    }
}

bool readKbValue(const std::string& line, const char* expected_key, uint64_t& value) {
    std::istringstream input(line);
    std::string key;
    uint64_t parsed = 0;
    if (!(input >> key >> parsed) || key != expected_key) return false;
    value = parsed;
    return true;
}

void readProcessMemory(monitoring::BoardStatusSnapshot& result) {
    std::ifstream status("/proc/self/status");
    std::string line;
    bool status_read = false;
    while (std::getline(status, line)) {
        status_read = readKbValue(line, "VmRSS:", result.process_rss_kb) ||
                      readKbValue(line, "VmHWM:", result.process_hwm_kb) ||
                      readKbValue(line, "VmData:", result.process_data_kb) ||
                      readKbValue(line, "RssAnon:", result.process_anon_rss_kb) ||
                      status_read;
    }
    result.process_status_available = status_read;

    std::ifstream smaps("/proc/self/smaps_rollup");
    uint64_t private_clean_kb = 0;
    uint64_t private_dirty_kb = 0;
    uint64_t private_hugetlb_kb = 0;
    bool smaps_read = false;
    while (std::getline(smaps, line)) {
        smaps_read = readKbValue(line, "Pss:", result.process_pss_kb) ||
                     readKbValue(line, "Anonymous:", result.process_anonymous_kb) ||
                     readKbValue(line, "Private_Clean:", private_clean_kb) ||
                     readKbValue(line, "Private_Dirty:", private_dirty_kb) ||
                     readKbValue(line, "Private_Hugetlb:", private_hugetlb_kb) ||
                     smaps_read;
    }
    result.process_smaps_available = smaps_read;
    result.process_private_kb =
        private_clean_kb + private_dirty_kb + private_hugetlb_kb;
}

void readDmaBufStats(monitoring::BoardStatusSnapshot& result) {
    std::error_code error;
    const std::filesystem::path sysfs_root("/sys/kernel/dmabuf/buffers");
    if (std::filesystem::is_directory(sysfs_root, error)) {
        error.clear();
        bool unreadable_size = false;
        std::filesystem::directory_iterator iterator(sysfs_root, error);
        const std::filesystem::directory_iterator end;
        while (!error && iterator != end) {
            const auto entry = *iterator;
            uint64_t size = 0;
            std::ifstream size_file(entry.path() / "size");
            if (size_file >> size) {
                ++result.dmabuf_buffer_count;
                if (size <= std::numeric_limits<uint64_t>::max() -
                                result.dmabuf_total_bytes) {
                    result.dmabuf_total_bytes += size;
                }
            } else {
                unreadable_size = true;
            }
            iterator.increment(error);
        }
        result.dmabuf_available = !error && !unreadable_size;
        if (result.dmabuf_available) return;
    }

    std::ifstream debugfs("/sys/kernel/debug/dma_buf/bufinfo");
    std::string line;
    while (std::getline(debugfs, line)) {
        if (line.find("Total") == std::string::npos) continue;
        std::istringstream input(line);
        std::string token;
        uint64_t pending_number = 0;
        bool has_pending_number = false;
        bool found_count = false;
        bool found_bytes = false;
        while (input >> token) {
            while (!token.empty() &&
                   (token.back() == ',' || token.back() == ':')) {
                token.pop_back();
            }
            bool digits = !token.empty();
            for (char ch : token) {
                if (ch < '0' || ch > '9') {
                    digits = false;
                    break;
                }
            }
            if (digits) {
                try {
                    pending_number = std::stoull(token);
                    has_pending_number = true;
                } catch (...) {
                    has_pending_number = false;
                }
                continue;
            }
            if (!has_pending_number) continue;
            if (token == "objects" || token == "buffers") {
                result.dmabuf_buffer_count = pending_number;
                found_count = true;
            } else if (token == "bytes") {
                result.dmabuf_total_bytes = pending_number;
                found_bytes = true;
            }
            has_pending_number = false;
        }
        result.dmabuf_available = found_count && found_bytes;
        if (result.dmabuf_available) return;
    }
}

void readAllocatorHeap(monitoring::BoardStatusSnapshot& result) {
    using MallctlFunction =
        int (*)(const char*, void*, size_t*, void*, size_t);
    void* mallctl_symbol = dlsym(RTLD_DEFAULT, "mallctl");
    MallctlFunction mallctl_function = nullptr;
    static_assert(sizeof(mallctl_function) == sizeof(mallctl_symbol));
    std::memcpy(
        &mallctl_function, &mallctl_symbol, sizeof(mallctl_function));

    if (mallctl_function) {
        result.jemalloc_detected = true;
        uint64_t epoch = 1;
        size_t epoch_size = sizeof(epoch);
        const bool epoch_ready =
            mallctl_function(
                "epoch", &epoch, &epoch_size, &epoch, sizeof(epoch)) == 0;
        auto read_stat = [&](const char* name, uint64_t& target) {
            size_t target_size = sizeof(target);
            return mallctl_function(
                       name, &target, &target_size, nullptr, 0) == 0 &&
                   target_size == sizeof(target);
        };
        result.jemalloc_stats_available =
            epoch_ready &&
            read_stat("stats.allocated", result.jemalloc_allocated_bytes) &&
            read_stat("stats.active", result.jemalloc_active_bytes) &&
            read_stat("stats.resident", result.jemalloc_resident_bytes);
        return;
    }

    // 目标 Debian rootfs 可能仍是 glibc 2.31。mallinfo2 从 2.33 才提供，
    // 因此禁止静态引用该符号，否则交叉链接成功的二进制会在板端启动失败。
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 33)
    using Mallinfo2Function = struct mallinfo2 (*)();
    void* mallinfo2_symbol = dlsym(RTLD_DEFAULT, "mallinfo2");
    Mallinfo2Function mallinfo2_function = nullptr;
    static_assert(sizeof(mallinfo2_function) == sizeof(mallinfo2_symbol));
    std::memcpy(
        &mallinfo2_function, &mallinfo2_symbol, sizeof(mallinfo2_function));
    if (mallinfo2_function) {
        const struct mallinfo2 info = mallinfo2_function();
        result.glibc_heap_available = true;
        result.glibc_heap_counter_bits = 64;
        result.glibc_arena_bytes = static_cast<uint64_t>(info.arena);
        result.glibc_mmap_bytes = static_cast<uint64_t>(info.hblkhd);
        result.glibc_in_use_bytes = static_cast<uint64_t>(info.uordblks);
        if (result.glibc_mmap_bytes >
            std::numeric_limits<uint64_t>::max() -
                result.glibc_in_use_bytes) {
            result.glibc_heap_overflow = true;
            result.glibc_accounted_bytes =
                std::numeric_limits<uint64_t>::max();
        } else {
            result.glibc_accounted_bytes =
                result.glibc_in_use_bytes + result.glibc_mmap_bytes;
        }
        result.glibc_free_bytes = static_cast<uint64_t>(info.fordblks);
        result.glibc_releasable_bytes = static_cast<uint64_t>(info.keepcost);
        return;
    }
#endif

    using MallinfoFunction = struct mallinfo (*)();
    void* mallinfo_symbol = dlsym(RTLD_DEFAULT, "mallinfo");
    MallinfoFunction mallinfo_function = nullptr;
    static_assert(sizeof(mallinfo_function) == sizeof(mallinfo_symbol));
    std::memcpy(
        &mallinfo_function, &mallinfo_symbol, sizeof(mallinfo_function));
    if (!mallinfo_function) return;

    const struct mallinfo info = mallinfo_function();
    result.glibc_heap_counter_bits = 32;
    result.glibc_heap_overflow_possible = true;
    result.glibc_heap_overflow =
        info.arena < 0 || info.hblkhd < 0 || info.uordblks < 0 ||
        info.fordblks < 0 || info.keepcost < 0;
    if (result.glibc_heap_overflow) return;
    result.glibc_heap_available = true;
    result.glibc_arena_bytes = static_cast<uint64_t>(info.arena);
    result.glibc_mmap_bytes = static_cast<uint64_t>(info.hblkhd);
    result.glibc_in_use_bytes = static_cast<uint64_t>(info.uordblks);
    result.glibc_accounted_bytes =
        result.glibc_in_use_bytes + result.glibc_mmap_bytes;
    result.glibc_free_bytes = static_cast<uint64_t>(info.fordblks);
    result.glibc_releasable_bytes = static_cast<uint64_t>(info.keepcost);
}
}  // namespace

namespace monitoring {

std::string BoardStatusSnapshot::toJson() const {
    std::ostringstream output;
    output << std::fixed << std::setprecision(2)
           << "{\"timestamp_ms\":" << timestamp_ms
           << ",\"cpu_temperature_c\":" << cpu_temperature_c
           << ",\"cpu_usage_percent\":" << cpu_usage_percent
           << ",\"memory_usage_percent\":" << memory_usage_percent
           << ",\"memory_total_bytes\":" << memory_total_bytes
           << ",\"memory_available_bytes\":" << memory_available_bytes
           << ",\"memory_used_bytes\":" << memory_used_bytes
           << ",\"process_memory\":{\"available\":"
           << (process_status_available ? "true" : "false")
           << ",\"rss_kb\":" << process_rss_kb
           << ",\"hwm_kb\":" << process_hwm_kb
           << ",\"data_kb\":" << process_data_kb
           << ",\"anon_rss_kb\":" << process_anon_rss_kb
           << ",\"smaps_available\":"
           << (process_smaps_available ? "true" : "false")
           << ",\"pss_kb\":" << process_pss_kb
           << ",\"private_kb\":" << process_private_kb
           << ",\"anonymous_kb\":" << process_anonymous_kb << '}'
           << ",\"glibc_heap\":{\"available\":"
           << (glibc_heap_available ? "true" : "false")
           << ",\"counter_bits\":"
           << static_cast<unsigned>(glibc_heap_counter_bits)
           << ",\"overflow\":" << (glibc_heap_overflow ? "true" : "false")
           << ",\"overflow_possible\":"
           << (glibc_heap_overflow_possible ? "true" : "false")
           << ",\"source\":\""
           << (glibc_heap_counter_bits == 64
                   ? "mallinfo2"
                   : (glibc_heap_counter_bits == 32
                          ? "mallinfo_compat"
                          : "unavailable"))
           << '"'
           << ",\"arena_bytes\":" << glibc_arena_bytes
           << ",\"mmap_bytes\":" << glibc_mmap_bytes
           << ",\"in_use_bytes\":" << glibc_in_use_bytes
           << ",\"accounted_bytes\":" << glibc_accounted_bytes
           << ",\"free_bytes\":" << glibc_free_bytes
           << ",\"releasable_bytes\":" << glibc_releasable_bytes << '}'
           << ",\"allocator_backend\":\""
           << (jemalloc_detected ? "jemalloc"
                                 : (glibc_heap_available ? "glibc" : "unknown"))
           << '"'
           << ",\"jemalloc\":{\"detected\":"
           << (jemalloc_detected ? "true" : "false")
           << ",\"stats_available\":"
           << (jemalloc_stats_available ? "true" : "false")
           << ",\"allocated_bytes\":" << jemalloc_allocated_bytes
           << ",\"active_bytes\":" << jemalloc_active_bytes
           << ",\"resident_bytes\":" << jemalloc_resident_bytes << '}'
           << ",\"cma\":{\"available\":" << (cma_available ? "true" : "false")
           << ",\"total_kb\":" << cma_total_kb
           << ",\"free_kb\":" << cma_free_kb << '}'
           << ",\"dmabuf\":{\"available\":"
           << (dmabuf_available ? "true" : "false")
           << ",\"buffer_count\":" << dmabuf_buffer_count
           << ",\"total_bytes\":" << dmabuf_total_bytes << '}'
           << ",\"disk_usage_percent\":" << disk_usage_percent
           << ",\"network_online\":" << (network_online ? "true" : "false")
           << ",\"network_rx_bytes\":" << network_rx_bytes
           << ",\"network_tx_bytes\":" << network_tx_bytes
           << ",\"external_rtsp_online\":" << (external_rtsp_online ? "true" : "false")
           << ",\"imx415_online\":" << (imx415_online ? "true" : "false")
           << ",\"external_rtsp_frames\":" << external_rtsp_frames
           << ",\"imx415_frames\":" << imx415_frames
           << ",\"models\":[";
    static const char* names[] = {"coco", "fire", "ppe", "spare"};
    for (size_t i = 0; i < model_count.size(); ++i) {
        if (i) output << ',';
        output << "{\"name\":\"" << names[i] << "\",\"count\":" << model_count[i]
               << ",\"last_us\":" << model_last_us[i]
               << ",\"average_us\":" << model_average_us[i]
               << ",\"max_us\":" << model_max_us[i] << '}';
    }
    output << "]}";
    return output.str();
}

BoardStatusSnapshot BoardStatusCollector::sample(uint64_t external_frames,
                                                  bool imx415_device_online,
                                                  uint64_t imx415_frames,
                                                  const std::array<uint64_t, 4>& model_count,
                                                  const std::array<int64_t, 4>& model_last_us,
                                                  const std::array<int64_t, 4>& model_average_us,
                                                  const std::array<int64_t, 4>& model_max_us) {
    BoardStatusSnapshot result;
    result.timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    result.cpu_temperature_c = readTemperature();

    std::ifstream stat("/proc/stat");
    std::string cpu;
    uint64_t user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
    stat >> cpu >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal;
    const uint64_t idle_total = idle + iowait;
    const uint64_t total = user + nice + system + idle + iowait + irq + softirq + steal;
    const uint64_t total_delta = total - previous_cpu_total_;
    const uint64_t idle_delta = idle_total - previous_cpu_idle_;
    if (previous_cpu_total_ != 0 && total_delta > 0)
        result.cpu_usage_percent = 100.0 * static_cast<double>(total_delta - idle_delta) / total_delta;
    previous_cpu_total_ = total; previous_cpu_idle_ = idle_total;

    std::ifstream meminfo("/proc/meminfo");
    std::string line;
    uint64_t mem_total = 0;
    uint64_t mem_available = 0;
    bool cma_total_found = false;
    bool cma_free_found = false;
    while (std::getline(meminfo, line)) {
        if (readKbValue(line, "MemTotal:", mem_total)) continue;
        if (readKbValue(line, "MemAvailable:", mem_available)) continue;
        if (readKbValue(line, "CmaTotal:", result.cma_total_kb)) {
            cma_total_found = true;
            continue;
        }
        if (readKbValue(line, "CmaFree:", result.cma_free_kb)) {
            cma_free_found = true;
        }
    }
    result.cma_available = cma_total_found && cma_free_found;
    if (mem_total > 0) {
        mem_available = std::min(mem_available, mem_total);
        result.memory_total_bytes = mem_total * 1024;
        result.memory_available_bytes = mem_available * 1024;
        result.memory_used_bytes =
            result.memory_total_bytes - result.memory_available_bytes;
        result.memory_usage_percent =
            100.0 * static_cast<double>(mem_total - mem_available) / mem_total;
    }
    readProcessMemory(result);
    readAllocatorHeap(result);
    readDmaBufStats(result);

    struct statvfs disk{};
    if (::statvfs("/", &disk) == 0 && disk.f_blocks > 0)
        result.disk_usage_percent = 100.0 * static_cast<double>(disk.f_blocks - disk.f_bavail) / disk.f_blocks;

    readNetwork(result.network_online, result.network_rx_bytes, result.network_tx_bytes);
    result.external_rtsp_frames = external_frames;
    result.imx415_frames = imx415_frames;
    result.external_rtsp_online = external_frames > previous_external_frames_;
    result.imx415_online = imx415_device_online && imx415_frames > previous_imx415_frames_;
    result.model_count = model_count;
    result.model_last_us = model_last_us;
    result.model_average_us = model_average_us;
    result.model_max_us = model_max_us;
    previous_external_frames_ = external_frames;
    previous_imx415_frames_ = imx415_frames;
    return result;
}
}  // namespace monitoring
