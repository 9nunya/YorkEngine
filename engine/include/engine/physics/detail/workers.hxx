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
        // While on, idle workers wait spinning instead of going to sleep: for a run of
        // short parallelFor calls whose serial gaps outlast the usual spin. Waking a
        // sleeping thread takes longer than most of these jobs.
        void stayAwake(bool on);
    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

    // Workers::stayAwake for a scope.
    class AwakeWorkers {
    public:
        AwakeWorkers(Workers &workers, bool wanted) : workers_{wanted && workers.count() > 1 ? &workers : nullptr} {
            if (workers_) workers_->stayAwake(true);
        }
        ~AwakeWorkers() { if (workers_) workers_->stayAwake(false); }
        AwakeWorkers(const AwakeWorkers &) = delete;
        AwakeWorkers &operator=(const AwakeWorkers &) = delete;
    private:
        Workers *workers_;
    };
}

#endif // YORK_PHYSICS_DETAIL_WORKERS_HXX
