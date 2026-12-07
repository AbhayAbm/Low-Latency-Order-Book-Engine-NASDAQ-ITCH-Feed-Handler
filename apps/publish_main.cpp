// Sends a real NASDAQ ITCH file over UDP as MoldUDP64, so the feed handler can
// be tested against real market data arriving on a real socket.
//
// A stored day file is a bare length-prefixed ITCH stream with no MoldUDP64
// wrapper -- that wrapper exists only to carry messages across a network, and
// is stripped once they are received and ordered. So this puts it back:
// batches messages into packets, numbers them, and sends them.
//
// Being the sender buys what a live feed never would: packets can be dropped
// and duplicated deliberately, so gap detection is demonstrated rather than
// hoped for.
//
//   ./ob_feed_handler --port 26477 --orders 262144
//   ./ob_publish --file data/01302019.itch --port 26477 --drop-every 1000

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "feed/itch.hpp"
#include "feed/moldudp64.hpp"

namespace {

void usage(const char* argv0) {
    std::printf(
        "usage: %s --file PATH [options]\n"
        "  --file PATH         an uncompressed ITCH 5.0 stream\n"
        "  --host ADDR         destination (default 127.0.0.1)\n"
        "  --group ADDR        multicast group instead of --host\n"
        "  --interface ADDR    local interface to send multicast from\n"
        "  --port N            destination port (default 26477)\n"
        "  --session NAME      MoldUDP64 session id (default REPLAY01)\n"
        "  --messages N        stop after N messages (0 = whole file)\n"
        "  --max-payload N     bytes per packet before the header (default 1400)\n"
        "  --rate N            packets per second (0 = as fast as possible)\n"
        "  --drop-every N      skip every Nth packet, to exercise gap detection\n"
        "  --dup-every N       send every Nth packet twice\n"
        "  --heartbeat-every N send a heartbeat every N packets\n",
        argv0);
}

void put16(std::vector<unsigned char>& b, std::uint16_t v) {
    b.push_back(static_cast<unsigned char>(v >> 8));
    b.push_back(static_cast<unsigned char>(v));
}

void put64(std::vector<unsigned char>& b, std::uint64_t v) {
    for (int s = 56; s >= 0; s -= 8) b.push_back(static_cast<unsigned char>(v >> s));
}

// A MoldUDP64 downstream packet header: 10 bytes of session, 8 of sequence,
// 2 of count. Written here rather than reusing the test writer so the sender
// and the receiver stay independent implementations.
void put_header(std::vector<unsigned char>& b, const std::string& session,
                std::uint64_t sequence, std::uint16_t count) {
    char s[feed::kMoldSessionLen];
    std::memset(s, ' ', sizeof(s));
    const std::size_t n = session.size();
    std::memcpy(s, session.data(), n < sizeof(s) ? n : sizeof(s));
    b.insert(b.end(), s, s + sizeof(s));
    put64(b, sequence);
    put16(b, count);
}

}  // namespace

