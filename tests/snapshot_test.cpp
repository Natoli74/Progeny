// snapshot_test: safety checks on the mmap interface.
//   ro       mapping read-only works and the ABI header is valid
//   rw       a writable mapping is refused: with a read-only fd the kernel
//            refuses it (EACCES); with a read-write fd (root can open one)
//            the request reaches progeny's own check, which refuses it (EPERM)
//   big      a mapping larger than the snapshot is refused (EINVAL)
//   hold F   map, then wait until file F exists (the test unloads the
//            module meanwhile), then read the page again: the pages must
//            still be valid after rmmod, with no crash
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
extern "C" {
#include "../include/progeny_abi.h"
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::string_view t = argv[1];
    int fd = open("/proc/progeny/snapshot", O_RDONLY);
    if (fd < 0) { std::perror("open"); return 1; }
    const size_t sz = (sizeof(pg_snapshot) + 4095) & ~size_t(4095);
    if (t == "ro" || t == "hold") {
        auto* s = static_cast<const pg_snapshot*>(mmap(nullptr, sz, PROT_READ, MAP_SHARED, fd, 0));
        if (s == MAP_FAILED) { std::perror("mmap ro"); return 1; }
        if (s->magic != PG_MAGIC || s->version != PG_ABI_VERSION) { std::puts("FAIL bad header"); return 1; }
        if (t == "ro") { std::printf("PASS ro magic ok, seq %u, %zu bytes\n", s->seq, sz); return 0; }
        close(fd);
        struct stat st;
        while (stat(argv[2], &st) != 0) usleep(100000);
        std::printf("%s after rmmod: magic %s\n", s->magic == PG_MAGIC ? "PASS" : "FAIL",
                    s->magic == PG_MAGIC ? "still valid" : "corrupted");
        return s->magic == PG_MAGIC ? 0 : 1;
    }
    if (t == "rw") {
        void* p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        const int e1 = p == MAP_FAILED ? errno : 0;
        int rw = open("/proc/progeny/snapshot", O_RDWR);
        int e2 = -1;
        if (rw >= 0) {
            void* q = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_SHARED, rw, 0);
            e2 = q == MAP_FAILED ? errno : 0;
            if (q != MAP_FAILED) munmap(q, sz);
        }
        const bool ok = e1 == EACCES && (rw < 0 || e2 == EPERM);
        std::printf("%s rw mapping: ro fd -> %s, rw fd -> %s\n", ok ? "PASS" : "FAIL",
                    e1 ? std::strerror(e1) : "ALLOWED",
                    rw < 0 ? "cannot open rw (not root)" : e2 ? std::strerror(e2) : "ALLOWED");
        return ok ? 0 : 1;
    }
    if (t == "big") {
        void* p = mmap(nullptr, sz + 4096, PROT_READ, MAP_SHARED, fd, 0);
        bool ok = p == MAP_FAILED && errno == EINVAL;
        std::printf("%s oversize mapping %s\n", ok ? "PASS" : "FAIL", ok ? "refused with EINVAL" : "was allowed");
        return ok ? 0 : 1;
    }
    return 2;
}
