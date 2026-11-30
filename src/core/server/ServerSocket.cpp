#include "ServerSocket.hpp"
#include "ServerClient.hpp"
#include "ServerObject.hpp"
#include "../../helpers/Memory.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/Syscalls.hpp"
#include "../../Macros.hpp"
#include "../message/MessageParser.hpp"
#include "../message/messages/FatalProtocolError.hpp"
#include "../message/messages/RoundtripDone.hpp"
#include "../socket/SocketHelpers.hpp"

#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <cstring>
#include <cerrno>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <utility>
#include <hyprutils/utils/ScopeGuard.hpp>

using namespace Hyprwire;
using namespace Hyprutils::OS;
using namespace Hyprutils::Utils;

SP<IServerSocket> IServerSocket::open(const std::string& path) {
    SP<CServerSocket> sock = makeShared<CServerSocket>();
    sock->m_self           = sock;

    if (!sock->attempt(path))
        return nullptr;

    return sock;
}

SP<IServerSocket> IServerSocket::open() {
    SP<CServerSocket> sock = makeShared<CServerSocket>();
    sock->m_self           = sock;

    if (!sock->attemptEmpty())
        return nullptr;

    return sock;
}

CServerSocket::CServerSocket() {
    int pipes[2];
    if (pipe2(pipes, O_CLOEXEC) < 0)
        Debug::log(ERR, "[- @ {:.3f}] Open wakeup pipes: {}", steadyMillis(), strerror(errno));

    else {
        m_wakeupFd      = CFileDescriptor{pipes[0]};
        m_wakeupWriteFd = CFileDescriptor{pipes[1]};
    }
}

CServerSocket::~CServerSocket() {
    m_destroying = true;

    if (m_pollThread.joinable()) {
        m_threadCanPoll = false;
        m_pollEvent     = false;
        sc<void>(write(m_exitWriteFd.get(), "x", 1));
        m_pollEventHandledCV.notify_all();
        m_pollThread.join();
    }

    m_fd.reset();

    auto clients = std::exchange(m_clients, {});
    for (const auto& client : clients) {
        client->disconnect();
    }

    if (!m_path.empty()) {
        std::error_code ec;
        std::filesystem::remove(m_path, ec);
    }
}

bool CServerSocket::attempt(const std::string& path) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        if (ec)
            return false;

        // check if the socket is alive, if so, fuck off.
        m_fd                      = CFileDescriptor{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
        sockaddr_un serverAddress = {.sun_family = AF_UNIX};

        if (path.size() >= 108)
            return false;

        strcpy(serverAddress.sun_path, path.c_str());

        const bool FAILURE = connect(m_fd.get(), (sockaddr*)&serverAddress, SUN_LEN(&serverAddress)) < 0;

        if (!FAILURE) {
            m_fd.reset();
            return false; // alive
        }

        if (errno != ECONNREFUSED)
            return false; // likely alive

        m_fd.reset();

        // remove file and continue
        std::filesystem::remove(path, ec);

        if (ec)
            return false; // no perms?
    }

    m_fd                      = CFileDescriptor{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
    sockaddr_un serverAddress = {.sun_family = AF_UNIX};

    if (path.size() >= 108)
        return false;

    strcpy(serverAddress.sun_path, path.c_str());

    if (bind(m_fd.get(), (sockaddr*)&serverAddress, SUN_LEN(&serverAddress)))
        return false;

    listen(m_fd.get(), 100);

    m_path = path;

    recheckPollFds();

    return true;
}

bool CServerSocket::attemptEmpty() {
    m_isEmptyListener = true;

    recheckPollFds();

    return true;
}

void CServerSocket::addImplementation(SP<IProtocolServerImplementation>&& x) {
    m_impls.emplace_back(std::move(x));
}

bool CServerSocket::dispatchPending() {
    Syscalls::poll(m_pollfds.data(), m_pollfds.size(), 0);
    if (dispatchNewConnections())
        return dispatchPending();

    return dispatchExistingConnections();
}

bool CServerSocket::dispatchEvents(bool block) {
    const auto SELF = m_self.lock();

    m_pollmtx.lock();

    while (dispatchPending()) {
        ;
    }

    // read from our event fd to avoid events
    clearEventFd();
    clearWakeupFd();

    if (block) {
        Syscalls::poll(m_pollfds.data(), m_pollfds.size(), -1);
        while (dispatchPending()) {
            ;
        }
    }

    m_pollmtx.unlock();

    std::unique_lock lk(m_exportPollMtx);
    m_pollEvent = false;
    m_pollEventHandledCV.notify_all();

    return true;
}

