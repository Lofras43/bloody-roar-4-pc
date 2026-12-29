#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct NetAddress
{
    uint32_t ip = 0; // host order
    uint16_t port = 0;
    bool operator==(const NetAddress &) const = default;
};

class UdpSocket
{
public:
    ~UdpSocket() { close(); }
    bool open(uint16_t port); // 0: any
    void close();
    bool isOpen() const { return m_open; }
    void send(const NetAddress &to, const void *data, size_t size);
    // Bytes received, or 0 when nothing came within `waitMs`.
    size_t receive(NetAddress &from, void *data, size_t capacity, int waitMs);

    static bool resolve(const std::string &name, uint16_t port, NetAddress &out);
    static std::vector<std::string> addresses();

private:
    bool m_open = false;
    uintptr_t m_handle = 0;
};
