#pragma once

#include <array>
#include <cstddef>
#include <utility>

namespace utils {

template <typename T, std::size_t MaximumCapacity>
class FixedRingBuffer {
    static_assert(MaximumCapacity > 0, "fixed ring capacity must be positive");

public:
    FixedRingBuffer() noexcept = default;

    explicit FixedRingBuffer(std::size_t capacity) noexcept
        : capacity_(capacity == 0 ? 1 :
                    capacity > MaximumCapacity ? MaximumCapacity : capacity) {}

    FixedRingBuffer(const FixedRingBuffer&) = delete;
    FixedRingBuffer& operator=(const FixedRingBuffer&) = delete;

    std::size_t size() const noexcept { return size_; }
    std::size_t capacity() const noexcept { return capacity_; }
    bool empty() const noexcept { return size_ == 0; }
    bool full() const noexcept { return size_ == capacity_; }

    void resetCapacity(
            std::size_t capacity) noexcept(noexcept(std::declval<T&>() = T{})) {
        clear();
        capacity_ = capacity == 0 ? 1 :
                    capacity > MaximumCapacity ? MaximumCapacity : capacity;
    }

    T& operator[](std::size_t index) noexcept {
        return storage_[(head_ + index) % MaximumCapacity];
    }
    const T& operator[](std::size_t index) const noexcept {
        return storage_[(head_ + index) % MaximumCapacity];
    }
    T& front() noexcept { return (*this)[0]; }
    const T& front() const noexcept { return (*this)[0]; }
    T& back() noexcept { return (*this)[size_ - 1]; }
    const T& back() const noexcept { return (*this)[size_ - 1]; }

    bool pushBack(T value) noexcept(noexcept(std::declval<T&>() = std::move(value))) {
        if (full()) return false;
        storage_[(head_ + size_) % MaximumCapacity] = std::move(value);
        ++size_;
        return true;
    }

    // 返回 true 表示为新值丢弃了最旧值。
    bool pushBackDropOld(
            T value) noexcept(noexcept(std::declval<T&>() = std::move(value))) {
        const bool dropped = full();
        if (dropped) popFront();
        pushBack(std::move(value));
        return dropped;
    }

    void popFront() noexcept(noexcept(std::declval<T&>() = T{})) {
        if (empty()) return;
        storage_[head_] = T{};
        head_ = (head_ + 1) % MaximumCapacity;
        --size_;
        if (size_ == 0) head_ = 0;
    }

    bool popFront(T& value) noexcept(
            noexcept(value = std::move(std::declval<T&>())) &&
            noexcept(std::declval<T&>() = T{})) {
        if (empty()) return false;
        value = std::move(storage_[head_]);
        storage_[head_] = T{};
        head_ = (head_ + 1) % MaximumCapacity;
        --size_;
        if (size_ == 0) head_ = 0;
        return true;
    }

    void clear() noexcept(noexcept(std::declval<T&>() = T{})) {
        while (!empty()) popFront();
    }

private:
    std::array<T, MaximumCapacity> storage_{};
    std::size_t capacity_ = MaximumCapacity;
    std::size_t head_ = 0;
    std::size_t size_ = 0;
};

}  // namespace utils
