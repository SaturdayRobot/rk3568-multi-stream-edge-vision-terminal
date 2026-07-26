/**
 * @file result_store_concurrency_test.cpp
 * @brief ResultStore 并发安全测试实现
 */

#include "pipeline/result_store_concurrency_test.h"

#include <chrono>
#include <iostream>
#include <random>

namespace pipeline {

InferenceJob ResultStoreConcurrencyTest::createTestJob(
    StreamId stream_id, InferenceTaskClass task_class, std::uint64_t frame_id) {
    InferenceJob job;
    job.stream_id = stream_id;
    job.frame_id = frame_id;
    job.capture_mono_ns = static_cast<std::int64_t>(frame_id) * 1000000;
    job.task_class = task_class;
    job.release_ns = job.capture_mono_ns;
    job.deadline_ns = job.capture_mono_ns + 150000000LL;
    job.expire_ns = job.capture_mono_ns + 300000000LL;
    job.estimated_cost_us = 15000;
    job.model_handle = 0;  // 测试用简单 handle
    job.model_generation = 1;
    return job;
}

ConcurrencyTestResult ResultStoreConcurrencyTest::testConcurrentPublish() {
    ConcurrencyTestResult result;
    result.message = "Concurrent publish test";

    ResultStore store;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    std::vector<std::uint64_t> publish_counts(config_.thread_count, 0);

    const auto start_time = std::chrono::steady_clock::now();

    // 启动发布线程
    for (std::size_t i = 0; i < config_.thread_count; ++i) {
        threads.emplace_back([this, &store, &stop, &publish_counts, i]() {
            std::random_device rd;
            std::mt19937 gen(rd());
            std::uniform_int_distribution<> stream_dis(0, 5);
            std::uniform_int_distribution<> task_dis(0, 1);

            std::uint64_t count = 0;
            for (std::size_t j = 0; !stop.load() && j < config_.operations_per_thread; ++j) {
                const auto stream_id = static_cast<StreamId>(stream_dis(gen));
                const auto task_class = task_dis(gen) == 0
                    ? InferenceTaskClass::Person : InferenceTaskClass::Ppe;
                const auto frame_id = i * config_.operations_per_thread + j;

                InferenceJob job = createTestJob(stream_id, task_class, frame_id);
                detect_result_group_t detections;
                detections.count = (j % 10);  // 模拟检测数量

                const auto status = store.publish(job, detections,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());

                if (status != ResultPublishStatus::RejectedInvalid) {
                    count++;
                }
            }
            publish_counts[i] = count;
        });
    }

    // 等待所有线程完成
    for (auto& t : threads) {
        t.join();
    }

    const auto end_time = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time).count();

    for (const auto& c : publish_counts) {
        result.publish_count += c;
    }
    result.total_operations = result.publish_count;

    // 验证结果
    const auto stats = store.statsSnapshot();
    result.passed = (stats.current > 0);  // 至少有一些记录被存储

    if (result.passed) {
        result.message += " - PASSED";
    } else {
        result.message += " - FAILED: No records stored";
    }

    return result;
}

