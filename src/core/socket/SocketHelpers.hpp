#pragma once

#include <vector>
#include <cstdint>
#include <span>
#include <sys/types.h>
#include <hyprutils/os/FileDescriptor.hpp>

namespace Hyprwire {
    struct SSocketRawParsedMessage {
        std::vector<uint8_t>                        data;
        std::vector<Hyprutils::OS::CFileDescriptor> fds;
        bool                                        bad    = false;
        bool                                        closed = false;
    };

    // receives what is there, up to a limit, without waiting for more
    SSocketRawParsedMessage parseFromFd(const Hyprutils::OS::CFileDescriptor& fd);

    // sends what fits without waiting. Returns how much that was, or -1 with errno set
    ssize_t sendToFd(const Hyprutils::OS::CFileDescriptor& fd, const std::span<const uint8_t>& data, const std::span<const Hyprutils::OS::CFileDescriptor>& fds);
};
