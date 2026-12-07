// Replays a real NASDAQ ITCH day file through the book builder.
//
// Everything in milestones 6 to 8 was tested against bytes this project
// generated itself. This is the first time the decoder meets data it did not
// write, which is the only way to find out whether three things are true:
//
//   1. the offsets are right -- a wrong one shows up as nonsense prices or a
//      length prefix that disagrees with the spec
//   2. the penny price scale holds for display prices, as Reg NMS Rule 612
//      implies, while execution prices are sometimes sub-penny
//   3. the book is actually correct -- a rebuilt book must NEVER cross, so
//      best_bid < best_ask is checked after every single message
//
// The file is mapped rather than read, so a multi-gigabyte day needs no more
// resident memory than the kernel decides to keep.

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "bench/timer.hpp"
#include "engine/order_book.hpp"
#include "feed/book_builder.hpp"
#include "feed/itch.hpp"

namespace {

void usage(const char* argv0) {
    std::printf(
        "usage: %s --file PATH [options]\n"
        "  --file PATH       an uncompressed ITCH 5.0 stream\n"
        "  --symbols N       how many symbols get books (0 = all; default 64)\n"
        "  --window F        window as a fraction of the opening price (0.25)\n"
        "  --max-ticks N     cap on derived price levels per symbol (65536)\n"
        "  --orders N        live orders per symbol (default 65536)\n"
        "  --messages N      stop after N messages (0 = whole file)\n"
        "  --no-check        skip the crossed-book check, for a clean "
        "throughput number\n",
        argv0);
}

struct Counts {
    std::uint64_t by_type[256]{};
    std::uint64_t total{};
    std::uint64_t unknown{};
    std::uint64_t length_mismatch{};
};

const char* type_name(unsigned char t) {
    switch (t) {
        case 'S': return "System Event";
        case 'R': return "Stock Directory";
        case 'H': return "Trading Action";
        case 'Y': return "Reg SHO";
        case 'L': return "Participant Position";
        case 'V': return "MWCB Levels";
        case 'W': return "MWCB Status";
        case 'K': return "Quoting Period";
        case 'J': return "LULD Collar";
        case 'h': return "Operational Halt";
        case 'A': return "Add Order";
        case 'F': return "Add Order MPID";
        case 'E': return "Order Executed";
        case 'C': return "Executed w/ Price";
        case 'X': return "Order Cancel";
        case 'D': return "Order Delete";
        case 'U': return "Order Replace";
        case 'P': return "Trade (non-cross)";
        case 'Q': return "Cross Trade";
        case 'B': return "Broken Trade";
        case 'I': return "NOII";
        case 'N': return "RPII";
        case 'O': return "Direct Listing";
        default:  return "?";
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::string path;
    feed::BuilderConfig cfg;
    cfg.max_symbols = 64;
    cfg.max_orders = 65536;
    std::uint64_t limit = 0;
    bool check = true;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_next = (i + 1 < argc);
        if (a == "--help" || a == "-h") { usage(argv[0]); return 0; }
        else if (a == "--no-check") check = false;
        else if (a == "--file" && has_next) path = argv[++i];
        else if (a == "--symbols" && has_next) cfg.max_symbols = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--window" && has_next) cfg.window_fraction = std::strtod(argv[++i], nullptr);
        else if (a == "--max-ticks" && has_next) cfg.max_tick_count = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--orders" && has_next) cfg.max_orders = std::strtoull(argv[++i], nullptr, 10);
        else if (a == "--messages" && has_next) limit = std::strtoull(argv[++i], nullptr, 10);
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); usage(argv[0]); return 2; }
    }
    if (path.empty()) { usage(argv[0]); return 2; }

    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) { std::perror("open"); return 1; }
    struct stat st{};
    if (::fstat(fd, &st) != 0) { std::perror("fstat"); ::close(fd); return 1; }
    const auto size = static_cast<std::size_t>(st.st_size);

    void* mapped = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) { std::perror("mmap"); ::close(fd); return 1; }
    // Sequential access from front to back, which is worth telling the kernel
    // so it reads ahead instead of faulting a page at a time.
    ::madvise(mapped, size, MADV_SEQUENTIAL);
    const auto* data = static_cast<const unsigned char*>(mapped);

    std::printf("replaying %s  (%.1f MB)\n", path.c_str(), size / 1048576.0);
    std::printf("  %zu symbols watched, window +/-%.0f%% of the opening price "
                "(%zu..%zu ticks), %zu orders each\n  crossed-book check %s\n\n",
                cfg.max_symbols, cfg.window_fraction * 100.0,
                cfg.min_tick_count, cfg.max_tick_count, cfg.max_orders,
                check ? "ON" : "off");

    feed::BookBuilder builder(cfg);
    std::vector<engine::Trade> trades;
    trades.reserve(1 << 16);
    Counts counts;

    std::uint64_t crossed = 0;
    std::uint64_t first_crossed_at = 0;
    std::uint64_t bytes_done = 0;

    const std::uint64_t t0 = bench::now_ticks();
    std::size_t at = 0;
    while (at + 2 <= size) {
        const std::size_t len = feed::be16(data + at);
        if (at + 2 + len > size) break;          // a partial message at the tail
        const unsigned char* m = data + at + 2;
        at += 2 + len;

        ++counts.total;
        ++counts.by_type[m[0]];
        if (feed::expected_length(static_cast<char>(m[0])) == 0) {
            ++counts.unknown;
        } else if (feed::expected_length(static_cast<char>(m[0])) != len) {
            // The stream's own length disagrees with the spec layout. If this
            // ever fires on real data, one of them is wrong and every offset
            // in that message is suspect.
            ++counts.length_mismatch;
        }

        builder.apply(m, len, trades);

        if (check) {
            // A correctly rebuilt book cannot cross: somebody would have
            // traded. If it does, a message was misapplied.
            const std::uint16_t locate = feed::be16(m + 1);
            if (const engine::OrderBook* b = builder.book(locate); b != nullptr) {
                const engine::Tick bid = b->best_bid();
                const engine::Tick ask = b->best_ask();
                if (bid != engine::OrderBook::kNoBid &&
                    ask != engine::OrderBook::kNoAsk && bid >= ask) {
                    if (crossed == 0) first_crossed_at = counts.total;
                    ++crossed;
                }
            }
        }

        if (trades.size() > (1u << 15)) trades.clear();   // bounded memory
        bytes_done = at;
        if (limit != 0 && counts.total >= limit) break;
    }
    const std::uint64_t t1 = bench::now_ticks();
    const double seconds = static_cast<double>(t1 - t0) * bench::ns_per_tick() / 1e9;

    ::munmap(mapped, size);
    ::close(fd);

    const feed::BuilderStats& s = builder.stats();

    std::printf("throughput\n");
    std::printf("  %llu messages in %.2fs  =  %.2f M messages/s\n",
                (unsigned long long)counts.total, seconds,
                counts.total / seconds / 1e6);
    std::printf("  %.1f MB of stream  =  %.0f MB/s\n",
                bytes_done / 1048576.0, bytes_done / 1048576.0 / seconds);
    std::printf("  %.0f ns per message\n\n",
                seconds * 1e9 / static_cast<double>(counts.total));

    std::printf("message mix (what a real trading day actually looks like)\n");
    for (int t = 0; t < 256; ++t) {
        if (counts.by_type[t] == 0) continue;
        std::printf("  %c  %-20s %12llu  %5.2f%%%s\n", t, type_name((unsigned char)t),
                    (unsigned long long)counts.by_type[t],
                    100.0 * (double)counts.by_type[t] / (double)counts.total,
                    feed::expected_length((char)t) == 0 ? "   (skipped)" : "");
    }

    std::printf("\nformat validation\n");
    std::printf("  length prefix vs spec length:  %llu mismatches%s\n",
                (unsigned long long)counts.length_mismatch,
                counts.length_mismatch == 0
                    ? "   <-- every offset we decode is confirmed"
                    : "   <-- OUR TABLE AND THE FEED DISAGREE");
    std::printf("  display prices not a whole penny:    %llu%s\n",
                (unsigned long long)s.display_price_not_a_tick,
                s.display_price_not_a_tick == 0
                    ? "   <-- as Reg NMS Rule 612 implies" : "");
    std::printf("  execution prices not a whole penny:  %llu  (%.4f%% of executions)\n",
                (unsigned long long)s.exec_price_not_a_tick,
                s.executions ? 100.0 * (double)s.exec_price_not_a_tick /
                                   (double)s.executions : 0.0);
    std::printf("  bad side values:                     %llu\n",
                (unsigned long long)s.bad_side);

    std::printf("\ncorrectness\n");
    if (!check) {
        std::printf("  crossed-book check was disabled\n");
    } else {
        std::printf("  crossed books: %llu%s\n", (unsigned long long)crossed,
                    crossed == 0 ? "   <-- the book never crossed, not once"
                                 : "   <-- A MESSAGE WAS MISAPPLIED");
        if (crossed) std::printf("  first at message %llu\n",
                                 (unsigned long long)first_crossed_at);
    }

    std::printf("\nbook activity (watched symbols only)\n");
    std::printf("  applied %llu of %llu messages\n",
                (unsigned long long)s.messages_applied,
                (unsigned long long)s.messages_seen);
    std::printf("  adds %llu  executions %llu  cancels %llu  deletes %llu  replaces %llu\n",
                (unsigned long long)s.adds, (unsigned long long)s.executions,
                (unsigned long long)s.cancels, (unsigned long long)s.deletes,
                (unsigned long long)s.replaces);
    const double removals = static_cast<double>(s.cancels + s.deletes);
    if (s.executions) {
        std::printf("  cancel+delete : execution ratio = %.1f : 1\n",
                    removals / static_cast<double>(s.executions));
    }
    std::printf("  symbols given books %llu, not subscribed %llu\n",
                (unsigned long long)s.directories,
                (unsigned long long)s.symbols_not_watched);
    std::printf("  refused: %llu unknown ids, %llu out of window, %llu add rejected\n",
                (unsigned long long)s.unknown_order_ids,
                (unsigned long long)s.price_out_of_window,
                (unsigned long long)s.adds_rejected);
    if (s.adds_rejected) {
        std::printf("           ^ max_orders (%zu) may be too small for these symbols\n",
                    cfg.max_orders);
    }
    if (s.price_out_of_window) {
        std::printf("           ^ window (+/-%.0f%%) may be too narrow\n",
                    cfg.window_fraction * 100.0);
    }
    std::printf("  derived tick counts clamped to a bound: %llu times\n",
                (unsigned long long)s.ticks_clamped);
    return 0;
}
