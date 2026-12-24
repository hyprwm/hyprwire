#pragma once

#include <vector>
#include <cstdint>

#include "IMessage.hpp"

namespace Hyprwire {
    // an object whose ID the message needs, but the server hasn't sent yet
    struct SObjectDependency {
        uint32_t seq    = 0;
        size_t   offset = 0; // of the ID in the message data
    };

    class CGenericProtocolMessage : public IMessage {
      public:
        // where the ID of the object the message is for is in the message data
        static constexpr size_t OBJECT_ID_OFFSET = 2;

        CGenericProtocolMessage(const std::vector<uint8_t>& data, std::vector<Hyprutils::OS::CFileDescriptor>& fds, size_t offset);
        CGenericProtocolMessage(std::vector<uint8_t>&& data, std::vector<Hyprutils::OS::CFileDescriptor>&& fds);

        CGenericProtocolMessage(CGenericProtocolMessage&&)            = default;
        CGenericProtocolMessage& operator=(CGenericProtocolMessage&&) = default;

        virtual ~CGenericProtocolMessage() = default;

        virtual const std::vector<Hyprutils::OS::CFileDescriptor>& fds() const;

        void                                                       resolve(const SObjectDependency& dependency, uint32_t id);

        uint32_t                                                   m_object = 0;
        uint32_t                                                   m_method = 0;
        std::vector<SObjectDependency>                             m_dependencies;

        std::span<const uint8_t>                                   m_dataSpan;
        std::vector<Hyprutils::OS::CFileDescriptor>                m_fds;
    };
};