// thread_attrib: checks per-thread attribution.
// The main thread starts T worker threads; worker i then creates i+1 short
// threads of its own. Expected in /proc/progeny/threads: each worker PID with
// THREAD = i+1, and the main thread with THREAD = T. Prints the expected
// table for comparison. Build: g++ -O2 -std=c++20 -pthread thread_attrib.cpp
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char** argv) {
    int t = argc > 1 ? std::atoi(argv[1]) : 4;
    std::vector<long> tids(t);
    std::vector<std::thread> ws;
    for (int i = 0; i < t; ++i)
        ws.emplace_back([&, i] {
            tids[i] = syscall(SYS_gettid);
            for (int j = 0; j <= i; ++j) std::thread([] {}).join();
        });
    for (auto& w : ws) w.join();
    std::printf("expect tgid %d: main pid %d THREAD=%d\n", getpid(), getpid(), t);
    for (int i = 0; i < t; ++i) std::printf("expect pid %ld THREAD=%d\n", tids[i], i + 1);
    return 0;
}
