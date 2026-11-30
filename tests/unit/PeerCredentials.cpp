#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/server/ServerClient.hpp"
#include "core/server/ServerSocket.hpp"

#include <filesystem>
#include <format>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

TEST(PeerCredentials, CapturedBeforeHandshakeAndNewClientHandler) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    CFileDescriptor serverFD{fds[0]}, peerFD{fds[1]};

    auto            server = IServerSocket::open();
    ASSERT_NE(server, nullptr);

    bool notified = false;
    server->setNewClientHandler([&](auto client) {
        const auto CREDENTIALS = client->getPeerCredentials();
        ASSERT_TRUE(CREDENTIALS.has_value());
        EXPECT_EQ(CREDENTIALS->pid, getpid());
        EXPECT_EQ(CREDENTIALS->uid, geteuid());
        EXPECT_EQ(CREDENTIALS->gid, getegid());
        notified = true;
    });

    auto client = server->addClient(serverFD.take());
    ASSERT_NE(client, nullptr);
    const auto CREDENTIALS = client->getPeerCredentials();
    ASSERT_TRUE(CREDENTIALS.has_value());
    EXPECT_EQ(CREDENTIALS->pid, getpid());
    EXPECT_EQ(CREDENTIALS->uid, geteuid());
    EXPECT_EQ(CREDENTIALS->gid, getegid());
    EXPECT_EQ(client->getPID(), CREDENTIALS->pid);
    EXPECT_FALSE(notified);

    auto peer = IClientSocket::open(peerFD.take());
    ASSERT_NE(peer, nullptr);
    ASSERT_TRUE(server->dispatchEvents(false));
    EXPECT_TRUE(notified);
}

TEST(PeerCredentials, SnapshotSurvivesDescriptorClosure) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    CFileDescriptor peerFD{fds[1]};
    CServerClient   client{fds[0]};

    client.m_fd.reset();

    const auto CREDENTIALS = client.getPeerCredentials();
    ASSERT_TRUE(CREDENTIALS.has_value());
    EXPECT_EQ(CREDENTIALS->pid, getpid());
    EXPECT_EQ(CREDENTIALS->uid, geteuid());
    EXPECT_EQ(CREDENTIALS->gid, getegid());
    EXPECT_EQ(client.getPID(), CREDENTIALS->pid);
}

TEST(PeerCredentials, MissingCredentialsRemainUnknown) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(pipe(fds), 0);
    CFileDescriptor writer{fds[1]};
    CServerClient   client{fds[0]};

    EXPECT_FALSE(client.getPeerCredentials().has_value());
    EXPECT_EQ(client.getPID(), -1);
}

#if defined(SO_PEERPIDFD)

static bool exited(const CFileDescriptor& pidfd) {
    pollfd pfd = {.fd = pidfd.get(), .events = POLLIN, .revents = 0};
    return poll(&pfd, 1, 0) > 0;
}

TEST(PeerCredentials, PidFDRefersToTheRunningPeer) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, fds), 0);
    CFileDescriptor peerFD{fds[1]};
    CServerClient   client{fds[0]};

    const auto      PIDFD = client.openPeerPidFD();
    ASSERT_TRUE(PIDFD.isValid());
    EXPECT_FALSE(exited(PIDFD));
    EXPECT_TRUE(fcntl(PIDFD.get(), F_GETFD) & FD_CLOEXEC);

    client.m_fd.reset();
    EXPECT_FALSE(client.openPeerPidFD().isValid());
}

// the connection outlives the process it was made by, whose PID might be reused
TEST(PeerCredentials, PidFDNeverVouchesForAnExitedPeer) {
    const auto PATH   = (std::filesystem::temp_directory_path() / std::format("hyprwire-tests-pidfd-{}.sock", getpid())).string();
    auto       server = reinterpretPointerCast<CServerSocket>(IServerSocket::open(PATH));
    ASSERT_NE(server, nullptr);

    const CFileDescriptor PEER{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    sockaddr_un           address = {.sun_family = AF_UNIX};
    PATH.copy(address.sun_path, sizeof(address.sun_path) - 1);

    const pid_t CHILD = fork();
    ASSERT_GE(CHILD, 0);
    if (CHILD == 0)
        _exit(connect(PEER.get(), rc<sockaddr*>(&address), sizeof(address)) < 0);

    int status = -1;
    ASSERT_EQ(waitpid(CHILD, &status, 0), CHILD);
    ASSERT_EQ(status, 0);

    server->dispatchEvents(false);
    ASSERT_EQ(server->m_clients.size(), 1u);

    const auto& CLIENT = server->m_clients.front();
    EXPECT_EQ(CLIENT->getPID(), CHILD);

    const auto PIDFD = CLIENT->openPeerPidFD();
    EXPECT_TRUE(!PIDFD.isValid() || exited(PIDFD));
}

#endif
