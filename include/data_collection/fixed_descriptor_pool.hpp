#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "utils/fixed_ring_buffer.hpp"

namespace data_collection {

template <typename T, std::size_t Capacity>
class FixedDescriptorPool {
    static_assert(Capacity > 0, "descriptor pool capacity must be positive");

public:
    bool submit(const T& value, std::size_t ready_limit, T& retired) {
        const std::size_t limit =
            ready_limit == 0 ? 1 : std::min(ready_limit, Capacity);
        if (ready_.size() >= limit) {
            retireOldestReady(retired);
            ++ready_drops_;
        }

        Slot* slot = findFree();
        if (!slot && !ready_.empty()) {
            retireOldestReady(retired);
            ++ready_drops_;
            slot = findFree();
        }
        if (!slot) {
            ++exhausted_total_;
            return false;
        }

        slot->value = value;
        slot->id = allocateId();
        slot->state = State::Ready;
        if (!ready_.pushBack(slot->id)) {
            retired = std::move(slot->value);
            resetSlot(*slot);
            ++exhausted_total_;
            return false;
        }
        ++in_use_;
        high_watermark_ = std::max(high_watermark_, in_use_);
        return true;
    }

    bool takeNext(std::size_t target_ready_depth,
                  std::uint64_t& out_id,
                  T& out_value,
                  std::array<T, Capacity>& retired,
                  std::size_t& retired_count) {
        retired_count = 0;
        const std::size_t max_before_pop =
            std::min(target_ready_depth, Capacity - 1) + 1;
        while (ready_.size() > max_before_pop) {
            retireOldestReady(retired[retired_count++]);
            ++latency_drops_;
        }

        while (!ready_.empty()) {
            const std::uint64_t id = ready_.front();
            ready_.popFront();
            Slot* slot = findById(id);
            if (!slot || slot->state != State::Ready) continue;
            out_value = slot->value;
            out_id = id;
            slot->state = State::InFlight;
            return true;
        }
        return false;
    }

    bool release(std::uint64_t id, T& retired) {
        Slot* slot = findById(id);
        if (!slot || slot->state != State::InFlight) return false;
        retired = std::move(slot->value);
        resetSlot(*slot);
        --in_use_;
        return true;
    }

    void clear(std::array<T, Capacity>& retired,
               std::size_t& retired_count) {
        retired_count = 0;
        ready_.clear();
        for (auto& slot : slots_) {
            if (slot.state == State::Free) continue;
            retired[retired_count++] = std::move(slot.value);
            resetSlot(slot);
        }
        in_use_ = 0;
    }

    constexpr std::size_t capacity() const noexcept { return Capacity; }
    std::size_t readySize() const noexcept { return ready_.size(); }
    std::size_t inUse() const noexcept { return in_use_; }
    std::size_t highWatermark() const noexcept { return high_watermark_; }
    std::uint64_t exhaustedTotal() const noexcept { return exhausted_total_; }
    std::uint64_t readyDrops() const noexcept { return ready_drops_; }
    std::uint64_t latencyDrops() const noexcept { return latency_drops_; }

private:
    enum class State : std::uint8_t {
        Free,
        Ready,
        InFlight,
    };

    struct Slot {
        T value{};
        std::uint64_t id = 0;
        State state = State::Free;
    };

    Slot* findFree() noexcept {
        for (auto& slot : slots_) {
            if (slot.state == State::Free) return &slot;
        }
        return nullptr;
    }

    Slot* findById(std::uint64_t id) noexcept {
        if (id == 0) return nullptr;
        for (auto& slot : slots_) {
            if (slot.state != State::Free && slot.id == id) return &slot;
        }
        return nullptr;
    }

    std::uint64_t allocateId() noexcept {
        do {
            ++next_id_;
            if (next_id_ == 0) ++next_id_;
        } while (findById(next_id_) != nullptr);
        return next_id_;
    }

    void retireOldestReady(T& retired) {
        while (!ready_.empty()) {
            const std::uint64_t id = ready_.front();
            ready_.popFront();
            Slot* slot = findById(id);
            if (!slot || slot->state != State::Ready) continue;
            retired = std::move(slot->value);
            resetSlot(*slot);
            --in_use_;
            return;
        }
    }

    static void resetSlot(Slot& slot) {
        slot.value = T{};
        slot.id = 0;
        slot.state = State::Free;
    }

    std::array<Slot, Capacity> slots_{};
    utils::FixedRingBuffer<std::uint64_t, Capacity> ready_;
    std::uint64_t next_id_ = 0;
    std::size_t in_use_ = 0;
    std::size_t high_watermark_ = 0;
    std::uint64_t exhausted_total_ = 0;
    std::uint64_t ready_drops_ = 0;
    std::uint64_t latency_drops_ = 0;
};

}  // namespace data_collection
