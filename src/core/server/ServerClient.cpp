#include "ServerClient.hpp"
#include "ServerObject.hpp"
#include "ServerSocket.hpp"
#include "../message/messages/IMessage.hpp"
#include "../message/messages/NewObject.hpp"
#include "../message/messages/GenericProtocolMessage.hpp"
#include "../message/messages/FatalProtocolError.hpp"
#include "../message/messages/ObjectDestroyed.hpp"
#include "../../helpers/Defines.hpp"
#include "../../helpers/Log.hpp"
#include "../../Macros.hpp"

#include <hyprwire/core/implementation/ServerImpl.hpp>
#include <hyprwire/core/implementation/Spec.hpp>

#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/types.h>

#include <algorithm>
#include <cstring>
#include <utility>

#if defined(__FreeBSD__)
#include <sys/ucred.h>
#include <sys/un.h>
#endif

using namespace Hyprwire;
using namespace Hyprutils::OS;

CServerClient::CServerClient(int fd) : m_fd(fd) {
    m_fd.setFlags(FD_CLOEXEC);
    readPeerCredentials();
}

CServerClient::~CServerClient() {
    TRACE(Debug::log(TRACE, "[{}] destroying client", m_fd.get()));
    disconnect();
}

void CServerClient::disconnect() {
    if (m_disconnecting || m_disconnected)
        return;

    m_disconnecting = true;
    m_error         = true;
    m_fd.reset();

    auto objects = std::exchange(m_objects, {});

    for (const auto& [id, o] : objects) {
        o->m_destroyed = true;
        o->sendDestroyIfNeeded();
    }

    m_disconnected  = true;
    m_disconnecting = false;
    auto handler    = std::exchange(m_disconnectHandler, {});
    if (handler)
        handler();
}

void CServerClient::dispatchFirstPoll() {
    if (m_firstPollDone)
        return;

    m_firstPollDone = true;

    // what's left depends on our reply
    if (m_handshakeDeadline != HYPRWIRE_NO_DEADLINE)
        m_handshakeDeadline = std::chrono::steady_clock::now() + HYPRWIRE_PEER_TIMEOUT;

    if (!m_server) {
        TRACE(Debug::log(TRACE, "[{}] dispatchFirstPoll: no server?", m_fd.get()));
        return;
    }

    if (m_server->m_newClientHandler)
        m_server->m_newClientHandler(m_self.lock());

    if (m_error)
        return;

    setupExposedProtocols();
}

void CServerClient::readPeerCredentials() {
#if defined(__FreeBSD__)
    struct xucred cred = {};
#elif defined(__OpenBSD__)
    struct sockpeercred cred = {};
#else
    ucred cred = {};
#endif
    socklen_t len = sizeof(cred);

#if defined(__FreeBSD__)
    const auto RESULT = getsockopt(m_fd.get(), SOL_LOCAL, LOCAL_PEERCRED, &cred, &len);
#else
    const auto RESULT = getsockopt(m_fd.get(), SOL_SOCKET, SO_PEERCRED, &cred, &len);
#endif
    if (RESULT == -1 || len != sizeof(cred)) {
        TRACE(Debug::log(TRACE, "[{}] failed to get peer credentials", m_fd.get()));
        return;
    }

#if defined(__FreeBSD__)
    if (cred.cr_version != XUCRED_VERSION || cred.cr_ngroups < 1)
        return;

    m_peerCredentials = SPeerCredentials{.pid = cred.cr_pid, .uid = cred.cr_uid, .gid = cred.cr_groups[0]};
#else
    m_peerCredentials = SPeerCredentials{.pid = cred.pid, .uid = cred.uid, .gid = cred.gid};
#endif
}

void CServerClient::sendMessage(const IMessage& message) {
    TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -> {}", m_fd.get(), steadyMillis(), message.parseData()));

    if (message.m_data.size() > HYPRWIRE_MAX_MESSAGE_LENGTH) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: refusing to send a message of {} bytes, max is {}", m_fd.get(), steadyMillis(), message.m_data.size(), HYPRWIRE_MAX_MESSAGE_LENGTH);
        m_error = true;
        return;
    }

    if (!m_fd.isValid())
        return;

    if (!m_outgoing.push(message)) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: client is too far behind, disconnecting", m_fd.get(), steadyMillis());
        m_error = true;
    }

    flush();

    // whoever polls has to do the rest
    if (m_server && (m_error || m_wantsWrite))
        m_server->wakeup();
}

