#pragma once

#include <hyprwire/core/implementation/Object.hpp>
#include <hyprwire/core/implementation/Types.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <optional>
#include <span>
#include <vector>
#include <cstdint>

#include "../../helpers/Memory.hpp"

namespace Hyprwire {
    class IMessage;

    class IWireObject : public IObject {
      public:
        virtual ~IWireObject();

        virtual uint32_t                    call(uint32_t id, ...);
        virtual void                        listen(uint32_t id, void* fn);
        virtual void                        called(uint32_t id, const std::span<const uint8_t>& data, std::vector<Hyprutils::OS::CFileDescriptor> fds);
        virtual const std::vector<SMethod>& methodsOut()                 = 0;
        virtual const std::vector<SMethod>& methodsIn()                  = 0;
        virtual void                        errd()                       = 0;
        virtual void                        sendMessage(const IMessage&) = 0;
        virtual bool                        server()                     = 0;
        virtual SP<IWireObject>             objectById(uint32_t id)      = 0; // on the same connection

        std::vector<void*>                  m_listeners;
        uint32_t                            m_id = 0, m_version = 0, m_seq = 1;
        bool                                m_destroyed = false;
        std::string                         m_protocolName;

        SP<IProtocolObjectSpec>             m_spec;
        WP<IWireObject>                     m_self;

      protected:
        IWireObject() = default;

      private:
        // the peer broke the protocol
        void rejectCall(const std::string& reason);

        // the ID to send for an object argument, if it can be sent
        std::optional<uint32_t> sendableObjectId(IObject* object, const SObjectArgument& arg);

        enum eReceivedObject : uint8_t {
            RECEIVED_OBJECT_OK = 0,
            RECEIVED_OBJECT_DROP_CALL,
            RECEIVED_OBJECT_REJECT_CALL,
        };

        // resolves the ID of an object argument we received. Destroyed objects might resolve to null
        eReceivedObject receivedObject(uint32_t id, const SObjectArgument& arg, SP<IWireObject>& object, std::string& error);
    };
};
