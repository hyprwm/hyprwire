#include "MessageBuffer.hpp"
#include <iterator>
#include <utility>

using namespace Hyprwire;

void CMessageBuffer::append(SSocketRawParsedMessage&& data) {
    m_data.append_range(data.data);
    m_fds.insert(m_fds.end(), std::make_move_iterator(data.fds.begin()), std::make_move_iterator(data.fds.end()));
}

eMessageParsingResult CMessageBuffer::next(SSocketRawParsedMessage& message) {
    const auto PENDING = std::span<const uint8_t>{m_data}.subspan(m_consumed);
    const auto RET     = m_framer.advance(PENDING);

    if (RET == MESSAGE_PARSED_INCOMPLETE) {
        m_data.erase(m_data.begin(), m_data.begin() + std::exchange(m_consumed, 0));

        if (m_fds.empty())
            m_fdDeadline = HYPRWIRE_NO_DEADLINE;
        else if (m_fdDeadline == HYPRWIRE_NO_DEADLINE)
            m_fdDeadline = std::chrono::steady_clock::now() + HYPRWIRE_PEER_TIMEOUT;

        return RET;
    }

    if (RET != MESSAGE_PARSED_OK || m_framer.fds() > m_fds.size())
        return MESSAGE_PARSED_ERROR;

    const auto FRAME   = std::exchange(m_framer, {});
    const auto DATA    = PENDING.first(FRAME.length());
    const auto FDS_END = m_fds.begin() + FRAME.fds();

    message.data.assign(DATA.begin(), DATA.end());
    message.fds.assign(std::make_move_iterator(m_fds.begin()), std::make_move_iterator(FDS_END));

    m_fds.erase(m_fds.begin(), FDS_END);
    m_consumed += FRAME.length();
    m_fdDeadline = HYPRWIRE_NO_DEADLINE;

    return MESSAGE_PARSED_OK;
}

TDeadline CMessageBuffer::fdDeadline() const {
    return m_fdDeadline;
}

bool CMessageBuffer::hasStrayFds() const {
    // they arrive with the first byte of their message
    const bool PARTIAL = m_consumed < m_data.size();
    return m_fds.size() > (PARTIAL ? HYPRWIRE_MAX_FDS_PER_MESSAGE : 0);
}
