#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <new>
#include <vector>

#include "rknn_api.h"

namespace utils {

/**
 * Owns the caller-provided buffers used by rknn_outputs_get(is_prealloc=1).
 *
 * All descriptors, pointer views, offsets, and tensor storage are allocated
 * once by initialize(). prepare() only restores descriptor fields that an
 * RKNN Runtime call is allowed to update; it never allocates.
 *
 * This keeps the steady-state inference path out of RKNN's output allocator.
 * The same object is used for every frame of one model context: prepare()
 * rebuilds the rknn_output array before rknn_outputs_get(), postprocess reads
 * pointerView(), and rknn_outputs_release() releases the runtime side while
 * this owner keeps the storage alive for the next frame.
 */
class RknnPreallocatedOutputs {
public:
    // RKNN DMA/cache operations are happier when tensor slices start on a cache
    // line boundary. The alignment also gives postprocess stable addresses that
    // tests can assert across frames.
    static constexpr std::size_t kBufferAlignment = 64;

    // Defensive cap for corrupt or unexpected model descriptors. Real YOLO
    // models use far fewer outputs; accepting an unbounded count would recreate
    // the allocator risk this helper is meant to remove.
    static constexpr std::uint32_t kMaxOutputCount = 64;
    static constexpr std::size_t kDefaultTotalLimit =
        static_cast<std::size_t>(128) * 1024 * 1024;

    RknnPreallocatedOutputs() = default;
    ~RknnPreallocatedOutputs() = default;

    RknnPreallocatedOutputs(const RknnPreallocatedOutputs&) = delete;
    RknnPreallocatedOutputs& operator=(const RknnPreallocatedOutputs&) = delete;
    RknnPreallocatedOutputs(RknnPreallocatedOutputs&&) = delete;
    RknnPreallocatedOutputs& operator=(RknnPreallocatedOutputs&&) = delete;

    bool initialize(const rknn_tensor_attr* attributes,
                    std::uint32_t count,
                    bool want_float = false,
                    std::size_t total_limit = kDefaultTotalLimit) {
        reset();
        if (!attributes || count == 0 || count > kMaxOutputCount ||
            total_limit == 0) {
            return false;
        }

        try {
            std::vector<std::size_t> sizes(count);
            std::vector<std::size_t> logical_sizes(count);
            std::vector<std::size_t> offsets(count);
            std::size_t total = 0;

            for (std::uint32_t index = 0; index < count; ++index) {
                // logical is the bytes postprocess must be able to read.
                // required additionally honors size_with_stride for quantized
                // outputs, because RKNN may write padding beyond the compact
                // tensor payload.
                const auto logical = logicalBytes(attributes[index], want_float);
                const auto required = requiredBytes(attributes[index], want_float);
                if (logical == 0 || required < logical ||
                    required > std::numeric_limits<std::uint32_t>::max()) {
                    return false;
                }

                std::size_t aligned_offset = 0;
                if (!alignUp(total, kBufferAlignment, aligned_offset) ||
                    aligned_offset > total_limit ||
                    required > total_limit - aligned_offset) {
                    return false;
                }
                offsets[index] = aligned_offset;
                sizes[index] = required;
                logical_sizes[index] = logical;
                total = aligned_offset + required;
            }

            std::size_t allocation_bytes = 0;
            if (!alignUp(total, kBufferAlignment, allocation_bytes) ||
                allocation_bytes == 0 || allocation_bytes > total_limit) {
                return false;
            }

            auto* allocation = static_cast<std::uint8_t*>(
                ::operator new(allocation_bytes,
                               std::align_val_t{kBufferAlignment},
                               std::nothrow));
            if (!allocation) return false;

            storage_.reset(allocation);
            allocation_bytes_ = allocation_bytes;
            want_float_ = want_float;
            sizes_ = std::move(sizes);
            logical_sizes_ = std::move(logical_sizes);
            offsets_ = std::move(offsets);
            descriptors_.resize(count);
            pointer_view_.resize(count);

            // pointer_view_ is deliberately separate from descriptors_: RKNN may
            // rewrite rknn_output fields during outputs_get(), while postprocess
            // needs the original stable slice addresses.
            for (std::uint32_t index = 0; index < count; ++index) {
                pointer_view_[index] = storage_.get() + offsets_[index];
            }
            prepare();
            return true;
        } catch (const std::bad_alloc&) {
            reset();
            return false;
        }
    }

