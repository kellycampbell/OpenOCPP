#ifndef CHARGELAB_OPEN_FIRMWARE_GET_LOGS_MODULE_H
#define CHARGELAB_OPEN_FIRMWARE_GET_LOGS_MODULE_H

#include "openocpp/module/common_templates.h"
#include "openocpp/module/pending_messages_module.h"
#include "openocpp/protocol/common/small_string.h"
#include "openocpp/interface/element/rest_connection_interface.h"
#include "openocpp/interface/platform_interface.h"
#include "openocpp/interface/station_interface.h"
#include "openocpp/common/log_message_queue.h"
#include "openocpp/common/serialization.h"
#include "openocpp/common/compressed_queue.h"
#include "openocpp/common/staggered_report_timer.h"
#include "openocpp/common/status_report_interval.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#if defined(ESP_PLATFORM)
#include <pthread.h>
#else
#include <thread>
#endif

namespace chargelab {
    namespace detail {
        struct UploadState {
            ocpp2_0::GetLogRequest request;
            std::string filename;

            int total_failures = 0;

            std::optional<ocpp2_0::UploadLogStatusEnumType> last_status2_0 = std::nullopt;
            std::optional<ocpp2_0::LogStatusNotificationCustomData> last_custom_data2_0 = std::nullopt;
            // Why the latest attempt failed, repeated on the final UploadFailure (N01.FR.10).
            std::optional<ocpp2_0::LogStatusNotificationCustomData> last_failure = std::nullopt;
            std::optional<SteadyPointMillis> first_attempt = std::nullopt;
        };

        struct LogLine {
            int message_index;
            SystemTimeMillis timestamp;
            logging::LogLevel level;
            std::string message;
        };

        class LogLineSerializer {
        public:
            static std::optional<LogLine> read(std::string_view const& text) {
                LogLine result;
                std::optional<int> index = 0;

                index = readPrimitive(text, index, result.message_index);
                index = readPrimitive(text, index, result.timestamp);
                index = readPrimitive(text, index, result.level);
                index = readPrimitive(text, index, result.message);

                if (!index.has_value())
                    return std::nullopt;

                return result;
            }

            static std::string write(LogLine const& wrapper) {
                std::string result;

                writePrimitive(result, wrapper.message_index);
                writePrimitive(result, wrapper.timestamp);
                writePrimitive(result, wrapper.level);
                writePrimitive(result, wrapper.message);

                return result;
            }
        };
    }

    namespace detail {
        /**
         * One upload attempt, run on its own thread (see GetLogsModule::runUploadJob).
         *
         * The OCPP task fills in the inputs, including a snapshot of the compressed log queue, before
         * starting the thread, and doesn't touch them afterwards; the worker only reads them. The
         * worker fills in the outputs and then publishes result, which the OCPP task polls; once it
         * reads something other than kRunning the outputs are safe to read.
         */
        struct UploadJob {
            enum class Result {
                kRunning,
                kSucceeded,
                kCanceled,
                kConnectFailed,
                kOpenFailed,
                kWriteFailed,
                kSendFailed,
                kPermissionDenied,
                kBadStatus,
                // The worker thread couldn't be created (no memory for its stack).
                kStartFailed,
                // An exception escaped the upload (see failure_detail).
                kException,
            };

            // Inputs
            std::string uri;
            std::string filename;
            std::optional<SystemTimeMillis> oldest_timestamp = std::nullopt;
            std::optional<SystemTimeMillis> latest_timestamp = std::nullopt;
            bool only_security_logs = false;
            CompressedQueueCustom<LogLine, LogLineSerializer> snapshot;

            // Outputs
            std::size_t content_length = 0;
            std::size_t bytes_written = 0;
            int lines = 0;
            int status_code = 0;
            std::int64_t duration_millis = 0;
            // On failure: what went wrong, beyond the Result (e.g. "write returned -1"), and the
            // internal heap at that moment, for the LogStatusNotification customData.
            std::string failure_detail;
            std::string heap_at_failure;

            // Set by the OCPP task to stop the worker early (a newer GetLog request, or shutdown).
            std::atomic<bool> cancel {false};
            std::atomic<Result> result {Result::kRunning};
        };

        /**
         * The upload worker thread. std::thread throws when the thread can't be created, and on
         * ESP-IDF, built without exceptions, that aborts the whole firmware; start() reports the
         * failure instead. Not thread safe: only used from the OCPP task.
         */
        class UploadThread {
        public:
            UploadThread() = default;
            UploadThread(UploadThread const&) = delete;
            UploadThread& operator=(UploadThread const&) = delete;

            ~UploadThread() {
                join();
            }

