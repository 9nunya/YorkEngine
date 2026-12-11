#ifndef YORK_ENGINE_NET_UDP_SOCKET_HXX
#define YORK_ENGINE_NET_UDP_SOCKET_HXX

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace york::engine::net {
    // An IPv4 address and port, in host byte order.
    struct Endpoint {
        std::uint32_t address{0};
        std::uint16_t port{0};

        [[nodiscard]] friend bool operator==(const Endpoint &, const Endpoint &) = default;
        [[nodiscard]] std::string toString() const;
        // "127.0.0.1", "192.168.1.20" or a host name; nullopt if it does not resolve.
        [[nodiscard]] static std::optional<Endpoint> resolve(const std::string &host, std::uint16_t port);
        [[nodiscard]] static Endpoint loopback(std::uint16_t port) { return {0x7F000001u, port}; }
        [[nodiscard]] static Endpoint broadcast(std::uint16_t port) { return {0xFFFFFFFFu, port}; }
    };

    // A non-blocking UDP socket. Receive never waits: poll it once per frame.
    class UdpSocket {
    public:
        UdpSocket() = default;
        ~UdpSocket();
        UdpSocket(const UdpSocket &) = delete;
        UdpSocket &operator=(const UdpSocket &) = delete;
        UdpSocket(UdpSocket &&other) noexcept;
        UdpSocket &operator=(UdpSocket &&other) noexcept;

        // Port 0 picks a free one. `broadcast` allows sending to the LAN.
        // `reuse` lets several processes share a port (LAN discovery listeners).
        // False (and error() says why) when the port is taken.
        bool open(std::uint16_t port, bool broadcast = false, bool reuse = false);
        void close();
        [[nodiscard]] bool isOpen() const noexcept { return handle_ >= 0; }
        [[nodiscard]] std::uint16_t localPort() const noexcept { return localPort_; }
        [[nodiscard]] const std::string &error() const noexcept { return error_; }

        bool send(Endpoint to, std::span<const std::uint8_t> data);
        // One datagram, or nullopt when none is waiting.
        struct Datagram { Endpoint from; std::vector<std::uint8_t> data; };
        [[nodiscard]] std::optional<Datagram> receive();

    private:
        long long handle_{-1};
        std::uint16_t localPort_{0};
        std::string error_;
    };
}

#endif // YORK_ENGINE_NET_UDP_SOCKET_HXX
