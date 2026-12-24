#include "editor/run_tool.hxx"

#include <filesystem>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

namespace york::editor {
    namespace fs = std::filesystem;

#if defined(_WIN32)
    namespace {
        // One command-line argument quoted the way CommandLineToArgvW and the
        // MSVC runtime parse it back.
        [[nodiscard]] std::wstring quoteArgument(const std::wstring &argument) {
            if (!argument.empty() && argument.find_first_of(L" \t\n\v\"") == std::wstring::npos)
                return argument;
            std::wstring quoted = L"\"";
            for (auto it = argument.begin();; ++it) {
                std::size_t backslashes = 0;
                while (it != argument.end() && *it == L'\\') { ++it; ++backslashes; }
                if (it == argument.end()) {
                    quoted.append(backslashes * 2, L'\\');
                    break;
                }
                if (*it == L'"') {
                    quoted.append(backslashes * 2 + 1, L'\\');
                } else {
                    quoted.append(backslashes, L'\\');
                }
                quoted.push_back(*it);
            }
            quoted.push_back(L'"');
            return quoted;
        }
    }
#endif

    ToolResult runTool(const std::vector<std::string> &arguments) {
                ToolResult result;
#if defined(_WIN32)
                // stdout and stderr share one pipe, as on the other platforms.
                SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
                HANDLE readEnd = nullptr, writeEnd = nullptr;
                if (!CreatePipe(&readEnd, &writeEnd, &inherit, 0))
                    return result;
                SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
                std::wstring commandLine;
                for (const std::string &argument : arguments) {
                    if (!commandLine.empty()) commandLine.push_back(L' ');
                    commandLine += quoteArgument(fs::path{argument}.wstring());
                }
                STARTUPINFOW startup{};
                startup.cb = sizeof(startup);
                startup.dwFlags = STARTF_USESTDHANDLES;
                startup.hStdOutput = writeEnd;
                startup.hStdError = writeEnd;
                startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
                PROCESS_INFORMATION process{};
                const BOOL started = CreateProcessW(nullptr, commandLine.data(), nullptr, nullptr, TRUE,
                                                    CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
                CloseHandle(writeEnd);
                if (!started) {
                    CloseHandle(readEnd);
                    result.output = "cannot run " + arguments.front();
                    return result;
                }
                char buffer[4096];
                DWORD count = 0;
                while (ReadFile(readEnd, buffer, sizeof(buffer), &count, nullptr) && count > 0)
                    result.output.append(buffer, count);
                CloseHandle(readEnd);
                WaitForSingleObject(process.hProcess, INFINITE);
                DWORD status = 1;
                GetExitCodeProcess(process.hProcess, &status);
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
                result.status = static_cast<int>(status);
#else
                int pipeFds[2];
                if (::pipe(pipeFds) != 0)
                    return result;
                posix_spawn_file_actions_t actions;
                posix_spawn_file_actions_init(&actions);
                posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDOUT_FILENO);
                posix_spawn_file_actions_adddup2(&actions, pipeFds[1], STDERR_FILENO);
                posix_spawn_file_actions_addclose(&actions, pipeFds[0]);
                std::vector<char *> argv;
                for (const std::string &argument : arguments)
                    argv.push_back(const_cast<char *>(argument.c_str()));
                argv.push_back(nullptr);
                pid_t pid{};
                const int spawned = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
                posix_spawn_file_actions_destroy(&actions);
                ::close(pipeFds[1]);
                if (spawned != 0) {
                    ::close(pipeFds[0]);
                    result.output = "cannot run " + arguments.front();
                    return result;
                }
                char buffer[4096];
                for (ssize_t count; (count = ::read(pipeFds[0], buffer, sizeof(buffer))) > 0;)
                    result.output.append(buffer, static_cast<std::size_t>(count));
                ::close(pipeFds[0]);
                int status = 0;
                ::waitpid(pid, &status, 0);
                result.status = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
#endif
                return result;
            }
}
