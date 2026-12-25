#include "engine/assets/asset_manager.hxx"

#include <algorithm>
#include <chrono>
#include <exception>
#include <utility>

namespace york::engine {
    std::string_view assetKindName(const AssetKind kind) noexcept {
        switch (kind) {
        case AssetKind::Model: return "Model";
        case AssetKind::Motion: return "Motion";
        case AssetKind::Image: return "Image";
        }
        return "Model";
    }

    std::string_view assetStateName(const AssetState state) noexcept {
        switch (state) {
        case AssetState::Unloaded: return "Unloaded";
        case AssetState::Queued: return "Queued";
        case AssetState::Decoding: return "Loading";
        case AssetState::Decoded: return "Loading";
        case AssetState::Ready: return "Ready";
        case AssetState::Failed: return "Failed";
        }
        return "Unloaded";
    }

    AssetManager::AssetManager(const unsigned threads) : inlineDecode_{threads == 0} {
        for (unsigned i = 0; i < threads; ++i)
            workers_.emplace_back([this] { workerLoop(); });
    }

    AssetManager::~AssetManager() {
        {
            const std::scoped_lock lock{mutex_};
            stopping_ = true;
        }
        wake_.notify_all();
        for (std::thread &worker : workers_)
            worker.join();
    }

    double AssetManager::weight(const Entry &entry) noexcept {
        return static_cast<double>(std::max<std::uint64_t>(entry.info.sourceBytes, 64 * 1024));
    }

    double AssetManager::share(const AssetInfo &info) noexcept {
        switch (info.state) {
        case AssetState::Ready:
        case AssetState::Failed: return 1.0;
        case AssetState::Decoded: return 0.8;
        case AssetState::Decoding: return 0.05 + 0.75 * std::clamp(static_cast<double>(info.progress), 0.0, 1.0);
        default: return 0.0;
        }
    }

    void AssetManager::report(const std::string_view id, const std::string_view step, const float progress) {
        const std::scoped_lock lock{mutex_};
        const auto found = entries_.find(id);
        if (found == entries_.end() || found->second.info.state != AssetState::Decoding)
            return;
        found->second.info.step = step;
        // Threads report out of turn; a loading bar must not go back.
        found->second.info.progress = std::max(found->second.info.progress, progress);
    }

    AssetLoading AssetManager::loading() const {
        const std::scoped_lock lock{mutex_};
        AssetLoading result;
        double done = 0.0, all = 0.0, bytes = 0.0;
        for (const auto &[id, entry] : entries_) {
            const AssetInfo &info = entry.info;
            if (info.state == AssetState::Unloaded)
                continue;
            ++result.total;
            if (info.state == AssetState::Ready) ++result.ready;
            else if (info.state == AssetState::Failed) ++result.failed;
            else ++result.pending;
            if (info.state == AssetState::Decoding || info.state == AssetState::Decoded)
                result.current.push_back(info);
            const double part = share(info);
            all += weight(entry);
            done += weight(entry) * part;
            result.bytesTotal += info.sourceBytes;
            bytes += static_cast<double>(info.sourceBytes) * part;
        }
        result.bytesDone = std::min(result.bytesTotal, static_cast<std::uint64_t>(bytes));
        result.fraction = result.pending == 0 || all <= 0.0 ? 1.0 : std::min(1.0, done / all);
        std::ranges::stable_sort(result.current, [](const AssetInfo &a, const AssetInfo &b) {
            return a.sourceBytes > b.sourceBytes;
        });
        return result;
    }

