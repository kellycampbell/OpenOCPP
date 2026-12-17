#ifndef CHARGELAB_OPEN_FIRMWARE_LOGGING_H
#define CHARGELAB_OPEN_FIRMWARE_LOGGING_H

#include "openocpp/model/system_types.h"

#include <atomic>
#include <variant>
#include <optional>
#include <thread>
#include <memory>
#include <functional>
#include <string_view>
#include <string>

namespace chargelab::logging {
    enum class LogLevel {
        trace,
        debug,
        info,
        warning,
        error,
        fatal
    };

    struct LogMetadata {
        LogLevel level;
#if defined(LOG_WITH_FILE_AND_LINE)
        std::string_view file;
        int line;
#endif
        std::string_view function;
        // Empty for the OCPP stack's own messages. Set to the ESP-IDF log tag for ESP_LOGW/ESP_LOGE
        // lines forwarded from other components (see esp_log_forwarder.h).
        std::string_view component {};
    };

    void SetLogLevel(LogLevel level);
    bool IsLoggingEnabled(LogLevel level);
    void PrintLogMessage(LogMetadata const& metadata, std::string_view const& message);
    void PrintLogMessage(LogMetadata const& metadata, std::string const& message);

    using LoggingListenerFunction = std::function<void(LogMetadata const& metadata, std::string_view const& message)>;
    void RegisterLoggingListener(std::shared_ptr<LoggingListenerFunction> const& callback);
    void UnregisterLoggingListener(std::shared_ptr<LoggingListenerFunction> const& callback);

    template <typename T, typename U=void>
    struct LogWriter;

    template <>
    struct LogWriter<std::string, void> {
        static void write(std::string& accumulator, std::string const& value) {
            accumulator += value;
        }
    };

    template <>
    struct LogWriter<std::string_view, void> {
        static void write(std::string& accumulator, std::string_view const& value) {
            accumulator += value;
        }
    };

    template <>
    struct LogWriter<char const*, void> {
        static void write(std::string& accumulator, char const* value) {
            accumulator += value;
        }
    };

    template <int N>
    struct LogWriter<char const[N], void> {
        static void write(std::string& accumulator, char const* value) {
            accumulator += value;
        }
    };

    template <int N>
    struct LogWriter<char[N], void> {
        static void write(std::string& accumulator, char const* value) {
            accumulator += value;
        }
    };

    template <typename T>
    struct LogWriter<T, typename std::enable_if<std::is_arithmetic<T>::value>::type> {
        static void write(std::string& accumulator, T const& value) {
            accumulator += std::to_string(value);
        }
    };

    template <>
    struct LogWriter<SystemTimeMillis, void> {
        static void write(std::string& accumulator, SystemTimeMillis value) {
            accumulator += std::to_string(static_cast<int64_t>(value));
        }
    };

    template <>
    struct LogWriter<SteadyPointMillis, void> {
        static void write(std::string& accumulator, SteadyPointMillis value) {
            accumulator += std::to_string(static_cast<int64_t>(value));
        }
    };

    template <typename T>
    struct LogWriter<T, typename std::enable_if_t<std::is_enum<T>::value>> {
        static void write(std::string& accumulator, T const& value) {
            using IntType = typename std::underlying_type<T>::type;
            accumulator += std::to_string(static_cast<IntType>(value));
        }
    };

    class LogAccumulator {
    public:
        explicit LogAccumulator(LogLevel level,
#if defined(LOG_WITH_FILE_AND_LINE)
                                std::string_view file, int line,
#endif
                                std::string_view function)
            : metadata_ {level,
#if defined(LOG_WITH_FILE_AND_LINE)
                         file, line,
#endif
                         function},
              enabled_(IsLoggingEnabled(level))
        {
        }

        ~LogAccumulator() {
            // Disabled levels skip the macro's body, so the accumulator is empty; printing it would
            // still hand an empty message to the logging listeners (GetLog/GetDiagnostics uploads,
            // log streaming), which don't apply the level filter themselves.
            if (enabled_) {
                PrintLogMessage(metadata_, accumulator_);
            }
        }

        [[nodiscard]] bool getDone() const {
            return !enabled_ || done_;
        }

        void setDone(bool done) {
            done_ = done;
        }

        template <typename T>
        friend LogAccumulator& operator<<(LogAccumulator& os, T const& value) {
            LogWriter<T>::write(os.accumulator_, value);
            return os;
        }

    private:
        LogMetadata metadata_;
        bool enabled_;

        bool done_ = false;
        std::string accumulator_;
    };

    namespace detail {
        constexpr char const* FileName(char const* path) {
            char const* it = path;
            char const* result = it;
            while (true) {
                auto ch = *(it++);
                if (ch == '\0')
                    break;
                if (ch == '/')
                    result = it;
            }

            return result;
        }

        // Log lines are tagged with __func__, which inside a lambda is just "operator()". For those,
        // BuildLambdaName takes the enclosing function's name from GCC's __PRETTY_FUNCTION__
        // ("ns::Class<T>::method(args) const::<lambda(args)>..." gives "method"). It runs at compile
        // time, so only the short name ends up in flash.

        constexpr bool StringsEqual(char const* a, char const* b) {
            while (*a != '\0' && *a == *b) {
                ++a;
                ++b;
            }
            return *a == *b;
        }

        constexpr bool StartsWithAt(char const* s, std::size_t pos, char const* prefix) {
            for (; *prefix != '\0'; ++prefix, ++pos) {
                if (s[pos] != *prefix) {
                    return false;
                }
            }
            return true;
        }

