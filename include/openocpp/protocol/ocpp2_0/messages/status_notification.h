#ifndef CHARGELAB_OPEN_FIRMWARE_2_0_STATUS_NOTIFICATION_H
#define CHARGELAB_OPEN_FIRMWARE_2_0_STATUS_NOTIFICATION_H

#include "openocpp/protocol/ocpp2_0/types/action_id.h"
#include "openocpp/protocol/ocpp2_0/types/date_time.h"
#include "openocpp/protocol/ocpp2_0/types/connector_status_enum_type.h"
#include "openocpp/protocol/ocpp2_0/types/string_primitive.h"
#include "openocpp/helpers/json.h"

#include <optional>

namespace chargelab::ocpp2_0 {
    // The customData (CustomDataType) we put on a StatusNotification: vendorId is the one property
    // the spec requires, the rest are ours. Carries the fault details of a Faulted connector, which
    // the standard message has no fields for (same values as the Connector.Problem NotifyEvent).
    struct StatusNotificationCustomData {
        StringPrimitive<255> vendorId {};
        std::optional<StringPrimitive<50>> techCode {};
        std::optional<StringPrimitive<500>> techInfo {};
        CHARGELAB_JSON_INTRUSIVE(StatusNotificationCustomData, vendorId, techCode, techInfo)
    };

    struct StatusNotificationRequest {
        DateTime timestamp {};
        ConnectorStatusEnumType connectorStatus {};
        int evseId {};
        int connectorId {};
        std::optional<StatusNotificationCustomData> customData {};
        CHARGELAB_JSON_INTRUSIVE_CALL(StatusNotificationRequest, kStatusNotification, timestamp, connectorStatus, evseId, connectorId, customData)
    };


    struct StatusNotificationResponse {
        CHARGELAB_JSON_INTRUSIVE_EMPTY(StatusNotificationResponse)
    };

}

#endif //CHARGELAB_OPEN_FIRMWARE_2_0_STATUS_NOTIFICATION_H
