#pragma once

#include "MessageFramer.hpp"
#include "../socket/SocketHelpers.hpp"
#include "../../helpers/Defines.hpp"

#include <hyprutils/os/FileDescriptor.hpp>

#include <cstdint>
#include <vector>

namespace Hyprwire {
    // What a peer has sent, but we haven't handled yet
    class CMessageBuffer {
      public:
        void append(SSocketRawParsedMessage&& data);

        // takes the next message out. MESSAGE_PARSED_INCOMPLETE if there are none that have fully arrived
        eMessageParsingResult next(SSocketRawParsedMessage& message);

        // whether there are fds that no message will use
        bool hasStrayFds() const;

        // for the message that the fds we hold belong to
        TDeadline fdDeadline() const;

      private:
        std::vector<uint8_t>                        m_data;
        std::vector<Hyprutils::OS::CFileDescriptor> m_fds;
        size_t                                      m_consumed = 0;
        CMessageFramer                              m_framer;
        TDeadline                                   m_fdDeadline = HYPRWIRE_NO_DEADLINE;
    };
};
