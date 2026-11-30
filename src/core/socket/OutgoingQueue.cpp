#include "OutgoingQueue.hpp"
#include "SocketHelpers.hpp"
#include "../message/messages/IMessage.hpp"
#include "../../helpers/Memory.hpp"

#include <algorithm>
#include <cerrno>

using namespace Hyprwire;
using namespace Hyprutils::OS;

// sent data is only freed along with its chunk
constexpr size_t MAX_SHARED_CHUNK_SIZE = 64 * 1024;

bool             COutgoingQueue::push(const IMessage& message) {
    const auto& FDS = message.fds();

    if (m_bytes + message.m_data.size() > HYPRWIRE_MAX_QUEUED_LENGTH || m_fds + FDS.size() > HYPRWIRE_MAX_FDS_PER_MESSAGE)
        return false;

    if (m_chunks.empty() || !FDS.empty() || m_chunks.back().data.size() >= MAX_SHARED_CHUNK_SIZE)
        m_chunks.emplace_back();

    auto& chunk = m_chunks.back();
    chunk.data.append_range(message.m_data);

    for (const auto& fd : FDS) {
        chunk.fds.emplace_back(fd.duplicate());
    }

    m_bytes += message.m_data.size();
    m_fds += FDS.size();

    if (m_fds && m_fdDeadline == HYPRWIRE_NO_DEADLINE)
        m_fdDeadline = std::chrono::steady_clock::now() + HYPRWIRE_PEER_TIMEOUT;

    return std::ranges::all_of(chunk.fds, &CFileDescriptor::isValid);
}

bool COutgoingQueue::flush(const CFileDescriptor& fd) {
    while (!m_chunks.empty()) {
        auto&      chunk = m_chunks.front();
        const auto SENT  = sendToFd(fd, std::span{chunk.data}.subspan(chunk.sent), chunk.fds);

        if (SENT < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return true;

        // nobody will take the rest, but there might still be something to receive
        if (SENT < 0 && (errno == EPIPE || errno == ECONNRESET)) {
            *this = {};
            return true;
        }

        if (SENT < 0)
            return false;

        if (!chunk.fds.empty()) {
            m_fds -= chunk.fds.size();
            chunk.fds.clear();
            m_fdDeadline = m_fds ? std::chrono::steady_clock::now() + HYPRWIRE_PEER_TIMEOUT : HYPRWIRE_NO_DEADLINE;
        }

        m_bytes -= SENT;
        chunk.sent += SENT;

        if (chunk.sent == chunk.data.size())
            m_chunks.pop_front();
    }

    return true;
}

TDeadline COutgoingQueue::fdDeadline() const {
    return m_fdDeadline;
}

bool COutgoingQueue::empty() const {
    return m_chunks.empty();
}
