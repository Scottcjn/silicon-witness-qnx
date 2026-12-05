/*
 * silicon-witness: is this QNX target a real physical controller, or a VM /
 * emulator / counterfeit standing in for one?
 *
 * The tool reports raw evidence, not just a verdict. Each check returns its
 * measurements so a verifier can re-judge them; a verifier should never
 * trust a bare "real" flag from the device itself.
 *
 * Checks:
 *   1. hypervisor   - CPUID hypervisor bit and vendor leaf (x86_64 only)
 *   2. timer_jitter - real-time wake-up lateness of a periodic 1 ms timer
 *   3. insn_jitter  - cycle-count spread of a fixed instruction block
 *   4. clock_drift  - ClockCycles() vs CLOCK_MONOTONIC rate stability (ppm)
 *   5. cache_tone   - pointer-chase latency across buffer sizes (L1..DRAM),
 *                     fastest of several repeats, with the core clock
 *                     measured next to each point
 *   6. insn_mix     - latency of dependent chains of five instruction kinds
 *                     (int add, int mul, fp add, fp mul, fp div). Real cores
 *                     have fixed, published latency ratios between them; an
 *                     emulator that implements floating point in software
 *                     does not.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#define _QNX_SOURCE 1
#include <errno.h>
#include <stdarg.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/socket.h>
#include <ifaddrs.h>
#include <net/if_dl.h>
#if defined(__x86_64__)
#include <cpuid.h>
#endif
#include "witness.h"

#define NS_PER_S 1000000000ull

static uint64_t g_cps; /* ClockCycles() ticks per second, from the syspage */
/* Report output goes either to a FILE (the CLI) or into a growing memory
   buffer (witnessd: QNX 8 libc has no open_memstream or fmemopen). Global
   state, so not thread-safe; fine for the CLI and the single-threaded
   witnessd. Any failure is remembered in g_out_err. */
static FILE *g_out_file;
static char *g_out_buf;
static size_t g_out_len, g_out_cap;
static int g_out_err;
/* Set when a measurement could not be taken (out of memory, scheduler
   state not restored). No report is written then: a partial report with
   placeholder values could be judged as if it were real evidence. */
static int g_meas_err;

__attribute__((format(printf, 1, 2)))
static void out_printf(const char *fmt, ...) {
    va_list ap;
    if (g_out_err) return;
    if (g_out_file) {
        va_start(ap, fmt);
        if (vfprintf(g_out_file, fmt, ap) < 0) g_out_err = 1;
        va_end(ap);
        return;
    }
    va_start(ap, fmt);
    int need = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (need < 0) { g_out_err = 1; return; }
    if (g_out_len + (size_t)need + 1 > g_out_cap) {
        size_t cap = g_out_cap ? g_out_cap : 2048;
        while (cap < g_out_len + (size_t)need + 1) cap *= 2;
        char *p = realloc(g_out_buf, cap);
        if (!p) { g_out_err = 1; return; }
        g_out_buf = p;
        g_out_cap = cap;
    }
    va_start(ap, fmt);
    vsnprintf(g_out_buf + g_out_len, g_out_cap - g_out_len, fmt, ap);
    va_end(ap);
    g_out_len += (size_t)need;
}

static inline uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * NS_PER_S + (uint64_t)ts.tv_nsec;
}

/* Writes s as a JSON string. Quotes, backslashes, control bytes and any
   non-ASCII byte are escaped (bytes >= 0x80 as \u00XX, i.e. read as
   Latin-1), so hardware-supplied text (CPUID brand and vendor, interface
   names) can never break the report. */
static void out_json_str(const char *s) {
    out_printf("\"");
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        if (*c == '"' || *c == '\\') out_printf("\\%c", *c);
        else if (*c < 0x20 || *c >= 0x7f) out_printf("\\u%04x", *c);
        else out_printf("%c", *c);
    }
    out_printf("\"");
}

static inline double cyc_to_ns(uint64_t c) { return (double)c * 1e9 / (double)g_cps; }

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

typedef struct {
    double median, p99, max, mean, cv;
} stats_t;

