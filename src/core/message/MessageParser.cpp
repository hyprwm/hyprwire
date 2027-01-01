#include "MessageParser.hpp"
#include "MessageType.hpp"
#include "../server/ServerClient.hpp"
#include "../server/ServerSocket.hpp"
#include "../server/ServerObject.hpp"
#include "../client/ClientSocket.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/Defines.hpp"
#include "../../Macros.hpp"

#include "messages/HandshakeAck.hpp"
#include "messages/HandshakeBegin.hpp"
#include "messages/Hello.hpp"
#include "messages/HandshakeProtocols.hpp"
#include "messages/BindProtocol.hpp"
#include "messages/NewObject.hpp"
#include "messages/GenericProtocolMessage.hpp"
#include "messages/FatalProtocolError.hpp"
#include "messages/RoundtripDone.hpp"
#include "messages/RoundtripRequest.hpp"
#include "messages/ObjectDestroyed.hpp"

#include <hyprwire/core/implementation/ServerImpl.hpp>
#include <hyprwire/core/implementation/Spec.hpp>
#include <algorithm>

using namespace Hyprwire;

eMessageParsingResult CMessageParser::handleMessage(SSocketRawParsedMessage& data, SP<CServerClient> client) {
    return handleMessages(data, client);
}

eMessageParsingResult CMessageParser::handleMessage(SSocketRawParsedMessage& data, SP<CClientSocket> client) {
    return handleMessages(data, client);
}

template <typename T>
eMessageParsingResult CMessageParser::handleMessages(SSocketRawParsedMessage& data, const SP<T>& client) {
    client->m_incoming.append(std::move(data));

    while (!client->m_error) {
        // taken out of the buffer, as handling it might dispatch again
        SSocketRawParsedMessage message;

        const auto              RET = client->m_incoming.next(message);
        if (RET == MESSAGE_PARSED_INCOMPLETE)
            break;

        if (RET != MESSAGE_PARSED_OK) {
            Debug::log(ERR, "fd {} core protocol error: malformed message recvd", client->m_fd.get());
            client->m_error = true;
            return MESSAGE_PARSED_ERROR;
        }

        if (parseSingleMessage(message, client) != message.data.size())
            return MESSAGE_PARSED_ERROR;
    }

    if (client->m_incoming.hasStrayFds())
        return MESSAGE_PARSED_STRAY_FDS;

    TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -- handleMessage: Finished read", client->m_fd.get(), steadyMillis()));

    return MESSAGE_PARSED_OK;
}

