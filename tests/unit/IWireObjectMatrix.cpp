#include <gtest/gtest.h>

#include "core/message/MessageParser.hpp"
#include "core/message/MessageType.hpp"
#include "core/message/messages/IMessage.hpp"
#include "core/wireObject/IWireObject.hpp"
#include "helpers/Defines.hpp"

#include <hyprwire/core/types/MessageMagic.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include <fcntl.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;

namespace {

    template <typename Fn>
    void* fnToVoid(Fn fn) {
        static_assert(std::is_pointer_v<Fn>);
        static_assert(sizeof(Fn) == sizeof(void*));

        union {
            Fn    f;
            void* p;
        } caster = {
            .f = fn,
        };

        return caster.p;
    }

    class CTestWireObject final : public IWireObject {
      public:
        explicit CTestWireObject(bool isServer) : m_server(isServer) {
            ;
        }

        const std::vector<SMethod>& methodsOut() override {
            return m_methodsOut;
        }

        const std::vector<SMethod>& methodsIn() override {
            return m_methodsIn;
        }

        void errd() override {
            m_errd = true;
        }

        void sendMessage(const IMessage& msg) override {
            m_lastSentData = msg.m_data;
            m_lastSentFds  = msg.fds().size();
        }

        bool server() override {
            return m_server;
        }

        SP<IObject> self() override {
            return m_self.lock();
        }

        SP<IServerClient> client() override {
            return nullptr;
        }

        void error(uint32_t id, const std::string_view& message) override {
            m_lastErrorId  = id;
            m_lastErrorMsg = std::string{message};
        }

        SP<IWireObject> objectById(uint32_t id) override {
            for (const auto& object : m_connection) {
                if (object->m_id == id)
                    return object;
            }

            return nullptr;
        }

        bool onConnection(IWireObject* object) override {
            return std::ranges::any_of(m_connection, [object](const auto& other) { return other.get() == object; });
        }

        SP<IWireObject> allocateReturnedObject(const std::string& object) override {
            return m_nextId ? adoptReturnedObject(object, m_nextId) : nullptr;
        }

        SP<IWireObject> adoptReturnedObject(const std::string& object, uint32_t id) override;

      public:
        bool                 m_server = false;
        bool                 m_errd   = false;

        uint32_t             m_lastErrorId = 0;
        std::string          m_lastErrorMsg;

        std::vector<uint8_t> m_lastSentData;
        size_t               m_lastSentFds = 0;

        std::vector<SMethod> m_methodsOut;
        std::vector<SMethod> m_methodsIn;

        // other objects on the same connection
        std::vector<SP<IWireObject>> m_connection;

        // the id of the next object the server creates, 0 if it can't
        uint32_t m_nextId = 0;
    };

    class CNamedSpec final : public IProtocolObjectSpec {
      public:
        explicit CNamedSpec(std::string name) : m_name(std::move(name)) {
            ;
        }

        std::string objectName() override {
            return m_name;
        }

        const std::vector<SMethod>& c2s() override {
            return m_methods;
        }

        const std::vector<SMethod>& s2c() override {
            return m_methods;
        }

      private:
        std::string          m_name;
        std::vector<SMethod> m_methods;
    };

    SP<CTestWireObject> makeObject(bool isServer = false) {
        auto obj    = makeShared<CTestWireObject>(isServer);
        obj->m_self = reinterpretPointerCast<IWireObject>(obj);
        return obj;
    }

    // an object of type `name` with `id` on the connection of `owner`
    SP<CTestWireObject> addConnectionObject(const SP<CTestWireObject>& owner, uint32_t id, const std::string& name = "child") {
        auto obj    = makeObject(owner->m_server);
        obj->m_id   = id;
        obj->m_spec = makeShared<CNamedSpec>(name);
        owner->m_connection.emplace_back(obj);
        return obj;
    }

    SP<IWireObject> CTestWireObject::adoptReturnedObject(const std::string& object, uint32_t id) {
        return addConnectionObject(reinterpretPointerCast<CTestWireObject>(m_self.lock()), id, object);
    }

