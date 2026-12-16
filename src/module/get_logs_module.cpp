#include "openocpp/module/get_logs_module.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

namespace chargelab {

GetLogsModule::GetLogsModule(
        std::shared_ptr<PlatformInterface> platform,
        std::shared_ptr<PendingMessagesModule> pending_messages
)
    : platform_(std::move(platform)),
      pending_messages_(std::move(pending_messages))
{
    assert(platform_ != nullptr);
    settings_ = platform_->getSettings();
    assert(settings_ != nullptr);

    // Note: this callback runs on whichever task emitted the log message, concurrently with
    // flushLogMessages on the OCPP task. It must not allocate and must not block: log_buffer_
    // preallocates all of its slots for exactly that reason.
    listener_ = std::make_shared<logging::LoggingListenerFunction>([&](logging::LogMetadata const& metadata, std::string_view const& message) {
        // Note: rendered into a stack buffer rather than a std::string to keep this path allocation free.
        char prefix_buffer[64];
        std::size_t prefix_length = 0;
        auto const appendPrefix = [&](int written) {
            if (written > 0) {
                prefix_length = std::min(prefix_length + (std::size_t)written, sizeof(prefix_buffer) - 1);
            }
        };
#if defined(LOG_WITH_FILE_AND_LINE)
        // Note: metadata.file is a string_view and is not guaranteed to be null terminated.
        appendPrefix(std::snprintf(
                prefix_buffer, sizeof(prefix_buffer), "[%.*s:%d]",
                (int)metadata.file.size(), metadata.file.data(), metadata.line
        ));
#endif
        // Note: lines forwarded from other ESP-IDF components carry their log tag as the component,
        // which is the only way to tell them apart from the OCPP stack's own lines in the upload.
        if (!metadata.component.empty() && prefix_length < sizeof(prefix_buffer) - 1) {
            appendPrefix(std::snprintf(
                    prefix_buffer + prefix_length, sizeof(prefix_buffer) - prefix_length, "[%.*s] ",
                    (int)metadata.component.size(), metadata.component.data()
            ));
        }
        std::string_view const prefix {prefix_buffer, prefix_length};

        log_buffer_.pushBack(
                index_++,
                platform_->systemClockNow(),
                metadata.level,
                prefix,
                message
        );
    });

    logging::RegisterLoggingListener(listener_); // register this callback to the global listener

    CHARGELAB_LOG_MESSAGE(info) << "Size of platform pointer: " << sizeof(platform_);
    CHARGELAB_LOG_MESSAGE(info) << "Size of operation: " << sizeof(operation_);
    CHARGELAB_LOG_MESSAGE(info) << "Size of listener: " << sizeof(*listener_);
    CHARGELAB_LOG_MESSAGE(info) << "Size of queue: " << sizeof(log_queue_);
    CHARGELAB_LOG_MESSAGE(info) << "Size of buffer: " << log_buffer_.capacityBytes();
}

GetLogsModule::~GetLogsModule() {
    // Note: the listener captures this by reference, so it has to be removed from the global list
    // before the members it touches are destroyed.
    logging::UnregisterLoggingListener(listener_);
}

void GetLogsModule::runUnconditionally() {
    reportQueueSize();
    uploadLogs();
    flushLogMessages();
}

void GetLogsModule::flushLogMessages() {
    // Note: this runs on the OCPP task. Entries are copied out of log_buffer_ and only then turned
    // into heap-allocated LogLines, so the log-emitting tasks never allocate or take ownership.
    LogBuffer::Entry entry {};
    std::string message;
    for (int i=0; i < kMaxFlushPerCall; i++) {
        if (!log_buffer_.popFront(entry, message)) {
            break;
        }

        if (entry.truncated()) {
            // Note: recorded inline so a truncated line is identifiable in the uploaded log itself,
            // not just in the counters.
            message += "...[+" + std::to_string(entry.truncated_bytes) + " bytes truncated]";
            truncated_lines_++;
        }

        log_queue_.pushBack(detail::LogLine{
                entry.message_index,
                entry.timestamp,
                entry.logLevel(),
                std::move(message)
        });
    }

    // Note: LogMaxRetainedBytes caps the compressed size. Whole blocks are dropped rather than
    // individual records so trimming never has to decompress and recompress the retained history.
    log_queue_.dropFrontBlocksUntil((std::size_t)settings_->LogMaxRetainedBytes.getValue());
}

std::optional<ocpp2_0::ResponseToRequest<ocpp2_0::GetLogResponse>>
GetLogsModule::onGetLogReq(const ocpp2_0::GetLogRequest& request) {
    if (!uri::parseHttpUri(request.log.remoteLocation.value()).has_value()) {
        CHARGELAB_LOG_MESSAGE(warning) << "Bad remoteLocation: " << request.log.remoteLocation.value();
        return ocpp2_0::GetLogResponse {ocpp2_0::LogStatusEnumType::kRejected};
    }

    std::string filename = settings_->ChargerSerialNumber.getValue();
    switch (request.logType) {
        case ocpp2_0::LogEnumType::kValueNotFoundInEnum:
            CHARGELAB_LOG_MESSAGE(warning) << "Bad logType in request";
            return ocpp2_0::GetLogResponse {ocpp2_0::LogStatusEnumType::kRejected};

        case ocpp2_0::LogEnumType::kDiagnosticsLog:
            filename += "-diagnostics-";
            break;

        case ocpp2_0::LogEnumType::kSecurityLog:
            filename += "-security-";
            break;
    }
    filename += std::to_string(platform_->systemClockNow()/1000) + ".txt";

    ocpp2_0::LogStatusEnumType status;
    if (!operation_.has_value()) {
        // N01.FR.01
        status = ocpp2_0::LogStatusEnumType::kAccepted;
    } else {
        // N01.FR.12
        status = ocpp2_0::LogStatusEnumType::kAcceptedCanceled;

        // N01.FR.20
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kAcceptedCanceled);
    }

