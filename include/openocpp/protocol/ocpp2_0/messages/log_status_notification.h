#ifndef CHARGELAB_OPEN_FIRMWARE_2_0_LOG_STATUS_NOTIFICATION_H
#define CHARGELAB_OPEN_FIRMWARE_2_0_LOG_STATUS_NOTIFICATION_H

#include "openocpp/protocol/ocpp2_0/types/action_id.h"
#include "openocpp/protocol/ocpp2_0/types/upload_log_status_enum_type.h"
#include "openocpp/protocol/ocpp2_0/types/string_primitive.h"
#include "openocpp/helpers/json.h"

#include <optional>

namespace chargelab::ocpp2_0 {
    // The customData (CustomDataType) we put on a failed upload's LogStatusNotification: vendorId
    // is the one property the spec requires, the rest are ours. Says why the attempt failed, which
    // the standard 2.0.1 message has no field for: reason is a short code (e.g. WriteFailed,
    // HttpStatus), info the details (bytes written, HTTP status, internal heap at the failure).
    struct LogStatusNotificationCustomData {
        StringPrimitive<255> vendorId {};
        std::optional<StringPrimitive<50>> reason {};
        std::optional<StringPrimitive<500>> info {};
        CHARGELAB_JSON_INTRUSIVE(LogStatusNotificationCustomData, vendorId, reason, info)

        bool operator==(LogStatusNotificationCustomData const& rhs) const {
            return vendorId == rhs.vendorId && reason == rhs.reason && info == rhs.info;
        }
    };

    struct LogStatusNotificationRequest {
        UploadLogStatusEnumType status {};
        std::optional<int> requestId {};
        std::optional<LogStatusNotificationCustomData> customData {};
        CHARGELAB_JSON_INTRUSIVE_CALL(LogStatusNotificationRequest, kLogStatusNotification, status, requestId, customData)
    };


    struct LogStatusNotificationResponse {
        CHARGELAB_JSON_INTRUSIVE_EMPTY(LogStatusNotificationResponse)
    };

}


#endif //CHARGELAB_OPEN_FIRMWARE_2_0_LOG_STATUS_NOTIFICATION_H