ConcurrencyTestResult ResultStoreConcurrencyTest::testConcurrentReadWrite() {
    ConcurrencyTestResult result;
    result.message = "Concurrent read-write test";

    ResultStore store;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;

    std::uint64_t publish_count = 0;
    std::uint64_t read_count = 0;

    const auto start_time = std::chrono::steady_clock::now();

    // 启动发布线程
    threads.emplace_back([this, &store, &stop, &publish_count]() {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<> stream_dis(0, 5);
        std::uniform_int_distribution<> task_dis(0, 1);

        for (std::size_t j = 0; !stop.load() && j < config_.operations_per_thread * 2; ++j) {
            const auto stream_id = static_cast<StreamId>(stream_dis(gen));
            const auto task_class = task_dis(gen) == 0
                ? InferenceTaskClass::Person : InferenceTaskClass::Ppe;

            InferenceJob job = createTestJob(stream_id, task_class, j);
            detect_result_group_t detections;
            detections.count = (j % 10);

            const auto status = store.publish(job, detections,
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());

            if (status != ResultPublishStatus::RejectedInvalid) {
                publish_count++;
            }
            std::this_thread::yield();
        }
    });

    // 启动读取线程
    threads.emplace_back([this, &store, &stop, &read_count]() {
        std::random_device rd;
        std::mt19937 gen(rd());
        std::uniform_int_distribution<> stream_dis(0, 5);
        std::uniform_int_distribution<> task_dis(0, 1);

        for (std::size_t j = 0; !stop.load() && j < config_.operations_per_thread * 2; ++j) {
            const auto stream_id = static_cast<StreamId>(stream_dis(gen));
            const auto task_class = task_dis(gen) == 0
                ? InferenceTaskClass::Person : InferenceTaskClass::Ppe;

            auto record = store.latest(stream_id, task_class, 0, 1);
            read_count++;
            std::this_thread::yield();
        }
    });

    // 等待所有线程完成
    for (auto& t : threads) {
        t.join();
    }
    stop.store(true);

    const auto end_time = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time).count();

    result.publish_count = publish_count;
    result.latest_count = read_count;
    result.total_operations = publish_count + read_count;

    // 验证结果：无崩溃即为通过
    result.passed = true;
    result.message += " - PASSED (" + std::to_string(publish_count) +
                     " publishes, " + std::to_string(read_count) + " reads)";

    return result;
}

ConcurrencyTestResult ResultStoreConcurrencyTest::testConcurrentClear() {
    ConcurrencyTestResult result;
    result.message = "Concurrent clear test";

    ResultStore store;
    std::atomic<bool> running{true};
    std::uint64_t publish_count = 0;
    std::uint64_t clear_count = 0;

    const auto start_time = std::chrono::steady_clock::now();

    // 预填充一些数据
    for (std::size_t i = 0; i < 32; ++i) {
        InferenceJob job = createTestJob(StreamId::Camera1, InferenceTaskClass::Person, i);
        detect_result_group_t detections;
        detections.count = 1;
        store.publish(job, detections, 0);
    }

    // 发布线程
    std::thread publisher([&store, &running, &publish_count]() {
        for (std::size_t i = 0; running.load(); ++i) {
            InferenceJob job = createTestJob(StreamId::Camera1, InferenceTaskClass::Person, i);
            detect_result_group_t detections;
            detections.count = 1;
            store.publish(job, detections,
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count());
            publish_count++;
        }
    });

    // 清理线程
    std::thread clearer([&store, &running, &clear_count]() {
        for (int i = 0; i < 10 && running.load(); ++i) {
            store.clear();
            clear_count++;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });

    publisher.join();
    running.store(false);
    clearer.join();

    const auto end_time = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time).count();

    result.publish_count = publish_count;
    result.clear_count = clear_count;
    result.total_operations = publish_count + clear_count;

    result.passed = true;
    result.message += " - PASSED (" + std::to_string(publish_count) +
                     " publishes, " + std::to_string(clear_count) + " clears)";

    return result;
}

