// Replay of recorded ITCH 5.0 messages in two modes: throughput and latency.
// Usage: fastbook_replay FILE [--max-messages N] [--warmup N] [--chunk-mb N]
//                       [--pass throughput|latency|both]
// Parameters:
//   FILE: uncompressed ITCH 5.0 file, or /dev/stdin (a pipe needs a single --pass)
//   --warmup N: drop the first N timed messages from the histograms (default 1M)
//   --max-messages N: stop after N frames, counting skipped and bad ones (default 0 = whole file)
//   --chunk-mb N: read N MB at a time (default 64)
//   --pass: throughput, latency or both (default both)
#include <fastbook/itch/order_book_builder.h>
#include <fastbook/itch/parser.h>
#include <fastbook/order_book.h>
#include <fastbook/utils/byte_order.h>
#include <fcntl.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>
#include <x86intrin.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using fastbook::itch::OrderBookBuilder;
using fastbook::itch::ParseStats;
inline std::uint64_t tsc_start() {
    _mm_lfence();  // serialize to avoid counting instructions from the previous frame
    std::uint64_t t = __rdtsc();
    _mm_lfence();  // serialize to avoid counting instructions from the next frame
    return t;
}

inline std::uint64_t tsc_stop() {
    unsigned aux;
    std::uint64_t t = __rdtscp(&aux);
    _mm_lfence();  // serialize to avoid counting instructions from the next frame
    return t;
}

double calibrate_tsc_ghz() {  // Measure the TSC frequency in GHz by sleeping for 500 ms and
                              // measuring the TSC ticks.
    auto c0 = std::chrono::steady_clock::now();
    std::uint64_t t0 = tsc_start();
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    auto c1 = std::chrono::steady_clock::now();
    std::uint64_t t1 = tsc_stop();
    double ns = std::chrono::duration<double, std::nano>(c1 - c0).count();
    return static_cast<double>(t1 - t0) / ns;
}

std::uint64_t timer_overhead_ticks() {  // Measure the overhead of a start/stop pair, to subtract
                                        // from the measured times if desired.
    std::vector<std::uint64_t> v(100000);
    for (auto& x : v) {
        std::uint64_t a = tsc_start();
        std::uint64_t b = tsc_stop();
        x = b - a;
    }
    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
    return v[v.size() / 2];
}

// Histogram of ticks, with linear buckets for small values and logarithmic buckets for larger
// values.
class Histogram {
public:
    void record(std::uint64_t ticks) {
        ++total_;
        max_ = std::max(max_, ticks);
        if (ticks < kLinear) {
            ++linear_[ticks];
        } else {
            ++log_[log_index(ticks)];
        }
    }

    std::uint64_t total() const { return total_; }
    std::uint64_t max() const { return max_; }

    std::uint64_t quantile(double q) const {
        // Return the q-th quantile (0 <= q <= 1) of the recorded ticks. For example, q=0.5 is the
        // median.
        if (total_ == 0) {
            return 0;
        }
        auto rank = static_cast<std::uint64_t>(q * static_cast<double>(total_ - 1)) + 1;
        std::uint64_t seen = 0;
        for (std::uint64_t i = 0; i < kLinear; ++i) {
            seen += linear_[i];
            if (seen >= rank) return i;
        }
        for (std::size_t i = 0; i < log_.size(); ++i) {
            seen += log_[i];
            if (seen >= rank) return std::min(max_, upper_bound(i));
        }
        return max_;
    }

private:
    static constexpr std::uint64_t kLinear = 8192;  // linear buckets for 0..8191 ticks
    static constexpr int kSubBits =
        3;  // 3 bits of sub-buckets for the logarithmic part. Sub-buckets are 0..7, so each log
            // bucket has 8 sub-buckets.
    static constexpr std::uint64_t kSub = std::uint64_t{1} << kSubBits;

    static std::size_t log_index(std::uint64_t ticks) {
        int b = std::bit_width(ticks) - 1;
        std::uint64_t sub = (ticks >> (b - kSubBits)) & (kSub - 1);
        return static_cast<std::size_t>(b) * kSub + sub;
    }
    static std::uint64_t upper_bound(std::size_t index) {
        int b = static_cast<int>(index / kSub);
        std::uint64_t sub = index % kSub;
        return ((kSub + sub + 1) << (b - kSubBits)) - 1;
    }

    std::vector<std::uint64_t> linear_ = std::vector<std::uint64_t>(kLinear);
    std::array<std::uint64_t, 64 * kSub> log_{};
    std::uint64_t total_ = 0;
    std::uint64_t max_ = 0;
};

