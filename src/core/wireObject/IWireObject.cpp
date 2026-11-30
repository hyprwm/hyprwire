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
    void destroyIfNeeded(Hyprwire::IWireObject* obj, const Hyprwire::SMethod& method) {
        if (!method.isDestructor)
            return;

        obj->m_destroyed = true;

        const auto id = obj->m_id;
        if (id == 0)
            return;

        if (obj->server()) {
            auto serverObj = reinterpret_cast<Hyprwire::CServerObject*>(obj);
            if (serverObj->m_client)
                serverObj->m_client->destroyObject(id);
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

uint32_t IWireObject::call(uint32_t id, ...) {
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

    if (!method.returnsType.empty() && server()) {
        const auto MSG = std::format("invalid method spec {} for object {} -> server cannot call returnsType methods", id, m_id);
        Debug::log(ERR, "core protocol error: {}", MSG);
        error(m_id, MSG);
        return 0;
    }

    if (method.isDestructor)
        m_destroyed = true;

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

    size_t returnSeq = 0;

    if (!method.returnsType.empty()) {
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
                data.emplace_back(HW_MESSAGE_MAGIC_TYPE_OBJECT);
                data.resize(data.size() + 4);
                uint32_t val = va_arg(va, uint32_t);
                std::memcpy(&data[data.size() - 4], &val, sizeof(val));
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
                    case HW_MESSAGE_MAGIC_TYPE_F32:
                    case HW_MESSAGE_MAGIC_TYPE_OBJECT: {
                        for (size_t j = 0; j < arrayLen; ++j) {
                            data.resize(data.size() + 4);
                            uint32_t val = rc<uint32_t*>(arrayData)[j];
                            std::memcpy(&data[data.size() - 4], &val, sizeof(val));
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

    auto msg = CGenericProtocolMessage(std::move(data), std::move(fds));

    if (!m_id && !server()) {
        auto selfClient = reinterpretPointerCast<CClientObject>(m_self.lock());

        TRACE(Debug::log(TRACE, "[{} @ {:.3f}] -- call: waiting on object of type {}", selfClient->m_client->m_fd.get(), steadyMillis(), method.returnsType));

        msg.m_dependsOnSeq = m_seq;
        selfClient->m_client->m_pendingOutgoing.emplace_back(std::move(msg));
        if (returnSeq) {
            selfClient->m_client->makeObject(m_protocolName, method.returnsType, returnSeq);
            return returnSeq;
        }
    } else {
        sendMessage(msg);
        if (returnSeq) {
            // we are a client
            auto selfClient = reinterpretPointerCast<CClientObject>(m_self.lock());
            selfClient->m_client->makeObject(m_protocolName, method.returnsType, returnSeq);
            return returnSeq;
        }
    }

    return 0;
}

void IWireObject::listen(uint32_t id, void* fn) {
    if (m_listeners.size() <= id)
        m_listeners.resize(id + 1);

    m_listeners.at(id) = fn;
}

void IWireObject::called(uint32_t id, const std::span<const uint8_t>& data, std::vector<CFileDescriptor> fds) {
    const auto METHODS = methodsIn();
    if (METHODS.size() <= id) {
        const auto MSG = std::format("invalid method {} for object {}", id, m_id);
        Debug::log(ERR, "core protocol error: {}", MSG);
        error(m_id, MSG);
        return;
    }

    const auto& method = METHODS.at(id);

    std::vector<uint8_t> params;

    if (!method.returnsType.empty())
        params.emplace_back(HW_MESSAGE_MAGIC_TYPE_SEQ);

    params.append_range(method.params);

    if (method.since > m_version) {
        const auto MSG = std::format("method {} since {} but has {}", id, method.since, m_version);
        Debug::log(ERR, "core protocol error: {}", MSG);
        error(m_id, MSG);
        return;
    }

    std::vector<ffi_type*> ffiTypes = {&ffi_type_pointer};
    size_t                 dataI    = 0;
    for (size_t i = 0; i < params.size(); ++i) {
        if (dataI >= data.size()) {
            const auto MSG = std::format("method {} param idx {} is truncated", id, i);
            Debug::log(ERR, "core protocol error: {}", MSG);
            error(m_id, MSG);
            return;
        }

        const auto PARAM      = sc<eMessageMagic>(params.at(i));
        const auto WIRE_PARAM = sc<eMessageMagic>(data[dataI]);

        if (PARAM != WIRE_PARAM) {
            // raise protocol error
            const auto MSG = std::format("method {} param idx {} should be {} but was {}", id, i, magicToString(PARAM), magicToString(WIRE_PARAM));
            Debug::log(ERR, "core protocol error: {}", MSG);
            error(m_id, MSG);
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
            case HW_MESSAGE_MAGIC_TYPE_OBJECT:
            case HW_MESSAGE_MAGIC_TYPE_SEQ: dataI += 5; break;
            case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                const auto length = validatedStringLength(data.subspan(dataI + 1));
                if (!length) {
                    const auto MSG = std::format("method {} param idx {} is not a complete NUL-free VARCHAR", id, i);
                    Debug::log(ERR, "core protocol error: {}", MSG);
                    error(m_id, MSG);
                    return;
                }

                dataI += length + 1;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_ARRAY: {
                if (data.size() - dataI < 3) {
                    const auto MSG = std::format("failed demarshaling array message");
                    Debug::log(ERR, "core protocol error: {}", MSG);
                    error(m_id, MSG);
                    return;
                }

                const auto arrType  = sc<eMessageMagic>(params.at(++i));
                const auto wireType = sc<eMessageMagic>(data[dataI + 1]);

                if (arrType != wireType) {
                    // raise protocol error
                    const auto MSG = std::format("method {} param idx {} should be array of {} but was array of {}", id, i, magicToString(arrType), magicToString(wireType));
                    Debug::log(ERR, "core protocol error: {}", MSG);
                    error(m_id, MSG);
                    return;
                }

                const auto [arrLen, lenLen] = parseArgumentLength(data.subspan(dataI + 2));
                if (!lenLen) {
                    const auto MSG = std::format("failed demarshaling array message");
                    Debug::log(ERR, "core protocol error: {}", MSG);
                    error(m_id, MSG);
                    return;
                }

                size_t arrMessageLen = 2 + lenLen;

                if (arrLen > HYPRWIRE_MAX_ARRAY_LENGTH) {
                    // raise protocol error
                    const auto MSG = std::format("method {} param idx {} max array size of {} exceeded", id, i, HYPRWIRE_MAX_ARRAY_LENGTH);
                    Debug::log(ERR, "core protocol error: {}", MSG);
                    error(m_id, MSG);
                    return;
                }

                ffiTypes.emplace_back(FFI::ffiTypeFrom(HW_MESSAGE_MAGIC_TYPE_UINT /* length */));

                switch (arrType) {
                    case HW_MESSAGE_MAGIC_TYPE_UINT:
                    case HW_MESSAGE_MAGIC_TYPE_F32:
                    case HW_MESSAGE_MAGIC_TYPE_INT:
                    case HW_MESSAGE_MAGIC_TYPE_OBJECT:
                    case HW_MESSAGE_MAGIC_TYPE_SEQ: {
                        arrMessageLen += 4 * arrLen;
                        break;
                    }
                    case HW_MESSAGE_MAGIC_TYPE_VARCHAR: {
                        for (size_t j = 0; j < arrLen; ++j) {
                            const auto length = validatedStringLength(data.subspan(dataI + arrMessageLen));
                            if (!length) {
                                const auto MSG = std::format("method {} param idx {} array element {} is not a complete NUL-free VARCHAR", id, i, j);
                                Debug::log(ERR, "core protocol error: {}", MSG);
                                error(m_id, MSG);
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
                        const auto MSG = std::format("failed demarshaling array message");
                        Debug::log(ERR, "core protocol error: {}", MSG);
                        error(m_id, MSG);
                        return;
                    }
                }

                dataI += arrMessageLen;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_OBJECT_ID: {
                const auto MSG = std::format("object type is not impld");
                Debug::log(ERR, "core protocol error: {}", MSG);
                error(m_id, MSG);
                return;
            }
        }
    }

    if (dataI >= data.size() || data[dataI] != HW_MESSAGE_MAGIC_END) {
        const auto MSG = std::format("method {} has missing end marker or unexpected arguments", id);
        Debug::log(ERR, "core protocol error: {}", MSG);
        error(m_id, MSG);
        return;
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

    size_t      fdNo = 0;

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
                buf = malloc(sizeof(uint32_t));
                std::memcpy(buf, &data[i + 1], sizeof(uint32_t));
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
                    case HW_MESSAGE_MAGIC_TYPE_UINT:
                    case HW_MESSAGE_MAGIC_TYPE_F32:
                    case HW_MESSAGE_MAGIC_TYPE_INT:
                    case HW_MESSAGE_MAGIC_TYPE_OBJECT:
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
                        const auto MSG = std::format("failed demarshaling array message");
                        Debug::log(ERR, "core protocol error: {}", MSG);
                        error(m_id, MSG);
                        return;
                    }
                }

                i += arrMessageLen - 1 /* for loop does ++i*/;
                break;
            }
            case HW_MESSAGE_MAGIC_TYPE_OBJECT_ID: {
                const auto MSG = std::format("object type is not impld");
                Debug::log(ERR, "core protocol error: {}", MSG);
                error(m_id, MSG);
                return;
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
