#ifndef YORK_ENGINE_SCRIPTING_TASK_SCHEDULER_HXX
#define YORK_ENGINE_SCRIPTING_TASK_SCHEDULER_HXX

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "engine/scripting/detail/script_signal.hxx"

struct lua_State;

namespace york::engine::scripting::detail {
    struct TaskResumeResult {
        std::string error;
        bool yielded{};
    };

    // Cooperative Roblox-style task scheduler. task.spawn runs immediately,
    // task.defer and task.delay queue work for Heartbeat, and task.wait yields
    // a task thread until its due time. The scheduler never preempts a script;
    // it only resumes between engine frames.
    class TaskScheduler {
    public:
        using StartThread = std::function<TaskResumeResult(lua_State *thread, int arguments,
                                                            lua_State *from)>;
        using ResumeThread = std::function<TaskResumeResult(lua_State *thread,
                                                            const PushArguments &arguments)>;

        TaskScheduler(lua_State *state, StartThread start, ResumeThread resume);
        ~TaskScheduler();
        TaskScheduler(const TaskScheduler &) = delete;
        TaskScheduler &operator=(const TaskScheduler &) = delete;

        void install();
        // Advances scheduler time and resumes every due task.
        void tick(float deltaSeconds);
        void shutdown();
        [[nodiscard]] std::vector<std::string> takeDiagnostics();
        // Holds the calling task thread until wake() (a reply arriving, say). False if `thread`
        // is not a task thread. The caller then lua_yield()s.
        bool park(lua_State *thread);
        // Resumes a parked thread on the next tick with these values; ignored if it is gone.
        void wake(lua_State *thread, PushArguments arguments);

    private:
        class Impl;
        std::unique_ptr<Impl> impl_;
    };
}

#endif // YORK_ENGINE_SCRIPTING_TASK_SCHEDULER_HXX
