#include "IWireObject.hpp"

#include "../../Macros.hpp"
#include "../../helpers/Log.hpp"
#include "../../helpers/FFI.hpp"
#include "../../helpers/Defines.hpp"
#include "../client/ClientObject.hpp"
#include "../server/ServerObject.hpp"
#include "../message/MessageType.hpp"
#include "../message/MessageParser.hpp"
#include "../message/MessageMagic.hpp"
#include "../message/messages/GenericProtocolMessage.hpp"
#include <hyprwire/core/types/MessageMagic.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>

#include <algorithm>
#include <cstdarg>
#include <cstring>
#include <string_view>
#include <fcntl.h>
#include <ffi.h>

using namespace Hyprwire;
using namespace Hyprutils::OS;
using namespace Hyprutils::Utils;

namespace {
    // acknowledge: whether the client has to be told that the object is gone
    void destroyIfNeeded(Hyprwire::IWireObject* obj, const Hyprwire::SMethod& method, bool acknowledge = true) {
        if (!method.isDestructor)
            return;

        obj->m_destroyed = true;

        const auto id = obj->m_id;
        if (id == 0)
            return;

        if (obj->server()) {
            auto serverObj = reinterpret_cast<Hyprwire::CServerObject*>(obj);
            if (serverObj->m_client)
                serverObj->m_client->destroyObject(id, acknowledge);
            return;
        }

        auto clientObj = reinterpret_cast<Hyprwire::CClientObject*>(obj);
        if (clientObj->m_client)
            clientObj->m_client->destroyObject(id);
    }
}

static std::pair<size_t, size_t> parseArgumentLength(const std::span<const uint8_t>& data) {
    const auto [length, bytes] = g_messageParser->parseVarInt(data);
    if (!bytes || (data[bytes - 1] & 0x80))
        return {0, 0};

    return {length, bytes};
}

static size_t validatedStringLength(const std::span<const uint8_t>& data) {
    const auto [length, bytes] = parseArgumentLength(data);
    if (!bytes || length > data.size() - bytes)
        return 0;

    if (std::ranges::contains(data.subspan(bytes, length), uint8_t{0}))
        return 0;

    return bytes + length;
}

IWireObject::~IWireObject() = default;

std::optional<IWireObject*> IWireObject::sendableObject(IObject* object, const SObjectArgument& arg) {
    if (!object) {
        if (arg.allowNull)
            return nullptr;

        Debug::log(ERR, "object {}: null passed for an object argument of type {} that can't be null", m_id, arg.interface);
        return std::nullopt;
    }

    const auto WIRE = sc<IWireObject*>(object);

    if (WIRE->m_destroyed) {
        Debug::log(ERR, "object {}: destroyed object {} passed as an argument", m_id, WIRE->m_id);
        return std::nullopt;
    }

    if (!onConnection(WIRE)) {
        Debug::log(ERR, "object {}: object {} passed as an argument belongs to a different connection", m_id, WIRE->m_id);
        return std::nullopt;
    }

    if (WIRE->m_spec->objectName() != arg.interface) {
        Debug::log(ERR, "object {}: object {} passed as an argument is a {}, but should be a {}", m_id, WIRE->m_id, WIRE->m_spec->objectName(), arg.interface);
        return std::nullopt;
    }

    return WIRE;
}

IWireObject::eReceivedObject IWireObject::receivedObject(uint32_t id, const SObjectArgument& arg, SP<IWireObject>& object, std::string& error) {
    object.reset();

    if (!id) {
        if (arg.allowNull)
            return RECEIVED_OBJECT_OK;

        error = std::format("null object of type {} that can't be null", arg.interface);
        return RECEIVED_OBJECT_REJECT_CALL;
    }

    object = objectById(id);

    if (!object) {
        error = std::format("unknown object {}", id);
        return RECEIVED_OBJECT_REJECT_CALL;
    }

    if (object->m_spec->objectName() != arg.interface) {
        error = std::format("object {} is a {}, but should be a {}", id, object->m_spec->objectName(), arg.interface);
        return RECEIVED_OBJECT_REJECT_CALL;
    }

    if (!object->m_destroyed)
        return RECEIVED_OBJECT_OK;

    // the server destroyed it, but the client didn't know when it sent this
    if (server())
        return RECEIVED_OBJECT_DROP_CALL;

    // the client destroyed it, the event is still meaningful without it
    object.reset();
    return RECEIVED_OBJECT_OK;
}

