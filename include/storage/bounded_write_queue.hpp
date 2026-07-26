#pragma once

#include <cstddef>
#include <limits>
#include <utility>

#include "utils/fixed_ring_buffer.hpp"

namespace data_lifecycle {

template <typename T, std::size_t MaximumCapacity>
class BoundedWriteQueue {
public:
    explicit BoundedWriteQueue(
            std::size_t capacity = MaximumCapacity,
            std::size_t max_bytes = std::numeric_limits<std::size_t>::max())
        : pending_(capacity), flushing_(capacity) {
        reset(capacity, max_bytes);
    }

    BoundedWriteQueue(const BoundedWriteQueue&) = delete;
    BoundedWriteQueue& operator=(const BoundedWriteQueue&) = delete;

    void reset(std::size_t capacity, std::size_t max_bytes) {
        capacity_ = normalizeCapacity(capacity);
        max_bytes_ = max_bytes == 0 ? 1 : max_bytes;
        pending_.resetCapacity(capacity_);
        flushing_.resetCapacity(capacity_);
        queued_bytes_ = 0;
        rejected_count_ = 0;
        rejected_bytes_ = 0;
    }

    std::size_t size() const noexcept {
        return pending_.size() + flushing_.size();
    }
    std::size_t pendingSize() const noexcept { return pending_.size(); }
    std::size_t flushSize() const noexcept { return flushing_.size(); }
    std::size_t queuedBytes() const noexcept { return queued_bytes_; }
    std::size_t capacity() const noexcept { return capacity_; }
    std::size_t maxBytes() const noexcept { return max_bytes_; }
    std::size_t rejectedCount() const noexcept { return rejected_count_; }
    std::size_t rejectedBytes() const noexcept { return rejected_bytes_; }
    bool empty() const noexcept { return size() == 0; }
    bool hasFlushBatch() const noexcept { return !flushing_.empty(); }
    const T& pendingAt(std::size_t index) const noexcept {
        return pending_[index].value;
    }

    bool canAccept(std::size_t bytes) const noexcept {
        return size() < capacity_ && !pending_.full() &&
               bytes <= max_bytes_ && queued_bytes_ <= max_bytes_ - bytes;
    }

    void reject(std::size_t bytes) noexcept {
        rejected_count_ = saturatingAdd(rejected_count_, 1);
        rejected_bytes_ = saturatingAdd(rejected_bytes_, bytes);
    }

    template <typename... Args>
    bool tryEmplace(std::size_t bytes, Args&&... args) {
        if (!canAccept(bytes)) {
            reject(bytes);
            return false;
        }
        if (!pending_.pushBack(
                Entry{T{std::forward<Args>(args)...}, bytes})) {
            reject(bytes);
            return false;
        }
        queued_bytes_ += bytes;
        return true;
    }

    bool prepareFlush(
            std::size_t max_items = std::numeric_limits<std::size_t>::max()) {
        if (!flushing_.empty()) return true;
        std::size_t moved = 0;
        while (!pending_.empty() && moved < max_items) {
            Entry entry = std::move(pending_.front());
            pending_.popFront();
            if (!flushing_.pushBack(std::move(entry))) return false;
            ++moved;
        }
        return !flushing_.empty();
    }

    T& flushAt(std::size_t index) noexcept {
        return flushing_[index].value;
    }
    const T& flushAt(std::size_t index) const noexcept {
        return flushing_[index].value;
    }

    void commitFlush() noexcept {
        while (!flushing_.empty()) {
            const std::size_t bytes = flushing_.front().bytes;
            queued_bytes_ = bytes > queued_bytes_ ? 0 : queued_bytes_ - bytes;
            flushing_.popFront();
        }
    }

    void discardAll() noexcept {
        const std::size_t count = size();
        if (count > 0) {
            rejected_count_ = saturatingAdd(rejected_count_, count);
            rejected_bytes_ = saturatingAdd(rejected_bytes_, queued_bytes_);
        }
        pending_.clear();
        flushing_.clear();
        queued_bytes_ = 0;
    }

private:
    struct Entry {
        T value{};
        std::size_t bytes = 0;
    };

    static std::size_t normalizeCapacity(std::size_t capacity) noexcept {
        if (capacity == 0) return 1;
        return capacity > MaximumCapacity ? MaximumCapacity : capacity;
    }

    static std::size_t saturatingAdd(
            std::size_t left, std::size_t right) noexcept {
        const auto maximum = std::numeric_limits<std::size_t>::max();
        return left > maximum - right ? maximum : left + right;
    }

    utils::FixedRingBuffer<Entry, MaximumCapacity> pending_;
    utils::FixedRingBuffer<Entry, MaximumCapacity> flushing_;
    std::size_t capacity_ = MaximumCapacity;
    std::size_t max_bytes_ = std::numeric_limits<std::size_t>::max();
    std::size_t queued_bytes_ = 0;
    std::size_t rejected_count_ = 0;
    std::size_t rejected_bytes_ = 0;
};

}  // namespace data_lifecycle
