#pragma once

#include <chrono>
#include <cstdint>
#include <limits>

namespace Hyprwire {
    constexpr const uint32_t HYPRWIRE_PROTOCOL_VER     = 2;
    constexpr const uint32_t HYPRWIRE_PROTOCOL_VER_MIN = 1;

    // the first wire version where the server confirms destructors called by the client
    constexpr const uint32_t HYPRWIRE_PROTOCOL_VER_DESTROY_ACK = 2;

    constexpr const uint32_t HYPRWIRE_MAX_ARRAY_LENGTH    = std::numeric_limits<uint16_t>::max();
    constexpr const uint32_t HYPRWIRE_MAX_MESSAGE_LENGTH  = 4 * 1024 * 1024;
    constexpr const uint32_t HYPRWIRE_MAX_FDS_PER_MESSAGE = 255;
    constexpr const uint32_t HYPRWIRE_MAX_QUEUED_LENGTH   = 16 * 1024 * 1024;
    constexpr const uint32_t HYPRWIRE_MAX_OBJECTS         = 65535;

    // how long we wait for a peer to finish what it started
    constexpr const auto HYPRWIRE_PEER_TIMEOUT = std::chrono::milliseconds(5000);

    using TDeadline                           = std::chrono::steady_clock::time_point;
    constexpr const auto HYPRWIRE_NO_DEADLINE = TDeadline::max();
}
