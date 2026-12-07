// A runnable feed handler.
//
// Everything else the build produces is a test, a benchmark, a library, or a
// Python module. This is the program: open a socket, receive MoldUDP64, build
// the books, and report what happened.
//
// There is no NASDAQ feed reachable from a laptop, so the useful way to run it
// is against the Python publisher in tools/publish.py over loopback.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "feed/feed_handler.hpp"

namespace {

std::atomic<bool> g_stop{false};

void on_signal(int) { g_stop.store(true, std::memory_order_release); }

void usage(const char* argv0) {
    std::printf(
        "usage: %s [options]\n"
        "  --port N          UDP port to listen on (default 26477)\n"
        "  --group ADDR      multicast group to join (default: none, unicast)\n"
        "  --interface ADDR  local interface for the join (default: any)\n"
        "  --rcvbuf BYTES    requested SO_RCVBUF (default 8388608)\n"
        "  --window F        price window as a fraction of the opening price\n"
        "                    (default 0.25, i.e. +/-25%)\n"
        "  --max-ticks N     cap on derived price levels per symbol\n"
        "  --orders N        live orders per symbol (default 4096)\n"
        "  --symbols N       how many symbols get books (0 = all; default 64).\n"
        "                    A real day names thousands, and a book is\n"
        "                    megabytes of level arrays.\n"
        "  --seconds N       stop after N seconds (default: until Ctrl-C)\n"
        "  --check           verify after every message that the book has not\n"
        "                    crossed (cheap, but on the book thread's path)\n"
        "  --quiet           no periodic status line\n",
        argv0);
}

// Only the counters worth watching while it runs. Everything else is printed
// at the end.
void print_status(const feed::FeedHandler& h, double elapsed) {
    std::printf("\r  %7.1fs  %10llu packets  %8.0f pkt/s",
                elapsed,
                static_cast<unsigned long long>(h.packets_received_live()),
                elapsed > 0 ? static_cast<double>(h.packets_received_live()) / elapsed
                            : 0.0);
    std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
    feed::FeedHandler::Config cfg;
    cfg.builder.max_symbols = 64;
    cfg.socket.port = 26477;
    cfg.socket.recv_timeout_ms = 100;
    int seconds = 0;
    bool quiet = false;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_next = (i + 1 < argc);
        if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else if (a == "--quiet") quiet = true;
        else if (a == "--check") cfg.check_invariants = true;
        else if (a == "--port" && has_next) cfg.socket.port =
            static_cast<std::uint16_t>(std::strtoul(argv[++i], nullptr, 10));
        else if (a == "--group" && has_next) cfg.socket.group = argv[++i];
        else if (a == "--interface" && has_next) cfg.socket.interface = argv[++i];
        else if (a == "--rcvbuf" && has_next) cfg.socket.recv_buffer_bytes =
            static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        else if (a == "--window" && has_next) cfg.builder.window_fraction =
            std::strtod(argv[++i], nullptr);
        else if (a == "--max-ticks" && has_next) cfg.builder.max_tick_count =
            std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--orders" && has_next) cfg.builder.max_orders =
            std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--symbols" && has_next) cfg.builder.max_symbols =
            std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--seconds" && has_next) seconds =
            static_cast<int>(std::strtol(argv[++i], nullptr, 10));
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str());
               usage(argv[0]); return 2; }
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);

    feed::FeedHandler handler;
    std::string error;
    if (!handler.start(cfg, error)) {
        std::fprintf(stderr, "failed to start: %s\n", error.c_str());
        return 1;
    }

    std::printf("listening on port %u%s%s\n", handler.local_port(),
                cfg.socket.group.empty() ? "" : ", group ",
                cfg.socket.group.empty() ? "" : cfg.socket.group.c_str());
    // Requested and granted differ silently when the request exceeds the
    // system cap, so both are printed rather than just the one we asked for.
    std::printf("SO_RCVBUF requested %d, granted %d%s\n",
                cfg.socket.recv_buffer_bytes, handler.granted_recv_buffer(),
                handler.granted_recv_buffer() < cfg.socket.recv_buffer_bytes
                    ? "  <-- clamped by the system cap" : "");
    std::printf("Ctrl-C to stop\n\n");

    const auto started = std::chrono::steady_clock::now();
    while (!g_stop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const double elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - started).count();
        if (!quiet) print_status(handler, elapsed);
        if (seconds > 0 && elapsed >= seconds) break;
    }
    const double elapsed = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - started).count();

    handler.stop();   // drains the ring before joining, so nothing queued is lost
    if (!quiet) std::printf("\n");

    const feed::HandlerStats& hs = handler.handler_stats();
    const feed::MoldStats& ms = handler.mold_stats();
    const feed::BuilderStats& bs = handler.builder_stats();

    std::printf("\nsocket\n");
    std::printf("  packets received    %llu\n", (unsigned long long)hs.packets_received);
    std::printf("  receive errors      %llu\n", (unsigned long long)hs.receive_errors);
    std::printf("  oversized packets   %llu\n", (unsigned long long)hs.truncated_packets);
    std::printf("  dropped, ring full  %llu%s\n",
                (unsigned long long)hs.ring_full_drops,
                hs.ring_full_drops ? "   <-- the book thread fell behind" : "");

    const std::string session = handler.mold_session();
    std::printf("\nMoldUDP64   session %s, next expected sequence %llu\n",
                session.empty() ? "(none seen)" : session.c_str(),
                (unsigned long long)handler.expected_sequence());
    std::printf("  messages delivered  %llu\n", (unsigned long long)ms.messages_delivered);
    std::printf("  duplicates skipped  %llu\n", (unsigned long long)ms.duplicates_skipped);
    std::printf("  heartbeats          %llu\n", (unsigned long long)ms.heartbeats);
    std::printf("  GAPS                %llu  (%llu messages missed)%s\n",
                (unsigned long long)ms.gaps, (unsigned long long)ms.messages_missed,
                ms.gaps ? "   <-- data was lost" : "");
    std::printf("  malformed           %llu short, %llu length-mismatched blocks\n",
                (unsigned long long)ms.short_packets,
                (unsigned long long)ms.truncated_blocks);

    std::printf("\ncorrectness\n");
    if (!cfg.check_invariants) {
        std::printf("  crossed-book check was off (pass --check)\n");
    } else {
        const std::uint64_t crossed = handler.process_stats().crossed_books;
        std::printf("  crossed books: %llu%s\n", (unsigned long long)crossed,
                    crossed == 0
                        ? "   <-- the book never crossed"
                        : (ms.gaps ? "   <-- but data was lost, so expected"
                                   : "   <-- WITH NO GAPS: A MESSAGE WAS MISAPPLIED"));
    }

    std::printf("\nbook\n");
    std::printf("  applied             %llu of %llu messages\n",
                (unsigned long long)bs.messages_applied,
                (unsigned long long)bs.messages_seen);
    std::printf("  adds %llu  executions %llu  cancels %llu  deletes %llu  replaces %llu\n",
                (unsigned long long)bs.adds, (unsigned long long)bs.executions,
                (unsigned long long)bs.cancels, (unsigned long long)bs.deletes,
                (unsigned long long)bs.replaces);
    std::printf("  trades reported     %llu (%llu non-printable, not counted)\n",
                (unsigned long long)bs.trades_emitted,
                (unsigned long long)bs.trades_non_printable);
    std::printf("  refused: %llu unknown ids, %llu out of window, %llu sub-penny display,\n"
                "           %llu bad side, %llu add rejected, %llu length mismatch\n",
                (unsigned long long)bs.unknown_order_ids,
                (unsigned long long)bs.price_out_of_window,
                (unsigned long long)bs.display_price_not_a_tick,
                (unsigned long long)bs.bad_side,
                (unsigned long long)bs.adds_rejected,
                (unsigned long long)bs.length_mismatches);
    std::printf("  sub-penny execution prices %llu  (expected: midpoint and retail "
                "improvement are legitimately sub-penny)\n",
                (unsigned long long)bs.exec_price_not_a_tick);

    if (elapsed > 0) {
        std::printf("\n  %.1fs elapsed, %.0f packets/s, %.0f messages/s\n", elapsed,
                    static_cast<double>(hs.packets_received) / elapsed,
                    static_cast<double>(ms.messages_delivered) / elapsed);
    }
    return 0;
}