    // an event that creates a child, with a string
    const std::vector<SMethod> CREATING_METHODS = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_VARCHAR}, .returnsType = "child"},
    };

    struct SCreatedListenerState {
        size_t   calls   = 0;
        IObject* created = nullptr;
    };

    void onCreated(IObject* self, IObject* created, const char*) {
        auto state = sc<SCreatedListenerState*>(self->getData());
        ++state->calls;
        state->created = created;
    }

    std::vector<uint8_t> creatingData(uint32_t id) {
        std::vector<uint8_t> data = {HW_MESSAGE_MAGIC_TYPE_NEW_ID, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 2, 'h', 'i', HW_MESSAGE_MAGIC_END};
        std::memcpy(&data[1], &id, sizeof(id));
        return data;
    }

    // a single object, then an array of nullable ones
    const std::vector<SMethod> OBJECT_METHODS = {
        SMethod{
            .idx        = 0,
            .params     = {HW_MESSAGE_MAGIC_TYPE_OBJECT, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_OBJECT},
            .objectArgs = {{.interface = "child"}, {.interface = "child", .allowNull = true}},
        },
    };

    struct SObjectListenerState {
        size_t                calls  = 0;
        IObject*              object = nullptr;
        std::vector<IObject*> array;
    };

    void onObjects(IObject* self, IObject* object, IObject** array, uint32_t len) {
        auto state = sc<SObjectListenerState*>(self->getData());
        ++state->calls;
        state->object = object;
        state->array  = {array, array + len};
    }

    std::vector<uint8_t> objectsData(uint32_t object, const std::vector<uint32_t>& array) {
        std::vector<uint8_t> data = {HW_MESSAGE_MAGIC_TYPE_OBJECT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_OBJECT, sc<uint8_t>(array.size())};
        std::memcpy(&data[1], &object, sizeof(object));

        for (const auto& id : array) {
            data.resize(data.size() + 4);
            std::memcpy(&data[data.size() - 4], &id, sizeof(id));
        }

        data.emplace_back(HW_MESSAGE_MAGIC_END);
        return data;
    }

    int  g_destructorListenerCalls = 0;

    void onNoop(IObject*) {
        ;
    }

    void onDestructor(IObject*) {
        ++g_destructorListenerCalls;
    }

    struct SStringListenerState {
        size_t                   calls = 0;
        std::vector<std::string> values;
    };

    void onString(IObject* object, const char* value) {
        auto* state = static_cast<SStringListenerState*>(object->getData());
        ++state->calls;
        state->values = {value};
    }

    int  g_receivedFd = -1;

    void onFd(IObject*, int fd) {
        g_receivedFd = fd;
    }

    std::vector<CFileDescriptor> takeFd(CFileDescriptor& fd) {
        std::vector<CFileDescriptor> fds;
        fds.emplace_back(std::move(fd));
        return fds;
    }

    void onStringArray(IObject* object, const char** values, uint32_t count) {
        auto* state = static_cast<SStringListenerState*>(object->getData());
        ++state->calls;
        state->values.clear();
        for (size_t i = 0; i < count; ++i)
            state->values.emplace_back(values[i]);
    }

    std::vector<uint8_t> makeStringArguments(bool array, const std::vector<std::string>& values) {
        CMessageParser       parser;
        std::vector<uint8_t> data;
        if (array) {
            data = {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR};
            data.append_range(parser.encodeVarInt(values.size()));
        }

        for (const auto& value : values) {
            if (!array)
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_VARCHAR);
            data.append_range(parser.encodeVarInt(value.size()));
            data.append_range(value);
        }

        data.emplace_back(HW_MESSAGE_MAGIC_END);
        return data;
    }

} // namespace