        // Writes the name to out (unless it's null) and returns its length, or 0 if func isn't a
        // lambda's. Not NUL-terminated.
        constexpr std::size_t BuildLambdaName(char const* func, char const* pretty, char* out) {
            if (!StringsEqual(func, "operator()")) {
                return 0;
            }

            std::size_t length = 0;
            auto const emit = [&](char ch) {
                if (out != nullptr) {
                    out[length] = ch;
                }
                ++length;
            };
            auto const emitString = [&](char const* s) {
                for (; *s != '\0'; ++s) {
                    emit(*s);
                }
            };

            // A lambda at namespace scope has no enclosing function: "<lambda(...)>".
            if (StartsWithAt(pretty, 0, "<lambda")) {
                emitString("lambda");
                return length;
            }

            // The enclosing function's signature is everything before the first lambda. The search
            // stops at a template's " [with T = ...]", which can name a lambda type of its own.
            std::size_t lambda = 0;
            bool found = false;
            for (std::size_t i = 0; pretty[i] != '\0'; ++i) {
                if (StartsWithAt(pretty, i, " [with ")) {
                    break;
                }
                if (StartsWithAt(pretty, i, "::<lambda")) {
                    lambda = i;
                    found = true;
                    break;
                }
            }
            if (!found) {
                // A class's own operator(), not a lambda: its __func__ is all there is.
                return 0;
            }

            // The name ends at the '(' matching the last ')', which skips the parameter list and any
            // qualifiers after it (" const").
            std::size_t end = lambda;
            for (std::size_t i = lambda; i > 0; --i) {
                if (pretty[i - 1] != ')') {
                    continue;
                }
                int depth = 0;
                for (std::size_t j = i; j > 0; --j) {
                    char const ch = pretty[j - 1];
                    if (ch == ')') {
                        ++depth;
                    } else if (ch == '(' && --depth == 0) {
                        end = j - 1;
                        break;
                    }
                }
                break;
            }

            // Keep the last component ("method"), dropping the class, namespaces and anything before
            // a space (a return type, for some templates).
            std::size_t start = 0;
            int depth = 0;
            for (std::size_t i = 0; i < end; ++i) {
                char const ch = pretty[i];
                if (ch == '<') {
                    ++depth;
                } else if (ch == '>') {
                    if (depth > 0) {
                        --depth;
                    }
                } else if (depth == 0 && ch == ' ') {
                    start = i + 1;
                } else if (depth == 0 && ch == ':' && pretty[i + 1] == ':') {
                    start = i + 2;
                    ++i;
                }
            }

            // Template arguments are dropped: "bar<int>" becomes "bar".
            depth = 0;
            for (std::size_t i = start; i < end; ++i) {
                char const ch = pretty[i];
                if (ch == '<') {
                    ++depth;
                } else if (ch == '>') {
                    if (depth > 0) {
                        --depth;
                    }
                } else if (depth == 0) {
                    emit(ch);
                }
            }
            return length;
        }

        template <std::size_t N>
        struct LambdaName {
            constexpr LambdaName(char const* func, char const* pretty) : data{} {
                BuildLambdaName(func, pretty, data);
            }

            [[nodiscard]] constexpr bool empty() const {
                return N == 0;
            }

            [[nodiscard]] constexpr std::string_view view() const {
                return std::string_view{data, N};
            }

            char data[N + 1];
        };
    }


    class NoOpAccumulator {
        template <typename T>
        friend NoOpAccumulator& operator<<(NoOpAccumulator& os, T const&) {
            return os;
        }
    };
}

#ifndef CHARGELAB_DISABLE_LOGGING

// The function name a log line is tagged with: __func__, or for a lambda (whose __func__ is
// "operator()") the name of the function it's in. The name is built at compile
// time into a static, declared in a switch's init-statement so the macro stays a single statement
// (no dangling else) that's still followed by the streamed message.
#if defined(__GNUC__) && !defined(__clang__)
#define CHARGELAB_LOG_FUNCTION_SCOPE \
    switch (static constexpr ::chargelab::logging::detail::LambdaName< \
                ::chargelab::logging::detail::BuildLambdaName(__func__, __PRETTY_FUNCTION__, nullptr)> \
                chargelab_log_lambda_name_ {__func__, __PRETTY_FUNCTION__}; 0) \
    default:
#define CHARGELAB_LOG_FUNCTION_NAME \
    (chargelab_log_lambda_name_.empty() ? ::std::string_view{__func__} : chargelab_log_lambda_name_.view())
#else
// Other compilers format __PRETTY_FUNCTION__ differently (or lack it): keep __func__.
#define CHARGELAB_LOG_FUNCTION_SCOPE
#define CHARGELAB_LOG_FUNCTION_NAME __func__
#endif

#if defined(LOG_WITH_FILE_AND_LINE)
#define CHARGELAB_LOG_MESSAGE(level) \
    CHARGELAB_LOG_FUNCTION_SCOPE \
    for (::chargelab::logging::LogAccumulator accumulator{::chargelab::logging::LogLevel::level, ::chargelab::logging::detail::FileName(__FILE__), __LINE__, CHARGELAB_LOG_FUNCTION_NAME}; !accumulator.getDone(); accumulator.setDone(true)) \
        accumulator
#else
#define CHARGELAB_LOG_MESSAGE(level) \
    CHARGELAB_LOG_FUNCTION_SCOPE \
    for (::chargelab::logging::LogAccumulator accumulator{::chargelab::logging::LogLevel::level, CHARGELAB_LOG_FUNCTION_NAME}; !accumulator.getDone(); accumulator.setDone(true)) \
        accumulator
#endif

#else
#define CHARGELAB_LOG_MESSAGE(level) \
    for (::chargelab::NoOpAccumulator accumulator{}; false;) \
        accumulator
#endif

#endif //CHARGELAB_OPEN_FIRMWARE_LOGGING_H
