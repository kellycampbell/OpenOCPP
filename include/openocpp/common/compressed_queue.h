#ifndef CHARGELAB_OPEN_FIRMWARE_COMPRESSED_QUEUE_H
#define CHARGELAB_OPEN_FIRMWARE_COMPRESSED_QUEUE_H

#include "openocpp/common/logging.h"

#include <optional>
#include <vector>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <type_traits>
#include <variant>
#include <string>

#include "zlib.h"

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#endif

namespace chargelab {
    namespace detail {
        class CompressedStreamZlibConstants {
        public:
            // zlib constants
            static constexpr int kZlibLevel = Z_BEST_COMPRESSION;
            // 2KiB history buffer
            static constexpr int kZlibWindowBits = 11;
            static constexpr int kZlibMemLevel = 1;

            // Compressed block size threshold - when the size of the compressed records in a block exceeds this
            // threshold a new block is created to store subsequent records
            static constexpr std::size_t kCompressedBlockThreshold = 5 * 1024;

            static constexpr std::size_t kInflateBufferInitialSize = 256;
            static constexpr std::size_t kDeflateBufferStepSize = 256;
        };

        /**
         * Allocator for zlib's own state: about 15 KB per deflate stream and 9 KB per inflate stream
         * with the settings above. On ESP32 these go in PSRAM, falling back to internal RAM when there
         * is none. Adding a record to a queue needs one of each, and malloc would take them all from
         * internal RAM (they are under CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL), leaving too little for
         * TLS: the AES driver needs internal DMA buffers for every write, and fails the connection
         * when it can't get them.
         */
        inline voidpf zlibAllocate(voidpf, uInt items, uInt size) {
            auto const bytes = (std::size_t)items * size;
#if defined(ESP_PLATFORM)
            if (void* result = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
                return result;
            }
            return heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
#else
            return std::malloc(bytes);
#endif
        }

        inline void zlibRelease(voidpf, voidpf ptr) {
#if defined(ESP_PLATFORM)
            heap_caps_free(ptr);
#else
            std::free(ptr);
#endif
        }
    }

    class CompressedOutputStreamZLib {
    public:
        CompressedOutputStreamZLib(std::vector<uint8_t>& buffer, int record_flush = Z_NO_FLUSH)
            : buffer_(buffer), record_flush_(record_flush)
        {
            resetInternal();
        }

        ~CompressedOutputStreamZLib() {
            if (initialized_)
                deflateEnd(&stream_);
        }

        CompressedOutputStreamZLib(CompressedOutputStreamZLib const&) = delete;
        CompressedOutputStreamZLib(CompressedOutputStreamZLib&&) = delete;
        CompressedOutputStreamZLib& operator=(CompressedOutputStreamZLib const&) = delete;
        CompressedOutputStreamZLib& operator=(CompressedOutputStreamZLib&&) = delete;

        void addRecord(std::string_view const& record) {
            if (!initialized_)
                return;

            int size_prefix = (int)record.size();
            writeBlock(&size_prefix, sizeof(size_prefix), Z_NO_FLUSH);
            writeBlock(record.data(), record.size(), record_flush_);
        }

        void reset() {
            resetInternal();
        }

        bool close(bool finish_stream = true) {
            if (!initialized_)
                return false;

            if (finish_stream) {
                while(true) {
                    if (stream_.avail_out <= 0) {
                        auto const index = buffer_.size();
                        buffer_.resize(buffer_.size() + detail::CompressedStreamZlibConstants::kDeflateBufferStepSize);
                        stream_.next_out = buffer_.data() + index;
                        stream_.avail_out = buffer_.size() - index;
                    }

                    auto const ret = deflate(&stream_, Z_FINISH);
                    if (ret == Z_STREAM_END)
                        break;
                    if (ret != Z_OK) {
                        CHARGELAB_LOG_MESSAGE(warning) << "deflate failed with error code: " << ret;
                        return false;
                    }
                }
            }

            buffer_.resize(buffer_.size() - stream_.avail_out);
            deflateEnd(&stream_);
            std::memset(&stream_, 0, sizeof(stream_));
            initialized_ = false;
            return true;
        }

        // False if zlib couldn't allocate its state, in which case records are ignored.
        [[nodiscard]] bool isOpen() const {
            return initialized_;
        }

        [[nodiscard]] std::size_t approximateTotalBytes() const {
            if (!initialized_)
                return 0;

            return buffer_.size() - stream_.avail_out;
        }