            // Returns false, and runs nothing, if the thread couldn't be created.
            bool start(std::function<void()> fn);

            [[nodiscard]] bool joinable() const;
            void join();

        private:
#if defined(ESP_PLATFORM)
            pthread_t thread_ {};
            bool started_ = false;
#else
            std::thread thread_;
#endif
        };
    }

    class GetLogsModule : public ServiceStatefulGeneral {
    private:
        // The upload runs on its own thread so the OCPP task isn't blocked while it streams the log.
        // The stack needs room for the TLS handshake in RestConnectionInterface::open().
        static constexpr int kUploadTaskStackBytes = 10*1024;
        // Rendered lines are collected into chunks of this size before being written, rather than
        // being written one line (and one TLS record) at a time.
        static constexpr std::size_t kUploadWriteChunkBytes = 4*1024;
        static constexpr int kPriorityLogStatusNotification = 100;

        // Note: the log buffer is one block allocated once up front (from PSRAM on ESP32) because it
        // is written from the logging callback, which runs on arbitrary tasks and must not allocate.
        // Records are variable length, so the size is a byte budget rather than a line count.
        // kMaxLogLineBytes is the truncation point for a single line; overflow is recorded per line
        // and rendered into the uploaded log rather than being dropped silently.
        static constexpr int kLogBufferBytes = 64*1024;
        static constexpr int kMaxLogLineBytes = 2048;
        // Lines wait in the log buffer until this many bytes have built up, and are then compressed
        // together into one block of log_queue_. The rest of the buffer is headroom for bursts of
        // lines logged while the OCPP task is busy.
        static constexpr std::size_t kLogBlockBytes = 16*1024;

        // Note: arbitrary random assigned ID
        static constexpr std::uint64_t kOperationGroupId = 0xDB0A571F9D6E2A10ull;

    public:
        explicit GetLogsModule(
                std::shared_ptr<PlatformInterface> platform,
                std::shared_ptr<PendingMessagesModule> pending_messages,
                std::shared_ptr<StationInterface> station
        );

        ~GetLogsModule() override;

    private:
        void runUnconditionally() override;
        void flushLogMessages(bool flush_all);

        std::optional<ocpp2_0::ResponseToRequest<ocpp2_0::GetLogResponse>>
        onGetLogReq(const ocpp2_0::GetLogRequest& request) override;

        std::optional<ocpp1_6::ResponseToRequest<ocpp1_6::TriggerMessageRsp>>
        onTriggerMessageReq(const ocpp1_6::TriggerMessageReq &req) override;

        std::optional<ocpp2_0::ResponseToRequest<ocpp2_0::TriggerMessageResponse>>
        onTriggerMessageReq(const ocpp2_0::TriggerMessageRequest &req) override;

    private:
        void reportQueueSize();
        void uploadLogs();
        void startUploadAttempt();
        void finishUploadAttempt();
        void stopUploadJob();
        static void runUploadJob(std::shared_ptr<PlatformInterface> platform, std::shared_ptr<detail::UploadJob> job);
        static std::string renderLine(detail::LogLine const& line);
        static std::string describeHeap();
        std::optional<ocpp2_0::LogStatusNotificationCustomData> failureCustomData(detail::UploadJob const& job) const;
        void checkAndUpdateStatus(
                ocpp2_0::UploadLogStatusEnumType status,
                std::optional<ocpp2_0::LogStatusNotificationCustomData> custom_data = std::nullopt
        );

    private:
        std::shared_ptr<PlatformInterface> platform_;
        std::shared_ptr<PendingMessagesModule> pending_messages_;
        std::shared_ptr<StationInterface> station_;
        std::shared_ptr<Settings> settings_;
        std::shared_ptr<logging::LoggingListenerFunction> listener_;

        std::optional<detail::UploadState> operation_ = std::nullopt;
        // The upload attempt in progress, if any. Only touched from the OCPP task.
        std::shared_ptr<detail::UploadJob> upload_job_ = nullptr;
        detail::UploadThread upload_thread_;
        // Slot 1 of 4: see StatusReportInterval.
        StaggeredReportTimer queue_size_report_timer_ {1};
        using LogBuffer = LogMessageQueue;

        LogBuffer log_buffer_ {kLogBufferBytes, kMaxLogLineBytes};

        // Note: only touched from the consuming task, so it needs no synchronization.
        int truncated_lines_ = 0;

        std::atomic<int> index_ = 0;
        CompressedQueueCustom<detail::LogLine, detail::LogLineSerializer> log_queue_;
    };
}

#endif //CHARGELAB_OPEN_FIRMWARE_GET_LOGS_MODULE_H
