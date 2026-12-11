#include "engine/scene/scene_document.hxx"

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <unordered_map>

#include "simdjson.h"

#include "engine/core/instance.hxx"
#include "engine/core/world/world.hxx"
#include "engine/render/landscape_instances.hxx"

namespace york::engine::scene {
    namespace fs = std::filesystem;
    using reflection::PropertyInfo;
    using reflection::PropertyType;
    using reflection::PropertyValue;
    using reflection::Registry;

    namespace {
        // ---- writing -------------------------------------------------------

        void appendEscaped(std::string &out, const std::string_view text) {
            out += '"';
            for (const char raw : text) {
                const auto c = static_cast<unsigned char>(raw);
                switch (c) {
                    case '"': out += "\\\""; break;
                    case '\\': out += "\\\\"; break;
                    case '\n': out += "\\n"; break;
                    case '\r': out += "\\r"; break;
                    case '\t': out += "\\t"; break;
                    default:
                        if (c < 0x20) {
                            constexpr char hex[] = "0123456789abcdef";
                            out += "\\u00";
                            out += hex[c >> 4];
                            out += hex[c & 0xF];
                        } else {
                            out += raw;
                        }
                }
            }
            out += '"';
        }

        // Shortest text that reads back to the same double. JSON has no
        // infinity, yet "unbreakable" limits are infinite, so those are
        // written as the strings "inf" / "-inf".
        void appendNumber(std::string &out, const double value) {
            if (std::isnan(value))
                throw std::runtime_error("cannot save NaN in a scene");
            if (std::isinf(value)) {
                out += value > 0 ? "\"inf\"" : "\"-inf\"";
                return;
            }
            std::array<char, 32> buffer{};
            const auto [end, error] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
            if (error != std::errc{})
                throw std::runtime_error("cannot format a scene number");
            out.append(buffer.data(), end);
        }

        void appendIndent(std::string &out, const int depth) {
            out.append(static_cast<std::size_t>(depth) * 2, ' ');
        }

        class Writer {
        public:
            Writer(const reflection::PropertyContext &context, const KeepPredicate &isEngineOwned)
                : context_{context}, isEngineOwned_{isEngineOwned} {}

            // Ids first, so a reference may point forward in the file.
            void assignIds(const Instance &instance) {
                ids_[&instance] = nextId_++;
                for (const Instance *child : instance.children())
                    assignIds(*child);
            }

            void writeProperties(std::string &out, const Instance &instance, const int depth) {
                out += "{";
                bool first = true;
                for (const PropertyInfo *info : Registry::instance().propertiesOf(instance)) {
                    if (!info->serialized || info->readOnly())
                        continue;
                    if (info->authored && !info->authored(instance))
                        continue;
                    const auto value = info->get(instance, context_);
                    if (!value)
                        continue;
                    out += first ? "\n" : ",\n";
                    first = false;
                    appendIndent(out, depth + 1);
                    appendEscaped(out, info->name);
                    out += ": ";
                    writeValue(out, *info, *value);
                }
                if (!first) {
                    out += '\n';
                    appendIndent(out, depth);
                }
                out += "}";
            }

