#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprwire/core/types/MessageMagic.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

#include "core/client/ClientObject.hpp"
#include "core/client/ClientSocket.hpp"
#include "core/message/MessageBuffer.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerObject.hpp"
#include "core/server/ServerSocket.hpp"
#include "helpers/Defines.hpp"
#include "helpers/Syscalls.hpp"

#include <chrono>
#include <string>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

constexpr uint32_t STRING_METHOD = 0;
constexpr uint32_t FD_METHOD     = 1;

// more than any socket takes on its own
constexpr size_t MESSAGES = 1000;

class CBackpressureSpec : public IProtocolObjectSpec {
  public:
    std::string objectName() override {
        return "object";
    }

    const std::vector<SMethod>& c2s() override {
        return m_methods;
    }

    const std::vector<SMethod>& s2c() override {
        return m_methods;
    }

  private:
    std::vector<SMethod> m_methods = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_VARCHAR}},
        SMethod{.idx = 1, .params = {HW_MESSAGE_MAGIC_TYPE_FD}},
    };
};

class CBackpressureTest : public testing::Test {
  protected:
    void SetUp() override {
        m_server = reinterpretPointerCast<CServerSocket>(IServerSocket::open());
        m_peer   = connect();
        m_client = m_server->m_clients.front();
        m_object = makeObject<CServerObject>();

        m_object->m_client = m_client;
    }

    CFileDescriptor connect() {
        int fds[2] = {-1, -1};
        EXPECT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
        m_server->addClient(fds[0]);
        return CFileDescriptor{fds[1]};
    }

    template <typename T>
    static SP<T> makeObject() {
        auto object    = makeShared<T>(nullptr);
        object->m_self = object;
        object->m_spec = makeShared<CBackpressureSpec>();
        object->m_id   = 7;
        return object;
    }

    void fill(size_t messages = MESSAGES) {
        const std::string STRING(1024, 'x');
        for (size_t i = 0; i < messages; ++i) {
            m_object->call(STRING_METHOD, STRING.c_str());
        }
    }

    // everything that arrives, while the server keeps dispatching
    std::vector<SSocketRawParsedMessage> drain() {
        std::vector<SSocketRawParsedMessage> messages;
        CMessageBuffer                       buffer;

        while (true) {
            auto received = parseFromFd(m_peer);
            if (received.data.empty())
                break;

            buffer.append(std::move(received));

            SSocketRawParsedMessage message;
            while (buffer.next(message) == MESSAGE_PARSED_OK) {
                messages.emplace_back(std::exchange(message, {}));
            }

            EXPECT_FALSE(buffer.hasStrayFds());
            m_server->dispatchEvents(false);
        }

        return messages;
    }

    bool backlogged() {
        return m_client->pollEvents() & POLLOUT;
    }

    SP<CServerSocket> m_server;
    SP<CServerClient> m_client;
    SP<CServerObject> m_object;
    CFileDescriptor   m_peer;
};

TEST_F(CBackpressureTest, AClientThatDoesNotReceiveLosesNothing) {
    fill();
    EXPECT_TRUE(backlogged());
    EXPECT_FALSE(m_client->m_error);

    const auto RECEIVED = drain();
    ASSERT_EQ(RECEIVED.size(), MESSAGES);
    for (const auto& message : RECEIVED) {
        EXPECT_EQ(message.data, RECEIVED.front().data);
    }

    EXPECT_FALSE(backlogged());
    EXPECT_FALSE(m_client->m_error);
}

TEST_F(CBackpressureTest, AClientThatDoesNotReceiveDoesNotAffectOthers) {
    fill();

    const auto PEER  = connect();
    auto       other = makeObject<CServerObject>();

    other->m_client = m_server->m_clients.back();
    other->call(STRING_METHOD, "hi");

    EXPECT_FALSE(parseFromFd(PEER).data.empty());
}

TEST_F(CBackpressureTest, AClientThatIsTooFarBehindIsDisconnected) {
    for (size_t i = 0; i < 100 && !m_client->m_error; ++i) {
        fill();
    }

    EXPECT_TRUE(m_client->m_error);

    m_server->dispatchEvents(false);
    EXPECT_TRUE(m_server->m_clients.empty());
}