void CServerClient::flush() {
    if (!m_outgoing.flush(m_fd)) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: failed to send, disconnecting: {}", m_fd.get(), steadyMillis(), strerror(errno));
        m_error = true;
    }

    m_wantsWrite = !m_outgoing.empty();
    updateDeadline();
}

TDeadline CServerClient::deadline() const {
    return m_deadline;
}

bool CServerClient::expired() const {
    return std::chrono::steady_clock::now() >= deadline();
}

void CServerClient::updateDeadline() {
    m_deadline = std::min({m_handshakeDeadline, m_incoming.fdDeadline(), m_outgoing.fdDeadline()});
}

short CServerClient::pollEvents() const {
    return m_wantsWrite ? POLLIN | POLLOUT : POLLIN;
}

SP<CServerObject> CServerClient::createObject(const std::string& protocol, const std::string& object, uint32_t version, uint32_t seq) {
    if (m_error || !m_server)
        return nullptr;

    if (m_objects.size() >= HYPRWIRE_MAX_OBJECTS)
        collectDestroyedObjects();

    if (m_objects.size() >= HYPRWIRE_MAX_OBJECTS) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: client has too many objects", m_fd.get(), steadyMillis());
        sendMessage(CFatalErrorMessage(nullptr, sc<uint32_t>(-1), "Too many objects"));
        m_error = true;
        return nullptr;
    }

    auto obj = allocateObject(version);

    for (const auto& p : m_server->m_impls) {
        if (p->protocol()->specName() != protocol)
            continue;

        if (!std::ranges::contains(m_exposedProtocols, protocol)) {
            Debug::log(ERR, "[{} @ {:.3f}] Error: createObject on a non-exposed protocol", m_fd.get(), steadyMillis());
            sendMessage(CFatalErrorMessage(obj->m_id, static_cast<uint32_t>(-1), "Invalid protocol"));
            m_error = true;
            return nullptr;
        }

        for (const auto& s : p->protocol()->objects()) {
            if (s->objectName() != object && !object.empty())
                continue;

            obj->m_spec = s;
            break;
        }

        obj->m_protocolName = protocol;

        if (!obj->m_spec) {
            Debug::log(ERR, "[{} @ {:.3f}] Error: createObject has no spec", m_fd.get(), steadyMillis());
            sendMessage(CFatalErrorMessage(obj->m_id, static_cast<uint32_t>(-1), "Invalid protocol"));
            m_error = true;
            return nullptr;
        }

        if (p->protocol()->specVer() < version) {
            Debug::log(ERR, "[{} @ {:.3f}] Error: createObject for protocol {} object {} for version {}, but we have only {}", m_fd.get(), steadyMillis(), obj->m_protocolName,
                       object, version, p->protocol()->specVer());
            sendMessage(CFatalErrorMessage(obj->m_id, static_cast<uint32_t>(-1), std::format("Invalid protocol version ({} > {})", version, p->protocol()->specVer())));
            m_error = true;
            return nullptr;
        }

        break;
    }

    if (!obj->m_spec) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: createObject has no spec", m_fd.get(), steadyMillis());
        sendMessage(CFatalErrorMessage(obj->m_id, static_cast<uint32_t>(-1), "Invalid protocol"));
        m_error = true;
        return nullptr;
    }

    auto ret = CNewObjectMessage(seq, obj->m_id);
    sendMessage(ret);

    onBind(obj);

    return obj;
}

SP<CServerObject> CServerClient::allocateObject(uint32_t version) {
    // ids wrap around eventually
    while (m_maxId == 0 || m_objects.contains(m_maxId)) {
        ++m_maxId;
    }

    auto obj       = makeShared<CServerObject>(m_self.lock());
    obj->m_id      = m_maxId++;
    obj->m_self    = obj;
    obj->m_version = version;
    m_objects.emplace(obj->m_id, obj);
    return obj;
}

SP<CServerObject> CServerClient::createServerObject(const std::string& protocol, const std::string& object, uint32_t version) {
    if (m_error || !m_server)
        return nullptr;

    if (m_objects.size() >= HYPRWIRE_MAX_OBJECTS)
        collectDestroyedObjects();

    // it's not the client's fault, so it's not an error for it
    if (m_objects.size() >= HYPRWIRE_MAX_OBJECTS) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: can't create a {}, the client has too many objects", m_fd.get(), steadyMillis(), object);
        return nullptr;
    }

    SP<IProtocolObjectSpec> spec;
    for (const auto& p : m_server->m_impls) {
        if (p->protocol()->specName() != protocol)
            continue;

        for (const auto& s : p->protocol()->objects()) {
            if (s->objectName() == object)
                spec = s;
        }
    }

    if (!spec) {
        Debug::log(ERR, "[{} @ {:.3f}] Error: can't create a {}, protocol {} has no such object", m_fd.get(), steadyMillis(), object, protocol);
        return nullptr;
    }

    auto obj            = allocateObject(version);
    obj->m_spec         = spec;
    obj->m_protocolName = protocol;
    return obj;
}

