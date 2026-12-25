// coop/net/udp_port_probe.h -- pre-flight UDP port conflict check before binding a dual-stack listen socket.
//
// On Windows, a dual-stack socket bound to ::<port> can succeed beside another process holding the
// IPv4 socket on 0.0.0.0:<port>, silently splitting/stealing incoming player packets (RAW-332).
// Probing IPv4 and IPv6 exclusively with SO_EXCLUSIVEADDRUSE detects the conflict before hosting starts.

#pragma once

#include <cstdint>

namespace coop::net::udp_port_probe {

enum class PortStatus : uint8_t {
    Free,
    InUse,
    ProbeFailed,
};

struct ProbeResult {
    PortStatus status = PortStatus::ProbeFailed;
    unsigned long wsaError = 0;
};

ProbeResult ProbeUdpPortFree(uint16_t port);

}  // namespace coop::net::udp_port_probe
