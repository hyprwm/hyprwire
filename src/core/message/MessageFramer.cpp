#include "MessageFramer.hpp"
#include "MessageType.hpp"
#include "../../helpers/Defines.hpp"

#include <hyprwire/core/types/MessageMagic.hpp>

using namespace Hyprwire;

static bool validType(uint8_t type) {
    switch (sc<eMessageType>(type)) {
        case HW_MESSAGE_TYPE_SUP:
        case HW_MESSAGE_TYPE_HANDSHAKE_BEGIN:
        case HW_MESSAGE_TYPE_HANDSHAKE_ACK:
        case HW_MESSAGE_TYPE_HANDSHAKE_PROTOCOLS:
        case HW_MESSAGE_TYPE_BIND_PROTOCOL:
        case HW_MESSAGE_TYPE_NEW_OBJECT:
        case HW_MESSAGE_TYPE_FATAL_PROTOCOL_ERROR:
        case HW_MESSAGE_TYPE_ROUNDTRIP_REQUEST:
        case HW_MESSAGE_TYPE_ROUNDTRIP_DONE:
        case HW_MESSAGE_TYPE_OBJECT_DESTROYED:
        case HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE: return true;
        case HW_MESSAGE_TYPE_INVALID: break;
    }

    return false;
}

struct SLength {
    eMessageParsingResult result = MESSAGE_PARSED_ERROR;
    size_t                value = 0, bytes = 0;
};

static SLength parseLength(const std::span<const uint8_t>& data) {
    const auto [VALUE, BYTES] = g_messageParser->parseVarInt(data);

    if (BYTES && !(data[BYTES - 1] & 0x80))
        return {.result = MESSAGE_PARSED_OK, .value = VALUE, .bytes = BYTES};

    // cut off, unless it's already as long as it can be
    return {.result = BYTES == data.size() && BYTES < 4 ? MESSAGE_PARSED_INCOMPLETE : MESSAGE_PARSED_ERROR};
}

size_t CMessageFramer::length() const {
    return m_needle;
}

size_t CMessageFramer::fds() const {
    return m_fds;
}

eMessageParsingResult CMessageFramer::advance(const std::span<const uint8_t>& data) {
    if (m_needle == 0 && !data.empty()) {
        if (!validType(data.front()))
            return MESSAGE_PARSED_ERROR;

        ++m_needle;
    }

    while (m_needle < data.size()) {
        if (m_needle >= HYPRWIRE_MAX_MESSAGE_LENGTH || m_fds > HYPRWIRE_MAX_FDS_PER_MESSAGE)
            return MESSAGE_PARSED_ERROR;

        const auto REST = data.subspan(m_needle);

        if (!m_stringsLeft && REST.front() == HW_MESSAGE_MAGIC_END) {
            ++m_needle;
            return MESSAGE_PARSED_OK;
        }

        const auto RET = m_stringsLeft ? skipString(REST, 0) : skipArgument(REST);
        if (RET != MESSAGE_PARSED_OK)
            return RET;
    }

    // don't wait for something that will be rejected anyways
    return m_needle >= HYPRWIRE_MAX_MESSAGE_LENGTH ? MESSAGE_PARSED_ERROR : MESSAGE_PARSED_INCOMPLETE;
}

eMessageParsingResult CMessageFramer::skipArgument(const std::span<const uint8_t>& data) {
    switch (sc<eMessageMagic>(data.front())) {
        case HW_MESSAGE_MAGIC_TYPE_UINT:
        case HW_MESSAGE_MAGIC_TYPE_INT:
        case HW_MESSAGE_MAGIC_TYPE_F32:
        case HW_MESSAGE_MAGIC_TYPE_SEQ:
        case HW_MESSAGE_MAGIC_TYPE_NEW_ID:
        case HW_MESSAGE_MAGIC_TYPE_OBJECT: m_needle += 1 + sizeof(uint32_t); return MESSAGE_PARSED_OK;
        case HW_MESSAGE_MAGIC_TYPE_FD:
            m_needle += 1;
            m_fds += 1;
            return MESSAGE_PARSED_OK;
        case HW_MESSAGE_MAGIC_TYPE_VARCHAR: return skipString(data, 1);
        case HW_MESSAGE_MAGIC_TYPE_ARRAY: return skipArray(data);
        default: return MESSAGE_PARSED_ERROR;
    }
}

eMessageParsingResult CMessageFramer::skipArray(const std::span<const uint8_t>& data) {
    constexpr size_t HEADER_LENGTH = 2;

    if (data.size() < HEADER_LENGTH)
        return MESSAGE_PARSED_INCOMPLETE;

    const auto COUNT = parseLength(data.subspan(HEADER_LENGTH));
    if (COUNT.result != MESSAGE_PARSED_OK)
        return COUNT.result;

    if (COUNT.value > HYPRWIRE_MAX_ARRAY_LENGTH)
        return MESSAGE_PARSED_ERROR;

    m_needle += HEADER_LENGTH + COUNT.bytes;

    switch (sc<eMessageMagic>(data[1])) {
        case HW_MESSAGE_MAGIC_TYPE_UINT:
        case HW_MESSAGE_MAGIC_TYPE_INT:
        case HW_MESSAGE_MAGIC_TYPE_F32:
        case HW_MESSAGE_MAGIC_TYPE_SEQ:
        case HW_MESSAGE_MAGIC_TYPE_OBJECT: m_needle += sizeof(uint32_t) * COUNT.value; return MESSAGE_PARSED_OK;
        case HW_MESSAGE_MAGIC_TYPE_FD: m_fds += COUNT.value; return MESSAGE_PARSED_OK;
        case HW_MESSAGE_MAGIC_TYPE_VARCHAR: m_stringsLeft = COUNT.value; return MESSAGE_PARSED_OK;
        default: return MESSAGE_PARSED_ERROR;
    }
}

eMessageParsingResult CMessageFramer::skipString(const std::span<const uint8_t>& data, size_t headerLength) {
    const auto LENGTH = parseLength(data.subspan(headerLength));
    if (LENGTH.result != MESSAGE_PARSED_OK)
        return LENGTH.result;

    m_needle += headerLength + LENGTH.bytes + LENGTH.value;

    if (m_stringsLeft)
        --m_stringsLeft;

    return MESSAGE_PARSED_OK;
}
