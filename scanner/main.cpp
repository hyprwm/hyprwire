#include <fstream>
#include <iostream>
#include <filesystem>
#include <vector>
#include <cstdint>
#include <ranges>
#include <algorithm>
#include <string_view>

#include <pugixml.hpp>

#include <hyprwire/core/types/MessageMagic.hpp>

struct SRequestArgument {
    Hyprwire::eMessageMagic magic = Hyprwire::HW_MESSAGE_MAGIC_END, arrType = Hyprwire::HW_MESSAGE_MAGIC_END;
    std::string             interface;
    std::string             name;
    bool                    allowNull = false;
    bool                    isEnum    = false;
};

struct SMethodSpec {
    std::vector<SRequestArgument> args;
    std::string                   name;
    uint32_t                      since;
    std::string                   returns    = "";
    bool                          destructor = false;
    uint32_t                      idx        = 0;
};

struct SObjectSpec {
    std::vector<SMethodSpec> s2c;
    std::vector<SMethodSpec> c2s;
    std::string              name, nameCamel;
    int                      version = 1;
};

struct SEnumSpec {
    std::string                                   interface, nameCamel;
    std::vector<std::pair<uint32_t, std::string>> entries;
};

static std::vector<SObjectSpec> OBJECT_SPECS;
static std::vector<SEnumSpec>   ENUM_SPECS;

static bool                     clientCode = false;

static std::string              HEADER_PROTOCOL, HEADER_IMPL;
static std::string              SOURCE;

static struct {
    std::string name;
    std::string nameOriginal;
    std::string fileName;
    uint32_t    version = 1;
} PROTO_DATA;

//
static std::string camelize(std::string snake) {
    std::string result = "";
    for (size_t i = 0; i < snake.length(); ++i) {
        if (snake[i] == '_' && i != 0 && i + 1 < snake.length() && snake[i + 1] != '_') {
            result += ::toupper(snake[i + 1]);
            i++;
            continue;
        }

        result += snake[i];
    }

    return result;
}

static std::string capitalize(std::string str) {
    if (str.empty())
        return "";
    str[0] = ::toupper(str[0]);
    return str;
}

static std::string uppercase(std::string str) {
    if (str.empty())
        return "";
    std::ranges::transform(str, str.begin(), ::toupper);
    return str;
}

static Hyprwire::eMessageMagic strToMagic(const std::string_view& sv) {
    if (sv == "varchar")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_VARCHAR;
    if (sv == "uint")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_UINT;
    if (sv == "enum")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_UINT;
    if (sv == "int")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_INT;
    if (sv == "f32")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_F32;
    if (sv == "fd")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD;
    if (sv == "object")
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT;
    if (sv.starts_with("array "))
        return Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY;
    return Hyprwire::HW_MESSAGE_MAGIC_END;
}

static std::string magicToString(Hyprwire::eMessageMagic m, Hyprwire::eMessageMagic arrType = Hyprwire::HW_MESSAGE_MAGIC_END) {
    switch (m) {
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_VARCHAR: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_VARCHAR";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_UINT: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_UINT";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_INT: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_INT";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_F32: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_F32";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY: return "Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY, " + magicToString(arrType);
        default: return "";
    }
}

static std::string argToC(Hyprwire::eMessageMagic m) {
    switch (m) {
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_VARCHAR: return "const char*";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_UINT: return "uint32_t";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_INT: return "int32_t";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_F32: return "float";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD: return "int";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT: return "Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>";
        default: return "";
    }
}

// the type hyprwire itself takes and gives, objects are raw there
static std::string argToRawC(Hyprwire::eMessageMagic m) {
    if (m == Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT)
        return "Hyprwire::IObject*";

    return argToC(m);
}

static std::string argToC(const SRequestArgument& arg) {
    switch (arg.magic) {
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_VARCHAR: return "const char*";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_UINT: {
            if (!arg.isEnum)
                return "uint32_t";

            return camelize(PROTO_DATA.nameOriginal + "_" + arg.interface);
        }
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_INT: return "int32_t";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_F32: return "float";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD: return "int";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT: return "const " + argToC(arg.magic) + "&";
        case Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY: return "const std::vector<" + argToC(arg.arrType) + ">&";
        default: return "";
    }
}

// what the listener of a method that creates an object gets first
enum eReturned : uint8_t {
    RETURNED_NOTHING = 0,
    RETURNED_SEQ,    // the client asks for an object, which the server creates for this seq
    RETURNED_OBJECT, // the server created an object
};