    operation_ = detail::UploadState {request, filename};
    return ocpp2_0::GetLogResponse {status, filename};
}

std::optional<ocpp1_6::ResponseToRequest<ocpp1_6::TriggerMessageRsp>>
GetLogsModule::onTriggerMessageReq(const ocpp1_6::TriggerMessageReq &req) {
    (void)req;
    return std::nullopt;
}

std::optional<ocpp2_0::ResponseToRequest<ocpp2_0::TriggerMessageResponse>>
GetLogsModule::onTriggerMessageReq(const ocpp2_0::TriggerMessageRequest &req) {
    if (req.requestedMessage != ocpp2_0::MessageTriggerEnumType::kLogStatusNotification)
        return std::nullopt;

    if (req.evse.has_value() || !operation_.has_value()) {
        pending_messages_->sendRequest2_0(
                ocpp2_0::LogStatusNotificationRequest {
                        ocpp2_0::UploadLogStatusEnumType::kIdle
                },
                PendingMessagePolicy {
                        PendingMessageType::kNotificationEvent,
                        kOperationGroupId,
                        settings_->NotificationMessageDefaultRetries.getValue(),
                        settings_->NotificationMessageDefaultRetryInterval.getValue(),
                        kPriorityLogStatusNotification,
                        false,
                        false
                }
        );
    } else {
        operation_->last_status2_0 = std::nullopt;
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploading);
    }

    return ocpp2_0::TriggerMessageResponse {ocpp2_0::TriggerMessageStatusEnumType::kAccepted};
}

void GetLogsModule::reportQueueSize() {
    auto const now = platform_->steadyClockNow();
    if (last_queue_size_report_.has_value()) {
        auto const delta = now - last_queue_size_report_.value();
        if (delta < kQueueReportFrequencySeconds*1000)
            return;
    }

    last_queue_size_report_ = now;

    auto const dropped = log_buffer_.takeDropped();
    if (dropped > 0) {
        CHARGELAB_LOG_MESSAGE(warning) << "Dropped " << dropped << " log messages - buffer overran between flushes";
    }
    if (truncated_lines_ > 0) {
        CHARGELAB_LOG_MESSAGE(warning) << "Truncated " << truncated_lines_ << " log messages longer than " << log_buffer_.maxLineBytes() << " bytes";
        truncated_lines_ = 0;
    }

    CHARGELAB_LOG_MESSAGE(info) << "Total log queue size: " << log_queue_.totalBytes();
}