/* Sorts v in place. */
static stats_t stats_of(uint64_t *v, size_t n, double scale) {
    stats_t s = {0};
    double sum = 0, sq = 0;
    qsort(v, n, sizeof *v, cmp_u64);
    for (size_t i = 0; i < n; i++) {
        double x = (double)v[i] * scale;
        sum += x;
        sq += x * x;
    }
    s.mean = sum / (double)n;
    double var = sq / (double)n - s.mean * s.mean;
    s.cv = s.mean > 0 ? sqrt(var > 0 ? var : 0) / s.mean : 0;
    s.median = (double)v[n / 2] * scale;
    s.p99 = (double)v[(n * 99) / 100] * scale;
    s.max = (double)v[n - 1] * scale;
    return s;
}

static void print_stats(const char *name, stats_t s, const char *unit) {
    out_printf("\"%s\":{\"unit\":\"%s\",\"median\":%.3f,\"p99\":%.3f,\"max\":%.3f,"
           "\"mean\":%.3f,\"cv\":%.6f}",
           name, unit, s.median, s.p99, s.max, s.mean, s.cv);
}

/* ---- 1. hypervisor ---------------------------------------------------- */
static int check_hypervisor(char vendor[13], char brand[49]) {
    vendor[0] = brand[0] = 0;
#if defined(__x86_64__)
    unsigned a, b, c, d;
    int hv_bit = 0;
    if (__get_cpuid(1, &a, &b, &c, &d)) hv_bit = (c >> 31) & 1;
    if (hv_bit) {
        __cpuid(0x40000000, a, b, c, d);
        memcpy(vendor, &b, 4); memcpy(vendor + 4, &c, 4); memcpy(vendor + 8, &d, 4);
        vendor[12] = 0;
    }
    if (__get_cpuid(0x80000000, &a, &b, &c, &d) && a >= 0x80000004) {
        for (unsigned leaf = 0; leaf < 3; leaf++) {
            unsigned r[4];
            __cpuid(0x80000002 + leaf, r[0], r[1], r[2], r[3]);
            memcpy(brand + 16 * leaf, r, sizeof r);
        }
        brand[48] = 0;
    }
    return hv_bit;
#else
    return -1; /* not available on this architecture */
#endif
}

/* ---- 1b. virtual network hardware ----------------------------------- */
/* Hypervisor-assigned MAC prefixes and paravirtual interface names. */
static const struct { unsigned char oui[3]; const char *who; } k_vm_oui[] = {
    {{0x52, 0x54, 0x00}, "qemu_kvm"},   {{0x00, 0x50, 0x56}, "vmware"},
    {{0x00, 0x0c, 0x29}, "vmware"},     {{0x00, 0x05, 0x69}, "vmware"},
    {{0x08, 0x00, 0x27}, "virtualbox"}, {{0x00, 0x15, 0x5d}, "hyperv"},
    {{0x00, 0x16, 0x3e}, "xen"},        {{0x00, 0x1c, 0x42}, "parallels"},
};
static const char *k_vm_ifname[] = {"vtnet", "vmx", "xn", "hn"};

/* Prints a JSON array of indicators; returns how many were found. */
static int print_vm_nics(void) {
    struct ifaddrs *ifa_list = NULL;
    int found = 0;
    out_printf("\"vm_nics\":[");
    if (getifaddrs(&ifa_list) == 0) {
        for (struct ifaddrs *ifa = ifa_list; ifa; ifa = ifa->ifa_next) {
            if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_LINK) continue;
            const struct sockaddr_dl *sdl = (const struct sockaddr_dl *)ifa->ifa_addr;
            const unsigned char *mac = (const unsigned char *)LLADDR(sdl);
            if (sdl->sdl_alen == 6)
                for (size_t i = 0; i < sizeof k_vm_oui / sizeof *k_vm_oui; i++)
                    if (!memcmp(mac, k_vm_oui[i].oui, 3))
                    {
                        char tag[96];
                        snprintf(tag, sizeof tag, "mac_oui:%s:%s", ifa->ifa_name, k_vm_oui[i].who);
                        out_printf("%s", found++ ? "," : "");
                        out_json_str(tag);
                    }
            for (size_t i = 0; i < sizeof k_vm_ifname / sizeof *k_vm_ifname; i++) {
                size_t L = strlen(k_vm_ifname[i]);
                if (!strncmp(ifa->ifa_name, k_vm_ifname[i], L) && ifa->ifa_name[L] >= '0' && ifa->ifa_name[L] <= '9')
                {
                    char tag[96];
                    snprintf(tag, sizeof tag, "ifname:%s", ifa->ifa_name);
                    out_printf("%s", found++ ? "," : "");
                    out_json_str(tag);
                }
            }
        }
        freeifaddrs(ifa_list);
    }
    out_printf("],");
    return found;
}