static eReturned returnedFor(const SMethodSpec& method, bool s2c) {
    if (method.returns.empty())
        return RETURNED_NOTHING;

    return s2c ? RETURNED_OBJECT : RETURNED_SEQ;
}

static std::string argsToC(const std::vector<SRequestArgument>& args, bool noNames = false, bool noTypes = false, eReturned returned = RETURNED_NOTHING, bool pureC = false,
                           bool unC = false) {
    std::string cstr;

    if (returned == RETURNED_SEQ) {
        if (noTypes)
            cstr += "seq, ";
        else {
            if (noNames)
                cstr += "uint32_t, ";
            else
                cstr += "uint32_t seq, ";
        }
    } else if (returned == RETURNED_OBJECT) {
        const std::string TYPE = pureC ? "Hyprwire::IObject*" : "const Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>&";

        if (noTypes)
            cstr += unC ? "_toShared(newObject), " : "newObject, ";
        else
            cstr += noNames ? TYPE + ", " : TYPE + " newObject, ";
    }

    for (const auto& m : args) {
        const bool IS_ARRAY  = m.arrType != Hyprwire::HW_MESSAGE_MAGIC_END;
        const bool IS_OBJECT = m.magic == Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT || m.arrType == Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT;

        if (IS_ARRAY && pureC) {
            if (noTypes)
                cstr += std::format("{}.data(), (uint32_t){}.size(), ", IS_OBJECT ? "_toRaw(" + m.name + ")" : m.name, m.name);
            else {
                if (noNames)
                    cstr += std::format("{}*, uint32_t, ", argToRawC(m.arrType));
                else
                    cstr += std::format("{}* {}, uint32_t {}, ", argToRawC(m.arrType), m.name, m.name + "_len");
            }
        } else if (IS_OBJECT && pureC) {
            if (noTypes)
                cstr += std::format("{}.get(), ", m.name);
            else if (noNames)
                cstr += "Hyprwire::IObject*, ";
            else
                cstr += std::format("Hyprwire::IObject* {}, ", m.name);
        } else if (IS_OBJECT && unC && noTypes) {
            cstr += IS_ARRAY ? std::format("_toShared({}, {}_len), ", m.name, m.name) : std::format("_toShared({}), ", m.name);
        } else if (IS_ARRAY && unC) {
            if (noTypes)
                cstr += std::format("std::vector<{}>{{ {}, {} + {} }}, ", argToC(m.arrType), m.name, m.name, m.name + "_len");
            else {
                if (noNames)
                    cstr += std::format("{}, ", argToC(m));
                else
                    cstr += std::format("{} {}, ", argToC(m), m.name);
            }
        } else {
            if (noTypes)
                cstr += std::format("{}, ", m.name);
            else {
                if (noNames)
                    cstr += std::format("{}, ", argToC(m));
                else
                    cstr += std::format("{} {}, ", argToC(m), m.name);
            }
        }
    }

    if (!cstr.empty())
        cstr = cstr.substr(0, cstr.size() - 2);

    return cstr;
}

static bool validateArg(const SRequestArgument& arg, std::string_view type, const std::string& objectName, const std::string& methodName) {
    const bool BAD_ARRAY =
        arg.magic == Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY && (arg.arrType == Hyprwire::HW_MESSAGE_MAGIC_END || arg.arrType == Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY);

    if (arg.magic == Hyprwire::HW_MESSAGE_MAGIC_END || BAD_ARRAY) {
        std::cerr << std::format("Error: {}.{}: arg \"{}\" has invalid type \"{}\"\n", objectName, methodName, arg.name, type);
        return false;
    }

    // it may be an object of another protocol, so it can't be checked further
    const bool IS_OBJECT = arg.magic == Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT || arg.arrType == Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT;
    if (IS_OBJECT && arg.interface.empty()) {
        std::cerr << std::format("Error: {}.{}: object arg \"{}\" has no interface\n", objectName, methodName, arg.name);
        return false;
    }

    if (!arg.isEnum)
        return true;

    const auto ENUM_NAME = PROTO_DATA.nameOriginal + "_" + arg.interface;
    if (std::ranges::any_of(ENUM_SPECS, [&ENUM_NAME](const auto& e) { return e.interface == ENUM_NAME; }))
        return true;

    std::cerr << std::format("Error: {}.{}: arg \"{}\" references unknown enum \"{}\"\n", objectName, methodName, arg.name, arg.interface);
    return false;
}

