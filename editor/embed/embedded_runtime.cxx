// Hands the runtime bundle this executable carries to RuntimeBundle. Compiled
// into `york` and `york-editor` themselves (never into a library), so the
// registration below always runs. How the bytes got in depends on the
// platform; see cmake/EmbedRuntime.cmake.
#include <cstddef>
#include <cstdint>
#include <span>

#include "editor/runtime_bundle.hxx"

#if defined(__APPLE__)
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
// The linker places the bundle's bytes in read-only data between two symbols.
#ifndef YORK_RUNTIME_BUNDLE_PATH
#error "YORK_RUNTIME_BUNDLE_PATH must name the bundle to embed"
#endif
__asm__(".section .rodata.york_runtime,\"a\",@progbits\n"
        ".balign 16\n"
        ".global york_runtime_bundle_start\n"
        "york_runtime_bundle_start:\n"
        ".incbin \"" YORK_RUNTIME_BUNDLE_PATH "\"\n"
        ".global york_runtime_bundle_end\n"
        "york_runtime_bundle_end:\n"
        ".previous\n");
extern "C" const unsigned char york_runtime_bundle_start[];
extern "C" const unsigned char york_runtime_bundle_end[];
#endif

namespace {
    std::span<const std::byte> embeddedBytes() {
#if defined(__APPLE__)
        // A section of the executable's own image (-sectcreate), not data
        // appended after it, so the code signature still covers it.
        unsigned long size = 0;
        const std::uint8_t *data = getsectiondata(&_mh_execute_header, "__DATA", "__york_runtime", &size);
        if (data == nullptr) return {};
        return {reinterpret_cast<const std::byte *>(data), static_cast<std::size_t>(size)};
#elif defined(_WIN32)
        HRSRC resource = FindResourceW(nullptr, L"YORK_RUNTIME", MAKEINTRESOURCEW(10)); // RT_RCDATA
        if (resource == nullptr) return {};
        HGLOBAL loaded = LoadResource(nullptr, resource);
        const DWORD size = SizeofResource(nullptr, resource);
        const void *data = loaded != nullptr ? LockResource(loaded) : nullptr;
        if (data == nullptr || size == 0) return {};
        return {static_cast<const std::byte *>(data), static_cast<std::size_t>(size)};
#else
        return {reinterpret_cast<const std::byte *>(york_runtime_bundle_start),
                static_cast<std::size_t>(york_runtime_bundle_end - york_runtime_bundle_start)};
#endif
    }

    const bool registered = [] {
        york::editor::setEmbeddedRuntimeBundle(embeddedBytes());
        return true;
    }();
}