/* ---- 2. timer wake-up jitter ----------------------------------------- */
static int try_realtime(int prio) {
    struct sched_param sp = {.sched_priority = prio};
    return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

static stats_t check_timer_jitter(size_t n, int *rt_prio_out, double *masd_us) {
    stats_t s = {0};
    uint64_t *late = malloc(n * sizeof *late);
    int old_policy;
    struct sched_param old_sp;
    if (!late || pthread_getschedparam(pthread_self(), &old_policy, &old_sp) != 0) {
        free(late);
        g_meas_err = 1;
        return s;
    }
    int prio = 0;
    for (int p = 63; p >= 10; p -= 10)
        if (try_realtime(p) == 0) { prio = p; break; }
    *rt_prio_out = prio;

    const uint64_t period = 1000000; /* 1 ms */
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    uint64_t target = (uint64_t)t.tv_sec * NS_PER_S + t.tv_nsec + period;
    for (size_t i = 0; i < n; i++) {
        struct timespec ts = {.tv_sec = target / NS_PER_S, .tv_nsec = target % NS_PER_S};
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
        uint64_t woke = now_ns();
        late[i] = woke > target ? woke - target : 0;
        target += period;
    }
    /* Mean absolute successive difference: steady lateness (tick phase)
       cancels out; wake-to-wake wobble (host preemption, VM exits) remains. */
    double d = 0;
    for (size_t i = 1; i < n; i++)
        d += late[i] > late[i - 1] ? (double)(late[i] - late[i - 1]) : (double)(late[i - 1] - late[i]);
    *masd_us = d / (double)(n - 1) / 1000.0;
    /* Put the caller back exactly as it was. In witnessd that is the server
       thread, which must not stay at real-time priority. */
    if (pthread_setschedparam(pthread_self(), old_policy, &old_sp) != 0) g_meas_err = 1;
    s = stats_of(late, n, 1e-3); /* report in microseconds */
    free(late);
    return s;
}

/* ---- 3. instruction-path jitter -------------------------------------- */
static volatile uint64_t g_sink;
static stats_t check_insn_jitter(size_t n, size_t *spikes_out) {
    stats_t s0 = {0};
    uint64_t *cyc = malloc(n * sizeof *cyc);
    if (!cyc) { g_meas_err = 1; return s0; }
    for (size_t i = 0; i < n; i++) {
        uint64_t x = i | 1, t0 = ClockCycles();
        for (int k = 0; k < 256; k++) x = x * 6364136223846793005ull + 1442695040888963407ull;
        g_sink = x;
        cyc[i] = ClockCycles() - t0;
    }
    stats_t s = stats_of(cyc, n, 1e9 / (double)g_cps); /* ns */
    size_t spikes = 0;
    for (size_t i = 0; i < n; i++)
        if ((double)cyc[i] * 1e9 / (double)g_cps > 10.0 * s.median) spikes++;
    *spikes_out = spikes;
    free(cyc);
    return s;
}

/* ---- 4. clock drift: cycle counter vs monotonic clock ---------------- */
static void check_clock_drift(int rounds, double *mean_ppm, double *sd_ppm) {
    double sum = 0, sq = 0;
    for (int r = 0; r < rounds; r++) {
        uint64_t n0 = now_ns(), c0 = ClockCycles();
        struct timespec ts = {0, 20000000}; /* 20 ms */
        nanosleep(&ts, NULL);
        uint64_t n1 = now_ns(), c1 = ClockCycles();
        double ratio = cyc_to_ns(c1 - c0) / (double)(n1 - n0);
        double ppm = (ratio - 1.0) * 1e6;
        sum += ppm;
        sq += ppm * ppm;
    }
    *mean_ppm = sum / rounds;
    double var = sq / rounds - (*mean_ppm) * (*mean_ppm);
    *sd_ppm = sqrt(var > 0 ? var : 0);
}

/* ---- 5. cache tone ---------------------------------------------------- */
#define CHASE_REPEATS 8

/* Core clock in MHz, from a chain of dependent adds (one core cycle each on
   current x86_64 and AArch64 cores) timed against the fixed-rate
   ClockCycles(). Cores change speed with load, so the same cache hit costs
   fewer ns on a boosted core; measuring the clock next to each cache point
   lets a verifier convert latency to core cycles. Fastest of 8.
   An idle core runs slow and needs time to speed up, so first spin for about
   2 ms: a short sample taken straight after an idle gap reads far too low
   (measured: 545-2153 MHz on a 4.8 GHz core). */
#if defined(__x86_64__)
#define ADD_BLOCK(x) __asm__ volatile(".rept 1000\n\tadd $1, %0\n\t.endr" : "+r"(x))
#elif defined(__aarch64__)
#define ADD_BLOCK(x) __asm__ volatile(".rept 1000\n\tadd %0, %0, #1\n\t.endr" : "+r"(x))
#else
#error "core_mhz: add a dependent-add block for this architecture"
#endif
static double core_mhz(void) {
    const int blocks = 100, adds_per_block = 1000;
    uint64_t best = UINT64_MAX, x = 0;
    for (uint64_t t0 = ClockCycles(); ClockCycles() - t0 < g_cps / 500;)
        ADD_BLOCK(x);
    for (int rep = 0; rep < 8; rep++) {
        uint64_t t0 = ClockCycles();
        for (int b = 0; b < blocks; b++)
            ADD_BLOCK(x);
        uint64_t dt = ClockCycles() - t0;
        if (dt < best) best = dt;
    }
    g_sink = x;
    return (double)blocks * adds_per_block / ((double)best / (double)g_cps) / 1e6;
}

static double chase_ns(size_t bytes) {
    size_t n = bytes / sizeof(void *);
    void **buf = malloc(n * sizeof(void *));
    size_t *perm = malloc(n * sizeof *perm);
    if (!buf || !perm) { free(buf); free(perm); g_meas_err = 1; return -1; }
    /* Random cyclic permutation so the prefetcher cannot follow it. */
    for (size_t i = 0; i < n; i++) perm[i] = i;
    uint64_t r = 0x9E3779B97F4A7C15ull;
    for (size_t i = n - 1; i > 0; i--) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        size_t j = r % (i + 1), t = perm[i]; perm[i] = perm[j]; perm[j] = t;
    }
    for (size_t i = 0; i < n; i++) buf[perm[i]] = &buf[perm[(i + 1) % n]];
    void **p = &buf[perm[0]];
    for (size_t i = 0; i < n; i++) p = (void **)*p; /* warm */
    /* Short interruptions (interrupts, preemption, VM exits) only make a
       repeat slower, so the fastest of several repeats filters them out.
       It does not filter out a change in core clock speed or sustained
       memory contention: see core_mhz() and the README. */
    const size_t steps = 500000;
    uint64_t best = UINT64_MAX;
    for (int rep = 0; rep < CHASE_REPEATS; rep++) {
        uint64_t t0 = ClockCycles();
        for (size_t i = 0; i < steps; i++) p = (void **)*p;
        uint64_t dt = ClockCycles() - t0;
        if (dt < best) best = dt;
    }
    g_sink = (uint64_t)(uintptr_t)p;
    free(buf); free(perm);
    return cyc_to_ns(best) / (double)steps;
}

