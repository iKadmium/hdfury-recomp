// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A sampling profiler for Linux hosts (the runtime's PS3_SAMPLE is Windows
 * only, and the ARM devices have no perf). HDFURY_LSAMPLE=<file> turns it on.
 *
 * Two kinds of sample, both written as text to <file>:
 *
 *   C <tid> <weight> <pc> <frames...>   on-CPU: each thread has a timer on its own CPU
 *       clock (HDFURY_LSAMPLE_HZ, default 1000 per CPU-second), so the signal
 *       only ever arrives while the thread is running -- no blocking call is
 *       interrupted. The handler takes the PC and the callers from the frame
 *       pointer chain. The kernel checks these timers on its tick, so
 *       several expiries can arrive as one signal: <weight> counts them.
 *   W <tid> <syscall> <pc> <frames...>   off-CPU: 100 times a second the
 *       sampler thread reads every sleeping thread's syscall, stack pointer
 *       and PC from /proc and scans the stack for return addresses into the
 *       executable (a heuristic: stale values can show up).
 *
 * Addresses are offsets from the executable's load base (symbolize the
 * unstripped binary with llvm-symbolizer); 0 means outside the executable.
 * "# T <tid> <name>" lines name the threads, "# t <ms>" lines mark time,
 * "# w" lines mark each round of wait samples.
 * tools/arm64/lsample.py summarizes a file.
 */
#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>
#include <set>

namespace {

constexpr int kFrames = 6;
struct Sample { uint32_t tid; uint32_t weight; uintptr_t pc; uintptr_t fr[kFrames]; };
constexpr uint32_t kRing = 1u << 16;
Sample g_ring[kRing];
std::atomic<uint32_t> g_head{0};   /* next slot a handler claims */
std::atomic<uint32_t> g_done[kRing];   /* slot's sequence number + 1 once written */
uint32_t g_tail = 0;   /* the drain's position (sampler thread only) */

uintptr_t g_base, g_text_lo, g_text_hi;
uintptr_t g_stack_scan_words = 512;

inline bool in_text(uintptr_t a) { return a >= g_text_lo && a < g_text_hi; }
inline uintptr_t rel(uintptr_t a) { return in_text(a) ? a - g_base : 0; }

int find_exe(struct dl_phdr_info* info, size_t, void*)
{
    /* The first object is the executable. */
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr)& p = info->dlpi_phdr[i];
        if (p.p_type == PT_LOAD && (p.p_flags & PF_X)) {
            g_base = info->dlpi_addr;
            g_text_lo = info->dlpi_addr + p.p_vaddr;
            g_text_hi = g_text_lo + p.p_memsz;
            return 1;
        }
    }
    return 0;
}

/* Return addresses into the executable, from the stack upward of sp. */
int scan_stack(uintptr_t sp, uintptr_t* out, int n, int have)
{
    const uintptr_t* p = (const uintptr_t*)(sp & ~(uintptr_t)7);
    for (uintptr_t i = 0; i < g_stack_scan_words && have < n; i++)
        if (in_text(p[i])) out[have++] = p[i];
    return have;
}

