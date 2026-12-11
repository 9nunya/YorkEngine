#include "engine/project/asset_database.hxx"

#include <array>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <stdexcept>
#include <system_error>

#include "assets/gltf_importer.hxx"
#include "assets/image_decode.hxx"
#include "assets/obj_importer.hxx"
#include "engine/animation/animation_document.hxx"
#include "engine/animation/motion_database.hxx"
#include "engine/audio/audio_decode.hxx"
#include "engine/ui/font.hxx"
#include "simdjson.h"
#include "util/logger.hxx"

namespace york::engine {
    namespace {
        namespace fs = std::filesystem;
        constexpr std::string_view suffix = ".yorkasset";

        bool within(const fs::path &root, const fs::path &path) {
            auto component = path.begin();
            for (auto part = root.begin(); part != root.end(); ++part, ++component)
                if (component == path.end() || *part != *component) return false;
            return true;
        }

        fs::path checkedSource(const Project &project, const fs::path &relative) {
            const auto source = project.resolve(relative);
            if (!fs::is_regular_file(source))
                throw std::runtime_error("asset source is not a regular file: " + relative.generic_string());
            for (const auto &root : project.assetRoots)
                if (within(project.resolve(root), source)) return source;
            throw std::runtime_error("asset is outside project asset roots: " + relative.generic_string());
        }

        bool validId(std::string_view id) {
            if (id.size() != 36) return false;
            for (size_t i = 0; i < id.size(); ++i) {
                if (i == 8 || i == 13 || i == 18 || i == 23) {
                    if (id[i] != '-') return false;
                } else if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) return false;
            }
            return id[14] == '4' && (id[19] == '8' || id[19] == '9' || id[19] == 'a' || id[19] == 'b');
        }

