#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "feed/udp_receiver.hpp"
#include "udp_sender.hpp"

namespace {

using feed::SocketConfig;
using feed::UdpReceiver;

// Port 0 lets the kernel pick a free one, which it then reports back. Fixed
// ports would collide with whatever else is running on the machine.
SocketConfig loopback_config() {
    SocketConfig cfg;
    cfg.port = 0;
    cfg.recv_timeout_ms = 500;    // no test may hang waiting for a sender
    return cfg;
}

TEST(UdpReceiver, StartsClosed) {
    UdpReceiver r;
    EXPECT_FALSE(r.is_open());
    EXPECT_EQ(r.fd(), -1);
    unsigned char buf[16];
    EXPECT_EQ(r.receive(buf, sizeof(buf)), -1);   // no socket, no data
}

TEST(UdpReceiver, OpensAndReportsItsPort) {
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(loopback_config(), err)) << err;
    EXPECT_TRUE(r.is_open());
    EXPECT_GE(r.fd(), 0);
    EXPECT_NE(r.local_port(), 0);                 // the kernel chose one
}

TEST(UdpReceiver, OpeningTwiceIsRefused) {
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(loopback_config(), err)) << err;
    EXPECT_FALSE(r.open(loopback_config(), err));
    EXPECT_EQ(err, "already open");
}

TEST(UdpReceiver, CloseReleasesTheSocket) {
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(loopback_config(), err)) << err;
    r.close();
    EXPECT_FALSE(r.is_open());
    r.close();                                    // closing twice is harmless
    EXPECT_FALSE(r.is_open());
}

TEST(UdpReceiver, MovingDoesNotCloseTheSocketTwice) {
    UdpReceiver a;
    std::string err;
    ASSERT_TRUE(a.open(loopback_config(), err)) << err;
    const int fd = a.fd();

    UdpReceiver b = std::move(a);
    EXPECT_FALSE(a.is_open());                    // the source gave it up
    EXPECT_EQ(a.fd(), -1);
    EXPECT_TRUE(b.is_open());
    EXPECT_EQ(b.fd(), fd);                        // and b has the same socket
}

// --------------------------------------------------------- the buffer size

TEST(UdpReceiver, ReportsTheBufferTheKernelActuallyGranted) {
    // The reason this accessor exists. A request above the system cap is
    // clamped with NO error, so believing the requested figure is how a
    // buffer ends up many times smaller than intended. Measured on this
    // machine: kern.ipc.maxsockbuf is 8 MB.
    SocketConfig cfg = loopback_config();
    cfg.recv_buffer_bytes = 512 * 1024 * 1024;    // absurd on purpose

    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(cfg, err)) << err;

    EXPECT_GT(r.granted_recv_buffer(), 0);
    EXPECT_LT(r.granted_recv_buffer(), cfg.recv_buffer_bytes)
        << "a 512 MB request was granted in full, which would mean the cap "
           "moved; the read-back is still the only way to know";
}

TEST(UdpReceiver, AModestBufferRequestIsHonoured) {
    SocketConfig cfg = loopback_config();
    cfg.recv_buffer_bytes = 1024 * 1024;
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(cfg, err)) << err;
    EXPECT_EQ(r.granted_recv_buffer(), 1024 * 1024);
}

// ------------------------------------------------------------- receiving

TEST(UdpReceiver, ReceivesADatagramOverLoopback) {
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(loopback_config(), err)) << err;

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", r.local_port()));
    const std::vector<unsigned char> payload = {'h', 'e', 'l', 'l', 'o'};
    ASSERT_TRUE(s.send(payload));

    unsigned char buf[2048];
    const long n = r.receive(buf, sizeof(buf));
    ASSERT_EQ(n, 5);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(buf), 5), "hello");
}

TEST(UdpReceiver, EachReceiveReturnsExactlyOneWholeDatagram) {
    // The property that makes MoldUDP64 framing simple: UDP preserves message
    // boundaries, so a packet is never split and two are never merged.
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(loopback_config(), err)) << err;

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", r.local_port()));
    ASSERT_TRUE(s.send(std::vector<unsigned char>{'a', 'a', 'a'}));
    ASSERT_TRUE(s.send(std::vector<unsigned char>{'b', 'b'}));

    unsigned char buf[2048];
    long n = r.receive(buf, sizeof(buf));
    ASSERT_EQ(n, 3);                                  // not 5, not 2
    EXPECT_EQ(std::string(reinterpret_cast<char*>(buf), 3), "aaa");

    n = r.receive(buf, sizeof(buf));
    ASSERT_EQ(n, 2);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(buf), 2), "bb");
}

TEST(UdpReceiver, ReceiveTimesOutRatherThanHanging) {
    UdpReceiver r;
    std::string err;
    SocketConfig cfg = loopback_config();
    cfg.recv_timeout_ms = 50;
    ASSERT_TRUE(r.open(cfg, err)) << err;

    unsigned char buf[64];
    EXPECT_EQ(r.receive(buf, sizeof(buf)), 0);        // 0 means nothing arrived
}

TEST(UdpReceiver, ADatagramFillingTheBufferIsFlaggedAsSuspect) {
    // Without MSG_TRUNC a full buffer and an overflowing one look identical,
    // so filling it exactly is reported rather than passed off as complete.
    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(loopback_config(), err)) << err;

    udp_test::Sender s;
    ASSERT_TRUE(s.open("127.0.0.1", r.local_port()));
    ASSERT_TRUE(s.send(std::vector<unsigned char>(64, 'x')));

    unsigned char small[16];
    bool truncated = false;
    const long n = r.receive(small, sizeof(small), &truncated);
    ASSERT_EQ(n, 16);                                 // only what fitted
    EXPECT_TRUE(truncated);
}

// ------------------------------------------------------------- multicast

TEST(UdpReceiver, JoinsAMulticastGroupAndReceivesFromIt) {
    // 239.255.0.0/16 is administratively scoped: it never leaves this host's
    // local scope, so the test cannot spray a real network.
    SocketConfig cfg = loopback_config();
    cfg.group = "239.255.42.99";
    cfg.interface = "127.0.0.1";

    UdpReceiver r;
    std::string err;
    ASSERT_TRUE(r.open(cfg, err)) << err;

    udp_test::Sender s;
    ASSERT_TRUE(s.open(cfg.group, r.local_port(), cfg.interface));
    ASSERT_TRUE(s.send(std::vector<unsigned char>{'m', 'c', 'a', 's', 't'}));

    unsigned char buf[2048];
    const long n = r.receive(buf, sizeof(buf));
    ASSERT_EQ(n, 5);
    EXPECT_EQ(std::string(reinterpret_cast<char*>(buf), 5), "mcast");
}

TEST(UdpReceiver, AMalformedGroupAddressIsRejectedWithAReason) {
    SocketConfig cfg = loopback_config();
    cfg.group = "not-an-address";
    UdpReceiver r;
    std::string err;
    EXPECT_FALSE(r.open(cfg, err));
    EXPECT_NE(err.find("not a valid multicast group"), std::string::npos) << err;
    EXPECT_FALSE(r.is_open());                        // and nothing was left open
}

TEST(UdpReceiver, AMalformedInterfaceAddressIsRejectedWithAReason) {
    SocketConfig cfg = loopback_config();
    cfg.group = "239.255.42.99";
    cfg.interface = "999.999.999.999";
    UdpReceiver r;
    std::string err;
    EXPECT_FALSE(r.open(cfg, err));
    EXPECT_NE(err.find("not a valid interface address"), std::string::npos) << err;
}

}  // namespace
