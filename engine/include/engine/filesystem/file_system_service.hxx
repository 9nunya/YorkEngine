#ifndef YORK_ENGINE_FILE_SYSTEM_SERVICE_HXX
#define YORK_ENGINE_FILE_SYSTEM_SERVICE_HXX

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "engine/core/service.hxx"

namespace york::engine {
    // Project-scoped file access for scripts. Every path is relative to the
    // configured root; absolute paths, '..', and symlinks that escape the root
    // are rejected before touching the host filesystem.
    class FileSystemService final : public Service {
    public:
        explicit FileSystemService(std::filesystem::path root);

        [[nodiscard]] std::string readFile(std::string_view path) const;
        void writeFile(std::string_view path, std::string_view contents) const;
        void appendFile(std::string_view path, std::string_view contents) const;
        [[nodiscard]] bool fileExists(std::string_view path) const;
        [[nodiscard]] bool directoryExists(std::string_view path) const;
        void createDirectory(std::string_view path) const;
        [[nodiscard]] bool deleteFile(std::string_view path) const;
        [[nodiscard]] bool deleteDirectory(std::string_view path) const;
        [[nodiscard]] std::vector<std::string> listDirectory(std::string_view path) const;
        [[nodiscard]] std::size_t fileSize(std::string_view path) const;

        [[nodiscard]] const std::filesystem::path &root() const noexcept
            { return root_; }

    private:
        [[nodiscard]] std::filesystem::path resolve(std::string_view path,
                                                     bool requireExisting) const;

        std::filesystem::path root_;
    };
}

#endif // YORK_ENGINE_FILE_SYSTEM_SERVICE_HXX