            void writeInstance(std::string &out, const Instance &instance, const int depth) {
                appendIndent(out, depth);
                out += "{\"class\": ";
                appendEscaped(out, Registry::instance().className(instance));
                out += ", \"id\": ";
                appendNumber(out, static_cast<double>(ids_.at(&instance)));
                out += ",\n";
                appendIndent(out, depth + 1);
                out += "\"properties\": ";
                writeProperties(out, instance, depth + 1);
                if (const auto *terrain = dynamic_cast<const TerrainInstance *>(&instance);
                    terrain && !terrain->sculptEdits().empty()) {
                    out += ",\n";
                    appendIndent(out, depth + 1);
                    out += "\"terrainSculpt\": [";
                    bool first = true;
                    for (const auto &[index, offset] : terrain->sculptEdits()) {
                        if (!first) out += ", ";
                        first = false;
                        out += '[';
                        appendNumber(out, static_cast<double>(index));
                        out += ", ";
                        appendNumber(out, offset);
                        out += ']';
                    }
                    out += ']';
                }

                if (const auto *terrain = dynamic_cast<const TerrainInstance *>(&instance);
                    terrain && !terrain->wearPaint().empty()) {
                    out += ",\n";
                    appendIndent(out, depth + 1);
                    out += "\"terrainWear\": [";
                    bool first = true;
                    for (const auto &[index, amount] : terrain->wearPaint()) {
                        if (!first) out += ", ";
                        first = false;
                        out += '[';
                        appendNumber(out, static_cast<double>(index));
                        out += ", ";
                        appendNumber(out, amount);
                        out += ']';
                    }
                    out += ']';
                }
                if (const auto *forest = dynamic_cast<const ForestInstance *>(&instance);
                    forest && !forest->handPlacedTrees().empty()) {
                    // [x, z, scale, yaw, variant] per hand-placed tree.
                    out += ",\n";
                    appendIndent(out, depth + 1);
                    out += "\"forestTrees\": [";
                    bool first = true;
                    for (const ForestInstance::Tree &tree : forest->handPlacedTrees()) {
                        if (!first) out += ", ";
                        first = false;
                        out += '[';
                        appendNumber(out, tree.position.x);
                        out += ", ";
                        appendNumber(out, tree.position.z);
                        out += ", ";
                        appendNumber(out, tree.scale);
                        out += ", ";
                        appendNumber(out, tree.yaw);
                        out += ", ";
                        appendNumber(out, static_cast<double>(tree.variant));
                        out += ']';
                    }
                    out += ']';
                }

                const auto children = instance.children();
                if (!children.empty()) {
                    out += ",\n";
                    appendIndent(out, depth + 1);
                    out += "\"children\": [\n";
                    for (std::size_t i = 0; i < children.size(); ++i) {
                        writeInstance(out, *children[i], depth + 2);
                        out += i + 1 < children.size() ? ",\n" : "\n";
                    }
                    appendIndent(out, depth + 1);
                    out += "]";
                }
                out += "}";
            }

        private:
            void writeValue(std::string &out, const PropertyInfo &info, const PropertyValue &value) {
                std::visit([&](const auto &held) {
                    using T = std::decay_t<decltype(held)>;
                    if constexpr (std::is_same_v<T, bool>) {
                        out += held ? "true" : "false";
                    } else if constexpr (std::is_same_v<T, double>) {
                        appendNumber(out, held);
                    } else if constexpr (std::is_same_v<T, std::string>) {
                        appendEscaped(out, held);
                    } else if constexpr (std::is_same_v<T, glm::vec3>) {
                        out += '[';
                        appendNumber(out, held.x);
                        out += ", ";
                        appendNumber(out, held.y);
                        out += ", ";
                        appendNumber(out, held.z);
                        out += ']';
                    } else if constexpr (std::is_same_v<T, glm::vec2>) {
                        out += '[';
                        appendNumber(out, held.x);
                        out += ", ";
                        appendNumber(out, held.y);
                        out += ']';
                    } else if constexpr (std::is_same_v<T, glm::vec4>) {
                        out += '[';
                        appendNumber(out, held.x);
                        out += ", ";
                        appendNumber(out, held.y);
                        out += ", ";
                        appendNumber(out, held.z);
                        out += ", ";
                        appendNumber(out, held.w);
                        out += ']';
                    } else if constexpr (std::is_same_v<T, glm::quat>) {
                        // Stored x, y, z, w.
                        out += '[';
                        appendNumber(out, held.x);
                        out += ", ";
                        appendNumber(out, held.y);
                        out += ", ";
                        appendNumber(out, held.z);
                        out += ", ";
                        appendNumber(out, held.w);
                        out += ']';
                    } else {
                        const auto found = held != nullptr ? ids_.find(held) : ids_.end();
                        if (found == ids_.end()) {
                            // Outside the saved scene (or nil): kept as null.
                            out += "null";
                        } else {
                            appendNumber(out, static_cast<double>(found->second));
                        }
                    }
                }, value);
                (void) info;
            }

            const reflection::PropertyContext &context_;
            const KeepPredicate &isEngineOwned_;
            std::unordered_map<const Instance *, std::uint64_t> ids_;
            std::uint64_t nextId_{1};
        };

        // ---- reading -------------------------------------------------------

        [[noreturn]] void fail(const std::string &path, const std::string &message) {
            throw std::runtime_error("scene " + path + ": " + message);
        }