TEST(IWireObjectMatrix, CallRejectsInvalidMethodIndex) {
    auto obj  = makeObject();
    obj->m_id = 77;

    EXPECT_EQ(obj->call(0), 0u);
    EXPECT_NE(obj->m_lastErrorMsg.find("invalid method"), std::string::npos);
}

TEST(IWireObjectMatrix, CallRejectsMethodSinceNewerThanObjectVersion) {
    auto obj          = makeObject();
    obj->m_id         = 55;
    obj->m_version    = 1;
    obj->m_methodsOut = {
        SMethod{.idx = 0, .params = {}, .returnsType = "", .since = 3},
    };

    EXPECT_EQ(obj->call(0), 0u);
    EXPECT_NE(obj->m_lastErrorMsg.find("since"), std::string::npos);
}

TEST(IWireObjectMatrix, ServerSideCallFailsWithoutTheObjectItReturns) {
    auto obj          = makeObject(true);
    obj->m_id         = 5;
    obj->m_methodsOut = CREATING_METHODS;

    EXPECT_EQ(obj->call(0, "hi"), 0u);
    EXPECT_TRUE(obj->m_lastSentData.empty());
    EXPECT_FALSE(obj->m_errd);
}

TEST(IWireObjectMatrix, ServerSideCallSendsTheObjectItReturns) {
    auto obj          = makeObject(true);
    obj->m_id         = 5;
    obj->m_nextId     = 7;
    obj->m_methodsOut = CREATING_METHODS;

    EXPECT_EQ(obj->call(0, "hi"), 7u);
    ASSERT_GT(obj->m_lastSentData.size(), 11u);
    EXPECT_EQ(std::vector<uint8_t>(obj->m_lastSentData.begin() + 11, obj->m_lastSentData.end()), creatingData(7));
}

TEST(IWireObjectMatrix, CallFailsForUnsupportedArrayElementType) {
    auto obj          = makeObject();
    obj->m_id         = 12;
    obj->m_methodsOut = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_NEW_ID}, .returnsType = "", .since = 0},
    };

    uint32_t dummy = 1;
    EXPECT_EQ(obj->call(0, &dummy, static_cast<uint32_t>(1)), 0u);
    EXPECT_TRUE(obj->m_errd);
}

TEST(IWireObjectMatrix, CallRejectsOversizedArray) {
    auto obj          = makeObject();
    obj->m_id         = 13;
    obj->m_methodsOut = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_UINT}, .returnsType = "", .since = 0},
    };

    uint32_t dummy = 1;
    EXPECT_EQ(obj->call(0, &dummy, HYPRWIRE_MAX_ARRAY_LENGTH + 1), 0u);
    EXPECT_TRUE(obj->m_errd);
    EXPECT_TRUE(obj->m_lastSentData.empty());
}

TEST(IWireObjectMatrix, CallMarksObjectDestroyedWhenDestructorMethodIsCalled) {
    auto obj          = makeObject();
    obj->m_id         = 44;
    obj->m_methodsOut = {
        SMethod{.idx = 0, .params = {}, .returnsType = "", .since = 0, .isDestructor = true},
    };

    EXPECT_FALSE(obj->m_destroyed);
    EXPECT_EQ(obj->call(0), 0u);
    EXPECT_TRUE(obj->m_destroyed);
    ASSERT_FALSE(obj->m_lastSentData.empty());
    EXPECT_EQ(obj->m_lastSentData[0], HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE);
}

TEST(IWireObjectMatrix, CalledRejectsInvalidMethodIndex) {
    auto obj  = makeObject();
    obj->m_id = 91;

    const std::array<uint8_t, 1> data = {HW_MESSAGE_MAGIC_END};
    obj->called(0, std::span<const uint8_t>{data.data(), data.size()}, {});

    EXPECT_NE(obj->m_lastErrorMsg.find("invalid method"), std::string::npos);
}