void GetLogsModule::uploadLogs() {
    if (!operation_.has_value())
        return;

    if ((int)operation_->total_failures > optional::GetOrDefault(operation_->request.retries, 0)) {
        // N01.FR.10
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure);
        operation_ = std::nullopt;
        return;
    }

    if (!checkOrRetryConnection())
        return;
    if (!operation_->first_attempt.has_value())
        operation_->first_attempt = platform_->steadyClockNow();

    checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploading);

    bool wrote_first = false;
    bool ran_out_of_time = false;
    auto const start_ts = platform_->steadyClockNow();
    {
        bool only_security_logs = operation_->request.logType == ocpp2_0::LogEnumType::kSecurityLog;
        log_queue_.visit([&] (std::string_view const&, detail::LogLine const& line) {
            if (ran_out_of_time)
                return;
            if (operation_->connection == nullptr)
                return;
            if (operation_->bytes_written >= operation_->content_length)
                return;

            if (wrote_first) {
                if (platform_->steadyClockNow() - start_ts > kUploadStepMaxTimeMillis) {
                    ran_out_of_time = true;
                    return;
                }
            }

            auto const& log = operation_->request.log;
            if (log.oldestTimestamp.has_value() && log.oldestTimestamp->isAfter(line.timestamp, false))
                return;
            if (log.latestTimestamp.has_value() && log.latestTimestamp->isBefore(line.timestamp, false))
                return;
            if (only_security_logs && line.message.find("[security]") == std::string::npos)
                return;

            // Note: allowing for integer overflow; checking if message_index < min_index
            if (line.message_index - operation_->min_index < 0)
                return;

            // Note: allowing for integer overflow; checking if message_index > max_index
            if (line.message_index - operation_->max_index > 0)
                return;

            // Note: allowing for integer overflow; checking if message_index <= last_index
            if (line.message_index - operation_->last_index <= 0)
                return;

            // Truncate the message to fit in the original content_length
            auto message = renderLine(line);
            if (operation_->bytes_written + message.size() > operation_->content_length) {
                auto const truncated = operation_->bytes_written + message.size() - operation_->content_length;
                message.resize(std::min(std::max((std::size_t)0, truncated), message.size()));
            }

            if (!operation_->connection->write(message.data(), message.size())) {
                CHARGELAB_LOG_MESSAGE(info) << "Failed writing payload at " << operation_->bytes_written << " bytes";
                checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure);
                operation_->total_failures++;
                operation_->connection = nullptr;
                return;
            }

            operation_->last_index = line.message_index;
            operation_->bytes_written += message.size();
            wrote_first = true;
        });
    }

    if (ran_out_of_time)
        return;
    if (operation_->connection == nullptr)
        return;

    std::string buffer;
    while (operation_->bytes_written < operation_->content_length) {
        // Note: this can happen if log lines are removed while an upload operation is in progress
        buffer.resize(std::min((std::size_t)1024, operation_->content_length - operation_->bytes_written), ' ');

        if (!operation_->connection->write(buffer.data(), buffer.size())) {
            CHARGELAB_LOG_MESSAGE(warning) << "Failed writing padding to server";
            checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure);
            operation_->total_failures++;
            operation_->connection = nullptr;
            return;
        }

        CHARGELAB_LOG_MESSAGE(warning) << "Added padding: " << buffer.size() << " bytes";
        operation_->bytes_written += buffer.size();
    }

    if (!operation_->connection->send()) {
        CHARGELAB_LOG_MESSAGE(warning) << "Failed finishing HTTP request";
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure);
        operation_->total_failures++;
        operation_->connection = nullptr;
        return;
    }

    auto const status = operation_->connection->getStatusCode();
    if (status == 403) {
        CHARGELAB_LOG_MESSAGE(warning) << "Unauthorized response from server: " << status;
        // N01.FR.10
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kPermissionDenied);
        operation_->total_failures++;
        operation_->connection = nullptr;
        return;
    }
    if (status < 200 || status >= 300) {
        CHARGELAB_LOG_MESSAGE(warning) << "Unexpected status code: " << status;
        // N01.FR.10
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kBadMessage);
        operation_->total_failures++;
        operation_->connection = nullptr;
        return;
    }

    auto const duration_millis = static_cast<std::int64_t>(platform_->steadyClockNow() - operation_->attempt_start);
    CHARGELAB_LOG_MESSAGE(warning) << "Upload succeeded - response was: " << status
                                   << " (" << operation_->bytes_written << " bytes in " << duration_millis << " ms, "
                                   << "attempt " << (operation_->total_failures + 1) << ")";
    checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploaded);
    operation_ = std::nullopt;
}