        [[nodiscard]] double readNumber(const simdjson::dom::element element, const std::string &path) {
            double number{};
            if (element.get(number) == simdjson::SUCCESS)
                return number;
            int64_t integer{};
            if (element.get(integer) == simdjson::SUCCESS)
                return static_cast<double>(integer);
            uint64_t unsignedInteger{};
            if (element.get(unsignedInteger) == simdjson::SUCCESS)
                return static_cast<double>(unsignedInteger);
            std::string_view text;
            if (element.get(text) == simdjson::SUCCESS) {
                if (text == "inf") return std::numeric_limits<double>::infinity();
                if (text == "-inf") return -std::numeric_limits<double>::infinity();
            }
            fail(path, "expected a number");
        }

        template <std::size_t N>
        [[nodiscard]] std::array<float, N> readNumbers(const simdjson::dom::element element, const std::string &path) {
            simdjson::dom::array array;
            if (element.get(array) != simdjson::SUCCESS || array.size() != N)
                fail(path, "expected an array of " + std::to_string(N) + " numbers");
            std::array<float, N> values{};
            std::size_t index = 0;
            for (const simdjson::dom::element item : array) {
                values[index] = static_cast<float>(readNumber(item, path + "[" + std::to_string(index) + "]"));
                ++index;
            }
            return values;
        }

        struct PendingReference {
            Instance *owner;
            const PropertyInfo *property;
            std::uint64_t target;
            std::string path;
        };

        class Reader {
        public:
            explicit Reader(const reflection::PropertyContext &context) : context_{context} {}

            [[nodiscard]] PropertyValue readValue(const PropertyInfo &info, const simdjson::dom::element element,
                                                  const std::string &path) {
                switch (info.type) {
                    case PropertyType::Bool: {
                        bool value{};
                        if (element.get(value) != simdjson::SUCCESS)
                            fail(path, "expected true or false");
                        return value;
                    }
                    case PropertyType::Number:
                    case PropertyType::Angle:
                        return readNumber(element, path);
                    case PropertyType::String:
                    case PropertyType::Enum: {
                        std::string_view text;
                        if (element.get(text) != simdjson::SUCCESS)
                            fail(path, "expected text");
                        return std::string{text};
                    }
                    case PropertyType::Vector3:
                    case PropertyType::Color: {
                        const auto v = readNumbers<3>(element, path);
                        return glm::vec3{v[0], v[1], v[2]};
                    }
                    case PropertyType::Rotation: {
                        const auto v = readNumbers<4>(element, path);
                        return glm::quat{v[3], v[0], v[1], v[2]};
                    }
                    case PropertyType::Vector2:
                    case PropertyType::UDim: {
                        const auto v = readNumbers<2>(element, path);
                        return glm::vec2{v[0], v[1]};
                    }
                    case PropertyType::Vector4:
                    case PropertyType::UDim2: {
                        const auto v = readNumbers<4>(element, path);
                        return glm::vec4{v[0], v[1], v[2], v[3]};
                    }
                    case PropertyType::InstanceRef:
                        break;
                }
                fail(path, "references are resolved separately");
            }