TEST(IWireObjectMatrix, CalledRejectsMethodSinceNewerThanObjectVersion) {
    auto obj         = makeObject();
    obj->m_id        = 77;
    obj->m_version   = 1;
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {}, .returnsType = "", .since = 2},
    };
    obj->listen(0, fnToVoid(&onNoop));

    const std::array<uint8_t, 1> data = {HW_MESSAGE_MAGIC_END};
    obj->called(0, std::span<const uint8_t>{data.data(), data.size()}, {});

    EXPECT_NE(obj->m_lastErrorMsg.find("since"), std::string::npos);
}

TEST(IWireObjectMatrix, CalledRejectsTypeMismatchBetweenSpecAndWire) {
    auto obj         = makeObject();
    obj->m_id        = 73;
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_UINT}, .returnsType = "", .since = 0},
    };
    obj->listen(0, fnToVoid(&onNoop));

    const std::array<uint8_t, 6> badData = {
        HW_MESSAGE_MAGIC_TYPE_INT, 0, 0, 0, 0, HW_MESSAGE_MAGIC_END,
    };

    obj->called(0, std::span<const uint8_t>{badData.data(), badData.size()}, {});

    EXPECT_NE(obj->m_lastErrorMsg.find("should be"), std::string::npos);
}

TEST(IWireObjectMatrix, CalledRejectsArrayWireTypeMismatch) {
    auto obj         = makeObject();
    obj->m_id        = 12;
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_UINT}, .returnsType = "", .since = 0},
    };
    obj->listen(0, fnToVoid(&onNoop));

    const std::array<uint8_t, 4> badData = {
        HW_MESSAGE_MAGIC_TYPE_ARRAY,
        HW_MESSAGE_MAGIC_TYPE_INT,
        0x00,
        HW_MESSAGE_MAGIC_END,
    };

    obj->called(0, std::span<const uint8_t>{badData.data(), badData.size()}, {});

    EXPECT_NE(obj->m_lastErrorMsg.find("should be array of UINT but was array of INT"), std::string::npos);
}

TEST(IWireObjectMatrix, CalledRejectsOversizedArrayPayload) {
    auto obj         = makeObject();
    obj->m_id        = 88;
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_UINT}, .returnsType = "", .since = 0},
    };
    obj->listen(0, fnToVoid(&onNoop));

    CMessageParser       parser;
    auto                 lenVarInt = parser.encodeVarInt(HYPRWIRE_MAX_ARRAY_LENGTH + 1);

    std::vector<uint8_t> data = {
        HW_MESSAGE_MAGIC_TYPE_ARRAY,
        HW_MESSAGE_MAGIC_TYPE_UINT,
    };
    data.insert(data.end(), lenVarInt.begin(), lenVarInt.end());
    data.push_back(HW_MESSAGE_MAGIC_END);

    obj->called(0, std::span<const uint8_t>{data.data(), data.size()}, {});

    EXPECT_NE(obj->m_lastErrorMsg.find("max array size"), std::string::npos);
}

TEST(IWireObjectMatrix, CallRejectsInvalidFds) {
    auto obj          = makeObject();
    obj->m_id         = 13;
    obj->m_methodsOut = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_FD}, .returnsType = "", .since = 0},
    };

    EXPECT_EQ(obj->call(0, -1), 0u);
    EXPECT_TRUE(obj->m_errd);
    EXPECT_TRUE(obj->m_lastSentData.empty());
}

TEST(IWireObjectMatrix, CalledClosesFdsUnlessAListenerTakesThem) {
    const std::vector<uint8_t> GOOD = {HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_END};
    const std::vector<uint8_t> BAD  = {HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_TYPE_FD, HW_MESSAGE_MAGIC_END};

    for (const bool withListener : {false, true}) {
        for (const auto& data : {GOOD, BAD}) {
            SCOPED_TRACE(::testing::Message() << "listener=" << withListener << " data=" << ::testing::PrintToString(data));
            const bool TAKEN = withListener && data == GOOD;
            auto       obj   = makeObject();
            obj->m_methodsIn = {
                SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_FD}, .returnsType = "", .since = 0},
            };
            if (withListener)
                obj->listen(0, fnToVoid(&onFd));

            CFileDescriptor fd{open("/dev/null", O_RDONLY | O_CLOEXEC)};
            const int       NUMBER = fd.get();
            g_receivedFd           = -1;
            obj->called(0, data, takeFd(fd));

            EXPECT_EQ(g_receivedFd, TAKEN ? NUMBER : -1);
            EXPECT_EQ(fcntl(NUMBER, F_GETFD) != -1, TAKEN);

            const CFileDescriptor TAKEN_FD{g_receivedFd};
        }
    }
}

