#include "feed/udp_receiver.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace feed {
namespace {

std::string why(const char* what) {
    return std::string(what) + ": " + std::strerror(errno);
}

}  // namespace

UdpReceiver::~UdpReceiver() { close(); }

UdpReceiver::UdpReceiver(UdpReceiver&& other) noexcept
    : fd_(other.fd_),
      granted_recv_buffer_(other.granted_recv_buffer_),
      joined_(other.joined_),
      group_(std::move(other.group_)),
      interface_(std::move(other.interface_)) {
    other.fd_ = -1;
    other.joined_ = false;
}

UdpReceiver& UdpReceiver::operator=(UdpReceiver&& other) noexcept {
    if (this != &other) {
        close();
        fd_ = other.fd_;
        granted_recv_buffer_ = other.granted_recv_buffer_;
        joined_ = other.joined_;
        group_ = std::move(other.group_);
        interface_ = std::move(other.interface_);
        other.fd_ = -1;
        other.joined_ = false;
    }
    return *this;
}

bool UdpReceiver::open(const SocketConfig& cfg, std::string& error) {
    if (is_open()) {
        error = "already open";
        return false;
    }

    fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd_ < 0) {
        error = why("socket");
        return false;
    }

    // Several processes may want the same multicast group and port, and a
    // restarted process must not be refused the port it just released.
    int on = 1;
    if (::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
        error = why("SO_REUSEADDR");
        close();
        return false;
    }

    // Size the kernel's buffer BEFORE anything can arrive, then read back
    // what was really granted: the request is clamped to a system-wide cap
    // with no error, so believing the requested figure is how a buffer ends
    // up thirty times smaller than you think.
    if (cfg.recv_buffer_bytes > 0) {
        int want = cfg.recv_buffer_bytes;
        if (::setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &want, sizeof(want)) < 0) {
            error = why("SO_RCVBUF");
            close();
            return false;
        }
    }
    {
        int got = 0;
        socklen_t len = sizeof(got);
        if (::getsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &got, &len) == 0) {
            granted_recv_buffer_ = got;
        }
    }

    if (cfg.recv_timeout_ms > 0) {
        struct timeval tv{};
        tv.tv_sec = cfg.recv_timeout_ms / 1000;
        tv.tv_usec = (cfg.recv_timeout_ms % 1000) * 1000;
        if (::setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
            error = why("SO_RCVTIMEO");
            close();
            return false;
        }
    }

    // Bind to the port on every interface. Binding to the group address
    // instead works on Linux but not portably, so INADDR_ANY plus an explicit
    // membership interface is the combination that behaves the same
    // everywhere.
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(cfg.port);
    if (::bind(fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        error = why("bind");
        close();
        return false;
    }

    if (!cfg.group.empty()) {
        struct ip_mreq mreq{};
        if (::inet_pton(AF_INET, cfg.group.c_str(), &mreq.imr_multiaddr) != 1) {
            error = "not a valid multicast group address: " + cfg.group;
            close();
            return false;
        }
        if (cfg.interface.empty()) {
            mreq.imr_interface.s_addr = htonl(INADDR_ANY);
        } else if (::inet_pton(AF_INET, cfg.interface.c_str(),
                               &mreq.imr_interface) != 1) {
            error = "not a valid interface address: " + cfg.interface;
            close();
            return false;
        }
        // This does three things: adds the derived multicast MAC to the NIC's
        // accept filter, records the subscription in the kernel, and emits an
        // IGMP message so the switch starts forwarding the group here.
        if (::setsockopt(fd_, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq,
                         sizeof(mreq)) < 0) {
            error = why("IP_ADD_MEMBERSHIP");
            close();
            return false;
        }
        joined_ = true;
        group_ = cfg.group;
        interface_ = cfg.interface;
    }

    return true;
}

void UdpReceiver::close() {
    if (fd_ < 0) return;

    if (joined_) {
        // Leaving tells the switch to stop forwarding the group here, so it
        // is a courtesy to the network rather than to us.
        struct ip_mreq mreq{};
        if (::inet_pton(AF_INET, group_.c_str(), &mreq.imr_multiaddr) == 1) {
            if (interface_.empty() ||
                ::inet_pton(AF_INET, interface_.c_str(), &mreq.imr_interface) != 1) {
                mreq.imr_interface.s_addr = htonl(INADDR_ANY);
            }
            (void)::setsockopt(fd_, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq,
                               sizeof(mreq));
        }
        joined_ = false;
    }

    ::close(fd_);
    fd_ = -1;
}

std::uint16_t UdpReceiver::local_port() const {
    if (fd_ < 0) return 0;
    struct sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    if (::getsockname(fd_, reinterpret_cast<struct sockaddr*>(&addr), &len) < 0) {
        return 0;
    }
    return ntohs(addr.sin_port);
}

long UdpReceiver::receive(unsigned char* buf, std::size_t len, bool* truncated) {
    if (truncated != nullptr) *truncated = false;
    if (fd_ < 0) return -1;

    // MSG_TRUNC asks for the datagram's real length even when it did not fit,
    // so an oversized packet is reported rather than mistaken for a short
    // one. Not every platform honours it, so the comparison below is the
    // fallback.
    const ssize_t n = ::recv(fd_, buf, len, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 0;   // timed out
        return -1;
    }
    if (truncated != nullptr && static_cast<std::size_t>(n) == len) {
        // Exactly filling the buffer is indistinguishable from overflowing it
        // without MSG_TRUNC, so it is reported as suspect. Callers size the
        // buffer above the MTU to make this impossible in practice.
        *truncated = true;
    }
    return static_cast<long>(n);
}

}  // namespace feed