        std::string newId() {
            std::random_device random;
            std::array<unsigned char, 16> bytes{};
            for (auto &byte : bytes) byte = static_cast<unsigned char>(random());
            bytes[6] = (bytes[6] & 0x0f) | 0x40;
            bytes[8] = (bytes[8] & 0x3f) | 0x80;
            std::ostringstream out;
            out << std::hex << std::setfill('0');
            for (size_t i = 0; i < bytes.size(); ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10) out << '-';
                out << std::setw(2) << static_cast<unsigned>(bytes[i]);
            }
            return out.str();
        }

        std::string sourceType(const fs::path &source) {
            auto ext = source.extension().string();
            for (auto &ch : ext) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            if (ext == ".gltf" || ext == ".glb") return "gltf";
            if (ext == ".obj") return "obj";
            if (ext == ".yorkanim") return "animation";
            if (ext == ".yorkmotion") return "motion";
            if (ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".bmp" || ext == ".tga") return "image";
            if (ext == ".wav" || ext == ".ogg" || ext == ".mp3" || ext == ".flac") return "audio";
            if (ext == ".ttf" || ext == ".otf") return "font";
            return "unknown";
        }

        std::string contentHash(const fs::path &path) {
            std::ifstream file{path, std::ios::binary};
            if (!file) throw std::runtime_error("cannot read asset: " + path.generic_string());
            // FNV-1a is used only as a change detector, not for security.
            std::uint64_t hash = 14695981039346656037ull;
            char buffer[8192];
            while (file.read(buffer, sizeof(buffer)) || file.gcount())
                for (std::streamsize i = 0; i < file.gcount(); ++i) {
                    hash ^= static_cast<unsigned char>(buffer[i]);
                    hash *= 1099511628211ull;
                }
            if (file.bad()) throw std::runtime_error("failed reading asset: " + path.generic_string());
            std::ostringstream out;
            out << "fnv1a64:" << std::hex << std::setfill('0') << std::setw(16) << hash;
            return out.str();
        }

        fs::path sidecarFor(const fs::path &source) { return fs::path{source.string() + std::string{suffix}}; }

        std::string readId(const fs::path &sidecar) {
            simdjson::dom::parser parser;
            simdjson::dom::object object;
            if (parser.load(sidecar.string()).get(object))
                throw std::runtime_error("invalid asset sidecar: " + sidecar.generic_string());
            bool seenVersion = false, seenId = false;
            std::string id;
            for (auto field : object) {
                if (field.key == "schemaVersion" && !seenVersion) {
                    seenVersion = true;
                    std::uint64_t version{};
                    if (field.value.get(version) || version != 1)
                        throw std::runtime_error("unsupported asset sidecar version: " + sidecar.generic_string());
                } else if (field.key == "id" && !seenId) {
                    seenId = true;
                    std::string_view value;
                    if (field.value.get(value)) throw std::runtime_error("invalid asset ID: " + sidecar.generic_string());
                    id = value;
                } else throw std::runtime_error("unknown or duplicate asset sidecar field: " + sidecar.generic_string());
            }
            if (!seenVersion || !seenId || !validId(id))
                throw std::runtime_error("invalid asset identity: " + sidecar.generic_string());
            return id;
        }

        AssetRecord makeRecord(const Project &project, const fs::path &relative) {
            const auto source = checkedSource(project, relative);
            const auto sidecar = sidecarFor(source);
            if (fs::is_symlink(sidecar) || !fs::is_regular_file(sidecar))
                LOG_WARN("missing or unsafe asset sidecar for: {}", relative.generic_string());
            return {readId(sidecar), relative, sourceType(source), contentHash(source)};
        }
    }

    struct AssetDatabase::Index {
        std::mutex mutex;
        std::map<std::string, fs::path> byId;  // asset ID -> project-relative source
    };

    AssetDatabase::AssetDatabase(Project project)
        : project_{std::move(project)}, index_{std::make_shared<Index>()} { ProjectManager::validate(project_); }

    std::optional<fs::path> AssetDatabase::locate(const std::string_view id) const {
        const fs::path root = project_.manifest.parent_path();
        const auto stillThere = [&](const fs::path &relative) {
            std::error_code ec;
            return fs::is_regular_file(root / relative, ec);
        };
        std::scoped_lock lock(index_->mutex);
        if (const auto found = index_->byId.find(std::string{id}); found != index_->byId.end() && stillThere(found->second))
            return found->second;
        // Unknown or moved: read every sidecar again (names and IDs only; no
        // file is hashed). Broken sidecars are skipped here; scan() reports them.
        index_->byId.clear();
        for (const auto &assetRoot : project_.assetRoots) {
            std::error_code ec;
            for (fs::recursive_directory_iterator it{project_.resolve(assetRoot), ec}, end; !ec && it != end; it.increment(ec)) {
                const auto &entry = *it;
                if (!entry.is_regular_file(ec) || entry.is_symlink(ec)) continue;
                const auto filename = entry.path().string();
                if (!filename.ends_with(suffix)) continue;
                try {
                    const fs::path source{filename.substr(0, filename.size() - suffix.size())};
                    index_->byId.emplace(readId(entry.path()), source.lexically_relative(root));
                } catch (const std::exception &) {
                    continue;
                }
            }
        }
        const auto found = index_->byId.find(std::string{id});
        if (found == index_->byId.end()) return std::nullopt;
        return found->second;
    }

    std::vector<AssetRecord> AssetDatabase::scan() const {
        std::map<std::string, fs::path> identities;
        std::map<fs::path, AssetRecord> records;
        const fs::path root = project_.manifest.parent_path();
        for (const auto &assetRoot : project_.assetRoots) {
            for (const auto &entry : fs::recursive_directory_iterator(project_.resolve(assetRoot))) {
                const auto path = entry.path();
                if (entry.is_symlink())
                    throw std::runtime_error("symlinks in asset roots are not supported: " + path.generic_string());
                if (!entry.is_regular_file() || path.filename() == ".gitkeep") continue;
                const auto filename = path.string();
                const bool sidecar = filename.ends_with(suffix);
                const fs::path source = sidecar ? fs::path{filename.substr(0, filename.size() - suffix.size())} : path;
                const auto relative = source.lexically_relative(root);
                if (records.contains(relative)) continue;
                auto record = makeRecord(project_, relative);
                const auto [found, inserted] = identities.emplace(record.id, relative);
                if (!inserted && found->second != relative)
                    throw std::runtime_error("duplicate asset ID " + record.id + ": " + found->second.generic_string() + " and " + relative.generic_string());
                records.emplace(relative, std::move(record));
            }
        }
        std::vector<AssetRecord> result;
        for (auto &[path, record] : records) result.push_back(std::move(record));
        return result;
    }

    AssetRecord AssetDatabase::registerSource(const fs::path &relative) const {
        const auto source = checkedSource(project_, relative);
        const auto sidecar = sidecarFor(source);
        if (fs::exists(sidecar) || fs::is_symlink(sidecar))
            throw std::runtime_error("asset sidecar already exists: " + sidecar.generic_string());
        const std::string id = newId();
        // A private staging directory and hard-link creation ensure concurrent
        // registration cannot overwrite another sidecar.
        const auto staging = sidecar.parent_path() / (".york-asset-" + id);
        if (!fs::create_directory(staging)) throw std::runtime_error("cannot create asset staging directory");
        try {
            const auto temp = staging / "sidecar";
            std::ofstream file{temp, std::ios::binary};
            if (!file || !(file << "{\"schemaVersion\":1,\"id\":\"" << id << "\"}\n") || !file.flush())
                throw std::runtime_error("cannot write asset sidecar: " + sidecar.generic_string());
            file.close();
            fs::create_hard_link(temp, sidecar);
            fs::remove_all(staging);
        } catch (...) {
            std::error_code ignored;
            fs::remove_all(staging, ignored);
            throw;
        }
        return makeRecord(project_, relative);
    }

    std::optional<AssetRecord> AssetDatabase::find(std::string_view id) const {
        for (auto &record : scan()) if (record.id == id) return record;
        return std::nullopt;
    }

    void AssetDatabase::inspect(const AssetRecord &asset) const {
        const auto current = makeRecord(project_, asset.source);
        if (current.id != asset.id) throw std::runtime_error("asset ID changed: " + asset.source.generic_string());
        const auto source = checkedSource(project_, asset.source);
        try {
            if (current.type == "gltf") (void)assets::GltfImporter{}.load(source);
            else if (current.type == "obj") (void)assets::ObjImporter{}.load(source);
            else if (current.type == "animation") {
                std::ifstream file{source, std::ios::binary};
                const std::string data{std::istreambuf_iterator<char>{file}, {}};
                if (!file || file.bad()) throw std::runtime_error("cannot read animation");
                const auto clip = parseAnimationDocument(data);
                if (clip.channels.empty()) throw std::runtime_error("animation has no keyframes");
            } else if (current.type == "image") {
                std::ifstream file{source, std::ios::binary};
                std::vector<uint8_t> data{std::istreambuf_iterator<char>{file}, {}};
                if (!file || file.bad()) throw std::runtime_error("cannot read image");
                (void)assets::decodeImage(source.filename().string(), {}, data);
            } else if (current.type == "audio") {
                std::ifstream file{source, std::ios::binary};
                const std::string data{std::istreambuf_iterator<char>{file}, {}};
                if (!file || file.bad()) throw std::runtime_error("cannot read audio");
                (void)audio::probe(data);
            } else if (current.type == "motion") {
                std::ifstream file{source, std::ios::binary};
                const std::string data{std::istreambuf_iterator<char>{file}, {}};
                if (!file || file.bad()) throw std::runtime_error("cannot read motion database");
                (void)MotionDatabase::parse(data);
            } else if (current.type == "font") {
                std::ifstream file{source, std::ios::binary};
                std::string data{std::istreambuf_iterator<char>{file}, {}};
                if (!file || file.bad()) throw std::runtime_error("cannot read font");
                (void)ui::FontFace{std::move(data)};
            } else throw std::runtime_error("unsupported asset format");
        } catch (const std::exception &error) {
            throw std::runtime_error("asset import failed for '" + asset.source.generic_string() + "': " + error.what());
        }
    }
}
