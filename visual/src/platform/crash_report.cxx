#include "platform/crash_report.hxx"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace york::platform {
    namespace {
        std::terminate_handler previousTerminate{};

#if defined(_WIN32)
        DWORD mainThread{};
        LONG reported{};

        // "module+offset" of a code address.
        std::string place(const void *address) {
            HMODULE module{};
            char path[MAX_PATH]{};
            if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                    static_cast<const char *>(address), &module) ||
                GetModuleFileNameA(module, path, sizeof path) == 0)
                return "?";
            std::string name{path};
            name = name.substr(name.find_last_of("\\/") + 1);
            char offset[32];
            std::snprintf(offset, sizeof offset, "+0x%llx",
                          static_cast<unsigned long long>(static_cast<const char *>(address) - reinterpret_cast<const char *>(module)));
            return name + offset;
        }

        void write(const std::string &what) {
            // The first report is the cause; what falls over after it is not.
            if (InterlockedExchange(&reported, 1) != 0)
                return;
            std::string text = "[crash] " + what + (GetCurrentThreadId() == mainThread ? ", main thread\n" : ", a worker thread\n");
            void *frames[48];
            const USHORT count = CaptureStackBackTrace(1, 48, frames, nullptr);
            for (USHORT i = 0; i < count; ++i)
                text += "[crash]   " + place(frames[i]) + '\n';
            std::fputs(text.c_str(), stderr);
            std::fflush(stderr);
            wchar_t self[MAX_PATH]{};
            if (GetModuleFileNameW(nullptr, self, MAX_PATH) != 0)
                if (std::FILE *file = _wfopen((std::wstring{self} + L".crash.txt").c_str(), L"w")) {
                    std::fputs(text.c_str(), file);
                    std::fclose(file);
                }
        }

        LONG WINAPI onFault(EXCEPTION_POINTERS *fault) {
            char code[32];
            std::snprintf(code, sizeof code, "0x%08lx", fault->ExceptionRecord->ExceptionCode);
            write(std::string{"fault "} + code + " at " + place(fault->ExceptionRecord->ExceptionAddress));
            return EXCEPTION_CONTINUE_SEARCH;
        }
#else
        void write(const std::string &what) {
            std::fputs(("[crash] " + what + '\n').c_str(), stderr);
            std::fflush(stderr);
        }
#endif

        [[noreturn]] void onTerminate() {
            std::string what = "stopped by an error nobody caught";
            if (const std::exception_ptr error = std::current_exception()) {
                try {
                    std::rethrow_exception(error);
                } catch (const std::exception &e) {
                    what += std::string{": "} + e.what();
                } catch (...) {
                }
            }
            write(what);
            if (previousTerminate != nullptr)
                previousTerminate();
            std::abort();
        }
    }

    void reportCrash(const std::string &what) {
        write(what);
    }

    void reportCrashes() {
        previousTerminate = std::set_terminate(&onTerminate);
#if defined(_WIN32)
        mainThread = GetCurrentThreadId();
        SetUnhandledExceptionFilter(&onFault);
#endif
    }
}
