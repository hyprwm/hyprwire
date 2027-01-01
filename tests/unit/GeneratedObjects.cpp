#include <gtest/gtest.h>

#include "../generated/test_protocol_v1-client.hpp"
#include "../generated/test_protocol_v1-server.hpp"

#include "core/wireObject/IWireObject.hpp"

#include <functional>
#include <string>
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

    // text messages the server got from any object, in order
    std::vector<std::string> m_messages;

  private:
    void onBind(SP<IObject> object) {
        m_serverManager = makeShared<CMyManagerV1Object>(std::move(object));
        m_serverManager->setSendMessage([this](const char* message) { m_messages.emplace_back(message); });
        m_serverManager->setMakeObject([this](uint32_t seq) {
            const auto MANAGER = m_serverManager->getObject();
            auto&      object  = m_serverObjects.emplace_back(makeShared<CMyObjectV1Object>(m_server->createObject(MANAGER->client(), MANAGER, CMyObjectV1Object::name(), seq)));
            object->setSendMessage([this](const char* message) { m_messages.emplace_back(message); });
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

TEST_F(CGeneratedObjectsTest, ObjectsCanBeSentBeforeTheServerConfirmsThem) {
    const auto               CONFIRMED = makeObject();
    const auto               PENDING   = m_clientManager->sendMakeObject();

    SP<IObject>              received;
    std::vector<SP<IObject>> receivedArray;
    m_serverManager->setSendObject([&](const SP<IObject>& object) { received = object; });
    m_serverManager->setSendObjectArray([&](const std::vector<SP<IObject>>& objects) { receivedArray = objects; });

    m_clientManager->sendSendObject(PENDING);
    m_clientManager->sendSendObjectArray({PENDING, CONFIRMED});

    ASSERT_TRUE(pumpUntil([&] { return received && !receivedArray.empty(); }));
    ASSERT_EQ(m_serverObjects.size(), 2u);
    EXPECT_EQ(received, m_serverObjects.at(1)->getObject());
    EXPECT_EQ(receivedArray, (std::vector<SP<IObject>>{m_serverObjects.at(1)->getObject(), m_serverObjects.at(0)->getObject()}));
}

TEST_F(CGeneratedObjectsTest, CallsDontOvertakeCallsWaitingForObjects) {
    CCMyObjectV1Object pending{m_clientManager->sendMakeObject()};

    pending.sendSendMessage("first");
    m_clientManager->sendSendMessage("second");

    ASSERT_TRUE(pumpUntil([&] { return m_messages.size() == 2; }));
    EXPECT_EQ(m_messages, (std::vector<std::string>{"first", "second"}));
}

TEST_F(CGeneratedObjectsTest, ServerCreatedObjectsWorkBothWays) {
    SP<CCMyObjectV1Object> clientObject;
    std::string            clientMessage;
    m_clientManager->setNewObject([&](const SP<IObject>& object, const char* message) {
        clientObject = makeShared<CCMyObjectV1Object>(SP<IObject>{object});
        clientObject->setSendMessage([&](const char* message) { clientMessage = message; });
        clientMessage = message;
    });

    CMyObjectV1Object serverObject{m_serverManager->sendNewObject("made for you")};
    serverObject.setSendMessage([this](const char* message) { m_messages.emplace_back(message); });

    ASSERT_TRUE(pumpUntil([&] { return clientObject != nullptr; }));
    EXPECT_EQ(clientMessage, "made for you");

    // it has the version of the object that made it
    EXPECT_EQ(sc<IWireObject*>(clientObject->getObject().get())->m_version, 1u);

    serverObject.sendSendMessage("from the server");
    clientObject->sendSendMessage("from the client");

    ASSERT_TRUE(pumpUntil([&] { return clientMessage == "from the server" && !m_messages.empty(); }));
    EXPECT_EQ(m_messages, (std::vector<std::string>{"from the client"}));
}

TEST_F(CGeneratedObjectsTest, IgnoredServerCreatedObjectsAreDestroyed) {
    CMyObjectV1Object serverObject{m_serverManager->sendNewObject("nobody wants me")};
    const auto        WIRE = sc<IWireObject*>(serverObject.getObject().get());

    // the client destroys it, as it has a destructor
    ASSERT_TRUE(pumpUntil([&] { return WIRE->m_destroyed; }));

    // and sending to it in the meantime doesn't break anything
    serverObject.sendSendMessage("too late");
    pumpUntil([] { return false; });
    EXPECT_TRUE(m_client->dispatchEvents(false));
}
