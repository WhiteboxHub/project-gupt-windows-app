#pragma once
// Standalone Windows wire contract, aligned with the current Common relay protocol.
// Keep message IDs and packed layouts in sync with Common when upgrading.
#include <cstdint>
#include <vector>
#include <string>
#include <cstring>
#include <utility>
#include <stdexcept>
#include <type_traits>
#include <limits>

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
    ClipboardText = 8,   // UTF-8 clipboard text sync
    ClipboardImage = 9,  // Binary clipboard Image (BMP/DIB) sync
    RefreshRequest = 10, // Client request to reload / force full keyframe refresh
    FrameAck = 11,       // Client ACK to pace frame delivery and prevent bufferbloat
    AudioData = 12,      // High-fidelity PCM stereo/mono audio stream
    P2PCandidate = 13,   // Direct P2P NAT candidate endpoint exchange
    SwitchMonitor = 14,  // Request host to switch active capture monitor
    SecureDesktopNotification = 15, // Host notifying client that UAC / Secure Desktop is active
    KeyExchange = 16,    // Ephemeral ECDH P-256 X9.63 public key exchange for E2EE
    EncryptedPayload = 17, // AES-256-GCM authenticated encrypted payload wrapper
    MonitorInfo = 18,    // Host reporting active monitor index and total display count
    WebRtcOffer = 19,    // WebRTC SDP Offer (cross-platform signaling)
    WebRtcAnswer = 20,   // WebRTC SDP Answer (cross-platform signaling)
    WebRtcCandidate = 21, // WebRTC ICE Candidate (cross-platform signaling)
    RecordingState = 22,   // Recording active/inactive notification; payload is one byte (0 or 1)
    RecordingRequest = 23, // Explicit recording request: request ID (u32 LE), source mask (u8; 255 = cancel)
    RecordingPermission = 24 // Host response: request ID (u32 LE), approved (u8)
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
    // Followed by encoded frame bytes (JPEG in the current Windows application)
};

struct MouseEvent {
    float normalizedX; // 0.0 to 1.0 (Mapped to monitor)
    float normalizedY; // 0.0 to 1.0
    uint8_t buttonId;  // 0: left, 1: right, 2: middle
    bool isDown;
    int32_t wheelDelta;
};

struct KeyboardEvent {
    uint16_t virtualKey;
    bool isDown;
};

struct AudioDataHeader {
    uint32_t sampleRate;    // e.g. 48000
    uint16_t channels;      // 1 or 2
    uint16_t bitsPerSample; // 16
    uint32_t dataSize;      // byte length of following PCM data
};

struct FrameAck {
    uint32_t frameNumber;
};

struct P2PCandidateMsg {
    char publicIp[64];
    uint16_t publicPort;
    char localIp[64];
    uint16_t localPort;
};

struct SwitchMonitorMsg {
    uint32_t monitorIndex;
};

struct SecureDesktopMsg {
    bool isSecureDesktopActive;
};

struct RecordingStatePayload {
    uint8_t isRecording; // 0 = stopped, 1 = active
};

struct KeyExchangeMsg {
    uint8_t publicKeyLen;
    uint8_t publicKey[96];
};

struct MonitorInfoMsg {
    uint32_t activeIndex;
    uint32_t monitorCount;
};

struct WebRtcSdpHeader {
    char sessionId[32];
    char role[16];          // "host" or "controller"
    uint32_t sdpLen;        // Length of following UTF-8 SDP string
};

struct WebRtcCandidateHeader {
    char sessionId[32];
    char role[16];          // "host" or "controller"
    char sdpMid[32];        // Media stream ID (e.g., "0", "video", "data")
    int32_t sdpMLineIndex;  // Media line index in SDP (-1 if none)
    char ufrag[32];         // ICE username fragment if available
    uint32_t candidateLen;  // Length of following UTF-8 candidate string
};

#pragma pack(pop)


