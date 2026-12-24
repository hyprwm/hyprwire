#pragma once

#include <vector>
#include <cstdint>

#include "IMessage.hpp"

namespace Hyprwire {
    class CObjectDestroyedMessage : public IMessage {
      public:
        CObjectDestroyedMessage(const std::vector<uint8_t>& data, size_t offset);
        CObjectDestroyedMessage(uint32_t id);

        virtual ~CObjectDestroyedMessage() = default;

        uint32_t m_id = 0;
    };
};
