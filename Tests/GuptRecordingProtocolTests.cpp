#include "Shared/Protocol.h"
#include "Shared/MessageStream.h"
#include <iostream>
using namespace gupt::shared;
int main() {
    const auto start = SerializeRecordingControl(MessageType::RecordingRequest, 7, 3);
    const auto stop = SerializeRecordingControl(MessageType::RecordingRequest, 7, kRecordingCancel);
    if (start.size()!=10 || stop.size()!=10 || start[0]!=23) return 1;
    uint32_t id=0; uint8_t mode=0;
    auto m=DeserializeMessages(start);
    if(m.size()!=1 || !ParseRecordingControl(m[0].first,m[0].second,id,mode) || id!=7 || mode!=3) return 2;
    if(!SerializeRecordingControl(MessageType::RecordingRequest,0,3).empty() ||
       !SerializeRecordingControl(MessageType::RecordingRequest,7,4).empty()) return 3;
    auto a=SerializeAudio(48000,2,16,std::vector<int16_t>(3840,42).data(),3840);
    auto audio=DeserializeMessages(a); std::vector<int16_t> pcm;
    if(audio.size()!=1 || !ParseRecordingAudio(audio[0].second,pcm) || pcm.size()!=3840 || pcm[0]!=42) return 4;
    audio[0].second.pop_back(); if(ParseRecordingAudio(audio[0].second,pcm)) return 5;
    MessageStream stream; int received=0;
    auto cb=[&](MessageType type,const std::vector<uint8_t>& p){uint32_t n;uint8_t v;if(ParseRecordingControl(type,p,n,v)&&n==7)++received;};
    if(!stream.Feed(start.data(),3,cb)||received!=0||!stream.Feed(start.data()+3,start.size()-3,cb)||received!=1||
       !stream.Feed(stop.data(),stop.size(),cb)||received!=2) return 6;
    std::cout<<"Recording protocol passed\n"; return 0;
}
