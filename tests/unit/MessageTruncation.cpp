#include <gtest/gtest.h>

#include "core/message/messages/BindProtocol.hpp"
#include "core/message/messages/FatalProtocolError.hpp"
#include "core/message/messages/GenericProtocolMessage.hpp"
#include "core/message/messages/HandshakeAck.hpp"
#include "core/message/messages/HandshakeBegin.hpp"
#include "core/message/messages/HandshakeProtocols.hpp"
#include "core/message/messages/Hello.hpp"
#include "core/message/messages/NewObject.hpp"
#include "core/message/messages/ObjectDestroyed.hpp"
#include "core/message/messages/RoundtripDone.hpp"
#include "core/message/messages/RoundtripRequest.hpp"

#include <hyprwire/core/types/MessageMagic.hpp>

#include <functional>

using namespace Hyprwire;

using TParseFn = std::function<size_t(const std::vector<uint8_t>&, size_t)>;

struct SMessageCase {
    std::string          name;
    std::vector<uint8_t> data;
    TParseFn             parse;
};

template <typename T>
static SMessageCase makeCase(const std::string& name, const T& message) {
    return {name, message.m_data, [](const std::vector<uint8_t>& data, size_t offset) { return T(data, offset).m_len; }};
}

static SMessageCase makeGenericCase() {
    return {
        .name = "GenericProtocolMessage",
        .data = {HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE,
                 HW_MESSAGE_MAGIC_TYPE_OBJECT,
                 1,
                 0,
                 0,
                 0,
                 HW_MESSAGE_MAGIC_TYPE_UINT,
                 2,
                 0,
                 0,
                 0,
                 HW_MESSAGE_MAGIC_TYPE_VARCHAR,
                 2,
                 'h',
                 'i',
                 HW_MESSAGE_MAGIC_TYPE_ARRAY,
                 HW_MESSAGE_MAGIC_TYPE_VARCHAR,
                 2,
                 1,
                 'a',
                 1,
                 'b',
                 HW_MESSAGE_MAGIC_TYPE_ARRAY,
                 HW_MESSAGE_MAGIC_TYPE_UINT,
                 1,
                 1,
                 1,
                 1,
                 1,
                 HW_MESSAGE_MAGIC_END},
        .parse =
            [](const std::vector<uint8_t>& data, size_t offset) {
                std::vector<Hyprutils::OS::CFileDescriptor> fds;
                return CGenericProtocolMessage(data, fds, offset).m_len;
            },
    };
}

static std::vector<SMessageCase> cases() {
    return {
        makeCase("Hello", CHelloMessage()),
        makeCase("HandshakeBegin", CHandshakeBeginMessage({1, 2, 3})),
        makeCase("HandshakeAck", CHandshakeAckMessage(1)),
        makeCase("HandshakeProtocols", CHandshakeProtocolsMessage({"proto@1", "second@2"})),
        makeCase("BindProtocol", CBindProtocolMessage("my_proto", 42, 7)),
        makeCase("NewObject", CNewObjectMessage(123, 456)),
        makeCase("FatalError", CFatalErrorMessage(7, 123, "boom")),
        makeCase("RoundtripRequest", CRoundtripRequestMessage(777)),
        makeCase("RoundtripDone", CRoundtripDoneMessage(888)),
        makeCase("ObjectDestroyed", CObjectDestroyedMessage(999)),
        makeGenericCase(),
    };
}

// The copies are exactly sized, so that ASAN catches any read past the end.
TEST(MessageTruncation, EveryTruncatedMessageIsRejected) {
    for (const auto& [name, data, parse] : cases()) {
        SCOPED_TRACE(name);
        EXPECT_EQ(parse(data, 0), data.size());

        for (size_t length = 0; length < data.size(); ++length) {
            SCOPED_TRACE(length);
            EXPECT_EQ(parse({data.begin(), data.begin() + length}, 0), 0u);
        }
    }
}

TEST(MessageTruncation, EveryTruncatedMessageAtAnOffsetIsRejected) {
    constexpr size_t PADDING = 5;

    for (const auto& [name, data, parse] : cases()) {
        SCOPED_TRACE(name);

        std::vector<uint8_t> padded(PADDING, 0xFF);
        padded.append_range(data);
        EXPECT_EQ(parse(padded, PADDING), data.size());

        for (size_t length = 0; length < padded.size(); ++length) {
            SCOPED_TRACE(length);
            EXPECT_EQ(parse({padded.begin(), padded.begin() + length}, PADDING), 0u);
        }
    }
}

// The largest length that can be encoded, with nothing behind it.
TEST(MessageTruncation, StringLengthsPastTheEndAreRejected) {
    const std::vector<uint8_t> LENGTH = {0xFF, 0xFF, 0xFF, 0x7F};

    std::vector<uint8_t>       bind = {HW_MESSAGE_TYPE_BIND_PROTOCOL, HW_MESSAGE_MAGIC_TYPE_UINT, 1, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_VARCHAR};
    bind.append_range(LENGTH);
    bind.emplace_back('x');
    EXPECT_EQ(CBindProtocolMessage(bind, 0).m_len, 0u);

    std::vector<uint8_t> protocols = {HW_MESSAGE_TYPE_HANDSHAKE_PROTOCOLS, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1};
    protocols.append_range(LENGTH);
    protocols.emplace_back('x');
    EXPECT_EQ(CHandshakeProtocolsMessage(protocols, 0).m_len, 0u);

    std::vector<uint8_t> fatal = {HW_MESSAGE_TYPE_FATAL_PROTOCOL_ERROR, HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_UINT, 0, 0, 0, 0,
                                  HW_MESSAGE_MAGIC_TYPE_VARCHAR};
    fatal.append_range(LENGTH);
    fatal.emplace_back('x');

    const CFatalErrorMessage FATAL(fatal, 0);
    EXPECT_EQ(FATAL.m_len, 0u);
    EXPECT_TRUE(FATAL.m_errorMsg.empty());
}