TEST(IWireObjectMatrix, CalledRejectsNewIdsOutsideOfEventsThatCreateObjects) {
    auto obj         = makeObject();
    obj->m_id        = 19;
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_NEW_ID}, .returnsType = "", .since = 0},
    };
    obj->listen(0, fnToVoid(&onNoop));

    const std::array<uint8_t, 6> data = {HW_MESSAGE_MAGIC_TYPE_NEW_ID, 7, 0, 0, 0, HW_MESSAGE_MAGIC_END};
    obj->called(0, std::span<const uint8_t>{data.data(), data.size()}, {});

    EXPECT_NE(obj->m_lastErrorMsg.find("not a valid new object"), std::string::npos);
    EXPECT_TRUE(obj->m_connection.empty());
}

TEST(IWireObjectMatrix, CalledMarksDestroyedForDestructorWithoutListener) {
    auto obj         = makeObject();
    obj->m_id        = 0; // avoid concrete cast path
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {}, .returnsType = "", .since = 0, .isDestructor = true},
    };

    const std::array<uint8_t, 1> data = {HW_MESSAGE_MAGIC_END};
    obj->called(0, std::span<const uint8_t>{data.data(), data.size()}, {});

    EXPECT_TRUE(obj->m_destroyed);
}

TEST(IWireObjectMatrix, CalledMarksDestroyedForDestructorWithListener) {
    auto obj         = makeObject();
    obj->m_id        = 0; // avoid concrete cast path
    obj->m_methodsIn = {
        SMethod{.idx = 0, .params = {}, .returnsType = "", .since = 0, .isDestructor = true},
    };
    obj->listen(0, fnToVoid(&onDestructor));

    g_destructorListenerCalls = 0;

    const std::array<uint8_t, 1> data = {HW_MESSAGE_MAGIC_END};
    obj->called(0, std::span<const uint8_t>{data.data(), data.size()}, {});

    EXPECT_EQ(g_destructorListenerCalls, 1);
    EXPECT_TRUE(obj->m_destroyed);
}

TEST(IWireObjectMatrix, CalledRejectsEmbeddedNulStringsBeforeCallbackOrDestruction) {
    const std::vector<std::string> invalidStrings = {
        std::string{"\0abc", 4},
        std::string{"a\0bc", 4},
        std::string{"abc\0", 4},
    };

    for (const bool array : {false, true}) {
        for (const bool withListener : {false, true}) {
            for (const auto& value : invalidStrings) {
                // Also reject a bad array element after a valid one.
                for (size_t validPrefix = 0; validPrefix <= static_cast<size_t>(array); ++validPrefix) {
                    SCOPED_TRACE(::testing::Message() << "array=" << array << " listener=" << withListener << " prefix=" << validPrefix
                                                      << " value=" << ::testing::PrintToString(value));
                    SStringListenerState state;
                    auto                 obj = makeObject();
                    obj->setData(&state);
                    obj->m_methodsIn = {
                        SMethod{.idx = 0,
                                .params =
                                    array ? std::vector<uint8_t>{HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR} : std::vector<uint8_t>{HW_MESSAGE_MAGIC_TYPE_VARCHAR},
                                .isDestructor = true},
                    };
                    if (withListener)
                        obj->listen(0, array ? fnToVoid(&onStringArray) : fnToVoid(&onString));

                    std::vector<std::string> values(validPrefix, "valid");
                    values.emplace_back(value);
                    const auto data = makeStringArguments(array, values);
                    obj->called(0, data, {});

                    EXPECT_NE(obj->m_lastErrorMsg.find("NUL-free VARCHAR"), std::string::npos);
                    EXPECT_EQ(state.calls, 0u);
                    EXPECT_FALSE(obj->m_destroyed);
                }
            }
        }
    }
}