static bool scanProtocol(const pugi::xml_document& doc) {

    for (const auto& c : doc.child("protocol").children()) {
        if (c.name() != std::string_view{"enum"})
            continue;

        const auto& object = c;

        SEnumSpec   spec;
        spec.interface = PROTO_DATA.nameOriginal + "_" + object.attribute("name").as_string();
        spec.nameCamel = camelize(spec.interface);

        for (const auto& c : object.children()) {
            spec.entries.emplace_back(std::make_pair<>(c.attribute("idx").as_int(), c.attribute("name").as_string()));
        }

        ENUM_SPECS.emplace_back(std::move(spec));
    }

    for (const auto& c : doc.child("protocol").children()) {
        if (c.name() != std::string_view{"object"})
            continue;

        const auto& object = c;

        SObjectSpec spec;
        spec.name      = object.attribute("name").as_string();
        spec.nameCamel = camelize(spec.name);
        spec.version   = object.attribute("version").as_int();

        // Generate s2c methods
        uint32_t currentIdx = 0;
        for (const auto& m : c.children()) {
            if (m.name() != std::string_view{"s2c"})
                continue;

            SMethodSpec method;
            method.name       = m.attribute("name").as_string();
            method.destructor = m.attribute("destructor").as_bool();
            method.since      = m.attribute("since").as_int();
            method.idx        = currentIdx++;

            for (const auto& param : m.children()) {
                if (param.name() == std::string_view{"arg"}) {
                    auto& a = method.args.emplace_back(SRequestArgument{
                        .magic     = strToMagic(param.attribute("type").as_string()),
                        .interface = param.attribute("interface").as_string(""),
                        .name      = param.attribute("name").as_string(),
                        .allowNull = param.attribute("allow_null").as_bool(),
                        .isEnum    = param.attribute("type").as_string() == std::string_view{"enum"},
                    });
                    if (a.magic == Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY)
                        a.arrType = strToMagic(std::string{param.attribute("type").as_string()}.substr(6));

                    if (!validateArg(a, param.attribute("type").as_string(), spec.name, method.name))
                        return false;
                }

                if (param.name() == std::string_view{"returns"}) {
                    method.returns = param.attribute("iface").as_string();
                    continue;
                }
            }

            spec.s2c.emplace_back(std::move(method));
        }

        // Generate c2s methods
        currentIdx = 0;
        for (const auto& m : c.children()) {
            if (m.name() != std::string_view{"c2s"})
                continue;

            SMethodSpec method;
            method.name       = m.attribute("name").as_string();
            method.destructor = m.attribute("destructor").as_bool();
            method.since      = m.attribute("since").as_int();
            method.idx        = currentIdx++;

            for (const auto& param : m.children()) {
                if (param.name() == std::string_view{"arg"}) {
                    auto& a = method.args.emplace_back(SRequestArgument{
                        .magic     = strToMagic(param.attribute("type").as_string()),
                        .interface = param.attribute("interface").as_string(""),
                        .name      = param.attribute("name").as_string(),
                        .allowNull = param.attribute("allow_null").as_bool(),
                        .isEnum    = param.attribute("type").as_string() == std::string_view{"enum"},
                    });
                    if (a.magic == Hyprwire::HW_MESSAGE_MAGIC_TYPE_ARRAY)
                        a.arrType = strToMagic(std::string{param.attribute("type").as_string()}.substr(6));

                    if (!validateArg(a, param.attribute("type").as_string(), spec.name, method.name))
                        return false;

                    continue;
                }

                if (param.name() == std::string_view{"returns"}) {
                    method.returns = param.attribute("iface").as_string();
                    continue;
                }
            }

            spec.c2s.emplace_back(std::move(method));
        }

        OBJECT_SPECS.emplace_back(std::move(spec));
    }

    return true;
}

// converts object arguments between what hyprwire takes and gives, and what the generated API does
static std::string generateObjectHelpers() {
    return R"#(
[[maybe_unused]] static SP<Hyprwire::IObject> _toShared(Hyprwire::IObject* object) {
    return object ? object->self() : nullptr;
}

[[maybe_unused]] static std::vector<SP<Hyprwire::IObject>> _toShared(Hyprwire::IObject** objects, uint32_t len) {
    std::vector<SP<Hyprwire::IObject>> result;
    result.reserve(len);
    for (uint32_t i = 0; i < len; ++i) {
        result.emplace_back(_toShared(objects[i]));
    }
    return result;
}

[[maybe_unused]] static std::vector<Hyprwire::IObject*> _toRaw(const std::vector<SP<Hyprwire::IObject>>& objects) {
    std::vector<Hyprwire::IObject*> result;
    result.reserve(objects.size());
    for (const auto& object : objects) {
        result.emplace_back(object.get());
    }
    return result;
}
)#";
}

