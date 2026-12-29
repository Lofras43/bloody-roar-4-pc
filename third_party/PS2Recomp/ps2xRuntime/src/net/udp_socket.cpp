#include "udp_socket.h"

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
using Handle = SOCKET;
using Length = int;
#else
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
using Handle = int;
using Length = socklen_t;
#endif

namespace
{
    void startLibrary()
    {
#if defined(_WIN32)
        static const bool started = []()
        { WSADATA data; return WSAStartup(MAKEWORD(2, 2), &data) == 0; }();
        (void)started;
#endif
    }
    sockaddr_in toSystem(const NetAddress &address)
    {
        sockaddr_in out{};
        out.sin_family = AF_INET;
        out.sin_addr.s_addr = htonl(address.ip);
        out.sin_port = htons(address.port);
        return out;
    }
}

bool UdpSocket::open(uint16_t port)
{
    close();
    startLibrary();
    const Handle handle = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#if defined(_WIN32)
    if (handle == INVALID_SOCKET)
        return false;
    // Without this, one packet to a port nobody listens on yet makes every later receive fail.
    BOOL off = FALSE;
    DWORD unused = 0;
    WSAIoctl(handle, _WSAIOW(IOC_VENDOR, 12), &off, sizeof(off), nullptr, 0, &unused, nullptr, nullptr);
#else
    if (handle < 0)
        return false;
#endif
    m_handle = static_cast<uintptr_t>(handle);
    m_open = true;
    int size = 1 << 20;
    ::setsockopt(handle, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char *>(&size), sizeof(size));
    const sockaddr_in local = toSystem({0u, port});
    if (::bind(handle, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) != 0)
    {
        close();
        return false;
    }
    return true;
}

void UdpSocket::close()
{
    if (!m_open)
        return;
#if defined(_WIN32)
    ::closesocket(static_cast<Handle>(m_handle));
#else
    ::close(static_cast<Handle>(m_handle));
#endif
    m_open = false;
}

void UdpSocket::send(const NetAddress &to, const void *data, size_t size)
{
    if (!m_open)
        return;
    const sockaddr_in address = toSystem(to);
    ::sendto(static_cast<Handle>(m_handle), static_cast<const char *>(data), static_cast<int>(size), 0, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
}

size_t UdpSocket::receive(NetAddress &from, void *data, size_t capacity, int waitMs)
{
    if (!m_open)
        return 0;
#if defined(_WIN32)
    WSAPOLLFD entry{static_cast<Handle>(m_handle), POLLRDNORM, 0};
    if (::WSAPoll(&entry, 1, waitMs) <= 0)
        return 0;
#else
    pollfd entry{static_cast<Handle>(m_handle), POLLIN, 0};
    if (::poll(&entry, 1, waitMs) <= 0)
        return 0;
#endif
    sockaddr_in address{};
    Length length = sizeof(address);
    const auto got = ::recvfrom(static_cast<Handle>(m_handle), static_cast<char *>(data), static_cast<int>(capacity), 0, reinterpret_cast<sockaddr *>(&address), &length);
    if (got <= 0)
        return 0;
    from = {ntohl(address.sin_addr.s_addr), ntohs(address.sin_port)};
    return static_cast<size_t>(got);
}

bool UdpSocket::resolve(const std::string &name, uint16_t port, NetAddress &out)
{
    startLibrary();
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo *found = nullptr;
    if (::getaddrinfo(name.c_str(), nullptr, &hints, &found) != 0 || !found)
        return false;
    out.ip = ntohl(reinterpret_cast<const sockaddr_in *>(found->ai_addr)->sin_addr.s_addr);
    out.port = port;
    ::freeaddrinfo(found);
    return true;
}

std::vector<std::string> UdpSocket::addresses()
{
    startLibrary();
    std::vector<std::string> out;
    auto add = [&](uint32_t ip)
    {
        // Not this machine alone, nor one that no network gave.
        if ((ip >> 24u) == 127u || (ip >> 16u) == 0xA9FEu || ip == 0u)
            return;
        out.push_back(std::to_string(ip >> 24u) + "." + std::to_string((ip >> 16u) & 255u) + "." + std::to_string((ip >> 8u) & 255u) + "." + std::to_string(ip & 255u));
    };
#if defined(_WIN32)
    ULONG size = 32768;
    std::vector<uint8_t> memory(size);
    auto *adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(memory.data());
    ULONG result = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, adapters, &size);
    if (result == ERROR_BUFFER_OVERFLOW)
    {
        memory.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(memory.data());
        result = ::GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER, nullptr, adapters, &size);
    }
    if (result == NO_ERROR)
        for (auto *a = adapters; a; a = a->Next)
            if (a->OperStatus == IfOperStatusUp)
                for (auto *u = a->FirstUnicastAddress; u; u = u->Next)
                    add(ntohl(reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr)->sin_addr.s_addr));
#else
    ifaddrs *list = nullptr;
    if (::getifaddrs(&list) == 0)
    {
        for (ifaddrs *a = list; a; a = a->ifa_next)
            if (a->ifa_addr && a->ifa_addr->sa_family == AF_INET && (a->ifa_flags & IFF_UP))
                add(ntohl(reinterpret_cast<sockaddr_in *>(a->ifa_addr)->sin_addr.s_addr));
        ::freeifaddrs(list);
    }
#endif
    return out;
}
