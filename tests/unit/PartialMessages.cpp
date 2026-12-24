#include <gtest/gtest.h>

#include <hyprwire/hyprwire.hpp>
#include <hyprwire/core/types/MessageMagic.hpp>
#include <hyprutils/os/FileDescriptor.hpp>

#include "core/client/ClientObject.hpp"
#include "core/client/ClientSocket.hpp"
#include "core/message/MessageBuffer.hpp"
#include "core/message/MessageFramer.hpp"
#include "core/message/MessageParser.hpp"
#include "core/message/messages/BindProtocol.hpp"
#include "core/message/messages/FatalProtocolError.hpp"
#include "core/message/messages/HandshakeAck.hpp"
#include "core/message/messages/HandshakeBegin.hpp"
#include "core/message/messages/HandshakeProtocols.hpp"
#include "core/message/messages/Hello.hpp"
#include "core/message/messages/RoundtripRequest.hpp"
#include "core/server/ServerClient.hpp"
#include "core/server/ServerObject.hpp"
#include "core/server/ServerSocket.hpp"
#include "helpers/Defines.hpp"

#include <cstring>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

constexpr size_t            READ_SIZE = 8192;

static std::vector<uint8_t> makeCall(uint32_t object, uint32_t method, const std::vector<uint8_t>& arguments) {
    std::vector<uint8_t> data = {HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE, HW_MESSAGE_MAGIC_TYPE_OBJECT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0};
    std::memcpy(&data[2], &object, sizeof(object));
    std::memcpy(&data[7], &method, sizeof(method));
    data.append_range(arguments);
    data.emplace_back(HW_MESSAGE_MAGIC_END);
    return data;
}

static std::vector<uint8_t> makeString(size_t length) {
    std::vector<uint8_t> data = {HW_MESSAGE_MAGIC_TYPE_VARCHAR};
    data.append_range(g_messageParser->encodeVarInt(length));
    data.resize(data.size() + length, 'x');
    return data;
}

static std::vector<std::vector<uint8_t>> validMessages() {
    return {
        CHelloMessage().m_data,
        CHandshakeBeginMessage({1, 2, 3}).m_data,
        CHandshakeAckMessage(1).m_data,
        CHandshakeProtocolsMessage({"proto@1", "", "second@2"}).m_data,
        CBindProtocolMessage("my_proto", 42, 7).m_data,
        CFatalErrorMessage(7, 123, std::string(300, 'x')).m_data,
        CRoundtripRequestMessage(777).m_data,
        makeCall(1, 2, {}),
        makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_TYPE_SEQ, 1, 2, 3, 4, HW_MESSAGE_MAGIC_TYPE_F32, 0, 0, 0, 0}),
        makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 3, 1, 'a', 0, 2, 'b', 'c', HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0}),
        makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_UINT, 2, 0, 0, 0, 0, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_FD, 2}),
    };
}

TEST(MessageFramer, FindsTheEndOfAMessageHoweverItArrives) {
    for (const auto& message : validMessages()) {
        SCOPED_TRACE(::testing::PrintToString(message));

        // what follows is not ours
        auto followed = message;
        followed.append_range(CHelloMessage().m_data);

        CMessageFramer whole;
        EXPECT_EQ(whole.advance(followed), MESSAGE_PARSED_OK);
        EXPECT_EQ(whole.length(), message.size());

        CMessageFramer dripped;
        for (size_t length = 0; length < message.size(); ++length) {
            // exactly sized, so that ASAN catches any read past the end
            const std::vector<uint8_t> PARTIAL(message.begin(), message.begin() + length);
            EXPECT_EQ(dripped.advance(PARTIAL), MESSAGE_PARSED_INCOMPLETE);
            EXPECT_EQ(CMessageFramer().advance(PARTIAL), MESSAGE_PARSED_INCOMPLETE);
        }

        EXPECT_EQ(dripped.advance(message), MESSAGE_PARSED_OK);
        EXPECT_EQ(dripped.length(), message.size());
        EXPECT_EQ(dripped.fds(), whole.fds());
    }
}

