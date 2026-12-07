#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace feed {

struct SocketConfig {
    // The multicast group to join, e.g. "233.54.12.1". Leave empty for a
    // plain unicast socket, which is how the loopback tests run.
    std::string group;

    // Which local interface does the joining, by its IP. This matters more
    // than it looks: a machine has several interfaces (Wi-Fi, Ethernet, VPN,
    // Docker), and joining on the wrong one succeeds silently and then
    // receives nothing, forever. Empty means INADDR_ANY, which lets the
    // kernel guess -- convenient for tests, wrong for a real feed.
    std::string interface;

    std::uint16_t port{0};

    // Requested size of the kernel's receive buffer for this socket. This is
    // the slack between packets arriving and us calling recv(): when it is
    // full the kernel discards. The kernel may silently grant less, so
    // granted_recv_buffer() reports what we actually got.
    int recv_buffer_bytes{8 * 1024 * 1024};

    // How long receive() waits before giving up and returning 0. Without one,
    // a test with no sender hangs forever.
    int recv_timeout_ms{0};   // 0 = block indefinitely
};

// A UDP socket, optionally joined to a multicast group. Owns the descriptor
// and closes it on destruction.
class UdpReceiver {
public:
    UdpReceiver() = default;
    ~UdpReceiver();

    // Two owners would close the same descriptor twice, so copying is out.
    UdpReceiver(const UdpReceiver&) = delete;
    UdpReceiver& operator=(const UdpReceiver&) = delete;
    UdpReceiver(UdpReceiver&& other) noexcept;
    UdpReceiver& operator=(UdpReceiver&& other) noexcept;

    // Opening can fail for ordinary reasons -- port in use, no route to the
    // interface -- so it reports rather than throws. `error` is filled in on
    // failure and left alone on success.
    bool open(const SocketConfig& cfg, std::string& error);
    void close();
    bool is_open() const { return fd_ >= 0; }

    // One datagram per call, never a partial one and never two at once.
    // Returns the byte count, 0 on timeout, -1 on error. A datagram longer
    // than `len` is truncated and the excess is lost, so `truncated` reports
    // that rather than letting it pass as a short packet.
    long receive(unsigned char* buf, std::size_t len, bool* truncated = nullptr);

    // What the kernel actually granted for SO_RCVBUF, which can be far less
    // than requested -- there is a system-wide cap and it clamps silently.
    int granted_recv_buffer() const { return granted_recv_buffer_; }

    // The port actually bound. Configuring port 0 lets the kernel choose a
    // free one, and this reports which -- needed whenever the port is not
    // fixed in advance.
    std::uint16_t local_port() const;

    int fd() const { return fd_; }

    // Per-socket drop counts are not exposed portably: Linux has SO_RXQ_OVFL,
    // macOS has nothing equivalent. Rather than invent a number, this stays
    // absent and MoldUDP64 sequence gaps remain the measure of loss -- which
    // is the better instrument anyway, because it also catches packets
    // dropped out on the network before they ever reached this machine.

private:
    int fd_{-1};
    int granted_recv_buffer_{0};
    bool joined_{false};
    std::string group_;
    std::string interface_;
};

}  // namespace feed