    private:
        void writeBlock(void const* data, std::size_t size, int flush) {
            stream_.next_in = (uint8_t*)data;
            stream_.avail_in = size;

            do {
                if (stream_.avail_out <= 0) {
                    auto const index = buffer_.size() - stream_.avail_out;
                    buffer_.resize(buffer_.size() + detail::CompressedStreamZlibConstants::kDeflateBufferStepSize);
                    stream_.next_out = buffer_.data() + index;
                    stream_.avail_out = buffer_.size() - index;
                }

                auto const ret = deflate(&stream_, flush);
                if (ret != Z_OK) {
                    CHARGELAB_LOG_MESSAGE(warning) << "deflate failed with error code: " << ret;
                    return;
                }
            } while(stream_.avail_out == 0);

            stream_.next_in = Z_NULL;
            stream_.avail_in = 0;
        }

        void resetInternal() {
            buffer_.resize(detail::CompressedStreamZlibConstants::kDeflateBufferStepSize);
            stream_.zalloc = detail::zlibAllocate;
            stream_.zfree = detail::zlibRelease;
            stream_.opaque = Z_NULL;
            stream_.next_in = Z_NULL;
            stream_.avail_in = 0;
            stream_.next_out = buffer_.data();
            stream_.avail_out = buffer_.size();
            auto const ret = deflateInit2(
                    &stream_,
                    detail::CompressedStreamZlibConstants::kZlibLevel,
                    Z_DEFLATED,
                    detail::CompressedStreamZlibConstants::kZlibWindowBits,
                    detail::CompressedStreamZlibConstants::kZlibMemLevel,
                    Z_DEFAULT_STRATEGY
            );
            if (ret == Z_OK) {
                initialized_ = true;
            } else {
                CHARGELAB_LOG_MESSAGE(warning) << "deflateInit failed with error code: " << ret;
            }
        }

    private:
        z_stream stream_ {};
        std::vector<uint8_t>& buffer_;
        int record_flush_;

        bool initialized_ = false;
    };

    class CompressedInputStreamZLib {
    public:
        CompressedInputStreamZLib(
                std::vector<uint8_t>& buffer,
                uint8_t* data,
                std::size_t size,
                bool ignore_read_errors = false
        )
            : buffer_(buffer),
              ignore_read_errors_(ignore_read_errors)
        {
            buffer_.resize(detail::CompressedStreamZlibConstants::kInflateBufferInitialSize);
            stream_.zalloc = detail::zlibAllocate;
            stream_.zfree = detail::zlibRelease;
            stream_.opaque = Z_NULL;
            stream_.next_in = data;
            stream_.avail_in = size;
            stream_.next_out = buffer_.data();
            stream_.avail_out = buffer_.size();
            auto const ret = inflateInit2(&stream_, detail::CompressedStreamZlibConstants::kZlibWindowBits);
            if (ret == Z_OK) {
                initialized_ = true;
            } else {
                CHARGELAB_LOG_MESSAGE(warning) << "inflateInit failed with error code: " << ret;
            }
        }

        ~CompressedInputStreamZLib() {
            if (initialized_)
                inflateEnd(&stream_);
        }

        CompressedInputStreamZLib(CompressedInputStreamZLib const&) = delete;
        CompressedInputStreamZLib(CompressedInputStreamZLib&&) = delete;
        CompressedInputStreamZLib& operator=(CompressedInputStreamZLib const&) = delete;
        CompressedInputStreamZLib& operator=(CompressedInputStreamZLib&&) = delete;

        std::optional<std::string_view> nextRecord() {
            if (!initialized_)
                return std::nullopt;

            int size_value {};
            auto size_ptr = readBlock(sizeof(size_value));
            if (size_ptr == nullptr) {
                // Note: running out of data on the size prefix is the normal way a stream ends. It only
                // indicates lost records when the stream stopped part way through a record.
                if (truncated_ && !ignore_read_errors_)
                    CHARGELAB_LOG_MESSAGE(warning) << "Compressed stream truncated reading record header";

                return std::nullopt;
            }

            std::memcpy(&size_value, size_ptr, sizeof(size_value));
            auto data_ptr = readBlock(size_value);
            if (data_ptr == nullptr) {
                if (!ignore_read_errors_)
                    CHARGELAB_LOG_MESSAGE(warning) << "Failed reading data block of size: " << size_value;

                return std::nullopt;
            }

            return std::string_view {(char const*)data_ptr, (std::size_t)size_value};
        }

