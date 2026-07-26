#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>

namespace pipeline {

/**
 * 固定槽位的 latest-wins 邮箱状态机。
 *
 * 本类型只管理槽位索引，不拥有槽位内存，也不在运行期分配内存。调用方必须在
 * 同一把互斥锁下调用所有方法。producer 在锁外写入 acquireProducer() 返回的
 * 独占槽位；consumer 在锁外读取 acquireConsumer() 返回的独占槽位。
 */
template <std::size_t SlotCount>
class FixedLatestSlotMailbox {
    static_assert(SlotCount >= 2, "latest-slot mailbox requires at least two slots");

public:
    static constexpr int kNoSlot = -1;

    struct PublishResult {
        bool published = false;
        int replaced_slot = kNoSlot;
    };

    int acquireProducer() noexcept {
        if (producer_slot_ != kNoSlot) {
            ++invalid_transitions_;
            return kNoSlot;
        }
        for (std::size_t index = 0; index < SlotCount; ++index) {
            const int slot = static_cast<int>(index);
            if (slot == pending_slot_ || slot == consumer_slot_) continue;
            producer_slot_ = slot;
            return slot;
        }
        ++exhausted_;
        return kNoSlot;
    }

    PublishResult publishProducer(int slot) noexcept {
        if (!validSlot(slot) || producer_slot_ != slot) {
            ++invalid_transitions_;
            return {};
        }
        PublishResult result;
        result.published = true;
        result.replaced_slot = pending_slot_;
        pending_slot_ = slot;
        producer_slot_ = kNoSlot;
        ++published_;
        if (result.replaced_slot != kNoSlot) ++replaced_;
        return result;
    }

    bool cancelProducer(int slot) noexcept {
        if (!validSlot(slot) || producer_slot_ != slot) {
            ++invalid_transitions_;
            return false;
        }
        producer_slot_ = kNoSlot;
        return true;
    }

    int acquireConsumer() noexcept {
        if (consumer_slot_ != kNoSlot) {
            ++invalid_transitions_;
            return kNoSlot;
        }
        if (pending_slot_ == kNoSlot) return kNoSlot;
        consumer_slot_ = pending_slot_;
        pending_slot_ = kNoSlot;
        return consumer_slot_;
    }

    bool releaseConsumer(int slot) noexcept {
        if (!validSlot(slot) || consumer_slot_ != slot) {
            ++invalid_transitions_;
            return false;
        }
        consumer_slot_ = kNoSlot;
        return true;
    }

    bool hasPending() const noexcept { return pending_slot_ != kNoSlot; }
    int producerSlot() const noexcept { return producer_slot_; }
    int pendingSlot() const noexcept { return pending_slot_; }
    int consumerSlot() const noexcept { return consumer_slot_; }

    std::uint64_t publishedCount() const noexcept { return published_; }
    std::uint64_t replacedCount() const noexcept { return replaced_; }
    std::uint64_t exhaustedCount() const noexcept { return exhausted_; }
    std::uint64_t invalidTransitionCount() const noexcept {
        return invalid_transitions_;
    }

    // 仅在线程全部停止后调用；保留累计计数，便于跨重启观察。
    void reset() noexcept {
        producer_slot_ = kNoSlot;
        pending_slot_ = kNoSlot;
        consumer_slot_ = kNoSlot;
    }

private:
    static constexpr bool validSlot(int slot) noexcept {
        return slot >= 0 && static_cast<std::size_t>(slot) < SlotCount;
    }

    int producer_slot_ = kNoSlot;
    int pending_slot_ = kNoSlot;
    int consumer_slot_ = kNoSlot;
    std::uint64_t published_ = 0;
    std::uint64_t replaced_ = 0;
    std::uint64_t exhausted_ = 0;
    std::uint64_t invalid_transitions_ = 0;
};

/**
 * 已取得 producer 槽位的作用域租约。
 *
 * publish() 成功后解除租约；否则析构时在调用方提供的同一把锁下 cancel。
 * 析构不分配且不传播异常，适合保护 OpenCV/RGA 可抛异常区间。
 */
template <typename Mailbox>
class ScopedMailboxProducerLease {
public:
    ScopedMailboxProducerLease(std::mutex& mutex, Mailbox& mailbox, int slot) noexcept
        : mutex_(&mutex), mailbox_(&mailbox), slot_(slot),
          active_(slot != Mailbox::kNoSlot) {}

    ~ScopedMailboxProducerLease() noexcept { cancel(); }

    ScopedMailboxProducerLease(const ScopedMailboxProducerLease&) = delete;
    ScopedMailboxProducerLease& operator=(const ScopedMailboxProducerLease&) = delete;
    ScopedMailboxProducerLease(ScopedMailboxProducerLease&&) = delete;
    ScopedMailboxProducerLease& operator=(ScopedMailboxProducerLease&&) = delete;

    bool active() const noexcept { return active_; }
    int slot() const noexcept { return slot_; }

    typename Mailbox::PublishResult publish() {
        if (!active_) return {};
        std::lock_guard<std::mutex> lock(*mutex_);
        auto result = mailbox_->publishProducer(slot_);
        if (result.published) active_ = false;
        return result;
    }

    void cancel() noexcept {
        if (!active_) return;
        try {
            std::lock_guard<std::mutex> lock(*mutex_);
            if (mailbox_->cancelProducer(slot_)) active_ = false;
        } catch (...) {
            // noexcept 析构边界：mutex 系统错误不能再触发 terminate。
        }
    }

private:
    std::mutex* mutex_ = nullptr;
    Mailbox* mailbox_ = nullptr;
    int slot_ = Mailbox::kNoSlot;
    bool active_ = false;
};

/**
 * 已取得 consumer 槽位的作用域租约；析构时保证归还正在读取的槽位。
 */
template <typename Mailbox>
class ScopedMailboxConsumerLease {
public:
    ScopedMailboxConsumerLease(std::mutex& mutex, Mailbox& mailbox, int slot) noexcept
        : mutex_(&mutex), mailbox_(&mailbox), slot_(slot),
          active_(slot != Mailbox::kNoSlot) {}

    ~ScopedMailboxConsumerLease() noexcept { release(); }

    ScopedMailboxConsumerLease(const ScopedMailboxConsumerLease&) = delete;
    ScopedMailboxConsumerLease& operator=(const ScopedMailboxConsumerLease&) = delete;
    ScopedMailboxConsumerLease(ScopedMailboxConsumerLease&&) = delete;
    ScopedMailboxConsumerLease& operator=(ScopedMailboxConsumerLease&&) = delete;

    bool active() const noexcept { return active_; }
    int slot() const noexcept { return slot_; }

    void release() noexcept {
        if (!active_) return;
        try {
            std::lock_guard<std::mutex> lock(*mutex_);
            if (mailbox_->releaseConsumer(slot_)) active_ = false;
        } catch (...) {
            // noexcept 析构边界：保留 active_，但绝不从析构函数传播异常。
        }
    }

private:
    std::mutex* mutex_ = nullptr;
    Mailbox* mailbox_ = nullptr;
    int slot_ = Mailbox::kNoSlot;
    bool active_ = false;
};

}  // namespace pipeline
