#include "engine/filesystem/file_system_service.hxx"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace york::engine {
    namespace {
        namespace fs = std::filesystem;

        bool within(const fs::path &root, const fs::path &candidate) {
            auto parent = root.begin();
            auto child = candidate.begin();
            for (; parent != root.end(); ++parent, ++child)
                if (child == candidate.end() || *parent != *child) return false;
            return true;
        }
    }

    FileSystemService::FileSystemService(fs::path root)
        : Service{"FileSystem"} {
        if (root.empty())
            throw std::invalid_argument("FileSystem root must not be empty");
        std::error_code error;
        root_ = fs::canonical(root, error);
        if (error || !fs::is_directory(root_, error))
            throw std::invalid_argument("FileSystem root must be an existing directory: " +
                                        root.generic_string());
    }

    fs::path FileSystemService::resolve(const std::string_view path,
                                        const bool requireExisting) const {
        if (path.empty() || path.find('\0') != std::string_view::npos)
            throw std::runtime_error("file path must be nonempty");
        const fs::path relative{std::string{path}};
        if (relative.is_absolute() || relative.has_root_name() || relative.has_root_directory())
            throw std::runtime_error("file path must be relative: " + relative.generic_string());
        for (const auto &component : relative)
            if (component == "..")
                throw std::runtime_error("file path cannot contain '..': " +
                                         relative.generic_string());

        std::error_code error;
        const fs::path candidate = fs::weakly_canonical(root_ / relative, error);
        if (error)
            throw std::runtime_error("cannot resolve file path '" + relative.generic_string() +
                                     "': " + error.message());
        if (!within(root_, candidate))
            throw std::runtime_error("file path escapes the project root: " +
                                     relative.generic_string());
        if (requireExisting && !fs::exists(candidate, error))
            throw std::runtime_error("file does not exist: " + relative.generic_string());
        if (error)
            throw std::runtime_error("cannot inspect file path '" + relative.generic_string() +
                                     "': " + error.message());
        return candidate;
    }

    std::string FileSystemService::readFile(const std::string_view path) const {
        const fs::path file = resolve(path, true);
        std::ifstream stream{file, std::ios::binary};
        if (!stream)
            throw std::runtime_error("cannot read file: " + std::string{path});
        std::string contents{std::istreambuf_iterator<char>{stream}, {}};
        if (stream.bad())
            throw std::runtime_error("failed reading file: " + std::string{path});
        return contents;
    }

    void FileSystemService::writeFile(const std::string_view path,
                                      const std::string_view contents) const {
        const fs::path file = resolve(path, false);
        std::error_code error;
        if (file.has_parent_path() && !fs::is_directory(file.parent_path(), error))
            throw std::runtime_error("parent directory does not exist: " + std::string{path});
        std::ofstream stream{file, std::ios::binary | std::ios::trunc};
        if (!stream || !stream.write(contents.data(), static_cast<std::streamsize>(contents.size())) ||
            !stream.flush())
            throw std::runtime_error("cannot write file: " + std::string{path});
    }

    void FileSystemService::appendFile(const std::string_view path,
                                       const std::string_view contents) const {
        const fs::path file = resolve(path, false);
        std::error_code error;
        if (file.has_parent_path() && !fs::is_directory(file.parent_path(), error))
            throw std::runtime_error("parent directory does not exist: " + std::string{path});
        std::ofstream stream{file, std::ios::binary | std::ios::app};
        if (!stream || !stream.write(contents.data(), static_cast<std::streamsize>(contents.size())) ||
            !stream.flush())
            throw std::runtime_error("cannot append file: " + std::string{path});
    }

    bool FileSystemService::fileExists(const std::string_view path) const {
        const fs::path file = resolve(path, false);
        std::error_code error;
        return fs::is_regular_file(file, error) && !error;
    }

    bool FileSystemService::directoryExists(const std::string_view path) const {
        const fs::path directory = resolve(path, false);
        std::error_code error;
        return fs::is_directory(directory, error) && !error;
    }

    void FileSystemService::createDirectory(const std::string_view path) const {
        const fs::path directory = resolve(path, false);
        std::error_code error;
        fs::create_directories(directory, error);
        if (error)
            throw std::runtime_error("cannot create directory '" + std::string{path} +
                                     "': " + error.message());
    }

    bool FileSystemService::deleteFile(const std::string_view path) const {
        const fs::path file = resolve(path, false);
        std::error_code error;
        if (!fs::is_regular_file(file, error) || error)
            return false;
        return fs::remove(file, error) && !error;
    }

    bool FileSystemService::deleteDirectory(const std::string_view path) const {
        const fs::path directory = resolve(path, false);
        std::error_code error;
        if (!fs::is_directory(directory, error) || error)
            return false;
        return fs::remove(directory, error) && !error;
    }

    std::vector<std::string> FileSystemService::listDirectory(const std::string_view path) const {
        const fs::path directory = resolve(path, true);
        std::error_code error;
        if (!fs::is_directory(directory, error) || error)
            throw std::runtime_error("not a directory: " + std::string{path});
        std::vector<std::string> names;
        for (const auto &entry : fs::directory_iterator{directory, error}) {
            if (error)
                throw std::runtime_error("cannot list directory '" + std::string{path} +
                                         "': " + error.message());
            names.push_back(entry.path().filename().generic_string());
        }
        if (error)
            throw std::runtime_error("cannot list directory '" + std::string{path} +
                                     "': " + error.message());
        std::sort(names.begin(), names.end());
        return names;
    }

    std::size_t FileSystemService::fileSize(const std::string_view path) const {
        const fs::path file = resolve(path, true);
        std::error_code error;
        const std::uintmax_t size = fs::file_size(file, error);
        if (error || !fs::is_regular_file(file, error) || error)
            throw std::runtime_error("not a regular file: " + std::string{path});
        return static_cast<std::size_t>(size);
    }
}
