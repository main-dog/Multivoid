// coop/net/udp_port_probe.cpp -- see coop/net/udp_port_probe.h.

#include "coop/net/udp_port_probe.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <cstring>

namespace coop::net::udp_port_probe {
namespace {

struct WsaScope {
    WSADATA data{};
    bool ok = false;
    WsaScope() : ok(::WSAStartup(MAKEWORD(2, 2), &data) == 0) {}
    ~WsaScope() {
        if (ok) ::WSACleanup();
    }
};

ProbeResult ProbeV4(uint16_t port) {
    SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        return {PortStatus::ProbeFailed, static_cast<unsigned long>(::WSAGetLastError())};
    }
    const BOOL excl = TRUE;
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    const int rc = ::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    const unsigned long err = (rc == SOCKET_ERROR) ? static_cast<unsigned long>(::WSAGetLastError()) : 0;
    ::closesocket(s);
    if (rc == SOCKET_ERROR) {
        if (err == WSAEADDRINUSE || err == WSAEACCES) return {PortStatus::InUse, err};
        return {PortStatus::ProbeFailed, err};
    }
    return {PortStatus::Free, 0};
}

ProbeResult ProbeV6(uint16_t port) {
    SOCKET s = ::socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) {
        const unsigned long err = static_cast<unsigned long>(::WSAGetLastError());
        if (err == WSAEAFNOSUPPORT || err == WSAEPROTONOSUPPORT) return {PortStatus::Free, 0};
        return {PortStatus::ProbeFailed, err};
    }
    const DWORD v6only = 1;
    ::setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY,
                 reinterpret_cast<const char*>(&v6only), sizeof(v6only));
    const BOOL excl = TRUE;
    ::setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                 reinterpret_cast<const char*>(&excl), sizeof(excl));
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_addr = in6addr_any;
    addr.sin6_port = htons(port);
    const int rc = ::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    const unsigned long err = (rc == SOCKET_ERROR) ? static_cast<unsigned long>(::WSAGetLastError()) : 0;
    ::closesocket(s);
    if (rc == SOCKET_ERROR) {
        if (err == WSAEADDRINUSE || err == WSAEACCES) return {PortStatus::InUse, err};
        return {PortStatus::ProbeFailed, err};
    }
    return {PortStatus::Free, 0};
}

}  // namespace

ProbeResult ProbeUdpPortFree(uint16_t port) {
    if (port == 0) return {PortStatus::Free, 0};
    WsaScope wsa;
    if (!wsa.ok) {
        return {PortStatus::ProbeFailed, static_cast<unsigned long>(::WSAGetLastError())};
    }
    const ProbeResult v4 = ProbeV4(port);
    if (v4.status != PortStatus::Free) return v4;
    return ProbeV6(port);
}

}  // namespace coop::net::udp_port_probe