class ChunkReader {
public:
    ChunkReader(const char* path, std::size_t chunk) : buf_(chunk) {
        fd_ = ::open(path, O_RDONLY);
        if (fd_ < 0) {
            std::perror(path);
            std::exit(1);
        }
        ::posix_fadvise(
            fd_, 0, 0, POSIX_FADV_SEQUENTIAL);  // hint to the kernel that we will read sequentially
    }
    ~ChunkReader() { ::close(fd_); }
    ChunkReader(const ChunkReader&) = delete;
    ChunkReader& operator=(const ChunkReader&) = delete;

    // Moves the last `keep` bytes to the front and fills the rest of the buffer. Returns the
    // number of bytes held, or nullopt at end of file. The buffer is at least 1 MB and a frame is
    // at most 65537 bytes, so there is always room to read: no new bytes means end of file.
    std::optional<std::size_t> next(std::size_t keep) {
        if (keep > 0) {
            std::memmove(buf_.data(), buf_.data() + used_ - keep, keep);
        }
        std::size_t n = keep;
        while (n < buf_.size()) {
            ssize_t r = ::read(fd_, buf_.data() + n, buf_.size() - n);
            if (r < 0) {
                std::perror("read");
                std::exit(1);
            }
            if (r == 0) {
                break;
            }
            n += static_cast<std::size_t>(r);
        }
        used_ = n;
        if (n == keep) return std::nullopt;
        return n;
    }

    const std::uint8_t* data() const { return buf_.data(); }

private:
    int fd_ = -1;
    std::vector<std::uint8_t> buf_;
    std::size_t used_ = 0;
};

void add(ParseStats& to, const ParseStats& from) {
    to.messages += from.messages;
    to.skipped += from.skipped;
    to.bad_length += from.bad_length;
}

struct Options {
    const char* path = nullptr;
    std::uint64_t warmup = 1'000'000;  // timed messages dropped from the histograms
    std::uint64_t max_messages = 0;    // 0 = whole file
    std::size_t chunk = std::size_t{64} << 20;
    bool run_throughput = true;
    bool run_latency = true;
};

