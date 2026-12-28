#pragma once
#include "Protocol.h"
#include <functional>
namespace gupt::shared {
using MessageCallback = std::function<void(MessageType,const std::vector<uint8_t>&)>;
// A parser instance belongs to one connection; incomplete messages survive recv calls.
class MessageStream {
public:
    bool Feed(const uint8_t* data,size_t count,const MessageCallback& callback) {
        if(count) pending_.insert(pending_.end(),data,data+count);
        DecodedMessage message;
        for (;;) {
            const auto result=ParseNextMessage(pending_,offset_,message);
            if(result==ParseResult::Invalid) { Reset(); return false; }
            if(result==ParseResult::Incomplete) break;
            if(callback) callback(message.first,message.second);
        }
        if(offset_>pending_.size()/2) {
            pending_.erase(pending_.begin(),pending_.begin()+offset_);
            offset_=0;
        }
        return true;
    }
    void Reset() { pending_.clear(); offset_=0; }
private:
    std::vector<uint8_t> pending_;
    size_t offset_=0;
};
}