        bool close() {
            if (!initialized_)
                return false;

            inflateEnd(&stream_);
            initialized_ = false;
            return true;
        }

        // True when a read ran out of data part way through a record, i.e. records were lost rather than the
        // stream simply ending.
        [[nodiscard]] bool truncated() const {
            return truncated_;
        }

    private:
        void const* readBlock(std::size_t size) {
            auto bytes_present = buffer_.size() - stream_.avail_out - index_;
            if (bytes_present >= size) {
                auto result = &buffer_[index_];
                index_ += size;
                return result;
            }
            if (buffer_.size() < size)
                buffer_.resize(size);

            std::memmove(buffer_.data(), buffer_.data()+index_, bytes_present);
            stream_.next_out = buffer_.data() + bytes_present;
            stream_.avail_out = buffer_.size() - bytes_present;
            index_ = 0;

            while (true) {
                auto const avail_in_begin = stream_.avail_in;
                auto const avail_out_begin = stream_.avail_out;
                auto const ret = inflate(&stream_, Z_BLOCK);
                if (ret != Z_OK && ret != Z_STREAM_END) {
                    if (!ignore_read_errors_) {
                        CHARGELAB_LOG_MESSAGE(warning) << "inflate failed with error code " << ret << ": "
                                                       << (stream_.msg != nullptr ? stream_.msg : "(null)");
                    }

                    truncated_ = true;
                    return nullptr;
                }
                if (ret == Z_STREAM_END)
                    stream_ended_ = true;

                bytes_present = buffer_.size() - stream_.avail_out - index_;
                if (bytes_present >= size)
                    break;

                // Note: inflate with Z_BLOCK stops at block boundaries and can emit output from the window
                // without consuming any input (and vice versa), so the stream is only stalled when neither
                // avail_in nor avail_out moved.
                if (stream_.avail_in == avail_in_begin && stream_.avail_out == avail_out_begin) {
                    // Stopping at a record boundary with the deflate stream properly terminated is the
                    // expected end of the data. Anything else means records were lost.
                    if (bytes_present > 0 || !stream_ended_)
                        truncated_ = true;

                    return nullptr;
                }
            }

            index_ += size;
            return buffer_.data();
        }

    private:
        z_stream stream_ {};
        std::vector<uint8_t>& buffer_;
        bool ignore_read_errors_;

        bool initialized_ = false;
        std::size_t index_ = 0;

        // Set once inflate reports the end of the deflate stream, and once a read has run out of data
        // somewhere other than a clean record boundary at the end of that stream.
        bool stream_ended_ = false;
        bool truncated_ = false;
    };

    namespace detail {
        /**
         * Allocator for compressed queue blocks that records which memory a block should live in.
         * On ESP32, external blocks prefer PSRAM and internal blocks prefer internal RAM; each falls
         * back to the other when its preferred memory is exhausted. Elsewhere both use malloc.
         *
         * Every block is freed the same way whichever memory it came from, so all instances compare
         * equal and the flag simply travels with the vector on copy, move and swap.
         */
        template <typename T>
        struct BlockAllocator {
            using value_type = T;
            using propagate_on_container_copy_assignment = std::true_type;
            using propagate_on_container_move_assignment = std::true_type;
            using propagate_on_container_swap = std::true_type;
            using is_always_equal = std::true_type;

            bool external = false;

            BlockAllocator() = default;

            explicit BlockAllocator(bool external_memory) : external(external_memory) {
            }

            template <typename U>
            BlockAllocator(BlockAllocator<U> const& other) : external(other.external) {
            }

            T* allocate(std::size_t count) {
                auto const bytes = count * sizeof(T);
#if defined(ESP_PLATFORM)
                auto const preferred = external ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL;
                void* result = heap_caps_malloc(bytes, preferred | MALLOC_CAP_8BIT);
                if (result == nullptr) {
                    result = heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
                }
#else
                void* result = std::malloc(bytes);
#endif
                if (result == nullptr) {
#if defined(__cpp_exceptions)
                    throw std::bad_alloc();
#else
                    std::abort();
#endif
                }
                return static_cast<T*>(result);
            }

            void deallocate(T* ptr, std::size_t) {
#if defined(ESP_PLATFORM)
                heap_caps_free(ptr);
#else
                std::free(ptr);
#endif
            }

            template <typename U>
            bool operator==(BlockAllocator<U> const&) const {
                return true;
            }

