#include "xbox/ethernet.h"
#include "xbox/memory.h"
#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#include <array>
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <string_view>
#include "cpu.h"
#include <format>
#include <stdexcept>

namespace
{
// Per-console register storage inside the loader's committed kernel data page.
constexpr uint32_t registers = 0x70000400;

uint16_t parse_port(std::string_view value)
{
    uint16_t port = 0;
    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), port);
    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !port)
        throw std::runtime_error("Invalid Xbox Ethernet UDP port");
    return port;
}

uint16_t tunnel_port(const char* name)
{
#ifdef _WIN32
    char buffer[32]{};
    const DWORD length = GetEnvironmentVariableA(name, buffer, DWORD(sizeof(buffer)));
    if (!length || length >= sizeof(buffer))
    {
        return 0;
    }
    return parse_port(std::string_view(buffer, length));
#else
    const char* value = std::getenv(name);
    if (!value || !value[0])
        return 0;
    return parse_port(std::string_view(value));
#endif
}

bool same_endpoint(const sockaddr_in& a, const sockaddr_in& b)
{
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

void check_access(uint32_t address, unsigned width)
{
    if ((width != 1 && width != 2 && width != 4) || (address & (width - 1)))
        throw std::runtime_error(std::format("Unsupported Xbox Ethernet access size {} at 0x{:08x}", width, address));
    switch (address & 0xffc)
    {
    case 0x000: case 0x004: case 0x008:
    case 0x080: case 0x084: case 0x088: case 0x08c: case 0x090:
    case 0x094: case 0x098: case 0x09c: case 0x0a0: case 0x0a4:
    case 0x0a8: case 0x0ac: case 0x0b0: case 0x0b4: case 0x0b8: case 0x0bc:
    case 0x100: case 0x104: case 0x108: case 0x10c: case 0x110:
    case 0x13c: case 0x140: case 0x144: case 0x180: case 0x184:
    case 0x188: case 0x18c: case 0x200:
        return;
    default:
        throw std::runtime_error(std::format("Xbox Ethernet register 0x{:08x} has no native implementation yet", address));
    }
}
}

XboxEthernet::XboxEthernet(const std::string& peer_address)
{
    const auto local = tunnel_port("SGT_XBOX_UDP_BIND_PORT"), remote = tunnel_port("SGT_XBOX_UDP_PEER_PORT");
    if (!local && !remote && peer_address.empty()) return;
    if (peer_address.empty() && (!local || !remote)) throw std::runtime_error("Xbox Ethernet requires both UDP ports");
    const uint16_t bind_port = local ? local : 37680;
    std::string_view list = peer_address.empty() ? std::string_view("127.0.0.1") : std::string_view(peer_address);
    loopback_only = true;
    for (;;)
    {
        const auto comma = list.find(',');
        auto entry = list.substr(0, comma);
        const auto first = entry.find_first_not_of(" \t");
        if (first == entry.npos) throw std::runtime_error("Empty System Link peer address");
        entry = entry.substr(first, entry.find_last_not_of(" \t") + 1 - first);
        const auto colon = entry.find(':');
        const uint16_t port = colon == entry.npos ? (remote ? remote : 37680) : parse_port(entry.substr(colon + 1));
        sockaddr_in peer{};
        peer.sin_family = AF_INET;
        peer.sin_port = htons(port);
#ifdef _WIN32
        const bool ok_addr = InetPtonA(AF_INET, std::string(entry.substr(0, colon)).c_str(), &peer.sin_addr) == 1;
#else
        const bool ok_addr = inet_pton(AF_INET, std::string(entry.substr(0, colon)).c_str(), &peer.sin_addr) == 1;
#endif
        if (!ok_addr ||
            !peer.sin_addr.s_addr || IN_MULTICAST(ntohl(peer.sin_addr.s_addr)) || peer.sin_addr.s_addr == INADDR_BROADCAST)
            throw std::runtime_error("Invalid System Link peer IPv4 address");
        const bool loopback = (ntohl(peer.sin_addr.s_addr) >> 24) == 127;
        if (loopback && bind_port == port) throw std::runtime_error("Two local System Link instances require distinct UDP ports");
        loopback_only &= loopback;
        if (std::none_of(peers.begin(), peers.end(), [&](const sockaddr_in& other) { return same_endpoint(peer, other); }))
            peers.push_back(peer);
        if (comma == list.npos) break;
        list.remove_prefix(comma + 1);
    }
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) throw std::runtime_error("Cannot initialize Winsock for Xbox Ethernet");
    socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    address.sin_port = htons(bind_port);
    u_long nonblocking = 1;
    if (socket == INVALID_SOCKET || bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        ioctlsocket(socket, FIONBIO, &nonblocking))
    {
        const auto error = WSAGetLastError();
        if (socket != INVALID_SOCKET) closesocket(socket);
        WSACleanup();
        throw std::runtime_error(std::format("Opening Xbox Ethernet UDP socket failed ({})", error));
    }
