#include "engine/scripting/detail/task_scheduler.hxx"

#include <algorithm>
#include <cmath>
#include <limits>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "lua.h"
#include "lualib.h"

namespace york::engine::scripting::detail {
    class TaskScheduler::Impl {
    public:
        Impl(lua_State *state, StartThread start, ResumeThread resume)
            : state_{state}, start_{std::move(start)}, resume_{std::move(resume)} {}

        ~Impl() {
            shutdown();
        }

        struct Entry {
            std::uint64_t id{};
            int reference{LUA_NOREF};
            lua_State *thread{};
            bool started{};
            bool waiting{};
            double due{};
            int pendingArguments{};
            PushArguments wakeArguments;
        };

        void install() {
            lua_newtable(state_);
            setFunction("spawn", taskSpawn);
            setFunction("defer", taskDefer);
            setFunction("delay", taskDelay);
            setFunction("wait", taskWait);
            setFunction("cancel", taskCancel);
            setFunction("synchronize", taskSynchronize);
            setFunction("desynchronize", taskDesynchronize);
            lua_setreadonly(state_, -1, true);
            lua_setglobal(state_, "task");
        }

        void tick(const float deltaSeconds) {
            if (!std::isfinite(deltaSeconds) || deltaSeconds < 0.0f)
                throw std::invalid_argument("invalid task delta");
            now_ += static_cast<double>(deltaSeconds);
            std::vector<std::shared_ptr<Entry>> ready;
            for (const auto &[id, entry] : entries_) {
                (void)id;
                if (entry->due <= now_ && (!entry->started || entry->waiting))
                    ready.push_back(entry);
            }
            for (const auto &entry : ready) {
                if (!entries_.contains(entry->id))
                    continue;
                const double elapsed = entry->started ? now_ - entry->due : 0.0;
                run(entry, elapsed, state_);
            }
        }

        void shutdown() {
            if (shuttingDown_)
                return;
            shuttingDown_ = true;
            for (auto &[id, entry] : entries_) {
                (void)id;
                release(*entry);
            }
            entries_.clear();
            byThread_.clear();
        }

        std::vector<std::string> takeDiagnostics() {
            return std::exchange(diagnostics_, {});
        }

    private:
        void setFunction(const char *name, lua_CFunction function) {
            lua_pushlightuserdata(state_, this);
            lua_pushcclosure(state_, function, name, 1);
            lua_setfield(state_, -2, name);
        }

        static Impl &from(lua_State *state) {
            return *static_cast<Impl *>(lua_touserdata(state, lua_upvalueindex(1)));
        }

        void release(Entry &entry) {
            if (entry.reference != LUA_NOREF) {
                lua_unref(state_, entry.reference);
                entry.reference = LUA_NOREF;
            }
            if (entry.thread != nullptr)
                byThread_.erase(entry.thread);
        }

        void remove(const std::shared_ptr<Entry> &entry) {
            release(*entry);
            entries_.erase(entry->id);
        }

        std::shared_ptr<Entry> create(lua_State *caller, const int functionIndex,
                                      const int argumentCount, const double delay) {
            auto entry = std::make_shared<Entry>();
            entry->id = nextId_++;
            entry->due = now_ + std::max(delay, 0.0);
            entry->pendingArguments = argumentCount;

            lua_State *thread = lua_newthread(state_);
            luaL_sandboxthread(thread);
            entry->reference = lua_ref(state_, -1);
            // lua_ref stores the value but does not remove it from the stack.
            lua_pop(state_, 1);
            entry->thread = thread;
            lua_checkstack(thread, argumentCount + 1);
            lua_pushvalue(caller, functionIndex);
            lua_xmove(caller, thread, 1);
            for (int argument = 1; argument <= argumentCount; ++argument) {
                lua_pushvalue(caller, functionIndex + argument);
                lua_xmove(caller, thread, 1);
            }
            entries_.emplace(entry->id, entry);
            byThread_.emplace(thread, entry->id);
            return entry;
        }

        void run(const std::shared_ptr<Entry> &entry, const double elapsed, lua_State *from) {
            TaskResumeResult result;
            if (!entry->started) {
                entry->started = true;
                entry->waiting = false;
                result = start_(entry->thread, entry->pendingArguments, from);
            } else {
                entry->waiting = false;
                PushArguments arguments = [elapsed](lua_State *thread) {
                    lua_pushnumber(thread, elapsed);
                    return 1;
                };
                if (entry->wakeArguments) arguments = std::exchange(entry->wakeArguments, {});
                result = resume_(entry->thread, arguments);
            }

            if (!result.error.empty()) {
                diagnostics_.push_back(std::move(result.error));
                remove(entry);
                return;
            }
            if (!result.yielded) {
                remove(entry);
                return;
            }
            // A yield that is not a task.wait still parks until the next tick.
            if (!entry->waiting) {
                entry->waiting = true;
                entry->due = now_;
            }
        }

