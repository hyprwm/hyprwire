#pragma once

#include <vector>
#include <cstdint>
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
};