static std::string objectArgsToSpec(const SMethodSpec& method) {
    std::string str;

    for (const auto& arg : method.args) {
        if (arg.magic != Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT && arg.arrType != Hyprwire::HW_MESSAGE_MAGIC_TYPE_OBJECT)
            continue;

        str += std::format("Hyprwire::SObjectArgument{{ .interface = \"{}\", .allowNull = {} }}, ", arg.interface, arg.allowNull ? "true" : "false");
    }

    if (!str.empty())
        str = str.substr(0, str.size() - 2);

    return str;
}

static bool generateProtocolHeader(const pugi::xml_document& doc) {

    HEADER_PROTOCOL += R"#(
#pragma once

#include <hyprwire/core/types/MessageMagic.hpp>
#include <hyprwire/hyprwire.hpp>
#include <hyprutils/memory/WeakPtr.hpp>
#include <vector>
    )#";

    // begin enums

    for (const auto& ENUM : ENUM_SPECS) {
        HEADER_PROTOCOL += std::format(R"#(
enum {} : uint32_t {{
)#",
                                       ENUM.nameCamel);
        for (const auto& [id, name] : ENUM.entries) {
            HEADER_PROTOCOL += std::format("\t{} = {},\n", uppercase(ENUM.interface + "_" + name), id);
        }
        HEADER_PROTOCOL += "};\n";
    }

    // begin objects

    for (const auto& object : OBJECT_SPECS) {
        HEADER_PROTOCOL += std::format(R"#(
class C{}Spec : public Hyprwire::IProtocolObjectSpec {{
  public:
    C{}Spec() = default;
    virtual ~C{}Spec() = default;

    virtual std::string objectName() {{
        return "{}";
    }}

        )#",
                                       capitalize(object.nameCamel), capitalize(object.nameCamel), capitalize(object.nameCamel), object.name);

        // Add C2S method arr and fn

        HEADER_PROTOCOL += "\n\tstd::vector<Hyprwire::SMethod>                m_c2s = {";

        for (const auto& m : object.c2s) {

            std::string argArrayStr;
            for (const auto& p : m.args) {
                argArrayStr += magicToString(p.magic, p.arrType) + ", ";
            }

            if (!argArrayStr.empty())
                argArrayStr = argArrayStr.substr(0, argArrayStr.size() - 2);

            HEADER_PROTOCOL += std::format(R"#(
Hyprwire::SMethod{{
.idx = {},
.params = {{ {} }},
.returnsType = "{}",
.since = {},
.isDestructor = {},
.objectArgs = {{ {} }},
}},)#",
                                           m.idx, argArrayStr, m.returns, m.since, m.destructor ? "true" : "false", objectArgsToSpec(m));
        }

        if (!object.c2s.empty())
            HEADER_PROTOCOL.pop_back();

        HEADER_PROTOCOL += R"#(
    };

    virtual const std::vector<Hyprwire::SMethod>& c2s() {
        return m_c2s;
    }
)#";

        HEADER_PROTOCOL += "\n\tstd::vector<Hyprwire::SMethod>                m_s2c = {";

        for (const auto& m : object.s2c) {

            std::string argArrayStr;
            for (const auto& p : m.args) {
                argArrayStr += magicToString(p.magic, p.arrType) + ", ";
            }

            if (!argArrayStr.empty())
                argArrayStr = argArrayStr.substr(0, argArrayStr.size() - 2);

            HEADER_PROTOCOL += std::format(R"#(
Hyprwire::SMethod{{
.idx = {},
.params = {{ {} }},
.returnsType = "{}",
.since = {},
.isDestructor = {},
.objectArgs = {{ {} }},
}},)#",
                                           m.idx, argArrayStr, m.returns, m.since, m.destructor ? "true" : "false", objectArgsToSpec(m));
        }

        if (!object.s2c.empty())
            HEADER_PROTOCOL.pop_back();

        HEADER_PROTOCOL += R"#(
    };

    virtual const std::vector<Hyprwire::SMethod>& s2c() {
        return m_s2c;
    }

};
)#";
    }

    // end objects

    // protocol object

    std::string objectVecStr = "";
    for (const auto& o : OBJECT_SPECS) {
        objectVecStr += std::format("Hyprutils::Memory::makeShared<C{}Spec>(), ", capitalize(o.nameCamel));
    }

    objectVecStr = objectVecStr.substr(0, objectVecStr.size() - 2);

    HEADER_PROTOCOL +=
        std::format(R"#(
class C{}ProtocolSpec : public Hyprwire::IProtocolSpec {{
  public:
    C{}ProtocolSpec()          = default;
    virtual ~C{}ProtocolSpec() = default;

    virtual std::string specName() {{
        return "{}";
    }}

    virtual uint32_t specVer() {{
        return {};
    }}

    virtual std::vector<Hyprutils::Memory::CSharedPointer<Hyprwire::IProtocolObjectSpec>> objects() {{
        return {{ {} }};
    }}
}};
)#",
                    capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), PROTO_DATA.nameOriginal, PROTO_DATA.version, objectVecStr);

    return true;
}

