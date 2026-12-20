// progeny-top: live view, exporters, alerts and a read-path benchmark for
// the progeny kernel module, built on the zero-copy mmap snapshot.
//
//   progeny-top                    live view, refreshed every second
//   progeny-top --once             one plain-text report
//   progeny-top --json             one JSON object
//   progeny-top --prom             Prometheus text exposition
//   progeny-top --alert-rate N     live view plus an alert whenever a process
//                                  creates more than N processes/threads per
//                                  second (runaway forks, thread churn)
//   progeny-top --bench N          time N snapshot reads via mmap and via
//                                  /proc text files, and compare
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "snapshot.hpp"

using namespace progeny;
using Clock = std::chrono::steady_clock;

namespace {

struct Options {
    enum class Out { Live, Once, Json, Prom, Bench } out = Out::Live;
    double alert_rate = 0;
    int bench_n = 10000;
    int interval_ms = 1000;
    int top_n = 10;
};

[[noreturn]] void usage() {
    std::fputs("usage: progeny-top [--once|--json|--prom|--bench N] [--alert-rate N]\n"
               "                   [--interval MS] [--top N]\n", stderr);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto next = [&] { if (i + 1 >= argc) usage(); return std::string_view(argv[++i]); };
        if (a == "--once") o.out = Options::Out::Once;
        else if (a == "--json") o.out = Options::Out::Json;
        else if (a == "--prom") o.out = Options::Out::Prom;
        else if (a == "--bench") { o.out = Options::Out::Bench; o.bench_n = std::atoi(next().data()); }
        else if (a == "--alert-rate") o.alert_rate = std::atof(next().data());
        else if (a == "--interval") o.interval_ms = std::atoi(next().data());
        else if (a == "--top") o.top_n = std::atoi(next().data());
        else usage();
    }
    return o;
}

std::string comm_of(const pg_snap_entry& e) { return std::string(e.comm, strnlen(e.comm, PG_COMM_LEN)); }

std::string report(const pg_snapshot& s, const pg_snapshot* prev, int top_n) {
    std::string r;
    const double dt = prev ? double(s.gen_ns - prev->gen_ns) / 1e9 : 0;
    r += std::format("progeny  mode={} ({})  cpus={}  missed={}  evicted={}  probe={} ns/event  snapshot build={} us\n\n",
                     s.mode, s.mode ? "per-CPU" : "global", s.ncpu, s.missed, s.evicted,
                     s.handler_calls ? s.handler_ns / s.handler_calls : 0, s.snap_cost_ns / 1000);
    r += std::format("{:<8} {:>12} {:>8} {:>10} {:>9} {:>9} {:>9}\n", "TYPE", "TOTAL", "FAIL", "RATE/s",
                     "P50 us", "P99 us", "P99.9 us");
    for (int t = 0; t < PG_NTYPES; ++t) {
        const double rate = (prev && dt > 0) ? double(s.ok[t] + s.fail[t] - prev->ok[t] - prev->fail[t]) / dt : 0;
        r += std::format("{:<8} {:>12} {:>8} {:>10.0f} {:>9.2f} {:>9.2f} {:>9.2f}\n", kTypeNames[t],
                         s.ok[t] + s.fail[t], s.fail[t], rate, percentile_ns(s.hist[t], 0.50) / 1e3,
                         percentile_ns(s.hist[t], 0.99) / 1e3, percentile_ns(s.hist[t], 0.999) / 1e3);
    }
    auto table = [&](const char* title, const pg_snap_entry* e, unsigned n, bool threads) {
        r += std::format("\n{}\n{:<8} {:<8} {:<16} {:>8} {:>8} {:>8} {:>10} {:>8}\n", title,
                         threads ? "PID" : "TGID", threads ? "TGID" : "", "COMM", "FORK", "VFORK",
                         "THREAD", "COUNT", "ERR");
        for (unsigned i = 0; i < n && int(i) < top_n; ++i)
            r += std::format("{:<8} {:<8} {:<16} {:>8} {:>8} {:>8} {:>10} {:>8}\n", e[i].id,
                             threads ? std::to_string(e[i].tgid) : "", comm_of(e[i]), e[i].by_type[0],
                             e[i].by_type[1], e[i].by_type[2], e[i].count, e[i].err);
    };
    table("top processes", s.procs, s.nprocs, false);
    table("top threads (who inside a process creates)", s.threads, s.nthreads, true);
    return r;
}

std::string json(const pg_snapshot& s) {
    std::string j = std::format("{{\"mode\":{},\"cpus\":{},\"missed\":{},\"evicted\":{},\"probe_ns\":{},\"types\":{{",
                                s.mode, s.ncpu, s.missed, s.evicted,
                                s.handler_calls ? s.handler_ns / s.handler_calls : 0);
    for (int t = 0; t < PG_NTYPES; ++t)
        j += std::format("{}\"{}\":{{\"ok\":{},\"fail\":{},\"p50_ns\":{},\"p99_ns\":{},\"p999_ns\":{}}}",
                         t ? "," : "", kTypeNames[t], s.ok[t], s.fail[t], percentile_ns(s.hist[t], .5),
                         percentile_ns(s.hist[t], .99), percentile_ns(s.hist[t], .999));
    j += "},\"top\":[";
    for (unsigned i = 0; i < s.nprocs; ++i)
        j += std::format("{}{{\"tgid\":{},\"comm\":\"{}\",\"count\":{},\"err\":{},\"fork\":{},\"vfork\":{},\"thread\":{}}}",
                         i ? "," : "", s.procs[i].id, comm_of(s.procs[i]), s.procs[i].count, s.procs[i].err,
                         s.procs[i].by_type[0], s.procs[i].by_type[1], s.procs[i].by_type[2]);
    return j + "]}\n";
}

