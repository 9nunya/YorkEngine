#include "engine/physics/detail/workers.hxx"

#include <condition_variable>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace york::engine::physics::detail {
    class Workers::Impl {
    public:
        explicit Impl(unsigned count) : workerCount{count} {
            if (count == 0 || count > 64)
                throw std::invalid_argument("physics worker count must be between 1 and 64");
            try {
                for (unsigned index = 1; index < count; ++index)
                    threads.emplace_back([this, index] { run(index); });
            } catch (...) {
                stop();
                throw;
            }
        }
        ~Impl() { stop(); }

        void stop() {
            {
                std::lock_guard lock{mutex};
                stopping = true;
                ++generation;
            }
            ready.notify_all();
            for (auto &thread : threads)
                if (thread.joinable()) thread.join();
        }

        void execute(unsigned index) {
            try {
                const std::size_t begin = size * index / workerCount;
                const std::size_t end = size * (index + 1) / workerCount;
                if (begin != end) task(begin, end);
            } catch (...) {
                std::lock_guard lock{mutex};
                if (!error) error = std::current_exception();
            }
        }

        void run(unsigned index) {
            std::size_t observed = 0;
            std::unique_lock lock{mutex};
            for (;;) {
                ready.wait(lock, [&] { return stopping || generation != observed; });
                if (stopping) return;
                observed = generation;
                lock.unlock();
                execute(index);
                lock.lock();
                if (--remaining == 0) done.notify_one();
            }
        }

        void parallelFor(std::size_t count, const std::function<void(std::size_t, std::size_t)> &work) {
            if (count == 0) return;
            if (workerCount == 1) { work(0, count); return; }
            {
                std::lock_guard lock{mutex};
                task = work;
                size = count;
                remaining = workerCount - 1;
                error = nullptr;
                ++generation;
            }
            ready.notify_all();
            execute(0);
            std::unique_lock lock{mutex};
            done.wait(lock, [&] { return remaining == 0; });
            const auto failure = error;
            task = {};
            lock.unlock();
            if (failure) std::rethrow_exception(failure);
        }

        unsigned workerCount;
        std::vector<std::thread> threads;
        std::mutex mutex;
        std::condition_variable ready, done;
        std::function<void(std::size_t, std::size_t)> task;
        std::size_t size{};
        std::size_t generation{};
        unsigned remaining{};
        bool stopping{};
        std::exception_ptr error;
    };

    Workers::Workers(unsigned count) : impl_{std::make_unique<Impl>(count)} {}
    Workers::~Workers() = default;
    unsigned Workers::count() const noexcept { return impl_->workerCount; }
    void Workers::parallelFor(std::size_t count, const std::function<void(std::size_t, std::size_t)> &work) {
        impl_->parallelFor(count, work);
    }
}