uint32_t IWireObject::call(uint32_t id, ...) {
    // the peer forgets about it, or already has
    if (m_destroyed) {
        TRACE(Debug::log(TRACE, "ignoring call of method {} on destroyed object {}", id, m_id));
        return 0;
    }

    const auto METHODS = methodsOut();
    if (METHODS.size() <= id) {
        const auto MSG = std::format("core protocol error: invalid method {} for object {}", id, m_id);
        Debug::log(ERR, "core protocol error: {}", MSG);
        error(m_id, MSG);
        return 0;
    }

    va_list va;
    va_start(va, id);

    const auto& method = METHODS.at(id);
    const auto  params = method.params;

    if (method.since > m_version) {
        const auto MSG = std::format("method {} since {} but has {}", id, method.since, m_version);
        Debug::log(ERR, "core protocol error: {}", MSG);
        error(m_id, MSG);
        return 0;
    }

    // encode the message
    std::vector<uint8_t>         data;
    std::vector<CFileDescriptor> fds;
    data.emplace_back(HW_MESSAGE_TYPE_GENERIC_PROTOCOL_MESSAGE);
    data.emplace_back(HW_MESSAGE_MAGIC_TYPE_OBJECT);

    data.resize(data.size() + 4);
    std::memcpy(&data[data.size() - 4], &m_id, sizeof(m_id));

    data.emplace_back(HW_MESSAGE_MAGIC_TYPE_UINT);

    data.resize(data.size() + 4);
    std::memcpy(&data[data.size() - 4], &id, sizeof(id));

    size_t returnSeq = 0, newIdOffset = 0;

    // the id is only picked once the message is known to be sendable
    if (!method.returnsType.empty() && server()) {
        data.emplace_back(HW_MESSAGE_MAGIC_TYPE_NEW_ID);
        data.resize(data.size() + 4);
        newIdOffset = data.size() - 4;
    }

    if (!method.returnsType.empty() && !server()) {
        if (Env::isTrace()) {
            auto selfClient = reinterpretPointerCast<CClientObject>(m_self.lock());
            TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -- call {}: returnsType has {}", selfClient->m_client->m_fd.get(), steadyMillis(), id, method.returnsType));
        }

        data.emplace_back(HW_MESSAGE_MAGIC_TYPE_SEQ);

        data.resize(data.size() + 4);
        auto     selfClient = reinterpretPointerCast<CClientObject>(m_self.lock());
        uint32_t seqVal     = ++selfClient->m_client->m_seq;
        std::memcpy(&data[data.size() - 4], &seqVal, sizeof(seqVal));
        returnSeq = selfClient->m_client->m_seq;
    }

    size_t                         objectNo = 0;
    std::vector<SObjectDependency> dependencies;

    // writes the id of an object argument, which might not be known yet
    const auto writeObject = [&](IWireObject* object) {
        data.resize(data.size() + 4);

        const uint32_t ID = object ? object->m_id : 0;
        std::memcpy(&data[data.size() - 4], &ID, sizeof(ID));

        if (object && !ID)
            dependencies.emplace_back(SObjectDependency{.seq = object->m_seq, .offset = data.size() - 4});
    };

    for (size_t i = 0; i < params.size(); ++i) {
        switch (sc<eMessageMagic>(params.at(i))) {
            case HW_MESSAGE_MAGIC_TYPE_UINT: {
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_UINT);
                data.resize(data.size() + 4);
                uint32_t val = va_arg(va, uint32_t);
                std::memcpy(&data[data.size() - 4], &val, sizeof(val));
                break;
            }

            case HW_MESSAGE_MAGIC_TYPE_INT: {
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_INT);
                data.resize(data.size() + 4);
                int32_t val = va_arg(va, int32_t);
                std::memcpy(&data[data.size() - 4], &val, sizeof(val));
                break;
            }

            case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                if (method.objectArgs.size() <= objectNo) {
                    Debug::log(ERR, "method {} for object {} has no spec for its object argument", id, m_id);
                    return 0;
                }

                const auto OBJECT = sendableObject(va_arg(va, IObject*), method.objectArgs.at(objectNo++));
                if (!OBJECT)
                    return 0;

                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_OBJECT);
                writeObject(*OBJECT);
                break;
            }

            case HW_MESSAGE_MAGIC_TYPE_F32: {
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_F32);
                data.resize(data.size() + 4);
                float val = va_arg(va, double);
                std::memcpy(&data[data.size() - 4], &val, sizeof(val));
                break;
            }

            case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_VARCHAR);
                auto str = va_arg(va, const char*);
                data.append_range(g_messageParser->encodeVarInt(std::string_view(str).size()));
                data.append_range(std::string_view(str));
                break;
            }

            case HW_MESSAGE_MAGIC_TYPE_ARRAY: {
                const auto arrType = sc<eMessageMagic>(params.at(++i));
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_ARRAY);
                data.emplace_back(arrType);

                auto arrayData = va_arg(va, void*);
                auto arrayLen  = va_arg(va, uint32_t);

                if (arrayLen > HYPRWIRE_MAX_ARRAY_LENGTH) {
                    Debug::log(ERR, "core protocol error: array of {} elements exceeds max array size of {}", arrayLen, HYPRWIRE_MAX_ARRAY_LENGTH);
                    errd();
                    return 0;
                }

                data.append_range(g_messageParser->encodeVarInt(arrayLen));

                switch (arrType) {
                    case HW_MESSAGE_MAGIC_TYPE_UINT:
                    case HW_MESSAGE_MAGIC_TYPE_INT:
                    case HW_MESSAGE_MAGIC_TYPE_F32: {
                        for (size_t j = 0; j < arrayLen; ++j) {
                            data.resize(data.size() + 4);
                            uint32_t val = rc<uint32_t*>(arrayData)[j];
                            std::memcpy(&data[data.size() - 4], &val, sizeof(val));
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                        if (method.objectArgs.size() <= objectNo) {
                            Debug::log(ERR, "method {} for object {} has no spec for its object array argument", id, m_id);
                            return 0;
                        }

                        const auto& ARG = method.objectArgs.at(objectNo++);
                        for (size_t j = 0; j < arrayLen; ++j) {
                            const auto OBJECT = sendableObject(rc<IObject**>(arrayData)[j], ARG);
                            if (!OBJECT)
                                return 0;

                            writeObject(*OBJECT);
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_FD: {
                        for (size_t j = 0; j < arrayLen; ++j) {
                            fds.emplace_back(fcntl(rc<int32_t*>(arrayData)[j], F_DUPFD_CLOEXEC, 0));
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                        for (size_t i = 0; i < arrayLen; ++i) {
                            const char* element = rc<const char**>(arrayData)[i];
                            data.append_range(g_messageParser->encodeVarInt(std::string_view(element).size()));
                            data.append_range(std::string_view(element));
                        }
                        break;
                    }
                    default: {
                        Debug::log(ERR, "core protocol error: failed marshaling array type");
                        errd();
                        return 0;
                    }
                }

                break;
            }

            case HW_MESSAGE_MAGIC_TYPE_FD: {
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_FD);

                // the message might be sent later, so it needs its own
                fds.emplace_back(fcntl(va_arg(va, int32_t), F_DUPFD_CLOEXEC, 0));
                break;
            }

            default: break;
        }
    }

    data.emplace_back(HW_MESSAGE_MAGIC_END);

    if (!std::ranges::all_of(fds, &CFileDescriptor::isValid)) {
        Debug::log(ERR, "core protocol error: method {} for object {} was called with an invalid fd", id, m_id);
        errd();
        return 0;
    }

    SP<IWireObject> returned;
    if (newIdOffset) {
        returned = allocateReturnedObject(method.returnsType);
        if (!returned) {
            Debug::log(ERR, "method {} for object {}: couldn't create the {} it returns", id, m_id, method.returnsType);
            return 0;
        }

        std::memcpy(&data[newIdOffset], &returned->m_id, sizeof(uint32_t));
    }

    if (method.isDestructor)
        m_destroyed = true;

    auto msg           = CGenericProtocolMessage(std::move(data), std::move(fds));
    msg.m_dependencies = std::move(dependencies);

    // we don't know our own id yet either
    if (!m_id && !server())
        msg.m_dependencies.emplace_back(SObjectDependency{.seq = m_seq, .offset = CGenericProtocolMessage::OBJECT_ID_OFFSET});

    sendCall(std::move(msg));

    if (returned)
        return returned->m_id;

    if (!returnSeq)
        return 0;

    // we are a client
    auto selfClient = reinterpretPointerCast<CClientObject>(m_self.lock());
    selfClient->m_client->makeObject(m_protocolName, method.returnsType, m_version, returnSeq);
    return returnSeq;
}