void CServerSocket::clearFd(const Hyprutils::OS::CFileDescriptor& fd) {
    char   buf[128];
    pollfd pfd = {
        .fd     = fd.get(),
        .events = POLLIN,

    };

    while (fd.isValid()) {
        Syscalls::poll(&pfd, 1, 0);

        if (pfd.revents & POLLIN) {
            sc<void>(read(fd.get(), buf, 127));
            continue;
        }

        break;
    }
}

void CServerSocket::clearEventFd() {
    clearFd(m_exportFd);
}

void CServerSocket::clearWakeupFd() {
    clearFd(m_wakeupFd);
}

SP<CServerClient> CServerSocket::createClient(int fd) {
    if (m_destroying) {
        CFileDescriptor closed{fd};
        return nullptr;
    }

    auto x = makeShared<CServerClient>(fd);
    if (x->m_fd.isClosed() || !x->m_fd.isValid())
        return nullptr;

    x->m_self   = x;
    x->m_server = m_self;
    m_clients.emplace_back(x);

    return x;
}

SP<IServerClient> CServerSocket::addClient(int fd) {
    std::lock_guard lock(m_pollmtx);
    auto            x = createClient(fd);

    recheckPollFds();

    // wake up any poller
    sc<void>(write(m_wakeupWriteFd.get(), "x", 1));

    return x;
}

bool CServerSocket::removeClient(int fd) {
    const auto      SELF = m_self.lock();
    std::lock_guard lock(m_pollmtx);
    const auto      it = std::ranges::find_if(m_clients, [fd](const auto& client) { return client->m_fd.get() == fd; });
    if (it == m_clients.end())
        return false;

    auto client = *it;
    m_clients.erase(it);
    recheckPollFds();
    client->disconnect();

    return true;
}

size_t CServerSocket::internalFds() {
    return m_isEmptyListener ? 2 : 3;
}

//
void CServerSocket::recheckPollFds() {
    m_pollfds.clear();

    if (!m_isEmptyListener) {
        m_pollfds.emplace_back(pollfd{
            .fd     = m_fd.get(),
            .events = POLLIN,
        });
    }

    m_pollfds.emplace_back(pollfd{
        .fd     = m_exitFd.get(),
        .events = POLLIN,
    });

    m_pollfds.emplace_back(pollfd{
        .fd     = m_wakeupFd.get(),
        .events = POLLIN,
    });

    for (const auto& c : m_clients) {
        m_pollfds.emplace_back(pollfd{
            .fd     = c->m_fd.get(),
            .events = POLLIN,
        });
    }
}

bool CServerSocket::dispatchNewConnections() {
    if (m_isEmptyListener)
        return false;

    if (!(m_pollfds.at(0).revents & POLLIN))
        return false;

    sockaddr_in clientAddress = {};
    socklen_t   clientSize    = sizeof(clientAddress);

    int         fd = accept4(m_fd.get(), (sockaddr*)&clientAddress, &clientSize, SOCK_CLOEXEC);
    auto        x  = createClient(fd);

    if (!x) {
        Debug::log(ERR, "[{} @ {:.3f}] Failed to create a new client", fd, steadyMillis());
        return false;
    }

    recheckPollFds();

    return true;
}

bool CServerSocket::dispatchExistingConnections() {
    struct SReadyClient {
        SP<CServerClient> client;
        short             events = 0;
    };

    std::vector<SReadyClient> ready;
    bool                      needsPollRecheck = false;

    // Request handlers may add or remove clients, invalidating the live poll list.
    for (size_t i = internalFds(); i < m_pollfds.size(); ++i) {
        const auto& client = m_clients.at(i - internalFds());
        const auto  events = m_pollfds.at(i).revents;
        if (client->m_error || (events & (POLLIN | POLLHUP | POLLERR | POLLNVAL)))
            ready.push_back({client, events});
    }

    for (const auto& [client, events] : ready) {
        // a peer that hung up won't send anything new, so take all that's left
        while (!client->m_error && (events & POLLIN) && dispatchClient(client) && (events & POLLHUP)) {
            ;
        }

        if (events & (POLLHUP | POLLERR | POLLNVAL))
            client->m_error = true;

        needsPollRecheck |= client->m_error;
    }

    if (needsPollRecheck) {
        std::vector<SP<CServerClient>> disconnected;
        std::erase_if(m_clients, [&](const auto& client) {
            if (!client->m_error)
                return false;
            disconnected.emplace_back(client);
            return true;
        });
        recheckPollFds();

        for (const auto& client : disconnected) {
            client->disconnect();
        }
    }

    return !ready.empty();
}

