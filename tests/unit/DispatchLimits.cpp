#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/client/ClientSocket.hpp"
#include "core/message/messages/GenericProtocolMessage.hpp"
#include "core/message/messages/HandshakeAck.hpp"
#include "core/message/messages/Hello.hpp"
#include "core/message/messages/RoundtripRequest.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerSocket.hpp"
#include "core/socket/SocketHelpers.hpp"
#include "helpers/Defines.hpp"

#include <hyprwire/core/types/MessageMagic.hpp>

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

class CDeadlinesTest : public testing::Test {
  protected:
    void SetUp() override {
        m_path   = socketPath("deadlines");
        m_server = reinterpretPointerCast<CServerSocket>(IServerSocket::open(m_path));
        ASSERT_NE(m_server, nullptr);

        m_peer = connectTo(m_path);
        m_server->dispatchEvents(false);
        ASSERT_EQ(m_server->m_clients.size(), 1u);
        m_client = m_server->m_clients.front();
    }

    void send(const std::vector<uint8_t>& data) {
        ASSERT_EQ(write(m_peer.get(), data.data(), data.size()), sc<ssize_t>(data.size()));
        m_server->dispatchEvents(false);
    }

    void sendWithFd(const std::vector<uint8_t>& data) {
        const CFileDescriptor FD{open("/dev/null", O_RDONLY | O_CLOEXEC)};
        ASSERT_EQ(sendToFd(m_peer, data, {&FD, 1}), sc<ssize_t>(data.size()));
        m_server->dispatchEvents(false);
    }

    void handshake() {
        send(CHelloMessage().m_data);
        send(CHandshakeAckMessage(1).m_data);
    }

    bool hasDeadline() {
        return m_client->deadline() != HYPRWIRE_NO_DEADLINE;
    }

    std::string       m_path;
    SP<CServerSocket> m_server;
    SP<CServerClient> m_client;
    CFileDescriptor   m_peer;
};

TEST_F(CDeadlinesTest, HandshakesMustFinish) {
    EXPECT_TRUE(hasDeadline());
    send(CHelloMessage().m_data);
    EXPECT_TRUE(hasDeadline());
    send(CHandshakeAckMessage(1).m_data);
    EXPECT_FALSE(hasDeadline());
    EXPECT_FALSE(m_client->m_error);
}

TEST_F(CDeadlinesTest, ExpiredClientsAreDisconnected) {
    m_client->m_handshakeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    m_client->updateDeadline();

    m_server->dispatchEvents(false);
    EXPECT_EQ(m_server->m_clients.size(), 1u);

    // nothing else would wake it up
    m_server->dispatchEvents(true);
    EXPECT_TRUE(m_server->m_clients.empty());

    char byte = 0;
    EXPECT_EQ(recv(m_peer.get(), &byte, 1, MSG_DONTWAIT), 0);
}

TEST_F(CDeadlinesTest, ASlowServerDoesNotBlameItsClients) {
    const auto EXPIRE = [this] {
        m_client->m_handshakeDeadline = std::chrono::steady_clock::now();
        m_client->updateDeadline();
    };

    // already sent by the time we look
    EXPIRE();
    send(CHelloMessage().m_data);
    EXPECT_FALSE(m_client->m_error);

    EXPIRE();
    send(CHandshakeAckMessage(1).m_data);
    EXPECT_FALSE(m_client->m_error);
    EXPECT_FALSE(hasDeadline());
}

TEST_F(CDeadlinesTest, LoopFdSignalsExpiredClients) {
    m_client->m_handshakeDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    m_client->updateDeadline();

    pollfd pfd = {.fd = m_server->extractLoopFD(), .events = POLLIN, .revents = 0};
    while (!m_server->m_clients.empty() && poll(&pfd, 1, 2000) > 0) {
        m_server->dispatchEvents(false);
    }

    EXPECT_TRUE(m_server->m_clients.empty());
}

TEST_F(CDeadlinesTest, AddedClientsMayTakeTheirTime) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
    const CFileDescriptor PEER{fds[1]};
    const auto            ADDED = reinterpretPointerCast<CServerClient>(m_server->addClient(fds[0]));

    EXPECT_EQ(ADDED->deadline(), HYPRWIRE_NO_DEADLINE);
}

TEST_F(CDeadlinesTest, MessagesWithFdsMustFinish) {
    handshake();

    // without fds, there's nothing to run out of
    send({HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE});
    EXPECT_FALSE(hasDeadline());

    sendWithFd({HW_MESSAGE_MAGIC_TYPE_OBJECT, 1});
    EXPECT_TRUE(hasDeadline());

    // dripping doesn't help
    const auto DEADLINE = m_client->deadline();
    send({0});
    EXPECT_EQ(m_client->deadline(), DEADLINE);
    EXPECT_FALSE(m_client->m_error);
}

TEST_F(CDeadlinesTest, MessagesWithFdsMustBeTaken) {
    handshake();

    const CGenericProtocolMessage FILLER(std::vector<uint8_t>(1024, 'x'), {});
    for (size_t i = 0; i < 1000; ++i) {
        m_client->sendMessage(FILLER);
    }
    EXPECT_FALSE(hasDeadline());

    std::vector<CFileDescriptor> fds;
    fds.emplace_back(open("/dev/null", O_RDONLY | O_CLOEXEC));
    m_client->sendMessage(CGenericProtocolMessage(std::vector<uint8_t>(16, 'x'), std::move(fds)));
    EXPECT_TRUE(hasDeadline());

    while (!parseFromFd(m_peer).data.empty()) {
        m_server->dispatchEvents(false);
    }

    EXPECT_FALSE(hasDeadline());
    EXPECT_FALSE(m_client->m_error);
}
