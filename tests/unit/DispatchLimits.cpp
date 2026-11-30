#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/client/ClientSocket.hpp"
#include "core/message/messages/RoundtripRequest.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerSocket.hpp"

#include <atomic>
#include <filesystem>
#include <format>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

static std::string socketPath(const std::string& name) {
    return (std::filesystem::temp_directory_path() / std::format("hyprwire-tests-{}-{}.sock", name, getpid())).string();
}

static CFileDescriptor connectTo(const std::string& path) {
    CFileDescriptor fd{socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0)};
    sockaddr_un     address = {.sun_family = AF_UNIX};
    path.copy(address.sun_path, sizeof(address.sun_path) - 1);

    if (connect(fd.get(), rc<sockaddr*>(&address), sizeof(address)) < 0)
        return {};

    return fd;
}

TEST(DispatchLimits, BusyClientsDoNotKeepUsInADispatch) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);

    auto server = IServerSocket::open();
    ASSERT_NE(server->addClient(fds[0]), nullptr);

    std::atomic<bool> stop = false;
    std::thread       spammer([&stop, peer = fds[1]] {
        std::vector<uint8_t> data;
        for (uint32_t i = 1; i < 1000; ++i) {
            data.append_range(CRoundtripRequestMessage(i).m_data);
        }

        char buf[65536];
        while (!stop) {
            sc<void>(send(peer, data.data(), data.size(), MSG_NOSIGNAL | MSG_DONTWAIT));
            sc<void>(recv(peer, buf, sizeof(buf), MSG_DONTWAIT));
        }
    });

    for (size_t i = 0; i < 10; ++i) {
        server->dispatchEvents(false);
    }

    stop = true;
    spammer.join();
    close(fds[1]);
}

TEST(DispatchLimits, ManyPendingConnectionsAreAccepted) {
    const auto PATH   = socketPath("many");
    auto       server = reinterpretPointerCast<CServerSocket>(IServerSocket::open(PATH));
    ASSERT_NE(server, nullptr);

    std::vector<CFileDescriptor> clients;
    for (size_t i = 0; i < 64; ++i) {
        ASSERT_TRUE(clients.emplace_back(connectTo(PATH)).isValid());
    }

    server->dispatchEvents(false);
    EXPECT_EQ(server->m_clients.size(), clients.size());
}

TEST(DispatchLimits, ClientsAreRejectedOnceOutOfFds) {
    const auto PATH   = socketPath("fds");
    auto       server = reinterpretPointerCast<CServerSocket>(IServerSocket::open(PATH));
    ASSERT_NE(server, nullptr);

    const auto REJECTED = connectTo(PATH);
    ASSERT_TRUE(REJECTED.isValid());

    rlimit old = {};
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &old), 0);

    // nothing above what's open now
    const CFileDescriptor HIGHEST{open("/dev/null", O_RDONLY | O_CLOEXEC)};
    rlimit                limited = {.rlim_cur = sc<rlim_t>(HIGHEST.get()) + 1, .rlim_max = old.rlim_max};
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &limited), 0);

    std::vector<CFileDescriptor> holes;
    while (holes.emplace_back(open("/dev/null", O_RDONLY | O_CLOEXEC)).isValid()) {
        ;
    }

    server->dispatchEvents(false);
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &old), 0);

    EXPECT_TRUE(server->m_clients.empty());

    char byte = 0;
    EXPECT_EQ(recv(REJECTED.get(), &byte, 1, MSG_DONTWAIT), 0);

    // not waiting to be accepted anymore
    pollfd pfd = {.fd = server->m_fd.get(), .events = POLLIN, .revents = 0};
    EXPECT_EQ(poll(&pfd, 1, 0), 0);

    const auto ACCEPTED = connectTo(PATH);
    server->dispatchEvents(false);
    EXPECT_EQ(server->m_clients.size(), 1u);
}