SP<IObject> CServerClient::objectForId(uint32_t id) {
    const auto IT = m_objects.find(id);
    return IT == m_objects.end() || IT->second->m_destroyed ? nullptr : IT->second;
}

void CServerClient::destroyObject(uint32_t id, bool acknowledge) {
    // destroyed last, as that might run user code that modifies m_objects
    const auto OBJECT = m_objects.extract(id);

    if (acknowledge && !OBJECT.empty() && m_version >= HYPRWIRE_PROTOCOL_VER_DESTROY_ACK)
        sendMessage(CObjectDestroyedMessage(id));
}

// the ones we destroyed were only kept for calls that were still in flight
void CServerClient::collectDestroyedObjects() {
    // destroyed last, as that might run user code that modifies m_objects
    std::vector<SP<CServerObject>> destroyed;

    std::erase_if(m_objects, [&destroyed](const auto& item) {
        if (!item.second->m_destroyed)
            return false;

        destroyed.emplace_back(item.second);
        return true;
    });
}

void CServerClient::onBind(SP<CServerObject> obj) {
    for (const auto& p : m_server->m_impls) {
        if (p->protocol()->specName() != obj->m_protocolName)
            continue;

        for (const auto& on : p->implementation()) {
            if (on->objectName != obj->m_spec->objectName())
                continue;

            if (on->onBind)
                on->onBind(obj);
            break;
        }

        break;
    }
}

void CServerClient::onGeneric(CGenericProtocolMessage& msg) {
    const auto IT = m_objects.find(msg.m_object);

    if (IT == m_objects.end()) {
        const auto error = std::format("generic message references unknown object {}", msg.m_object);
        Debug::log(ERR, "[{} @ {:.3f}] -> {}", m_fd.get(), steadyMillis(), error);
        sendMessage(CFatalErrorMessage(msg.m_object, static_cast<uint32_t>(-1), error));
        m_error = true;
        return;
    }

    // it might destroy itself
    const auto OBJECT = IT->second;
    OBJECT->called(msg.m_method, msg.m_dataSpan, std::move(msg.m_fds));
}

int CServerClient::getPID() {
    return m_peerCredentials ? m_peerCredentials->pid : -1;
}

std::optional<SPeerCredentials> CServerClient::getPeerCredentials() const {
    return m_peerCredentials;
}

CFileDescriptor CServerClient::openPeerPidFD() const {
    int fd = -1;

#if defined(SO_PEERPIDFD)
    socklen_t len = sizeof(fd);

    if (getsockopt(m_fd.get(), SOL_SOCKET, SO_PEERPIDFD, &fd, &len) == -1) {
        TRACE(Debug::log(TRACE, "[{}] failed to get a peer pidfd: {}", m_fd.get(), strerror(errno)));
        return {};
    }
#endif

    return CFileDescriptor{fd};
}

void CServerClient::setProtocolFilter(std::function<bool(std::string_view)>&& fn) {
    m_protocolFilter = std::move(fn);

    // too late to hide these, but they can't be bound anymore
    if (m_protocolFilter)
        std::erase_if(m_exposedProtocols, [this](const auto& name) { return !m_protocolFilter(name); });
}

void CServerClient::setDisconnectHandler(std::function<void()>&& fn) {
    if (m_disconnected) {
        if (fn)
            fn();
        return;
    }

    m_disconnectHandler = std::move(fn);
}

void CServerClient::setupExposedProtocols() {
    for (const auto& i : m_server->m_impls) {
        const auto NAME = i->protocol()->specName();

        if (!m_protocolFilter) {
            Debug::log(TRACE, "[{} @ {:.3f}] Exposing {} (no filter set up)", m_fd.get(), steadyMillis(), NAME);
            m_exposedProtocols.emplace_back(NAME);
            continue;
        }

        if (!m_protocolFilter(NAME)) {
            Debug::log(TRACE, "[{} @ {:.3f}] Not exposing {} (filter failed)", m_fd.get(), steadyMillis(), NAME);
            continue;
        }

        Debug::log(TRACE, "[{} @ {:.3f}] Exposing {} (filter passed)", m_fd.get(), steadyMillis(), NAME);
        m_exposedProtocols.emplace_back(NAME);
    }
}