void IWireObject::sendCall(CGenericProtocolMessage&& msg) {
    sendMessage(msg);
}

SP<IWireObject> IWireObject::allocateReturnedObject(const std::string& object) {
    return nullptr;
}

SP<IWireObject> IWireObject::adoptReturnedObject(const std::string& object, uint32_t id) {
    return nullptr;
}

void IWireObject::listen(uint32_t id, void* fn) {
    if (m_listeners.size() <= id)
        m_listeners.resize(id + 1);

    m_listeners.at(id) = fn;
}

void IWireObject::rejectCall(const std::string& reason) {
    Debug::log(ERR, "core protocol error: {}", reason);
    error(m_id, reason);
    errd();
}

void IWireObject::called(uint32_t id, const std::span<const uint8_t>& data, std::vector<CFileDescriptor> fds) {
    const auto METHODS = methodsIn();

    // messages might still be in flight when the other side learns that an object is destroyed
    if (m_destroyed) {
        TRACE(Debug::log(TRACE, "ignoring method {} called on destroyed object {}", id, m_id));

        if (METHODS.size() <= id)
            return;

        // what it creates exists anyway, and the server will talk to it
        if (!server() && !METHODS.at(id).returnsType.empty() && data.size() >= 5 && data[0] == HW_MESSAGE_MAGIC_TYPE_NEW_ID) {
            uint32_t newId = 0;
            std::memcpy(&newId, &data[1], sizeof(newId));
            if (newId && !objectById(newId))
                adoptReturnedObject(METHODS.at(id).returnsType, newId);
        }

        // both sides are done with it, there is nothing to acknowledge
        destroyIfNeeded(this, METHODS.at(id), false);
        return;
    }

    if (METHODS.size() <= id) {
        rejectCall(std::format("invalid method {} for object {}", id, m_id));
        return;
    }

    const auto& method = METHODS.at(id);

    std::vector<uint8_t> params;

    // the client picks the seq of what it asks for, the server the id of what it creates
    if (!method.returnsType.empty())
        params.emplace_back(server() ? HW_MESSAGE_MAGIC_TYPE_SEQ : HW_MESSAGE_MAGIC_TYPE_NEW_ID);

    params.append_range(method.params);

    if (method.since > m_version) {
        rejectCall(std::format("method {} since {} but has {}", id, method.since, m_version));
        return;
    }

    // objects passed as arguments, in order. Kept alive until the listener returns
    std::vector<SP<IWireObject>> objects;
    size_t                       objectNo = 0; // index into method.objectArgs
    bool                         dropCall = false;
    uint32_t                     newId    = 0;

    const auto                   resolveObject = [&](uint32_t objectId, const SObjectArgument& arg) {
        SP<IWireObject> object;
        std::string     error;

        switch (receivedObject(objectId, arg, object, error)) {
            case RECEIVED_OBJECT_REJECT_CALL: rejectCall(std::format("method {}: {}", id, error)); return false;
            case RECEIVED_OBJECT_DROP_CALL: dropCall = true; break;
            case RECEIVED_OBJECT_OK: break;
        }

        objects.emplace_back(std::move(object));
        return true;
    };

    std::vector<ffi_type*> ffiTypes = {&ffi_type_pointer};
    size_t                 dataI    = 0;
    for (size_t i = 0; i < params.size(); ++i) {
        if (dataI >= data.size()) {
            rejectCall(std::format("method {} param idx {} is truncated", id, i));
            return;
        }

        const auto PARAM      = sc<eMessageMagic>(params.at(i));
        const auto WIRE_PARAM = sc<eMessageMagic>(data[dataI]);

        if (PARAM != WIRE_PARAM) {
            // raise protocol error
            rejectCall(std::format("method {} param idx {} should be {} but was {}", id, i, magicToString(PARAM), magicToString(WIRE_PARAM)));
            return;
        }

        auto ffiType = FFI::ffiTypeFrom(PARAM);
        ffiTypes.emplace_back(ffiType);

        switch (PARAM) {
            case HW_MESSAGE_MAGIC_END: ++i; break; // BUG if this happens or malformed message
            case HW_MESSAGE_MAGIC_TYPE_FD: dataI++; break;
            case HW_MESSAGE_MAGIC_TYPE_UINT:
            case HW_MESSAGE_MAGIC_TYPE_F32:
            case HW_MESSAGE_MAGIC_TYPE_INT:
            case HW_MESSAGE_MAGIC_TYPE_SEQ: dataI += 5; break;
            case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                if (data.size() - dataI < 5 || method.objectArgs.size() <= objectNo) {
                    rejectCall(std::format("method {} param idx {} is not a valid object", id, i));
                    return;
                }

                uint32_t objectId = 0;
                std::memcpy(&objectId, &data[dataI + 1], sizeof(objectId));
                if (!resolveObject(objectId, method.objectArgs.at(objectNo++)))
                    return;

                dataI += 5;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                const auto length = validatedStringLength(data.subspan(dataI + 1));
                if (!length) {
                    rejectCall(std::format("method {} param idx {} is not a complete NUL-free VARCHAR", id, i));
                    return;
                }

                dataI += length + 1;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_ARRAY: {
                if (data.size() - dataI < 3) {
                    rejectCall("failed demarshaling array message");
                    return;
                }

                const auto arrType  = sc<eMessageMagic>(params.at(++i));
                const auto wireType = sc<eMessageMagic>(data[dataI + 1]);

                if (arrType != wireType) {
                    // raise protocol error
                    rejectCall(std::format("method {} param idx {} should be array of {} but was array of {}", id, i, magicToString(arrType), magicToString(wireType)));
                    return;
                }

                const auto [arrLen, lenLen] = parseArgumentLength(data.subspan(dataI + 2));
                if (!lenLen) {
                    rejectCall("failed demarshaling array message");
                    return;
                }

                size_t arrMessageLen = 2 + lenLen;

                if (arrLen > HYPRWIRE_MAX_ARRAY_LENGTH) {
                    // raise protocol error
                    rejectCall(std::format("method {} param idx {} max array size of {} exceeded", id, i, HYPRWIRE_MAX_ARRAY_LENGTH));
                    return;
                }

                ffiTypes.emplace_back(FFI::ffiTypeFrom(HW_MESSAGE_MAGIC_TYPE_UINT /* length */));

                switch (arrType) {
                    case HW_MESSAGE_MAGIC_TYPE_UINT:
                    case HW_MESSAGE_MAGIC_TYPE_F32:
                    case HW_MESSAGE_MAGIC_TYPE_INT:
                    case HW_MESSAGE_MAGIC_TYPE_SEQ: {
                        arrMessageLen += 4 * arrLen;
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                        // all elements share one spec, and each one is resolved
                        if (data.size() - dataI < arrMessageLen + 4 * arrLen || method.objectArgs.size() <= objectNo) {
                            rejectCall(std::format("method {} param idx {} is not a valid object array", id, i));
                            return;
                        }

                        const auto& ARG = method.objectArgs.at(objectNo++);
                        for (size_t j = 0; j < arrLen; ++j) {
                            uint32_t objectId = 0;
                            std::memcpy(&objectId, &data[dataI + arrMessageLen], sizeof(objectId));
                            if (!resolveObject(objectId, ARG))
                                return;

                            arrMessageLen += 4;
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                        for (size_t j = 0; j < arrLen; ++j) {
                            const auto length = validatedStringLength(data.subspan(dataI + arrMessageLen));
                            if (!length) {
                                rejectCall(std::format("method {} param idx {} array element {} is not a complete NUL-free VARCHAR", id, i, j));
                                return;
                            }

                            arrMessageLen += length;
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_FD: {
                        break;
                    }
                    default: {
                        rejectCall("failed demarshaling array message");
                        return;
                    }
                }

                dataI += arrMessageLen;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_NEW_ID: {
                // only ever the first argument of an event that creates an object
                if (i != 0 || server() || method.returnsType.empty() || data.size() - dataI < 5) {
                    rejectCall(std::format("method {} param idx {} is not a valid new object", id, i));
                    return;
                }

                std::memcpy(&newId, &data[dataI + 1], sizeof(newId));
                if (!newId || objectById(newId)) {
                    rejectCall(std::format("method {} creates object {}, which is invalid or already exists", id, newId));
                    return;
                }

                dataI += 5;
                break;
            }
        }
    }

    if (dataI >= data.size() || data[dataI] != HW_MESSAGE_MAGIC_END) {
        rejectCall(std::format("method {} has missing end marker or unexpected arguments", id));
        return;
    }

    // it references an object the server destroyed, so there is nothing left to do but clean up
    if (dropCall) {
        TRACE(Debug::log(TRACE, "ignoring method {} on object {}: it references a destroyed object", id, m_id));
        destroyIfNeeded(this, method);
        return;
    }

    // it exists from now on, even if nobody listens
    SP<IWireObject> returned;
    if (newId) {
        returned = adoptReturnedObject(method.returnsType, newId);
        if (!returned) {
            rejectCall(std::format("method {} creates an unknown {}", id, method.returnsType));
            return;
        }
    }

    if (m_listeners.size() <= id || m_listeners.at(id) == nullptr) {
        destroyIfNeeded(this, method);
        return;
    }

    ffi_cif cif;
    if (ffi_prep_cif(&cif, FFI_DEFAULT_ABI, ffiTypes.size(), &ffi_type_void, ffiTypes.data())) {
        Debug::log(ERR, "core protocol error: ffi failed");
        errd();
        return;
    }

    std::vector<void*> avalues, otherBuffers;
    avalues.reserve(ffiTypes.size());
    std::vector<SP<std::string>> strings;

    auto                         ptrBuf = malloc(sizeof(IObject*));
    avalues.emplace_back(ptrBuf);
    *rc<IObject**>(ptrBuf) = m_self.get();

    size_t      fdNo = 0, objectI = 0;

    CScopeGuard x([&] {
        for (const auto& v : avalues) {
            free(v);
        }
        for (const auto& v : otherBuffers) {
            free(v);
        }
    });

    for (size_t i = 0; i < data.size(); ++i) {
        void*      buf   = nullptr;
        const auto PARAM = sc<eMessageMagic>(data[i]);
        // FIXME: add type checking

        if (PARAM == HW_MESSAGE_MAGIC_END)
            break;

        switch (PARAM) {
            case HW_MESSAGE_MAGIC_END: break;
            case HW_MESSAGE_MAGIC_TYPE_UINT: {
                buf = malloc(sizeof(uint32_t));
                std::memcpy(buf, &data[i + 1], sizeof(uint32_t));
                i += 4;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_F32: {
                buf = malloc(sizeof(float));
                std::memcpy(buf, &data[i + 1], sizeof(float));
                i += 4;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_INT: {
                buf = malloc(sizeof(int32_t));
                std::memcpy(buf, &data[i + 1], sizeof(int32_t));
                i += 4;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                buf                 = malloc(sizeof(IObject*));
                *rc<IObject**>(buf) = objects.at(objectI++).get();
                i += 4;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_SEQ: {
                buf = malloc(sizeof(uint32_t));
                std::memcpy(buf, &data[i + 1], sizeof(uint32_t));
                i += 4;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                auto [strLen, len]     = g_messageParser->parseVarInt(std::span<const uint8_t>{&data[i + 1], data.size() - i - 1});
                buf                    = malloc(sizeof(const char*));
                auto& str              = strings.emplace_back(makeShared<std::string>(std::string_view{rc<const char*>(&data[i + len + 1]), strLen}));
                *rc<const char**>(buf) = str->c_str();
                i += strLen + len;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_ARRAY: {
                const auto arrType    = sc<eMessageMagic>(data[i + 1]);
                auto [arrLen, lenLen] = g_messageParser->parseVarInt(data.subspan(i + 2));
                size_t arrMessageLen  = 2 + lenLen;

                switch (arrType) {
                    case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                        auto dataPtr  = rc<IObject**>(malloc(sizeof(IObject*) * (arrLen == 0 ? 1 : arrLen)));
                        auto dataSlot = rc<IObject***>(malloc(sizeof(IObject***)));
                        auto sizeSlot = rc<uint32_t*>(malloc(sizeof(uint32_t)));

                        *dataSlot = dataPtr;
                        *sizeSlot = arrLen;

                        avalues.emplace_back(dataSlot);
                        avalues.emplace_back(sizeSlot);
                        otherBuffers.emplace_back(dataPtr);

                        for (size_t j = 0; j < arrLen; ++j) {
                            dataPtr[j] = objects.at(objectI++).get();
                            arrMessageLen += 4;
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_UINT:
                    case HW_MESSAGE_MAGIC_TYPE_F32:
                    case HW_MESSAGE_MAGIC_TYPE_INT:
                    case HW_MESSAGE_MAGIC_TYPE_SEQ: {
                        auto dataPtr  = rc<uint32_t*>(malloc(sizeof(uint32_t) * (arrLen == 0 ? 1 : arrLen)));
                        auto dataSlot = rc<uint32_t**>(malloc(sizeof(uint32_t**)));
                        auto sizeSlot = rc<uint32_t*>(malloc(sizeof(uint32_t)));

                        *dataSlot = dataPtr;
                        *sizeSlot = arrLen;

                        avalues.emplace_back(dataSlot);
                        avalues.emplace_back(sizeSlot);
                        otherBuffers.emplace_back(dataPtr);

                        for (size_t j = 0; j < arrLen; ++j) {
                            std::memcpy(&dataPtr[j], &data[i + arrMessageLen], sizeof(uint32_t));
                            arrMessageLen += 4;
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                        auto dataPtr  = rc<const char**>(malloc(sizeof(const char*) * (arrLen == 0 ? 1 : arrLen)));
                        auto dataSlot = rc<const char***>(malloc(sizeof(const char***)));
                        auto sizeSlot = rc<uint32_t*>(malloc(sizeof(uint32_t)));

                        *dataSlot = dataPtr;
                        *sizeSlot = arrLen;

                        avalues.emplace_back(dataSlot);
                        avalues.emplace_back(sizeSlot);
                        otherBuffers.emplace_back(dataPtr);

                        for (size_t j = 0; j < arrLen; ++j) {
                            auto [strLen, strlenLen] = g_messageParser->parseVarInt(data.subspan(i + arrMessageLen));
                            auto& str  = strings.emplace_back(makeShared<std::string>(std::string_view{rc<const char*>(&data[i + arrMessageLen + strlenLen]), strLen}));
                            dataPtr[j] = str->c_str();
                            arrMessageLen += strlenLen + strLen;
                        }
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_FD: {
                        auto dataPtr  = rc<int32_t*>(malloc(sizeof(int32_t) * (arrLen == 0 ? 1 : arrLen)));
                        auto dataSlot = rc<int32_t**>(malloc(sizeof(int32_t**)));
                        auto sizeSlot = rc<uint32_t*>(malloc(sizeof(uint32_t)));

                        *dataSlot = dataPtr;
                        *sizeSlot = arrLen;

                        avalues.emplace_back(dataSlot);
                        avalues.emplace_back(sizeSlot);
                        otherBuffers.emplace_back(dataPtr);

                        for (size_t j = 0; j < arrLen; ++j) {
                            dataPtr[j] = fds.at(fdNo++).get();
                        }

                        break;
                    }
                    default: {
                        rejectCall("failed demarshaling array message");
                        return;
                    }
                }

                i += arrMessageLen - 1 /* for loop does ++i*/;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_NEW_ID: {
                buf                 = malloc(sizeof(IObject*));
                *rc<IObject**>(buf) = returned.get();
                i += 4;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_FD: {
                buf                = malloc(sizeof(int32_t));
                *rc<int32_t*>(buf) = fds.at(fdNo++).get();
                break;
            }
        }
        if (buf)
            avalues.emplace_back(buf);
    }

    // the listener owns them from here
    for (auto& fd : fds) {
        fd.take();
    }

    auto fptr = reinterpret_cast<void (*)()>(m_listeners.at(id));
    ffi_call(&cif, fptr, nullptr, avalues.data());

    destroyIfNeeded(this, method);
}
