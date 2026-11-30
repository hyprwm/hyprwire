#include "ServerClient.hpp"
#include "ServerObject.hpp"
#include "ServerSocket.hpp"
#include "../message/messages/IMessage.hpp"
#include "../message/messages/NewObject.hpp"
#include "../message/messages/GenericProtocolMessage.hpp"
#include "../message/messages/FatalProtocolError.hpp"
#include "../../helpers/Defines.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/Syscalls.hpp"
#include "../../Macros.hpp"

#include <hyprwire/core/implementation/ServerImpl.hpp>
#include <hyprwire/core/implementation/Spec.hpp>

#include <sys/socket.h>
#include <sys/types.h>

#include <algorithm>
#include <utility>

#if defined(__FreeBSD__)
#include <sys/ucred.h>
#include <sys/un.h>
#endif

using namespace Hyprwire;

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

    for (const auto& o : objects) {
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

    // NOLINTNEXTLINE
    msghdr      msg = {0}; // NOLINTNEXTLINE
    iovec       io  = {0};

    const auto& FDS = message.fds();

    // fucking evil!
    io.iov_base    = cc<void*>(rc<const void*>(message.m_data.data()));
    io.iov_len     = message.m_data.size();
    msg.msg_iov    = &io;
    msg.msg_iovlen = 1;

    std::vector<uint8_t> controlBuf;

    if (!FDS.empty()) {
        controlBuf.resize(CMSG_SPACE(sizeof(int) * FDS.size()));

        msg.msg_control    = controlBuf.data();
        msg.msg_controllen = controlBuf.size();

        cmsghdr* cmsg    = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type  = SCM_RIGHTS;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(int) * FDS.size());

        int* data = rc<int*>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < FDS.size(); ++i) {
            data[i] = FDS.at(i).get();
        }
    }

    while (m_fd.isValid()) {
        int ret = Syscalls::sendmsg(m_fd.get(), &msg, MSG_NOSIGNAL);
        if (ret < 0 && (errno == EWOULDBLOCK || errno == EAGAIN)) {
            pollfd pfd = {
                .fd     = m_fd.get(),
                .events = POLLOUT | POLLWRBAND,
            };
            Syscalls::poll(&pfd, 1, -1);
        } else
            break;
    }
}

SP<CServerObject> CServerClient::createObject(const std::string& protocol, const std::string& object, uint32_t version, uint32_t seq) {
    if (m_error || !m_server)
        return nullptr;

    auto obj       = makeShared<CServerObject>(m_self.lock());
    obj->m_id      = m_maxId++;
    obj->m_self    = obj;
    obj->m_version = version;
    m_objects.emplace_back(obj);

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

void CServerClient::destroyObject(uint32_t id) {
    std::erase_if(m_objects, [id](const auto& obj) { return obj && obj->m_id == id; });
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
    SP<CServerObject> object;

    for (const auto& o : m_objects) {
        if (o && o->m_id == msg.m_object) {
            object = o;
            break;
        }
    }

    if (!object) {
        const auto error = std::format("generic message references unknown object {}", msg.m_object);
        Debug::log(ERR, "[{} @ {:.3f}] -> {}", m_fd.get(), steadyMillis(), error);
        sendMessage(CFatalErrorMessage(msg.m_object, static_cast<uint32_t>(-1), error));
        m_error = true;
        return;
    }

    object->called(msg.m_method, msg.m_dataSpan, std::move(msg.m_fds));
}

int CServerClient::getPID() {
    return m_peerCredentials ? m_peerCredentials->pid : -1;
}

std::optional<SPeerCredentials> CServerClient::getPeerCredentials() const {
    return m_peerCredentials;
}

void CServerClient::setProtocolFilter(std::function<bool(std::string_view)>&& fn) {
    m_protocolFilter = std::move(fn);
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
