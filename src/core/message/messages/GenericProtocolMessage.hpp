#pragma once

#include <vector>
#include <cstdint>

#include "IMessage.hpp"

namespace Hyprwire {
    class CGenericProtocolMessage : public IMessage {
      public:
        CGenericProtocolMessage(const std::vector<uint8_t>& data, std::vector<Hyprutils::OS::CFileDescriptor>& fds, size_t offset);
        CGenericProtocolMessage(std::vector<uint8_t>&& data, std::vector<Hyprutils::OS::CFileDescriptor>&& fds);

        CGenericProtocolMessage(CGenericProtocolMessage&&)            = default;
        CGenericProtocolMessage& operator=(CGenericProtocolMessage&&) = default;

        virtual ~CGenericProtocolMessage() = default;

        virtual const std::vector<Hyprutils::OS::CFileDescriptor>& fds() const;

        void                                                       resolveSeq(uint32_t id);

        uint32_t                                                   m_object       = 0;
        uint32_t                                                   m_dependsOnSeq = 0;
        uint32_t                                                   m_method       = 0;

        std::span<const uint8_t>                                   m_dataSpan;
        std::vector<Hyprutils::OS::CFileDescriptor>                m_fds;
    };
};