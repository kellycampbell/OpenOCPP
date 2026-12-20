#ifndef CHARGELAB_OPEN_FIRMWARE_STATUS_REPORT_INTERVAL_H
#define CHARGELAB_OPEN_FIRMWARE_STATUS_REPORT_INTERVAL_H

#include "openocpp/common/settings.h"
#include "openocpp/model/system_types.h"

#include <algorithm>
#include <atomic>
#include <cstdint>

namespace chargelab {
    /**
     * Chooses how often the periodic status lines (free heap, log queue size, ...) are logged:
     * DiagnosticReportIntervalSeconds while the charger is active, and
     * DiagnosticIdleReportIntervalSeconds once it has been idle for a while.
     *
     * Activity is a request from the CSMS, a burst of requests to it (see noteRequestSent), or the
     * OCPP connection being down. The time since boot counts too, so the charger starts out active.
     */
    class StatusReportInterval {
    public:
        static constexpr int kMinActiveHoldSeconds = 2*60;
        // Deliberately not a round number: meter values are usually sent every 30, 60 or 120 seconds, and
        // a limit equal to that period would be met or missed at random from one message to the next.
        static constexpr int kBurstGapSeconds = 45;

        static void noteActivity(SteadyPointMillis now) {
            last_activity_ = static_cast<std::int64_t>(now);
        }

        /**
         * Call for each request sent to the CSMS other than a Heartbeat. It only counts as activity if it
         * closely follows another one: a car can stay plugged in for days after it finishes charging, with
         * the charger sending nothing but a routine meter reading every couple of minutes.
         */
        static void noteRequestSent(SteadyPointMillis now) {
            auto const millis = static_cast<std::int64_t>(now);
            auto const previous = last_request_sent_.exchange(millis);
            if (previous >= 0 && millis - previous <= kBurstGapSeconds*1000)
                noteActivity(now);
        }

        static int currentSeconds(Settings& settings, SteadyPointMillis now) {
            int const active = settings.DiagnosticReportIntervalSeconds.getValue();
            int const idle = settings.DiagnosticIdleReportIntervalSeconds.getValue();

            // Note: held for at least one full interval, so a single request still gets every line logged.
            auto const hold_millis = static_cast<std::int64_t>(std::max(active, kMinActiveHoldSeconds)) * 1000;
            if (static_cast<std::int64_t>(now) - last_activity_ <= hold_millis)
                return active;

            return std::max(active, idle);
        }

    private:
        static inline std::atomic<std::int64_t> last_activity_ {0};
        static inline std::atomic<std::int64_t> last_request_sent_ {-1};
    };
}

#endif //CHARGELAB_OPEN_FIRMWARE_STATUS_REPORT_INTERVAL_H
