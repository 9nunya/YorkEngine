#include "editor/app_bundle.hxx"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <stdexcept>

namespace york::editor {
    namespace {
        std::uint32_t big32(const std::string_view data, const std::size_t at) {
            if (at + 4 > data.size()) throw std::runtime_error("the executable is truncated");
            std::uint32_t value = 0;
            for (std::size_t i = 0; i < 4; ++i) value = value << 8 | static_cast<std::uint8_t>(data[at + i]);
            return value;
        }
        std::uint32_t little32(const std::string_view data, const std::size_t at) {
            const std::uint32_t v = big32(data, at);
            return v >> 24 | (v >> 8 & 0xFF00u) | (v << 8 & 0xFF0000u) | v << 24;
        }
        void putBig32(std::string &out, const std::uint32_t value) {
            for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>(value >> shift & 0xFF));
        }
        void setBig32(std::string &out, const std::size_t at, const std::uint32_t value) {
            for (std::size_t i = 0; i < 4; ++i) out[at + i] = static_cast<char>(value >> (24 - 8 * i) & 0xFF);
        }

        std::string base64(const std::string_view data) {
            constexpr std::string_view digits = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            for (std::size_t i = 0; i < data.size(); i += 3) {
                const std::size_t count = std::min<std::size_t>(3, data.size() - i);
                std::uint32_t word = 0;
                for (std::size_t j = 0; j < 3; ++j)
                    word = word << 8 | (j < count ? static_cast<std::uint8_t>(data[i + j]) : 0u);
                for (std::size_t j = 0; j < 4; ++j) out += j <= count ? digits[word >> (18 - 6 * j) & 63] : '=';
            }
            return out;
        }

        std::string escaped(const std::string_view text) {
            std::string out;
            for (const char c : text)
                if (c == '&') out += "&amp;";
                else if (c == '<') out += "&lt;";
                else if (c == '>') out += "&gt;";
                else out += c;
            return out;
        }

        // The seal over everything but the executable and Info.plist, which
        // the code directory covers. The rules are codesign's own.
        std::string codeResources(const std::map<std::string, std::string> &contents, const std::string &executable) {
            std::string out =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n<key>files</key>\n<dict/>\n<key>files2</key>\n<dict>\n";
            for (const auto &[path, data] : contents)
                if (path != executable && path != "Info.plist")
                    out += "<key>" + escaped(path) + "</key><dict><key>hash2</key><data>" + base64(sha256(data)) +
                           "</data></dict>\n";
            out += "</dict>\n<key>rules</key>\n<dict>\n<key>^Resources/</key><true/>\n<key>^version.plist$</key><true/>\n</dict>\n"
                   "<key>rules2</key>\n<dict>\n"
                   "<key>.*\\.dSYM($|/)</key><dict><key>weight</key><real>11</real></dict>\n"
                   "<key>^(.*/)?\\.DS_Store$</key><dict><key>omit</key><true/><key>weight</key><real>2000</real></dict>\n"
                   "<key>^.*</key><true/>\n"
                   "<key>^Info\\.plist$</key><dict><key>omit</key><true/><key>weight</key><real>20</real></dict>\n"
                   "<key>^PkgInfo$</key><dict><key>omit</key><true/><key>weight</key><real>20</real></dict>\n"
                   "<key>^Resources/</key><dict><key>weight</key><real>20</real></dict>\n"
                   "</dict>\n</dict>\n</plist>\n";
            return out;
        }

