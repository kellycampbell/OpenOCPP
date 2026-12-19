#ifndef CHARGELAB_OPEN_FIRMWARE_LOG_MESSAGE_QUEUE_H
#define CHARGELAB_OPEN_FIRMWARE_LOG_MESSAGE_QUEUE_H

#include "openocpp/common/logging.h"
#include "openocpp/model/system_types.h"

#include <algorithm>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <type_traits>

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#endif

namespace chargelab {
    /**
     * A bounded byte ring of pre-rendered, variable-length log records whose storage is allocated
     * once, at construction.
     *
     * This exists specifically for the logging listener path, which runs on whatever task emitted the
     * log message. That means:
     *
     *   - Records are copied by value into the ring. Handing one to the consumer is a memcpy, not a
     *     transfer of ownership, so there is no way for a producer and a consumer to end up owning
     *     the same heap block.
     *   - pushBack performs no allocation. Producers must not call malloc while inside the logging
     *     callback, which already runs under the global logging mutex. The single backing block is
     *     allocated up front (from PSRAM on ESP32 when available) and never freed or resized, so the
     *     queue cannot fragment the heap however the record sizes vary.
     *   - The lock is held only for the duration of a memcpy, and no method here logs, so a producer
     *     can never block behind the consumer for a meaningful amount of time and the two mutexes can
     *     never be taken in opposing orders.
     *
     * Each record is an Entry header followed by exactly the text it needs, and records are always
     * contiguous. When a record does not fit before the end of the buffer the writer wraps to the
     * start and the unused tail is skipped. When the ring is full the oldest records are evicted
     * until the new one fits. Evictions are counted so the consumer can report them.
     */
    class LogMessageQueue {
    public:
        struct Entry {
            SystemTimeMillis timestamp = (SystemTimeMillis)0;
            int message_index = 0;

            // Bytes of this line that did not fit under maxLineBytes(); zero if it was captured in
            // full. Saturates rather than wrapping on absurdly long lines.
            std::uint16_t truncated_bytes = 0;

            // Note: stored narrow; use logLevel() to read it back.
            std::uint8_t level = 0;

            // Note: text is not null terminated; length is authoritative.
            std::uint16_t length = 0;

            [[nodiscard]] logging::LogLevel logLevel() const {
                return (logging::LogLevel)level;
            }

            [[nodiscard]] bool truncated() const {
                return truncated_bytes > 0;
            }
        };
        static_assert(std::is_trivially_copyable_v<Entry>, "headers are memcpy'd in and out of the ring");

        static constexpr std::size_t kHeaderBytes = sizeof(Entry);

        LogMessageQueue(int capacity_bytes, int max_line_bytes)
            : max_line_bytes_(std::clamp(max_line_bytes, 1, (int)UINT16_MAX))
        {
            // Note: the ring must always be able to hold one maximum-size record, or eviction could
            // never make room for it.
            capacity_ = std::max((std::size_t)std::max(capacity_bytes, 0), kHeaderBytes + (std::size_t)max_line_bytes_);
            buffer_ = static_cast<char*>(allocate(capacity_));
            if (buffer_ == nullptr) {
                capacity_ = 0;
            }
        }

        ~LogMessageQueue() {
            release(buffer_);
        }

        LogMessageQueue(LogMessageQueue const&) = delete;
        LogMessageQueue& operator=(LogMessageQueue const&) = delete;

        [[nodiscard]] std::size_t capacityBytes() const {
            return capacity_;
        }

        [[nodiscard]] int maxLineBytes() const {
            return max_line_bytes_;
        }