TEST(IWireObjectMatrix, CalledAcceptsEmptyAndNormalStrings) {
    for (const bool withListener : {false, true}) {
        for (const auto& value : {std::string{}, std::string{"hello"}, std::string(128, 'x')}) {
            SCOPED_TRACE(::testing::Message() << "listener=" << withListener << " length=" << value.size());
            SStringListenerState state;
            auto                 obj = makeObject();
            obj->setData(&state);
            obj->m_methodsIn = {
                SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_VARCHAR}, .isDestructor = true},
            };
            if (withListener)
                obj->listen(0, fnToVoid(&onString));

            const auto data = makeStringArguments(false, {value});
            obj->called(0, data, {});

            EXPECT_TRUE(obj->m_lastErrorMsg.empty());
            EXPECT_EQ(state.calls, withListener ? 1u : 0u);
            if (withListener) {
                EXPECT_EQ(state.values, std::vector<std::string>{value});
            }
            EXPECT_TRUE(obj->m_destroyed);
        }
    }
}

TEST(IWireObjectMatrix, CalledAcceptsEmptyAndNormalStringArrays) {
    const std::vector<std::vector<std::string>> cases = {
        {},
        {""},
        {"hello"},
        {"", "hello", "", std::string(128, 'x')},
    };

    for (const bool withListener : {false, true}) {
        for (const auto& values : cases) {
            SCOPED_TRACE(::testing::Message() << "listener=" << withListener << " values=" << ::testing::PrintToString(values));
            SStringListenerState state;
            auto                 obj = makeObject();
            obj->setData(&state);
            obj->m_methodsIn = {
                SMethod{.idx = 0, .params = {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR}, .isDestructor = true},
            };
            if (withListener)
                obj->listen(0, fnToVoid(&onStringArray));

            const auto data = makeStringArguments(true, values);
            obj->called(0, data, {});

            EXPECT_TRUE(obj->m_lastErrorMsg.empty());
            EXPECT_EQ(state.calls, withListener ? 1u : 0u);
            if (withListener) {
                EXPECT_EQ(state.values, values);
            }
            EXPECT_TRUE(obj->m_destroyed);
        }
    }
}

TEST(IWireObjectMatrix, CalledRejectsMalformedStringArgumentsBeforeCallbackOrDestruction) {
    struct SCase {
        bool                 array = false;
        std::vector<uint8_t> data;
    };

    const std::vector<SCase> cases = {
        {false, {}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0x80}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0x80, 0x80, 0x80, 0x80, 0}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 3, 'a', 'b'}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 'a'}},
        {false, {HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 0, HW_MESSAGE_MAGIC_END}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0x80}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0x80, 0x80, 0x80, 0x80, 0}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 0x80}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 0x80, 0x80, 0x80, 0x80, 0}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 2, 'a'}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 2, 1, 'a'}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 2, 1, 'a', 0x80}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 2, 1, 'a', 2, 'b'}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 0}},
        {true, {HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR, 1, 1, 'a'}},
    };

    for (const bool withListener : {false, true}) {
        for (const auto& [array, data] : cases) {
            SCOPED_TRACE(::testing::Message() << "listener=" << withListener << " data=" << ::testing::PrintToString(data));
            SStringListenerState state;
            auto                 obj = makeObject();
            obj->setData(&state);
            obj->m_methodsIn = {
                SMethod{.idx    = 0,
                        .params = array ? std::vector<uint8_t>{HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_VARCHAR} : std::vector<uint8_t>{HW_MESSAGE_MAGIC_TYPE_VARCHAR},
                        .isDestructor = true},
            };
            if (withListener)
                obj->listen(0, array ? fnToVoid(&onStringArray) : fnToVoid(&onString));

            obj->called(0, data, {});

            EXPECT_FALSE(obj->m_lastErrorMsg.empty());
            EXPECT_EQ(state.calls, 0u);
            EXPECT_FALSE(obj->m_destroyed);
        }
    }
}

