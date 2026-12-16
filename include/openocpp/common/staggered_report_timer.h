#ifndef CHARGELAB_OPEN_FIRMWARE_STAGGERED_REPORT_TIMER_H
#define CHARGELAB_OPEN_FIRMWARE_STAGGERED_REPORT_TIMER_H

#include "openocpp/model/system_types.h"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace chargelab {
    /**
     * Decides when a periodic status report (free heap, log queue size, ...) is due.
     *
     * Reports that share an interval are spread across it rather than all logging at once: each
     * timer has a slot, and fires slot/kSlots of the way through every interval. The phase is fixed
     * to the steady clock rather than to when the report last ran, so it doesn't drift with loop
     * timing, and reports in different slots stay apart however long the device runs.
     *
     * The first call always fires, so each report still appears once at startup. When the interval
     * changes the timer moves to the new schedule without firing, so the reports don't all log
     * together at that moment.
     */
    class StaggeredReportTimer {
    public:
        static constexpr int kSlots = 4;

        explicit StaggeredReportTimer(int slot) : slot_(std::clamp(slot, 0, kSlots - 1)) {
        }

        bool isDue(SteadyPointMillis now, int interval_seconds) {
            auto const interval = static_cast<std::int64_t>(std::max(interval_seconds, 1)) * 1000;
            auto const offset = interval * slot_ / kSlots;
            auto const elapsed = static_cast<std::int64_t>(now) - offset;

            // Note: floor division, since elapsed is negative for the first part of the first interval.
            auto const period = elapsed >= 0 ? elapsed / interval : -((-elapsed + interval - 1) / interval);
            bool const interval_changed = last_interval_.has_value() && last_interval_ != interval;
            last_interval_ = interval;
            if (last_period_ == period) {
                return false;
            }

            last_period_ = period;
            return !interval_changed;
        }

    private:
        int slot_;
        std::optional<std::int64_t> last_period_ = std::nullopt;
        std::optional<std::int64_t> last_interval_ = std::nullopt;
    };
}

#endif //CHARGELAB_OPEN_FIRMWARE_STAGGERED_REPORT_TIMER_H