/* ---- 6. instruction mix ----------------------------------------------- */
/* Each block is 1000 dependent operations, so its time is 1000 x the
   operation's latency. Ratios between kinds don't depend on the clock speed
   and are fixed by the pipeline design: on real cores an fp add or multiply
   costs 2-5 int adds. The verifier judges that ratio; fdiv is evidence only. */
#if defined(__x86_64__)
#define MIX_IADD(x)    __asm__ volatile(".rept 1000\n\tadd $1, %0\n\t.endr" : "+r"(x))
#define MIX_IMUL(x)    __asm__ volatile(".rept 1000\n\timul $3, %0, %0\n\t.endr" : "+r"(x))
#define MIX_FADD(d, c) __asm__ volatile(".rept 1000\n\taddsd %1, %0\n\t.endr" : "+&x"(d) : "x"(c))
#define MIX_FMUL(d, c) __asm__ volatile(".rept 1000\n\tmulsd %1, %0\n\t.endr" : "+&x"(d) : "x"(c))
#define MIX_FDIV(d, c) __asm__ volatile(".rept 1000\n\tdivsd %1, %0\n\t.endr" : "+&x"(d) : "x"(c))
#elif defined(__aarch64__)
#define MIX_IADD(x)    __asm__ volatile(".rept 1000\n\tadd %0, %0, #1\n\t.endr" : "+r"(x))
#define MIX_IMUL(x)    __asm__ volatile(".rept 1000\n\tmul %0, %0, %1\n\t.endr" : "+&r"(x) : "r"((uint64_t)3))
#define MIX_FADD(d, c) __asm__ volatile(".rept 1000\n\tfadd %d0, %d0, %d1\n\t.endr" : "+&w"(d) : "w"(c))
#define MIX_FMUL(d, c) __asm__ volatile(".rept 1000\n\tfmul %d0, %d0, %d1\n\t.endr" : "+&w"(d) : "w"(c))
#define MIX_FDIV(d, c) __asm__ volatile(".rept 1000\n\tfdiv %d0, %d0, %d1\n\t.endr" : "+&w"(d) : "w"(c))
#else
#error "insn_mix: add instruction blocks for this architecture"
#endif
/* "+&" (early clobber): each block writes the accumulator many times before
   it is done with the other operand, so the two must never share a register.
   Without it, d == c == 1.0 lets the compiler emit "d += d", which doubles
   every step and reaches infinity (found in review; our builds happened to
   use separate registers). */