static std::string listenerType(const SMethodSpec& method, eReturned returned) {
    return std::format("std::function<void({})>", argsToC(method.args, true, false, returned));
}

// nobody else will close the fds of a message without a listener
static std::string closeUnhandledFds(const SMethodSpec& method) {
    std::string code;

    for (const auto& arg : method.args) {
        if (arg.magic == Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD)
            code += std::format("        ::close({});\n", arg.name);
        else if (arg.arrType == Hyprwire::HW_MESSAGE_MAGIC_TYPE_FD)
            code += std::format("        for (uint32_t _i = 0; _i < {}_len; ++_i) {{\n            ::close({}[_i]);\n        }}\n", arg.name, arg.name);
    }

    return code;
}

static std::string generateThunk(const SObjectSpec& object, const SMethodSpec& method, const std::string& className, eReturned returned) {
    const auto ARGS = argsToC(method.args, false, false, returned, true);

    // the listener is kept alive, as it might destroy its own object
    return std::format(R"#(
static void {}_method{}(Hyprwire::IObject* r{}) {{
    const auto _self = rc<{}*>(r->getData());
    const auto _fn   = _self ? _self->m_listeners.{} : nullptr;
    if (!_fn || !*_fn) {{
{}        return;
    }}

    (*_fn)({});
}}
)#",
                       object.nameCamel, method.idx, ARGS.empty() ? "" : ", " + ARGS, className, method.name, closeUnhandledFds(method),
                       argsToC(method.args, false, true, returned, false, true));
}

static std::string generateListenerSetter(const SMethodSpec& method, const std::string& className, eReturned returned) {
    const auto TYPE = listenerType(method, returned);

    return std::format(R"#(
void {}::set{}({}&& fn) {{
    m_listeners.{} = makeShared<{}>(std::move(fn));
}}
)#",
                       className, capitalize(camelize(method.name)), TYPE, method.name, TYPE);
}

static std::string generateDestructor(const std::string& className) {
    return std::format(R"#(
{}::~{}() {{
    // the wire object might outlive us
    if (m_object->getData() == this)
        m_object->setData(nullptr);

    // TODO: call destructor if present
}})#",
                       className, className);
}

static bool generateClientCodeHeader(const pugi::xml_document& doc) {
    HEADER_IMPL += std::format(R"#(
#pragma once

#include <functional>
#include "{}-spec.hpp"
    )#",
                               PROTO_DATA.nameOriginal);

    for (const auto& o : OBJECT_SPECS) {
        HEADER_IMPL += std::format(R"#(
class CC{}Object {{
  public:
    CC{}Object(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>&& object);
    ~CC{}Object();

    Hyprutils::Memory::CSharedPointer<Hyprwire::IObject> getObject() {{
        return m_object;
    }}

)#",
                                   capitalize(o.nameCamel), capitalize(o.nameCamel), capitalize(o.nameCamel));

        for (const auto& m : o.c2s) {
            const auto RETURN_TYPE = m.returns.empty() ? "void" : "Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>";
            HEADER_IMPL += std::format(R"#(
    {} send{}({});
            )#",
                                       RETURN_TYPE, capitalize(camelize(m.name)), argsToC(m.args));
        }

        for (const auto& m : o.s2c) {
            HEADER_IMPL += std::format(R"#(
    void set{}(std::function<void({})>&& fn);
            )#",
                                       capitalize(camelize(m.name)), argsToC(m.args, true, false, returnedFor(m, true)));
        }

        HEADER_IMPL += "\n  private:\n\tstruct {\n";

        for (const auto& m : o.s2c) {
            HEADER_IMPL += std::format(R"#( Hyprutils::Memory::CSharedPointer<{}> {};
)#",
                                       listenerType(m, returnedFor(m, true)), m.name);
        }

        HEADER_IMPL += R"#( } m_listeners;
        
    Hyprutils::Memory::CSharedPointer<Hyprwire::IObject> m_object;
};
)#";
    }

    HEADER_IMPL += std::format(R"#(
class CC{}Impl : public Hyprwire::IProtocolClientImplementation {{
  public:
    CC{}Impl(uint32_t version);
    virtual ~CC{}Impl() = default;

    virtual Hyprutils::Memory::CSharedPointer<Hyprwire::IProtocolSpec> protocol();

    virtual std::vector<Hyprutils::Memory::CSharedPointer<Hyprwire::SClientObjectImplementation>> implementation();

  private:
    uint32_t m_version = 0;
}};
)#",
                               capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name));

    return true;
}

