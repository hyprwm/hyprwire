#pragma once

#include <cstdint>
#include <deque>
#include <vector>

#include <hyprutils/os/FileDescriptor.hpp>

#include "../../helpers/Defines.hpp"

namespace Hyprwire {
    class IMessage;

    // What a peer hasn't taken from us yet
    class COutgoingQueue {
      public:
        // returns false if the peer is too far behind
        bool push(const IMessage& message);

        // sends what the peer takes without waiting. Returns false on failure
        bool flush(const Hyprutils::OS::CFileDescriptor& fd);

        bool empty() const;

        // for taking the next fds we hold
        TDeadline fdDeadline() const;

      private:
        struct SChunk {
            std::vector<uint8_t>                        data;
            std::vector<Hyprutils::OS::CFileDescriptor> fds; // sent along with the first byte
            size_t                                      sent = 0;
        };

        std::deque<SChunk> m_chunks;
        size_t             m_bytes = 0, m_fds = 0;
        TDeadline          m_fdDeadline = HYPRWIRE_NO_DEADLINE;
    };
};