#else
    socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(loopback_only ? INADDR_LOOPBACK : INADDR_ANY);
    address.sin_port = htons(bind_port);
    const int flags = socket >= 0 ? fcntl(socket, F_GETFL, 0) : -1;
    if (socket < 0 || bind(socket, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        flags < 0 || fcntl(socket, F_SETFL, flags | O_NONBLOCK) != 0)
    {
        const int error = errno;
        if (socket >= 0) ::close(socket);
        socket = k_invalid_xbox_socket;
        throw std::runtime_error(std::format("Opening Xbox Ethernet UDP socket failed ({})", error));
    }
#endif
}

XboxEthernet::~XboxEthernet()
{
    if (socket != k_invalid_xbox_socket)
    {
#ifdef _WIN32
        closesocket(socket);
        WSACleanup();
#else
        ::close(socket);
#endif
    }
}

bool XboxEthernet::service(Cpu& cpu, const XboxVirtualMemory& memory, uint64_t now)
{
    const auto control = cpu.rd32(registers + 0x144);
    if (control & 0x10)
    {
        tx = rx = 0;
    }
    else
    {
        if (control & 1)
        {
            cpu.wr32(registers + 0x144, control & ~1u);
            if (cpu.rd32(registers + 0x084) & 1) transmit(cpu, memory);
        }
        if (socket != k_invalid_xbox_socket && now >= next_receive && (cpu.rd32(registers + 0x094) & 1))
        {
            next_receive = now + 10000;
            receive(cpu, memory);
        }
    }
    // An interrupt can remain pending across many idle dispatcher boundaries.
    return (cpu.rd32(registers) & cpu.rd32(registers + 4)) != 0;
}

void XboxEthernet::transmit(Cpu& cpu, const XboxVirtualMemory& memory)
{
    const auto count = (cpu.rd32(registers + 0x108) & 0xffff) + 1;
    const auto ring = memory.dma_address(cpu, cpu.rd32(registers + 0x100), count * 8);
    std::array<char, 2048> frame;
    uint32_t size = 0;
    for (uint32_t n = 0; n < count; ++n)
    {
        const auto descriptor = ring + (tx % count) * 8;
        const auto flags = cpu.rd32(descriptor + 4);
        if (!(flags & 0x80000000u)) break;
        const auto bytes = (flags & 0xffff) + 1;
        if (bytes > frame.size() - size) cpu.stop(cpu.eip, "Oversized Xbox Ethernet frame");
        std::memcpy(frame.data() + size, cpu.host(memory.dma_address(cpu, cpu.rd32(descriptor), bytes)), bytes);
        size += bytes;
        const bool last = (flags & 0x10000) != 0;
        uint32_t result = flags & ~0x80000000u;
        if (last)
        {
            if (size >= 14)
            {
                std::copy_n(frame.data() + 6, local_mac.size(), local_mac.begin());
                have_local_mac = true;
            }
            bool sent = false;
            for (const auto& peer : peers)
                sent |= sendto(socket, frame.data(), size, 0, reinterpret_cast<const sockaddr*>(&peer), sizeof(peer)) == int(size);
            if (!sent) result |= 0x48000000u; // Transmit error, carrier lost.
            cpu.wr32(registers, cpu.rd32(registers) | (sent ? 0x10 : 8));
            size = 0;
        }
        cpu.wr32(descriptor + 4, result);
        tx = (tx + 1) % count;
    }
    if (size) cpu.stop(cpu.eip, "Unterminated Xbox Ethernet frame");
}

