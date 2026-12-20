// progeny-zipf: scale, memory and accuracy test with known ground truth.
//
// Spawns K distinct "forker" processes. Forker i makes f_i clone calls,
// where f follows a Zipf law over ranks (a few heavy creators, a long tail
// of light ones). Forkers run in random order, ncpu at a time. Every forker
// records its own TGID and call count in shared memory, so the true count
// of each process is known exactly. The driver's own spawns are counted too.
//
// After the run it reads the module's table and reports:
//   - top-10 recall: share of the true top 10 that the table still tracks
//   - top-10 precision: share of the table's 10 largest rows that are true top 10
//   - guarantee violations: tracked processes whose true count falls
//     outside [COUNT - ERR, COUNT] (Space-Saving says this is always 0)
//   - heavy hitters missing: processes above N/64 not in the table (always 0)
//   - max relative error among the true top 10
//
// Must run as root (it resets the module). Build:
//   g++ -O2 -std=c++20 -Wall -Wextra progeny_zipf.cpp -o progeny-zipf
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

struct Options {
    int k = 1000;              // distinct forker processes
    long events = 200000;      // target clone calls across all forkers
    double s = 1.1;            // Zipf exponent
    std::string proc = "/proc/forkwatch";   // table to read
    std::string ctl;                         // where "reset" goes (default: proc)
    std::string module = "forkwatch";        // for /sys/module/<name>/coresize
    bool reset = true;
    bool header = false;
    unsigned seed = 42;
};

[[noreturn]] void usage(const char* p) {
    std::fprintf(stderr, "usage: %s [--k N] [--events N] [--s X] [--proc PATH] [--ctl PATH] [--module NAME]\n"
                         "          [--no-reset] [--seed N] [--header]\n", p);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto next = [&]() -> const char* { if (i + 1 >= argc) usage(argv[0]); return argv[++i]; };
        if (a == "--k") o.k = std::atoi(next());
        else if (a == "--events") o.events = std::atol(next());
        else if (a == "--s") o.s = std::atof(next());
        else if (a == "--proc") o.proc = next();
        else if (a == "--ctl") o.ctl = next();
        else if (a == "--module") o.module = next();
        else if (a == "--no-reset") o.reset = false;
        else if (a == "--seed") o.seed = unsigned(std::atoi(next()));
        else if (a == "--header") o.header = true;
        else usage(argv[0]);
    }
    if (o.k < 10 || o.events < o.k) usage(argv[0]);
    if (o.ctl.empty()) o.ctl = o.proc;
    return o;
}

struct Truth { int32_t tgid; int32_t calls; };

struct Row { int tgid; uint64_t count, err, fail; };

// Parse the module table. COMM may contain spaces, so take the TGID from the
// first field and the three numbers from the last three fields.
bool read_table(const std::string& path, uint64_t& total, uint64_t& evicted,
                uint64_t& missed, uint64_t& table_b, std::vector<Row>& rows) {
    std::ifstream in(path);
    if (!in) return false;
    std::string line;
    if (!std::getline(in, line)) return false;
    {
        std::istringstream h(line);
        std::string key; uint64_t val; uint64_t ok = 0, fail = 0;
        while (h >> key >> val) {
            if (key == "total_ok") ok = val;
            else if (key == "total_fail") fail = val;
            else if (key == "evicted") evicted = val;
            else if (key == "missed") missed = val;
            else if (key == "table_bytes") table_b = val;
        }
        total = ok + fail;
    }
    std::getline(in, line);  // column titles
    while (std::getline(in, line)) {
        std::istringstream r(line);
        std::vector<std::string> f;
        for (std::string t; r >> t;) f.push_back(t);
        if (f.size() < 5) continue;
        size_t n = f.size();
        rows.push_back({std::atoi(f[0].c_str()), std::stoull(f[n - 3]),
                        std::stoull(f[n - 2]), std::stoull(f[n - 1])});
    }
    return true;
}

std::uint64_t file_u64(const char* path) {
    std::ifstream in(path);
    std::uint64_t v = 0;
    in >> v;
    return v;
}

}  // namespace

