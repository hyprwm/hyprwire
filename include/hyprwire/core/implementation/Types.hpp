#pragma once

#include <hyprutils/memory/SharedPtr.hpp>
#include <vector>
#include <cstdint>
#include <string>

namespace Hyprwire {

    struct SObjectArgument {
        std::string interface = "";
        bool        allowNull = false;
    };

    struct SMethod {
        uint32_t             idx = 0;
        std::vector<uint8_t> params;
        std::string          returnsType  = "";
        uint32_t             since        = 0;
        bool                 isDestructor = false;

        // one for each OBJECT in params, including array elements, in order
        std::vector<SObjectArgument> objectArgs;
    };

    class IProtocolObjectSpec {
      public:
        virtual ~IProtocolObjectSpec() = default;

        virtual std::string                 objectName() = 0;

        virtual const std::vector<SMethod>& c2s() = 0;
        virtual const std::vector<SMethod>& s2c() = 0;

      protected:
        IProtocolObjectSpec() = default;
    };

};
