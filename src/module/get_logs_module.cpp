#include "openocpp/module/get_logs_module.h"

#include <algorithm>
#include <cstdio>
#include <ctime>

#if defined(ESP_PLATFORM)
#include "esp_heap_caps.h"
#include "esp_pthread.h"
#endif

namespace chargelab {

#if defined(ESP_PLATFORM)
bool detail::UploadThread::start(std::function<void()> fn) {
    join();

    // Note: pthread_create returns an error rather than throwing like std::thread. It takes the
    // stack size, priority and stack memory from the calling thread's esp_pthread config.
    auto* const heap_fn = new std::function<void()>(std::move(fn));
    auto const entry = [](void* arg) -> void* {
        std::unique_ptr<std::function<void()>> const owned {static_cast<std::function<void()>*>(arg)};
        (*owned)();
        return nullptr;
    };
    if (pthread_create(&thread_, nullptr, entry, heap_fn) != 0) {
        delete heap_fn;
        return false;
    }
    started_ = true;
    return true;
}

bool detail::UploadThread::joinable() const {
    return started_;
}

void detail::UploadThread::join() {
    if (started_) {
        pthread_join(thread_, nullptr);
        started_ = false;
    }
}
#else
bool detail::UploadThread::start(std::function<void()> fn) {
    join();
    thread_ = std::thread(std::move(fn));
    return true;
}

bool detail::UploadThread::joinable() const {
    return thread_.joinable();
}

void detail::UploadThread::join() {
    if (thread_.joinable()) {
        thread_.join();
    }
}
#endif

GetLogsModule::GetLogsModule(
        std::shared_ptr<PlatformInterface> platform,
        std::shared_ptr<PendingMessagesModule> pending_messages,
        std::shared_ptr<StationInterface> station
)
    : platform_(std::move(platform)),
      pending_messages_(std::move(pending_messages)),
      station_(std::move(station))
{
    assert(platform_ != nullptr);
    assert(station_ != nullptr);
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
        // The OCPP stack's own lines have no component and are tagged with the emitting function
        // instead, matching the "[function]" prefix on the console.
        std::string_view const tag = metadata.component.empty() ? metadata.function : metadata.component;
        if (!tag.empty() && prefix_length < sizeof(prefix_buffer) - 1) {
            appendPrefix(std::snprintf(
                    prefix_buffer + prefix_length, sizeof(prefix_buffer) - prefix_length, "[%.*s] ",
                    (int)tag.size(), tag.data()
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
    // Note: the worker holds its own references to the platform and its job, but has to finish
    // before the module goes away.
    stopUploadJob();

    // Note: the listener captures this by reference, so it has to be removed from the global list
    // before the members it touches are destroyed.
    logging::UnregisterLoggingListener(listener_);
}

void GetLogsModule::runUnconditionally() {
    reportQueueSize();
    uploadLogs();
    flushLogMessages(false);
}

void GetLogsModule::flushLogMessages(bool flush_all) {
    // Note: this runs on the OCPP task. Entries are copied out of log_buffer_ and only then turned
    // into heap-allocated LogLines, so the log-emitting tasks never allocate or take ownership.
    //
    // Only the lines waiting at the start are flushed, so lines logged meanwhile can't keep this going.
    int remaining = log_buffer_.size();
    while (remaining > 0 && (flush_all || log_buffer_.pendingBytes() >= kLogBlockBytes)) {
        std::size_t block_bytes = 0;
        bool const compressed = log_queue_.appendBlock([&]() -> std::optional<detail::LogLine> {
            LogBuffer::Entry entry {};
            std::string message;
            if (remaining <= 0 || block_bytes >= kLogBlockBytes) {
                return std::nullopt;
            }
            if (!log_buffer_.popFront(entry, message)) {
                remaining = 0;
                return std::nullopt;
            }
            remaining--;
            block_bytes += LogBuffer::kHeaderBytes + entry.length;

            if (entry.truncated()) {
                // Note: recorded inline so a truncated line is identifiable in the uploaded log itself,
                // not just in the counters.
                message += "...[+" + std::to_string(entry.truncated_bytes) + " bytes truncated]";
                truncated_lines_++;
            }

            return detail::LogLine {
                    entry.message_index,
                    entry.timestamp,
                    entry.logLevel(),
                    std::move(message)
            };
        });
        if (!compressed) {
            // Note: out of memory. The lines stay in log_buffer_ for the next call.
            break;
        }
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

        // The attempt in progress, if any, stops early; uploadLogs then discards its result and
        // starts on this request.
        if (upload_job_ != nullptr) {
            upload_job_->cancel = true;
        }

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
    if (!queue_size_report_timer_.isDue(now, StatusReportInterval::currentSeconds(*settings_, now))) {
        return;
    }

    auto const dropped = log_buffer_.takeDropped();
    if (dropped > 0) {
        CHARGELAB_LOG_MESSAGE(warning) << "Dropped " << dropped << " log messages - buffer overran between flushes";
    }
    if (truncated_lines_ > 0) {
        CHARGELAB_LOG_MESSAGE(warning) << "Truncated " << truncated_lines_ << " log messages longer than " << log_buffer_.maxLineBytes() << " bytes";
        truncated_lines_ = 0;
    }

    CHARGELAB_LOG_MESSAGE(info) << "Total log queue size: " << log_queue_.totalBytes()
                                << " (" << log_buffer_.pendingBytes() << " bytes waiting to be compressed)";
}

void GetLogsModule::uploadLogs() {
    if (upload_job_ != nullptr) {
        if (upload_job_->result.load() == detail::UploadJob::Result::kRunning) {
            return;
        }
        finishUploadAttempt();
        return;
    }

    if (!operation_.has_value()) {
        return;
    }

    if ((int)operation_->total_failures > optional::GetOrDefault(operation_->request.retries, 0)) {
        // N01.FR.10
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploadFailure, operation_->last_failure);
        operation_ = std::nullopt;
        return;
    }

    if (operation_->first_attempt.has_value()) {
        auto const delta_seconds = (platform_->steadyClockNow() - operation_->first_attempt.value())/1000;
        auto const interval = optional::GetOrDefault(operation_->request.retryInterval, 0);
        if (delta_seconds < interval*operation_->total_failures) {
            return;
        }
    } else {
        operation_->first_attempt = platform_->steadyClockNow();
    }

    startUploadAttempt();
}

void GetLogsModule::startUploadAttempt() {
    auto job = std::make_shared<detail::UploadJob>();
    auto const& log = operation_->request.log;
    job->uri = log.remoteLocation.value();
    job->filename = operation_->filename;
    if (log.oldestTimestamp.has_value()) {
        job->oldest_timestamp = log.oldestTimestamp->getTimestamp();
    }
    if (log.latestTimestamp.has_value()) {
        job->latest_timestamp = log.latestTimestamp->getTimestamp();
    }
    job->only_security_logs = operation_->request.logType == ocpp2_0::LogEnumType::kSecurityLog;

    // Include the lines still waiting to be compressed.
    flushLogMessages(true);

    // Note: a copy of the compressed blocks (a memcpy, mostly into PSRAM), so the worker never
    // touches log_queue_, and lines added or trimmed during the upload don't affect it.
    job->snapshot = log_queue_;

    CHARGELAB_LOG_MESSAGE(info) << "Uploading logs to: " << job->uri
                                << " (attempt " << (operation_->total_failures + 1) << ", "
                                << job->snapshot.totalBytes() << " compressed bytes)";
    checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploading);

    upload_job_ = job;

    auto const run = [platform = platform_, job]() {
        runUploadJob(platform, job);
    };

#if defined(ESP_PLATFORM)
    // Note: the thread takes its stack size, priority and stack memory from the calling thread's
    // pthread config, so set it for this thread only and put the defaults back afterwards. Priority 0
    // matches the OCPP and EVSE tasks, so decompressing the log doesn't starve them.
    //
    // The stack goes in PSRAM because internal RAM is scarce: a 10 KB internal block isn't always
    // free, and failing to start the upload over it is worse than a slower stack. That's safe here
    // because the worker only renders lines and writes to the connection; it never writes flash,
    // which a task with its stack in PSRAM must not do.
    auto config = esp_pthread_get_default_config();
    config.stack_size = kUploadTaskStackBytes;
    config.prio = 0;
    config.thread_name = "LOG_UPLOAD";
    config.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    esp_pthread_set_cfg(&config);

    bool started = upload_thread_.start(run);
    if (!started) {
        // Note: no PSRAM, or none free.
        config.stack_alloc_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        esp_pthread_set_cfg(&config);
        started = upload_thread_.start(run);
    }

    auto const defaults = esp_pthread_get_default_config();
    esp_pthread_set_cfg(&defaults);
#else
    bool const started = upload_thread_.start(run);
#endif

    if (!started) {
        // Note: counted as a failed attempt in finishUploadAttempt(), so the request's retries apply.
        CHARGELAB_LOG_MESSAGE(error) << "Couldn't start the log upload thread (out of memory)";
        job->failure_detail = "couldn't start the upload thread";
        job->heap_at_failure = describeHeap();
        job->result = detail::UploadJob::Result::kStartFailed;
    }
}

void GetLogsModule::finishUploadAttempt() {
    using Result = detail::UploadJob::Result;

    if (upload_thread_.joinable()) {
        upload_thread_.join();
    }
    auto const job = std::move(upload_job_);
    upload_job_ = nullptr;

    // Note: canceled when a newer GetLog request replaced the one this attempt belonged to; that
    // request starts its own attempt on the next call.
    auto const result = job->result.load();
    if (job->cancel.load() || result == Result::kCanceled || !operation_.has_value()) {
        CHARGELAB_LOG_MESSAGE(info) << "Canceled log upload to: " << job->uri;
        return;
    }

    if (result == Result::kSucceeded) {
        CHARGELAB_LOG_MESSAGE(warning) << "Upload succeeded - response was: " << job->status_code
                                       << " (" << job->bytes_written << " bytes, " << job->lines << " lines in "
                                       << job->duration_millis << " ms, attempt " << (operation_->total_failures + 1) << ")";
        checkAndUpdateStatus(ocpp2_0::UploadLogStatusEnumType::kUploaded);
        operation_ = std::nullopt;
        return;
    }

    // N01.FR.10
    auto status = ocpp2_0::UploadLogStatusEnumType::kUploadFailure;
    if (result == Result::kPermissionDenied) {
        status = ocpp2_0::UploadLogStatusEnumType::kPermissionDenied;
    } else if (result == Result::kBadStatus) {
        status = ocpp2_0::UploadLogStatusEnumType::kBadMessage;
    }

    CHARGELAB_LOG_MESSAGE(warning) << "Log upload attempt " << (operation_->total_failures + 1) << " failed after "
                                   << job->duration_millis << " ms (" << job->bytes_written << " of "
                                   << job->content_length << " bytes written; " << job->failure_detail
                                   << (job->heap_at_failure.empty() ? "" : "; ") << job->heap_at_failure << ")";
    operation_->last_failure = failureCustomData(*job);
    checkAndUpdateStatus(status, operation_->last_failure);
    operation_->total_failures++;
}

void GetLogsModule::stopUploadJob() {
    if (upload_job_ != nullptr) {
        upload_job_->cancel = true;
    }
    if (upload_thread_.joinable()) {
        upload_thread_.join();
    }
    upload_job_ = nullptr;
}

void GetLogsModule::runUploadJob(std::shared_ptr<PlatformInterface> platform, std::shared_ptr<detail::UploadJob> job) {
    using Result = detail::UploadJob::Result;

    auto const start = platform->steadyClockNow();
    auto const finish = [&](Result result) {
        job->duration_millis = static_cast<std::int64_t>(platform->steadyClockNow() - start);
        if (result != Result::kSucceeded && result != Result::kCanceled) {
            // Note: taken here, on the worker, as close to the failure as we can get.
            job->heap_at_failure = describeHeap();
        }
        job->result = result;
    };

    CHARGELAB_TRY {
        auto const included = [&](detail::LogLine const& line) {
            auto const timestamp = static_cast<std::int64_t>(line.timestamp);
            if (job->oldest_timestamp.has_value() && timestamp < static_cast<std::int64_t>(job->oldest_timestamp.value())) {
                return false;
            }
            if (job->latest_timestamp.has_value() && timestamp > static_cast<std::int64_t>(job->latest_timestamp.value())) {
                return false;
            }
            if (job->only_security_logs && line.message.find("[security]") == std::string::npos) {
                return false;
            }
            return true;
        };

        // First pass: the Content-Length. The snapshot can't change, so the second pass renders
        // exactly the same bytes.
        job->snapshot.visit([&](std::string_view const&, detail::LogLine const& line) {
            if (job->cancel.load() || !included(line)) {
                return;
            }
            job->content_length += renderLine(line).size();
            job->lines++;
        });
        if (job->cancel.load()) {
            finish(Result::kCanceled);
            return;
        }

        auto connection = platform->putRequest(job->uri);
        if (connection == nullptr) {
            CHARGELAB_LOG_MESSAGE(warning) << "Failed creating put request for: " << job->uri;
            job->failure_detail = "couldn't create the PUT request";
            finish(Result::kConnectFailed);
            return;
        }

        // N01.FR.19
        connection->setHeader("Content-Type", "text/plain");
        connection->setHeader("Content-Disposition", job->filename);
        if (!connection->open(job->content_length)) {
            CHARGELAB_LOG_MESSAGE(warning) << "Failed opening connection to server";
            job->failure_detail = "couldn't open the connection";
            finish(Result::kOpenFailed);
            return;
        }
        CHARGELAB_LOG_MESSAGE(info) << "Connection opened to server - uploading " << job->content_length
                                    << " bytes (" << job->lines << " lines)...";

        // Second pass: render and send, in chunks rather than one write per line.
        std::string chunk;
        chunk.reserve(kUploadWriteChunkBytes);
        bool failed = false;
        auto const flush = [&]() {
            std::size_t offset = 0;
            while (offset < chunk.size()) {
                auto const written = connection->write(chunk.data() + offset, (int)(chunk.size() - offset));
                if (written <= 0) {
                    CHARGELAB_LOG_MESSAGE(warning) << "Failed writing payload at " << (job->bytes_written + offset)
                                                   << " bytes: " << written;
                    job->bytes_written += offset;
                    job->failure_detail = "write returned " + std::to_string(written);
                    return false;
                }
                offset += (std::size_t)written;
            }
            job->bytes_written += chunk.size();
            chunk.clear();
            return true;
        };

        job->snapshot.visit([&](std::string_view const&, detail::LogLine const& line) {
            if (failed || job->cancel.load() || !included(line)) {
                return;
            }
            chunk += renderLine(line);
            if (chunk.size() >= kUploadWriteChunkBytes && !flush()) {
                failed = true;
            }
        });
        if (!failed && !job->cancel.load() && !chunk.empty() && !flush()) {
            failed = true;
        }
        if (job->cancel.load()) {
            finish(Result::kCanceled);
            return;
        }
        if (failed) {
            finish(Result::kWriteFailed);
            return;
        }

        if (!connection->send()) {
            CHARGELAB_LOG_MESSAGE(warning) << "Failed finishing HTTP request";
            job->failure_detail = "no response from the server";
            finish(Result::kSendFailed);
            return;
        }

        job->status_code = connection->getStatusCode();
        if (job->status_code == 403) {
            CHARGELAB_LOG_MESSAGE(warning) << "Unauthorized response from server: " << job->status_code;
            job->failure_detail = "HTTP " + std::to_string(job->status_code);
            finish(Result::kPermissionDenied);
            return;
        }
        if (job->status_code < 200 || job->status_code >= 300) {
            CHARGELAB_LOG_MESSAGE(warning) << "Unexpected status code: " << job->status_code;
            job->failure_detail = "HTTP " + std::to_string(job->status_code);
            finish(Result::kBadStatus);
            return;
        }

        finish(Result::kSucceeded);
    } CHARGELAB_CATCH {
        CHARGELAB_LOG_MESSAGE(error) << "Log upload failed unexpectedly: " << e.what();
        job->failure_detail = std::string("exception: ") + e.what();
        finish(Result::kException);
    }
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

std::string GetLogsModule::describeHeap() {
#if defined(ESP_PLATFORM)
    char text[80];
    std::snprintf(text, sizeof(text), "internal heap %u free, largest block %u",
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                  (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    return text;
#else
    return {};
#endif
}

std::optional<ocpp2_0::LogStatusNotificationCustomData>
GetLogsModule::failureCustomData(detail::UploadJob const& job) const {
    using Result = detail::UploadJob::Result;

    auto const vendor_id = station_->getLogUploadDataVendorId();
    if (!vendor_id.has_value())
        return std::nullopt;

    char const* reason = "UploadFailed";
    switch (job.result.load()) {
        case Result::kStartFailed: reason = "StartFailed"; break;
        case Result::kConnectFailed: reason = "RequestFailed"; break;
        case Result::kOpenFailed: reason = "ConnectFailed"; break;
        case Result::kWriteFailed: reason = "WriteFailed"; break;
        case Result::kSendFailed: reason = "NoResponse"; break;
        case Result::kPermissionDenied:
        case Result::kBadStatus: reason = "HttpStatus"; break;
        case Result::kException: reason = "Exception"; break;
        case Result::kRunning:
        case Result::kSucceeded:
        case Result::kCanceled: break;
    }

    // e.g. "attempt 1 of 1, 13233 ms, wrote 198708 of 781079 bytes; write returned -1; internal
    // heap 1840 free, largest block 1024"
    std::string info = "attempt " + std::to_string(operation_->total_failures + 1)
            + " of " + std::to_string(optional::GetOrDefault(operation_->request.retries, 0) + 1)
            + ", " + std::to_string(job.duration_millis) + " ms";
    if (job.content_length > 0) {
        info += ", wrote " + std::to_string(job.bytes_written) + " of " + std::to_string(job.content_length) + " bytes";
    }
    if (!job.failure_detail.empty()) {
        info += "; " + job.failure_detail;
    }
    if (!job.heap_at_failure.empty()) {
        info += "; " + job.heap_at_failure;
    }

    ocpp2_0::LogStatusNotificationCustomData result {};
    result.vendorId = ocpp2_0::StringPrimitive<255> {vendor_id->substr(0, 255)};
    result.reason = ocpp2_0::StringPrimitive<50> {std::string(reason)};
    result.info = ocpp2_0::StringPrimitive<500> {info.substr(0, 500)};
    return result;
}

void GetLogsModule::checkAndUpdateStatus(
        ocpp2_0::UploadLogStatusEnumType status,
        std::optional<ocpp2_0::LogStatusNotificationCustomData> custom_data
) {
    // Note: a repeated status is still sent when its customData differs, so each failed attempt
    // reports its own reason even if the previous one failed with the same status.
    if (operation_->last_status2_0 == std::make_optional(status) && operation_->last_custom_data2_0 == custom_data)
        return;

    pending_messages_->sendRequest2_0(
            ocpp2_0::LogStatusNotificationRequest {
                    status,
                    operation_->request.requestId,
                    custom_data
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
    operation_->last_custom_data2_0 = std::move(custom_data);
}

} // namespace chargelab