int main(int argc, char** argv) {
    const Options o = parse(argc, argv);
    const int ncpu = int(std::thread::hardware_concurrency());

    // Zipf call counts by rank, scaled to the target total, at least 1 each.
    double h = 0;
    for (int r = 1; r <= o.k; ++r) h += std::pow(double(r), -o.s);
    std::vector<int> calls(o.k);
    for (int r = 1; r <= o.k; ++r)
        calls[r - 1] = std::max(1, int(std::llround(double(o.events) * std::pow(double(r), -o.s) / h)));
    std::mt19937 rng(o.seed);
    std::shuffle(calls.begin(), calls.end(), rng);

    auto* truth = static_cast<Truth*>(mmap(nullptr, sizeof(Truth) * o.k, PROT_READ | PROT_WRITE,
                                           MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    if (truth == MAP_FAILED) { std::perror("mmap"); return 1; }

    if (o.reset) {
        std::ofstream ctl(o.ctl);
        ctl << "reset\n";
        ctl.flush();
        if (!ctl) { std::fprintf(stderr, "cannot reset %s (root? module loaded?)\n", o.ctl.c_str()); return 1; }
    }

    const auto t0 = std::chrono::steady_clock::now();
    int running = 0;
    long driver_calls = 0;
    for (int i = 0; i < o.k; ++i) {
        if (running == ncpu) { wait(nullptr); --running; }
        pid_t pid = fork();
        ++driver_calls;
        if (pid < 0) { std::perror("fork forker"); return 1; }
        if (pid == 0) {
            int made = 0;
            for (int c = 0; c < calls[i]; ++c) {
                pid_t ch = fork();
                ++made;
                if (ch == 0) _exit(0);
                if (ch > 0) waitpid(ch, nullptr, 0);
            }
            truth[i] = {int32_t(getpid()), int32_t(made)};
            _exit(0);
        }
        ++running;
    }
    while (running > 0) { wait(nullptr); --running; }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    // Ground truth map: every forker plus the driver itself.
    std::unordered_map<int, long> real;
    long ours = driver_calls;
    for (int i = 0; i < o.k; ++i) { real[truth[i].tgid] = truth[i].calls; ours += truth[i].calls; }
    real[getpid()] = driver_calls;

    uint64_t n = 0, evicted = 0, missed = 0, table_b = 64 * 56;  // v1: NSLOTS * sizeof(fw_entry)
    std::vector<Row> rows;
    if (!read_table(o.proc, n, evicted, missed, table_b, rows)) {
        std::fprintf(stderr, "cannot read %s\n", o.proc.c_str());
        return 1;
    }

    // True top 10 among our processes.
    std::vector<std::pair<long, int>> by_true;
    for (auto& [tg, c] : real) by_true.push_back({c, tg});
    std::sort(by_true.rbegin(), by_true.rend());
    std::unordered_set<int> top10;
    for (int i = 0; i < 10 && i < int(by_true.size()); ++i) top10.insert(by_true[i].second);

    std::unordered_map<int, Row> tracked;
    for (auto& r : rows) tracked[r.tgid] = r;

    int recall_hits = 0;
    double max_rel_err = 0;
    for (int tg : top10) {
        auto it = tracked.find(tg);
        if (it == tracked.end()) continue;
        ++recall_hits;
        double t = double(real[tg]);
        max_rel_err = std::max(max_rel_err, (double(it->second.count) - t) / t);
    }

    std::vector<Row> sorted = rows;
    std::sort(sorted.begin(), sorted.end(), [](const Row& a, const Row& b) { return a.count > b.count; });
    int precision_hits = 0;
    for (int i = 0; i < 10 && i < int(sorted.size()); ++i) precision_hits += top10.count(sorted[i].tgid);

    int violations = 0, heavy = 0, heavy_missing = 0;
    const double bound = double(n) / 64.0;
    for (auto& [tg, c] : real) {
        auto it = tracked.find(tg);
        if (it != tracked.end()) {
            const Row& r = it->second;
            if (uint64_t(c) > r.count || r.count - r.err > uint64_t(c)) ++violations;
        }
        if (double(c) > bound) { ++heavy; if (it == tracked.end()) ++heavy_missing; }
    }

    const uint64_t coresize = file_u64(("/sys/module/" + o.module + "/coresize").c_str());
    const size_t table_bytes = size_t(table_b);
    const size_t exact_bytes = size_t(o.k + 1) * 56;  // one v1-sized entry per distinct process

    if (o.header)
        std::printf("k,zipf_s,events_ours,events_module,secs,events_per_sec,rows,evicted,missed,"
                    "top10_recall,top10_precision,max_rel_err_top10,guarantee_violations,"
                    "heavy_hitters,heavy_missing,module_coresize_b,table_b,exact_table_b\n");
    std::printf("%d,%.2f,%ld,%llu,%.2f,%.0f,%zu,%llu,%llu,%.2f,%.2f,%.4f,%d,%d,%d,%llu,%zu,%zu\n",
                o.k, o.s, ours, (unsigned long long)n, secs, double(ours) / secs, rows.size(),
                (unsigned long long)evicted, (unsigned long long)missed,
                recall_hits / 10.0, precision_hits / 10.0, max_rel_err, violations, heavy, heavy_missing,
                (unsigned long long)coresize, table_bytes, exact_bytes);
    return violations == 0 && heavy_missing == 0 ? 0 : 3;
}
