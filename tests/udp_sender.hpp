#pragma once

// Sends UDP datagrams to a local socket, for the receiver tests. Stands in for
// NASDAQ, which is not reachable from a laptop.
//
// Being the sender ourselves is worth something a real feed would not give us:
// we can drop and reorder packets deliberately, and prove the gap detection
// fires, rather than hoping a real network misbehaves while we are watching.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdint>
#include <string>
#include <vector>

namespace udp_test {

class Sender {
public:
    // dest may be a unicast address such as 127.0.0.1 or a multicast group.
    // For multicast, `interface` picks which local interface sends.
    bool open(const std::string& dest, std::uint16_t port,
              const std::string& interface = "") {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;

        if (!interface.empty()) {
            in_addr out{};
            if (::inet_pton(AF_INET, interface.c_str(), &out) != 1) return false;
            if (::setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_IF, &out, sizeof(out)) < 0) {
                return false;
            }
            // Without this the sender's own multicasts never come back to this
            // machine, so a loopback test would see nothing.
            unsigned char loop = 1;
            (void)::setsockopt(fd_, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
        }

        to_ = sockaddr_in{};
        to_.sin_family = AF_INET;
        to_.sin_port = htons(port);
        return ::inet_pton(AF_INET, dest.c_str(), &to_.sin_addr) == 1;
    }

    ~Sender() { if (fd_ >= 0) ::close(fd_); }

    Sender() = default;
    Sender(const Sender&) = delete;
    Sender& operator=(const Sender&) = delete;

    bool send(const unsigned char* data, std::size_t len) {
        const ssize_t n = ::sendto(fd_, data, len, 0,
                                   reinterpret_cast<sockaddr*>(&to_), sizeof(to_));
        return n == static_cast<ssize_t>(len);
    }

    bool send(const std::vector<unsigned char>& bytes) {
        return send(bytes.data(), bytes.size());
    }

private:
    int fd_{-1};
    sockaddr_in to_{};
};

}  // namespace udp_test
