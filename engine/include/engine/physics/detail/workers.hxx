#ifndef YORK_PHYSICS_DETAIL_WORKERS_HXX
#define YORK_PHYSICS_DETAIL_WORKERS_HXX

#include <cstddef>
#include <functional>
#include <memory>

namespace york::engine::physics::detail {
    // Calls are synchronous; the submitting thread participates. Tasks must not
    // mutate shared state unless they own disjoint ranges. Exceptions propagate.
    class Workers {
    public:
        explicit Workers(unsigned count);
        ~Workers();
        Workers(const Workers &) = delete;
        Workers &operator=(const Workers &) = delete;
        [[nodiscard]] unsigned count() const noexcept;
        void parallelFor(std::size_t count, const std::function<void(std::size_t, std::size_t)> &work);
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_PHYSICS_DETAIL_WORKERS_HXX