ConcurrencyTestResult ResultStoreConcurrencyTest::testConcurrentOverflow() {
    ConcurrencyTestResult result;
    result.message = "Concurrent overflow test";

    ResultStore store;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    std::uint64_t publish_count = 0;

    const auto start_time = std::chrono::steady_clock::now();

    // 多个线程同时写入，触发容量溢出
    for (std::size_t i = 0; i < config_.thread_count; ++i) {
        threads.emplace_back([this, &store, &stop, &publish_count, i]() {
            for (std::size_t j = 0; !stop.load() && j < config_.operations_per_thread * 2; ++j) {
                const auto frame_id = i * config_.operations_per_thread * 2 + j;
                InferenceJob job = createTestJob(
                    StreamId::Camera1, InferenceTaskClass::Person, frame_id);
                detect_result_group_t detections;
                detections.count = 1;

                const auto status = store.publish(job, detections,
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count());

                if (status != ResultPublishStatus::RejectedInvalid) {
                    publish_count++;
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }
    stop.store(true);

    const auto end_time = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time).count();

    result.publish_count = publish_count;
    result.total_operations = publish_count;

    const auto stats = store.statsSnapshot();
    result.passed = (stats.current <= stats.capacity);  // 确保容量不超限

    if (result.passed) {
        result.message += " - PASSED (capacity: " + std::to_string(stats.current) +
                         "/" + std::to_string(stats.capacity) + ")";
    } else {
        result.message += " - FAILED: Capacity exceeded";
    }

    return result;
}

ConcurrencyTestResult ResultStoreConcurrencyTest::testMixedOperations() {
    ConcurrencyTestResult result;
    result.message = "Mixed operations stress test";

    ResultStore store;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;

    std::uint64_t publish_count = 0;
    std::uint64_t read_count = 0;
    std::uint64_t clear_count = 0;

    const auto start_time = std::chrono::steady_clock::now();

    // 混合操作：发布、读取、清理
    for (std::size_t i = 0; i < config_.thread_count; ++i) {
        threads.emplace_back([this, &store, &stop, &publish_count, i]() {
            std::random_device rd;
            std::mt19937 gen(rd());
            std::uniform_int_distribution<> op_dis(0, 9);

            for (std::size_t j = 0; !stop.load() && j < config_.operations_per_thread; ++j) {
                const auto op = op_dis(gen);

                if (op < 5) {  // 50% 发布
                    InferenceJob job = createTestJob(
                        StreamId::Camera1, InferenceTaskClass::Person,
                        i * config_.operations_per_thread + j);
                    detect_result_group_t detections;
                    detections.count = 1;
                    store.publish(job, detections,
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count());
                    publish_count++;
                } else if (op < 8) {  // 30% 读取
                    store.latest(StreamId::Camera1, InferenceTaskClass::Person, 0, 1);
                    read_count++;
                } else {  // 20% 清理单流
                    store.clearStream(StreamId::Camera1);
                    clear_count++;
                }
            }
        });
    }

    for (auto& t : threads) {
        t.join();
    }
    stop.store(true);

    const auto end_time = std::chrono::steady_clock::now();
    result.elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        end_time - start_time).count();

    result.publish_count = publish_count;
    result.latest_count = read_count;
    result.clear_count = clear_count;
    result.total_operations = publish_count + read_count + clear_count;

    result.passed = true;
    result.message += " - PASSED (" + std::to_string(publish_count) +
                     " publishes, " + std::to_string(read_count) +
                     " reads, " + std::to_string(clear_count) + " clears)";

    return result;
}

ConcurrencyTestResult ResultStoreConcurrencyTest::runAllTests() {
    ConcurrencyTestResult overall;
    overall.message = "ResultStore concurrency test suite";

    std::vector<ConcurrencyTestResult> results;
    results.push_back(testConcurrentPublish());
    results.push_back(testConcurrentReadWrite());
    results.push_back(testConcurrentClear());
    results.push_back(testConcurrentOverflow());
    results.push_back(testMixedOperations());

    std::cout << "\n=== ResultStore Concurrency Test Results ===" << std::endl;

    bool all_passed = true;
    for (const auto& r : results) {
        std::cout << r.message << " (" << r.elapsed_ms << "ms)" << std::endl;
        if (!r.passed) all_passed = false;
        overall.total_operations += r.total_operations;
        overall.publish_count += r.publish_count;
        overall.latest_count += r.latest_count;
        overall.clear_count += r.clear_count;
    }

    overall.passed = all_passed;
    if (all_passed) {
        overall.message = "All concurrency tests PASSED";
    } else {
        overall.message = "Some concurrency tests FAILED";
    }

    return overall;
}

} // namespace pipeline