static bool generateClientCodeSource(const pugi::xml_document& doc) {
    SOURCE += std::format(R"#(
#define private public
#include "{}-client.hpp"
#undef private

#include <unistd.h>

using namespace Hyprutils::Memory;
#define SP CSharedPointer
    )#",
                          PROTO_DATA.nameOriginal);

    SOURCE += generateObjectHelpers();

    for (const auto& o : OBJECT_SPECS) {
        for (const auto& m : o.s2c) {
            SOURCE += generateThunk(o, m, std::format("CC{}Object", capitalize(o.nameCamel)), returnedFor(m, true));
        }

        SOURCE += std::format(R"#(
CC{}Object::CC{}Object(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>&& object) : m_object(std::move(object)) {{
    m_object->setData(this);
            )#",
                              capitalize(o.nameCamel), capitalize(o.nameCamel));

        for (const auto& m : o.s2c) {
            SOURCE += std::format(R"#(
    m_object->listen({}, rc<void*>(::{}_method{}));)#",
                                  m.idx, o.nameCamel, m.idx);
        }

        SOURCE += "\n}\n" + generateDestructor(std::format("CC{}Object", capitalize(o.nameCamel)));

        for (const auto& m : o.c2s) {
            if (m.returns.empty()) {
                SOURCE += std::format(R"#(
void CC{}Object::send{}({}) {{
    m_object->call({}{});
}}
)#",
                                      capitalize(o.nameCamel), capitalize(camelize(m.name)), argsToC(m.args), m.idx,
                                      m.args.empty() ? "" : ", " + argsToC(m.args, false, true, RETURNED_NOTHING, true));
            } else {
                SOURCE += std::format(R"#(

SP<Hyprwire::IObject> CC{}Object::send{}({}) {{
    auto _seq = m_object->call({}{});
    return m_object->clientSock()->objectForSeq(_seq);
}}
)#",
                                      capitalize(o.nameCamel), capitalize(camelize(m.name)), argsToC(m.args), m.idx,
                                      m.args.empty() ? "" : ", " + argsToC(m.args, false, true, RETURNED_NOTHING, true));
            }
        }

        for (const auto& m : o.s2c) {
            SOURCE += generateListenerSetter(m, std::format("CC{}Object", capitalize(o.nameCamel)), returnedFor(m, true));
        }
    }

    SOURCE += std::format(R"#(
CC{}Impl::CC{}Impl(uint32_t ver) : m_version(ver) {{
    ;
}}

static auto {}Spec = makeShared<C{}ProtocolSpec>();

SP<Hyprwire::IProtocolSpec> CC{}Impl::protocol() {{
    return {}Spec;
}}

std::vector<SP<Hyprwire::SClientObjectImplementation>> CC{}Impl::implementation() {{
    return {{
)#",
                          capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), PROTO_DATA.name, capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), PROTO_DATA.name,
                          capitalize(PROTO_DATA.name));

    for (const auto& o : OBJECT_SPECS) {
        SOURCE += std::format(R"#(
            makeShared<Hyprwire::SClientObjectImplementation>(Hyprwire::SClientObjectImplementation{{
                .objectName = "{}",
                .version    = m_version,
            }}),
)#",
                              o.name);
    }

    SOURCE += "};\n}\n";

    return true;
}

