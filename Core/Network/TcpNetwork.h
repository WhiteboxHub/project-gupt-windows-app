#pragma once

#include <winsock2.h>
#include <windows.h>
#include <ws2tcpip.h>
#include <vector>
#include <functional>
#include <atomic>
#include <mutex>
#include "../../Shared/Protocol.h"
#include <gupt/network/MessageStream.h>

// Tell linker to pull in Winsock
#pragma comment(lib, "ws2_32.lib")

namespace gupt {
namespace core {
namespace network {

using MessageCallback = shared::MessageCallback;

class TcpServer {
public:
    TcpServer(uint16_t port);
    ~TcpServer();

    bool Start();
    void Stop();
    bool SendRaw(const std::vector<uint8_t>& data);
    void SetMessageCallback(MessageCallback cb) { m_Callback = cb; }
    bool IsClientConnected() { return m_ClientSocket != INVALID_SOCKET; }

private:
    void AcceptThread();
    void ReceiveThread(SOCKET socket);

    uint16_t m_Port;
    std::atomic<SOCKET> m_ListenSocket{INVALID_SOCKET};
    std::atomic<SOCKET> m_ClientSocket{INVALID_SOCKET};
    std::mutex m_SendMutex;
    MessageCallback m_Callback;
    std::atomic<bool> m_IsRunning{false};
};

class TcpClient {
public:
    TcpClient();
    ~TcpClient();

    bool Connect(const std::string& host, uint16_t port);
    void Disconnect();
    bool SendRaw(const std::vector<uint8_t>& data);
    void SetMessageCallback(MessageCallback cb) { m_Callback = cb; }
    bool IsConnected() const { return m_IsConnected && m_Socket != INVALID_SOCKET; }

private:
    void ReceiveThread(SOCKET socket);

    std::atomic<SOCKET> m_Socket{INVALID_SOCKET};
    std::mutex m_SendMutex;
    MessageCallback m_Callback;
    std::atomic<bool> m_IsConnected{false};
};

} // namespace network
} // namespace core
} // namespace gupt