        // Replaces one slice's signature. Nothing else in the slice moves, so
        // the hashes of its pages are the ones the old signature lists.
        void signSlice(std::string &file, const std::size_t base, const std::string &identifier,
                       const std::string &infoPlist, const std::string &resources) {
            constexpr std::uint32_t kMachO64 = 0xFEEDFACF, kCodeSignature = 0x1D;
            constexpr std::uint32_t kSuperBlob = 0xFADE0CC0, kCodeDirectory = 0xFADE0C02, kRequirements = 0xFADE0C01,
                                    kCmsBlob = 0xFADE0B01;
            constexpr std::size_t kHeader = 88, kHash = 32;   // a version 0x20400 directory, SHA-256
            if (little32(file, base) != kMachO64) throw std::runtime_error("the player is not a 64-bit Mac executable");
            std::size_t command = base + 32, signature = 0, room = 0;
            for (std::uint32_t left = little32(file, base + 16); left > 0; --left) {
                if (little32(file, command) == kCodeSignature) {
                    signature = base + little32(file, command + 8);
                    room = little32(file, command + 12);
                }
                command += little32(file, command + 4);
            }
            if (signature == 0 || signature + room > file.size() || big32(file, signature) != kSuperBlob)
                throw std::runtime_error("the player carries no signature to replace");

            std::size_t old = 0;
            for (std::uint32_t i = 0; i < big32(file, signature + 8); ++i)
                if (big32(file, signature + 12 + 8 * i) == 0) old = signature + big32(file, signature + 16 + 8 * i);
            if (old == 0 || big32(file, old) != kCodeDirectory || big32(file, old + 8) != 0x20400 ||
                static_cast<std::uint8_t>(file[old + 36]) != kHash || file[old + 37] != 2)
                throw std::runtime_error("the player's signature is of an unknown kind");
            const std::uint32_t pages = big32(file, old + 28);
            const std::size_t hashes = old + big32(file, old + 16);
            if (hashes + pages * kHash > file.size()) throw std::runtime_error("the player's signature is damaged");

            std::string requirements;
            putBig32(requirements, kRequirements);
            putBig32(requirements, 12);
            putBig32(requirements, 0);
            std::string directory = file.substr(old, kHeader);
            directory += identifier + '\0';
            directory += sha256(resources) + sha256(requirements) + sha256(infoPlist);   // slots -3, -2, -1
            const std::size_t firstPage = directory.size();
            directory.append(file, hashes, pages * kHash);
            setBig32(directory, 4, static_cast<std::uint32_t>(directory.size()));
            setBig32(directory, 12, 0x2);   // ad hoc
            setBig32(directory, 16, static_cast<std::uint32_t>(firstPage));
            setBig32(directory, 20, kHeader);
            setBig32(directory, 24, 3);
            setBig32(directory, 48, 0);     // no team

            std::string blob;
            const std::size_t start = 12 + 3 * 8;
            const std::array<std::pair<std::uint32_t, std::size_t>, 3> index{{
                {0, start}, {2, start + directory.size()}, {0x10000, start + directory.size() + requirements.size()}}};
            putBig32(blob, kSuperBlob);
            putBig32(blob, static_cast<std::uint32_t>(index[2].second + 8));
            putBig32(blob, 3);
            for (const auto &[slot, offset] : index) {
                putBig32(blob, slot);
                putBig32(blob, static_cast<std::uint32_t>(offset));
            }
            blob += directory + requirements;
            putBig32(blob, kCmsBlob);
            putBig32(blob, 8);
            if (blob.size() > room) throw std::runtime_error("the player has no room for the game's signature");
            blob.resize(room, '\0');
            file.replace(signature, room, blob);
        }
    }

    std::string sha256(const std::string_view data) {
        static constexpr std::array<std::uint32_t, 64> k{
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        std::array<std::uint32_t, 8> h{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                       0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
        const auto block = [&](const std::string_view text) {
            std::array<std::uint32_t, 64> w{};
            for (std::size_t i = 0; i < 16; ++i) w[i] = big32(text, i * 4);
            for (std::size_t i = 16; i < 64; ++i)
                w[i] = w[i - 16] + w[i - 7] +
                       (std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ w[i - 15] >> 3) +
                       (std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ w[i - 2] >> 10);
            auto v = h;
            for (std::size_t i = 0; i < 64; ++i) {
                const std::uint32_t a = v[7] + (std::rotr(v[4], 6) ^ std::rotr(v[4], 11) ^ std::rotr(v[4], 25)) +
                                        ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
                const std::uint32_t b = (std::rotr(v[0], 2) ^ std::rotr(v[0], 13) ^ std::rotr(v[0], 22)) +
                                        ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
                v = {a + b, v[0], v[1], v[2], v[3] + a, v[4], v[5], v[6]};
            }
            for (std::size_t i = 0; i < 8; ++i) h[i] += v[i];
        };
        const std::size_t whole = data.size() / 64 * 64;
        for (std::size_t at = 0; at < whole; at += 64) block(data.substr(at, 64));
        std::string tail{data.substr(whole)};
        tail += '\x80';
        while (tail.size() % 64 != 56) tail += '\0';
        const std::uint64_t bits = static_cast<std::uint64_t>(data.size()) * 8;
        putBig32(tail, static_cast<std::uint32_t>(bits >> 32));
        putBig32(tail, static_cast<std::uint32_t>(bits));
        for (std::size_t at = 0; at < tail.size(); at += 64) block(std::string_view{tail}.substr(at, 64));
        std::string out;
        for (const std::uint32_t word : h) putBig32(out, word);
        return out;
    }

    std::string sha256Hex(const std::string_view data) {
        std::string out;
        for (const char c : sha256(data)) {
            out += "0123456789abcdef"[static_cast<std::uint8_t>(c) >> 4];
            out += "0123456789abcdef"[static_cast<std::uint8_t>(c) & 15];
        }
        return out;
    }

    void signAppBundle(std::map<std::string, std::string> &contents, const std::string &executable,
                       const std::string &identifier) {
        const std::string resources = codeResources(contents, executable);
        const std::string &plist = contents.at("Info.plist");
        std::string &file = contents.at(executable);
        if (big32(file, 0) == 0xCAFEBABE) {
            const std::uint32_t slices = big32(file, 4);
            for (std::uint32_t i = 0; i < slices; ++i)
                signSlice(file, big32(file, 8 + 20 * i + 8), identifier, plist, resources);
        } else {
            signSlice(file, 0, identifier, plist, resources);
        }
        contents["_CodeSignature/CodeResources"] = resources;
    }

    void writeTar(const std::filesystem::path &file, const std::map<std::string, ProductFile> &files) {
        std::ofstream stream{file, std::ios::binary | std::ios::trunc};
        for (const auto &[path, entry] : files) {
            // Names over 100 bytes are split at a folder into prefix and name.
            std::string name = path, prefix;
            if (name.size() > 100) {
                const std::size_t cut = name.find('/', name.size() - 101);
                if (cut == std::string::npos || cut > 155) throw std::runtime_error("path too long for a tar: " + path);
                prefix = name.substr(0, cut);
                name.erase(0, cut + 1);
            }
            std::string header(512, '\0');
            const auto put = [&](const std::size_t at, const std::string_view text) { header.replace(at, text.size(), text); };
            const auto octal = [&](const std::size_t at, const int width, const unsigned long long value) {
                char text[24];
                std::snprintf(text, sizeof text, "%0*llo", width, value);
                put(at, text);
            };
            put(0, name);
            octal(100, 7, entry.executable ? 0755 : 0644);
            octal(108, 7, 0);
            octal(116, 7, 0);
            octal(124, 11, entry.data.size());
            octal(136, 11, static_cast<unsigned long long>(std::time(nullptr)));
            put(148, "        ");
            header[156] = '0';
            put(257, std::string_view{"ustar\00000", 8});
            put(345, prefix);
            unsigned sum = 0;
            for (const char c : header) sum += static_cast<std::uint8_t>(c);
            octal(148, 6, sum);
            header[154] = '\0';
            stream.write(header.data(), 512);
            stream.write(entry.data.data(), static_cast<std::streamsize>(entry.data.size()));
            const std::string pad((512 - entry.data.size() % 512) % 512, '\0');
            stream.write(pad.data(), static_cast<std::streamsize>(pad.size()));
        }
        const std::string end(1024, '\0');
        stream.write(end.data(), 1024);
        if (!stream) throw std::runtime_error("cannot write " + file.string());
    }
}