            template <typename U>
            bool operator!=(BlockAllocator<U> const&) const {
                return false;
            }
        };
    }

    /**
     * A FIFO of records stored as a sequence of independently compressed blocks.
     *
     * With pushBack only the last block takes new records, and every call decompresses and rewrites it, so it
     * is kept in internal RAM. Once it fills up and a new block is started it is moved to PSRAM,
     * where the older blocks, which are only read or dropped, are kept. Large queues then cost
     * internal RAM for just the one block being written.
     *
     * appendBlock instead compresses a batch of records once, straight into a finished block. Use it
     * where records can be collected first, as rewriting a block for each record is expensive.
     */
    class CompressedQueueRawZLib {
    public:
        using Block = std::vector<uint8_t, detail::BlockAllocator<uint8_t>>;

        CompressedQueueRawZLib() {
        }

        // Use poll first and pop first instead, and just remove when the attempts time-out
        std::optional<std::string> pollFront() {
            if (blocks_.empty())
                return std::nullopt;

            CompressedInputStreamZLib input {inflate_buffer_, blocks_.front().data(), blocks_.front().size()};
            auto const record = input.nextRecord();
            if (!record.has_value()) {
                CHARGELAB_LOG_MESSAGE(warning) << "Unexpected state - no records present in chunk";
                blocks_.erase(blocks_.begin());
                return std::nullopt;
            }

            return std::string {record.value()};
        }

        std::optional<std::string> popFront() {
            if (blocks_.empty())
                return std::nullopt;

            CompressedInputStreamZLib input {inflate_buffer_, blocks_.front().data(), blocks_.front().size()};
            auto const record = input.nextRecord();
            if (!record.has_value()) {
                CHARGELAB_LOG_MESSAGE(warning) << "Unexpected state - no records present in chunk";
                blocks_.erase(blocks_.begin());
                return std::nullopt;
            }
            auto result = std::string {record.value()};

            bool empty = true;
            CompressedOutputStreamZLib output {deflate_buffer_};
            while (true) {
                auto const& x = input.nextRecord();
                if (!x.has_value())
                    break;

                output.addRecord(x.value());
                empty = false;
            }

            output.close();
            if (empty) {
                blocks_.erase(blocks_.begin());
            } else {
                blocks_.front() = makeBlock(deflate_buffer_, blocks_.size() > 1);
            }

            return result;
        }

        void updateFront(std::string const& update) {
            if (blocks_.empty())
                return;

            CompressedInputStreamZLib input {inflate_buffer_, blocks_.front().data(), blocks_.front().size()};
            auto const record = input.nextRecord();
            if (!record.has_value()) {
                CHARGELAB_LOG_MESSAGE(warning) << "Unexpected state - no records present in chunk";
                blocks_.erase(blocks_.begin());
                return;
            }

            CompressedOutputStreamZLib output {deflate_buffer_};
            output.addRecord(update);

            while (true) {
                auto const& x = input.nextRecord();
                if (!x.has_value())
                    break;

                output.addRecord(x.value());
            }

            if (!output.close()) {
                CHARGELAB_LOG_MESSAGE(warning) << "Failed closing output stream - offline messages were dropped";
                blocks_.erase(blocks_.begin());
            } else {
                blocks_.front() = makeBlock(deflate_buffer_, blocks_.size() > 1);
            }
        }

        void pushBack(std::string const& value) {
            if (!blocks_.empty() && blocks_.back().size() < detail::CompressedStreamZlibConstants::kCompressedBlockThreshold) {
                // Try to add the record to the final block
                {
                    CompressedOutputStreamZLib writer{deflate_buffer_};
                    CompressedInputStreamZLib reader{inflate_buffer_, blocks_.back().data(), blocks_.back().size()};
                    while (true) {
                        auto record = reader.nextRecord();
                        if (!record.has_value())
                            break;

                        writer.addRecord(record.value());
                    }

                    if (!reader.close()) {
                        CHARGELAB_LOG_MESSAGE(error) << "Failed reading historic data - dropping record";
                        clear();
                        return;
                    }

                    writer.addRecord(value);
                    if (!writer.close()) {
                        CHARGELAB_LOG_MESSAGE(error) << "Failed closing compressed stream - dropping record" ;
                        clear();
                        return;
                    }
                }

                // Note: freeing the reader and writer before resizing buffer
                blocks_.back() = makeBlock(deflate_buffer_, false);
            } else {
                // Otherwise add a new block
                {
                    CompressedOutputStreamZLib writer{deflate_buffer_};
                    writer.addRecord(value);
                    if (!writer.close()) {
                        CHARGELAB_LOG_MESSAGE(error) << "Failed closing compressed stream - dropping record";
                        clear();
                        return;
                    }
                }

                // Note: freeing the writer before adding new buffer. The block that was being written
                // is full now, so it moves to PSRAM and the new one takes its place in internal RAM.
                if (!blocks_.empty()) {
                    place(blocks_.back(), true);
                }
                blocks_.push_back(makeBlock(deflate_buffer_, false));
            }
        }

