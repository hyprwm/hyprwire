#include "ClientSocket.hpp"
#include "../../helpers/Memory.hpp"
#include "../../helpers/Defines.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/Syscalls.hpp"
#include "../../Macros.hpp"
#include "../message/MessageParser.hpp"
#include "../message/messages/IMessage.hpp"
#include "../message/messages/Hello.hpp"
#include "../message/messages/BindProtocol.hpp"
#include "../message/messages/GenericProtocolMessage.hpp"
#include "../message/messages/RoundtripRequest.hpp"
#include "../socket/SocketHelpers.hpp"
#include "../wireObject/IWireObject.hpp"
#include "ClientObject.hpp"
#include "ServerSpec.hpp"

#include <hyprwire/core/implementation/Object.hpp>
#include <hyprwire/core/implementation/Types.hpp>
#include <hyprwire/core/implementation/Spec.hpp>
#include <hyprwire/core/implementation/ClientImpl.hpp>

#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <cstring>

#include <filesystem>
#include <utility>
#include <hyprutils/utils/ScopeGuard.hpp>

using namespace Hyprwire;
using namespace Hyprutils::OS;
using namespace Hyprutils::Utils;

namespace {
    std::chrono::milliseconds g_handshakeMax = std::chrono::milliseconds(5000);

    constexpr auto            SEND_TIMEOUT = std::chrono::milliseconds(5000);
}

SP<IClientSocket> IClientSocket::open(const std::string& path) {
    SP<CClientSocket> sock = makeShared<CClientSocket>();
    sock->m_self           = sock;

    if (!sock->attempt(path))
        return nullptr;

    return sock;
}

SP<IClientSocket> IClientSocket::open(const int fd) {
    SP<CClientSocket> sock = makeShared<CClientSocket>();
    sock->m_self           = sock;

    if (!sock->attemptFromFd(fd))
        return nullptr;

    return sock;
}

CClientSocket::~CClientSocket() {
    disconnectOnError();
}

bool CClientSocket::attempt(const std::string& path) {
    m_fd                          = CFileDescriptor{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    sockaddr_un     serverAddress = {.sun_family = AF_UNIX};

    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec)
        return false;

    if (path.size() >= 108)
        return false;

    strcpy(serverAddress.sun_path, path.c_str());

    if (connect(m_fd.get(), (sockaddr*)&serverAddress, SUN_LEN(&serverAddress)) < 0) {
        Debug::log(ERR, "err: {}", errno);
        return false;
    }

    m_pollfds = {pollfd{
        .fd     = m_fd.get(),
        .events = POLLIN,
    }};

    // send hello instantly
    sendMessage(CHelloMessage());

    return true;
}

bool CClientSocket::attemptFromFd(const int fd) {
    m_fd = CFileDescriptor{fd};

    m_fd.setFlags(FD_CLOEXEC);

    m_pollfds = {pollfd{
        .fd     = m_fd.get(),
        .events = POLLIN,
    }};

    // send hello instantly
    sendMessage(CHelloMessage());

    return true;
}

void CClientSocket::addImplementation(SP<IProtocolClientImplementation>&& x) {
    m_impls.emplace_back(std::move(x));
}

void CClientSocket::setHandshakeTimeoutForTests(std::chrono::milliseconds timeout) {
    g_handshakeMax = timeout;
}

void CClientSocket::resetHandshakeTimeoutForTests() {
    g_handshakeMax = std::chrono::milliseconds(5000);
}