TEST(MessageFramer, CountsFds) {
    CMessageFramer framer;
    EXPECT_EQ(framer.advance(makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_FD, 3, HW_MESSAGE_MAGIC_TYPE_FD})), MESSAGE_PARSED_OK);
    EXPECT_EQ(framer.fds(), 5u);
}

// without waiting for the rest
TEST(MessageFramer, RejectsMalformedMessagesRightAway) {
    auto tooLong = makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0xFF, 0xFF, 0xFF, 0x7F});
    tooLong.pop_back();

    auto                                    tooManyFds = makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_FD, 0x80, 0x02});

    const std::vector<std::vector<uint8_t>> CASES = {
        {HW_MESSAGE_TYPE_INVALID},
        {0xFF},
        {HW_MESSAGE_TYPE_SUP, 0x15},
        {HW_MESSAGE_TYPE_SUP, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_NEW_ID, 0x01},
        {HW_MESSAGE_TYPE_SUP, 0xFF},
        {HW_MESSAGE_TYPE_SUP, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0x80, 0x80, 0x80, 0x80},
        {HW_MESSAGE_TYPE_SUP, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_UINT, 0x80, 0x80, 0x04},
        {HW_MESSAGE_TYPE_SUP, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_ARRAY, 0x01},
        tooLong,
        tooManyFds,
    };

    for (const auto& data : CASES) {
        SCOPED_TRACE(::testing::PrintToString(data));
        EXPECT_EQ(CMessageFramer().advance(data), MESSAGE_PARSED_ERROR);
    }
}

TEST(MessageFramer, LimitsTheMessageLength) {
    const auto     EMPTY = makeCall(1, 2, makeString(HYPRWIRE_MAX_MESSAGE_LENGTH / 2)).size() - (HYPRWIRE_MAX_MESSAGE_LENGTH / 2);

    CMessageFramer fits;
    EXPECT_EQ(fits.advance(makeCall(1, 2, makeString(HYPRWIRE_MAX_MESSAGE_LENGTH - EMPTY))), MESSAGE_PARSED_OK);
    EXPECT_EQ(fits.length(), HYPRWIRE_MAX_MESSAGE_LENGTH);

    EXPECT_EQ(CMessageFramer().advance(makeCall(1, 2, makeString(HYPRWIRE_MAX_MESSAGE_LENGTH - EMPTY + 1))), MESSAGE_PARSED_ERROR);
}

TEST(MessageBuffer, SplitsDataAndFdsByMessage) {
    const auto              FIRST = makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_FD}), SECOND = makeCall(1, 2, {HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_TYPE_FD});

    SSocketRawParsedMessage received;
    received.data = FIRST;
    received.data.append_range(SECOND);
    received.data.pop_back();

    std::vector<int> numbers;
    for (size_t i = 0; i < 3; ++i) {
        numbers.emplace_back(received.fds.emplace_back(open("/dev/null", O_RDONLY | O_CLOEXEC)).get());
    }

    CMessageBuffer          buffer;
    SSocketRawParsedMessage message;
    buffer.append(std::move(received));

    ASSERT_EQ(buffer.next(message), MESSAGE_PARSED_OK);
    EXPECT_EQ(message.data, FIRST);
    ASSERT_EQ(message.fds.size(), 1u);
    EXPECT_EQ(message.fds[0].get(), numbers[0]);

    // the remaining fds belong to the message that's still missing a byte
    EXPECT_EQ(buffer.next(message), MESSAGE_PARSED_INCOMPLETE);
    EXPECT_FALSE(buffer.hasStrayFds());

    buffer.append({.data = {HW_MESSAGE_MAGIC_END}});
    ASSERT_EQ(buffer.next(message), MESSAGE_PARSED_OK);
    EXPECT_EQ(message.data, SECOND);
    ASSERT_EQ(message.fds.size(), 2u);
    EXPECT_EQ(message.fds[0].get(), numbers[1]);
    EXPECT_EQ(message.fds[1].get(), numbers[2]);
    EXPECT_EQ(buffer.next(message), MESSAGE_PARSED_INCOMPLETE);
    EXPECT_FALSE(buffer.hasStrayFds());
}

