#include "ObjectDestroyed.hpp"
#include "../MessageType.hpp"
#include "../../../helpers/Env.hpp"

#include <cstring>
#include <stdexcept>
#include <hyprwire/core/types/MessageMagic.hpp>

using namespace Hyprwire;

CObjectDestroyedMessage::CObjectDestroyedMessage(const std::vector<uint8_t>& data, size_t offset) {
    m_type = HW_MESSAGE_TYPE_OBJECT_DESTROYED;

    try {
        if (data.at(offset + 0) != HW_MESSAGE_TYPE_OBJECT_DESTROYED)
            return;

        if (data.at(offset + 1) != HW_MESSAGE_MAGIC_TYPE_UINT)
            return;

        m_id = readUint(data, offset + 2);

        if (!m_id || data.at(offset + 6) != HW_MESSAGE_MAGIC_END)
            return;

        m_len = 7;

        if (Env::isTrace())
            m_data = std::vector<uint8_t>{data.begin() + offset, data.begin() + offset + m_len - 1};

    } catch (std::out_of_range& e) { m_len = 0; }
}

CObjectDestroyedMessage::CObjectDestroyedMessage(uint32_t id) : m_id(id) {
    m_type = HW_MESSAGE_TYPE_OBJECT_DESTROYED;

    m_data = {HW_MESSAGE_TYPE_OBJECT_DESTROYED, HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_END};

    std::memcpy(&m_data[2], &id, sizeof(id));
}