    void reset() noexcept {
        std::vector<rknn_output>().swap(descriptors_);
        std::vector<void*>().swap(pointer_view_);
        std::vector<std::size_t>().swap(sizes_);
        std::vector<std::size_t>().swap(logical_sizes_);
        std::vector<std::size_t>().swap(offsets_);
        storage_.reset();
        allocation_bytes_ = 0;
        want_float_ = false;
    }

    rknn_output* prepare() noexcept {
        if (!valid()) return nullptr;
        for (std::size_t index = 0; index < descriptors_.size(); ++index) {
            // Recreate the descriptor every frame. This clears any field changes
            // from the previous RKNN call without touching owned tensor storage.
            rknn_output descriptor{};
            descriptor.want_float = want_float_ ? 1 : 0;
            descriptor.is_prealloc = 1;
            descriptor.index = static_cast<std::uint32_t>(index);
            descriptor.buf = pointer_view_[index];
            descriptor.size = static_cast<std::uint32_t>(sizes_[index]);
            descriptors_[index] = descriptor;
        }
        return descriptors_.data();
    }

    bool validateReturned() const noexcept {
        if (!valid()) return false;
        for (std::size_t index = 0; index < descriptors_.size(); ++index) {
            const auto& descriptor = descriptors_[index];
            // Fail closed if Runtime stops honoring caller-preallocated output
            // buffers. Accept only size adjustments that stay within the slice
            // we allocated and still cover the logical tensor payload.
            if (descriptor.want_float != (want_float_ ? 1 : 0) ||
                descriptor.is_prealloc != 1 ||
                descriptor.index != index ||
                descriptor.buf != pointer_view_[index] ||
                descriptor.size < logical_sizes_[index] ||
                descriptor.size > sizes_[index]) {
                return false;
            }
        }
        return true;
    }

    bool valid() const noexcept {
        return storage_ && allocation_bytes_ > 0 &&
               !descriptors_.empty() &&
               descriptors_.size() == pointer_view_.size() &&
               descriptors_.size() == sizes_.size() &&
               descriptors_.size() == logical_sizes_.size() &&
               descriptors_.size() == offsets_.size();
    }

    std::uint32_t count() const noexcept {
        return static_cast<std::uint32_t>(descriptors_.size());
    }

    std::size_t allocationBytes() const noexcept {
        return allocation_bytes_;
    }

    rknn_output* descriptors() noexcept {
        return descriptors_.data();
    }

    const rknn_output* descriptors() const noexcept {
        return descriptors_.data();
    }

    const std::vector<void*>& pointerView() const noexcept {
        return pointer_view_;
    }

    static std::size_t requiredBytes(const rknn_tensor_attr& attribute,
                                     bool want_float) noexcept {
        const auto logical = logicalBytes(attribute, want_float);
        if (logical == 0) return 0;
        // Float output asks RKNN to dequantize into float elements, so n_elems
        // defines the allocation. Quantized output must also reserve
        // size_with_stride when RKNN reports padded tensor storage.
        if (want_float) return logical;
        return std::max(logical,
                        static_cast<std::size_t>(attribute.size_with_stride));
    }

    static std::size_t logicalBytes(const rknn_tensor_attr& attribute,
                                    bool want_float) noexcept {
        if (want_float) {
            constexpr std::size_t float_bytes = sizeof(float);
            if (attribute.n_elems == 0 ||
                attribute.n_elems >
                    std::numeric_limits<std::size_t>::max() / float_bytes) {
                return 0;
            }
            return static_cast<std::size_t>(attribute.n_elems) * float_bytes;
        }
        return static_cast<std::size_t>(attribute.size);
    }

private:
    struct AlignedDelete {
        void operator()(std::uint8_t* pointer) const noexcept {
            if (pointer) {
                ::operator delete(pointer,
                                  std::align_val_t{kBufferAlignment});
            }
        }
    };

    static bool alignUp(std::size_t value,
                        std::size_t alignment,
                        std::size_t& output) noexcept {
        if (alignment == 0 || (alignment & (alignment - 1)) != 0) return false;
        const auto mask = alignment - 1;
        if (value > std::numeric_limits<std::size_t>::max() - mask) return false;
        output = (value + mask) & ~mask;
        return true;
    }

    std::unique_ptr<std::uint8_t, AlignedDelete> storage_;
    std::vector<rknn_output> descriptors_;
    std::vector<void*> pointer_view_;
    std::vector<std::size_t> sizes_;
    std::vector<std::size_t> logical_sizes_;
    std::vector<std::size_t> offsets_;
    std::size_t allocation_bytes_ = 0;
    bool want_float_ = false;
};

}  // namespace utils