TEST(MessageBuffer, LimitsFdsWaitingForAMessage) {
    CMessageBuffer          buffer;
    SSocketRawParsedMessage received, message;
    received.data = {HW_MESSAGE_TYPE_SUP};

    for (size_t i = 0; i < HYPRWIRE_MAX_FDS_PER_MESSAGE + 1; ++i) {
        received.fds.emplace_back(open("/dev/null", O_RDONLY | O_CLOEXEC));
    }

    buffer.append(std::move(received));
    EXPECT_EQ(buffer.next(message), MESSAGE_PARSED_INCOMPLETE);
    EXPECT_TRUE(buffer.hasStrayFds());
}

class CPartialMessagesSpec : public IProtocolObjectSpec {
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
    std::vector<SMethod> m_methods = {SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_VARCHAR}}};
};

static std::function<void(std::string_view)> g_onString;

static void                                  onString(IObject*, const char* string) {
    g_onString(string);
}

class CPartialMessagesTest : public testing::Test {
  protected:
    void SetUp() override {
        int fds[2] = {-1, -1};
        ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds), 0);
        m_ours   = CFileDescriptor{fds[0]};
        m_theirs = CFileDescriptor{fds[1]};
    }

    void TearDown() override {
        g_onString = {};
    }

    void startServer() {
        m_server = reinterpretPointerCast<CServerSocket>(IServerSocket::open());
        m_client = reinterpretPointerCast<CServerClient>(m_server->addClient(m_ours.take()));

        auto object      = makeObject<CServerObject>();
        object->m_client = m_client;
        m_client->m_objects.emplace(7, object);
    }

    template <typename T>
    static SP<T> makeObject() {
        auto object    = makeShared<T>(nullptr);
        object->m_self = object;
        object->m_spec = makeShared<CPartialMessagesSpec>();
        object->m_id   = 7;
        object->listen(0, rc<void*>(onString));
        return object;
    }

    void sendAll(const std::vector<uint8_t>& data) {
        for (size_t sent = 0; sent < data.size();) {
            const auto RET = send(m_theirs.get(), data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            ASSERT_GT(RET, 0);
            sent += RET;
        }
    }

    CFileDescriptor   m_ours, m_theirs;
    SP<CServerSocket> m_server;
    SP<CServerClient> m_client;
};

// used to wait for more data forever, whatever the bytes are
TEST_F(CPartialMessagesTest, ServerDoesNotBlockOnFullReads) {
    startServer();

    auto data = makeCall(7, 0, makeString(READ_SIZE * 4));
    data.resize(READ_SIZE);
    sendAll(data);

    m_server->dispatchEvents(false);
    EXPECT_FALSE(m_client->m_error);
}

TEST_F(CPartialMessagesTest, ClientDoesNotBlockOnFullReads) {
    auto client = IClientSocket::open(m_ours.take());
    auto data   = makeCall(7, 0, makeString(READ_SIZE * 4));
    data.resize(READ_SIZE);
    sendAll(data);

    EXPECT_TRUE(client->dispatchEvents(false));
}

TEST_F(CPartialMessagesTest, MessagesOfAFullReadAreHandled) {
    startServer();

    std::vector<size_t> lengths;
    g_onString = [&](std::string_view string) { lengths.emplace_back(string.size()); };

    for (const size_t total : {READ_SIZE, READ_SIZE * 2, READ_SIZE + 1}) {
        const auto LENGTH = total - 15;
        const auto DATA   = makeCall(7, 0, makeString(LENGTH));
        ASSERT_EQ(DATA.size(), total);

        lengths.clear();
        sendAll(DATA);
        m_server->dispatchEvents(false);
        EXPECT_EQ(lengths, std::vector<size_t>{LENGTH});
    }
}