TEST_F(CBackpressureTest, FdsStayWithTheirMessage) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(pipe2(fds, O_CLOEXEC), 0);
    CFileDescriptor read{fds[0]}, write{fds[1]};
    ASSERT_EQ(::write(write.get(), "pipe!", 5), 5);

    fill();
    m_object->call(FD_METHOD, read.get());
    fill(3);
    read.reset();

    const auto RECEIVED = drain();
    ASSERT_EQ(RECEIVED.size(), MESSAGES + 4);

    for (size_t i = 0; i < RECEIVED.size(); ++i) {
        EXPECT_EQ(RECEIVED[i].fds.size(), i == MESSAGES ? 1u : 0u);
    }

    char buf[8] = {0};
    EXPECT_EQ(::read(RECEIVED[MESSAGES].fds.front().get(), buf, sizeof(buf)), 5);
    EXPECT_STREQ(buf, "pipe!");
}

TEST_F(CBackpressureTest, QueuedFdsAreLimited) {
    const CFileDescriptor FD{open("/dev/null", O_RDONLY | O_CLOEXEC)};

    fill();
    for (size_t i = 0; i < HYPRWIRE_MAX_FDS_PER_MESSAGE; ++i) {
        m_object->call(FD_METHOD, FD.get());
    }
    EXPECT_FALSE(m_client->m_error);

    m_object->call(FD_METHOD, FD.get());
    EXPECT_TRUE(m_client->m_error);
}

// sent outside of a dispatch, while the thread is already polling
TEST_F(CBackpressureTest, LoopFdSignalsWritableClients) {
    pollfd pfd = {.fd = m_server->extractLoopFD(), .events = POLLIN, .revents = 0};

    // let it settle
    while (poll(&pfd, 1, 50) > 0) {
        m_server->dispatchEvents(false);
    }

    fill();
    ASSERT_TRUE(backlogged());

    size_t     received = 0;
    const auto DEADLINE = std::chrono::steady_clock::now() + std::chrono::seconds(4);

    while (backlogged() && std::chrono::steady_clock::now() < DEADLINE) {
        received += parseFromFd(m_peer).data.size();

        // only dispatch when told to
        if (poll(&pfd, 1, 0) > 0)
            m_server->dispatchEvents(false);
    }

    EXPECT_FALSE(backlogged());
    EXPECT_GT(received, 0u);
}

TEST_F(CBackpressureTest, BlockingDispatchWaitsForWritableClients) {
    fill();

    std::thread reader([this] {
        char buf[4096];
        while (recv(m_peer.get(), buf, sizeof(buf), 0) > 0) {
            ;
        }
    });

    while (backlogged()) {
        m_server->dispatchEvents(true);
    }

    EXPECT_FALSE(m_client->m_error);
    m_server->removeClient(m_client->m_fd.get());
    reader.join();
}

TEST_F(CBackpressureTest, RequestsOfAClientThatLeftAreStillHandled) {
    static size_t calls = 0;
    calls               = 0;

    m_object->listen(STRING_METHOD, rc<void*>(+[](IObject* object, const char*) {
                         ++calls;
                         object->call(STRING_METHOD, "reply");
                     }));
    m_client->m_objects.emplace_back(m_object);

    {
        auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_peer.take()));
        auto object = makeObject<CClientObject>();

        object->m_client = client;
        object->call(STRING_METHOD, "one");
        object->call(STRING_METHOD, "two");
    }

    m_server->dispatchEvents(false);
    EXPECT_EQ(calls, 2u);
    EXPECT_TRUE(m_server->m_clients.empty());
}

TEST_F(CBackpressureTest, ClientsGiveUpOnServersThatDoNotReceive) {
    int fds[2] = {-1, -1};
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
    const CFileDescriptor PEER{fds[1]};

    auto                  client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(fds[0]));
    auto                  object = makeObject<CClientObject>();
    object->m_client             = client;

    Hyprutils::Utils::CScopeGuard resetHooks([] { Syscalls::resetHooks(); });
    Syscalls::setHooks({.poll = [](pollfd*, nfds_t, int) { return 0; }});

    const std::string STRING(1024, 'x');
    for (size_t i = 0; i < MESSAGES && !client->m_error; ++i) {
        object->call(STRING_METHOD, STRING.c_str());
    }

    EXPECT_TRUE(client->m_error);
    EXPECT_FALSE(client->dispatchEvents(false));
    EXPECT_EQ(client->extractLoopFD(), -1);
}
