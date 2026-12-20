// Readers for progeny's statistics: the zero-copy mmap snapshot, and the
// text files under /proc/progeny for comparison.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
#include "../include/progeny_abi.h"
}

namespace progeny {

inline constexpr std::array<const char*, PG_NTYPES> kTypeNames{"fork", "vfork", "thread", "kthread"};

// Maps /proc/progeny/snapshot read-only. read() copies one consistent
// snapshot using the kernel's sequence counter: if seq is odd the kernel is
// mid-write, and if seq changed during the copy the copy may be torn, so
// both cases retry. No system call is made per read.
class SnapshotReader {
public:
    explicit SnapshotReader(const char* path = "/proc/progeny/snapshot") {
        fd_ = ::open(path, O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) throw std::runtime_error(std::string("open ") + path + " (is progeny loaded?)");
        size_ = (sizeof(pg_snapshot) + 4095) & ~size_t(4095);
        void* p = ::mmap(nullptr, size_, PROT_READ, MAP_SHARED, fd_, 0);
        if (p == MAP_FAILED) { ::close(fd_); throw std::runtime_error("mmap snapshot"); }
        map_ = static_cast<pg_snapshot*>(p);
        if (map_->magic != PG_MAGIC || map_->version != PG_ABI_VERSION)
            throw std::runtime_error("snapshot ABI mismatch: rebuild progeny-top against this module");
    }
    ~SnapshotReader() {
        if (map_) ::munmap(map_, size_);
        if (fd_ >= 0) ::close(fd_);
    }
    SnapshotReader(const SnapshotReader&) = delete;
    SnapshotReader& operator=(const SnapshotReader&) = delete;

    // Returns false only if the kernel kept writing for every attempt.
    bool read(pg_snapshot& out, unsigned* retries = nullptr) const {
        std::atomic_ref<std::uint32_t> seq(const_cast<std::uint32_t&>(map_->seq));
        for (unsigned tries = 0; tries < 10000; ++tries) {
            const std::uint32_t s1 = seq.load(std::memory_order_acquire);
            if (s1 & 1u) continue;                       // write in progress
            std::memcpy(&out, map_, sizeof(out));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (seq.load(std::memory_order_relaxed) == s1) {
                if (retries) *retries = tries;
                return true;
            }
        }
        return false;
    }

private:
    int fd_ = -1;
    size_t size_ = 0;
    pg_snapshot* map_ = nullptr;
};

// Latency percentile from a histogram; returns the upper edge of the bucket
// holding the q-quantile, so it never understates.
inline std::uint64_t percentile_ns(const std::uint64_t (&h)[PG_NB], double q) {
    std::uint64_t n = 0;
    for (auto c : h) n += c;
    if (n == 0) return 0;
    const auto want = std::uint64_t(q * double(n) + 0.999999);
    std::uint64_t acc = 0;
    for (int b = 0; b < PG_NB; ++b) {
        acc += h[b];
        if (acc >= want) return pg_bucket_ns(b + 1 < PG_NB ? b + 1 : b);
    }
    return pg_bucket_ns(PG_NB - 1);
}

// The same information gathered the traditional way: read the text files
// and parse them. Used only to benchmark against the mmap path.
struct TextStats {
    std::vector<pg_snap_entry> procs;
    std::array<std::array<std::uint64_t, 4>, PG_NTYPES> latency{};  // p50 p90 p99 p999
};

inline std::string slurp(const char* path) {
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) throw std::runtime_error(std::string("open ") + path);
    std::string s;
    char buf[16384];
    for (ssize_t n; (n = ::read(fd, buf, sizeof buf)) > 0;) s.append(buf, size_t(n));
    ::close(fd);
    return s;
}

inline TextStats read_text() {
    TextStats t;
    const std::string top = slurp("/proc/progeny/top");
    size_t pos = top.find('\n');
    pos = top.find('\n', pos + 1);  // skip header and column titles
    while (pos != std::string::npos && pos + 1 < top.size()) {
        size_t end = top.find('\n', pos + 1);
        std::string line = top.substr(pos + 1, end - pos - 1);
        pg_snap_entry e{};
        unsigned f, v, th;
        unsigned long long c, er, fl;
        char comm[64];
        if (std::sscanf(line.c_str(), "%d %63s %u %u %u %llu %llu %llu", &e.id, comm, &f, &v, &th,
                        &c, &er, &fl) == 8) {
            e.count = c; e.err = er; e.fail = fl;
            std::snprintf(e.comm, PG_COMM_LEN, "%.15s", comm);
            t.procs.push_back(e);
        }
        pos = end;
    }
    const std::string lat = slurp("/proc/progeny/latency");
    pos = lat.find('\n');
    for (int ty = 0; ty < PG_NTYPES && pos != std::string::npos; ++ty) {
        size_t end = lat.find('\n', pos + 1);
        char name[16];
        unsigned long long n, a, b, c, d;
        if (std::sscanf(lat.c_str() + pos + 1, "%15s %llu %llu %llu %llu %llu", name, &n, &a, &b, &c, &d) == 6)
            t.latency[ty] = {a, b, c, d};
        pos = end;
    }
    return t;
}

}  // namespace progeny