            [[nodiscard]] std::unique_ptr<Instance> readInstance(const simdjson::dom::element element,
                                                                 const std::string &path) {
                simdjson::dom::object object;
                if (element.get(object) != simdjson::SUCCESS)
                    fail(path, "expected an object");

                std::string_view className;
                if (object["class"].get(className) != simdjson::SUCCESS)
                    fail(path, "missing \"class\"");
                const reflection::ClassInfo *info = Registry::instance().find(className);
                if (info == nullptr || !info->create)
                    fail(path, "unknown or non-creatable class '" + std::string{className} + "'");
                auto instance = info->create();

                simdjson::dom::element idField;
                if (object["id"].get(idField) != simdjson::SUCCESS)
                    fail(path, "missing \"id\"");
                const double rawId = readNumber(idField, path + ".id");
                if (rawId < 1.0 || rawId != std::floor(rawId))
                    fail(path + ".id", "ids are positive whole numbers");
                const auto id = static_cast<std::uint64_t>(rawId);
                if (!byId_.emplace(id, instance.get()).second)
                    fail(path, "duplicate id " + std::to_string(id));

                simdjson::dom::object properties;
                if (const auto field = object["properties"]; field.error() == simdjson::SUCCESS) {
                    if (field.get(properties) != simdjson::SUCCESS)
                        fail(path + ".properties", "expected an object");
                    for (const auto [key, value] : properties) {
                        const std::string propertyPath = path + ".properties." + std::string{key};
                        const PropertyInfo *property = Registry::instance().property(*instance, key);
                        if (property == nullptr || property->readOnly() || !property->serialized) {
                            warnings_.push_back(propertyPath + ": unknown property, ignored");
                            continue;
                        }
                        if (property->type == PropertyType::InstanceRef) {
                            if (value.is_null())
                                continue;
                            references_.push_back({
                                instance.get(), property,
                                static_cast<std::uint64_t>(readNumber(value, propertyPath)), propertyPath});
                            continue;
                        }
                        try {
                            property->set(*instance, readValue(*property, value, propertyPath), context_);
                        } catch (const std::invalid_argument &error) {
                            fail(propertyPath, error.what());
                        }
                    }
                }

                if (const auto field = object["terrainSculpt"]; field.error() == simdjson::SUCCESS) {
                    auto *terrain = dynamic_cast<TerrainInstance *>(instance.get());
                    if (!terrain) fail(path + ".terrainSculpt", "only Terrain may have sculpt edits");
                    simdjson::dom::array entries;
                    if (field.get(entries) != simdjson::SUCCESS) fail(path + ".terrainSculpt", "expected an array");
                    TerrainInstance::SculptEdits edits;
                    for (const auto entry : entries) {
                        simdjson::dom::array pair;
                        if (entry.get(pair) != simdjson::SUCCESS || pair.size() != 2)
                            fail(path + ".terrainSculpt", "expected [index, offset]");
                        auto item = pair.begin();
                        const double index = readNumber(*item, path + ".terrainSculpt.index");
                        ++item;
                        const double offset = readNumber(*item, path + ".terrainSculpt.offset");
                        const auto count = static_cast<double>(terrain->resolution()) * terrain->resolution();
                        if (!std::isfinite(index) || index < 0 || index >= count || std::floor(index) != index ||
                            !std::isfinite(offset) || std::abs(offset) > 100000.0)
                            fail(path + ".terrainSculpt", "invalid index or offset");
                        if (!edits.emplace(static_cast<std::uint32_t>(index), static_cast<float>(offset)).second)
                            fail(path + ".terrainSculpt", "duplicate sample index");
                    }
                    terrain->setSculptEdits(std::move(edits));
                }

                if (const auto field = object["terrainWear"]; field.error() == simdjson::SUCCESS) {
                    auto *terrain = dynamic_cast<TerrainInstance *>(instance.get());
                    if (!terrain) fail(path + ".terrainWear", "only Terrain may have wear paint");
                    simdjson::dom::array entries;
                    if (field.get(entries) != simdjson::SUCCESS) fail(path + ".terrainWear", "expected an array");
                    TerrainInstance::WearPaint wear;
                    for (const auto entry : entries) {
                        simdjson::dom::array pair;
                        if (entry.get(pair) != simdjson::SUCCESS || pair.size() != 2)
                            fail(path + ".terrainWear", "expected [index, amount]");
                        auto item = pair.begin();
                        const double index = readNumber(*item, path + ".terrainWear.index");
                        ++item;
                        const double amount = readNumber(*item, path + ".terrainWear.amount");
                        const auto count = static_cast<double>(terrain->resolution()) * terrain->resolution();
                        if (!std::isfinite(index) || index < 0 || index >= count || std::floor(index) != index ||
                            !std::isfinite(amount) || amount < 0.0 || amount > 1.0)
                            fail(path + ".terrainWear", "invalid index or amount");
                        if (!wear.emplace(static_cast<std::uint32_t>(index), static_cast<float>(amount)).second)
                            fail(path + ".terrainWear", "duplicate sample index");
                    }
                    terrain->setWearPaint(std::move(wear));
                }

                if (const auto field = object["forestTrees"]; field.error() == simdjson::SUCCESS) {
                    auto *forest = dynamic_cast<ForestInstance *>(instance.get());
                    if (!forest) fail(path + ".forestTrees", "only a Forest may have placed trees");
                    simdjson::dom::array entries;
                    if (field.get(entries) != simdjson::SUCCESS) fail(path + ".forestTrees", "expected an array");
                    std::vector<ForestInstance::Tree> trees;
                    trees.reserve(entries.size());
                    for (const auto entry : entries) {
                        simdjson::dom::array values;
                        if (entry.get(values) != simdjson::SUCCESS || values.size() != 5)
                            fail(path + ".forestTrees", "expected [x, z, scale, yaw, variant]");
                        double v[5];
                        int k = 0;
                        for (const auto value : values) {
                            v[k] = readNumber(value, path + ".forestTrees");
                            ++k;
                        }
                        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2]) || v[2] < 0.01 ||
                            v[2] > 100.0 || !std::isfinite(v[3]) || !std::isfinite(v[4]) || v[4] < 0 ||
                            v[4] > 4294967295.0 || std::floor(v[4]) != v[4])
                            fail(path + ".forestTrees", "invalid tree");
                        trees.push_back({.position = {static_cast<float>(v[0]), 0.0f, static_cast<float>(v[1])},
                                         .yaw = static_cast<float>(v[3]), .scale = static_cast<float>(v[2]),
                                         .variant = static_cast<std::uint32_t>(v[4])});
                    }
                    forest->setHandPlacedTrees(std::move(trees));
                }

