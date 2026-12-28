#pragma once
#include "Shared/Protocol.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <deque>
#include <vector>

namespace gupt::shared {
constexpr uint32_t kRecordingSampleRate = 48000;
constexpr uint32_t kRecordingChannels = 2;
constexpr uint32_t kRecordingPacketFrames = 1920; // 40 ms, transport unit, not session duration
constexpr uint64_t kRecordingBufferFrames = kRecordingSampleRate / 2;
constexpr uint64_t kRecordingAudioCredit = 4;
inline bool CanSendRecordingAudio(uint64_t sent,uint64_t acked) {return acked<=sent && sent-acked<kRecordingAudioCredit && sent!=UINT64_MAX;}
struct TimedAudioPacket {
    RecordingAudioHeader header{};
    std::vector<int16_t> samples;
};
inline std::vector<uint8_t> SerializeRecordingAudio(const TimedAudioPacket& packet) {
    if(!packet.header.id || !packet.header.sequence || !packet.header.frames ||
       packet.header.frames>kRecordingPacketFrames ||
       packet.samples.size()!=size_t(packet.header.frames)*kRecordingChannels ||
       packet.header.firstFrame>UINT64_MAX-packet.header.frames) return {};
    uint32_t payload=sizeof(RecordingAudioHeader)+static_cast<uint32_t>(packet.samples.size()*sizeof(int16_t));
    std::vector<uint8_t> bytes(sizeof(MessageHeader)+payload);
    MessageHeader message{MessageType::RecordingAudioData,payload};
    std::memcpy(bytes.data(),&message,sizeof(message));
    std::memcpy(bytes.data()+sizeof(message),&packet.header,sizeof(packet.header));
    std::memcpy(bytes.data()+sizeof(message)+sizeof(packet.header),packet.samples.data(),packet.samples.size()*sizeof(int16_t));
    return bytes;
}
inline bool ParseRecordingAudio(const std::vector<uint8_t>& bytes, TimedAudioPacket& packet) {
    if(bytes.size()<sizeof(RecordingAudioHeader)) return false;
    RecordingAudioHeader h{};
    std::memcpy(&h,bytes.data(),sizeof(h));
    if(!h.id || !h.sequence || !h.frames || h.frames>kRecordingPacketFrames || h.firstFrame>UINT64_MAX-h.frames ||
       bytes.size()!=sizeof(h)+size_t(h.frames)*kRecordingChannels*sizeof(int16_t)) return false;
    packet.header=h;
    packet.samples.resize(size_t(h.frames)*kRecordingChannels);
    std::memcpy(packet.samples.data(),bytes.data()+sizeof(h),packet.samples.size()*sizeof(int16_t));
    return true;
}
// Lock externally. Timestamp gaps become silence; old/duplicate packets cannot
// shift the following audio. Retain at most half a second of actual samples.
class RecordingAudioBuffer {
public:
    void Reset() { packets_.clear(); queued_=0; lastSequence_=0; dropped_=0; }
    uint64_t Dropped() const { return dropped_; }
    uint64_t QueuedFrames() const { return queued_; }
    bool Push(TimedAudioPacket packet) {
        const auto& h=packet.header;
        if(!h.sequence || h.sequence<=lastSequence_ || !h.frames || h.frames>kRecordingPacketFrames ||
           h.firstFrame>UINT64_MAX-h.frames || packet.samples.size()!=size_t(h.frames)*kRecordingChannels) return false;
        lastSequence_=h.sequence;
        while(!packets_.empty() && queued_+h.frames>kRecordingBufferFrames) {
            queued_-=packets_.front().header.frames; packets_.pop_front(); ++dropped_;
        }
        queued_+=h.frames; packets_.push_back(std::move(packet)); return true;
    }
    void Read(uint64_t first, uint32_t frames, int16_t* out) {
        if(!out || frames==0 || first>UINT64_MAX-frames) return;
        std::fill_n(out,size_t(frames)*kRecordingChannels,int16_t{0});
        const uint64_t end=first+frames;
        while(!packets_.empty() && packets_.front().header.firstFrame+packets_.front().header.frames<=first) {
            queued_-=packets_.front().header.frames; packets_.pop_front();
        }
        for(const auto& packet:packets_) {
            uint64_t begin=(std::max)(first,packet.header.firstFrame);
            uint64_t stop=(std::min)(end,packet.header.firstFrame+packet.header.frames);
            if(stop<=begin) continue;
            const size_t count=size_t(stop-begin)*kRecordingChannels;
            std::copy_n(packet.samples.data()+size_t(begin-packet.header.firstFrame)*kRecordingChannels,
                        count,out+size_t(begin-first)*kRecordingChannels);
        }
        while(!packets_.empty() && packets_.front().header.firstFrame+packets_.front().header.frames<=end) {
            queued_-=packets_.front().header.frames; packets_.pop_front();
        }
    }
private:
    std::deque<TimedAudioPacket> packets_;
    uint64_t queued_=0,lastSequence_=0,dropped_=0;
};
} // namespace gupt::shared