size_t CMessageParser::parseSingleMessage(SSocketRawParsedMessage& raw, SP<CServerClient> client) {
    auto& data = raw.data;

    switch (sc<eMessageType>(data.at(0))) {
        case HW_MESSAGE_TYPE_SUP: {
            auto msg = CHelloMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "client at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_SUP)", client->m_fd.get());
                return 0;
            }
            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));
            client->dispatchFirstPoll();
            client->sendMessage(CHandshakeBeginMessage(std::vector<uint32_t>{HYPRWIRE_PROTOCOL_VER_MIN, HYPRWIRE_PROTOCOL_VER}));
            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_HANDSHAKE_BEGIN: {
            client->m_error = true;
            Debug::log(ERR, "client at fd {} core protocol error: invalid message recvd (HANDSHAKE_BEGIN)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_HANDSHAKE_ACK: {
            auto msg = CHandshakeAckMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "client at fd {} core protocol error: malformed message recvd (HW_MESSAGE_HANDSHAKE_ACK)", client->m_fd.get());
                return 0;
            }

            if (!client->m_firstPollDone || msg.m_version < HYPRWIRE_PROTOCOL_VER_MIN || msg.m_version > HYPRWIRE_PROTOCOL_VER) {
                client->m_error = true;
                Debug::log(ERR, "client at fd {} core protocol error: version negotiation failed", client->m_fd.get());
                return 0;
            }

            client->m_version           = msg.m_version;
            client->m_handshakeDeadline = HYPRWIRE_NO_DEADLINE;

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            std::vector<std::string> protocolNames;
            protocolNames.reserve(client->m_server->m_impls.size());
            for (const auto& impl : client->m_server->m_impls) {

                // skip filtered out protocols
                if (!std::ranges::contains(client->m_exposedProtocols, impl->protocol()->specName()))
                    continue;

                protocolNames.emplace_back(std::format("{}@{}", impl->protocol()->specName(), impl->protocol()->specVer()));
            }
            client->sendMessage(CHandshakeProtocolsMessage(protocolNames));

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_HANDSHAKE_PROTOCOLS: {
            client->m_error = true;
            Debug::log(ERR, "client at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_HANDSHAKE_PROTOCOLS)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_BIND_PROTOCOL: {
            auto msg = CBindProtocolMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "client at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_BIND_PROTOCOL)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->createObject(msg.m_protocol, "", msg.m_version, msg.m_seq);

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_NEW_OBJECT: {
            client->m_error = true;
            Debug::log(ERR, "client at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_NEW_OBJECT)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE: {
            auto msg = CGenericProtocolMessage(data, raw.fds, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->onGeneric(msg);

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_FATAL_PROTOCOL_ERROR: {
            client->m_error = true;
            Debug::log(ERR, "client at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_FATAL_PROTOCOL_ERROR)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_ROUNDTRIP_REQUEST: {
            auto msg = CRoundtripRequestMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "client at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_ROUNDTRIP_REQUEST)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->m_scheduledRoundtripSeq = msg.m_seq;

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_ROUNDTRIP_DONE: {
            client->m_error = true;
            Debug::log(ERR, "client at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_ROUNDTRIP_DONE)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_OBJECT_DESTROYED: {
            client->m_error = true;
            Debug::log(ERR, "client at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_OBJECT_DESTROYED)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_INVALID: break;
    }

    Debug::log(ERR, "client at fd {} core protocol error: malformed message recvd (invalid type code)", client->m_fd.get());
    client->m_error = true;

    return 0;
}

size_t CMessageParser::parseSingleMessage(SSocketRawParsedMessage& raw, SP<CClientSocket> client) {
    auto& data = raw.data;

    switch (sc<eMessageType>(data.at(0))) {
        case HW_MESSAGE_TYPE_SUP: {
            client->m_error = true;
            Debug::log(ERR, "server at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_SUP)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_HANDSHAKE_BEGIN: {
            auto msg = CHandshakeBeginMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_HANDSHAKE_BEGIN)", client->m_fd.get());
                return 0;
            }

            // pick the newest version we both support
            uint32_t version = 0;
            for (const auto& v : msg.m_versionsSupported) {
                if (v >= HYPRWIRE_PROTOCOL_VER_MIN && v <= HYPRWIRE_PROTOCOL_VER)
                    version = std::max(version, v);
            }

            if (!version) {
                Debug::log(ERR, "server at fd {} core protocol error: version negotiation failed", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->m_version = version;
            client->sendMessage(CHandshakeAckMessage(version));

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_HANDSHAKE_ACK: {
            client->m_error = true;
            Debug::log(ERR, "server at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_HANDSHAKE_ACK)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_HANDSHAKE_PROTOCOLS: {
            auto msg = CHandshakeProtocolsMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_HANDSHAKE_PROTOCOLS)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->serverSpecs(msg.m_protocols);

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_BIND_PROTOCOL: {
            client->m_error = true;
            Debug::log(ERR, "server at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_BIND_PROTOCOL)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_NEW_OBJECT: {
            auto msg = CNewObjectMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_NEW_OBJECT)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->onSeq(msg.m_seq, msg.m_id);

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE: {
            auto msg = CGenericProtocolMessage(data, raw.fds, 0);

            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE)", client->m_fd.get());
                return 0;
            }

            client->onGeneric(msg);

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_FATAL_PROTOCOL_ERROR: {
            auto msg = CFatalErrorMessage(data, 0);
            if (!msg.m_len) {
                client->m_error = true;
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_FATAL_PROTOCOL_ERROR)", client->m_fd.get());
                return 0;
            }

            Debug::log(ERR, "fatal protocol error: object {} error {}: {}", msg.m_objectId, msg.m_errorId, msg.m_errorMsg);
            client->m_error = true;
            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_ROUNDTRIP_REQUEST: {
            client->m_error = true;
            Debug::log(ERR, "server at fd {} core protocol error: invalid message recvd (HW_MESSAGE_TYPE_ROUNDTRIP_REQUEST)", client->m_fd.get());
            return 0;
        }
        case HW_MESSAGE_TYPE_ROUNDTRIP_DONE: {
            auto msg = CRoundtripDoneMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_ROUNDTRIP_DONE)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->m_lastAckdRoundtripSeq = msg.m_seq;

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_OBJECT_DESTROYED: {
            auto msg = CObjectDestroyedMessage(data, 0);
            if (!msg.m_len) {
                Debug::log(ERR, "server at fd {} core protocol error: malformed message recvd (HW_MESSAGE_TYPE_OBJECT_DESTROYED)", client->m_fd.get());
                return 0;
            }

            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] <- {}", client->m_fd.get(), steadyMillis(), msg.parseData()));

            client->onObjectDestroyed(msg.m_id);

            return msg.m_len;
        }
        case HW_MESSAGE_TYPE_INVALID: break;
    }

    Debug::log(ERR, "server at fd {} core protocol error: invalid message recvd (invalid type code)", client->m_fd.get());

    return 0;
}

std::pair<size_t, size_t> CMessageParser::parseVarInt(const std::vector<uint8_t>& data, size_t offset) {
    if (offset >= data.size())
        return {0, 0};
    return parseVarInt(std::span<const uint8_t>{&data[offset], data.size() - offset});
}

std::pair<size_t, size_t> CMessageParser::parseVarInt(const std::span<const uint8_t>& data) {
    // encodeVarInt emits at most four bytes
    const auto LEN     = std::min(data.size(), size_t{4});
    size_t     rolling = 0;
    size_t     i       = 0;

    while (i < LEN) {
        rolling |= sc<size_t>(data[i] & 0x7F) << (i * 7);
        if (!(data[i++] & 0x80))
            break;
    }

    return {rolling, i};
}

std::vector<uint8_t> CMessageParser::encodeVarInt(size_t num) {
    std::vector<uint8_t> data;
    data.resize(4);
    data[0] = (uint8_t)((num << 25) >> 25) | 0x80;
    data[1] = (uint8_t)((num << 18) >> 25) | 0x80;
    data[2] = (uint8_t)((num << 11) >> 25) | 0x80;
    data[3] = (uint8_t)((num << 4) >> 25) | 0x80;
    while (data.back() == 0x80 && data.size() > 1) {
        data.pop_back();
    }

    data.back() &= ~0x80;

    return data;
}