static bool generateServerCodeHeader(const pugi::xml_document& doc) {
    HEADER_IMPL += std::format(R"#(
#pragma once

#include <functional>
#include "{}-spec.hpp"
    )#",
                               PROTO_DATA.nameOriginal);

    for (const auto& o : OBJECT_SPECS) {
        HEADER_IMPL += std::format(R"#(
class C{}Object {{
  public:
    C{}Object(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>&& object);
    ~C{}Object();

    Hyprutils::Memory::CSharedPointer<Hyprwire::IObject> getObject() {{
        return m_object;
    }}

    void setOnDestroy(std::function<void()>&& fn) {{
        m_object->setOnDestroy(std::move(fn));
    }}

    void error(uint32_t code, const std::string_view& sv) {{
        m_object->error(code, sv);
    }}

    static const char* name() {{
        return "{}";
    }}
)#",
                                   capitalize(o.nameCamel), capitalize(o.nameCamel), capitalize(o.nameCamel), o.name);

        for (const auto& m : o.s2c) {
            const auto RETURN_TYPE = m.returns.empty() ? "void" : "Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>";
            HEADER_IMPL += std::format(R"#(
    {} send{}({});
            )#",
                                       RETURN_TYPE, capitalize(camelize(m.name)), argsToC(m.args));
        }

        for (const auto& m : o.c2s) {
            HEADER_IMPL += std::format(R"#(
    void set{}(std::function<void({})>&& fn);
            )#",
                                       capitalize(camelize(m.name)), argsToC(m.args, true, false, returnedFor(m, false)));
        }

        HEADER_IMPL += "\n  private:\n\tstruct {\n";

        for (const auto& m : o.c2s) {
            HEADER_IMPL += std::format(R"#( Hyprutils::Memory::CSharedPointer<{}> {};
)#",
                                       listenerType(m, returnedFor(m, false)), m.name);
        }

        HEADER_IMPL += R"#( } m_listeners;
        
    Hyprutils::Memory::CSharedPointer<Hyprwire::IObject> m_object;
};
)#";
    }

    HEADER_IMPL += std::format(R"#(
class C{}Impl : public Hyprwire::IProtocolServerImplementation {{
  public:
    C{}Impl(uint32_t version, std::function<void(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>)>&& bindFn);
    virtual ~C{}Impl() = default;

    virtual Hyprutils::Memory::CSharedPointer<Hyprwire::IProtocolSpec> protocol();

    virtual std::vector<Hyprutils::Memory::CSharedPointer<Hyprwire::SServerObjectImplementation>> implementation();

  private:
    uint32_t m_version = 0;
    std::function<void(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>)> m_bindFn;
}};
)#",
                               capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name));

    return true;
}

static bool generateServerCodeSource(const pugi::xml_document& doc) {
    SOURCE += std::format(R"#(
#define private public
#include "{}-server.hpp"
#undef private

#include <unistd.h>

using namespace Hyprutils::Memory;
#define SP CSharedPointer
    )#",
                          PROTO_DATA.nameOriginal);

    SOURCE += generateObjectHelpers();

    for (const auto& o : OBJECT_SPECS) {
        for (const auto& m : o.c2s) {
            SOURCE += generateThunk(o, m, std::format("C{}Object", capitalize(o.nameCamel)), returnedFor(m, false));
        }

        SOURCE += std::format(R"#(
C{}Object::C{}Object(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>&& object) : m_object(std::move(object)) {{
    m_object->setData(this);
            )#",
                              capitalize(o.nameCamel), capitalize(o.nameCamel));

        for (const auto& m : o.c2s) {
            SOURCE += std::format(R"#(
    m_object->listen({}, rc<void*>(::{}_method{}));)#",
                                  m.idx, o.nameCamel, m.idx);
        }

        SOURCE += "\n}\n" + generateDestructor(std::format("C{}Object", capitalize(o.nameCamel)));

        for (const auto& m : o.s2c) {
            const auto CALL_ARGS = m.args.empty() ? "" : ", " + argsToC(m.args, false, true, RETURNED_NOTHING, true);

            if (m.returns.empty()) {
                SOURCE += std::format(R"#(
void C{}Object::send{}({}) {{
    m_object->call({}{});
}}
)#",
                                      capitalize(o.nameCamel), capitalize(camelize(m.name)), argsToC(m.args), m.idx, CALL_ARGS);
                continue;
            }

            SOURCE += std::format(R"#(
SP<Hyprwire::IObject> C{}Object::send{}({}) {{
    const auto _id = m_object->call({}{});
    return _id ? m_object->client()->objectForId(_id) : nullptr;
}}
)#",
                                  capitalize(o.nameCamel), capitalize(camelize(m.name)), argsToC(m.args), m.idx, CALL_ARGS);
        }

        for (const auto& m : o.c2s) {
            SOURCE += generateListenerSetter(m, std::format("C{}Object", capitalize(o.nameCamel)), returnedFor(m, false));
        }
    }

    SOURCE += std::format(R"#(
C{}Impl::C{}Impl(uint32_t ver, std::function<void(Hyprutils::Memory::CSharedPointer<Hyprwire::IObject>)>&& bindFn) : m_version(ver), m_bindFn(bindFn) {{
    ;
}}

static auto {}Spec = makeShared<C{}ProtocolSpec>();

SP<Hyprwire::IProtocolSpec> C{}Impl::protocol() {{
    return {}Spec;
}}

std::vector<SP<Hyprwire::SServerObjectImplementation>> C{}Impl::implementation() {{
    return {{
)#",
                          capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), PROTO_DATA.name, capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name), PROTO_DATA.name,
                          capitalize(PROTO_DATA.name), capitalize(PROTO_DATA.name));

    bool first = true;
    for (const auto& o : OBJECT_SPECS) {
        if (first) {
            SOURCE += std::format(R"#(
            makeShared<Hyprwire::SServerObjectImplementation>(Hyprwire::SServerObjectImplementation{{
                .objectName = "{}",
                .version    = m_version,
                .onBind = [this] (Hyprutils::Memory::CSharedPointer<Hyprwire::IObject> r) {{ if (m_bindFn) m_bindFn(r); }}
            }}),
)#",
                                  o.name);
        } else {
            SOURCE += std::format(R"#(
            makeShared<Hyprwire::SServerObjectImplementation>(Hyprwire::SServerObjectImplementation{{
                .objectName = "{}",
                .version    = m_version,
            }}),
)#",
                                  o.name);
        }

        first = false;
    }

    SOURCE += "};\n}\n";

    return true;
}

