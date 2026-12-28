#pragma once
#include <cstdint>
#include <vector>
#include <string>
#include <cstring>
#include <utility>

namespace gupt {
namespace shared {

enum class MessageType : uint8_t {
    ConnectRequest = 1,
    ConnectResponse = 2,
    FrameData = 3,
    MouseEvent = 4,
    KeyboardEvent = 5,
    Heartbeat = 6,
    Disconnect = 7,
    ClipboardText = 8,  // UTF-8 clipboard text sync
    ClipboardImage = 9, // Binary clipboard Image (BMP/DIB) sync
    RecordingState = 10, // Legacy notice only; retained for wire compatibility
    RecordingRequest = 11, // Client requests or renews screen recording, or stops it
    RecordingPermission = 12, // Host replies with permission for the request ID
    RecordingAudioRequest = 13, // Same request layout, opt in to negotiated Host audio
    RecordingAudioGrant = 14, // Host clock origin for this recording
    RecordingAudioData = 15, // Bounded timestamped PCM packet
    RecordingAudioAck = 16 // Receiver credit for audio only
};

#pragma pack(push, 1) // Ensure no padding for raw struct serialization

struct MessageHeader {
    MessageType type;
    uint32_t payloadSize;
};

struct ConnectRequest {
    char sessionId[32];
    char authenticationToken[64];
};

struct ConnectResponse {
    bool accepted;
    char reason[128];
};

struct FrameDataHeader {
    uint32_t frameNumber;
    uint32_t totalWidth;
    uint32_t totalHeight;
    uint32_t updateWidth;
    uint32_t updateHeight;
    uint32_t targetX;
    uint32_t targetY;
    uint32_t bpp;
    bool isDelta;
    uint64_t timestampMs;
    // Followed by raw pixel data or H.264 NAL units
};

struct MouseEvent {
    float normalizedX; // 0.0 to 1.0 (Mapped to monitor)
    float normalizedY; // 0.0 to 1.0
    uint8_t buttonId;  // 0: left, 1: right, 2: middle
    bool isDown;
    int wheelDelta;
};

struct KeyboardEvent {
    uint16_t virtualKey;
    bool isDown;
};

// Notice only: lets the host show a "being recorded" banner. Re-sent periodically while recording.
struct RecordingNotice {
    bool recording;
};

struct RecordingRequest { uint32_t id; uint8_t active; };
struct RecordingPermission { uint32_t id; uint8_t allowed; };
struct RecordingAudioGrant { uint32_t id; uint64_t hostEpochMs; };
struct RecordingAudioHeader { uint32_t id; uint64_t sequence; uint64_t firstFrame; uint32_t frames; };
struct RecordingAudioAck { uint32_t id; uint64_t sequence; };
static_assert(sizeof(RecordingAudioHeader)==24, "Audio header must remain packed");
static_assert(sizeof(RecordingRequest)==5 && sizeof(RecordingPermission)==5, "Recording packets must remain packed");

#pragma pack(pop)

// Clipboard: variable-length UTF-8 text — no fixed struct, raw bytes follow the header
inline std::vector<uint8_t> SerializeClipboardText(const std::string& utf8Text) {
    uint32_t textLen = static_cast<uint32_t>(utf8Text.size());
    std::vector<uint8_t> buffer(sizeof(MessageHeader) + textLen);
    MessageHeader* hdr = reinterpret_cast<MessageHeader*>(buffer.data());
    hdr->type = MessageType::ClipboardText;
    hdr->payloadSize = textLen;
    if (textLen > 0)
        std::memcpy(buffer.data() + sizeof(MessageHeader), utf8Text.data(), textLen);
    return buffer;
}

// Clipboard Image: variable-length DIB/pixels
inline std::vector<uint8_t> SerializeClipboardImage(const std::vector<uint8_t>& dibData) {
    uint32_t imgLen = static_cast<uint32_t>(dibData.size());
    std::vector<uint8_t> buffer(sizeof(MessageHeader) + imgLen);
    MessageHeader* hdr = reinterpret_cast<MessageHeader*>(buffer.data());
    hdr->type = MessageType::ClipboardImage;
    hdr->payloadSize = imgLen;
    if (imgLen > 0)
        std::memcpy(buffer.data() + sizeof(MessageHeader), dibData.data(), imgLen);
    return buffer;
}

// Utility function to serialize structs (MVP binary serialization)
template<typename T>
std::vector<uint8_t> SerializeMessage(MessageType type, const T& payload) {
    std::vector<uint8_t> buffer(sizeof(MessageHeader) + sizeof(T));
    MessageHeader* header = reinterpret_cast<MessageHeader*>(buffer.data());
    header->type = type;
    header->payloadSize = sizeof(T);
    
    std::memcpy(buffer.data() + sizeof(MessageHeader), &payload, sizeof(T));
    return buffer;
}

// Overload for FrameData where payload comprises a header and arbitrary byte array
inline std::vector<uint8_t> SerializeFrame(const FrameDataHeader& frameInfo, const std::vector<uint8_t>& frameData) {
    uint32_t payloadSize = sizeof(FrameDataHeader) + frameData.size();
    std::vector<uint8_t> buffer(sizeof(MessageHeader) + payloadSize);
    
    MessageHeader* header = reinterpret_cast<MessageHeader*>(buffer.data());
    header->type = MessageType::FrameData;
    header->payloadSize = payloadSize;
    
    std::memcpy(buffer.data() + sizeof(MessageHeader), &frameInfo, sizeof(FrameDataHeader));
    std::memcpy(buffer.data() + sizeof(MessageHeader) + sizeof(FrameDataHeader), frameData.data(), frameData.size());
    
    return buffer;
}


// Parse a raw byte buffer into a list of (MessageType, payload) pairs
inline std::vector<std::pair<MessageType, std::vector<uint8_t>>>
DeserializeMessages(const std::vector<uint8_t>& data) {
    std::vector<std::pair<MessageType, std::vector<uint8_t>>> result;
    size_t offset = 0;
    while (offset + sizeof(MessageHeader) <= data.size()) {
        const MessageHeader* hdr = reinterpret_cast<const MessageHeader*>(data.data() + offset);
        size_t total = sizeof(MessageHeader) + hdr->payloadSize;
        if (offset + total > data.size()) break;
        std::vector<uint8_t> payload(data.begin() + offset + sizeof(MessageHeader),
                                     data.begin() + offset + total);
        result.emplace_back(hdr->type, std::move(payload));
        offset += total;
    }
    return result;
}

} // namespace shared
} // namespace gupt