int main(int argc, char** argv) {
    std::string path, host = "127.0.0.1", group, interface, session = "REPLAY01";
    std::uint16_t port = 26477;
    std::uint64_t limit = 0;
    std::size_t max_payload = 1400;
    double rate = 0.0;
    std::uint64_t drop_every = 0, dup_every = 0, heartbeat_every = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_next = (i + 1 < argc);
        if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else if (a == "--file" && has_next) path = argv[++i];
        else if (a == "--host" && has_next) host = argv[++i];
        else if (a == "--group" && has_next) group = argv[++i];
        else if (a == "--interface" && has_next) interface = argv[++i];
        else if (a == "--session" && has_next) session = argv[++i];
        else if (a == "--port" && has_next) port = static_cast<std::uint16_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--messages" && has_next) limit = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--max-payload" && has_next) max_payload = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--rate" && has_next) rate = std::strtod(argv[++i], nullptr);
        else if (a == "--drop-every" && has_next) drop_every = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--dup-every" && has_next) dup_every = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--heartbeat-every" && has_next) heartbeat_every = std::strtoull(argv[++i], nullptr, 10);
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); usage(argv[0]); return 2; }
    }
    if (path.empty()) { usage(argv[0]); return 2; }

    const int in = ::open(path.c_str(), O_RDONLY);
    if (in < 0) { std::perror("open"); return 1; }
    struct stat st{};
    if (::fstat(in, &st) != 0) { std::perror("fstat"); ::close(in); return 1; }
    const auto size = static_cast<std::size_t>(st.st_size);
    void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, in, 0);
    if (mapped == MAP_FAILED) { std::perror("mmap"); ::close(in); return 1; }
    ::madvise(mapped, size, MADV_SEQUENTIAL);
    const auto* data = static_cast<const unsigned char*>(mapped);

    const int sock = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (sock < 0) { std::perror("socket"); return 1; }

    const std::string dest = group.empty() ? host : group;
    if (!group.empty()) {
        in_addr out{};
        if (!interface.empty() && ::inet_pton(AF_INET, interface.c_str(), &out) == 1) {
            if (::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_IF, &out, sizeof(out)) < 0) {
                std::perror("IP_MULTICAST_IF");
            }
        }
        // Without this the sender's own multicasts never return to this host,
        // so a loopback test would see nothing.
        unsigned char loop = 1;
        (void)::setsockopt(sock, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof(loop));
    }

    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    if (::inet_pton(AF_INET, dest.c_str(), &to.sin_addr) != 1) {
        std::fprintf(stderr, "not a valid address: %s\n", dest.c_str());
        return 1;
    }

    std::printf("publishing %s (%.1f MB) to %s:%u as session %s\n",
                path.c_str(), size / 1048576.0, dest.c_str(), port, session.c_str());
    if (drop_every) std::printf("  dropping every %llu packets on purpose\n",
                                (unsigned long long)drop_every);

    std::vector<unsigned char> packet;
    packet.reserve(max_payload + feed::kMoldHeaderLen);

    std::uint64_t sequence = 1, messages = 0, packets = 0;
    std::uint64_t sent = 0, dropped = 0, duped = 0, beats = 0;
    const double interval_ns = rate > 0 ? 1e9 / rate : 0.0;
    const auto started = std::chrono::steady_clock::now();

    std::size_t at = 0;
    while (at + 2 <= size) {
        // Fill one packet with whole messages, up to the payload budget. A
        // fragmented datagram loses everything if one fragment is dropped, so
        // staying under the MTU matters more than packing tightly.
        packet.clear();
        packet.resize(feed::kMoldHeaderLen);          // header written after the count is known
        std::uint16_t count = 0;
        while (at + 2 <= size) {
            const std::size_t len = feed::be16(data + at);
            if (at + 2 + len > size) { at = size; break; }   // partial tail
            if (packet.size() + 2 + len > max_payload + feed::kMoldHeaderLen) break;
            put16(packet, static_cast<std::uint16_t>(len));
            packet.insert(packet.end(), data + at + 2, data + at + 2 + len);
            at += 2 + len;
            ++count;
            ++messages;
            if (limit != 0 && messages >= limit) break;
        }
        if (count == 0) break;

        std::vector<unsigned char> header;
        header.reserve(feed::kMoldHeaderLen);
        put_header(header, session, sequence, count);
        std::memcpy(packet.data(), header.data(), feed::kMoldHeaderLen);

        ++packets;
        const bool drop = (drop_every != 0 && packets % drop_every == 0);
        if (drop) {
            // Built and numbered, never sent -- so the receiver sees the
            // sequence jump, which is exactly what it must detect.
            ++dropped;
        } else {
            if (::sendto(sock, packet.data(), packet.size(), 0,
                         reinterpret_cast<sockaddr*>(&to), sizeof(to)) < 0) {
                std::perror("sendto");
                break;
            }
            ++sent;
            if (dup_every != 0 && packets % dup_every == 0) {
                (void)::sendto(sock, packet.data(), packet.size(), 0,
                               reinterpret_cast<sockaddr*>(&to), sizeof(to));
                ++duped;
            }
        }
        if (heartbeat_every != 0 && packets % heartbeat_every == 0) {
            std::vector<unsigned char> hb;
            put_header(hb, session, sequence + count, feed::kMoldHeartbeat);
            (void)::sendto(sock, hb.data(), hb.size(), 0,
                           reinterpret_cast<sockaddr*>(&to), sizeof(to));
            ++beats;
        }

        sequence += count;      // the dropped packet still consumes its numbers
        if (interval_ns > 0) {
            std::this_thread::sleep_for(std::chrono::nanoseconds(
                static_cast<long long>(interval_ns)));
        }
        if (limit != 0 && messages >= limit) break;
    }

    // End of session, so the receiver knows the stream finished rather than
    // stalled.
    {
        std::vector<unsigned char> eos;
        put_header(eos, session, sequence, feed::kMoldEndOfSession);
        (void)::sendto(sock, eos.data(), eos.size(), 0,
                       reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }

    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - started).count();
    ::close(sock);
    ::munmap(mapped, size);
    ::close(in);

    std::printf("\n%llu messages in %llu packets, %.2fs\n",
                (unsigned long long)messages, (unsigned long long)packets, seconds);
    std::printf("  sent %llu, dropped %llu on purpose, duplicated %llu, heartbeats %llu\n",
                (unsigned long long)sent, (unsigned long long)dropped,
                (unsigned long long)duped, (unsigned long long)beats);
    std::printf("  %.0f packets/s, %.2f M messages/s\n",
                sent / seconds, messages / seconds / 1e6);
    if (dropped) {
        std::printf("  the handler should report %llu gaps\n",
                    (unsigned long long)dropped);
    }
    return 0;
}