                if (const auto field = object["children"]; field.error() == simdjson::SUCCESS) {
                    simdjson::dom::array children;
                    if (field.get(children) != simdjson::SUCCESS)
                        fail(path + ".children", "expected an array");
                    std::size_t index = 0;
                    for (const simdjson::dom::element child : children) {
                        instance->addChild(readInstance(child, path + ".children[" + std::to_string(index) + "]"));
                        ++index;
                    }
                }
                return instance;
            }

            void resolveReferences() {
                for (const PendingReference &reference : references_) {
                    const auto found = byId_.find(reference.target);
                    if (found == byId_.end()) {
                        warnings_.push_back(reference.path + ": no instance with id " +
                                            std::to_string(reference.target) + ", left empty");
                        continue;
                    }
                    try {
                        reference.property->set(*reference.owner, found->second, context_);
                    } catch (const std::invalid_argument &error) {
                        fail(reference.path, error.what());
                    }
                }
            }

            std::vector<std::string> warnings_;

        private:
            const reflection::PropertyContext &context_;
            std::unordered_map<std::uint64_t, Instance *> byId_;
            std::vector<PendingReference> references_;
        };
    }

    std::string serialize(const World &world, const reflection::PropertyContext &context,
                          const KeepPredicate &isEngineOwned) {
        Writer writer{context, isEngineOwned};
        std::vector<const Instance *> roots;
        for (const Instance *child : world.children())
            if (!isEngineOwned || !isEngineOwned(*child))
                roots.push_back(child);
        for (const Instance *root : roots)
            writer.assignIds(*root);

        std::string out;
        out += "{\n  \"format\": \"york.scene\",\n  \"schemaVersion\": ";
        appendNumber(out, kSchemaVersion);
        out += ",\n  \"world\": {\"properties\": ";
        writer.writeProperties(out, world, 1);
        out += "},\n  \"instances\": [";
        for (std::size_t i = 0; i < roots.size(); ++i) {
            out += i == 0 ? "\n" : ",\n";
            writer.writeInstance(out, *roots[i], 2);
        }
        out += roots.empty() ? "]\n}\n" : "\n  ]\n}\n";
        return out;
    }

    std::string serializeInstances(const std::span<const Instance *const> roots,
                                   const reflection::PropertyContext &context) {
        const KeepPredicate none;
        Writer writer{context, none};
        for (const Instance *root : roots)
            writer.assignIds(*root);
        std::string out;
        out += "{\n  \"format\": \"york.scene\",\n  \"schemaVersion\": ";
        appendNumber(out, kSchemaVersion);
        out += ",\n  \"instances\": [";
        for (std::size_t i = 0; i < roots.size(); ++i) {
            out += i == 0 ? "\n" : ",\n";
            writer.writeInstance(out, *roots[i], 2);
        }
        out += roots.empty() ? "]\n}\n" : "\n  ]\n}\n";
        return out;
    }

    ParsedScene parse(const std::string_view json, const reflection::PropertyContext &context) {
        if (!simdjson::validate_utf8(json.data(), json.size()))
            fail("$", "file is not valid UTF-8");
        simdjson::dom::parser parser;
        const simdjson::padded_string padded{json};
        simdjson::dom::element document;
        if (const auto error = parser.parse(padded).get(document); error)
            fail("$", std::string{"invalid JSON: "} + simdjson::error_message(error));

        simdjson::dom::object root;
        if (document.get(root) != simdjson::SUCCESS)
            fail("$", "expected an object");
        std::string_view format;
        if (root["format"].get(format) != simdjson::SUCCESS || format != "york.scene")
            fail("$.format", "not a York scene (expected \"york.scene\")");
        simdjson::dom::element versionField;
        if (root["schemaVersion"].get(versionField) != simdjson::SUCCESS)
            fail("$.schemaVersion", "missing");
        const double version = readNumber(versionField, "$.schemaVersion");
        if (version != kSchemaVersion)
            fail("$.schemaVersion", "unsupported version " + std::to_string(static_cast<long long>(version)) +
                 "; this editor reads version " + std::to_string(kSchemaVersion));

        Reader reader{context};
        ParsedScene parsed;
        simdjson::dom::array instances;
        if (root["instances"].get(instances) != simdjson::SUCCESS)
            fail("$.instances", "expected an array");
        std::size_t index = 0;
        for (const simdjson::dom::element element : instances) {
            parsed.roots.push_back(reader.readInstance(element, "$.instances[" + std::to_string(index) + "]"));
            ++index;
        }
        reader.resolveReferences();

        // World properties are applied on attach, against the live World.
        if (const auto worldField = root["world"]; worldField.error() == simdjson::SUCCESS) {
            simdjson::dom::object worldProperties;
            if (worldField["properties"].get(worldProperties) == simdjson::SUCCESS) {
                const World probe;
                for (const auto [key, value] : worldProperties) {
                    const std::string path = "$.world.properties." + std::string{key};
                    const PropertyInfo *property = Registry::instance().property(probe, key);
                    if (property == nullptr || property->readOnly() ||
                        property->type == PropertyType::InstanceRef) {
                        reader.warnings_.push_back(path + ": unknown property, ignored");
                        continue;
                    }
                    parsed.worldProperties.emplace_back(property, reader.readValue(*property, value, path));
                }
            }
        }
        parsed.warnings = std::move(reader.warnings_);
        return parsed;
    }

    void replaceWorldContent(World &world, ParsedScene scene, const reflection::PropertyContext &context,
                             const KeepPredicate &isEngineOwned) {
        for (Instance *child : world.children())
            if (!isEngineOwned || !isEngineOwned(*child))
                child->destroy();
        for (auto &root : scene.roots)
            world.addChild(std::move(root));
        for (const auto &[property, value] : scene.worldProperties) {
            try {
                property->set(world, value, context);
            } catch (const std::invalid_argument &) {
                // Gravity without a simulation: nothing to apply it to.
            }
        }
    }

    std::string readFile(const fs::path &path) {
        std::ifstream file{path, std::ios::binary};
        if (!file)
            throw std::runtime_error("cannot open " + path.string());
        return {std::istreambuf_iterator<char>{file}, {}};
    }

    void writeFileAtomically(const fs::path &path, const std::string_view content) {
        std::error_code error;
        if (path.has_parent_path())
            fs::create_directories(path.parent_path(), error);
        if (error)
            throw std::runtime_error("cannot create " + path.parent_path().string() + ": " + error.message());

        const fs::path staged = path.parent_path() /
            ("." + path.filename().string() + ".saving-" +
             std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        {
            std::ofstream file{staged, std::ios::binary | std::ios::trunc};
            if (!file)
                throw std::runtime_error("cannot write " + staged.string());
            file.write(content.data(), static_cast<std::streamsize>(content.size()));
            file.flush();
            if (!file) {
                file.close();
                fs::remove(staged, error);
                throw std::runtime_error("writing " + path.string() + " failed");
            }
        }
        fs::rename(staged, path, error);
        if (error) {
            std::error_code ignored;
            fs::remove(staged, ignored);
            throw std::runtime_error("cannot replace " + path.string() + ": " + error.message());
        }
    }
}