void on_prof(int, siginfo_t* si, void* uc_)
{
    const int saved = errno;
    ucontext_t* uc = (ucontext_t*)uc_;
#if defined(__aarch64__)
    const uintptr_t pc = uc->uc_mcontext.pc, sp = uc->uc_mcontext.sp;
    uintptr_t fp = uc->uc_mcontext.regs[29];
    const uintptr_t lr = uc->uc_mcontext.regs[30];
#elif defined(__x86_64__)
    const uintptr_t pc = uc->uc_mcontext.gregs[REG_RIP], sp = uc->uc_mcontext.gregs[REG_RSP];
    uintptr_t fp = uc->uc_mcontext.gregs[REG_RBP];
    const uintptr_t lr = 0;
#endif
    const uint32_t seq = g_head.fetch_add(1, std::memory_order_relaxed);
    Sample& s = g_ring[seq & (kRing - 1)];
    s.tid = (uint32_t)syscall(SYS_gettid);
    s.pc = pc;
    s.weight = 1u + (uint32_t)(si->si_overrun > 0 ? si->si_overrun : 0);   /* expiries merged into this signal */
    int n = 0;
    if (lr && in_text(lr)) s.fr[n++] = lr;
    /* Frame records: [fp] = caller's fp, [fp + 8] = return address. Only
     * trusted while they stay on this stack and move upward. */
    for (int k = 0; k < 16 && n < kFrames && fp > sp && fp - sp < (8u << 20) && !(fp & 7); k++) {
        const uintptr_t next = ((const uintptr_t*)fp)[0], ret = ((const uintptr_t*)fp)[1];
        if (in_text(ret) && (n == 0 || s.fr[n - 1] != ret)) s.fr[n++] = ret;
        if (next <= fp) break;
        fp = next;
    }
    if (n < 2) n = scan_stack(sp, s.fr, 2, n);
    for (int k = n; k < kFrames; k++) s.fr[k] = 0;
    g_done[seq & (kRing - 1)].store(seq + 1, std::memory_order_release);
    errno = saved;
}

