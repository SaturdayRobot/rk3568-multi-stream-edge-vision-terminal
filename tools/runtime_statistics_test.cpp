#include "monitoring/runtime_statistics.h"
#include "monitoring/pipeline_metrics.h"

#include <cassert>
#include <cstdint>
#include <thread>
#include <vector>

namespace {

void testAtomicCounterSetAndConcurrentAdd() {
    monitoring::AtomicCounter counter;
    counter.set(7);

    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
        workers.emplace_back([&counter]() {
            for (int n = 0; n < 1000; ++n) {
                counter.inc();
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }

    assert(counter.value() == 4007);
}

void testQueueAndPoolSnapshots() {
    monitoring::QueueStats queue;
    queue.set_capacity(4);
    queue.set_depth(3);
    queue.set_exhausted_count(5);

    const auto queue_snapshot = queue.snapshot();
    assert(queue_snapshot.capacity == 4);
    assert(queue_snapshot.depth == 3);
    assert(queue_snapshot.exhausted_count == 5);
    assert(queue_snapshot.utilization() == 75.0);

    monitoring::PoolStats pool;
    pool.set_capacity(16);
    pool.set_in_use(6);
    pool.set_high_watermark(9);
    pool.set_exhausted_count(2);

    const auto pool_snapshot = pool.snapshot();
    assert(pool_snapshot.capacity == 16);
    assert(pool_snapshot.in_use == 6);
    assert(pool_snapshot.available() == 10);
    assert(pool_snapshot.high_watermark == 9);
    assert(pool_snapshot.exhausted_count == 2);
    assert(pool_snapshot.utilization() == 37.5);
}

void testStreamLoaderSnapshotComposition() {
    monitoring::StreamLoaderStats stats;
    stats.ready_queue.set_capacity(4);
    stats.ready_queue.set_depth(2);
    stats.ready_queue.set_exhausted_count(3);
    stats.descriptor_pool.set_capacity(16);
    stats.descriptor_pool.set_in_use(5);
    stats.descriptor_pool.set_high_watermark(8);
    stats.descriptor_pool.set_exhausted_count(4);
    stats.dropped_latency.set(6);
    stats.buffer.update(1001, 100, 12);

    const auto snapshot = stats.snapshot();
    assert(snapshot.ready_queue.depth == 2);
    assert(snapshot.descriptor_pool.in_use == 5);
    assert(snapshot.descriptor_pool.high_watermark == 8);
    assert(snapshot.dropped_latency == 6);
    assert(snapshot.dropped_total() == 13);
    assert(snapshot.buffer.usage_bytes == 1001);
    assert(snapshot.buffer.frame_size_bytes == 100);
    assert(snapshot.buffer.frame_limit == 12);
    assert(snapshot.buffer.allocated_frames == 11);
}

void testLatencyRuntimeAndSnapshotSeparation() {
    monitoring::LatencyStats stats;
    stats.record(100);
    stats.record(300);

    const auto snapshot = stats.snapshot();
    assert(snapshot.count == 2);
    assert(snapshot.last_us == 300);
    assert(snapshot.min_us == 100);
    assert(snapshot.max_us == 300);
    assert(snapshot.sum_us == 400);
    assert(snapshot.high_watermark_us == 300);
    assert(snapshot.avg_us == 200.0);

    stats.reset();
    const auto reset_snapshot = stats.snapshot();
    assert(reset_snapshot.count == 0);
    assert(reset_snapshot.min_us == 0);
    assert(reset_snapshot.max_us == 0);
    assert(reset_snapshot.high_watermark_us == 0);
}

void testWorkerStatsReset() {
    monitoring::WorkerStats stats;
    stats.submitted.inc();
    stats.executed.inc();
    stats.execution_failures.inc();
    stats.published.inc();
    stats.publish_rejections.inc();
    stats.success_rate.record_failure();

    stats.reset();
    assert(stats.submitted.value() == 0);
    assert(stats.executed.value() == 0);
    assert(stats.execution_failures.value() == 0);
    assert(stats.published.value() == 0);
    assert(stats.publish_rejections.value() == 0);
    assert(stats.success_rate.total_count() == 0);
}

void testPipelineMetricsSnapshot() {
    pipeline::PipelineMetrics metrics("camera1");
    metrics.frames_in.add(10);
    metrics.frames_processed.add(9);
    metrics.frames_dropped.inc();
    metrics.frames_sent.add(8);
    metrics.last_inference_us.store(1234);
    metrics.last_total_us.store(5678);
    metrics.queue_depth.store(2);

    const auto snapshot = metrics.snapshot();
    assert(snapshot.frames_in == 10);
    assert(snapshot.frames_processed == 9);
    assert(snapshot.frames_dropped == 1);
    assert(snapshot.frames_sent == 8);
    assert(snapshot.last_inference_us == 1234);
    assert(snapshot.last_total_us == 5678);
    assert(snapshot.queue_depth == 2);
}

}  // namespace

int main() {
    testAtomicCounterSetAndConcurrentAdd();
    testQueueAndPoolSnapshots();
    testStreamLoaderSnapshotComposition();
    testLatencyRuntimeAndSnapshotSeparation();
    testWorkerStatsReset();
    testPipelineMetricsSnapshot();
    return 0;
}
