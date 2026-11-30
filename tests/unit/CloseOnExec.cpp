#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/client/ClientSocket.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerSocket.hpp"
#include "core/socket/SocketHelpers.hpp"

#include <array>
#include <filesystem>
#include <format>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

static bool closesOnExec(int fd) {
    const int FLAGS = fcntl(fd, F_GETFD);
    return FLAGS >= 0 && (FLAGS & FD_CLOEXEC);
}

TEST(CloseOnExec, ServerDescriptorsAreNotInherited) {
    const auto PATH = (std::filesystem::temp_directory_path() / std::format("hyprwire-tests-cloexec-{}.sock", getpid())).string();

    auto       server = reinterpretPointerCast<CServerSocket>(IServerSocket::open(PATH));
    ASSERT_NE(server, nullptr);
    ASSERT_GE(server->extractLoopFD(), 0);

    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(PATH));
    ASSERT_NE(client, nullptr);
    EXPECT_TRUE(closesOnExec(client->m_fd.get()));

    server->dispatchEvents(false);
    ASSERT_EQ(server->m_clients.size(), 1u);
    EXPECT_TRUE(closesOnExec(server->m_clients.front()->m_fd.get()));

    for (const auto* fd :
         std::array{&server->m_fd, &server->m_exportFd, &server->m_exportWriteFd, &server->m_exitFd, &server->m_exitWriteFd, &server->m_wakeupFd, &server->m_wakeupWriteFd}) {
        EXPECT_TRUE(closesOnExec(fd->get()));
    }
}

TEST(CloseOnExec, AdoptedDescriptorsAreNotInherited) {
    for (const int type : {sc<int>(SOCK_STREAM), SOCK_STREAM | SOCK_CLOEXEC}) {
        int fds[2] = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, type, 0, fds), 0);

        auto server = IServerSocket::open();
        ASSERT_NE(server->addClient(fds[0]), nullptr);
        EXPECT_TRUE(closesOnExec(fds[0]));

        auto client = IClientSocket::open(fds[1]);
        ASSERT_NE(client, nullptr);
        EXPECT_TRUE(closesOnExec(fds[1]));
    }
}

TEST(CloseOnExec, ReceivedDescriptorsAreNotInherited) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    CFileDescriptor                                               ours{fds[0]}, theirs{fds[1]};

    uint8_t                                                       byte    = 1;
    iovec                                                         io      = {.iov_base = &byte, .iov_len = 1};
    alignas(cmsghdr) std::array<uint8_t, CMSG_SPACE(sizeof(int))> control = {};
    msghdr                                                        msg     = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = control.data(), .msg_controllen = control.size()};

    auto*                                                         cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level                                                   = SOL_SOCKET;
    cmsg->cmsg_type                                                    = SCM_RIGHTS;
    cmsg->cmsg_len                                                     = CMSG_LEN(sizeof(int));
    *rc<int*>(CMSG_DATA(cmsg))                                         = theirs.get();
    ASSERT_EQ(sendmsg(theirs.get(), &msg, 0), 1);

    const auto RECEIVED = parseFromFd(ours);
    ASSERT_EQ(RECEIVED.fds.size(), 1u);

    const CFileDescriptor owned{RECEIVED.fds.front()};
    EXPECT_TRUE(closesOnExec(owned.get()));
}