TEST(IWireObjectMatrix, CallEncodesObjectArguments) {
    auto obj          = makeObject();
    obj->m_id         = 5;
    obj->m_methodsOut = OBJECT_METHODS;

    const auto CHILD = addConnectionObject(obj, 9);
    const auto OTHER = addConnectionObject(obj, 10);

    // objects of other protocols are fine, as long as they are the right type
    OTHER->m_protocolName = "other_protocol";

    std::array<IObject*, 2> array = {OTHER.get(), nullptr};
    EXPECT_EQ(obj->call(0, CHILD.get(), array.data(), sc<uint32_t>(array.size())), 0u);
    EXPECT_FALSE(obj->m_errd);

    // generic message header, then the arguments
    ASSERT_GT(obj->m_lastSentData.size(), 11u);
    EXPECT_EQ(std::vector<uint8_t>(obj->m_lastSentData.begin() + 11, obj->m_lastSentData.end()), objectsData(9, {10, 0}));
}

TEST(IWireObjectMatrix, CallRefusesObjectArgumentsItCantSend) {
    const auto DIFFERENT_CONNECTION = makeObject();
    const auto STRANGER             = addConnectionObject(DIFFERENT_CONNECTION, 9);

    for (const auto& problem : {"null", "destroyed", "wrong type", "different connection"}) {
        SCOPED_TRACE(problem);
        auto obj          = makeObject();
        obj->m_id         = 5;
        obj->m_methodsOut = OBJECT_METHODS;

        auto     child  = addConnectionObject(obj, 9, std::string_view{problem} == "wrong type" ? "toy" : "child");
        IObject* object = child.get();

        if (std::string_view{problem} == "null")
            object = nullptr;
        else if (std::string_view{problem} == "destroyed")
            child->m_destroyed = true;
        else if (std::string_view{problem} == "different connection")
            object = STRANGER.get();

        EXPECT_EQ(obj->call(0, object, nullptr, 0u), 0u);
        EXPECT_TRUE(obj->m_lastSentData.empty());
        EXPECT_FALSE(obj->m_errd);
    }
}

TEST(IWireObjectMatrix, CalledResolvesObjectArguments) {
    SObjectListenerState state;
    auto                 obj = makeObject();
    obj->m_methodsIn         = OBJECT_METHODS;
    obj->setData(&state);
    obj->listen(0, fnToVoid(&onObjects));

    const auto CHILD = addConnectionObject(obj, 9);
    const auto OTHER = addConnectionObject(obj, 10);

    obj->called(0, objectsData(9, {10, 0, 9}), {});

    EXPECT_TRUE(obj->m_lastErrorMsg.empty());
    ASSERT_EQ(state.calls, 1u);
    EXPECT_EQ(state.object, CHILD.get());
    EXPECT_EQ(state.array, (std::vector<IObject*>{OTHER.get(), nullptr, CHILD.get()}));
}

TEST(IWireObjectMatrix, CalledRejectsBadObjectArguments) {
    const std::vector<std::pair<std::string, std::vector<uint8_t>>> cases = {
        {"null", objectsData(0, {})},
        {"unknown", objectsData(11, {})},
        {"wrong type", objectsData(10, {})},
        {"unknown in an array", objectsData(9, {11})},
        {"wrong type in an array", objectsData(9, {10})},
        {"truncated array", {HW_MESSAGE_MAGIC_TYPE_OBJECT, 9, 0, 0, 0, HW_MESSAGE_MAGIC_TYPE_ARRAY, HW_MESSAGE_MAGIC_TYPE_OBJECT, 1, 9, 0}},
    };

    for (const auto& [name, data] : cases) {
        SCOPED_TRACE(name);
        SObjectListenerState state;
        auto                 obj = makeObject();
        obj->m_methodsIn         = OBJECT_METHODS;
        obj->setData(&state);
        obj->listen(0, fnToVoid(&onObjects));

        addConnectionObject(obj, 9);
        addConnectionObject(obj, 10, "toy");

        obj->called(0, data, {});

        EXPECT_FALSE(obj->m_lastErrorMsg.empty());
        EXPECT_EQ(state.calls, 0u);
    }
}