        std::shared_ptr<Entry> find(const lua_State *thread) const {
            const auto found = byThread_.find(const_cast<lua_State *>(thread));
            if (found == byThread_.end())
                return nullptr;
            const auto entry = entries_.find(found->second);
            return entry == entries_.end() ? nullptr : entry->second;
        }

        static int taskSpawn(lua_State *state) {
            luaL_checktype(state, 1, LUA_TFUNCTION);
            Impl &scheduler = from(state);
            const int arguments = lua_gettop(state) - 1;
            const auto entry = scheduler.create(state, 1, arguments, 0.0);
            scheduler.run(entry, 0.0, state);
            return 0;
        }

        static int taskDefer(lua_State *state) {
            luaL_checktype(state, 1, LUA_TFUNCTION);
            Impl &scheduler = from(state);
            const int arguments = lua_gettop(state) - 1;
            (void)scheduler.create(state, 1, arguments, 0.0);
            return 0;
        }

        static int taskDelay(lua_State *state) {
            const double duration = luaL_checknumber(state, 1);
            if (!std::isfinite(duration) || duration < 0.0)
                luaL_error(state, "task.delay duration must be finite and non-negative");
            luaL_checktype(state, 2, LUA_TFUNCTION);
            Impl &scheduler = from(state);
            const int arguments = lua_gettop(state) - 2;
            (void)scheduler.create(state, 2, arguments, duration);
            return 0;
        }

        static int taskWait(lua_State *state) {
            Impl &scheduler = from(state);
            const double duration = lua_isnoneornil(state, 1) ? 0.0
                                                              : luaL_checknumber(state, 1);
            if (!std::isfinite(duration) || duration < 0.0)
                luaL_error(state, "task.wait duration must be finite and non-negative");
            lua_pushthread(state);
            lua_State *current = lua_tothread(state, -1);
            lua_pop(state, 1);
            const auto entry = scheduler.find(current);
            if (!entry)
                luaL_error(state, "task.wait can only be called from a task thread");
            entry->waiting = true;
            entry->due = scheduler.now_ + duration;
            return lua_yield(state, 0);
        }

    public:
        bool park(lua_State *thread) {
            const auto entry = find(thread);
            if (!entry) return false;
            entry->waiting = true;
            entry->due = std::numeric_limits<double>::infinity();
            return true;
        }

        void wake(lua_State *thread, PushArguments arguments) {
            const auto entry = find(thread);
            if (!entry || !entry->waiting) return;
            entry->wakeArguments = std::move(arguments);
            entry->due = now_;
        }

    private:
        static int taskCancel(lua_State *state) {
            if (lua_isthread(state, 1) == 0)
                luaL_error(state, "task.cancel expects a thread");
            lua_State *target = lua_tothread(state, 1);
            Impl &scheduler = from(state);
            if (target == state)
                luaL_error(state, "cannot cancel the running task");
            const auto entry = scheduler.find(target);
            if (!entry)
                luaL_error(state, "cannot cancel a thread that task did not create");
            scheduler.remove(entry);
            return 0;
        }

        static int taskSynchronize(lua_State *) {
            // Scripts run on the main thread already; parallelism is not exposed.
            return 0;
        }

        static int taskDesynchronize(lua_State *) {
            return 0;
        }

        lua_State *state_;
        StartThread start_;
        ResumeThread resume_;
        std::map<std::uint64_t, std::shared_ptr<Entry>> entries_;
        std::unordered_map<lua_State *, std::uint64_t> byThread_;
        std::uint64_t nextId_{1};
        double now_{};
        bool shuttingDown_{};
        std::vector<std::string> diagnostics_;
    };

    TaskScheduler::TaskScheduler(lua_State *state, StartThread start, ResumeThread resume)
        : impl_{std::make_unique<Impl>(state, std::move(start), std::move(resume))} {}
    TaskScheduler::~TaskScheduler() = default;
    void TaskScheduler::install() { impl_->install(); }
    void TaskScheduler::tick(const float deltaSeconds) { impl_->tick(deltaSeconds); }
    void TaskScheduler::shutdown() { impl_->shutdown(); }
    bool TaskScheduler::park(lua_State *thread) { return impl_->park(thread); }
    void TaskScheduler::wake(lua_State *thread, PushArguments arguments) { impl_->wake(thread, std::move(arguments)); }
    std::vector<std::string> TaskScheduler::takeDiagnostics() { return impl_->takeDiagnostics(); }
}