static_assert(sizeof(MessageHeader)==5 && sizeof(ConnectRequest)==96 && sizeof(ConnectResponse)==129);
static_assert(sizeof(FrameDataHeader)==41 && sizeof(MouseEvent)==14 && sizeof(KeyboardEvent)==3);
static_assert(sizeof(bool)==1 && sizeof(float)==4 && std::numeric_limits<float>::is_iec559);
static_assert(sizeof(AudioDataHeader)==12 && sizeof(FrameAck)==4 && sizeof(P2PCandidateMsg)==132);
static_assert(sizeof(SwitchMonitorMsg)==4 && sizeof(SecureDesktopMsg)==1 && sizeof(RecordingStatePayload)==1 && sizeof(KeyExchangeMsg)==97 && sizeof(MonitorInfoMsg)==8);
static_assert(sizeof(WebRtcSdpHeader)==52 && sizeof(WebRtcCandidateHeader)==120);
constexpr size_t kMessageHeaderBytes = 5;
constexpr size_t kMaxMessageBytes = 150000000;
inline uint32_t ReadU32LE(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline void WriteU32LE(uint8_t* p, uint32_t v) {
    for (unsigned i=0; i<4; ++i) p[i]=static_cast<uint8_t>(v >> (8*i));
}
inline std::vector<uint8_t> AllocateMessage(MessageType type, size_t payloadSize) {
    if (payloadSize > kMaxMessageBytes-kMessageHeaderBytes) throw std::length_error("Gupt message too large");
    std::vector<uint8_t> data(kMessageHeaderBytes+payloadSize);
    data[0]=static_cast<uint8_t>(type);
    WriteU32LE(data.data()+1, static_cast<uint32_t>(payloadSize));
    return data;
}
inline std::vector<uint8_t> SerializeBytes(MessageType type, const uint8_t* data, size_t n) {
    auto result=AllocateMessage(type,n);
    if(n) std::memcpy(result.data()+kMessageHeaderBytes,data,n);
    return result;
}
inline std::vector<uint8_t> SerializeClipboardText(const std::string& utf8Text) {
    return SerializeBytes(MessageType::ClipboardText,reinterpret_cast<const uint8_t*>(utf8Text.data()),utf8Text.size());
}
inline std::vector<uint8_t> SerializeClipboardImage(const std::vector<uint8_t>& dibData) {
    return SerializeBytes(MessageType::ClipboardImage,dibData.data(),dibData.size());
}
// Legacy V1 packed payloads: little-endian hosts only. See protocol/remote-desktop.md.
inline void RequireLegacyLittleEndian() {
    const uint16_t one=1;
    if (*reinterpret_cast<const uint8_t*>(&one)!=1) throw std::runtime_error("Gupt legacy payloads require little-endian host");
}
template<typename T>
std::vector<uint8_t> SerializeMessage(MessageType type,const T& payload) {
    static_assert(std::is_trivially_copyable<T>::value,"Wire payload must be trivially copyable");
    RequireLegacyLittleEndian();
    return SerializeBytes(type,reinterpret_cast<const uint8_t*>(&payload),sizeof(T));
}
inline std::vector<uint8_t> SerializeFrame(const FrameDataHeader& frameInfo,const std::vector<uint8_t>& frameData) {
    RequireLegacyLittleEndian();
    if(frameData.size()>kMaxMessageBytes-kMessageHeaderBytes-sizeof(frameInfo)) throw std::length_error("Gupt frame too large");
    auto result=AllocateMessage(MessageType::FrameData,sizeof(frameInfo)+frameData.size());
    std::memcpy(result.data()+kMessageHeaderBytes,&frameInfo,sizeof(frameInfo));
    if(!frameData.empty()) std::memcpy(result.data()+kMessageHeaderBytes+sizeof(frameInfo),frameData.data(),frameData.size());
    return result;
}

inline void WriteU16LE(uint8_t* p,uint16_t v) { p[0]=uint8_t(v);p[1]=uint8_t(v>>8); }
inline void WriteAscii(uint8_t* dst,size_t n,const std::string& value) {
    for(size_t i=0;i+1<n && i<value.size();++i) dst[i]=static_cast<uint8_t>(value[i]) & 0x7f;
}
inline std::string ReadAscii(const uint8_t* p,size_t n) {
    size_t i=0;while(i<n && p[i]) ++i;
    return std::string(reinterpret_cast<const char*>(p),i);
}
inline std::vector<uint8_t> SerializeRawMessage(MessageType type,const uint8_t* data,uint32_t size) {
    if(size && !data) return {};
    return SerializeBytes(type,data,size);
}
inline std::vector<uint8_t> SerializeRecordingState(bool isRecording) {
    const RecordingStatePayload payload{static_cast<uint8_t>(isRecording ? 1 : 0)};
    return SerializeMessage(MessageType::RecordingState, payload);
}
inline bool ParseRecordingState(const std::vector<uint8_t>& payload, bool& isRecording) {
    if(payload.size() != sizeof(RecordingStatePayload) || payload[0] > 1) return false;
    isRecording = payload[0] == 1;
    return true;
}
inline constexpr uint8_t kRecordingCancel = 255;
inline std::vector<uint8_t> SerializeRecordingControl(MessageType type, uint32_t id, uint8_t value) {
    if (!id || (type != MessageType::RecordingRequest && type != MessageType::RecordingPermission)) return {};
    if ((type == MessageType::RecordingRequest && value > 3 && value != kRecordingCancel) ||
        (type == MessageType::RecordingPermission && value > 1)) return {};
    auto m = AllocateMessage(type, 5);
    WriteU32LE(m.data() + kMessageHeaderBytes, id);
    m[kMessageHeaderBytes + 4] = value;
    return m;
}
inline bool ParseRecordingControl(MessageType type, const std::vector<uint8_t>& p, uint32_t& id, uint8_t& value) {
    if (p.size() != 5 || (type != MessageType::RecordingRequest && type != MessageType::RecordingPermission)) return false;
    const uint32_t parsedId = ReadU32LE(p.data());
    const uint8_t parsedValue = p[4];
    if (!parsedId || (type == MessageType::RecordingRequest && parsedValue > 3 && parsedValue != kRecordingCancel) ||
        (type == MessageType::RecordingPermission && parsedValue > 1)) return false;
    id = parsedId; value = parsedValue; return true;
}
inline bool ParseRecordingAudio(const std::vector<uint8_t>& p, std::vector<int16_t>& samples) {
    // Recording transport is deliberately bounded to 40 ms of stereo PCM.
    if (p.size() != sizeof(AudioDataHeader) + 7680 || ReadU32LE(p.data()) != 48000 ||
        p[4] != 2 || p[5] != 0 || p[6] != 16 || p[7] != 0 ||
        ReadU32LE(p.data() + 8) != 7680) return false;
    samples.resize(3840);
    for (size_t i = 0; i < samples.size(); ++i) {
        const uint8_t* src = p.data() + sizeof(AudioDataHeader) + i * 2;
        const int32_t raw = int32_t(src[0]) | (int32_t(src[1]) << 8);
        samples[i] = static_cast<int16_t>(raw >= 32768 ? raw - 65536 : raw);
    }
    return true;
}
inline std::vector<uint8_t> SerializeAudio(uint32_t rate,uint16_t channels,uint16_t bits,const int16_t* samples,size_t count) {
    if((count && !samples) || count>(kMaxMessageBytes-kMessageHeaderBytes-sizeof(AudioDataHeader))/2) return {};
    const size_t bytes=count*2;
    auto m=AllocateMessage(MessageType::AudioData,sizeof(AudioDataHeader)+bytes);
    auto* q=m.data()+kMessageHeaderBytes;
    WriteU32LE(q,rate);WriteU16LE(q+4,channels);WriteU16LE(q+6,bits);WriteU32LE(q+8,static_cast<uint32_t>(bytes));
    for(size_t i=0;i<count;++i) WriteU16LE(q+12+2*i,static_cast<uint16_t>(samples[i]));
    return m;
}
inline std::vector<uint8_t> SerializeWebRtcSdp(MessageType type,const std::string& session,const std::string& role,const std::string& sdp) {
    if((type!=MessageType::WebRtcOffer && type!=MessageType::WebRtcAnswer) || sdp.size()>65536) return {};
    auto m=AllocateMessage(type,52+sdp.size());
    auto* p=m.data()+5;WriteAscii(p,32,session);WriteAscii(p+32,16,role);WriteU32LE(p+48,static_cast<uint32_t>(sdp.size()));
    if(!sdp.empty()) std::memcpy(p+52,sdp.data(),sdp.size());return m;
}
inline std::vector<uint8_t> SerializeWebRtcOffer(const std::string& s,const std::string& r,const std::string& d) {return SerializeWebRtcSdp(MessageType::WebRtcOffer,s,r,d);}
inline std::vector<uint8_t> SerializeWebRtcAnswer(const std::string& s,const std::string& r,const std::string& d) {return SerializeWebRtcSdp(MessageType::WebRtcAnswer,s,r,d);}
inline std::vector<uint8_t> SerializeWebRtcCandidate(const std::string& session,const std::string& role,const std::string& mid,int32_t line,const std::string& ufrag,const std::string& candidate) {
    if(candidate.size()>8192) return {};
    auto m=AllocateMessage(MessageType::WebRtcCandidate,120+candidate.size());
    auto* p=m.data()+5;WriteAscii(p,32,session);WriteAscii(p+32,16,role);WriteAscii(p+48,32,mid);WriteU32LE(p+80,static_cast<uint32_t>(line));WriteAscii(p+84,32,ufrag);WriteU32LE(p+116,static_cast<uint32_t>(candidate.size()));
    if(!candidate.empty()) std::memcpy(p+120,candidate.data(),candidate.size());return m;
}
inline bool ParseWebRtcSdp(const std::vector<uint8_t>& p,std::string& s,std::string& r,std::string& d) {
    if(p.size()<52) return false;
    size_t n=ReadU32LE(p.data()+48);if(n>65536 || n!=p.size()-52) return false;
    s=ReadAscii(p.data(),32);r=ReadAscii(p.data()+32,16);d.assign(reinterpret_cast<const char*>(p.data()+52),n);return true;
}
inline bool ParseWebRtcCandidate(const std::vector<uint8_t>& p,std::string& s,std::string& r,std::string& mid,int32_t& line,std::string& ufrag,std::string& c) {
    if(p.size()<120) return false;
    size_t n=ReadU32LE(p.data()+116);if(n>8192 || n!=p.size()-120) return false;
    s=ReadAscii(p.data(),32);r=ReadAscii(p.data()+32,16);mid=ReadAscii(p.data()+48,32);
    uint32_t raw=ReadU32LE(p.data()+80);line=raw<=0x7fffffff ? static_cast<int32_t>(raw) : static_cast<int32_t>(int64_t(raw)-0x100000000LL);
    ufrag=ReadAscii(p.data()+84,32);c.assign(reinterpret_cast<const char*>(p.data()+120),n);return true;
}

using DecodedMessage = std::pair<MessageType,std::vector<uint8_t>>;
enum class ParseResult { Complete, Incomplete, Invalid };
inline ParseResult ParseNextMessage(const std::vector<uint8_t>& data,size_t& offset,DecodedMessage& out) {
    if(offset>data.size()) return ParseResult::Invalid;
    const size_t remaining=data.size()-offset;
    if(remaining<kMessageHeaderBytes) return ParseResult::Incomplete;
    const auto* p=data.data()+offset;
    const size_t n=ReadU32LE(p+1);
    if(n>kMaxMessageBytes-kMessageHeaderBytes) return ParseResult::Invalid;
    if(remaining-kMessageHeaderBytes<n) return ParseResult::Incomplete;
    out.first=static_cast<MessageType>(p[0]);
    out.second.assign(p+kMessageHeaderBytes,p+kMessageHeaderBytes+n);
    offset+=kMessageHeaderBytes+n;
    return ParseResult::Complete;
}
inline std::vector<DecodedMessage> DeserializeMessages(const std::vector<uint8_t>& data) {
    std::vector<DecodedMessage> result;
    size_t offset=0;
    DecodedMessage message;
    while(ParseNextMessage(data,offset,message)==ParseResult::Complete) result.push_back(std::move(message));
    return result;
}
} // namespace shared
} // namespace gupt