int main(int argc, char** argv, char** envp) {
    std::string outpath   = "";
    std::string protopath = "";

    int         pathsTaken = 0;

    for (int i = 1; i < argc; ++i) {
        std::string curarg = argv[i];

        if (curarg == "-v" || curarg == "--version") {
            std::cout << SCANNER_VERSION << "\n";
            return 0;
        }

        if (curarg == "-c" || curarg == "--client") {
            clientCode = true;
            continue;
        }

        if (pathsTaken == 0) {
            protopath = curarg;
            pathsTaken++;
            continue;
        } else if (pathsTaken == 1) {
            outpath = curarg;
            pathsTaken++;
            continue;
        }

        std::cout << "Too many args or unknown arg " << curarg << "\n";
        return 1;
    }

    if (outpath.empty() || protopath.empty()) {
        std::cerr << "Not enough args\n";
        return 1;
    }

    // build!

    pugi::xml_document doc;
    if (auto x = doc.load_file(protopath.c_str()); !x) {
        std::cerr << "Couldn't load proto: " << x.description() << std::endl;
        return 1;
    }

    PROTO_DATA.nameOriginal = doc.child("protocol").attribute("name").as_string();
    PROTO_DATA.name         = camelize(PROTO_DATA.nameOriginal);
    PROTO_DATA.fileName     = protopath.substr(protopath.find_last_of('/') + 1, protopath.length() - (protopath.find_last_of('/') + 1) - 4);
    PROTO_DATA.version      = doc.child("protocol").attribute("version").as_int(1);

    const auto COPYRIGHT =
        std::format("// Generated with hyprwire-scanner {}. Made with vaxry's keyboard and ❤️.\n// {}\n\n/*\n This protocol's authors' copyright notice is:\n\n{}\n*/\n\n",
                    SCANNER_VERSION, PROTO_DATA.nameOriginal, std::string{doc.child("protocol").child("copyright").child_value()});

    if (!scanProtocol(doc))
        return 1;

    generateProtocolHeader(doc);
    if (clientCode) {
        generateClientCodeHeader(doc);
        generateClientCodeSource(doc);
    } else {
        generateServerCodeHeader(doc);
        generateServerCodeSource(doc);
    }
    std::ofstream ofs(outpath + "/" + PROTO_DATA.nameOriginal + "-spec.hpp", std::ios::trunc);
    ofs << COPYRIGHT << HEADER_PROTOCOL;
    ofs.close();

    if (clientCode) {
        ofs = std::ofstream(outpath + "/" + PROTO_DATA.nameOriginal + "-client.hpp", std::ios::trunc);
        ofs << COPYRIGHT << HEADER_IMPL;
        ofs.close();

        ofs = std::ofstream(outpath + "/" + PROTO_DATA.nameOriginal + "-client.cpp", std::ios::trunc);
        ofs << COPYRIGHT << SOURCE;
        ofs.close();
    } else {
        ofs = std::ofstream(outpath + "/" + PROTO_DATA.nameOriginal + "-server.hpp", std::ios::trunc);
        ofs << COPYRIGHT << HEADER_IMPL;
        ofs.close();

        ofs = std::ofstream(outpath + "/" + PROTO_DATA.nameOriginal + "-server.cpp", std::ios::trunc);
        ofs << COPYRIGHT << SOURCE;
        ofs.close();
    }

    return 0;
}