//
bool CClientSocket::dispatchEvents(bool block) {
    const auto  self = m_self.lock();
    CScopeGuard onError([this] {
        if (m_error)
            disconnectOnError();
    });

    if (m_error)
        return false;

    collectOrphanedObjects();

    int ret = 0;
    if (!m_handshakeDone) {
        const auto elapsed = std::chrono::steady_clock::now() - m_handshakeBegin;
        const auto maxMs   = g_handshakeMax;

        if (block && elapsed >= maxMs) {
            Debug::log(ERR, "handshake error: timed out");
            disconnectOnError();
            return false;
        }

        const auto timeout = block ? std::chrono::duration_cast<std::chrono::milliseconds>(maxMs - elapsed).count() : 0;
        ret                = Syscalls::poll(m_pollfds.data(), m_pollfds.size(), static_cast<int>(timeout));
        if (block && !ret) {
            Debug::log(ERR, "handshake error: timed out");
            disconnectOnError();
            return false;
        }
    }

    if (m_handshakeDone)
        ret = Syscalls::poll(m_pollfds.data(), m_pollfds.size(), block ? -1 : 0);

    if (ret < 0) {
        if (errno == EINTR)
            return !m_error;
        disconnectOnError();
        return false;
    }

    const auto revents = m_pollfds[0].revents;
    if (!(revents & POLLIN)) {
        if (revents & (POLLHUP | POLLERR | POLLNVAL)) {
            disconnectOnError();
            return false;
        }
        collectOrphanedObjects();
        return !m_error;
    }

    // a server that hung up won't send anything new, so take all that's left
    const bool HUNG_UP = revents & POLLHUP;
    do {
        if (!receive(HUNG_UP))
            return false;
    } while (HUNG_UP);

    if (revents & (POLLERR | POLLNVAL)) {
        disconnectOnError();
        return false;
    }

    flushPendingOutgoing();

    collectOrphanedObjects();

    return !m_error;
}

void CClientSocket::flushPendingOutgoing() {
    // in order, so nothing overtakes what was called earlier
    while (!m_pendingOutgoing.empty() && !m_error) {
        auto& msg  = m_pendingOutgoing.front();
        bool  gone = false, ready = true;

        for (const auto& dependency : msg.m_dependencies) {
            const auto OBJECT = reinterpretPointerCast<CClientObject>(objectForSeq(dependency.seq));
            gone              = gone || !OBJECT;
            ready             = ready && OBJECT && OBJECT->m_id;
        }

        if (!gone && !ready)
            return;

        // whatever it was for is gone, so it can't be sent anymore
        if (gone) {
            m_pendingOutgoing.erase(m_pendingOutgoing.begin());
            continue;
        }

        for (const auto& dependency : msg.m_dependencies) {
            msg.resolve(dependency, reinterpretPointerCast<CClientObject>(objectForSeq(dependency.seq))->m_id);
        }

        TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -> Handle deferred: {}", m_fd.get(), steadyMillis(), msg.parseData()));
        sendMessage(msg);
        m_pendingOutgoing.erase(m_pendingOutgoing.begin());
    }
}

bool CClientSocket::receive(bool hungUp) {
    auto data = parseFromFd(m_fd);

    if (data.bad) {
        Debug::log(ERR, "fatal: received malformed message from server");
        disconnectOnError();
        return false;
    }

    if (data.data.empty() && (data.closed || hungUp)) {
        disconnectOnError();
        return false;
    }

    const auto RET = g_messageParser->handleMessage(data, m_self.lock());

    if (RET != MESSAGE_PARSED_OK) {
        Debug::log(ERR, "fatal: failed to handle message on wire");
        disconnectOnError();
        return false;
    }

    return !m_error;
}

void CClientSocket::sendMessage(const IMessage& message) {
    TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -> {}", m_fd.get(), steadyMillis(), message.parseData()));

    if (message.m_data.size() > HYPRWIRE_MAX_MESSAGE_LENGTH) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: refusing to send a message of {} bytes, max is {}", m_fd.get(), steadyMillis(), message.m_data.size(), HYPRWIRE_MAX_MESSAGE_LENGTH);
        m_error = true;
        return;
    }

    const auto                       DEADLINE = std::chrono::steady_clock::now() + SEND_TIMEOUT;
    std::span<const uint8_t>         data     = message.m_data;
    std::span<const CFileDescriptor> fds      = message.fds();

    while (m_fd.isValid() && !data.empty()) {
        const auto SENT = sendToFd(m_fd, data, fds);

        if (SENT >= 0) {
            data = data.subspan(SENT);
            fds  = {};
            continue;
        }

        // we'll find out when receiving, there might still be something left
        if (errno == EPIPE || errno == ECONNRESET)
            return;

        if (errno != EAGAIN && errno != EWOULDBLOCK) {
            Debug::log(ERR, "fatal: failed to send to the server: {}", strerror(errno));
            m_error = true;
            return;
        }

        const auto REMAINING = std::chrono::ceil<std::chrono::milliseconds>(DEADLINE - std::chrono::steady_clock::now()).count();
        pollfd     pfd       = {
            .fd     = m_fd.get(),
            .events = POLLOUT,
        };

        if (REMAINING <= 0 || Syscalls::poll(&pfd, 1, sc<int>(REMAINING)) == 0) {
            Debug::log(ERR, "fatal: the server is not receiving");
            m_error = true;
            return;
        }
    }
}

