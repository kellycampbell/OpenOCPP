#ifndef CHARGELAB_OPEN_FIRMWARE_EVENT_ID_H
#define CHARGELAB_OPEN_FIRMWARE_EVENT_ID_H

#include <atomic>

namespace chargelab {
    // Allocates the eventId of a 2.0.1 NotifyEvent EventDataType. Every module that raises events
    // (ConfigurationModule's variable monitors, ConnectorStatusModule's connector faults) takes ids
    // from here, so ids stay unique across the station and a CSMS can use them as a later event's
    // cause. Restarts from 1 on boot.
    inline int nextNotifyEventId() {
        static std::atomic<int> next_id {1};
        return next_id++;
    }
}

#endif //CHARGELAB_OPEN_FIRMWARE_EVENT_ID_H