TEST(IWireObjectMatrix, CalledHandlesDestroyedObjectArguments) {
    for (const bool isServer : {true, false}) {
        SCOPED_TRACE(isServer ? "server" : "client");
        SObjectListenerState state;
        auto                 obj = makeObject(isServer);
        obj->m_methodsIn         = OBJECT_METHODS;
        obj->setData(&state);
        obj->listen(0, fnToVoid(&onObjects));

        const auto CHILD   = addConnectionObject(obj, 9);
        CHILD->m_destroyed = true;

        obj->called(0, objectsData(9, {}), {});
        EXPECT_TRUE(obj->m_lastErrorMsg.empty());

        // the server can't make sense of it anymore, but an event still means something to the client
        if (isServer) {
            EXPECT_EQ(state.calls, 0u);
            continue;
        }

        ASSERT_EQ(state.calls, 1u);
        EXPECT_EQ(state.object, nullptr);
    }
}

TEST(IWireObjectMatrix, CalledCreatesTheReturnedObject) {
    for (const bool withListener : {true, false}) {
        SCOPED_TRACE(withListener ? "listener" : "no listener");
        SCreatedListenerState state;
        auto                  obj = makeObject();
        obj->m_methodsIn          = CREATING_METHODS;
        obj->setData(&state);
        if (withListener)
            obj->listen(0, fnToVoid(&onCreated));

        obj->called(0, creatingData(7), {});

        EXPECT_TRUE(obj->m_lastErrorMsg.empty());
        ASSERT_EQ(obj->m_connection.size(), 1u);
        EXPECT_EQ(obj->m_connection.front()->m_id, 7u);
        EXPECT_EQ(obj->m_connection.front()->m_spec->objectName(), "child");
        EXPECT_EQ(state.calls, withListener ? 1u : 0u);
        EXPECT_EQ(state.created, withListener ? obj->m_connection.front().get() : nullptr);
    }
}

TEST(IWireObjectMatrix, CalledRejectsInvalidNewIds) {
    for (const auto& [name, id] : std::vector<std::pair<std::string, uint32_t>>{{"zero", 0}, {"alive", 9}, {"destroyed", 10}}) {
        SCOPED_TRACE(name);
        SCreatedListenerState state;
        auto                  obj = makeObject();
        obj->m_methodsIn          = CREATING_METHODS;
        obj->setData(&state);
        obj->listen(0, fnToVoid(&onCreated));

        addConnectionObject(obj, 9);
        addConnectionObject(obj, 10)->m_destroyed = true;

        obj->called(0, creatingData(id), {});

        EXPECT_FALSE(obj->m_lastErrorMsg.empty());
        EXPECT_EQ(state.calls, 0u);
        EXPECT_EQ(obj->m_connection.size(), 2u);
    }
}

TEST(IWireObjectMatrix, DestroyedObjectsStillCreateTheReturnedObject) {
    SCreatedListenerState state;
    auto                  obj = makeObject();
    obj->m_methodsIn          = CREATING_METHODS;
    obj->m_destroyed          = true;
    obj->setData(&state);
    obj->listen(0, fnToVoid(&onCreated));

    // the server will talk to it, so the client has to know about it
    obj->called(0, creatingData(7), {});

    EXPECT_EQ(state.calls, 0u);
    ASSERT_EQ(obj->m_connection.size(), 1u);
    EXPECT_EQ(obj->m_connection.front()->m_id, 7u);
}