    bool AssetManager::request(Job job) {
        const std::string id = job.id;
        {
            const std::scoped_lock lock{mutex_};
            auto found = entries_.find(id);
            if (found != entries_.end() && found->second.info.state != AssetState::Failed &&
                found->second.info.state != AssetState::Unloaded)
                return false;
            Entry &entry = entries_[id];
            entry.info = {.id = id, .name = std::move(job.name), .kind = job.kind, .state = AssetState::Queued,
                          .sourceBytes = job.sourceBytes, .step = "Waiting"};
            entry.decode = std::move(job.decode);
            entry.prepare = std::move(job.prepare);
            entry.finalize = std::move(job.finalize);
            queue_.push_back(id);
        }
        if (inlineDecode_) {
            // Same path as a worker, on this thread, before returning.
            {
                const std::scoped_lock lock{mutex_};
                queue_.erase(std::remove(queue_.begin(), queue_.end(), id), queue_.end());
            }
            decodeOne(id);
        } else {
            wake_.notify_one();
        }
        return true;
    }

    void AssetManager::adopt(std::string id, const AssetKind kind, const AssetMemory memory,
                             const std::uint64_t sourceBytes) {
        const std::scoped_lock lock{mutex_};
        Entry &entry = entries_[id];
        if (entry.info.state == AssetState::Queued || entry.info.state == AssetState::Decoding ||
            entry.info.state == AssetState::Decoded)
            return;   // the pool owns it; its own finalize will record the memory
        entry.info = {.id = std::move(id), .kind = kind, .state = AssetState::Ready,
                      .sourceBytes = sourceBytes, .memory = memory};
        entry.decode = nullptr;
        entry.prepare = nullptr;
        entry.finalize = nullptr;
    }

    bool AssetManager::forget(const std::string_view id) {
        const std::scoped_lock lock{mutex_};
        const auto found = entries_.find(id);
        if (found == entries_.end())
            return false;
        if (found->second.info.state != AssetState::Ready && found->second.info.state != AssetState::Failed)
            return false;
        entries_.erase(found);
        return true;
    }

    AssetState AssetManager::state(const std::string_view id) const {
        const std::scoped_lock lock{mutex_};
        const auto found = entries_.find(id);
        return found == entries_.end() ? AssetState::Unloaded : found->second.info.state;
    }

    std::optional<AssetInfo> AssetManager::info(const std::string_view id) const {
        const std::scoped_lock lock{mutex_};
        const auto found = entries_.find(id);
        if (found == entries_.end())
            return std::nullopt;
        return found->second.info;
    }

    std::vector<AssetInfo> AssetManager::list() const {
        const std::scoped_lock lock{mutex_};
        std::vector<AssetInfo> all;
        all.reserve(entries_.size());
        for (const auto &[id, entry] : entries_)
            all.push_back(entry.info);
        return all;
    }

    void AssetManager::waitDecoded(const std::string_view id) {
        std::unique_lock lock{mutex_};
        settled_.wait(lock, [&] {
            const auto found = entries_.find(id);
            if (found == entries_.end())
                return true;
            const AssetState state = found->second.info.state;
            return state != AssetState::Queued && state != AssetState::Decoding;
        });
    }

    void AssetManager::workerLoop() {
        for (;;) {
            std::string id;
            {
                std::unique_lock lock{mutex_};
                wake_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
                if (stopping_)
                    return;
                id = std::move(queue_.front());
                queue_.pop_front();
            }
            decodeOne(id);
        }
    }

    void AssetManager::decodeOne(const std::string &id) {
        std::function<void()> decode;
        {
            const std::scoped_lock lock{mutex_};
            const auto found = entries_.find(id);
            if (found == entries_.end() || found->second.info.state != AssetState::Queued)
                return;
            found->second.info.state = AssetState::Decoding;
            found->second.info.step = "Reading";
            decode = found->second.decode;
        }
        std::string error;
        try {
            if (decode)
                decode();
        } catch (const std::exception &failure) {
            error = failure.what();
            if (error.empty()) error = "decode failed";
        } catch (...) {
            error = "decode failed";
        }
        {
            const std::scoped_lock lock{mutex_};
            const auto found = entries_.find(id);
            if (found != entries_.end()) {
                if (error.empty()) {
                    found->second.info.state = AssetState::Decoded;
                    found->second.info.step = "Uploading";
                    decoded_.push_back(id);
                } else {
                    found->second.info.state = AssetState::Failed;
                    found->second.info.error = error;
                    events_.push_back({id, false, error});
                }
            }
        }
        settled_.notify_all();
    }

