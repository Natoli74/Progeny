// progeny-bench: measures process and thread creation cost.
//
// Each worker is a separate process pinned to its own CPU, so workers never
// share an mm_struct and never contend on one process's mmap lock. Every
// worker records the latency of each creation call into a shared buffer;
// the parent merges them and prints one CSV row.
//
// Modes
//   fork    fork(), child _exit(0), parent waitpid()   latency = fork() call
//   vfork   vfork(), child _exit(0)                     latency = vfork() call
//   thread  std::thread with an empty body, then join   latency = constructor
//
// Build: g++ -O2 -std=c++20 -pthread progeny_bench.cpp -o progeny-bench
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <sched.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

enum class Mode { Fork, VFork, Thread };

struct Options {
    Mode mode = Mode::Fork;
    int workers = 1;
    int iters = 20000;
    int warmup = 1000;
    std::string label = "none";
    bool header = false;
};

[[noreturn]] void usage(const char* prog) {
    std::fprintf(stderr,
        "usage: %s --mode fork|vfork|thread [--workers N] [--iters N]\n"
        "          [--warmup N] [--label NAME] [--header]\n", prog);
    std::exit(2);
}

Options parse(int argc, char** argv) {
    Options o;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) usage(argv[0]);
            return argv[++i];
        };
        if (a == "--mode") {
            std::string_view m = next();
            if (m == "fork") o.mode = Mode::Fork;
            else if (m == "vfork") o.mode = Mode::VFork;
            else if (m == "thread") o.mode = Mode::Thread;
            else usage(argv[0]);
        } else if (a == "--workers") o.workers = std::atoi(next());
        else if (a == "--iters") o.iters = std::atoi(next());
        else if (a == "--warmup") o.warmup = std::atoi(next());
        else if (a == "--label") o.label = next();
        else if (a == "--header") o.header = true;
        else usage(argv[0]);
    }
    if (o.workers < 1 || o.iters < 1 || o.warmup < 0) usage(argv[0]);
    return o;
}

inline std::uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return std::uint64_t(ts.tv_sec) * 1'000'000'000ull + ts.tv_nsec;
}

void pin_to_cpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);  // best effort
}

// vfork gets its own frame: the child borrows the parent's stack until
// _exit, so the timing variable must be volatile and nothing else may live
// here. Latency includes the child's _exit, since the parent stays
// suspended until then.
__attribute__((noinline)) std::uint64_t vfork_once() {
    volatile std::uint64_t t0 = now_ns();
    pid_t pid = vfork();
    if (pid == 0) _exit(0);
    std::uint64_t t1 = now_ns();
    if (pid < 0) { std::perror("vfork"); _exit(1); }
    waitpid(pid, nullptr, 0);
    return t1 - t0;
}

// One creation; returns the latency of the creation call in ns.
std::uint64_t create_once(Mode mode) {
    std::uint64_t t0 = 0, t1 = 0;
    switch (mode) {
    case Mode::Fork: {
        t0 = now_ns();
        pid_t pid = fork();
        t1 = now_ns();
        if (pid == 0) _exit(0);
        if (pid < 0) { std::perror("fork"); _exit(1); }
        waitpid(pid, nullptr, 0);
        break;
    }
    case Mode::VFork:
        return vfork_once();
    case Mode::Thread: {
        t0 = now_ns();
        std::thread th([] {});
        t1 = now_ns();
        th.join();
        break;
    }
    }
    return t1 - t0;
}

const char* mode_name(Mode m) {
    switch (m) {
    case Mode::Fork: return "fork";
    case Mode::VFork: return "vfork";
    case Mode::Thread: return "thread";
    }
    return "?";
}

}  // namespace

int main(int argc, char** argv) {
    const Options o = parse(argc, argv);
    const int ncpu = int(std::thread::hardware_concurrency());
    const std::size_t total = std::size_t(o.workers) * o.iters;

    // Shared result buffer plus a start flag, mapped before the workers exist.
    const std::size_t bytes = total * sizeof(std::uint64_t) + 64;
    void* mem = mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) { std::perror("mmap"); return 1; }
    auto* go = static_cast<int*>(mem);          // start flag
    auto* ready = static_cast<int*>(mem) + 1;   // workers done with warmup
    auto* samples = reinterpret_cast<std::uint64_t*>(static_cast<char*>(mem) + 64);
    *go = 0;
    *ready = 0;

    std::vector<pid_t> kids;
    for (int w = 0; w < o.workers; ++w) {
        pid_t pid = fork();
        if (pid < 0) { std::perror("fork worker"); return 1; }
        if (pid == 0) {
            pin_to_cpu(w % ncpu);
            for (int i = 0; i < o.warmup; ++i) create_once(o.mode);
            __atomic_add_fetch(ready, 1, __ATOMIC_RELEASE);
            while (!__atomic_load_n(go, __ATOMIC_ACQUIRE)) { /* start together */ }
            std::uint64_t* out = samples + std::size_t(w) * o.iters;
            for (int i = 0; i < o.iters; ++i) out[i] = create_once(o.mode);
            _exit(0);
        }
        kids.push_back(pid);
    }

    // Wait until every worker has warmed up, then release them together.
    while (__atomic_load_n(ready, __ATOMIC_ACQUIRE) < o.workers) usleep(1000);
    const std::uint64_t start = now_ns();
    __atomic_store_n(go, 1, __ATOMIC_RELEASE);
    for (pid_t k : kids) {
        int st = 0;
        waitpid(k, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            std::fprintf(stderr, "worker %d failed\n", k);
            return 1;
        }
    }
    const double wall_s = double(now_ns() - start) / 1e9;

    std::vector<std::uint64_t> v(samples, samples + total);
    auto pct = [&](double p) {
        std::size_t idx = std::min(total - 1, std::size_t(p * double(total)));
        std::nth_element(v.begin(), v.begin() + idx, v.end());
        return v[idx];
    };
    const double mean = double(std::accumulate(v.begin(), v.end(), 0ull)) / double(total);
    const std::uint64_t p50 = pct(0.50), p90 = pct(0.90), p99 = pct(0.99), p999 = pct(0.999);
    const std::uint64_t mx = *std::max_element(v.begin(), v.end());

    if (o.header)
        std::printf("label,mode,workers,iters,ops_per_sec,mean_ns,p50_ns,p90_ns,p99_ns,p999_ns,max_ns\n");
    std::printf("%s,%s,%d,%d,%.0f,%.0f,%llu,%llu,%llu,%llu,%llu\n",
                o.label.c_str(), mode_name(o.mode), o.workers, o.iters,
                double(total) / wall_s, mean,
                (unsigned long long)p50, (unsigned long long)p90,
                (unsigned long long)p99, (unsigned long long)p999,
                (unsigned long long)mx);
    munmap(mem, bytes);
    return 0;
}
