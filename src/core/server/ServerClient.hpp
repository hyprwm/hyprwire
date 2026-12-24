#pragma once

#include <hyprutils/os/FileDescriptor.hpp>
#include <hyprwire/core/ServerSocket.hpp>
#include <atomic>
#include <cstdint>
#include <map>
#include <vector>
#include "../message/MessageBuffer.hpp"
#include "../socket/OutgoingQueue.hpp"
#include "../../helpers/Defines.hpp"
#include "../../helpers/Memory.hpp"

namespace Hyprwire {
    class IMessage;
    class CServerSocket;
    class CServerObject;
    class CGenericProtocolMessage;

    class CServerClient : public IServerClient {
      public:
        CServerClient(int fd);
        virtual ~CServerClient();

        virtual int                             getPID() override;
        virtual std::optional<SPeerCredentials> getPeerCredentials() const override;
        virtual void                            setProtocolFilter(std::function<bool(std::string_view)>&& fn) override;
        virtual void                            setDisconnectHandler(std::function<void()>&& fn) override;
        virtual Hyprutils::OS::CFileDescriptor  openPeerPidFD() const override;
        virtual SP<IObject>                     objectForId(uint32_t id) override;

        void                                    disconnect();
        void                                    sendMessage(const IMessage& message);
        void                                    flush();
        short                                   pollEvents() const;
        TDeadline                               deadline() const;
        bool                                    expired() const;
        void                                    updateDeadline();
        SP<CServerObject>                       createObject(const std::string& protocol, const std::string& object, uint32_t version, uint32_t seq);
        SP<CServerObject>                       createServerObject(const std::string& protocol, const std::string& object, uint32_t version);
        SP<CServerObject>                       allocateObject(uint32_t version);
        void                                    destroyObject(uint32_t id, bool acknowledge);
        void                                    collectDestroyedObjects();
        void                                    onBind(SP<CServerObject> obj);
        void                                    onGeneric(CGenericProtocolMessage& msg);
        void                                    dispatchFirstPoll();
        void                                    setupExposedProtocols();

        Hyprutils::OS::CFileDescriptor          m_fd;

        bool                                    m_firstPollDone = false;

        uint32_t                                m_version = 0, m_maxId = 1;
        bool                                    m_error = false;

        TDeadline                               m_handshakeDeadline = HYPRWIRE_NO_DEADLINE;

        uint32_t                                m_scheduledRoundtripSeq = 0;

        CMessageBuffer                          m_incoming;

        std::map<uint32_t, SP<CServerObject>>   m_objects; // by id

        WP<CServerSocket>                       m_server;
        WP<CServerClient>                       m_self;

        std::function<bool(std::string_view)>   m_protocolFilter;
        std::vector<std::string>                m_exposedProtocols;

      private:
        void           readPeerCredentials();
        COutgoingQueue m_outgoing;

        // read by the polling thread
        std::atomic<bool>               m_wantsWrite = false;
        std::atomic<TDeadline>          m_deadline   = HYPRWIRE_NO_DEADLINE;

        std::optional<SPeerCredentials> m_peerCredentials;
        std::function<void()>           m_disconnectHandler;
        bool                            m_disconnecting = false;
        bool                            m_disconnected  = false;
    };
};
