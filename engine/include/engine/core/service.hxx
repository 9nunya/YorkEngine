#ifndef YORK_ENGINE_SERVICE_HXX
#define YORK_ENGINE_SERVICE_HXX

#include <utility>

#include "engine/core/instance.hxx"

namespace york::engine {
    class Service : public Instance {
    public:
        explicit Service(std::string name)
            : Instance{{ClassAttribute::Service}, InstanceType::Service, std::move(name)} {}
    };
}

#endif // YORK_ENGINE_SERVICE_HXX