namespace {
    // Renders the timestamp as a quoted ISO 8601 UTC time with milliseconds. The shared DateTime
    // formatter is not used here because it drops the milliseconds, and it also produces every
    // timestamp sent over OCPP, whose wire format should stay unchanged.
    std::string renderTimestamp(SystemTimeMillis timestamp) {
        auto const millis = static_cast<std::int64_t>(timestamp);
        std::time_t seconds = static_cast<std::time_t>(millis / 1000);
        int millisecond = static_cast<int>(millis % 1000);
        if (millisecond < 0) {
            seconds -= 1;
            millisecond += 1000;
        }

        std::tm tm {};
        if (gmtime_r(&seconds, &tm) == nullptr) {
            return "null";
        }

        char buffer[40];
        std::snprintf(buffer, sizeof(buffer), "\"%04d-%02d-%02dT%02d:%02d:%02d.%03dZ\"",
                      tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                      tm.tm_hour, tm.tm_min, tm.tm_sec, millisecond);
        return buffer;
    }
}

std::string GetLogsModule::renderLine(detail::LogLine const& line) {
    std::string result;
    result += "[" + renderTimestamp(line.timestamp) + "] ";
    result += "[" + write_json_to_string(line.level) + "] ";
    result += line.message;
    result += "\n";
    return result;
}

bool GetLogsModule::checkOrRetryConnection() {
    if (!operation_.has_value())
        return false;
    if (operation_->connection != nullptr)
        return true;

    if (operation_->first_attempt.has_value()) {
        auto const delta_seconds = (platform_->steadyClockNow() - operation_->first_attempt.value())/1000;
        auto const interval = optional::GetOrDefault(operation_->request.retryInterval, 0);
        if (delta_seconds < interval*operation_->total_failures)
            return false;
    }

    auto const uri = operation_->request.log.remoteLocation.value();
    CHARGELAB_LOG_MESSAGE(info) << "Uploading logs to: " << uri;
    operation_->attempt_start = platform_->steadyClockNow();
    operation_->connection = platform_->putRequest(uri);
    if (operation_->connection == nullptr) {
        CHARGELAB_LOG_MESSAGE(warning) << "Failed creating post request for: " << uri;
        // N01.FR.10
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure);
        operation_->total_failures++;
        return false;
    }

    // Compute the size and index limits
    std::optional<int> min_index = std::nullopt;
    std::optional<int> max_index = std::nullopt;
    std::size_t content_length = 0;
    {
        log_queue_.visit([&] (std::string_view const&, detail::LogLine const& line) {
            auto const& log = operation_->request.log;
            if (log.oldestTimestamp.has_value() && log.oldestTimestamp->isAfter(line.timestamp, false))
                return;
            if (log.latestTimestamp.has_value() && log.latestTimestamp->isBefore(line.timestamp, false))
                return;

            if (!min_index.has_value()) {
                min_index = line.message_index;
            } else {
                // Note: allowing for integer overflow; checking if message_index < min_index
                if (line.message_index - min_index.value() < 0)
                    min_index = line.message_index;
            }

            if (!max_index.has_value()) {
                max_index = line.message_index;
            } else {
                // Note: allowing for integer overflow; checking if message_index > max_index
                if (line.message_index - max_index.value() > 0)
                    max_index = line.message_index;
            }

            content_length += renderLine(line).size();
        });
    }

    operation_->bytes_written = 0;
    operation_->content_length = content_length;
    operation_->min_index = optional::GetOrDefault(min_index, 0);
    operation_->max_index = optional::GetOrDefault(max_index, 0);
    operation_->last_index = optional::GetOrDefault(min_index, 0) - 1;

    // N01.FR.19
    operation_->connection->setHeader("Content-Type", "text/plain");
    operation_->connection->setHeader("Content-Disposition", operation_->filename);

    if (!operation_->connection->open(content_length)) {
        CHARGELAB_LOG_MESSAGE(warning) << "Failed opening connection to server";
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure);
        operation_->total_failures++;
        operation_->connection = nullptr;
    } else {
        CHARGELAB_LOG_MESSAGE(info) << "Connection opened to server - uploading " << content_length << " bytes...";
    }

    return true;
}

void GetLogsModule::checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType status) {
    if (operation_->last_status2_0 == std::make_optional(status))
        return;

    pending_messages_->sendRequest2_0(
            ocpp2_0::LogStatusNotificationRequest {
                    status,
                    operation_->request.requestId
            },
            PendingMessagePolicy {
                    PendingMessageType::kNotificationEvent,
                    kOperationGroupId,
                    settings_->NotificationMessageDefaultRetries.getValue(),
                    settings_->NotificationMessageDefaultRetryInterval.getValue(),
                    kPriorityLogStatusNotification,
                    false,
                    false
            }
    );

    operation_->last_status2_0 = status;
}

} // namespace chargelab
