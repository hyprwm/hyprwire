#include <gtest/gtest.h>

#include "../generated/test_protocol_v1-client.hpp"
#include "../generated/test_protocol_v1-server.hpp"

#include "core/client/ClientObject.hpp"
#include "core/server/ServerObject.hpp"

#include <hyprutils/os/FileDescriptor.hpp>

#include <fcntl.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

// indices of the manager's methods
constexpr uint32_t                C2S_SEND_MESSAGE          = 0;
constexpr uint32_t                C2S_SEND_MESSAGE_FD       = 1;
constexpr uint32_t                C2S_SEND_MESSAGE_ARRAY_FD = 2;
constexpr uint32_t                S2C_SEND_MESSAGE          = 0;

static const std::vector<uint8_t> HI = {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 2, 'h', 'i', HW_MESSAGE_MAGIC_END};

template <typename T>
static SP<T> makeManager() {
    auto object    = makeShared<T>(nullptr);
    object->m_self = object;
    object->m_spec = CTestProtocolV1ProtocolSpec().objects().front();
    return object;
}

TEST(GeneratedCode, CallsAfterTheWrapperIsGoneAreIgnored) {
    const auto SERVER        = makeManager<CServerObject>();
    const auto CLIENT        = makeManager<CClientObject>();
    auto       serverWrapper = makeUnique<CMyManagerV1Object>(SP<IObject>{SERVER});
    auto       clientWrapper = makeUnique<CCMyManagerV1Object>(SP<IObject>{CLIENT});
    int        calls         = 0;

    serverWrapper->setSendMessage([&calls](const char*) { ++calls; });
    clientWrapper->setSendMessage([&calls](const char*) { ++calls; });

    SERVER->called(C2S_SEND_MESSAGE, HI, {});
    CLIENT->called(S2C_SEND_MESSAGE, HI, {});
    EXPECT_EQ(calls, 2);

    serverWrapper.reset();
    clientWrapper.reset();

    SERVER->called(C2S_SEND_MESSAGE, HI, {});
    CLIENT->called(S2C_SEND_MESSAGE, HI, {});
    EXPECT_EQ(calls, 2);
}

TEST(GeneratedCode, ListenersCanDestroyTheirWrapper) {
    const auto  OBJECT  = makeManager<CServerObject>();
    auto        wrapper = makeUnique<CMyManagerV1Object>(SP<IObject>{OBJECT});
    std::string result;

    // the captures must stay valid for as long as the listener runs
    wrapper->setSendMessage([&, captured = std::string(64, 'x')](const char* message) {
        wrapper.reset();
        result = captured + message;
    });

    OBJECT->called(C2S_SEND_MESSAGE, HI, {});
    EXPECT_EQ(wrapper, nullptr);
    EXPECT_EQ(result, std::string(64, 'x') + "hi");
}

TEST(GeneratedCode, ListenersCanBeReplacedWhileRunning) {
    const auto         OBJECT = makeManager<CServerObject>();
    CMyManagerV1Object wrapper{SP<IObject>{OBJECT}};
    std::string        result;

    wrapper.setSendMessage([&, captured = std::string(64, 'x')](const char*) {
        wrapper.setSendMessage([&](const char*) { result += "replaced"; });
        result += captured;
    });

    OBJECT->called(C2S_SEND_MESSAGE, HI, {});
    OBJECT->called(C2S_SEND_MESSAGE, HI, {});
    EXPECT_EQ(result, std::string(64, 'x') + "replaced");
}

TEST(GeneratedCode, ListenersKeepTheirState) {
    const auto         OBJECT = makeManager<CServerObject>();
    CMyManagerV1Object wrapper{SP<IObject>{OBJECT}};
    int                last = 0;

    wrapper.setSendMessage([&last, count = 0](const char*) mutable { last = ++count; });

    OBJECT->called(C2S_SEND_MESSAGE, HI, {});
    OBJECT->called(C2S_SEND_MESSAGE, HI, {});
    EXPECT_EQ(last, 2);
}

TEST(GeneratedCode, AnOldWrapperDoesNotDetachItsReplacement) {
    const auto         OBJECT = makeManager<CServerObject>();
    auto               old    = makeUnique<CMyManagerV1Object>(SP<IObject>{OBJECT});
    CMyManagerV1Object replacement{SP<IObject>{OBJECT}};
    int                calls = 0;

    replacement.setSendMessage([&calls](const char*) { ++calls; });
    old.reset();

    OBJECT->called(C2S_SEND_MESSAGE, HI, {});
    EXPECT_EQ(calls, 1);
}

TEST(GeneratedCode, FdsWithoutAListenerAreClosed) {
    const std::vector<std::pair<uint32_t, std::vector<uint8_t>>> CASES = {
        {C2S_SEND_MESSAGE_FD, {HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_END}},
        {C2S_SEND_MESSAGE_ARRAY_FD, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_FD, 1, HW_MESSAGE_MAGIC_END}},
    };

    for (const bool withWrapper : {false, true}) {
        for (const auto& [method, data] : CASES) {
            const auto OBJECT  = makeManager<CServerObject>();
            auto       wrapper = makeUnique<CMyManagerV1Object>(SP<IObject>{OBJECT});
            if (!withWrapper)
                wrapper.reset();

            std::vector<CFileDescriptor> fds;
            fds.emplace_back(open("/dev/null", O_RDONLY | O_CLOEXEC));
            const int NUMBER = fds.front().get();

            OBJECT->called(method, data, std::move(fds));
            EXPECT_EQ(fcntl(NUMBER, F_GETFD), -1);
        }
    }
}
