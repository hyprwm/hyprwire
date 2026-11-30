#include "ServerSocket.hpp"
#include "ServerClient.hpp"
#include "ServerObject.hpp"
#include "../../helpers/Defines.hpp"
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
#include <cstring>
#include <cerrno>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <utility>
#include <hyprutils/utils/ScopeGuard.hpp>

using namespace Hyprwire;
using namespace Hyprutils::OS;
using namespace Hyprutils::Utils;

constexpr size_t  LISTEN_BACKLOG      = 100;
constexpr size_t  MAX_DISPATCH_PASSES = 16;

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
    if (pipe2(pipes, O_CLOEXEC | O_NONBLOCK) < 0)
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
        sc<void>(write(m_exitWriteFd.get(), "x", 1));

        {
            // or it could miss this
            std::lock_guard lk(m_exportPollMtx);
            m_pollEventHandledCV.notify_all();
        }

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

        // connecting to those is refused as well, but they are not ours to remove
        if (!std::filesystem::is_socket(path, ec))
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

    listen(m_fd.get(), LISTEN_BACKLOG);

    m_path      = path;
    m_reserveFd = CFileDescriptor{::open("/dev/null", O_RDONLY | O_CLOEXEC)};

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
    recheckPollFds();
    Syscalls::poll(m_pollfds.data(), m_pollfds.size(), 0);

    // they might have sent something already
    const bool ACCEPTED = dispatchNewConnections();
    if (ACCEPTED)
        Syscalls::poll(m_pollfds.data(), m_pollfds.size(), 0);

    return dispatchExistingConnections() || ACCEPTED;
}

// whatever is left wakes us up again, so that busy clients can't keep us here
void CServerSocket::dispatchPasses() {
    for (size_t i = 0; i < MAX_DISPATCH_PASSES; ++i) {
        if (!dispatchPending())
            break;
    }
}

bool CServerSocket::dispatchEvents(bool block) {
    const auto SELF = m_self.lock();

    m_pollmtx.lock();

    // read from our event fd to avoid events. Not after, as dispatching might cause new ones
    clearEventFd();
    clearWakeupFd();

    dispatchPasses();

    if (block) {
        recheckPollFds();
        Syscalls::poll(m_pollfds.data(), m_pollfds.size(), pollTimeout());
        dispatchPasses();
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
    wakeup();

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

void CServerSocket::wakeup() {
    sc<void>(write(m_wakeupWriteFd.get(), "x", 1));
}

//
void CServerSocket::recheckPollFds() {
    m_pollfds = makePollFds();
}

std::vector<pollfd> CServerSocket::makePollFds() const {
    std::vector<pollfd> pollfds;
    pollfds.reserve(m_clients.size() + 3);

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
            .events = c->pollEvents(),
        });
    }

    return pollfds;
}

// until the next deadline of a client
int CServerSocket::pollTimeout() const {
    auto deadline = HYPRWIRE_NO_DEADLINE;

    for (const auto& c : m_clients) {
        deadline = std::min(deadline, c->deadline());
    }

    if (deadline == HYPRWIRE_NO_DEADLINE)
        return -1;

    const auto REMAINING = std::chrono::ceil<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    return std::max<int>(REMAINING.count(), 0);
}

bool CServerSocket::dispatchNewConnections() {
    if (m_isEmptyListener)
        return false;

    if (!(m_pollfds.at(0).revents & POLLIN))
        return false;

    bool accepted = false;

    for (size_t i = 0; i < LISTEN_BACKLOG; ++i) {
        const int FD = accept4(m_fd.get(), nullptr, nullptr, SOCK_CLOEXEC);

        if (FD < 0 && (errno == EMFILE || errno == ENFILE)) {
            Debug::log(ERR, "[- @ {:.3f}] Rejecting a new client: {}", steadyMillis(), strerror(errno));
            rejectConnection();
            continue;
        }

        if (FD < 0)
            break;

        const auto CLIENT = createClient(FD);
        if (!CLIENT) {
            Debug::log(ERR, "[{} @ {:.3f}] Failed to create a new client", FD, steadyMillis());
            continue;
        }

        CLIENT->m_handshakeDeadline = std::chrono::steady_clock::now() + HYPRWIRE_PEER_TIMEOUT;
        CLIENT->updateDeadline();

        accepted = true;
    }

    if (accepted)
        recheckPollFds();

    return accepted;
}

// with no fds left to accept it, it would keep waking us up
void CServerSocket::rejectConnection() {
    m_reserveFd.reset();
    CFileDescriptor{accept4(m_fd.get(), nullptr, nullptr, SOCK_CLOEXEC)}.reset();
    m_reserveFd = CFileDescriptor{::open("/dev/null", O_RDONLY | O_CLOEXEC)};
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
        if (client->m_error || client->expired() || (events & (POLLIN | POLLOUT | POLLHUP | POLLERR | POLLNVAL)))
            ready.push_back({client, events});
    }

    for (const auto& [client, events] : ready) {
        if (!client->m_error && (events & POLLOUT))
            client->flush();

        // a peer that hung up won't send anything new, so take all that's left
        while (!client->m_error && (events & POLLIN) && dispatchClient(client) && (events & POLLHUP)) {
            ;
        }

        if (events & (POLLHUP | POLLERR | POLLNVAL))
            client->m_error = true;

        // only now, as we might have been the slow ones
        if (!client->m_error && client->expired()) {
            Debug::log(ERR, "[{} @ {:.3f}] Client timed out, disconnecting", client->m_fd.get(), steadyMillis());
            client->m_error = true;
        }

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
    CScopeGuard x([&client] { client->updateDeadline(); });

    auto        data = parseFromFd(client->m_fd);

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

                auto       pollfds = makePollFds();
                const auto TIMEOUT = pollTimeout();

                m_pollmtx.unlock();

                Syscalls::poll(pollfds.data(), pollfds.size(), TIMEOUT);

                if (!m_threadCanPoll)
                    return;

                {
                    std::unique_lock lk(m_exportPollMtx);

                    m_pollEvent = true;
                    sc<void>(write(m_exportWriteFd.get(), "x", 1));

                    m_pollEventHandledCV.wait_for(lk, std::chrono::milliseconds(5000), [this] { return !m_pollEvent || !m_threadCanPoll; });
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
