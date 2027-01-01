#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/message/messages/BindProtocol.hpp"
#include "core/message/messages/Hello.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerObject.hpp"
#include "core/server/ServerSocket.hpp"
#include "core/socket/SocketHelpers.hpp"
#include "helpers/Defines.hpp"

#include <sys/socket.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

class CObjectLimitsSpec : public IProtocolObjectSpec {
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
    std::vector<SMethod> m_c2s, m_s2c = {SMethod{.idx = 0, .isDestructor = true}};
};

class CObjectLimitsProtocol : public IProtocolSpec {
  public:
    std::string specName() override {
        return "protocol";
    }

    uint32_t specVer() override {
        return 1;
    }

    std::vector<SP<IProtocolObjectSpec>> objects() override {
        return {m_object};
    }

  private:
    SP<CObjectLimitsSpec> m_object = makeShared<CObjectLimitsSpec>();
};

class CObjectLimitsImpl : public IProtocolServerImplementation {
  public:
    SP<IProtocolSpec> protocol() override {
        return m_protocol;
    }

    std::vector<SP<SServerObjectImplementation>> implementation() override {
        return {};
    }

  private:
    SP<CObjectLimitsProtocol> m_protocol = makeShared<CObjectLimitsProtocol>();
};

class CObjectLimitsTest : public testing::Test {
  protected:
    void SetUp() override {
        int fds[2] = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
        m_peer = CFileDescriptor{fds[1]};

        m_server = reinterpretPointerCast<CServerSocket>(IServerSocket::open());
        m_server->addImplementation(makeShared<CObjectLimitsImpl>());
        m_client = reinterpretPointerCast<CServerClient>(m_server->addClient(fds[0]));

        const auto HELLO = CHelloMessage().m_data;
        ASSERT_EQ(write(m_peer.get(), HELLO.data(), HELLO.size()), sc<ssize_t>(HELLO.size()));
        m_server->dispatchEvents(false);
    }

    SP<CServerObject> bind() {
        if (m_client->m_objects.size() % 64 == 0)
            parseFromFd(m_peer);

        return m_client->createObject("protocol", "", 1, 1);
    }

    void bindUntilFull() {
        while (m_client->m_objects.size() < HYPRWIRE_MAX_OBJECTS) {
            ASSERT_NE(bind(), nullptr);
        }
    }

    SP<CServerSocket> m_server;
    SP<CServerClient> m_client;
    CFileDescriptor   m_peer;
};

TEST_F(CObjectLimitsTest, TooManyObjectsAreAnError) {
    bindUntilFull();
    EXPECT_FALSE(m_client->m_error);

    EXPECT_EQ(bind(), nullptr);
    EXPECT_TRUE(m_client->m_error);
}

TEST_F(CObjectLimitsTest, DestroyedObjectsMakeRoom) {
    size_t     destroyed = 0;
    const auto OBJECT    = bind();
    OBJECT->call(0);

    {
        auto other = bind();
        other->setOnDestroy([this, &destroyed] {
            ++destroyed;
            m_client->destroyObject(m_client->m_objects.rbegin()->first, false);
        });
        other->call(0);
    }

    bindUntilFull();
    EXPECT_NE(bind(), nullptr);
    EXPECT_EQ(destroyed, 1u);
    EXPECT_FALSE(m_client->m_objects.contains(OBJECT->m_id));
    EXPECT_FALSE(m_client->m_error);
}

TEST_F(CObjectLimitsTest, IdsAreNeverSharedOrZero) {
    const auto FIRST = bind();
    EXPECT_EQ(FIRST->m_id, 1u);

    m_client->m_maxId = UINT32_MAX;
    EXPECT_EQ(bind()->m_id, UINT32_MAX);
    EXPECT_EQ(bind()->m_id, 2u);
}
