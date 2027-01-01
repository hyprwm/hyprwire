#include "GenericProtocolMessage.hpp"
#include "../MessageType.hpp"
#include "../MessageParser.hpp"
#include "../../../helpers/Defines.hpp"
#include "../../../helpers/Env.hpp"
#include "../../../helpers/Log.hpp"

#include <cstring>
#include <iterator>
#include <stdexcept>
#include <hyprwire/core/types/MessageMagic.hpp>

using namespace Hyprwire;
using namespace Hyprutils::OS;

CGenericProtocolMessage::CGenericProtocolMessage(const std::vector<uint8_t>& data, std::vector<CFileDescriptor>& fds, size_t offset) {
    m_type = HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE;

    try {
        if (data.at(offset + 0) != HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE)
            return;

        if (data.at(offset + 1) != HW_MESSAGE_MAGIC_TYPE_OBJECT)
            return;

        m_object = readUint(data, offset + 2);

        if (data.at(offset + 6) != HW_MESSAGE_MAGIC_TYPE_UINT)
            return;

        m_method = readUint(data, offset + 7);

        size_t i       = 11;
        size_t fdCount = 0;
        while (data.at(offset + i) != HW_MESSAGE_MAGIC_END) {
            switch (sc<eMessageMagic>(data.at(offset + i))) {
                case HW_MESSAGE_MAGIC_TYPE_UINT:
                case HW_MESSAGE_MAGIC_TYPE_F32:
                case HW_MESSAGE_MAGIC_TYPE_INT:
                case HW_MESSAGE_MAGIC_TYPE_OBJECT:
                case HW_MESSAGE_MAGIC_TYPE_NEW_ID:
                case HW_MESSAGE_MAGIC_TYPE_SEQ: i += 5; break;
                case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                    auto [a, b] = g_messageParser->parseVarInt(data, offset + i + 1);
                    i += a + b + 1;
                    break;
                }
                case HW_MESSAGE_MAGIC_TYPE_ARRAY: {
                    const auto arrType    = sc<eMessageMagic>(data.at(offset + i + 1));
                    auto [arrLen, lenLen] = g_messageParser->parseVarInt(data, offset + i + 2);
                    size_t arrMessageLen  = 2 + lenLen;

                    if (arrLen > HYPRWIRE_MAX_ARRAY_LENGTH) {
                        Debug::log(TRACE, "GenericProtocolMessage: failed demarshaling array message, array max size is {}.", HYPRWIRE_MAX_ARRAY_LENGTH);
                        return;
                    }

                    switch (arrType) {
                        case HW_MESSAGE_MAGIC_TYPE_UINT:
                        case HW_MESSAGE_MAGIC_TYPE_F32:
                        case HW_MESSAGE_MAGIC_TYPE_INT:
                        case HW_MESSAGE_MAGIC_TYPE_OBJECT:
                        case HW_MESSAGE_MAGIC_TYPE_SEQ: {
                            arrMessageLen += 4 * arrLen;
                            break;
                        }
                        case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                            for (size_t j = 0; j < arrLen; ++j) {
                                auto [strLen, strlenLen] = g_messageParser->parseVarInt(data, offset + i + arrMessageLen);
                                if (!strlenLen)
                                    return;

                                arrMessageLen += strLen + strlenLen;
                            }
                            break;
                        }
                        case HW_MESSAGE_MAGIC_TYPE_FD: {
                            fdCount += arrLen;
                            break;
                        }
                        default: {
                            Debug::log(TRACE, "GenericProtocolMessage: failed demarshaling array message");
                            return;
                        }
                    }

                    i += arrMessageLen;
                    break;
                }
                case HW_MESSAGE_MAGIC_TYPE_FD: {
                    fdCount += 1;
                    i += 1;
                    break;
                }
                default: {
                    Debug::log(TRACE, "GenericProtocolMessage: failed demarshaling array message");
                    return;
                }
            }
        }

        if (fdCount > fds.size()) {
            Debug::log(TRACE, "GenericProtocolMessage: message needs {} fds, but only {} are queued", fdCount, fds.size());
            return;
        }

        const auto FDS_END = fds.begin() + fdCount;
        m_fds.assign(std::make_move_iterator(fds.begin()), std::make_move_iterator(FDS_END));
        fds.erase(fds.begin(), FDS_END);

        m_len = i + 1;

        m_dataSpan = std::span<const uint8_t>{data.begin() + 11 + offset, m_len - 11};

        if (Env::isTrace())
            m_data = std::vector<uint8_t>{data.begin() + offset, data.begin() + offset + m_len - 1};

    } catch (std::out_of_range& e) { m_len = 0; }
}

CGenericProtocolMessage::CGenericProtocolMessage(std::vector<uint8_t>&& data, std::vector<CFileDescriptor>&& fds) : m_fds(std::move(fds)) {
    m_data = std::move(data);
    m_type = HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE;
}

const std::vector<CFileDescriptor>& CGenericProtocolMessage::fds() const {
    return m_fds;
}

void CGenericProtocolMessage::resolve(const SObjectDependency& dependency, uint32_t id) {
    if (dependency.offset + sizeof(uint32_t) > m_data.size())
        return;

    std::memcpy(m_data.data() + dependency.offset, &id, sizeof(uint32_t));

    if (dependency.offset == OBJECT_ID_OFFSET)
        m_object = id;
}
