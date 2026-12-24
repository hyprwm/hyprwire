#pragma once

#include <hyprwire/core/implementation/Object.hpp>
#include <hyprwire/core/implementation/Types.hpp>

#include "ClientSocket.hpp"
#include "../../helpers/Memory.hpp"
#include "../wireObject/IWireObject.hpp"

#include <optional>

namespace Hyprwire {
    class CClientSocket;

    class CClientObject : public IWireObject {
      public:
        CClientObject(SP<CClientSocket> client);
        virtual ~CClientObject();

        virtual const std::vector<SMethod>&                      methodsOut();
        virtual const std::vector<SMethod>&                      methodsIn();
        virtual void                                             errd();
        virtual void                                             sendMessage(const IMessage&);
        virtual Hyprutils::Memory::CSharedPointer<IServerClient> client();
        virtual Hyprutils::Memory::CSharedPointer<IObject>       self();
        virtual Hyprutils::Memory::CSharedPointer<IClientSocket> clientSock();
        virtual bool                                             server();
        virtual SP<IWireObject>                                  objectById(uint32_t id);
        virtual bool                                             onConnection(IWireObject* object);
        virtual void                                             sendCall(CGenericProtocolMessage&& msg);
        virtual SP<IWireObject>                                  adoptReturnedObject(const std::string& object, uint32_t id);

        // the destructor that can be called without any arguments, if any
        std::optional<uint32_t> autoDestructor();

        WP<CClientSocket>       m_client;
    };
};
