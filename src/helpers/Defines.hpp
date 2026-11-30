#pragma once

#include <cstdint>
#include <limits>

namespace Hyprwire {
    constexpr const uint32_t HYPRWIRE_PROTOCOL_VER        = 1;
    constexpr const uint32_t HYPRWIRE_MAX_ARRAY_LENGTH    = std::numeric_limits<uint16_t>::max();
    constexpr const uint32_t HYPRWIRE_MAX_MESSAGE_LENGTH  = 4 * 1024 * 1024;
    constexpr const uint32_t HYPRWIRE_MAX_FDS_PER_MESSAGE = 255;
    constexpr const uint32_t HYPRWIRE_MAX_QUEUED_LENGTH   = 16 * 1024 * 1024;
}
