#include "TcpNetwork.h"
#include <objbase.h>
#include <iostream>
#include <thread>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

namespace gupt {
namespace core {
namespace network {

// --- TcpServer Implementation ---

TcpServer::TcpServer(uint16_t port) : m_Port(port) {
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
}

TcpServer::~TcpServer() {
    Stop();
    WSACleanup();
}

bool TcpServer::Start() {
    m_ListenSocket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_ListenSocket == INVALID_SOCKET) return false;

    sockaddr_in serverAddr = {};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(m_Port);
    serverAddr.sin_addr.s_addr = INADDR_ANY;

    if (::bind(m_ListenSocket.load(), (sockaddr*)&serverAddr, sizeof(serverAddr)) == SOCKET_ERROR) {
        closesocket(m_ListenSocket);
        return false;
    }

    if (listen(m_ListenSocket, SOMAXCONN) == SOCKET_ERROR) {
        closesocket(m_ListenSocket);
        return false;
    }

    m_IsRunning = true;
    std::thread(&TcpServer::AcceptThread, this).detach();
    return true;
}

void TcpServer::Stop() {
    m_IsRunning = false;
    if (m_ListenSocket != INVALID_SOCKET) {
        closesocket(m_ListenSocket);
        m_ListenSocket = INVALID_SOCKET;
    }
    if (m_ClientSocket != INVALID_SOCKET) {
        closesocket(m_ClientSocket);
        m_ClientSocket = INVALID_SOCKET;
    }
}

bool TcpServer::SendRaw(const std::vector<uint8_t>& data) {
    std::lock_guard<std::mutex> lock(m_SendMutex);
    if (m_ClientSocket == INVALID_SOCKET) return false;
    
    int totalSent = 0;
    int dataSize = static_cast<int>(data.size());
    const char* ptr = reinterpret_cast<const char*>(data.data());

    while (totalSent < dataSize) {
        int bytesSent = send(m_ClientSocket, ptr + totalSent, dataSize - totalSent, 0);
        if (bytesSent <= 0) return false;
        totalSent += bytesSent;
    }
    return true;
}

void TcpServer::AcceptThread() {
    while (m_IsRunning) {
        sockaddr_in clientAddr;
        int clientAddrSize = sizeof(clientAddr);
        SOCKET clientSocket = accept(m_ListenSocket, (sockaddr*)&clientAddr, &clientAddrSize);
        
        if (clientSocket != INVALID_SOCKET) {
            int flag = 1;
            setsockopt(clientSocket, IPPROTO_TCP, TCP_NODELAY, (char*)&flag, sizeof(flag));
            DWORD sendTimeout = 5000;
            setsockopt(clientSocket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&sendTimeout), sizeof(sendTimeout));
            
            SOCKET expected = INVALID_SOCKET;
            if (!m_ClientSocket.compare_exchange_strong(expected, clientSocket)) {
                closesocket(clientSocket); continue;
            }
            std::thread(&TcpServer::ReceiveThread, this, clientSocket).detach();
        }
    }
}

void TcpServer::ReceiveThread(SOCKET socket) {
    std::vector<uint8_t> buffer(65536);
    shared::MessageStream stream;
    while (m_IsRunning && m_ClientSocket == socket) {
        int n = recv(socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
        if (n <= 0 || !stream.Feed(buffer.data(), static_cast<size_t>(n), m_Callback)) break;
    }
    if (m_ClientSocket == socket) {
        // Reset application approval before making this slot available to another connection.
        if (m_Callback) m_Callback(shared::MessageType::Disconnect, {});
        std::lock_guard<std::mutex> lock(m_SendMutex);
        SOCKET expected = socket;
        if (m_ClientSocket.compare_exchange_strong(expected, INVALID_SOCKET)) closesocket(socket);
    }
}

// --- TcpClient Implementation ---

TcpClient::TcpClient() {
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);
}

TcpClient::~TcpClient() {
    Disconnect();
    WSACleanup();
}

bool TcpClient::Connect(const std::string& host, uint16_t port) {
    m_Socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (m_Socket == INVALID_SOCKET) return false;

    sockaddr_in serverAddr = {};
    serverAddr.sin_family = AF_INET;
    serverAddr.sin_port = htons(port);
    if (inet_pton(AF_INET, host.c_str(), &serverAddr.sin_addr) != 1) { closesocket(m_Socket); m_Socket = INVALID_SOCKET; return false; }

    // Set non-blocking mode for timed connect (2 second timeout)
    u_long nonBlocking = 1;
    ioctlsocket(m_Socket, FIONBIO, &nonBlocking);

    connect(m_Socket, (sockaddr*)&serverAddr, sizeof(serverAddr));

    // Wait up to 2 seconds for the connection to succeed
    fd_set writeSet;
    FD_ZERO(&writeSet);
    FD_SET(m_Socket, &writeSet);
    timeval tv = { 2, 0 }; // 2 seconds timeout
    int sel = select(0, NULL, &writeSet, NULL, &tv);

    if (sel <= 0 || !FD_ISSET(m_Socket, &writeSet)) {
        // Timed out or error — close and return false
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
        return false;
    }

    // Verify connection actually succeeded (check SO_ERROR)
    int err = 0;
    int errLen = sizeof(err);
    getsockopt(m_Socket, SOL_SOCKET, SO_ERROR, (char*)&err, &errLen);
    if (err != 0) {
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
        return false;
    }

    // Restore blocking mode
    u_long blocking = 0;
    ioctlsocket(m_Socket, FIONBIO, &blocking);

    int flag = 1;
    setsockopt(m_Socket, IPPROTO_TCP, TCP_NODELAY, (char*)&flag, sizeof(flag));

    m_IsConnected = true;
    std::thread(&TcpClient::ReceiveThread, this, m_Socket.load()).detach();
    return true;
}

void TcpClient::Disconnect() {
    m_IsConnected = false;
    if (m_Socket != INVALID_SOCKET) {
        closesocket(m_Socket);
        m_Socket = INVALID_SOCKET;
    }
}

bool TcpClient::SendRaw(const std::vector<uint8_t>& data) {
    std::lock_guard<std::mutex> lock(m_SendMutex);
    if (m_Socket == INVALID_SOCKET || !m_IsConnected) return false;
    
    int totalSent = 0;
    int dataSize = static_cast<int>(data.size());
    const char* ptr = reinterpret_cast<const char*>(data.data());

    while (totalSent < dataSize) {
        int bytesSent = send(m_Socket, ptr + totalSent, dataSize - totalSent, 0);
        if (bytesSent <= 0) return false;
        totalSent += bytesSent;
    }
    return true;
}

void TcpClient::ReceiveThread(SOCKET socket) {
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    std::vector<uint8_t> buffer(65536);
    shared::MessageStream stream;
    while (m_IsConnected && m_Socket == socket) {
        int n = recv(socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
        if (n <= 0 || !stream.Feed(buffer.data(), static_cast<size_t>(n), m_Callback)) break;
    }
    if (m_Socket == socket) {
        if (m_Callback) m_Callback(shared::MessageType::Disconnect, {});
        Disconnect();
    }
    if (SUCCEEDED(com)) CoUninitialize();
}

} // namespace network
} // namespace core
} // namespace gupt
