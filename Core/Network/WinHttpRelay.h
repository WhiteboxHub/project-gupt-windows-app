#pragma once
#include <windows.h>
#include <winhttp.h>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <cstdint>
#include <cctype>

namespace gupt::core::network {
inline bool IsHex(const std::string& value,size_t n) {
    return value.size()==n && value.find_first_not_of("0123456789abcdefABCDEF")==std::string::npos;
}
inline std::string JsonString(const std::string& json,const char* key) {
    const std::string field=std::string("\"")+key+"\"";
    size_t i=json.find(field); if(i==std::string::npos) return {};
    i+=field.size();
    while(i<json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
    if(i==json.size() || json[i++]!=':') return {};
    while(i<json.size() && std::isspace(static_cast<unsigned char>(json[i]))) ++i;
    if(i==json.size() || json[i++]!='"') return {};
    size_t end=json.find('"',i); if(end==std::string::npos) return {};
    std::string value=json.substr(i,end-i);
    for(unsigned char c:value) if(c<32 || c>126 || c=='\\') return {};
    return value;
}
class WsRelay {
public:
    std::atomic<bool> connected{false};
    std::atomic<bool> authenticated{false};
    // Open/Close/Recv are called by the connection owner; only Send is concurrent.
    bool Open(const std::string& host,int port,const std::string& path,bool secure) {
        return OpenTransport(host,port,path,secure,"","","");
    }
    bool OpenV2(const std::string& host,int port,const std::string& role,
                const std::string& session,const std::string& secret) {
        if(port!=443 || !IsHex(session,8) || (role!="host" && role!="client") ||
           (role=="host" && !IsHex(secret,64))) return false;
        return OpenTransport(host,port,"/relay-v2?role="+role+"&session="+session,true,role,session,secret);
    }
    void Close() {
        connected=false; authenticated=false;
        std::lock_guard<std::mutex> lock(writer_);
        if(ws_) WinHttpCloseHandle(ws_);
        if(request_) WinHttpCloseHandle(request_);
        if(connection_) WinHttpCloseHandle(connection_);
        if(session_) WinHttpCloseHandle(session_);
        ws_=request_=connection_=session_=nullptr;
    }
    bool Send(const void* bytes,uint32_t len) {return SendChecked(bytes,len,[]{return true;});}
    template<class Gate> bool SendChecked(const void* bytes,uint32_t len,Gate gate) {
        if(!connected.load()) return false;
        std::lock_guard<std::mutex> lock(writer_);
        if(!connected.load() || !ws_ || !gate()) return false;
        DWORD status=WinHttpWebSocketSend(ws_,WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE,const_cast<void*>(bytes),len);
        if(status!=ERROR_SUCCESS) {connected=false; authenticated=false;}
        return status==ERROR_SUCCESS;
    }
    std::vector<uint8_t> Recv() {
        if(!connected.load() || !ws_) return {};
        bool text=false;
        auto bytes=Receive(text);
        if(text) {
            const std::string value(bytes.begin(),bytes.end());
            if(JsonString(value,"type")=="peer_disconnected") {connected=false; authenticated=false;}
            return {};
        }
        return bytes;
    }
private:
    HINTERNET session_=nullptr,connection_=nullptr,request_=nullptr,ws_=nullptr;
    std::mutex writer_;
    bool OpenTransport(const std::string& host,int port,const std::string& path,bool secure,
                       const std::string& role,const std::string& session,const std::string& secret) {
        Close();
        session_=WinHttpOpen(L"Gupt/1.0",WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,WINHTTP_NO_PROXY_NAME,WINHTTP_NO_PROXY_BYPASS,0);
        if(!session_) return false;
        WinHttpSetTimeouts(session_,5000,5000,3000,0);
        std::wstring wh(host.begin(),host.end()),wp(path.begin(),path.end());
        connection_=WinHttpConnect(session_,wh.c_str(),static_cast<INTERNET_PORT>(port),0);
        if(!connection_) {Close();return false;}
        request_=WinHttpOpenRequest(connection_,L"GET",wp.c_str(),nullptr,WINHTTP_NO_REFERER,WINHTTP_DEFAULT_ACCEPT_TYPES,secure?WINHTTP_FLAG_SECURE:0);
        if(!request_) {Close();return false;}
        if(WinHttpSetOption(request_,WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,nullptr,0) &&
           WinHttpSendRequest(request_,nullptr,0,nullptr,0,0,0) && WinHttpReceiveResponse(request_,nullptr)) {
            ws_=WinHttpWebSocketCompleteUpgrade(request_,nullptr);
            WinHttpCloseHandle(request_); request_=nullptr;
            if(ws_) {
                if(role.empty()) {connected=true;return true;}
                std::string auth="{\"type\":\"relay_auth\",\"role\":\""+role+"\",\"sessionId\":\""+session+"\"";
                if(role=="host") auth+=",\"hostSecret\":\""+secret+"\"";
                auth+="}";
                if(WinHttpWebSocketSend(ws_,WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,auth.data(),static_cast<DWORD>(auth.size()))==ERROR_SUCCESS) {
                    bool text=false;auto bytes=Receive(text);std::string reply(bytes.begin(),bytes.end());
                    if(text && JsonString(reply,"type")=="relay_auth_ok" && JsonString(reply,"role")==role && JsonString(reply,"sessionId")==session) {
                        authenticated=true; connected=true; return true;
                    }
                }
            }
        }
        Close();return false;
    }
    std::vector<uint8_t> Receive(bool& text) {
        std::vector<uint8_t> result,fragment(64*1024);
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        do {
            DWORD count=0;
            DWORD status=WinHttpWebSocketReceive(ws_,fragment.data(),static_cast<DWORD>(fragment.size()),&count,&type);
            if(status!=ERROR_SUCCESS || type==WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) {connected=false;authenticated=false;return {};}
            text=type==WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE || type==WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE;
            if(result.size()+count>(text?65536u:16u*1024u*1024u)) {connected=false;authenticated=false;return {};}
            result.insert(result.end(),fragment.begin(),fragment.begin()+count);
        } while(type==WINHTTP_WEB_SOCKET_BINARY_FRAGMENT_BUFFER_TYPE || type==WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE);
        return result;
    }
};
} // namespace gupt::core::network