        /**
         * Called from arbitrary tasks. The message is truncated to maxLineBytes(); prefix is written
         * first so file/line context survives truncation.
         *
         * Returns false if this push evicted unread entries (or the queue has no storage).
         */
        bool pushBack(
                int message_index,
                SystemTimeMillis timestamp,
                logging::LogLevel level,
                std::string_view const& prefix,
                std::string_view const& message
        ) {
            auto const total = prefix.size() + message.size();
            auto const stored = std::min(total, (std::size_t)max_line_bytes_);
            auto const prefix_stored = std::min(prefix.size(), stored);
            auto const message_stored = stored - prefix_stored;

            Entry entry;
            entry.message_index = message_index;
            entry.timestamp = timestamp;
            entry.level = (std::uint8_t)level;
            entry.length = (std::uint16_t)stored;
            entry.truncated_bytes = (std::uint16_t)std::min(total - stored, (std::size_t)UINT16_MAX);
            auto const record_bytes = kHeaderBytes + stored;

            std::lock_guard lock {mutex_};
            if (buffer_ == nullptr) {
                dropped_++;
                return false;
            }

            bool evicted = false;
            while (true) {
                if (count_ <= 0) {
                    begin_ = 0;
                    write_ = 0;
                    wrapped_ = false;
                }

                if (!wrapped_) {
                    if (capacity_ - write_ >= record_bytes) {
                        break;
                    }

                    // Note: not enough room before the end, so skip the tail and continue from the
                    // start, provided the front of the ring is free.
                    if (begin_ >= record_bytes) {
                        wrap_end_ = write_;
                        write_ = 0;
                        wrapped_ = true;
                        break;
                    }
                } else if (begin_ - write_ >= record_bytes) {
                    break;
                }

                dropOldest();
                evicted = true;
            }

            std::memcpy(buffer_ + write_, &entry, kHeaderBytes);
            std::memcpy(buffer_ + write_ + kHeaderBytes, prefix.data(), prefix_stored);
            std::memcpy(buffer_ + write_ + kHeaderBytes + prefix_stored, message.data(), message_stored);
            write_ += record_bytes;
            pending_bytes_ += record_bytes;
            count_++;

            return !evicted;
        }

        /**
         * Called from the consuming task. Moves the oldest entry into out and text, and removes it.
         * Allocating text is fine here because the consumer is not on the logging path.
         */
        bool popFront(Entry& out, std::string& text) {
            std::lock_guard lock {mutex_};
            if (count_ <= 0) {
                return false;
            }

            std::memcpy(&out, buffer_ + begin_, kHeaderBytes);
            text.assign(buffer_ + begin_ + kHeaderBytes, out.length);
            advance(kHeaderBytes + out.length);
            return true;
        }

        [[nodiscard]] int size() const {
            std::lock_guard lock {mutex_};
            return count_;
        }

        /**
         * The bytes taken up by the entries waiting to be read, headers included.
         */
        [[nodiscard]] std::size_t pendingBytes() const {
            std::lock_guard lock {mutex_};
            return pending_bytes_;
        }

        [[nodiscard]] bool empty() const {
            return size() <= 0;
        }

        /**
         * Returns the number of entries dropped since the last call and resets the counter.
         */
        int takeDropped() {
            std::lock_guard lock {mutex_};
            auto const result = dropped_;
            dropped_ = 0;
            return result;
        }

    private:
        // Note: callers hold mutex_ and guarantee count_ > 0.
        void dropOldest() {
            Entry entry;
            std::memcpy(&entry, buffer_ + begin_, kHeaderBytes);
            advance(kHeaderBytes + entry.length);
            dropped_++;
        }

        void advance(std::size_t record_bytes) {
            begin_ += record_bytes;
            pending_bytes_ -= record_bytes;
            count_--;
            if (wrapped_ && begin_ >= wrap_end_) {
                // Note: the oldest data was the tail before the skipped gap; what remains starts at 0.
                begin_ = 0;
                wrapped_ = false;
            }
        }

        static void* allocate(std::size_t bytes) {
#if defined(ESP_PLATFORM)
            // Note: prefer PSRAM so a large ring does not compete with internal RAM.
            if (void* result = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
                return result;
            }
            return heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
#else
            return std::malloc(bytes);
#endif
        }

        static void release(void* ptr) {
#if defined(ESP_PLATFORM)
            heap_caps_free(ptr);
#else
            std::free(ptr);
#endif
        }

    private:
        mutable std::mutex mutex_;
        std::size_t capacity_ = 0;
        int max_line_bytes_;
        char* buffer_ = nullptr;

        // Note: unwrapped, live data is [begin_, write_). Once wrapped it is [begin_, wrap_end_)
        // followed by [0, write_). The flag is needed to tell a full ring from an empty one.
        std::size_t begin_ = 0;
        std::size_t write_ = 0;
        std::size_t wrap_end_ = 0;
        std::size_t pending_bytes_ = 0;
        bool wrapped_ = false;
        int count_ = 0;
        int dropped_ = 0;
    };
}

#endif //CHARGELAB_OPEN_FIRMWARE_LOG_MESSAGE_QUEUE_H