uint64_t now_ms()
{
    timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

bool read_file(const char* path, char* buf, size_t cap)
{
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    const ssize_t r = read(fd, buf, cap - 1);
    close(fd);
    if (r <= 0) return false;
    buf[r] = 0;
    return true;
}

void* sampler(void*)
{
    pthread_setname_np(pthread_self(), "lsample");
    FILE* out = fopen(getenv("HDFURY_LSAMPLE"), "w");
    if (!out) { fprintf(stderr, "[lsample] cannot open %s\n", getenv("HDFURY_LSAMPLE")); return nullptr; }
    const char* hz_s = getenv("HDFURY_LSAMPLE_HZ");
    const long hz = hz_s ? atol(hz_s) : 1000;
    const long period_ns = hz > 0 ? 1000000000L / hz : 1000000L;
    const pid_t pid = getpid(), self = (pid_t)syscall(SYS_gettid);
    std::set<pid_t> armed;
    uint64_t last_scan = 0, last_mark = 0;
    fprintf(stderr, "[lsample] sampling to %s, %ld per CPU-second, waits at 100/s\n", getenv("HDFURY_LSAMPLE"), hz);
    char path[96], buf[512];
    for (;;) {
        const uint64_t t = now_ms();
        if (t - last_scan >= 200) {   /* arm new threads */
            last_scan = t;
            if (DIR* d = opendir("/proc/self/task")) {
                while (dirent* e = readdir(d)) {
                    const pid_t tid = (pid_t)atoi(e->d_name);
                    if (tid <= 0 || tid == self || armed.count(tid)) continue;
                    armed.insert(tid);
                    /* The thread's own CPU clock (MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED)). */
                    const clockid_t clk = (clockid_t)((~(unsigned)tid << 3) | 6);
                    sigevent ev; memset(&ev, 0, sizeof ev);
                    ev.sigev_notify = SIGEV_THREAD_ID;
                    ev.sigev_signo = SIGPROF;
                    ev._sigev_un._tid = tid;
                    timer_t tm;
                    if (timer_create(clk, &ev, &tm) == 0) {
                        itimerspec its; its.it_interval.tv_sec = 0; its.it_interval.tv_nsec = period_ns; its.it_value = its.it_interval;
                        timer_settime(tm, 0, &its, nullptr);
                    }
                    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
                    if (read_file(path, buf, sizeof buf)) { buf[strcspn(buf, "\n")] = 0; fprintf(out, "# T %d %s\n", tid, buf); }
                }
                closedir(d);
            }
        }
        /* Waits: every armed thread that is asleep. */
        fputs("# w\n", out);   /* one round */
        for (pid_t tid : armed) {
            snprintf(path, sizeof path, "/proc/%d/task/%d/stat", pid, tid);
            if (!read_file(path, buf, sizeof buf)) continue;
            const char* rp = strrchr(buf, ')');
            if (!rp || (rp[2] != 'S' && rp[2] != 'D')) continue;
            snprintf(path, sizeof path, "/proc/%d/task/%d/syscall", pid, tid);
            if (!read_file(path, buf, sizeof buf)) continue;
            /* "nr a0 .. a5 sp pc" (hex), or "running" */
            long nr = -1; unsigned long a[6], sp = 0, pc = 0;
            if (sscanf(buf, "%ld %lx %lx %lx %lx %lx %lx %lx %lx", &nr, &a[0], &a[1], &a[2], &a[3], &a[4], &a[5], &sp, &pc) != 9) continue;
            uintptr_t fr[kFrames] = {};
            int n = 0;
            {   /* Another thread's stack: read through process_vm_readv, which fails
                 * cleanly if the thread has exited and its stack is gone. */
                static uintptr_t words[512];
                iovec local{ words, sizeof words }, remote{ (void*)(sp & ~(unsigned long)7), sizeof words };
                const ssize_t got = process_vm_readv(pid, &local, 1, &remote, 1, 0);
                for (ssize_t i = 0; i < got / (ssize_t)sizeof(uintptr_t) && n < kFrames; i++)
                    if (in_text(words[i])) fr[n++] = words[i];
            }
            fprintf(out, "W %d %ld %lx", tid, nr, (unsigned long)rel(pc));
            for (int k = 0; k < n; k++) fprintf(out, " %lx", (unsigned long)rel(fr[k]));
            fputc('\n', out);
        }
        /* Drain the on-CPU ring. */
        for (;;) {
            const uint32_t i = g_tail & (kRing - 1);
            if (g_done[i].load(std::memory_order_acquire) != g_tail + 1) break;
            const Sample& s = g_ring[i];
            fprintf(out, "C %u %u %lx", s.tid, s.weight, (unsigned long)rel(s.pc));
            for (int k = 0; k < kFrames && s.fr[k]; k++) fprintf(out, " %lx", (unsigned long)rel(s.fr[k]));
            fputc('\n', out);
            /* Outside the executable: the absolute PC as well, for the "# M"
             * module map. */
            if (!in_text(s.pc)) fprintf(out, "X %u %u %lx\n", s.tid, s.weight, (unsigned long)s.pc);
            g_tail++;
        }
        if (t - last_mark >= 1000) { last_mark = t; fprintf(out, "# t %llu\n", (unsigned long long)t); fflush(out); }
        /* The executable mappings ("# M <start> <end> <file offset> <path>"),
         * once the libraries and the Vulkan driver have loaded. */
        static uint64_t maps_at = t + 20000;
        if (maps_at && t >= maps_at) {
            maps_at = 0;
            if (FILE* m = fopen("/proc/self/maps", "r")) {
                char l[512];
                while (fgets(l, sizeof l, m)) {
                    unsigned long lo, hi, off; char perm[8], path[400] = "";
                    if (sscanf(l, "%lx-%lx %7s %lx %*s %*s %399s", &lo, &hi, perm, &off, path) >= 4 && perm[2] == 'x')
                        fprintf(out, "# M %lx %lx %lx %s\n", lo, hi, off, path);
                }
                fclose(m);
            }
        }
        usleep(10000);
    }
    return nullptr;
}

struct Start {
    Start()
    {
        if (!getenv("HDFURY_LSAMPLE")) return;
        dl_iterate_phdr(find_exe, nullptr);
        struct sigaction sa; memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_prof;
        sa.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGPROF, &sa, nullptr);
        pthread_t th;
        pthread_create(&th, nullptr, sampler, nullptr);
        pthread_detach(th);
    }
} g_start;

}  // namespace
#endif