// returns whether it might have more to say
bool CServerSocket::dispatchClient(SP<CServerClient> client) {
    auto data = parseFromFd(client->m_fd);

    if (data.bad) {
        client->sendMessage(CFatalErrorMessage(nullptr, -1, "fatal: invalid message on wire"));
        client->m_error = true;
        return false;
    }

    if (data.data.empty()) {
        client->m_error = client->m_error || data.closed;
        return false;
    }

    const auto RET = g_messageParser->handleMessage(data, client);

    if (RET != MESSAGE_PARSED_OK) {
        client->sendMessage(CFatalErrorMessage(nullptr, -1, "fatal: failed to handle message on wire"));
        client->m_error = true;
        return false;
    }

    if (client->m_scheduledRoundtripSeq > 0) {
        client->sendMessage(CRoundtripDoneMessage{client->m_scheduledRoundtripSeq});
        client->m_scheduledRoundtripSeq = 0;
    }

    return !client->m_error;
}

int CServerSocket::extractLoopFD() {
    if (!m_exportFd.isValid()) {
        int pipes[2];
        if (pipe2(pipes, O_CLOEXEC) < 0) {
            Debug::log(ERR, "[- @ {:.3f}] Failed to export pipes for poll thread: {}", steadyMillis(), strerror(errno));
            return -1;
        }

        m_exportFd      = CFileDescriptor{pipes[0]};
        m_exportWriteFd = CFileDescriptor{pipes[1]};

        if (pipe2(pipes, O_CLOEXEC) < 0) {
            Debug::log(ERR, "[- @ {:.3f}] Failed to exit pipes for poll thread: {}", steadyMillis(), strerror(errno));
            return -1;
        }

        m_exitFd      = CFileDescriptor{pipes[0]};
        m_exitWriteFd = CFileDescriptor{pipes[1]};

        m_threadCanPoll = true;

        recheckPollFds();

        m_pollThread = std::thread([this] {
            while (m_threadCanPoll) {
                m_pollmtx.lock();

                std::vector<pollfd> pollfds;
                if (!m_isEmptyListener) {
                    pollfds.emplace_back(pollfd{
                        .fd     = m_fd.get(),
                        .events = POLLIN,
                    });
                }

                pollfds.emplace_back(pollfd{
                    .fd     = m_exitFd.get(),
                    .events = POLLIN,
                });

                pollfds.emplace_back(pollfd{
                    .fd     = m_wakeupFd.get(),
                    .events = POLLIN,
                });

                for (const auto& c : m_clients) {
                    pollfds.emplace_back(pollfd{
                        .fd     = c->m_fd.get(),
                        .events = POLLIN,
                    });
                }

                m_pollmtx.unlock();

                Syscalls::poll(pollfds.data(), pollfds.size(), -1);

                if (!m_threadCanPoll)
                    return;

                {
                    std::unique_lock lk(m_exportPollMtx);

                    m_pollEvent = true;
                    sc<void>(write(m_exportWriteFd.get(), "x", 1));

                    m_pollEventHandledCV.wait_for(lk, std::chrono::milliseconds(5000), [this] { return !m_pollEvent; });
                }
            }
        });
    }

    return m_exportFd.get();
}

SP<IObject> CServerSocket::createObject(SP<IServerClient> clientIface, SP<IObject> reference, const std::string& object, uint32_t seq) {
    if (!clientIface || !reference)
        return nullptr;

    auto client = reinterpretPointerCast<CServerClient>(clientIface);
    auto ref    = reinterpretPointerCast<CServerObject>(reference);

    auto newObject = client->createObject(ref->m_protocolName, object, ref->m_version, seq);

    if (!newObject)
        return nullptr;

    return newObject;
}

void CServerSocket::setNewClientHandler(std::function<void(Hyprutils::Memory::CSharedPointer<IServerClient>)>&& fn) {
    m_newClientHandler = std::move(fn);
}