enum { MIX_ADD, MIX_MUL, MIX_FADD_, MIX_FMUL_, MIX_FDIV_, MIX_N };
static const char *const k_mix_name[MIX_N] = {"add", "mul", "fadd", "fmul", "fdiv"};
static volatile double g_dsink;

/* ns per operation for each kind. The kinds are interleaved within each of
   8 rounds and the fastest round kept, so a clock change or interruption
   hits all kinds alike instead of skewing one. */
static void check_insn_mix(double ns_per_op[MIX_N]) {
    const int blocks = 20, rounds = 8;
    uint64_t best[MIX_N], x = 1;
    for (int k = 0; k < MIX_N; k++) best[k] = UINT64_MAX;
    for (uint64_t t0 = ClockCycles(); ClockCycles() - t0 < g_cps / 500;)
        MIX_IADD(x); /* ~2 ms warm-up, as in core_mhz() */
    for (int r = 0; r < rounds; r++) {
        for (int k = 0; k < MIX_N; k++) {
            /* Operands chosen to stay normal numbers: no denormal slow paths. */
            double d = 1.0, c = (k == MIX_FADD_) ? 0.5 : 1.0000001;
            uint64_t t0 = ClockCycles();
            for (int b = 0; b < blocks; b++) {
                switch (k) {
                case MIX_ADD:   MIX_IADD(x); break;
                case MIX_MUL:   MIX_IMUL(x); break;
                case MIX_FADD_: MIX_FADD(d, c); break;
                case MIX_FMUL_: MIX_FMUL(d, c); break;
                default:        MIX_FDIV(d, c); break;
                }
            }
            uint64_t dt = ClockCycles() - t0;
            if (dt < best[k]) best[k] = dt;
            g_dsink = d;
        }
    }
    g_sink = x;
    for (int k = 0; k < MIX_N; k++)
        ns_per_op[k] = cyc_to_ns(best[k]) / ((double)blocks * 1000.0);
}

