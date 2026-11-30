#pragma once

#include <vector>
#include <cstdint>
#include <string>
#include <span>

#include <hyprutils/os/FileDescriptor.hpp>

#include "../MessageType.hpp"

namespace Hyprwire {
    class IMessage {
      public:
        virtual ~IMessage() = default;

        virtual const std::vector<Hyprutils::OS::CFileDescriptor>& fds() const;

        std::vector<uint8_t>                                       m_data;
        eMessageType                                               m_type = HW_MESSAGE_TYPE_INVALID;
        size_t                                                     m_len  = 0;

        std::string                                                parseData() const;

      protected:
        IMessage() = default;

        // these throw std::out_of_range if the data ends too early
        static uint32_t    readUint(const std::vector<uint8_t>& data, size_t offset);
        static std::string readString(const std::vector<uint8_t>& data, size_t offset, size_t length);
    };
};