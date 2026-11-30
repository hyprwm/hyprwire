#pragma once

#include "MessageParser.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace Hyprwire {
    /*
        Finds the end of a message that might not have fully arrived yet.
        Picks up where it stopped, so a slow peer doesn't make us look at the same bytes over and over.
    */
    class CMessageFramer {
      public:
        // data has to start at the message, and only ever get longer. MESSAGE_PARSED_OK once the entire message is in it.
        eMessageParsingResult advance(const std::span<const uint8_t>& data);

        // of the message, once it's complete
        size_t length() const;
        size_t fds() const;

      private:
        eMessageParsingResult skipArgument(const std::span<const uint8_t>& data);
        eMessageParsingResult skipArray(const std::span<const uint8_t>& data);
        eMessageParsingResult skipString(const std::span<const uint8_t>& data, size_t headerLength);

        size_t                m_needle      = 0;
        size_t                m_fds         = 0;
        size_t                m_stringsLeft = 0; // in the array we are in
    };
};
