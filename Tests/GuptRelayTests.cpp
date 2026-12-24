#include "Core/Network/WinHttpRelay.h"
#include <cstdlib>
#include <iostream>

using gupt::core::network::WsRelay;

int main(int argc, char** argv) {
    const char* secret = std::getenv("GUPT_TEST_HOST_SECRET");
    if (argc != 3 || !secret) return 1;
    const int port = std::atoi(argv[1]);
    WsRelay host, client, invalid;
    if (invalid.Open("127.0.0.1", port, "host", argv[2], std::string(64, '0'), false)) return 2;
    if (!host.Open("127.0.0.1", port, "host", argv[2], secret, false)) return 3;
    if (!client.Open("127.0.0.1", port, "client", argv[2], "", false)) return 4;
    const std::vector<uint8_t> packet = {6, 0, 0, 0, 0};
    if (!client.Send(packet.data(), static_cast<uint32_t>(packet.size())) || host.Recv() != packet) return 5;
    if (!host.Send(packet.data(), static_cast<uint32_t>(packet.size())) || client.Recv() != packet) return 6;
    client.Close();
    host.Recv();
    if (host.connected) return 7;
    host.Close();
    std::cout << "PASS: WinHTTP relay-v2 credential rejection, authentication, binary exchange, peer disconnect\n";
    return 0;
}
