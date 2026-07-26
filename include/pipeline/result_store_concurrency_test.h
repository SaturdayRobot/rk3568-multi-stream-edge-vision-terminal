#pragma once

/**
 * @file result_store_concurrency_test.h
 * @brief ResultStore 并发安全测试
 *
 * 测试用例：
 * 1. 多线程并发 publish - 验证无数据竞争
 * 2. 并发 publish + latest - 验证读写安全
 * 3. 并发 clear + publish - 验证清理时无悬垂指针
 * 4. 容量满后并发写入 - 验证淘汰策略正确
 */

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

#include "pipeline/result_store.h"
#include "pipeline/inference_job.h"

namespace pipeline {

/**
 * @struct ConcurrencyTestConfig
 * @brief 并发测试配置
 */
struct ConcurrencyTestConfig {
    std::size_t thread_count = 4;         // 并发线程数
    std::size_t operations_per_thread = 1000;  // 每线程操作数
    std::size_t result_store_capacity = 64;     // ResultStore 容量
};

/**
 * @struct ConcurrencyTestResult
 * @brief 并发测试结果
 */
struct ConcurrencyTestResult {
    bool passed = false;
    std::string message;
    std::uint64_t total_operations = 0;
    std::uint64_t publish_count = 0;
    std::uint64_t latest_count = 0;
    std::uint64_t clear_count = 0;
    std::uint64_t elapsed_ms = 0;
};

/**
 * @class ResultStoreConcurrencyTest
 * @brief ResultStore 并发安全测试类
 */
class ResultStoreConcurrencyTest {
public:
    explicit ResultStoreConcurrencyTest(ConcurrencyTestConfig config)
        : config_(config) {}

    /**
     * @brief 运行所有并发测试
     * @return 测试结果
     */
    ConcurrencyTestResult runAllTests();

    /**
     * @brief 测试多线程并发发布
     */
    ConcurrencyTestResult testConcurrentPublish();

    /**
     * @brief 测试并发读写
     */
    ConcurrencyTestResult testConcurrentReadWrite();

    /**
     * @brief 测试并发清理
     */
    ConcurrencyTestResult testConcurrentClear();

    /**
     * @brief 测试容量满时的并发写入
     */
    ConcurrencyTestResult testConcurrentOverflow();

    /**
     * @brief 压力测试：混合操作
     */
    ConcurrencyTestResult testMixedOperations();

private:
    void runPublisherThread(ResultStore& store, std::uint64_t& publish_count,
                           std::atomic<bool>& stop);
    void runReaderThread(ResultStore& store, std::uint64_t& read_count,
                         std::atomic<bool>& stop);
    void runClearThread(ResultStore& store, std::uint64_t& clear_count,
                        std::atomic<bool>& stop);

    InferenceJob createTestJob(StreamId stream_id, InferenceTaskClass task_class,
                              std::uint64_t frame_id);

    ConcurrencyTestConfig config_;
};

} // namespace pipeline
