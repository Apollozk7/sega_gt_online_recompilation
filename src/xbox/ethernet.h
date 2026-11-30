#pragma once
#include <winsock2.h>
#include <cstdint>
#include <string>
#include <array>
#include <vector>

struct Cpu;
class XboxVirtualMemory;

class XboxEthernet
{
    SOCKET socket = INVALID_SOCKET;
    std::vector<sockaddr_in> peers;
    std::array<char, 6> local_mac{};
    bool have_local_mac = false;
    bool loopback_only = false;
    uint32_t tx = 0, rx = 0;
    uint64_t next_receive = 0;
    void transmit(Cpu& cpu, const XboxVirtualMemory& memory);
    void receive(Cpu& cpu, const XboxVirtualMemory& memory);
public:
    explicit XboxEthernet(const std::string& peer_address);
    ~XboxEthernet();
    uint32_t link_state() const { return socket == INVALID_SOCKET ? 0 : 1 | 2 | 8; }
    bool local_test_network() const { return loopback_only && socket != INVALID_SOCKET; }
    bool service(Cpu& cpu, const XboxVirtualMemory& memory, uint64_t now);
};
