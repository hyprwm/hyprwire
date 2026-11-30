#pragma once

#include <hyprwire/core/ServerSocket.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include "../../helpers/Memory.hpp"

#include <atomic>
#include <condition_variable>
#include <vector>
#include <thread>
#include <mutex>
#include <sys/poll.h>

namespace Hyprwire {
    class CServerClient;

    class CServerSocket : public IServerSocket {
      public:
        CServerSocket();
        virtual ~CServerSocket();

        bool                                           attempt(const std::string& path);
        bool                                           attemptEmpty();

        virtual void                                   addImplementation(SP<IProtocolServerImplementation>&&) override;
        virtual bool                                   dispatchEvents(bool block) override;
        virtual int                                    extractLoopFD() override;
        virtual SP<IObject>                            createObject(SP<IServerClient> client, SP<IObject> reference, const std::string& object, uint32_t seq) override;
        virtual SP<IServerClient>                      addClient(int fd) override;
        virtual bool                                   removeClient(int fd) override;
        virtual void                                   setNewClientHandler(std::function<void(Hyprutils::Memory::CSharedPointer<IServerClient>)>&& fn) override;

        void                                           recheckPollFds();
        std::vector<pollfd>                            makePollFds() const;
        int                                            pollTimeout() const;
        void                                           wakeup();
        bool                                           dispatchNewConnections();
        bool                                           dispatchExistingConnections();
        bool                                           dispatchPending();
        void                                           dispatchPasses();
        bool                                           dispatchClient(SP<CServerClient> client);
        void                                           clearEventFd();
        void                                           clearWakeupFd();
        void                                           clearFd(const Hyprutils::OS::CFileDescriptor& fd);
        size_t                                         internalFds();

        std::vector<SP<IProtocolServerImplementation>> m_impls;

        Hyprutils::OS::CFileDescriptor                 m_fd, m_reserveFd;
        Hyprutils::OS::CFileDescriptor                 m_exportFd, m_exportWriteFd;
        Hyprutils::OS::CFileDescriptor                 m_exitFd, m_exitWriteFd;
        Hyprutils::OS::CFileDescriptor                 m_wakeupFd, m_wakeupWriteFd;

        std::vector<pollfd>                            m_pollfds;
        std::vector<SP<CServerClient>>                 m_clients;

        WP<CServerSocket>                              m_self;

        std::atomic<bool>                              m_threadCanPoll = false;
        std::thread                                    m_pollThread;
        std::recursive_mutex                           m_pollmtx;
        std::mutex                                     m_exportPollMtx;
        std::condition_variable                        m_pollEventHandledCV;
        bool                                           m_pollEvent = false;

        bool                                           m_isEmptyListener = false;
        std::string                                    m_path;

        std::function<void(Hyprutils::Memory::CSharedPointer<IServerClient>)> m_newClientHandler;

      private:
        SP<CServerClient> createClient(int fd);
        void              rejectConnection();
        bool              m_destroying = false;
    };
};
