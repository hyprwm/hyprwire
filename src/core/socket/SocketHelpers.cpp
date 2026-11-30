#include "SocketHelpers.hpp"

#include "../../helpers/Defines.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/Memory.hpp"
#include "../../helpers/Syscalls.hpp"
#include "../../Macros.hpp"

#include <unistd.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <span>

using namespace Hyprwire;
using namespace Hyprutils::OS;

// returns false if the control message is not one of ours
static bool takeFds(msghdr& msg, std::vector<CFileDescriptor>& fds) {
    const auto* cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg)
        return true;

    if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
        Debug::log(ERR, "protocol error: invalid control message on wire of type {}", cmsg->cmsg_type);
        return false;
    }

    const auto*  DATA  = rc<const int*>(CMSG_DATA(cmsg));
    const size_t COUNT = (cmsg->cmsg_len - CMSG_LEN(0)) / sizeof(int);

    for (size_t i = 0; i < COUNT; ++i) {
        fds.emplace_back(DATA[i]);
    }

    TRACE(Debug::log(TRACE, "parseFromFd: got {} fds on the control wire", COUNT));

    // some of them got lost, e.g. because we have too many open
    if (msg.msg_flags & MSG_CTRUNC) {
        Debug::log(ERR, "failed to receive all fds of a message");
        return false;
    }

    return true;
}

SSocketRawParsedMessage Hyprwire::parseFromFd(const CFileDescriptor& fd) {
    constexpr size_t                 BUFFER_SIZE = 8192;
    constexpr size_t                 MAX_READS   = 8;

    SSocketRawParsedMessage          message;
    std::array<uint8_t, BUFFER_SIZE> buffer = {};

    for (size_t i = 0; i < MAX_READS; ++i) {
        alignas(cmsghdr) std::array<uint8_t, CMSG_SPACE(HYPRWIRE_MAX_FDS_PER_MESSAGE * sizeof(int))> controlBuf = {};

        iovec                                                                                        io  = {.iov_base = buffer.data(), .iov_len = buffer.size()};
        msghdr                                                                                       msg = {};

        msg.msg_iov        = &io;
        msg.msg_iovlen     = 1;
        msg.msg_control    = controlBuf.data();
        msg.msg_controllen = controlBuf.size();

        const auto SIZE = Syscalls::recvmsg(fd.get(), &msg, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);

        if (SIZE < 0 && errno == EINTR)
            continue;

        if (SIZE < 0) {
            message.bad = errno != EAGAIN && errno != EWOULDBLOCK;
            break;
        }

        message.data.append_range(std::span{buffer}.first(SIZE));

        if (!takeFds(msg, message.fds)) {
            message.bad = true;
            break;
        }

        message.closed = SIZE == 0;

        if (sc<size_t>(SIZE) < BUFFER_SIZE)
            break;
    }

    return message;
}

ssize_t Hyprwire::sendToFd(const CFileDescriptor& fd, const std::span<const uint8_t>& data, const std::span<const CFileDescriptor>& fds) {
    // sendmsg doesn't write to it
    iovec  io  = {.iov_base = cc<uint8_t*>(data.data()), .iov_len = data.size()};
    msghdr msg = {};

    msg.msg_iov    = &io;
    msg.msg_iovlen = 1;

    std::vector<uint8_t> controlBuf;

    if (!fds.empty()) {
        controlBuf.resize(CMSG_SPACE(sizeof(int) * fds.size()));

        msg.msg_control    = controlBuf.data();
        msg.msg_controllen = controlBuf.size();

        cmsghdr* cmsg    = CMSG_FIRSTHDR(&msg);
        cmsg->cmsg_level = SOL_SOCKET;
        cmsg->cmsg_type  = SCM_RIGHTS;
        cmsg->cmsg_len   = CMSG_LEN(sizeof(int) * fds.size());

        int* numbers = rc<int*>(CMSG_DATA(cmsg));
        for (size_t i = 0; i < fds.size(); ++i) {
            numbers[i] = fds[i].get();
        }
    }

    ssize_t sent = -1;

    do {
        sent = Syscalls::sendmsg(fd.get(), &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
    } while (sent < 0 && errno == EINTR);

    return sent;
}
