#pragma once

#include "../../Shared/Protocol.h"

namespace gupt::core::recording {

// Windows desktop recording extension. Message ID 22 is intentionally outside
// the Common protocol range (1-21); ID 10 is already RefreshRequest in Common.
inline constexpr gupt::shared::MessageType kRecordingStateMessage =
    static_cast<gupt::shared::MessageType>(22);

#pragma pack(push, 1)
struct RecordingNotice {
    bool recording;
};
#pragma pack(pop)

static_assert(sizeof(RecordingNotice) == 1, "RecordingNotice wire layout must remain one byte");

} // namespace gupt::core::recording
