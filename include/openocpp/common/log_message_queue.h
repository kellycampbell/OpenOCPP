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

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#endif

namespace chargelab {
    /**
     * A bounded queue of pre-rendered log lines whose storage is allocated once, at construction.
     *
     * This exists specifically for the logging listener path, which runs on whatever task emitted the
     * log message. That means:
     *
     *   - Entries are copied by value into preallocated slots. Handing one to the consumer is a
     *     memcpy, not a transfer of ownership, so there is no way for a producer and a consumer to end
     *     up owning the same heap block.
     *   - pushBack performs no allocation. Producers must not call malloc while inside the logging
     *     callback, which already runs under the global logging mutex. All slots are allocated up
     *     front (from PSRAM on ESP32 when available, so large slot counts are affordable).
     *   - The lock is held only for the duration of a memcpy, and no method here logs, so a producer
     *     can never block behind the consumer for a meaningful amount of time and the two mutexes can
     *     never be taken in opposing orders.
     *
     * When the queue is full the oldest entry is overwritten. Overwrites are counted so the consumer
     * can report them.
     */
    class LogMessageQueue {
    public:
        static constexpr int kMaxSupportedLineBytes = UINT16_MAX;

        struct Entry {
            SystemTimeMillis timestamp = (SystemTimeMillis)0;
            int message_index = 0;

            // Bytes of this line that did not fit in a slot; zero if it was captured in full.
            // Saturates rather than wrapping on absurdly long lines.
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

        LogMessageQueue(int capacity, int max_line_bytes)
            : capacity_(std::max(1, capacity)),
              max_line_bytes_(std::clamp(max_line_bytes, 1, kMaxSupportedLineBytes))
        {
            headers_ = static_cast<Entry*>(allocate(sizeof(Entry) * capacity_));
            text_ = static_cast<char*>(allocate((std::size_t)max_line_bytes_ * capacity_));
            if (headers_ == nullptr || text_ == nullptr) {
                release(headers_);
                release(text_);
                headers_ = nullptr;
                text_ = nullptr;
                capacity_ = 0;
            }
        }

        ~LogMessageQueue() {
            release(headers_);
            release(text_);
        }

        LogMessageQueue(LogMessageQueue const&) = delete;
        LogMessageQueue& operator=(LogMessageQueue const&) = delete;

        [[nodiscard]] int capacity() const {
            return capacity_;
        }

        [[nodiscard]] int maxLineBytes() const {
            return max_line_bytes_;
        }

        [[nodiscard]] std::size_t allocatedBytes() const {
            return (sizeof(Entry) + (std::size_t)max_line_bytes_) * capacity_;
        }

        /**
         * Called from arbitrary tasks. The message is truncated to maxLineBytes(); prefix is written
         * first so file/line context survives truncation.
         *
         * Returns false if this push overwrote an unread entry (or the queue has no storage).
         */
        bool pushBack(
                int message_index,
                SystemTimeMillis timestamp,
                logging::LogLevel level,
                std::string_view const& prefix,
                std::string_view const& message
        ) {
            std::lock_guard lock {mutex_};
            if (capacity_ <= 0) {
                dropped_++;
                return false;
            }

            bool overwrote = false;
            int index;
            if (size_ < capacity_) {
                index = (begin_ + size_) % capacity_;
                size_++;
            } else {
                index = begin_;
                begin_ = (begin_ + 1) % capacity_;
                overwrote = true;
                dropped_++;
            }

            auto& entry = headers_[index];
            entry.message_index = message_index;
            entry.timestamp = timestamp;
            entry.level = (std::uint8_t)level;
            entry.length = 0;

            auto* const slot = text_ + (std::size_t)index * max_line_bytes_;
            std::size_t overflow = 0;
            appendTruncated(entry, slot, prefix, overflow);
            appendTruncated(entry, slot, message, overflow);
            entry.truncated_bytes = (std::uint16_t)std::min(overflow, (std::size_t)UINT16_MAX);

            return !overwrote;
        }

        /**
         * Called from the consuming task. Moves the oldest entry into out and text, and removes it.
         * Allocating text is fine here because the consumer is not on the logging path.
         */
        bool popFront(Entry& out, std::string& text) {
            std::lock_guard lock {mutex_};
            if (size_ <= 0) {
                return false;
            }

            out = headers_[begin_];
            text.assign(text_ + (std::size_t)begin_ * max_line_bytes_, out.length);
            begin_ = (begin_ + 1) % capacity_;
            size_--;
            return true;
        }

        [[nodiscard]] int size() const {
            std::lock_guard lock {mutex_};
            return size_;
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
        void appendTruncated(Entry& entry, char* slot, std::string_view const& text, std::size_t& overflow) const {
            if (text.empty()) {
                return;
            }

            auto const remaining = max_line_bytes_ - (int)entry.length;
            if (remaining <= 0) {
                overflow += text.size();
                return;
            }

            auto const count = std::min((std::size_t)remaining, text.size());
            std::memcpy(slot + entry.length, text.data(), count);
            entry.length = (std::uint16_t)(entry.length + count);
            overflow += text.size() - count;
        }

        static void* allocate(std::size_t bytes) {
#if defined(ESP_PLATFORM)
            // Note: prefer PSRAM so a deep, wide queue does not compete with internal RAM.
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
        int capacity_;
        int max_line_bytes_;
        Entry* headers_ = nullptr;
        char* text_ = nullptr;
        int begin_ = 0;
        int size_ = 0;
        int dropped_ = 0;
    };
}

#endif //CHARGELAB_OPEN_FIRMWARE_LOG_MESSAGE_QUEUE_H
