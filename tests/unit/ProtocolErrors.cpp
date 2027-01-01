#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprwire/core/types/MessageMagic.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/client/ClientObject.hpp"
#include "core/client/ClientSocket.hpp"
#include "core/message/MessageType.hpp"
#include "core/message/messages/HandshakeAck.hpp"
#include "core/message/messages/HandshakeBegin.hpp"
#include "core/message/messages/Hello.hpp"
#include "core/message/messages/ObjectDestroyed.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerObject.hpp"
#include "core/server/ServerSocket.hpp"

#include <array>
#include <cstring>
#include <tuple>

#include <sys/socket.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

class CProtocolErrorsSpec : public IProtocolObjectSpec {
  public:
    std::string objectName() override {
        return "object";
    }

    const std::vector<SMethod>& c2s() override {
        return m_c2s;
    }

    const std::vector<SMethod>& s2c() override {
        return m_s2c;
    }

  private:
    std::vector<SMethod> m_c2s = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_UINT}},
        SMethod{.idx = 1, .returnsType = "object"},
    };

    std::vector<SMethod> m_s2c = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_UINT}, .since = 1},
        SMethod{.idx = 1, .isDestructor = true},
    };
};

class CProtocolErrorsProtocol : public IProtocolSpec {
  public:
    std::string specName() override {
        return "protocol";
    }

    uint32_t specVer() override {
        return 3;
    }

    std::vector<SP<IProtocolObjectSpec>> objects() override {
        return {makeShared<CProtocolErrorsSpec>()};
    }
};

class CProtocolErrorsClientImpl : public IProtocolClientImplementation {
  public:
    SP<IProtocolSpec> protocol() override {
        return makeShared<CProtocolErrorsProtocol>();
    }

    std::vector<SP<SClientObjectImplementation>> implementation() override {
        return {};
    }
};

class CProtocolErrorsTest : public testing::Test {
  protected:
    void SetUp() override {
        int fds[2] = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
        m_ours   = CFileDescriptor{fds[0]};
        m_theirs = CFileDescriptor{fds[1]};
    }

    template <typename T>
    static SP<T> makeObject(uint32_t id) {
        auto object            = makeShared<T>(nullptr);
        object->m_self         = object;
        object->m_spec         = makeShared<CProtocolErrorsSpec>();
        object->m_id           = id;
        object->m_version      = 3;
        object->m_protocolName = "protocol";
        return object;
    }

    void sendCall(uint32_t object, uint32_t method, const std::vector<uint8_t>& arguments) {
        std::vector<uint8_t> data = {HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE, HW_MESSAGE_MAGIC_TYPE_OBJECT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0};
        std::memcpy(&data[2], &object, sizeof(object));
        std::memcpy(&data[7], &method, sizeof(method));
        data.append_range(arguments);
        ASSERT_EQ(write(m_theirs.get(), data.data(), data.size()), sc<ssize_t>(data.size()));
    }

    CFileDescriptor m_ours, m_theirs;
};

static int  g_calls = 0;

static void onUint(IObject*, uint32_t) {
    ++g_calls;
}

TEST_F(CProtocolErrorsTest, ClientDisconnectsOnMalformedCalls) {
    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object = makeObject<CClientObject>(7);
    object->listen(0, rc<void*>(onUint));
    client->m_objects.emplace_back(object);
    object->m_client = client;
    g_calls          = 0;

    sendCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_UINT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_END});
    EXPECT_TRUE(client->dispatchEvents(false));
    EXPECT_EQ(g_calls, 1);

    sendCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_INT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_END});
    EXPECT_FALSE(client->dispatchEvents(false));
    EXPECT_EQ(g_calls, 1);
    EXPECT_EQ(client->extractLoopFD(), -1);
}

TEST_F(CProtocolErrorsTest, ClientNeverDispatchesToUnconfirmedObjects) {
    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object = makeObject<CClientObject>(0);
    object->listen(0, rc<void*>(onUint));
    client->m_objects.emplace_back(object);
    g_calls = 0;

    sendCall(0, 0, {HW_MESSAGE_MAGIC_TYPE_UINT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_END});
    EXPECT_FALSE(client->dispatchEvents(false));
    EXPECT_EQ(g_calls, 0);
}