TEST_F(CPartialMessagesTest, DrippedMessagesAreHandledOnce) {
    startServer();

    std::vector<std::string> strings;
    g_onString = [&](std::string_view string) { strings.emplace_back(string); };

    auto data = CHelloMessage().m_data;
    data.append_range(makeCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 'a'}));
    data.append_range(makeCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 2, 'b', 'c'}));

    for (const auto byte : data) {
        sendAll({byte});
        m_server->dispatchEvents(false);
    }

    EXPECT_FALSE(m_client->m_error);
    EXPECT_EQ(strings, (std::vector<std::string>{"a", "bc"}));
}

TEST_F(CPartialMessagesTest, LargeMessagesSurviveTheSocket) {
    startServer();

    constexpr size_t LENGTH   = 2 * 1024 * 1024;
    size_t           received = 0;
    g_onString                = [&](std::string_view string) { received = string.size(); };

    std::thread sender([this] { sendAll(makeCall(7, 0, makeString(LENGTH))); });

    while (!received && !m_client->m_error) {
        m_server->dispatchEvents(false);
    }

    sender.join();
    EXPECT_EQ(received, LENGTH);
    EXPECT_FALSE(m_client->m_error);
}

TEST_F(CPartialMessagesTest, BusyClientsAreNotReadFromEndlessly) {
    const auto SENT = std::vector<uint8_t>(128 * 1024, 'x');
    sendAll(SENT);

    EXPECT_EQ(parseFromFd(m_ours).data.size(), READ_SIZE * 8);
}

TEST_F(CPartialMessagesTest, EverythingSentBeforeAHangupIsHandled) {
    startServer();

    size_t calls = 0;
    g_onString   = [&](std::string_view) { ++calls; };

    for (size_t i = 0; i < 10; ++i) {
        sendAll(makeCall(7, 0, makeString(READ_SIZE * 2)));
    }

    m_theirs.reset();
    m_server->dispatchEvents(false);
    EXPECT_EQ(calls, 10u);
    EXPECT_TRUE(m_server->m_clients.empty());
}

TEST_F(CPartialMessagesTest, NestedDispatchKeepsTheOrder) {
    auto client      = reinterpretPointerCast<CClientSocket>(IClientSocket::open(m_ours.take()));
    auto object      = makeObject<CClientObject>();
    object->m_client = client;
    client->m_objects.emplace_back(object);

    std::vector<std::string> strings;
    g_onString = [&](std::string_view string) {
        // the argument has to survive the dispatch as well
        const std::string STRING{string};
        if (strings.empty()) {
            strings.emplace_back("start");
            sendAll(makeCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, '3'}));
            EXPECT_TRUE(client->dispatchEvents(false));
        }

        EXPECT_EQ(STRING, string);
        strings.emplace_back(string);
    };

    auto data = makeCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, '1'});
    data.append_range(makeCall(7, 0, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, '2'}));
    sendAll(data);

    EXPECT_TRUE(client->dispatchEvents(false));
    EXPECT_EQ(strings, (std::vector<std::string>{"start", "2", "3", "1"}));
}

TEST_F(CPartialMessagesTest, OversizedMessagesAreNotSent) {
    startServer();

    const std::string STRING(HYPRWIRE_MAX_MESSAGE_LENGTH, 'x');
    m_client->m_objects.at(7)->call(0, STRING.c_str());
    EXPECT_TRUE(m_client->m_error);

    char byte = 0;
    EXPECT_EQ(recv(m_theirs.get(), &byte, 1, MSG_DONTWAIT), -1);
}