int CClientSocket::extractLoopFD() {
    return m_fd.get();
}

void CClientSocket::serverSpecs(const std::vector<std::string>& s) {
    try {
        for (const auto& specName : s) {
            size_t atPos = specName.find_last_of('@');
            m_serverSpecs.emplace_back(makeShared<CServerSpec>(specName.substr(0, atPos), std::stoul(specName.substr(atPos + 1))));
        }
    } catch (...) {
        Debug::log(ERR, "fatal: failed to parse server specs");
        disconnectOnError();
    }

    m_handshakeDone = true;
}

bool CClientSocket::waitForHandshake() {
    const auto self  = m_self.lock();
    m_handshakeBegin = std::chrono::steady_clock::now();

    while (!m_error && !m_handshakeDone) {
        if (!dispatchEvents(true))
            return false;
    }

    return !m_error;
}

bool CClientSocket::isHandshakeDone() {
    return m_handshakeDone;
}

SP<IProtocolSpec> CClientSocket::getSpec(const std::string& name) {
    for (const auto& s : m_serverSpecs) {
        if (s->specName() == name)
            return s;
    }
    return nullptr;
}

void CClientSocket::onSeq(uint32_t seq, uint32_t id) {
    if (m_error)
        return;

    auto object = reinterpretPointerCast<CClientObject>(objectForSeq(seq));
    if (!object) {
        Debug::log(WARN, "[{} @ {:.3f}] -> No object for sequence {} (Would be id {}).!", m_fd.get(), steadyMillis(), seq, id);
        return;
    }

    if (!id) {
        Debug::log(ERR, "invalid object id for sequence {}", seq);
        disconnectOnError();
        return;
    }

    object->m_id = id;
    // Detach before calling user code: it can bind again or disconnect the socket.
    auto completion = m_pendingBinds.extract(seq);
    if (!completion.empty() && completion.mapped())
        completion.mapped()(object);
}

SP<IObject> CClientSocket::bindProtocol(const SP<IProtocolSpec>& spec, uint32_t version) {
    const auto self   = m_self.lock();
    auto       object = beginBindProtocol(spec, version);
    if (!object)
        return nullptr;

    waitForObject(object);
    return !m_error && object->m_id ? object : nullptr;
}

void CClientSocket::bindProtocolAsync(const SP<IProtocolSpec>& spec, uint32_t version, std::function<void(SP<IObject>)>&& completion) {
    const auto self   = m_self.lock();
    auto       object = beginBindProtocol(spec, version);
    if (!object) {
        if (completion)
            completion(nullptr);
        return;
    }

    m_pendingBinds.emplace(object->m_seq, std::move(completion));
}

SP<CClientObject> CClientSocket::beginBindProtocol(const SP<IProtocolSpec>& spec, uint32_t version) {
    if (m_error || !spec) {
        disconnectOnError();
        return nullptr;
    }

    if (version > spec->specVer()) {
        Debug::log(ERR, "version {} is larger than current spec ver of {}", version, spec->specVer());
        disconnectOnError();
        return nullptr;
    }

    const auto objects = spec->objects();
    if (objects.empty() || !objects.front()) {
        Debug::log(ERR, "protocol spec has no binding object");
        disconnectOnError();
        return nullptr;
    }

    auto object            = makeShared<CClientObject>(m_self.lock());
    object->m_spec         = objects.front();
    object->m_seq          = ++m_seq;
    object->m_version      = version;
    object->m_self         = object;
    object->m_protocolName = spec->specName();
    m_objects.emplace_back(object);

    auto bindMessage = CBindProtocolMessage(spec->specName(), object->m_seq, version);
    sendMessage(bindMessage);

    return object;
}

SP<CClientObject> CClientSocket::makeObject(const std::string& protocolName, const std::string& objectName, uint32_t version, uint32_t seq) {
    auto object            = makeShared<CClientObject>(m_self.lock());
    object->m_self         = object;
    object->m_protocolName = protocolName;

    for (const auto& p : m_impls) {
        if (p->protocol()->specName() != protocolName)
            continue;

        for (const auto& o : p->protocol()->objects()) {
            if (o->objectName() != objectName)
                continue;

            object->m_spec = o;
            break;
        }
        break;
    }

    if (!object->m_spec)
        return nullptr;

    object->m_seq     = seq;
    object->m_version = version;
    m_objects.emplace_back(object);
    return object;
}