void XboxEthernet::receive(Cpu& cpu, const XboxVirtualMemory& memory)
{
    std::array<char, 2048> frame;
    sockaddr_in sender{};
#ifdef _WIN32
    int sender_size = sizeof(sender);
    const auto bytes = recvfrom(socket, frame.data(), int(frame.size()), 0,
                                reinterpret_cast<sockaddr*>(&sender), &sender_size);
    if (bytes == SOCKET_ERROR)
    {
        const auto error = WSAGetLastError();
        if (error == WSAEWOULDBLOCK || error == WSAECONNRESET || error == WSAEMSGSIZE) return;
        throw std::runtime_error(std::format("Receiving Xbox Ethernet frame failed ({})", error));
    }
#else
    socklen_t sender_size = sizeof(sender);
    const auto bytes = recvfrom(socket, frame.data(), frame.size(), 0,
                                reinterpret_cast<sockaddr*>(&sender), &sender_size);
    if (bytes < 0)
    {
        const int error = errno;
        if (error == EWOULDBLOCK || error == EAGAIN || error == ECONNRESET || error == EMSGSIZE) return;
        throw std::runtime_error(std::format("Receiving Xbox Ethernet frame failed ({})", error));
    }
#endif
    if (bytes < 14 || std::none_of(peers.begin(), peers.end(), [&](const sockaddr_in& peer) { return same_endpoint(sender, peer); })) return;
    if (peers.size() > 1 && have_local_mac && !(frame[0] & 1) && !std::equal(local_mac.begin(), local_mac.end(), frame.begin())) return;
    const auto count = (cpu.rd32(registers + 0x108) >> 16) + 1;
    const auto ring = memory.dma_address(cpu, cpu.rd32(registers + 0x104), count * 8);
    const auto descriptor = ring + (rx % count) * 8;
    const auto flags = cpu.rd32(descriptor + 4);
    if (!(flags & 0x80000000u) || unsigned(bytes) > (flags & 0xffff))
    {
        cpu.wr32(registers, cpu.rd32(registers) | 4);
        return;
    }
    std::memcpy(cpu.host(memory.dma_address(cpu, cpu.rd32(descriptor), bytes)), frame.data(), bytes);
    cpu.wr32(descriptor + 4, 0x10000 | bytes);
    cpu.wr32(registers, cpu.rd32(registers) | 2);
    rx = (rx + 1) % count;
}

uint64_t x86_read_mmio(const Cpu& cpu, uint32_t address, unsigned width)
{
    check_access(address, width);
    uint32_t word = cpu.rd32(registers + (address & 0xffc));
    if ((address & 0xffc) == 0x144) word |= 8; // DMA idle until a supported transfer begins.
    return (word >> ((address & 3) * 8)) & (UINT32_MAX >> ((4 - width) * 8));
}

void x86_write_mmio(Cpu& cpu, uint32_t address, uint64_t value, unsigned width)
{
    check_access(address, width);
    const uint32_t offset = address & 0xffc, shift = (address & 3) * 8;
    const uint32_t mask = (UINT32_MAX >> ((4 - width) * 8)) << shift;
    const uint32_t bits = static_cast<uint32_t>(value) << shift;
    const uint32_t old = cpu.rd32(registers + offset);
    uint32_t word = (old & ~mask) | (bits & mask);
    if (offset == 0 || offset == 0x180 || offset == 0x088 || offset == 0x098)
        word = old & ~(bits & mask); // Writing status bits acknowledges pending conditions.
    if (offset == 0x144) word &= ~8u;
    cpu.wr32(registers + offset, word);
}