        /**
         * Compresses the records returned by supplier, up to the first std::nullopt, into a new block
         * in PSRAM. Returns false, without having called supplier, if there's no memory to compress with.
         */
        template <typename Supplier>
        bool appendBlock(Supplier&& supplier) {
            bool empty = true;
            {
                CompressedOutputStreamZLib writer{deflate_buffer_};
                if (!writer.isOpen()) {
                    return false;
                }

                while (true) {
                    std::optional<std::string> const record = supplier();
                    if (!record.has_value())
                        break;

                    writer.addRecord(record.value());
                    empty = false;
                }

                if (empty) {
                    return true;
                }
                if (!writer.close()) {
                    CHARGELAB_LOG_MESSAGE(error) << "Failed closing compressed stream - dropping block";
                    return true;
                }
            }

            // Note: freeing the writer before allocating the block
            if (!blocks_.empty()) {
                place(blocks_.back(), true);
            }
            blocks_.push_back(makeBlock(deflate_buffer_, true));
            return true;
        }

        template <typename Visitor>
        void visit(Visitor&& visitor) {
            for (auto& block : blocks_) {
                CompressedInputStreamZLib reader{inflate_buffer_, block.data(), block.size()};
                while (true) {
                    auto const& record = reader.nextRecord();
                    if (!record.has_value())
                        break;

                    visitor(record.value());
                }
            }
        }

        template <typename Predicate>
        void removeIf(Predicate&& predicate) {
            bool empty = true;
            CompressedOutputStreamZLib writer{deflate_buffer_};

            std::vector<Block> original_blocks;
            std::swap(blocks_, original_blocks);

            for (auto& block : original_blocks) {
                CompressedInputStreamZLib reader{inflate_buffer_, block.data(), block.size()};
                while (true) {
                    auto const& record = reader.nextRecord();
                    if (!record.has_value())
                        break;
                    if (predicate(record.value()))
                        continue;

                    empty = false;
                    writer.addRecord(record.value());

                    if (writer.approximateTotalBytes() > detail::CompressedStreamZlibConstants::kCompressedBlockThreshold) {
                        if (!writer.close()) {
                            CHARGELAB_LOG_MESSAGE(error) << "Failed closing compressed stream - blocks were dropped";
                        } else {
                            blocks_.push_back(makeBlock(deflate_buffer_, true));
                        }

                        empty = true;
                        writer.reset();
                    }
                }

                Block empty_buffer{};
                std::swap(empty_buffer, block);

                // This may be a long-running operation, so sleep briefly between individual blocks to yield to other
                // threads
                using namespace std::chrono_literals;
                std::this_thread::sleep_for(1ms);
            }

            if (!empty) {
                if (!writer.close()) {
                    CHARGELAB_LOG_MESSAGE(error) << "Failed closing compressed stream - blocks were dropped";
                } else {
                    blocks_.push_back(makeBlock(deflate_buffer_, true));
                }
            }

            if (!blocks_.empty()) {
                place(blocks_.back(), false);
            }
        }

        void clear() {
            blocks_.clear();
        }

        [[nodiscard]] std::size_t totalBytes() const {
            std::size_t result = 0;
            for (auto const& block : blocks_)
                result += block.size();

            return result;
        }

        /**
         * Drops whole blocks from the front, oldest records first, until the compressed size is at
         * most max_total_bytes. Unlike removeIf this does not decompress anything, so its cost does
         * not grow with the size of the queue. Returns the number of blocks dropped.
         */
        int dropFrontBlocksUntil(std::size_t max_total_bytes) {
            auto total = totalBytes();
            int dropped = 0;
            while (!blocks_.empty() && total > max_total_bytes) {
                total -= blocks_.front().size();
                blocks_.erase(blocks_.begin());
                dropped++;
            }

            return dropped;
        }

