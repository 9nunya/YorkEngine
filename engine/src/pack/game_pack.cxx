#include "engine/pack/game_pack.hxx"

#include <cstring>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace york::engine::pack {
    namespace {
        constexpr char kMagic[4]{'Y', 'P', 'A', 'K'};
        constexpr char kFooter[8]{'Y', 'P', 'A', 'K', 'E', 'N', 'D', '!'};

        void putU32(std::string &out, const std::uint32_t value) {
            for (int i = 0; i < 4; ++i)
                out += static_cast<char>((value >> (i * 8)) & 0xFF);
        }

        void putU64(std::string &out, const std::uint64_t value) {
            for (int i = 0; i < 8; ++i)
                out += static_cast<char>((value >> (i * 8)) & 0xFF);
        }

        struct Reader {
            std::string_view data;
            std::size_t at{};

            void need(const std::size_t count) const {
                if (at + count > data.size())
                    throw std::runtime_error("game pack is truncated");
            }
            std::uint32_t u32() {
                need(4);
                std::uint32_t value = 0;
                for (int i = 0; i < 4; ++i)
                    value |= static_cast<std::uint32_t>(static_cast<unsigned char>(data[at + i])) << (i * 8);
                at += 4;
                return value;
            }
            std::uint64_t u64() {
                need(8);
                std::uint64_t value = 0;
                for (int i = 0; i < 8; ++i)
                    value |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[at + i])) << (i * 8);
                at += 8;
                return value;
            }
            std::string bytes(const std::size_t count) {
                need(count);
                std::string value{data.substr(at, count)};
                at += count;
                return value;
            }
        };

        // Reversible xorshift64* keystream so the packed body is not stored as
        // readable text; the same call packs and unpacks.
        void transform(std::string &body, std::uint64_t seed) {
            std::uint64_t state = seed ? seed : 0x9E3779B97F4A7C15ull;
            for (std::size_t i = 0; i < body.size(); i += 8) {
                state ^= state >> 12;
                state ^= state << 25;
                state ^= state >> 27;
                const std::uint64_t word = state * 0x2545F4914F6CDD1Dull;
                for (std::size_t j = 0; j < 8 && i + j < body.size(); ++j)
                    body[i + j] = static_cast<char>(body[i + j] ^ static_cast<char>((word >> (j * 8)) & 0xFF));
            }
        }

        [[nodiscard]] GamePack decode(std::string_view data) {
            Reader header{data};
            if (header.bytes(4) != std::string_view{kMagic, 4})
                throw std::runtime_error("not a York game pack");
            if (header.u32() != kPackVersion)
                throw std::runtime_error("game pack was built by a different York version");
            const std::uint64_t seed = header.u64();
            const std::uint64_t size = header.u64();
            std::string body = header.bytes(static_cast<std::size_t>(size));
            transform(body, seed);
            Reader reader{body};
            GamePack pack;
            const std::uint32_t count = reader.u32();
            for (std::uint32_t i = 0; i < count; ++i) {
                std::string name = reader.bytes(reader.u32());
                std::string value = reader.bytes(static_cast<std::size_t>(reader.u64()));
                pack.put(std::move(name), std::move(value));
            }
            return pack;
        }
    }

    void GamePack::put(std::string name, std::string data) {
        entries_[std::move(name)] = std::move(data);
    }

    const std::string *GamePack::find(const std::string_view name) const {
        const auto found = entries_.find(name);
        return found != entries_.end() ? &found->second : nullptr;
    }

    std::string GamePack::encode(const std::uint64_t seed) const {
        std::string body;
        putU32(body, static_cast<std::uint32_t>(entries_.size()));
        for (const auto &[name, data] : entries_) {
            putU32(body, static_cast<std::uint32_t>(name.size()));
            body += name;
            putU64(body, data.size());
            body += data;
        }
        transform(body, seed);
        std::string out{kMagic, 4};
        putU32(out, kPackVersion);
        putU64(out, seed);
        putU64(out, body.size());
        out += body;
        return out;
    }

    std::string GamePack::encodeTail(const std::uint64_t start, const std::uint64_t seed) const {
        std::string tail = encode(seed);
        putU64(tail, start);
        tail.append(kFooter, 8);
        return tail;
    }

    void GamePack::appendTo(const std::filesystem::path &file, const std::uint64_t seed) const {
        std::error_code error;
        const std::uint64_t start = std::filesystem::file_size(file, error);
        if (error)
            throw std::runtime_error("cannot read " + file.string() + ": " + error.message());
        const std::string tail = encodeTail(start, seed);
        std::ofstream stream{file, std::ios::binary | std::ios::app};
        stream.write(tail.data(), static_cast<std::streamsize>(tail.size()));
        if (!stream)
            throw std::runtime_error("cannot write the game pack into " + file.string());
    }

    void GamePack::writeTo(const std::filesystem::path &file, const std::uint64_t seed) const {
        const std::string data = encode(seed);
        std::ofstream stream{file, std::ios::binary | std::ios::trunc};
        stream.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!stream)
            throw std::runtime_error("cannot write " + file.string());
    }

    GamePack GamePack::decode(const std::string_view data) {
        return pack::decode(data);
    }

    std::optional<GamePack> GamePack::readFrom(const std::filesystem::path &file) {
        std::ifstream stream{file, std::ios::binary};
        if (!stream)
            return std::nullopt;
        const std::string data{std::istreambuf_iterator<char>{stream}, {}};
        if (data.size() >= 4 && std::memcmp(data.data(), kMagic, 4) == 0)
            return decode(data);
        if (data.size() < 16 || std::memcmp(data.data() + data.size() - 8, kFooter, 8) != 0)
            return std::nullopt;
        Reader footer{data, data.size() - 16};
        const std::uint64_t start = footer.u64();
        if (start >= data.size() - 16)
            throw std::runtime_error("game pack footer is damaged");
        return decode(std::string_view{data}.substr(static_cast<std::size_t>(start), data.size() - 16 - start));
    }

    std::string encodeMeta(const GameMeta &meta) {
        std::string out;
        for (const std::string *field : {&meta.name, &meta.entryModule, &meta.startupScene}) {
            putU32(out, static_cast<std::uint32_t>(field->size()));
            out += *field;
        }
        out.push_back(meta.strictNet ? '\1' : '\0');   // newer than the three fields above; absent in older packs
        return out;
    }

    GameMeta decodeMeta(const std::string_view data) {
        Reader reader{data};
        GameMeta meta;
        meta.name = reader.bytes(reader.u32());
        meta.entryModule = reader.bytes(reader.u32());
        meta.startupScene = reader.bytes(reader.u32());
        if (reader.at < reader.data.size()) meta.strictNet = reader.bytes(1)[0] != 0;
        return meta;
    }
}