Options parse_args(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto text = [&]() -> std::string_view {
            if (i + 1 >= argc) {
                std::cerr << "missing value for " << argv[i] << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        auto value = [&]() -> std::uint64_t {
            const std::string_view v = text();
            const char* end = v.data() + v.size();
            std::uint64_t number = 0;
            const auto [ptr, ec] = std::from_chars(v.data(), end, number);
            if (ec != std::errc{} || ptr != end) {
                std::cerr << "not a number: " << v << "\n";
                std::exit(2);
            }
            return number;
        };
        if (a == "--warmup") {
            o.warmup = value();
        } else if (a == "--max-messages") {
            o.max_messages = value();
        } else if (a == "--pass") {
            const std::string_view v = text();
            o.run_throughput = v == "throughput" || v == "both";
            o.run_latency = v == "latency" || v == "both";
            if (!o.run_throughput && !o.run_latency) {
                std::cerr << "--pass takes throughput, latency or both\n";
                std::exit(2);
            }
        } else if (a == "--chunk-mb") {
            const std::uint64_t mb = value();
            if (mb < 1) {
                std::cerr << "--chunk-mb must be at least 1\n";
                std::exit(2);
            }
            o.chunk = static_cast<std::size_t>(mb) << 20;
        } else if (!a.empty() && a[0] != '-' && o.path == nullptr) {
            o.path = argv[i];
        } else {
            std::cerr << "unknown argument " << argv[i] << "\n";
            std::exit(2);
        }
    }
    if (o.path == nullptr) {
        std::cerr << "usage: " << argv[0]
                  << " FILE [--max-messages N] [--warmup N] [--chunk-mb N]"
                     " [--pass throughput|latency|both]\n";
        std::exit(2);
    }
    // Each pass opens the file again, so a pipe would leave the second pass with no input.
    struct stat st {};
    if (o.run_throughput && o.run_latency && ::stat(o.path, &st) == 0 && !S_ISREG(st.st_mode)) {
        std::cerr << "both passes need a regular file; with a pipe use --pass throughput or "
                     "--pass latency\n";
        std::exit(2);
    }
    return o;
}

std::string cpu_model() {
    std::ifstream in("/proc/cpuinfo");
    std::string line;
    while (std::getline(in, line)) {
        if (line.rfind("model name", 0) == 0) {
            auto p = line.find(':');
            return p == std::string::npos ? line : line.substr(p + 2);
        }
    }
    return "unknown";
}

void print_book_errors(const OrderBookBuilder& builder) {
    std::array<std::uint64_t, fastbook::COUNT> sum{};
    for (std::uint32_t loc = 0; loc <= 0xFFFF; ++loc) {
        const auto& book = builder.book(static_cast<std::uint16_t>(loc));
        for (int c = 0; c < fastbook::COUNT; ++c) {
            sum[c] += book.error_count(static_cast<fastbook::ErrorCode>(c));
        }
    }
    std::cout << "  book errors: order_id_exists=" << sum[fastbook::ORDER_ID_EXISTS]
              << " order_id_not_found=" << sum[fastbook::ORDER_ID_NOT_FOUND]
              << " insufficient_quantity=" << sum[fastbook::INSUFFICIENT_QUANTITY]
              << " invalid_quantity=" << sum[fastbook::INVALID_QUANTITY]
              << " bad_side=" << builder.bad_side() << "\n";
}

// Bytes left over at end of file mean the last frame is cut off.
bool check_tail(std::size_t tail) {
    if (tail == 0) return true;
    std::cerr << "truncated input: " << tail << " bytes of an incomplete frame at end of file\n";
    return false;
}

struct PageFaults {
    long minor = 0;
    long major = 0;
};

PageFaults page_faults() {
    rusage usage{};
    ::getrusage(RUSAGE_SELF, &usage);
    return {usage.ru_minflt, usage.ru_majflt};
}

void print_stats(const ParseStats& s) {
    std::cout << "  messages decoded=" << s.messages << " skipped(not book)=" << s.skipped
              << " bad_length=" << s.bad_length << "\n";
}

// Length of the prefix of data that holds at most `limit` complete frames. Returns n if the
// chunk has fewer, so that parse() still sees the incomplete tail.
std::size_t prefix_of_frames(const std::uint8_t* data, std::size_t n, std::uint64_t limit) {
    std::size_t pos = 0;
    for (std::uint64_t count = 0; count < limit; ++count) {
        if (n - pos < 2) return n;
        std::size_t frame = 2 + fastbook::utils::read_uint16_be(data + pos);
        if (n - pos < frame) return n;
        pos += frame;
    }
    return pos;
}

bool throughput_pass(const Options& o) {
    auto builder = std::make_unique<OrderBookBuilder>();
    ChunkReader reader(o.path, o.chunk);
    ParseStats total;
    std::size_t keep = 0;
    std::uint64_t bytes = 0;
    double seconds = 0;
    bool limit_hit = false;
    PageFaults faults;  // taken during the timed parse calls only
    using clock = std::chrono::steady_clock;
    while (const auto got = reader.next(keep)) {
        const std::size_t n = *got;
        std::size_t len = n;
        if (o.max_messages) {  // cut before the timer starts
            std::uint64_t done = total.messages + total.skipped + total.bad_length;
            len = prefix_of_frames(reader.data(), n, o.max_messages - done);
        }
        const PageFaults before = page_faults();
        auto t0 = clock::now();
        ParseStats s = fastbook::itch::parse(reader.data(), len, *builder);
        auto t1 = clock::now();
        const PageFaults after = page_faults();
        faults.minor += after.minor - before.minor;
        faults.major += after.major - before.major;
        seconds += std::chrono::duration<double>(t1 - t0).count();
        add(total, s);
        bytes += s.consumed;
        // Measured from n, not len: the bytes past a --max-messages cut are still unconsumed.
        keep = n - s.consumed;
        if (o.max_messages && total.messages + total.skipped + total.bad_length >= o.max_messages) {
            limit_hit = true;
            break;
        }
    }
    std::uint64_t frames = total.messages + total.skipped + total.bad_length;
    std::cout << "throughput pass (no per-message timer)\n";
    print_stats(total);
    std::cout << "  bytes=" << bytes << " parse+book time=" << seconds << " s\n";
    if (frames == 0 || seconds <= 0) {
        std::cout << "  no frames read, no rate to report\n";
    } else {
        std::cout << "  " << static_cast<double>(frames) / seconds / 1e6 << " M messages/s, "
                  << seconds * 1e9 / static_cast<double>(frames) << " ns/message mean (all "
                  << frames << " frames)\n";
    }
    std::cout << "  page faults during parse: minor=" << faults.minor << " major=" << faults.major
              << "\n";
    print_book_errors(*builder);
    return limit_hit || check_tail(keep);
}

// Message types that change the book. The order is the order of the latency table rows.
constexpr std::string_view kTypes = "AFECXDU";

bool changes_book(char t) { return kTypes.find(t) != std::string_view::npos; }

bool latency_pass(const Options& o, double ghz) {
    auto builder = std::make_unique<OrderBookBuilder>();
    ChunkReader reader(o.path, o.chunk);
    Histogram all;
    std::array<Histogram, kTypes.size()> by_type;
    ParseStats total;
    std::uint64_t timed = 0;
    std::size_t keep = 0;
    bool stop = false;
    const PageFaults before = page_faults();
    while (!stop) {
        const auto got = reader.next(keep);
        if (!got) break;
        const std::size_t n = *got;
        const std::uint8_t* data = reader.data();
        std::size_t pos = 0;
        while (n - pos >= 2) {
            std::size_t frame = 2 + fastbook::utils::read_uint16_be(data + pos);
            if (n - pos < frame) break;
            char type = frame > 2 ? static_cast<char>(data[pos + 2]) : '\0';
            ParseStats s;
            if (changes_book(type)) {
                std::uint64_t t0 = tsc_start();
                s = fastbook::itch::parse(data + pos, frame, *builder);
                std::uint64_t t1 = tsc_stop();
                if (timed++ >= o.warmup) {
                    all.record(t1 - t0);
                    by_type[kTypes.find(type)].record(t1 - t0);
                }
            } else {
                s = fastbook::itch::parse(data + pos, frame, *builder);
            }
            add(total, s);
            pos += frame;
            if (o.max_messages &&
                total.messages + total.skipped + total.bad_length >= o.max_messages) {
                stop = true;
                break;
            }
        }
        keep = n - pos;
    }
    const PageFaults after = page_faults();

    auto ns = [&](std::uint64_t ticks) { return static_cast<double>(ticks) / ghz; };
    std::cout << "latency pass (decode + book update per message, TSC)\n";
    print_stats(total);
    std::cout << "  timed=" << all.total() << " warmup dropped=" << std::min(timed, o.warmup)
              << "\n";
    std::cout << "  page faults during pass: minor=" << after.minor - before.minor
              << " major=" << after.major - before.major << "\n";
    std::cout << "  " << std::left << std::setw(4) << "type" << std::right << std::setw(13)
              << "count" << std::setw(10) << "p50 ns" << std::setw(10) << "p99 ns" << std::setw(10)
              << "p99.9 ns" << std::setw(11) << "p99.99 ns" << std::setw(12) << "max ns" << "\n";
    auto row = [&](const char* name, const Histogram& h) {
        if (h.total() == 0) return;
        std::cout << "  " << std::left << std::setw(4) << name << std::right << std::setw(13)
                  << h.total() << std::fixed << std::setprecision(0) << std::setw(10)
                  << ns(h.quantile(0.5)) << std::setw(10) << ns(h.quantile(0.99)) << std::setw(10)
                  << ns(h.quantile(0.999)) << std::setw(11) << ns(h.quantile(0.9999))
                  << std::setw(12) << ns(h.max()) << "\n";
    };
    row("all", all);
    for (std::size_t i = 0; i < kTypes.size(); ++i) {
        char name[2] = {kTypes[i], '\0'};
        row(name, by_type[i]);
    }
    print_book_errors(*builder);
    std::cout << "\nREADME row: | " << o.path << " | p50 " << ns(all.quantile(0.5)) << " ns | p99 "
              << ns(all.quantile(0.99)) << " ns | p99.9 " << ns(all.quantile(0.999)) << " ns | max "
              << ns(all.max()) << " ns |\n";
    return stop || check_tail(keep);
}
}  // namespace

int main(int argc, char** argv) {
    Options o = parse_args(argc, argv);
    utsname u{};
    ::uname(&u);
    double ghz = calibrate_tsc_ghz();
    std::cout << "file: " << o.path << "\n";
    std::cout << "cpu: " << cpu_model().c_str() << ", running on cpu " << ::sched_getcpu() << "\n";
    std::cout << "kernel: " << u.sysname << " " << u.release << "\n";
    std::cout << "compiler: " << __VERSION__ << "\n";
    std::cout << "build: " << FASTBOOK_BUILD_TYPE << ", flags: " << FASTBOOK_CXX_FLAGS << "\n";
    std::cout << "tsc: " << std::fixed << std::setprecision(3) << ghz
              << " GHz, empty timer pair: " << std::setprecision(1)
              << static_cast<double>(timer_overhead_ticks()) / ghz << " ns (not subtracted)\n\n";
    bool ok = true;
    if (o.run_throughput) ok = throughput_pass(o);
    if (o.run_throughput && o.run_latency) std::cout << "\n";
    if (o.run_latency) ok = latency_pass(o, ghz) && ok;
    return ok ? 0 : 1;
}