TEST_F(CProtocolErrorsTest, ReturnedObjectsInheritTheVersion) {
    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    client->addImplementation(makeShared<CProtocolErrorsClientImpl>());

    auto parent      = makeObject<CClientObject>(7);
    parent->m_client = client;

    auto child = reinterpretPointerCast<CClientObject>(client->objectForSeq(parent->call(1)));
    ASSERT_NE(child, nullptr);
    EXPECT_EQ(child->m_version, 3u);
}

TEST_F(CProtocolErrorsTest, ServerIgnoresCallsToObjectsItDestroyed) {
    auto server = IServerSocket::open();
    auto client = reinterpretPointerCast<CServerClient>(server->addClient(m_ours.take()));
    auto object = makeObject<CServerObject>(7);
    object->listen(0, rc<void*>(onUint));
    object->m_client = client;
    client->m_objects.emplace(7, object);
    g_calls = 0;

    object->call(1);

    // even if they're invalid
    sendCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_UINT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_END});
    sendCall(7, 99, {HW_MESSAGE_MAGIC_END});
    server->dispatchEvents(false);
    EXPECT_EQ(g_calls, 0);
    EXPECT_FALSE(client->m_error);
}

TEST_F(CProtocolErrorsTest, ErrorOnAnObjectOfAGoneClientIsHarmless) {
    auto object = makeObject<CServerObject>(7);

    {
        auto client      = makeShared<CServerClient>(m_ours.take());
        object->m_client = client;
    }

    object->error(1, "too late");
    EXPECT_EQ(object->client(), nullptr);
}

TEST_F(CProtocolErrorsTest, SendingToAClosedPeerDoesNotRaiseSigpipe) {
    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object = makeObject<CClientObject>(7);

    object->m_client = client;
    m_theirs.reset();
    object->call(0, 1u);
    EXPECT_FALSE(client->dispatchEvents(false));
}

TEST_F(CProtocolErrorsTest, DestroyHandlersOfOrphansCanAddObjects) {
    auto   client    = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    size_t destroyed = 0;

    for (uint32_t id = 1; id <= 8; ++id) {
        auto object = makeObject<CClientObject>(id);

        // only orphans the server knows to be gone are cleaned up
        object->m_destroyed = true;
        object->setOnDestroy([&] {
            ++destroyed;
            for (size_t i = 0; i < 64; ++i) {
                client->m_objects.emplace_back(makeObject<CClientObject>(0));
            }
        });
        client->m_objects.emplace_back(std::move(object));
    }

    client->collectOrphanedObjects();
    EXPECT_EQ(destroyed, 8u);
    EXPECT_EQ(client->m_objects.size(), 8u * 64);
}

TEST_F(CProtocolErrorsTest, OrphansWithoutADestructorKeepReceivingEvents) {
    auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object = makeObject<CClientObject>(7);
    object->listen(0, rc<void*>(onUint));
    object->m_client = client;
    client->m_objects.emplace_back(std::move(object));
    g_calls = 0;

    client->collectOrphanedObjects();
    ASSERT_EQ(client->m_objects.size(), 1u);

    sendCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_UINT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_END});
    EXPECT_TRUE(client->dispatchEvents(false));
    EXPECT_EQ(g_calls, 1);
}

TEST_F(CProtocolErrorsTest, HandshakesNeedASupportedVersion) {
    const auto HELLO = CHelloMessage().m_data;

    // version 0 means the handshake must fail
    for (const auto& [messages, version] : std::vector<std::pair<std::vector<std::vector<uint8_t>>, uint32_t>>{
             {{HELLO, CHandshakeAckMessage(1).m_data}, 1},
             {{HELLO, CHandshakeAckMessage(2).m_data}, 2},
             {{HELLO, CHandshakeAckMessage(0).m_data}, 0},
             {{HELLO, CHandshakeAckMessage(3).m_data}, 0},
             {{CHandshakeAckMessage(1).m_data}, 0},
         }) {
        SetUp();
        auto server = IServerSocket::open();
        auto client = reinterpretPointerCast<CServerClient>(server->addClient(m_ours.take()));

        for (const auto& message : messages) {
            ASSERT_EQ(write(m_theirs.get(), message.data(), message.size()), sc<ssize_t>(message.size()));
        }

        server->dispatchEvents(false);
        EXPECT_EQ(client->m_error, version == 0);
        EXPECT_EQ(client->m_version, version);
    }
}

