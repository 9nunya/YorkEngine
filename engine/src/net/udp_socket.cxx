#include "engine/net/udp_socket.hxx"

#include <cerrno>
#include <cstring>
#include <utility>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace york::engine::net {
    namespace {
#ifdef _WIN32
        using Handle = SOCKET;
        constexpr long long kInvalid = -1;
        void ensureStartup() {
            static const bool started = [] { WSADATA data; return WSAStartup(MAKEWORD(2, 2), &data) == 0; }();
            (void) started;
        }
        int lastError() { return WSAGetLastError(); }
        bool wouldBlock(const int e) { return e == WSAEWOULDBLOCK; }
        void closeHandle(const long long h) { closesocket(static_cast<SOCKET>(h)); }
#else
        using Handle = int;
        constexpr long long kInvalid = -1;
        void ensureStartup() {}
        int lastError() { return errno; }
        bool wouldBlock(const int e) { return e == EWOULDBLOCK || e == EAGAIN; }
        void closeHandle(const long long h) { ::close(static_cast<int>(h)); }
#endif
        sockaddr_in toSockaddr(const Endpoint endpoint) {
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(endpoint.port);
            addr.sin_addr.s_addr = htonl(endpoint.address);
            return addr;
        }
    }

    std::string Endpoint::toString() const {
        return std::to_string((address >> 24) & 0xFF) + "." + std::to_string((address >> 16) & 0xFF) + "." +
               std::to_string((address >> 8) & 0xFF) + "." + std::to_string(address & 0xFF) + ":" + std::to_string(port);
    }

    std::optional<Endpoint> Endpoint::resolve(const std::string &host, const std::uint16_t port) {
        ensureStartup();
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        addrinfo *result = nullptr;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &result) != 0 || result == nullptr)
            return std::nullopt;
        const auto *addr = reinterpret_cast<const sockaddr_in *>(result->ai_addr);
        const Endpoint endpoint{ntohl(addr->sin_addr.s_addr), port};
        freeaddrinfo(result);
        return endpoint;
    }

    UdpSocket::~UdpSocket() { close(); }

    UdpSocket::UdpSocket(UdpSocket &&other) noexcept
        : handle_{std::exchange(other.handle_, -1)}, localPort_{other.localPort_}, error_{std::move(other.error_)} {}

    UdpSocket &UdpSocket::operator=(UdpSocket &&other) noexcept {
        if (this != &other) {
            close();
            handle_ = std::exchange(other.handle_, -1);
            localPort_ = other.localPort_;
            error_ = std::move(other.error_);
        }
        return *this;
    }

    bool UdpSocket::open(const std::uint16_t port, const bool broadcast, const bool reuse) {
        close();
        ensureStartup();
        const auto handle = static_cast<long long>(::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if (handle == kInvalid) { error_ = "socket() failed: " + std::to_string(lastError()); return false; }
#ifdef _WIN32
        u_long nonBlocking = 1;
        ioctlsocket(static_cast<SOCKET>(handle), FIONBIO, &nonBlocking);
#else
        const int flags = fcntl(static_cast<int>(handle), F_GETFL, 0);
        fcntl(static_cast<int>(handle), F_SETFL, flags | O_NONBLOCK);
#endif
        const int on = 1;
        if (broadcast)
            setsockopt(static_cast<Handle>(handle), SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char *>(&on), sizeof(on));
        if (reuse) {
            setsockopt(static_cast<Handle>(handle), SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&on), sizeof(on));
#ifdef SO_REUSEPORT
            setsockopt(static_cast<Handle>(handle), SOL_SOCKET, SO_REUSEPORT, reinterpret_cast<const char *>(&on), sizeof(on));
#endif
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(port);
        if (::bind(static_cast<Handle>(handle), reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
            error_ = "bind(" + std::to_string(port) + ") failed: " + std::to_string(lastError());
            closeHandle(handle);
            return false;
        }
        socklen_t length = sizeof(addr);
        getsockname(static_cast<Handle>(handle), reinterpret_cast<sockaddr *>(&addr), &length);
        handle_ = handle;
        localPort_ = ntohs(addr.sin_port);
        error_.clear();
        return true;
    }

    void UdpSocket::close() {
        if (handle_ != kInvalid) closeHandle(handle_);
        handle_ = kInvalid;
        localPort_ = 0;
    }

    bool UdpSocket::send(const Endpoint to, const std::span<const std::uint8_t> data) {
        if (!isOpen()) return false;
        const sockaddr_in addr = toSockaddr(to);
        const auto sent = ::sendto(static_cast<Handle>(handle_), reinterpret_cast<const char *>(data.data()),
                                   static_cast<int>(data.size()), 0, reinterpret_cast<const sockaddr *>(&addr), sizeof(addr));
        // A full send buffer drops the datagram, exactly like the network would.
        return sent >= 0;
    }

    std::optional<UdpSocket::Datagram> UdpSocket::receive() {
        if (!isOpen()) return std::nullopt;
        for (;;) {
            std::uint8_t buffer[2048];
            sockaddr_in from{};
            socklen_t length = sizeof(from);
            const auto got = ::recvfrom(static_cast<Handle>(handle_), reinterpret_cast<char *>(buffer), sizeof(buffer), 0,
                                        reinterpret_cast<sockaddr *>(&from), &length);
            if (got < 0) {
                const int e = lastError();
#ifndef _WIN32
                if (e == EINTR) continue;
#endif
                (void) wouldBlock(e);   // nothing waiting (or an ICMP error we ignore)
                return std::nullopt;
            }
            return Datagram{{ntohl(from.sin_addr.s_addr), ntohs(from.sin_port)},
                            std::vector<std::uint8_t>(buffer, buffer + got)};
        }
    }
}