        [[nodiscard]] bool empty() const {
            return blocks_.empty();
        }

        template<typename Visitor>
        void write(Visitor&& visitor) {
            for (auto const& block : blocks_)
                visitor((void*)block.data(), block.size());
        }

        template<typename Supplier>
        void read(Supplier&& supplier) {
            blocks_.clear();
            while (true) {
                auto const next = supplier();
                if (!next.has_value())
                    break;

                blocks_.push_back(makeBlock(next.value(), true));
            }

            if (!blocks_.empty()) {
                place(blocks_.back(), false);
            }
        }

    private:
        // Copies data into a new block in PSRAM (external) or internal RAM.
        static Block makeBlock(std::vector<uint8_t> const& data, bool external) {
            Block result {detail::BlockAllocator<uint8_t> {external}};
            result.assign(data.begin(), data.end());
            return result;
        }

        // Moves a block to PSRAM (external) or internal RAM, if it isn't there already.
        static void place(Block& block, bool external) {
            if (block.get_allocator().external != external) {
                block = Block {block.begin(), block.end(), detail::BlockAllocator<uint8_t> {external}};
            }
        }

        // Note: using a shared deflate and inflate buffer here to reduce memory fragmentation. Those
        // two stay in internal RAM; blocks_ is split between internal RAM and PSRAM as described above.
        std::vector<Block> blocks_;
        std::vector<uint8_t> deflate_buffer_;
        std::vector<uint8_t> inflate_buffer_;
    };

    template <typename T, typename Serializer>
    class CompressedQueueCustom {
    public:
        std::optional<T> pollFront() {
            auto text = queue_.pollFront();
            if (!text.has_value())
                return std::nullopt;

            return Serializer::read(text.value());
        }

        std::optional<T> popFront() {
            auto text = queue_.popFront();
            if (!text.has_value())
                return std::nullopt;

            return Serializer::read(text.value());
        }

        void updateFront(T const& update) {
            queue_.updateFront(Serializer::write(update));
        }

        void pushBack(T const& value) {
            queue_.pushBack(Serializer::write(value));
        }

        // Note: supplier returns std::optional<T>; see CompressedQueueRawZLib::appendBlock.
        template <typename Supplier>
        bool appendBlock(Supplier&& supplier) {
            return queue_.appendBlock([&]() -> std::optional<std::string> {
                std::optional<T> const value = supplier();
                if (!value.has_value())
                    return std::nullopt;

                return Serializer::write(value.value());
            });
        }

        template<typename Visitor>
        void visit(Visitor&& visitor) {
            queue_.visit([&](auto const& text) {
                auto result = Serializer::read(text);
                if (result.has_value()) {
                    visitor(text, result.value());
                } else {
                    CHARGELAB_LOG_MESSAGE(warning) << "Failed deserializing payload: " << text;
                }
            });
        }

        template <typename Predicate>
        void removeIf(Predicate&& predicate) {
            queue_.template removeIf([&](auto const& text) {
                auto result = Serializer::read(text);
                if (result.has_value()) {
                    return predicate(text, result.value());
                } else {
                    CHARGELAB_LOG_MESSAGE(warning) << "Failed deserializing payload";
                    return true;
                }
            });
        }

        void clear() {
            queue_.clear();
        }

        [[nodiscard]] std::size_t totalBytes() const {
            return queue_.totalBytes();
        }

        int dropFrontBlocksUntil(std::size_t max_total_bytes) {
            return queue_.dropFrontBlocksUntil(max_total_bytes);
        }

        [[nodiscard]] bool empty() const {
            return queue_.empty();
        }

        template<typename Visitor>
        void write(Visitor&& visitor) {
            queue_.template write(std::forward<Visitor>(visitor));
        }

        template<typename Supplier>
        void read(Supplier&& supplier) {
            queue_.template read(std::forward<Supplier>(supplier));
        }

    private:
        CompressedQueueRawZLib queue_;
    };

    namespace detail {
        //payload_to_string(request)
        template <typename T>
        struct JsonSerializer {
            static std::optional<T> read(std::string_view const& text) {
                return read_json_from_string<T>(text);
            }

            static std::string write(T const& value) {
                return write_json_to_string(value);
            }
        };
    }

    template <typename T>
    using CompressedQueueJson = CompressedQueueCustom<T, detail::JsonSerializer<T>>;
}

#endif //CHARGELAB_OPEN_FIRMWARE_COMPRESSED_QUEUE_H