/* Returns 0, or -1 (and writes nothing) if a measurement failed. */
static int write_report(void) {
    g_cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    g_meas_err = 0;

    char vendor[13], brand[49];
    int hv = check_hypervisor(vendor, brand);
    int rt_prio = 0;
    double masd_us = 0;
    stats_t tj = check_timer_jitter(2000, &rt_prio, &masd_us);
    size_t spikes = 0;
    stats_t ij = check_insn_jitter(20000, &spikes);
    double drift_mean, drift_sd;
    check_clock_drift(50, &drift_mean, &drift_sd);

    static const size_t sizes_kb[] = {4, 16, 32, 64, 256, 512, 1024, 4096, 16384, 65536};
    const size_t nsz = sizeof sizes_kb / sizeof *sizes_kb;
    double tone[sizeof sizes_kb / sizeof *sizes_kb], mhz[sizeof sizes_kb / sizeof *sizes_kb];
    double spread[sizeof sizes_kb / sizeof *sizes_kb];
    for (size_t i = 0; i < nsz; i++) {
        /* Sample the clock on both sides of the point; if they disagree the
           clock changed during it, and clock_spread says by how much. */
        double before = core_mhz();
        tone[i] = chase_ns(sizes_kb[i] * 1024);
        double after = core_mhz();
        mhz[i] = (before + after) / 2;
        spread[i] = fabs(after - before) / mhz[i];
    }
    double mix[MIX_N];
    check_insn_mix(mix);
    for (int k = 0; k < MIX_N; k++)
        if (!(mix[k] > 0)) g_meas_err = 1; /* a too-fast block would divide by zero later */
    if (g_meas_err) return -1;

    out_printf("{\"tool\":\"silicon-witness\",\"version\":\"0.5.0\",");
    out_printf("\"cycles_per_sec\":%" PRIu64 ",\"cpus\":%u,\"cpu_brand\":", g_cps, (unsigned)_syspage_ptr->num_cpu);
    out_json_str(brand);
    out_printf(",\"hypervisor\":{\"cpuid_bit\":%d,\"vendor\":", hv);
    out_json_str(vendor);
    out_printf("},");
    print_vm_nics();
    /* The kernel tick bounds how precisely a sleeper can wake: lateness of up
       to one tick is normal on any hardware, so report it alongside. */
    struct _clockperiod cp = {0};
    long tick_ns = ClockPeriod(CLOCK_REALTIME, NULL, &cp, 0) == 0 ? (long)cp.nsec : -1;
    out_printf("\"timer_jitter\":{\"period_us\":1000,\"tick_ns\":%ld,\"rt_priority\":%d,"
           "\"median_late_in_ticks\":%.3f,\"successive_diff_us\":%.3f,",
           tick_ns, rt_prio, tick_ns > 0 ? tj.median * 1000.0 / (double)tick_ns : -1.0, masd_us);
    print_stats("lateness", tj, "us");
    out_printf("},\"insn_jitter\":{\"spikes_over_10x_median\":%zu,", spikes);
    print_stats("block", ij, "ns");
    out_printf("},\"clock_drift\":{\"mean_ppm\":%.3f,\"sd_ppm\":%.3f},", drift_mean, drift_sd);
    out_printf("\"cache_tone\":{\"unit\":\"ns_per_access\",\"estimator\":\"min_of_%d\",\"points\":[", CHASE_REPEATS);
    for (size_t i = 0; i < nsz; i++)
        out_printf("%s{\"kb\":%zu,\"ns\":%.3f,\"core_mhz\":%.1f,\"clock_spread\":%.3f,\"cycles\":%.2f}",
               i ? "," : "", sizes_kb[i], tone[i], mhz[i], spread[i], tone[i] * mhz[i] / 1000.0);
    out_printf("]},\"insn_mix\":{\"unit\":\"ns_per_op\",\"estimator\":\"min_of_8\"");
    for (int k = 0; k < MIX_N; k++)
        out_printf(",\"%s\":%.4f", k_mix_name[k], mix[k]);
    out_printf("}}\n");
    return 0;
}

int witness_report(FILE *out) {
    g_out_file = out;
    g_out_err = 0;
    int rc = write_report();
    g_out_file = NULL;
    return rc != 0 || g_out_err || fflush(out) != 0 ? -1 : 0;
}

int witness_report_mem(char **buf, size_t *len) {
    g_out_file = NULL;
    g_out_buf = NULL;
    g_out_len = g_out_cap = 0;
    g_out_err = 0;
    int rc = write_report();
    if (rc != 0 || g_out_err) {
        free(g_out_buf);
        g_out_buf = NULL;
        return -1;
    }
    *buf = g_out_buf;
    *len = g_out_len;
    g_out_buf = NULL;
    return 0;
}

#ifndef WITNESS_NO_MAIN
int main(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "usage: %s   (prints a JSON evidence report)\n", argv[0]);
        return 2;
    }
    if (witness_report(stdout) != 0) {
        fprintf(stderr, "%s: a measurement failed (out of memory?); no report written\n", argv[0]);
        return 1;
    }
    return 0;
}
#endif
