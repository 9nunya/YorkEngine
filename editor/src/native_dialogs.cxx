#include "editor/native_dialogs.hxx"

#include <system_error>

#include <nfd.hpp>

namespace york::editor {
    namespace fs = std::filesystem;

    namespace {
        // NFD wants a process-wide init; the guard keeps it for the whole run.
        bool ensureInitialized(std::string *error) {
            static const bool ready = NFD::Init() == NFD_OKAY;
            if (!ready && error)
                *error = NFD::GetError() ? NFD::GetError() : "the native file dialog is unavailable";
            return ready;
        }

        [[nodiscard]] std::string startFolder(const fs::path &start) {
            std::error_code error;
            if (!start.empty() && fs::is_directory(start, error))
                return start.string();
            return {};
        }

        [[nodiscard]] std::vector<nfdu8filteritem_t> items(const std::vector<FileFilter> &filters) {
            std::vector<nfdu8filteritem_t> converted;
            for (const FileFilter &filter : filters)
                converted.push_back({filter.name.c_str(), filter.extensions.c_str()});
            return converted;
        }

        void report(const nfdresult_t result, std::string *error) {
            if (result == NFD_ERROR && error)
                *error = NFD::GetError() ? NFD::GetError() : "the file dialog failed";
        }
    }

    std::optional<fs::path> chooseFile(const std::vector<FileFilter> &filters, const fs::path &start,
                                       std::string *error) {
        if (!ensureInitialized(error))
            return std::nullopt;
        const auto list = items(filters);
        const std::string folder = startFolder(start);
        NFD::UniquePathU8 path;
        const nfdresult_t result = NFD::OpenDialog(path, list.empty() ? nullptr : list.data(),
                                                   static_cast<nfdfiltersize_t>(list.size()),
                                                   folder.empty() ? nullptr : folder.c_str());
        report(result, error);
        if (result != NFD_OKAY)
            return std::nullopt;
        return fs::path{path.get()};
    }

    std::vector<fs::path> chooseFiles(const std::vector<FileFilter> &filters, const fs::path &start,
                                      std::string *error) {
        std::vector<fs::path> chosen;
        if (!ensureInitialized(error))
            return chosen;
        const auto list = items(filters);
        const std::string folder = startFolder(start);
        NFD::UniquePathSet paths;
        const nfdresult_t result = NFD::OpenDialogMultiple(paths, list.empty() ? nullptr : list.data(),
                                                           static_cast<nfdfiltersize_t>(list.size()),
                                                           folder.empty() ? nullptr : folder.c_str());
        report(result, error);
        if (result != NFD_OKAY)
            return chosen;
        nfdpathsetsize_t count = 0;
        NFD::PathSet::Count(paths, count);
        for (nfdpathsetsize_t i = 0; i < count; ++i) {
            NFD::UniquePathSetPathU8 path;
            if (NFD::PathSet::GetPath(paths, i, path) == NFD_OKAY)
                chosen.emplace_back(path.get());
        }
        return chosen;
    }

    std::optional<fs::path> chooseFolder(const fs::path &start, std::string *error) {
        if (!ensureInitialized(error))
            return std::nullopt;
        const std::string folder = startFolder(start);
        NFD::UniquePathU8 path;
        const nfdresult_t result = NFD::PickFolder(path, folder.empty() ? nullptr : folder.c_str());
        report(result, error);
        if (result != NFD_OKAY)
            return std::nullopt;
        return fs::path{path.get()};
    }
}