std::string prom(const pg_snapshot& s) {
    std::string p = "# HELP progeny_creations_total kernel_clone() calls by type and result\n"
                    "# TYPE progeny_creations_total counter\n";
    for (int t = 0; t < PG_NTYPES; ++t) {
        p += std::format("progeny_creations_total{{type=\"{}\",result=\"ok\"}} {}\n", kTypeNames[t], s.ok[t]);
        p += std::format("progeny_creations_total{{type=\"{}\",result=\"fail\"}} {}\n", kTypeNames[t], s.fail[t]);
    }
    p += "# HELP progeny_latency_seconds kernel_clone() latency quantiles\n# TYPE progeny_latency_seconds gauge\n";
    for (int t = 0; t < PG_NTYPES; ++t)
        for (double q : {0.5, 0.99, 0.999})
            p += std::format("progeny_latency_seconds{{type=\"{}\",quantile=\"{}\"}} {:.9f}\n", kTypeNames[t], q,
                             percentile_ns(s.hist[t], q) / 1e9);
    p += std::format("# TYPE progeny_missed_total counter\nprogeny_missed_total {}\n", s.missed);
    p += std::format("# TYPE progeny_probe_ns gauge\nprogeny_probe_ns {}\n",
                     s.handler_calls ? s.handler_ns / s.handler_calls : 0);
    return p;
}

// Per-process creation rate between two snapshots. Only rows held by the
// same key with an unchanged ERR are compared: a row that was just
// reassigned inherits a count and would look like a burst.
std::vector<std::string> alerts(const pg_snapshot& s, const pg_snapshot& prev, double limit) {
    std::unordered_map<int, const pg_snap_entry*> before;
    for (unsigned i = 0; i < prev.nprocs; ++i) before[prev.procs[i].id] = &prev.procs[i];
    const double dt = double(s.gen_ns - prev.gen_ns) / 1e9;
    std::vector<std::string> out;
    if (dt <= 0) return out;
    for (unsigned i = 0; i < s.nprocs; ++i) {
        auto it = before.find(s.procs[i].id);
        if (it == before.end() || it->second->err != s.procs[i].err) continue;
        const double rate = double(s.procs[i].count - it->second->count) / dt;
        if (rate > limit) {
            const auto dthr = s.procs[i].by_type[2] - it->second->by_type[2];
            const auto dall = s.procs[i].count - it->second->count;
            out.push_back(std::format("ALERT tgid {} ({}) creating {:.0f}/s, {:.0f}% threads{}",
                                      s.procs[i].id, comm_of(s.procs[i]), rate, 100.0 * double(dthr) / double(dall),
                                      dthr * 2 > dall ? " (thread churn: consider a pool)" : ""));
        }
    }
    return out;
}

void bench(int n) {
    SnapshotReader rd;
    auto snap = std::make_unique<pg_snapshot>();
    std::vector<double> mm(n), tx(n);
    unsigned retries_total = 0, r = 0;
    for (int i = 0; i < n; ++i) {
        auto t0 = Clock::now();
        rd.read(*snap, &r);
        mm[i] = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
        retries_total += r;
    }
    for (int i = 0; i < n; ++i) {
        auto t0 = Clock::now();
        auto t = read_text();
        tx[i] = std::chrono::duration<double, std::nano>(Clock::now() - t0).count();
        if (t.procs.empty() && i == 0) std::fputs("warning: no rows in /proc/progeny/top\n", stderr);
    }
    auto pct = [](std::vector<double> v, double q) {
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, size_t(q * double(v.size())))];
    };
    std::printf("path,reads,p50_ns,p99_ns,bytes_per_read\n");
    std::printf("mmap,%d,%.0f,%.0f,%zu\n", n, pct(mm, .5), pct(mm, .99), sizeof(pg_snapshot));
    std::printf("procfs,%d,%.0f,%.0f,text\n", n, pct(tx, .5), pct(tx, .99));
    std::printf("speedup_p50,%.1fx  seqlock_retries,%u\n", pct(tx, .5) / pct(mm, .5), retries_total);
}

}  // namespace

int main(int argc, char** argv) try {
    const Options o = parse(argc, argv);
    if (o.out == Options::Out::Bench) { bench(o.bench_n); return 0; }

    SnapshotReader rd;
    auto cur = std::make_unique<pg_snapshot>(), prev = std::make_unique<pg_snapshot>();
    if (!rd.read(*cur)) throw std::runtime_error("could not get a consistent snapshot");

    switch (o.out) {
    case Options::Out::Once: std::fputs(report(*cur, nullptr, o.top_n).c_str(), stdout); return 0;
    case Options::Out::Json: std::fputs(json(*cur).c_str(), stdout); return 0;
    case Options::Out::Prom: std::fputs(prom(*cur).c_str(), stdout); return 0;
    default: break;
    }
    for (;;) {
        std::swap(cur, prev);
        std::this_thread::sleep_for(std::chrono::milliseconds(o.interval_ms));
        if (!rd.read(*cur)) continue;
        std::string screen = "\x1b[H\x1b[2J" + report(*cur, prev.get(), o.top_n);
        if (o.alert_rate > 0)
            for (auto& a : alerts(*cur, *prev, o.alert_rate)) screen += "\n" + a + "\n";
        std::fputs(screen.c_str(), stdout);
        std::fflush(stdout);
    }
} catch (const std::exception& e) {
    std::fprintf(stderr, "progeny-top: %s\n", e.what());
    return 1;
}
