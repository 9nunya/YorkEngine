#include "editor/editor_config.hxx"

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "simdjson.h"

#include "engine/scene/scene_document.hxx"

namespace york::editor {
    namespace fs = std::filesystem;

    namespace {
        [[nodiscard]] std::string quote(const std::string_view text) {
            std::string out = "\"";
            for (const char c : text) {
                if (c == '"' || c == '\\') out += '\\';
                if (static_cast<unsigned char>(c) < 0x20) continue;
                out += c;
            }
            return out + "\"";
        }
    }

    fs::path EditorConfig::directory() {
#if defined(_WIN32)
        if (const char *appData = std::getenv("APPDATA"))
            return fs::path{appData} / "YorkEditor";
#elif defined(__APPLE__)
        if (const char *home = std::getenv("HOME"))
            return fs::path{home} / "Library" / "Application Support" / "YorkEditor";
#else
        if (const char *config = std::getenv("XDG_CONFIG_HOME"); config && *config)
            return fs::path{config} / "york-editor";
        if (const char *home = std::getenv("HOME"))
            return fs::path{home} / ".config" / "york-editor";
#endif
        return {};
    }

    EditorConfig EditorConfig::load(const fs::path &directory) {
        EditorConfig config;
        if (directory.empty())
            return config;
        std::string text;
        try {
            text = engine::scene::readFile(directory / "editor.json");
        } catch (const std::exception &) {
            return config; // first run
        }
        simdjson::dom::parser parser;
        simdjson::dom::element root;
        if (parser.parse(text).get(root) != simdjson::SUCCESS)
            return config; // unreadable config: start fresh rather than fail

        simdjson::dom::array recents;
        if (root["recentProjects"].get(recents) == simdjson::SUCCESS)
            for (const simdjson::dom::element entry : recents) {
                std::string_view path;
                if (entry.get(path) == simdjson::SUCCESS)
                    config.recentProjects.emplace_back(std::string{path});
            }
        simdjson::dom::object panels;
        if (root["panels"].get(panels) == simdjson::SUCCESS)
            for (const auto [key, value] : panels) {
                bool shown{};
                if (value.get(shown) == simdjson::SUCCESS)
                    config.panels[std::string{key}] = shown;
            }
        const auto number = [&](const char *key, float &target) {
            double value{};
            if (root[key].get(value) == simdjson::SUCCESS)
                target = static_cast<float>(value);
        };
        const auto flag = [&](const char *key, bool &target) {
            bool value{};
            if (root[key].get(value) == simdjson::SUCCESS)
                target = value;
        };
        number("moveSnap", config.moveSnap);
        number("rotateSnap", config.rotateSnap);
        number("cameraSpeed", config.cameraSpeed);
        number("autosaveSeconds", config.autosaveSeconds);
        flag("moveSnapEnabled", config.moveSnapEnabled);
        flag("rotateSnapEnabled", config.rotateSnapEnabled);
        flag("breakOnError", config.breakOnError);
        return config;
    }

    void EditorConfig::save(const fs::path &directory) const {
        if (directory.empty())
            return;
        std::string out = "{\n  \"recentProjects\": [";
        for (std::size_t i = 0; i < recentProjects.size(); ++i)
            out += (i ? ", " : "") + quote(recentProjects[i].generic_string());
        out += "],\n  \"panels\": {";
        bool first = true;
        for (const auto &[id, shown] : panels) {
            out += (first ? "" : ", ") + quote(id) + ": " + (shown ? "true" : "false");
            first = false;
        }
        out += "},\n";
        out += "  \"moveSnap\": " + std::to_string(moveSnap) + ",\n";
        out += "  \"rotateSnap\": " + std::to_string(rotateSnap) + ",\n";
        out += "  \"moveSnapEnabled\": " + std::string{moveSnapEnabled ? "true" : "false"} + ",\n";
        out += "  \"rotateSnapEnabled\": " + std::string{rotateSnapEnabled ? "true" : "false"} + ",\n";
        out += "  \"cameraSpeed\": " + std::to_string(cameraSpeed) + ",\n";
        out += "  \"autosaveSeconds\": " + std::to_string(autosaveSeconds) + ",\n";
        out += "  \"breakOnError\": " + std::string{breakOnError ? "true" : "false"} + "\n}\n";
        try {
            engine::scene::writeFileAtomically(directory / "editor.json", out);
        } catch (const std::exception &) {
            // Preferences are a convenience; never fail an editor action on them.
        }
    }

    void EditorConfig::touchRecent(const fs::path &manifest) {
        std::error_code error;
        const fs::path canonical = fs::weakly_canonical(manifest, error);
        std::erase(recentProjects, canonical);
        recentProjects.insert(recentProjects.begin(), canonical);
        if (recentProjects.size() > 10)
            recentProjects.resize(10);
    }
}
