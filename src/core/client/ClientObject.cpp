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

SP<IObject> CClientObject::self() {
    return m_self.lock();
}

SP<IClientSocket> CClientObject::clientSock() {
    if (!m_client)
        return nullptr;
    return m_client.lock();
}
