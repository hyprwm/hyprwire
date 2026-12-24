#include <gtest/gtest.h>

#include "../generated/test_protocol_v1-client.hpp"
#include "../generated/test_protocol_v1-server.hpp"

#include "core/wireObject/IWireObject.hpp"

#include <functional>
#include <vector>

#include <sys/socket.h>

using namespace Hyprwire;

// generated code on both ends of a real connection
class CGeneratedObjectsTest : public testing::Test {
  protected:
    void SetUp() override {
        int fds[2] = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);

        m_server = IServerSocket::open();
        m_server->addImplementation(makeShared<CTestProtocolV1Impl>(1, [this](SP<IObject> object) { onBind(std::move(object)); }));
        ASSERT_NE(m_server->addClient(fds[0]), nullptr);

        m_client = IClientSocket::open(fds[1]);
        ASSERT_NE(m_client, nullptr);
        m_client->addImplementation(makeShared<CCTestProtocolV1Impl>(1));
        ASSERT_TRUE(pumpUntil([this] { return m_client->isHandshakeDone(); }));

        m_client->bindProtocolAsync(makeShared<CTestProtocolV1ProtocolSpec>(), 1,
                                    [this](SP<IObject> object) { m_clientManager = makeShared<CCMyManagerV1Object>(std::move(object)); });
        ASSERT_TRUE(pumpUntil([this] { return m_clientManager && m_serverManager; }));
    }

    bool pumpUntil(const std::function<bool()>& done) {
        for (size_t i = 0; i < 100 && !done(); ++i) {
            m_server->dispatchEvents(false);
            m_client->dispatchEvents(false);
        }

        return done();
    }

    // a confirmed object on both sides
    SP<IObject> makeObject() {
        auto object = m_clientManager->sendMakeObject();
        EXPECT_TRUE(pumpUntil([&] { return sc<IWireObject*>(object.get())->m_id != 0; }));
        return object;
    }

    SP<IServerSocket>                  m_server;
    SP<IClientSocket>                  m_client;

    SP<CMyManagerV1Object>             m_serverManager;
    SP<CCMyManagerV1Object>            m_clientManager;
    std::vector<SP<CMyObjectV1Object>> m_serverObjects;

  private:
    void onBind(SP<IObject> object) {
        m_serverManager = makeShared<CMyManagerV1Object>(std::move(object));
        m_serverManager->setMakeObject([this](uint32_t seq) {
            const auto MANAGER = m_serverManager->getObject();
            m_serverObjects.emplace_back(makeShared<CMyObjectV1Object>(m_server->createObject(MANAGER->client(), MANAGER, CMyObjectV1Object::name(), seq)));
        });
    }
};

TEST_F(CGeneratedObjectsTest, ObjectArgumentsReachTheServer) {
    const auto FIRST  = makeObject();
    const auto SECOND = makeObject();
    ASSERT_EQ(m_serverObjects.size(), 2u);

    SP<IObject>              received;
    std::vector<SP<IObject>> receivedArray;
    m_serverManager->setSendObject([&](const SP<IObject>& object) { received = object; });
    m_serverManager->setSendObjectArray([&](const std::vector<SP<IObject>>& objects) { receivedArray = objects; });

    m_clientManager->sendSendObject(SECOND);
    m_clientManager->sendSendObjectArray({FIRST, nullptr, SECOND});

    ASSERT_TRUE(pumpUntil([&] { return received && !receivedArray.empty(); }));
    EXPECT_EQ(received, m_serverObjects.at(1)->getObject());
    EXPECT_EQ(receivedArray, (std::vector<SP<IObject>>{m_serverObjects.at(0)->getObject(), nullptr, m_serverObjects.at(1)->getObject()}));
}

TEST_F(CGeneratedObjectsTest, ObjectArgumentsReachTheClient) {
    const auto  OBJECT = makeObject();

    size_t      calls = 0;
    SP<IObject> received;
    m_clientManager->setRecvObject([&](const SP<IObject>& object) {
        ++calls;
        received = object;
    });

    m_serverManager->sendRecvObject(m_serverObjects.at(0)->getObject());
    ASSERT_TRUE(pumpUntil([&] { return calls == 1; }));
    EXPECT_EQ(received, OBJECT);

    m_serverManager->sendRecvObject(nullptr);
    ASSERT_TRUE(pumpUntil([&] { return calls == 2; }));
    EXPECT_EQ(received, nullptr);
}

TEST_F(CGeneratedObjectsTest, ObjectsThatCantBeNullArentSent) {
    size_t calls = 0;
    m_serverManager->setSendObject([&](const SP<IObject>&) { ++calls; });

    m_clientManager->sendSendObject(nullptr);
    pumpUntil([] { return false; });

    EXPECT_EQ(calls, 0u);
    EXPECT_TRUE(m_client->dispatchEvents(false));
}