    bool AssetManager::hasDecoded() const {
        const std::scoped_lock lock{mutex_};
        return !decoded_.empty();
    }

    std::size_t AssetManager::finalizeSome(const double budgetMilliseconds) {
        using Clock = std::chrono::steady_clock;
        const auto started = Clock::now();
        std::size_t ran = 0;
        for (;;) {
            std::string id;
            std::function<bool(double)> prepare;
            std::function<AssetMemory()> finalize;
            {
                const std::scoped_lock lock{mutex_};
                if (decoded_.empty())
                    return ran;
                id = std::move(decoded_.front());
                decoded_.pop_front();
                const auto found = entries_.find(id);
                if (found == entries_.end() || found->second.info.state != AssetState::Decoded)
                    continue;
                prepare = found->second.prepare;
                finalize = found->second.finalize;
            }
            AssetMemory memory;
            std::string error;
            try {
                const double spent = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
                if (prepare && !prepare(std::max(0.0, budgetMilliseconds - spent))) {
                    // More of it next time, before anything else.
                    const std::scoped_lock lock{mutex_};
                    decoded_.push_front(id);
                    return ran;
                }
                if (finalize)
                    memory = finalize();
            } catch (const std::exception &failure) {
                error = failure.what();
                if (error.empty()) error = "upload failed";
            } catch (...) {
                error = "upload failed";
            }
            {
                const std::scoped_lock lock{mutex_};
                const auto found = entries_.find(id);
                if (found != entries_.end()) {
                    if (error.empty()) {
                        found->second.info.state = AssetState::Ready;
                        found->second.info.memory = memory;
                        events_.push_back({id, true, {}});
                    } else {
                        found->second.info.state = AssetState::Failed;
                        found->second.info.error = error;
                        events_.push_back({id, false, error});
                    }
                }
            }
            ++ran;
            if (std::chrono::duration<double, std::milli>(Clock::now() - started).count() >= budgetMilliseconds)
                return ran;
        }
    }

    std::vector<AssetEvent> AssetManager::takeEvents() {
        const std::scoped_lock lock{mutex_};
        return std::exchange(events_, {});
    }

    AssetManager::Progress AssetManager::progress(const std::vector<std::string> &ids) const {
        const std::scoped_lock lock{mutex_};
        Progress result;
        result.total = ids.size();
        double done = 0.0;
        double all = 0.0;
        for (const std::string &id : ids) {
            const auto found = entries_.find(id);
            if (found == entries_.end()) {
                all += 64.0 * 1024.0;   // not asked for yet: counts, at zero
                continue;
            }
            const double w = weight(found->second);
            all += w;
            if (found->second.info.state == AssetState::Ready) ++result.ready;
            if (found->second.info.state == AssetState::Failed) ++result.failed;
            done += w * share(found->second.info);
        }
        result.fraction = all > 0.0 ? std::min(1.0, done / all) : 1.0;
        return result;
    }

    AssetManager::Totals AssetManager::totals() const {
        const std::scoped_lock lock{mutex_};
        Totals result;
        for (const auto &[id, entry] : entries_) {
            switch (entry.info.state) {
            case AssetState::Ready:
                ++result.ready;
                result.memory.cpuBytes += entry.info.memory.cpuBytes;
                result.memory.gpuBytes += entry.info.memory.gpuBytes;
                break;
            case AssetState::Failed: ++result.failed; break;
            case AssetState::Queued:
            case AssetState::Decoding:
            case AssetState::Decoded: ++result.pending; break;
            default: break;
            }
        }
        return result;
    }
}
