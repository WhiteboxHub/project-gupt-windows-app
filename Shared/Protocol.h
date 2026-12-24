#pragma once
// Compatibility header: actual wire protocol is owned by Gupt Common.
#include <gupt/protocol/RemoteDesktop.h>

namespace gupt {
namespace shared {

// Client -> Host session recording notice (non-conflicting ID above Common 1..21)
static constexpr MessageType kRecordingStateMessage = static_cast<MessageType>(22);

#pragma pack(push, 1)
struct RecordingNotice {
    bool recording;
};
#pragma pack(pop)

} // namespace shared
} // namespace gupt
