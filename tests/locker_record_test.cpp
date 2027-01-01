// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "check.hpp"
#include "locker_record.hpp"

#include <sched.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <new>

namespace {

// Both counters go to -N when round N is prepared or checked, and to N when its
// race has started or ended.
struct Gate {
    std::atomic<int> start{0};
    std::atomic<int> done{0};
};

void wait_for(const std::atomic<int>& value, int want)
{
    while (value.load() != want) {
        sched_yield();
    }
}

// Each round, this process publishes that it covers the screen while another
// process changes the record. The other one starts up to 127 microseconds later,
// so that every step of one meets every step of the other. Returns how many of
// the published records were lost.
int lost_records(const std::function<void()>& prepare, const std::function<void()>& other)
{
    constexpr int kRounds = 3000;
    void* shared = mmap(nullptr, sizeof(Gate), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(shared != MAP_FAILED);
    auto* gate = new (shared) Gate;
    const pid_t peer = fork();
    if (peer == 0) {
        for (int round = 1; round <= kRounds; ++round) {
            wait_for(gate->start, 1 - round);
            prepare();
            gate->done = -round;
            wait_for(gate->start, round);
            const auto begin = std::chrono::steady_clock::now() + std::chrono::microseconds(round % 128);
            while (std::chrono::steady_clock::now() < begin) {
            }
            other();
            gate->done = round;
        }
        _exit(latch_failures == 0 ? 0 : 1);
    }
    CHECK(peer > 0);
    int lost = 0;
    for (int round = 1; peer > 0 && round <= kRounds; ++round) {
        wait_for(gate->done, -round);
        gate->start = round;
        CHECK(latch::write_locker_record(getpid(), round));
        wait_for(gate->done, round);
        const auto record = latch::read_locker_record();
        lost += record && record->pid == getpid() && record->covered && record->locked_at == round ? 0 : 1;
        gate->start = -round;
    }
    int status = 0;
    CHECK(reap_child(peer, &status) && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    munmap(shared, sizeof(Gate));
    return lost;
}

} // namespace

int main()
{
    const auto dir = make_temp_dir("latch-record-test");
    setenv("XDG_RUNTIME_DIR", dir.c_str(), 1);
    const auto path = latch::locker_record_path();
    const auto remove = [&path] { std::filesystem::remove(path); };

    // A daemon records the locker it starts while a direct lock covers.
    const int overwritten = lost_records(remove, [] { (void)latch::write_locker_record(getpid(), 1, false); });
    // A locker that failed to start is cleared while a direct lock covers.
    const int removed = lost_records(
        [&remove] {
            remove();
            CHECK(latch::write_locker_record(getpid(), 1, false));
        },
        [] { latch::clear_locker_record(); });
    if (overwritten != 0 || removed != 0) {
        std::cerr << "lost records: " << overwritten << " overwritten, " << removed << " removed\n";
    }
    CHECK(overwritten == 0);
    CHECK(removed == 0);

    // A locker covers the screen before the daemon that started it records the
    // start. That late record must not hide the coverage.
    remove();
    CHECK(latch::write_locker_record(getpid(), 7));
    CHECK(!latch::write_locker_record(getpid(), 0, false));
    auto kept = latch::read_locker_record();
    CHECK(kept && kept->covered && kept->locked_at == 7);
    // A record that does not cover the screen yet can still be written again.
    remove();
    CHECK(latch::write_locker_record(getpid(), 9, false));
    CHECK(latch::write_locker_record(getpid(), 9, false));
    CHECK(latch::write_locker_record(getpid(), 9));

    struct stat info {};
    CHECK(stat((path.string() + ".lock").c_str(), &info) == 0);
    CHECK((info.st_mode & 0777) == 0600);

    std::filesystem::remove_all(dir);
    return latch_failures == 0 ? 0 : 1;
}
