/**
 * @file fixed_latest_slot_mailbox.h
 * @brief 固定槽位 Latest-Wins 邮箱
 *
 * 线程安全的单生产者单消费者邮箱，使用固定槽位实现无锁读写。
 */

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
    static constexpr int kNoSlot = -1;  // 无效槽位标记

    /**
     * @brief 发布结果
     */
    struct PublishResult {
        bool published = false;  // 是否发布成功
        int replaced_slot = kNoSlot;  // 被替换的槽位
    };

    /**
     * @brief 获取生产者槽位
     * @return 槽位索引，获取失败返回 kNoSlot
     */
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

    /**
     * @brief 发布生产者数据
     * @param slot 已获取的生产者槽位
     * @return 发布结果
     */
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

    /**
     * @brief 取消生产者槽位
     * @param slot 已获取的生产者槽位
     * @return true: 成功; false: 失败
     */
    bool cancelProducer(int slot) noexcept {
        if (!validSlot(slot) || producer_slot_ != slot) {
            ++invalid_transitions_;
            return false;
        }
        producer_slot_ = kNoSlot;
        return true;
    }

    /**
     * @brief 获取消费者槽位
     * @return 槽位索引，无数据返回 kNoSlot
     */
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

    /**
     * @brief 释放消费者槽位
     * @param slot 已获取的消费者槽位
     * @return true: 成功; false: 失败
     */
    bool releaseConsumer(int slot) noexcept {
        if (!validSlot(slot) || consumer_slot_ != slot) {
            ++invalid_transitions_;
            return false;
        }
        consumer_slot_ = kNoSlot;
        return true;
    }

    bool hasPending() const noexcept { return pending_slot_ != kNoSlot; }  // 是否有待消费数据
    int producerSlot() const noexcept { return producer_slot_; }  // 获取当前生产者槽位
    int pendingSlot() const noexcept { return pending_slot_; }  // 获取待消费槽位
    int consumerSlot() const noexcept { return consumer_slot_; }  // 获取当前消费者槽位

    std::uint64_t publishedCount() const noexcept { return published_; }  // 发布次数
    std::uint64_t replacedCount() const noexcept { return replaced_; }  // 替换次数
    std::uint64_t exhaustedCount() const noexcept { return exhausted_; }  // 耗尽次数
    std::uint64_t invalidTransitionCount() const noexcept {  // 无效状态转换次数
        return invalid_transitions_;
    }

    // 仅在线程全部停止后调用；保留累计计数，便于跨重启观察。
    void reset() noexcept {  // 重置所有状态
        producer_slot_ = kNoSlot;
        pending_slot_ = kNoSlot;
        consumer_slot_ = kNoSlot;
    }

private:
    static constexpr bool validSlot(int slot) noexcept {  // 检查槽位是否有效
        return slot >= 0 && static_cast<std::size_t>(slot) < SlotCount;
    }

    int producer_slot_ = kNoSlot;  // 当前生产者槽位
    int pending_slot_ = kNoSlot;  // 待消费槽位
    int consumer_slot_ = kNoSlot;  // 当前消费者槽位
    std::uint64_t published_ = 0;  // 发布计数
    std::uint64_t replaced_ = 0;  // 替换计数
    std::uint64_t exhausted_ = 0;  // 耗尽计数
    std::uint64_t invalid_transitions_ = 0;  // 无效转换计数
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

    bool active() const noexcept { return active_; }  // 租约是否活跃
    int slot() const noexcept { return slot_; }  // 获取槽位索引

    /**
     * @brief 发布数据并释放租约
     * @return 发布结果
     */
    typename Mailbox::PublishResult publish() {
        if (!active_) return {};
        std::lock_guard<std::mutex> lock(*mutex_);
        auto result = mailbox_->publishProducer(slot_);
        if (result.published) active_ = false;
        return result;
    }

    /**
     * @brief 取消租约（归还槽位）
     */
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
    std::mutex* mutex_ = nullptr;  // 互斥锁指针
    Mailbox* mailbox_ = nullptr;  // 邮箱指针
    int slot_ = Mailbox::kNoSlot;  // 槽位索引
    bool active_ = false;  // 租约活跃状态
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

    bool active() const noexcept { return active_; }  // 租约是否活跃
    int slot() const noexcept { return slot_; }  // 获取槽位索引

    /**
     * @brief 释放消费者槽位
     */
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
    std::mutex* mutex_ = nullptr;  // 互斥锁指针
    Mailbox* mailbox_ = nullptr;  // 邮箱指针
    int slot_ = Mailbox::kNoSlot;  // 槽位索引
    bool active_ = false;  // 租约活跃状态
};

}  // namespace pipeline
