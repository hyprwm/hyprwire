#include "ClientObject.hpp"
#include "ClientSocket.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/FFI.hpp"
#include "../../Macros.hpp"
#include "../message/MessageType.hpp"
#include "../message/MessageParser.hpp"
#include "../message/messages/GenericProtocolMessage.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <ffi.h>

using namespace Hyprwire;

CClientObject::CClientObject(SP<CClientSocket> client) : m_client(client) {
    ;
}

CClientObject::~CClientObject() {
    if (!m_destroyed && m_id != 0 && m_client && m_client->m_fd.isValid()) {
        if (const auto DESTRUCTOR = autoDestructor(); DESTRUCTOR) {
            TRACE(Debug::log(TRACE, "auto-calling protocol destructor {} for object {}", *DESTRUCTOR, m_id));
            call(*DESTRUCTOR);
        }
    }

    TRACE(Debug::log(TRACE, "destroying object {}", m_id));
}

std::optional<uint32_t> CClientObject::autoDestructor() {
    if (!m_spec)
        return std::nullopt;

    for (const auto& method : methodsOut()) {
        if (!method.isDestructor || method.since > m_version)
            continue;

        if (!method.returnsType.empty() || !method.params.empty()) {
            TRACE(Debug::log(TRACE, "can't auto-call destructor {} for object {}: it has a returns type or params", method.idx, m_id));
            return std::nullopt;
        }

        return method.idx;
    }

    return std::nullopt;
}

const std::vector<SMethod>& CClientObject::methodsOut() {
    return m_spec->c2s();
}

const std::vector<SMethod>& CClientObject::methodsIn() {
    return m_spec->s2c();
}

void CClientObject::errd() {
    if (m_client)
        m_client->m_error = true;
}

void CClientObject::sendMessage(const IMessage& msg) {
    if (m_client)
        m_client->sendMessage(msg);
}

SP<IServerClient> CClientObject::client() {
    return nullptr;
}

bool CClientObject::server() {
    return false;
}

SP<IWireObject> CClientObject::objectById(uint32_t id) {
    if (!m_client || !id)
        return nullptr;

    // unconfirmed objects have no id yet
    const auto IT = std::ranges::find_if(m_client->m_objects, [id](const auto& obj) { return obj && obj->m_id == id; });
    return IT == m_client->m_objects.end() ? nullptr : *IT;
}

bool CClientObject::onConnection(IWireObject* object) {
    // it might not have an id yet
    return object && m_client && std::ranges::any_of(m_client->m_objects, [object](const auto& obj) { return obj.get() == object; });
}

void CClientObject::sendCall(CGenericProtocolMessage&& msg) {
    if (!m_client)
        return;

    // it has to wait for objects, and later calls must not overtake it
    if (!msg.m_dependencies.empty() || !m_client->m_pendingOutgoing.empty()) {
        TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -- call: waiting on {} object(s)", m_client->m_fd.get(), steadyMillis(), msg.m_dependencies.size()));
        m_client->m_pendingOutgoing.emplace_back(std::move(msg));
        return;
    }

    m_client->sendMessage(msg);
}

SP<IWireObject> CClientObject::adoptReturnedObject(const std::string& object, uint32_t id) {
    if (!m_client)
        return nullptr;

    // it has no seq, as we never asked for it
    auto adopted = m_client->makeObject(m_protocolName, object, m_version, 0);
    if (adopted)
        adopted->m_id = id;

    return adopted;
}

SP<IObject> CClientObject::self() {
    return m_self.lock();
}

SP<IClientSocket> CClientObject::clientSock() {
    if (!m_client)
        return nullptr;
    return m_client.lock();
}