void CClientSocket::waitForObject(SP<IWireObject> x) {
    const auto self   = m_self.lock();
    m_waitingOnObject = x;
    while (!x->m_id && !m_error) {
        if (!dispatchEvents(true))
            break;
    }
    m_waitingOnObject.reset();
}

void CClientSocket::onGeneric(CGenericProtocolMessage& msg) {
    SP<CClientObject> object;

    for (const auto& o : m_objects) {
        // unconfirmed objects have no id yet
        if (o && o->m_id != 0 && o->m_id == msg.m_object) {
            object = o;
            break;
        }
    }

    if (!object) {
        Debug::log(ERR, "[{} @ {:.3f}] -> Generic message references unknown object {}", m_fd.get(), steadyMillis(), msg.m_object);
        disconnectOnError();
        return;
    }

    object->called(msg.m_method, msg.m_dataSpan, std::move(msg.m_fds));
}

void CClientSocket::destroyObject(uint32_t id) {
    std::erase_if(m_objects, [id](const auto& obj) { return obj && obj->m_id == id; });
}

void CClientSocket::onObjectDestroyed(uint32_t id) {
    const auto OBJECT = std::ranges::find_if(m_objects, [id](const auto& obj) { return obj && obj->m_id == id; });

    if (!supportsDestroyAck() || OBJECT == m_objects.end() || !(*OBJECT)->m_destroyed) {
        Debug::log(ERR, "[{} @ {:.3f}] -> Server confirmed the destruction of object {}, which we did not destroy", m_fd.get(), steadyMillis(), id);
        disconnectOnError();
        return;
    }

    // destroyed last, as that might run user code that modifies m_objects
    const auto DESTROYED = *OBJECT;
    m_objects.erase(OBJECT);
}

bool CClientSocket::supportsDestroyAck() const {
    return m_version >= HYPRWIRE_PROTOCOL_VER_DESTROY_ACK;
}

void CClientSocket::collectOrphanedObjects() {
    // destroyed last, as that might run user code that modifies m_objects
    std::vector<SP<CClientObject>> orphaned;

    std::erase_if(m_objects, [this, &orphaned](const auto& obj) {
        if (!obj)
            return true;

        if (obj->m_id == 0 || obj.strongRef() > 1)
            return false;

        // the server can still send events to it, so it stays around, inert
        if (!obj->m_destroyed && !obj->autoDestructor())
            return false;

        // the server confirms when it's gone, until then events for it are ignored
        if (supportsDestroyAck()) {
            if (!obj->m_destroyed)
                orphaned.emplace_back(obj);
            return false;
        }

        TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -> Cleaning up orphaned object {}", m_fd.get(), steadyMillis(), obj->m_id));
        orphaned.emplace_back(obj);
        return true;
    });

    for (const auto& obj : orphaned) {
        if (const auto DESTRUCTOR = obj->autoDestructor(); DESTRUCTOR && !obj->m_destroyed)
            obj->call(*DESTRUCTOR);
    }
}

SP<IObject> CClientSocket::objectForId(uint32_t id) {
    for (const auto& o : m_objects) {
        if (o->m_id == id)
            return o;
    }
    return nullptr;
}

SP<IObject> CClientSocket::objectForSeq(uint32_t seq) {
    // objects the server created have none
    if (!seq)
        return nullptr;

    for (const auto& o : m_objects) {
        if (o->m_seq == seq)
            return o;
    }
    return nullptr;
}

void CClientSocket::disconnectOnError() {
    const auto self = m_self.lock();
    m_error         = true;
    m_fd.reset();

    auto pending = std::exchange(m_pendingBinds, {});
    for (auto& [seq, completion] : pending) {
        if (completion)
            completion(nullptr);
    }
}

void CClientSocket::roundtrip() {
    const auto self = m_self.lock();
    if (m_error)
        return;

    auto nextSeq = ++m_lastSentRoundtripSeq;
    sendMessage(CRoundtripRequestMessage(nextSeq));

    while (m_lastAckdRoundtripSeq < nextSeq) {
        if (!dispatchEvents(true))
            break;
    }
}
