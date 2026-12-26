#include "engine/physics/detail/workers.hxx"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <pthread/qos.h>
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace york::engine::physics::detail {
    namespace {
        // A hint to the core that this thread is busy-waiting.
        inline void relax() noexcept {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
            _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
            _mm_pause();
#elif defined(_MSC_VER) && defined(_M_ARM64)
            __yield();
#elif defined(__aarch64__) || defined(__arm__)
            __asm__ __volatile__("yield");
#else
            std::this_thread::yield();
#endif
        }

        // A solver tick calls parallelFor a few times per substep with short
        // serial gaps between: idle workers spin this long before sleeping, so
        // a call does not wait out a thread wake-up each time.
        constexpr auto spinBeforeSleep = std::chrono::microseconds{50};
    }

    class Workers::Impl {
    public:
        // One parallelFor call. Lives on the caller's stack; `users` keeps it
        // alive while any worker may still be touching it.
        struct Job {
            const std::function<void(std::size_t, std::size_t)> *task{};
            std::size_t count{};
            std::size_t chunk{};
            std::atomic<std::size_t> next{0};
            std::atomic<std::size_t> finished{0};
        };

        explicit Impl(unsigned count) : workerCount{count} {
            if (count == 0 || count > 64)
                throw std::invalid_argument("physics worker count must be between 1 and 64");
            try {
                for (unsigned index = 1; index < count; ++index)
                    threads.emplace_back([this] { run(); });
            } catch (...) {
                stop();
                throw;
            }
        }
        ~Impl() { stop(); }

        void stop() {
            {
                std::lock_guard lock{mutex};
                stopping.store(true);
                generation.fetch_add(1);
            }
            ready.notify_all();
            for (auto &thread : threads)
                if (thread.joinable()) thread.join();
        }

        // Claims chunks until none are left. Items are claimed whole, so which
        // thread runs an item never changes what it computes.
        void work(Job &job) {
            for (;;) {
                const std::size_t begin = job.next.fetch_add(job.chunk);
                if (begin >= job.count) return;
                const std::size_t end = std::min(begin + job.chunk, job.count);
                try {
                    (*job.task)(begin, end);
                } catch (...) {
                    std::lock_guard lock{mutex};
                    if (!error) error = std::current_exception();
                }
                const auto done = end - begin;
                if (job.finished.fetch_add(done) + done == job.count)
                    job.finished.notify_one();
            }
        }

        void run() {
#if defined(__APPLE__)
            // Solver work is latency-critical: keep it off the efficiency cores.
            pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
            std::uint64_t observed = generation.load();
            for (;;) {
                if (!waitForGeneration(observed)) return;
                observed = generation.load();
                // Announce before looking: the caller clears `current` and then
                // waits for `users` to drain before its Job leaves scope.
                users.fetch_add(1);
                if (Job *job = current.load()) work(*job);
                users.fetch_sub(1);
            }
        }

        // False once stopping.
        bool waitForGeneration(std::uint64_t observed) {
            for (;;) {
                const auto deadline = std::chrono::steady_clock::now() + spinBeforeSleep;
                for (unsigned spin = 0;; ++spin) {
                    if (stopping.load(std::memory_order_relaxed)) return false;
                    if (generation.load(std::memory_order_acquire) != observed) return true;
                    relax();
                    if ((spin & 63u) == 63u && !awake.load(std::memory_order_relaxed) &&
                        std::chrono::steady_clock::now() >= deadline)
                        break;
                }
                std::unique_lock lock{mutex};
                ++sleepers;
                ready.wait(lock, [&] { return stopping.load() || awake.load() || generation.load() != observed; });
                --sleepers;
                if (stopping.load()) return false;
                if (generation.load() != observed) return true;
                // Only told to stay awake: back to spinning.
            }
        }

        void stayAwake(bool on) {
            std::lock_guard lock{mutex};
            awake.store(on);
            if (on && sleepers != 0) ready.notify_all();
        }

        void parallelFor(std::size_t count, const std::function<void(std::size_t, std::size_t)> &task) {
            if (count == 0) return;
            if (workerCount == 1 || count == 1) { task(0, count); return; }
            Job job;
            job.task = &task;
            job.count = count;
            // Several chunks per thread so an uneven item mix still balances.
            job.chunk = std::max<std::size_t>(1, count / (static_cast<std::size_t>(workerCount) * 4));
            // The caller takes the first chunk itself (callers put their
            // heaviest items first), so a worker that is still waking up, or
            // running on a slower core, never holds the critical path.
            job.next.store(job.chunk);
            {
                std::lock_guard lock{mutex};
                error = nullptr;
                current.store(&job);
                generation.fetch_add(1);
                if (sleepers != 0) ready.notify_all();
            }
            const std::size_t firstEnd = std::min(job.chunk, count);
            try {
                task(0, firstEnd);
            } catch (...) {
                std::lock_guard lock{mutex};
                if (!error) error = std::current_exception();
            }
            job.finished.fetch_add(firstEnd);
            work(job);
            // Everything claimed; wait only for chunks still running elsewhere.
            // A short spin covers small islands. Yielding repeatedly can
            // leave the simulation descheduled long after a worker finishes.
            // The final chunk wakes us. wait also checks for completion
            // between the load and sleeping, so a wake cannot be lost.
            for (unsigned spin = 0; ; ++spin) {
                const auto done = job.finished.load(std::memory_order_acquire);
                if (done == count) break;
                if (spin < 1024) relax();
                else job.finished.wait(done, std::memory_order_acquire);
            }
            current.store(nullptr);
            while (users.load() != 0) relax();
            std::exception_ptr failure;
            {
                std::lock_guard lock{mutex};
                failure = error;
                error = nullptr;
            }
            if (failure) std::rethrow_exception(failure);
        }

        unsigned workerCount;
        std::vector<std::thread> threads;
        std::mutex mutex;
        std::condition_variable ready;
        unsigned sleepers{};
        std::atomic<std::uint64_t> generation{0};
        std::atomic<bool> stopping{false};
        std::atomic<bool> awake{false};
        std::atomic<Job *> current{nullptr};
        std::atomic<unsigned> users{0};
        std::exception_ptr error;
    };

    Workers::Workers(unsigned count) : impl_{std::make_unique<Impl>(count)} {}
    Workers::~Workers() = default;
    unsigned Workers::count() const noexcept { return impl_->workerCount; }
    void Workers::stayAwake(const bool on) { impl_->stayAwake(on); }

    void Workers::parallelFor(std::size_t count, const std::function<void(std::size_t, std::size_t)> &work) {
        impl_->parallelFor(count, work);
    }
}
