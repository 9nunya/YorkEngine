#include "engine/pack/game_pack.hxx"

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <utility>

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

        // Reversible xorshift64* keystream so what is packed is not stored as
        // readable text; the same call packs and unpacks.
        void transform(char *bytes, const std::size_t size, const std::uint64_t seed) {
            std::uint64_t state = seed ? seed : 0x9E3779B97F4A7C15ull;
            for (std::size_t i = 0; i < size; i += 8) {
                state ^= state >> 12;
                state ^= state << 25;
                state ^= state >> 27;
                std::uint64_t word = state * 0x2545F4914F6CDD1Dull;
                if constexpr (std::endian::native == std::endian::little) {
                    if (size - i >= 8) {
                        std::uint64_t value;
                        std::memcpy(&value, bytes + i, 8);
                        value ^= word;
                        std::memcpy(bytes + i, &value, 8);
                        continue;
                    }
                }
                for (std::size_t j = 0; j < 8 && i + j < size; ++j, word >>= 8)
                    bytes[i + j] = static_cast<char>(bytes[i + j] ^ static_cast<char>(word & 0xFF));
            }
        }

        // Each entry's own keystream (splitmix64 of the pack's seed and its place).
        std::uint64_t entrySeed(const std::uint64_t seed, const std::uint64_t index) {
            std::uint64_t z = seed + (index + 1) * 0x9E3779B97F4A7C15ull;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
            return z ^ (z >> 31);
        }

        constexpr std::uint64_t kHeaderSize = 24;

        // Checks the header; returns the pack's seed and the size of its index.
        std::pair<std::uint64_t, std::uint64_t> readHeader(const std::string_view header, const std::uint64_t packSize) {
            Reader reader{header};
            if (reader.bytes(4) != std::string_view{kMagic, 4})
                throw std::runtime_error("not a York game pack");
            if (reader.u32() != kPackVersion)
                throw std::runtime_error("game pack was built by a different York version");
            const std::uint64_t seed = reader.u64();
            const std::uint64_t indexSize = reader.u64();
            if (indexSize > packSize - kHeaderSize)
                throw std::runtime_error("game pack is truncated");
            return {seed, indexSize};
        }

        struct Located { std::string name; std::uint64_t offset, size, seed; };

        // `dataSize`: bytes there are after the index. Offsets are from there.
        std::vector<Located> readIndex(std::string index, const std::uint64_t seed, const std::uint64_t dataSize) {
            transform(index.data(), index.size(), seed);
            Reader reader{index};
            const std::uint32_t count = reader.u32();
            std::vector<Located> all;
            for (std::uint32_t i = 0; i < count; ++i) {
                Located one;
                one.name = reader.bytes(reader.u32());
                one.offset = reader.u64();
                one.size = reader.u64();
                one.seed = entrySeed(seed, i);
                if (one.offset > dataSize || one.size > dataSize - one.offset)
                    throw std::runtime_error("game pack is truncated");
                all.push_back(std::move(one));
            }
            return all;
        }
    }

    void GamePack::put(std::string name, std::string data) {
        const std::uint64_t size = data.size();
        entries_[std::move(name)] = Entry{.data = std::move(data), .size = size};
    }

    std::uint64_t GamePack::size(const std::string_view name) const {
        const auto found = entries_.find(name);
        return found != entries_.end() ? found->second.size : 0;
    }

    std::string GamePack::load(const Entry &entry) const {
        if (!entry.inFile)
            return entry.data;
        // A stream of its own: several threads read at once.
        std::ifstream stream{file_, std::ios::binary};
        stream.seekg(static_cast<std::streamoff>(entry.offset));
        std::string data(static_cast<std::size_t>(entry.size), '\0');
        stream.read(data.data(), static_cast<std::streamsize>(data.size()));
        if (!stream)
            throw std::runtime_error("cannot read the game data in " + file_.string());
        transform(data.data(), data.size(), entry.seed);
        return data;
    }

    std::optional<std::string> GamePack::read(const std::string_view name) const {
        const auto found = entries_.find(name);
        if (found == entries_.end())
            return std::nullopt;
        return load(found->second);
    }

    void GamePack::warm(const std::string_view name, const std::atomic<bool> &stop) const {
        const auto found = entries_.find(name);
        if (found == entries_.end() || !found->second.inFile)
            return;
        std::ifstream stream{file_, std::ios::binary};
        stream.seekg(static_cast<std::streamoff>(found->second.offset));
        std::string piece(256 * 1024, '\0');
        for (std::uint64_t left = found->second.size; left > 0 && stream && !stop;) {
            const std::uint64_t count = std::min<std::uint64_t>(left, piece.size());
            stream.read(piece.data(), static_cast<std::streamsize>(count));
            left -= count;
        }
    }

    std::vector<std::string> GamePack::names() const {
        std::vector<std::string> all;
        all.reserve(entries_.size());
        for (const auto &[name, entry] : entries_)
            all.push_back(name);
        return all;
    }

    std::uint64_t GamePack::encodedSize() const {
        std::uint64_t total = kHeaderSize + 4;
        for (const auto &[name, entry] : entries_)
            total += 4 + name.size() + 16 + entry.size;
        return total;
    }

    void GamePack::write(std::ostream &out, const std::uint64_t seed) const {
        std::string index;
        putU32(index, static_cast<std::uint32_t>(entries_.size()));
        std::uint64_t offset = 0;
        for (const auto &[name, entry] : entries_) {
            putU32(index, static_cast<std::uint32_t>(name.size()));
            index += name;
            putU64(index, offset);
            putU64(index, entry.size);
            offset += entry.size;
        }
        transform(index.data(), index.size(), seed);
        std::string header{kMagic, 4};
        putU32(header, kPackVersion);
        putU64(header, seed);
        putU64(header, index.size());
        out.write(header.data(), static_cast<std::streamsize>(header.size()));
        out.write(index.data(), static_cast<std::streamsize>(index.size()));
        // One entry at a time: a game may be larger than there is room for twice.
        std::uint64_t place = 0;
        for (const auto &[name, entry] : entries_) {
            std::string data = load(entry);
            transform(data.data(), data.size(), entrySeed(seed, place++));
            out.write(data.data(), static_cast<std::streamsize>(data.size()));
        }
    }

    std::string GamePack::encode(const std::uint64_t seed) const {
        std::ostringstream out;
        write(out, seed);
        return std::move(out).str();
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
        std::ofstream stream{file, std::ios::binary | std::ios::app};
        write(stream, seed);
        std::string footer;
        putU64(footer, start);
        footer.append(kFooter, 8);
        stream.write(footer.data(), static_cast<std::streamsize>(footer.size()));
        stream.close();
        if (!stream)
            throw std::runtime_error("cannot write the game pack into " + file.string());
    }

    void GamePack::writeTo(const std::filesystem::path &file, const std::uint64_t seed) const {
        // Opening it would empty it before its entries were read.
        std::error_code error;
        if (!file_.empty() && std::filesystem::equivalent(file, file_, error))
            throw std::runtime_error("cannot write a game pack over the file it is read from: " + file.string());
        std::ofstream stream{file, std::ios::binary | std::ios::trunc};
        write(stream, seed);
        stream.close();
        if (!stream)
            throw std::runtime_error("cannot write " + file.string());
    }

    GamePack GamePack::decode(const std::string_view data) {
        if (data.size() < kHeaderSize)
            throw std::runtime_error("not a York game pack");
        const auto [seed, indexSize] = readHeader(data.substr(0, kHeaderSize), data.size());
        const std::string_view body = data.substr(static_cast<std::size_t>(kHeaderSize + indexSize));
        GamePack pack;
        for (Located &one : readIndex(std::string{data.substr(kHeaderSize, static_cast<std::size_t>(indexSize))}, seed, body.size())) {
            std::string value{body.substr(static_cast<std::size_t>(one.offset), static_cast<std::size_t>(one.size))};
            transform(value.data(), value.size(), one.seed);
            pack.put(std::move(one.name), std::move(value));
        }
        return pack;
    }

    std::optional<GamePack> GamePack::readFrom(const std::filesystem::path &file) {
        std::ifstream stream{file, std::ios::binary | std::ios::ate};
        if (!stream)
            return std::nullopt;
        const auto fileSize = static_cast<std::uint64_t>(stream.tellg());
        const auto bytesAt = [&](const std::uint64_t at, const std::uint64_t count) {
            std::string bytes(static_cast<std::size_t>(count), '\0');
            stream.seekg(static_cast<std::streamoff>(at));
            stream.read(bytes.data(), static_cast<std::streamsize>(count));
            if (!stream)
                throw std::runtime_error("cannot read " + file.string());
            return bytes;
        };
        if (fileSize < kHeaderSize) {
            if (fileSize >= 4 && bytesAt(0, 4) == std::string_view{kMagic, 4})
                throw std::runtime_error("game pack is truncated");
            return std::nullopt;
        }
        std::uint64_t start = 0, end = fileSize;
        if (bytesAt(0, 4) != std::string_view{kMagic, 4}) {
            const std::string footer = bytesAt(fileSize - 16, 16);
            if (std::memcmp(footer.data() + 8, kFooter, 8) != 0)
                return std::nullopt;
            end = fileSize - 16;
            start = Reader{footer}.u64();
            if (start >= end || end - start < kHeaderSize)
                throw std::runtime_error("game pack footer is damaged");
        }
        const auto [seed, indexSize] = readHeader(bytesAt(start, kHeaderSize), end - start);
        const std::uint64_t dataStart = start + kHeaderSize + indexSize;
        GamePack pack;
        pack.file_ = std::filesystem::absolute(file);
        for (Located &one : readIndex(bytesAt(start + kHeaderSize, indexSize), seed, end - dataStart))
            pack.entries_[std::move(one.name)] =
                Entry{.offset = dataStart + one.offset, .size = one.size, .seed = one.seed, .inFile = true};
        return pack;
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
