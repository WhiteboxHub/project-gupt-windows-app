#include "Shared/RecordingAudio.h"
#include <iostream>
#include <cstdlib>
using namespace gupt::shared;
static void Check(bool ok,const char* why) {if(!ok) {std::cerr<<why<<"\n";std::exit(1);}}
static TimedAudioPacket Packet(uint64_t seq,uint64_t start,uint32_t count,int16_t value) {
    TimedAudioPacket p; p.header={7,seq,start,count};p.samples.assign(size_t(count)*2,value);return p;
}
int main() {
    Check(CanSendRecordingAudio(0,0) && CanSendRecordingAudio(3,0),"credit permits initial packets");
    Check(!CanSendRecordingAudio(4,0) && CanSendRecordingAudio(4,1),"credit bounds in-flight audio");
    Check(!CanSendRecordingAudio(2,3) && !CanSendRecordingAudio(UINT64_MAX,UINT64_MAX),"invalid credit rejected");
    auto p=Packet(1,10,2,100);
    auto bytes=SerializeRecordingAudio(p);
    auto msgs=DeserializeMessages(bytes);
    Check(msgs.size()==1 && msgs[0].first==MessageType::RecordingAudioData,"wire type");
    TimedAudioPacket parsed;Check(ParseRecordingAudio(msgs[0].second,parsed),"round trip");
    Check(parsed.header.id==7 && parsed.header.firstFrame==10 && parsed.samples==p.samples,"audio metadata/data");
    auto bad=msgs[0].second;bad.pop_back();Check(!ParseRecordingAudio(bad,parsed),"reject truncation");
    auto overflow=Packet(2,UINT64_MAX,1,5);Check(SerializeRecordingAudio(overflow).empty(),"reject overflow");
    RecordingAudioBuffer buffer;
    Check(buffer.Push(p),"insert");
    Check(!buffer.Push(p),"reject duplicate");
    Check(buffer.Push(Packet(2,14,2,200)),"insert after gap");
    int16_t out[16]{};buffer.Read(9,8,out);
    Check(out[0]==0 && out[2]==100 && out[4]==100 && out[6]==0 && out[8]==0 && out[10]==200 && out[12]==200 && out[14]==0,"timestamp gap preserved");
    Check(buffer.QueuedFrames()==0,"consumed packets released");
    for(uint64_t i=3;i<100;++i) Check(buffer.Push(Packet(i,i*kRecordingPacketFrames,kRecordingPacketFrames,1)),"bounded insert");
    Check(buffer.QueuedFrames()<=kRecordingBufferFrames && buffer.Dropped()>0,"bounded buffer drops oldest");
    buffer.Reset();Check(buffer.QueuedFrames()==0 && buffer.Dropped()==0 && buffer.Push(Packet(1,0,1,1)),"reset new recording");
    std::cout<<"recording audio protocol and timestamp buffer passed\n";
}