TEST_F(CProtocolErrorsTest, ClientsPickTheNewestSupportedVersion) {
    // version 0 means the handshake must fail
    for (const auto& [offered, version] : std::vector<std::pair<std::vector<uint32_t>, uint32_t>>{
             {{1}, 1},
             {{1, 2}, 2},
             {{2, 1, 3}, 2},
             {{3}, 0},
         }) {
        SetUp();
        auto client = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));

        const auto BEGIN = CHandshakeBeginMessage(offered).m_data;
        ASSERT_EQ(write(m_theirs.get(), BEGIN.data(), BEGIN.size()), sc<ssize_t>(BEGIN.size()));

        EXPECT_EQ(client->dispatchEvents(false), version != 0);
        EXPECT_EQ(client->m_version, version);
    }
}

TEST_F(CProtocolErrorsTest, DestructionIsOnlyConfirmedForObjectsTheClientDestroyed) {
    // version 1 has no confirmations at all
    for (const auto& [version, destroyed, valid] : std::vector<std::tuple<uint32_t, bool, bool>>{
             {2, true, true},
             {2, false, false},
             {1, true, false},
         }) {
        SetUp();
        auto client         = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
        auto object         = makeObject<CClientObject>(7);
        object->m_client    = client;
        object->m_destroyed = destroyed;
        client->m_version   = version;
        client->m_objects.emplace_back(object);

        const auto ACK = CObjectDestroyedMessage(7).m_data;
        ASSERT_EQ(write(m_theirs.get(), ACK.data(), ACK.size()), sc<ssize_t>(ACK.size()));

        EXPECT_EQ(client->dispatchEvents(false), valid);
        EXPECT_EQ(client->m_objects.empty(), valid);
    }
}

TEST_F(CProtocolErrorsTest, DestroyedObjectsIgnoreEventsUntilConfirmed) {
    auto client         = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object         = makeObject<CClientObject>(7);
    object->m_client    = client;
    client->m_version   = 2;
    object->listen(0, rc<void*>(onUint));
    client->m_objects.emplace_back(object);
    g_calls = 0;

    object->m_destroyed = true;
    object.reset();

    // the server sent this before it learned about the destruction
    sendCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_UINT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_END});
    EXPECT_TRUE(client->dispatchEvents(false));
    EXPECT_EQ(g_calls, 0);
    EXPECT_EQ(client->m_objects.size(), 1u);

    const auto ACK = CObjectDestroyedMessage(7).m_data;
    ASSERT_EQ(write(m_theirs.get(), ACK.data(), ACK.size()), sc<ssize_t>(ACK.size()));
    EXPECT_TRUE(client->dispatchEvents(false));
    EXPECT_TRUE(client->m_objects.empty());
}

TEST_F(CProtocolErrorsTest, ServerDestructorReleasesADestroyedObject) {
    auto client         = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object         = makeObject<CClientObject>(7);
    object->m_client    = client;
    object->m_destroyed = true;
    client->m_version   = 2;
    client->m_objects.emplace_back(std::move(object));

    // both sides destroyed it at once, so no confirmation follows
    sendCall(7, 1, {HW_MESSAGE_MAGIC_END});
    EXPECT_TRUE(client->dispatchEvents(false));
    EXPECT_TRUE(client->m_objects.empty());
}

TEST_F(CProtocolErrorsTest, ServerConfirmsDestructorsOnlyOnVersion2) {
    for (const uint32_t version : {1u, 2u}) {
        SetUp();
        auto server       = IServerSocket::open();
        auto client       = reinterpretPointerCast<CServerClient>(server->addClient(m_ours.take()));
        client->m_version = version;

        auto object      = makeObject<CServerObject>(7);
        object->m_client = client;
        client->m_objects.emplace(7, object);

        client->destroyObject(7, true);
        EXPECT_FALSE(client->m_objects.contains(7));

        // nothing else was sent to it
        std::array<uint8_t, 16> buf{};
        const auto              READ = recv(m_theirs.get(), buf.data(), buf.size(), MSG_DONTWAIT);
        if (version == 1) {
            EXPECT_EQ(READ, -1);
            continue;
        }

        const auto ACK = CObjectDestroyedMessage(7).m_data;
        ASSERT_EQ(READ, sc<ssize_t>(ACK.size()));
        EXPECT_TRUE(std::equal(ACK.begin(), ACK.end(), buf.begin()));
    }
}
