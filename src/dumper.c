/**
 * dumper.c - Memory/register dumper called at the ROI entry point
 *
 * Usage (inside the Tailbench application):
 *   #include "checkpoint.h"
 *   #include "dumper.h"
 *
 *   // At the ROI start:
 *   ckpt_dump("dump.ckpt");
 *   // ... ROI code continues normally on FIRST run.
 *   //     On restore, the loader jumps directly here.
 *
 * Compilation: link with -static, no glibc ctor side effects after restore.
 *
 * ASYNC-SIGNAL SAFETY: ckpt_dump_impl() is normally called from a signal
 * handler (SIGUSR1 / SIGTRAP in libckpt.c) that may have interrupted the
 * application at ANY point, including inside malloc() or printf() while
 * they hold internal locks. Everything reachable from here must therefore
 * avoid stdio streams and the heap: /proc/self/maps is read with raw
 * open/read into a static buffer and all logging goes through ckpt_log(),
 * which formats into a static buffer and emits it with write(2).
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <sys/prctl.h>
#include <asm/prctl.h>

#include "checkpoint.h"
#define CKPT_LOG_COMPONENT "ckpt"   /* prefix of every CKPT_* message */
#include "dumper.h"

/* ------------------------------------------------------------------ */
/*  Internal helpers                                                     */
/* ------------------------------------------------------------------ */

int ckpt_dump_impl(const char *path, ckpt_regs_t *r);

/* Signal-safe logger: vsnprintf does not allocate for the conversions
 * used here, and write(2) is async-signal-safe. Not reentrant, which is
 * fine: only one dump can ever be in progress (g_dumped in libckpt.c). */
void ckpt_log(const char *fmt, ...)
{
    static char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = sizeof(buf) - 1;
    ssize_t off = 0;
    while (off < n) {
        ssize_t w = write(STDERR_FILENO, buf + off, (size_t)(n - off));
        if (w <= 0) { if (w < 0 && errno == EINTR) continue; break; }
        off += w;
    }
}

/* write() the whole buffer, retrying on short writes and EINTR */
static int write_all(int fd, const void *buf, size_t n)
{
    const char *p = buf;
    while (n > 0) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Stopping the other threads                                          */
/*                                                                      */
/*  The dumping thread signals every other task of /proc/self/task.     */
/*  Each one stores its interrupted registers in a slot and waits in    */
/*  the handler until the dump is over, so the image is consistent. The */
/*  handler runs below the red zone of the interrupted stack and uses   */
/*  only raw syscalls (it must not touch errno, which is in the image). */
/* ------------------------------------------------------------------ */
#ifndef PR_GET_TID_ADDRESS
#define PR_GET_TID_ADDRESS 40
#endif
#define MAX_THREADS     256
#define STOP_SIGNAL     (SIGRTMAX - 1)
#define STOP_TIMEOUT_MS 10000

typedef struct {
    int           ready;        /* 1 = th is valid and the thread waits */
    ckpt_thread_t th;
} stop_slot_t;

/* Reserved with mmap only when there is another thread: as static arrays they
 * would grow libckpt.so, and that moves every library of a one-thread
 * checkpoint (libckpt_size in test/run_native_tests.sh). */
static stop_slot_t  *g_slots;                    /* [MAX_THREADS] */
static int          *g_signalled;                /* [MAX_THREADS] tid of each slot, -1 = exited */
#define SLOTS_SZ (MAX_THREADS * (sizeof(stop_slot_t) + sizeof(int)))
static int           g_num_slots;
static int           g_release;                  /* futex: 1 = go on */
static int           g_busy;                     /* a dump is in progress */

static long raw_syscall(long nr, long a, long b, long c, long d, long e, long f)
{
    register long r10 __asm__("r10") = d;
    register long r8  __asm__("r8")  = e;
    register long r9  __asm__("r9")  = f;
    long ret;
    __asm__ volatile("syscall" : "=a"(ret)
                     : "a"(nr), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return ret;
}

void ckpt_regs_from_ucontext(ckpt_regs_t *regs, const void *ctx)
{
    const ucontext_t *uc = ctx;
    const greg_t *g = uc->uc_mcontext.gregs;
    memset(regs, 0, sizeof(*regs));
    regs->rax = (uint64_t)g[REG_RAX]; regs->rbx = (uint64_t)g[REG_RBX];
    regs->rcx = (uint64_t)g[REG_RCX]; regs->rdx = (uint64_t)g[REG_RDX];
    regs->rsi = (uint64_t)g[REG_RSI]; regs->rdi = (uint64_t)g[REG_RDI];
    regs->rbp = (uint64_t)g[REG_RBP]; regs->rsp = (uint64_t)g[REG_RSP];
    regs->r8  = (uint64_t)g[REG_R8];  regs->r9  = (uint64_t)g[REG_R9];
    regs->r10 = (uint64_t)g[REG_R10]; regs->r11 = (uint64_t)g[REG_R11];
    regs->r12 = (uint64_t)g[REG_R12]; regs->r13 = (uint64_t)g[REG_R13];
    regs->r14 = (uint64_t)g[REG_R14]; regs->r15 = (uint64_t)g[REG_R15];
    regs->rip = (uint64_t)g[REG_RIP]; regs->rflags = (uint64_t)g[REG_EFL] & ~0x100ULL; /* no TF */
    regs->cs  = (uint64_t) g[REG_CSGSFS]        & 0xFFFF;
    regs->gs  = (uint64_t)(g[REG_CSGSFS] >> 16) & 0xFFFF;
    regs->fs  = (uint64_t)(g[REG_CSGSFS] >> 32) & 0xFFFF;
    raw_syscall(SYS_arch_prctl, ARCH_GET_FS, (long)&regs->fs_base, 0, 0, 0, 0);
    raw_syscall(SYS_arch_prctl, ARCH_GET_GS, (long)&regs->gs_base, 0, 0, 0, 0);
    if (uc->uc_mcontext.fpregs) {
        /* legacy FXSAVE area of the xsave frame (512 bytes) */
        regs->fpregs_size = sizeof(struct _libc_fpstate);
        memcpy(regs->fpregs, uc->uc_mcontext.fpregs, regs->fpregs_size);
    }
}

static uint64_t get_clear_tid(void)
{
    uint64_t addr = 0;
    /* needs CONFIG_CHECKPOINT_RESTORE; 0 (no wake at exit) if missing */
    if (raw_syscall(SYS_prctl, PR_GET_TID_ADDRESS, (long)&addr, 0, 0, 0, 0) != 0) return 0;
    return addr;
}

static void stop_handler(int sig, siginfo_t *info, void *ctx)
{
    (void)sig; (void)info;
    int tid = (int)raw_syscall(SYS_gettid, 0, 0, 0, 0, 0, 0);
    int n = __atomic_load_n(&g_num_slots, __ATOMIC_ACQUIRE);
    stop_slot_t *s = NULL;
    for (int i = 0; i < n; i++)
        if (g_signalled[i] == tid) { s = &g_slots[i]; break; }
    if (!s) return;                       /* not ours */
    s->th.tid = tid;
    s->th.clear_tid = get_clear_tid();
    ckpt_regs_from_ucontext(&s->th.regs, ctx);
    __atomic_store_n(&s->ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&g_release, __ATOMIC_ACQUIRE))
        raw_syscall(SYS_futex, (long)&g_release, 128 /* WAIT|PRIVATE */, 0, 0, 0, 0);
}

/* State letter of a task ('Z' = exited thread group leader), 0 if gone */
static char task_state(int tid)
{
    char path[64], buf[256];
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    char *p = strrchr(buf, ')');
    return p && p[1] == ' ' ? p[2] : 0;
}

/* Signal the tasks not signalled yet. Returns how many, -1 on error. */
static int signal_new_tasks(int self)
{
    char dents[1024] __attribute__((aligned(8)));
    struct dent { uint64_t ino; int64_t off; uint16_t len; uint8_t type; char name[]; };
    int found = 0, pid = getpid();
    int dir = open("/proc/self/task", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) { CKPT_ERROR("open /proc/self/task: %s", strerror(errno)); return -1; }
    long n;
    while ((n = raw_syscall(SYS_getdents64, dir, (long)dents, sizeof(dents), 0, 0, 0)) > 0) {
        for (long off = 0; off < n; ) {
            struct dent *d = (struct dent *)(dents + off);
            off += d->len;
            int tid = 0, known = 0;
            for (const char *c = d->name; *c >= '0' && *c <= '9'; c++) tid = tid * 10 + (*c - '0');
            if (tid == 0 || tid == self) continue;
            for (int i = 0; i < g_num_slots; i++) known |= g_signalled[i] == tid;
            if (known) continue;
            if (tid == pid && task_state(tid) == 'Z') {
                CKPT_ERROR("the main thread has already exited, cannot checkpoint this process");
                close(dir);
                return -1;
            }
            if (!g_slots) {
                long m = raw_syscall(SYS_mmap, 0, SLOTS_SZ, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (m < 0) {
                    CKPT_ERROR("mmap of the thread slots: error %ld", -m);
                    close(dir);
                    return -1;
                }
                g_signalled = (int *)(m + (long)(MAX_THREADS * sizeof(stop_slot_t)));
                g_slots = (stop_slot_t *)m;
            }
            if (g_num_slots == MAX_THREADS) {
                CKPT_ERROR("more than %d threads", MAX_THREADS + 1);
                close(dir);
                return -1;
            }
            memset(&g_slots[g_num_slots], 0, sizeof(g_slots[0]));
            g_signalled[g_num_slots] = tid;
            __atomic_store_n(&g_num_slots, g_num_slots + 1, __ATOMIC_RELEASE);
            raw_syscall(SYS_tgkill, pid, tid, STOP_SIGNAL, 0, 0, 0);   /* ESRCH: seen below */
            found++;
        }
    }
    close(dir);
    if (n < 0) { CKPT_ERROR("getdents64 /proc/self/task: error %ld", -n); return -1; }
    return found;
}

/* old = NULL keeps the handler: the signal may still be pending in a thread
 * that never stopped, and its default action would kill the process. */
static void release_threads(const struct sigaction *old)
{
    __atomic_store_n(&g_release, 1, __ATOMIC_RELEASE);
    raw_syscall(SYS_futex, (long)&g_release, 129 /* WAKE|PRIVATE */, 0x7fffffff, 0, 0, 0);
    if (old) sigaction(STOP_SIGNAL, old, NULL);
}

/* Stop every other thread. Leaves them in g_slots[0..n) (g_signalled = -1 for
 * those that exited meanwhile) and returns n, or -1 if one cannot be stopped. */
static int stop_threads(struct sigaction *old)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_flags = SA_SIGINFO | SA_RESTART;    /* RESTART: see ckpt_thread_t */
    sa.sa_sigaction = stop_handler;
    sigfillset(&sa.sa_mask);
    g_num_slots = 0;
    __atomic_store_n(&g_release, 0, __ATOMIC_RELEASE);
    if (sigaction(STOP_SIGNAL, &sa, old) != 0) {
        CKPT_ERROR("sigaction: %s", strerror(errno));
        return -1;
    }
    int self = (int)raw_syscall(SYS_gettid, 0, 0, 0, 0, 0, 0), found, waited = 0;
    /* A thread not stopped yet may create others: scan until nothing is new */
    while ((found = signal_new_tasks(self)) > 0) {
        for (int i = g_num_slots - found; i < g_num_slots; i++) {
            while (!__atomic_load_n(&g_slots[i].ready, __ATOMIC_ACQUIRE)) {
                if (task_state(g_signalled[i]) == 0) { g_signalled[i] = -1; break; }  /* exited */
                if (waited++ >= STOP_TIMEOUT_MS) {
                    CKPT_ERROR("thread %d does not stop (signal %d blocked?)", g_signalled[i], STOP_SIGNAL);
                    release_threads(NULL);
                    return -1;
                }
                struct timespec ms = { 0, 1000000 };
                raw_syscall(SYS_nanosleep, (long)&ms, 0, 0, 0, 0, 0);
            }
        }
    }
    if (found < 0) { release_threads(NULL); return -1; }
    return g_num_slots;
}

/* ------------------------------------------------------------------ */
/*  errno inside the image                                              */
/*  The dump itself changes errno (fcntl on closed fds -> EBADF, writes */
/*  of unreadable pages -> EFAULT) BEFORE the page that holds it (TLS)  */
/*  is written, so the payload carries the dumper's errno, not the      */
/*  program's. Overwrite those bytes in the file with the value the     */
/*  program had when the dump started.                                  */
/* ------------------------------------------------------------------ */
static int patch_int_in_image(int fd, const ckpt_region_t *regions, int n,
                              const int *where, int value)
{
    uint64_t addr = (uint64_t)(uintptr_t)where;
    for (int i = 0; i < n; i++) {
        const ckpt_region_t *g = &regions[i];
        if (addr < g->start || addr + sizeof(value) > g->end) continue;
        if (addr - g->start + sizeof(value) > g->data_size) return -1; /* SKIP */
       off_t off = (off_t)(g->file_offset + (addr - g->start));
        return pwrite(fd, &value, sizeof(value), off) == (ssize_t)sizeof(value) ? 0 : -1;
    }
    return -1;
}


/* ------------------------------------------------------------------ */
/*  Parse /proc/self/maps and populate region descriptors               */
/* ------------------------------------------------------------------ */

#define MAX_REGIONS   1024
#define MAPS_BUF_SZ   (504 * 1024)     /* keeps the size of libckpt.so in memory, see libckpt_size in the tests */

static int parse_maps(ckpt_region_t *regions, int max_regions,
                      uint64_t loader_va_hint)
{
    /* No fopen(): it calls malloc(), which may deadlock if the signal
     * interrupted the application inside malloc(). */
    static char maps[MAPS_BUF_SZ];
    int mfd = open("/proc/self/maps", O_RDONLY);
    if (mfd < 0) {
        CKPT_ERROR("open /proc/self/maps: %s", strerror(errno));
        return -1;
    }
    size_t len = 0;
    for (;;) {
        if (len == sizeof(maps) - 1) {
            CKPT_ERROR("/proc/self/maps larger than %d bytes",
                     MAPS_BUF_SZ);
            close(mfd);
            return -1;
        }
        ssize_t r = read(mfd, maps + len, sizeof(maps) - 1 - len);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) {
            CKPT_ERROR("read /proc/self/maps: %s", strerror(errno));
            close(mfd);
            return -1;
        }
        if (r == 0) break;
        len += (size_t)r;
    }
    close(mfd);
    maps[len] = '\0';

    int n = 0;
    char *line = maps;
    while (*line) {
        char *nl = strchr(line, '\n');
        if (nl) *nl = '\0';

        uint64_t start, end, inode;
        char perms[8], dev[16], name[256];
        unsigned long offset;
        name[0] = '\0';

        int parsed = sscanf(line, "%lx-%lx %7s %lx %15s %lu %255[^\n]",
                            &start, &end, perms, &offset, dev, &inode, name);
        line = nl ? nl + 1 : line + strlen(line);
        if (parsed < 6) continue;

        if (n >= max_regions) {
            /* Silently dropping a region would produce a checkpoint that
             * restores with memory missing. Refuse instead. */
            CKPT_ERROR("more than %d memory regions", max_regions);
            return -1;
        }

        /* Trim leading whitespace from name */
        char *nm = name;
        while (*nm == ' ') nm++;

        ckpt_region_t *reg = &regions[n];
        memset(reg, 0, sizeof(*reg));

        reg->start = start;
        reg->end   = end;

        /* prot flags */
        reg->prot = 0;
        if (perms[0] == 'r') reg->prot |= CKPT_PROT_R;
        if (perms[1] == 'w') reg->prot |= CKPT_PROT_W;
        if (perms[2] == 'x') reg->prot |= CKPT_PROT_X;

        /* Classification */
        reg->flags = 0;
        if (inode == 0) reg->flags |= CKPT_FLAG_ANONYMOUS;

        bool is_text  = (reg->prot & CKPT_PROT_X) != 0;
        bool is_stack = (strstr(nm, "[stack]") != NULL);
        bool is_heap  = (strstr(nm, "[heap]")  != NULL);
        bool is_vsyscall  = (strstr(nm, "[vsyscall]") != NULL);

        if (is_stack) reg->flags |= CKPT_FLAG_STACK;
        if (is_heap)  reg->flags |= CKPT_FLAG_HEAP;
        if (is_text)  reg->flags |= CKPT_FLAG_TEXT;

        /* Skip vsyscall - hard to restore */
        if (is_vsyscall) {
            reg->flags |= CKPT_FLAG_SKIP;
        }

        /* Skip regions that contain the loader itself (avoid clobbering
         * during restore if the loader is mapped somewhere in our VA). */
        if (loader_va_hint &&
            start <= loader_va_hint && loader_va_hint < end) {
            reg->flags |= CKPT_FLAG_SKIP;
        }

        /* Regions with no read permission cannot be dumped */
        if (!(reg->prot & CKPT_PROT_R)) {
            reg->flags |= CKPT_FLAG_SKIP;
        }

        /* name is diagnostic only: truncate to the descriptor's field */
        size_t nlen = strlen(nm);
        if (nlen >= sizeof(reg->name)) nlen = sizeof(reg->name) - 1;
        memcpy(reg->name, nm, nlen);
        reg->name[nlen] = '\0';
        n++;
    }

    return n;
}

/* ------------------------------------------------------------------ */
/*  Parse /proc/self/fd and populate fd descriptors                     */
/* ------------------------------------------------------------------ */

#define MAX_FDS 256

static int parse_fds(ckpt_fd_t *fds, int max_fds, int exclude_fd)
{
    int n = 0;
    /* In simulation environments (like gem5 SE), opendir("/proc/self/fd")
       and getdents might not be fully supported or could behave unexpectedly.
       It is safer to brute-force probe file descriptors up to a typical limit. */
    for (int fd = 0; fd < 256 && n < max_fds; fd++) {
        if (fd == exclude_fd) continue;

        /* fcntl(F_GETFL) is a very safe syscall to check if an FD is open */
        int flags = fcntl(fd, F_GETFL);
        if (flags == -1) continue;

        char path[64];
        snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);

        char target[sizeof(fds[0].path)];
        ssize_t len = readlink(path, target, sizeof(target) - 1);
        if (len < 0) {
            /* Fallback if readlink fails in simulation but FD is open */
            snprintf(target, sizeof(target), "unknown_fd_%d", fd);
        } else if ((size_t)len == sizeof(target) - 1) {
            /* readlink() truncates silently: a truncated path would make
             * the loader reopen the wrong file. Keep the fd out of the
             * checkpoint's restorable set instead. */
            CKPT_WARN("path of fd %d longer than %zu bytes, "
                      "it will not be restored", fd, sizeof(target) - 2);
            snprintf(target, sizeof(target), "path_too_long_fd_%d", fd);
        } else {
            target[len] = '\0';
        }

        off_t offset = lseek(fd, 0, SEEK_CUR);
        if (offset == (off_t)-1) offset = 0;

        fds[n].fd = fd;
        fds[n].flags = flags;
        fds[n].offset = offset;
        strncpy(fds[n].path, target, sizeof(fds[n].path) - 1);
        fds[n].path[sizeof(fds[n].path) - 1] = '\0';
        n++;
    }

    /* Working directory as a pseudo-descriptor (readlink is signal-safe) */
    if (n < max_fds) {
        char cwd[sizeof(fds[0].path)];
        ssize_t len = readlink("/proc/self/cwd", cwd, sizeof(cwd) - 1);
        if (len > 0 && (size_t)len < sizeof(cwd) - 1) {
            cwd[len] = '\0';
            memset(&fds[n], 0, sizeof(fds[n]));
            fds[n].fd = CKPT_FD_CWD;
            fds[n].flags = O_RDONLY | O_DIRECTORY;
            memcpy(fds[n].path, cwd, (size_t)len + 1);
            n++;
        } else {
            CKPT_WARN("working directory not recorded");
        }
    }
    return n;
}

/* ------------------------------------------------------------------ */
/*  Write region payload to file                                         */
/*  cur_off: current absolute write position in the file (in/out).      */
/*  This avoids lseek(SEEK_CUR) which is unreliable on network FSes.   */
/* ------------------------------------------------------------------ */
static int dump_region_data(int fd, ckpt_region_t *reg, uint64_t *cur_off)
{
    if (reg->flags & CKPT_FLAG_SKIP) {
        reg->data_size   = 0;
        reg->file_offset = 0;
        return 0;
    }

    reg->file_offset = *cur_off;

    size_t  size = reg->end - reg->start;
    uint8_t *ptr = (uint8_t *)(uintptr_t)reg->start;

    /* Write in 4 KiB chunks to avoid large stack allocations */
    size_t written = 0;
    while (written < size) {
        size_t chunk = size - written;
        if (chunk > 4096) chunk = 4096;

        ssize_t r = write(fd, ptr + written, chunk);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) {
            if (r < 0 && errno == EFAULT) {
                /* Page not readable (e.g. guard page) -- zero-fill */
                static const uint8_t zeros[4096] = {0};
                if (write_all(fd, zeros, chunk) < 0) {
                    CKPT_ERROR("write: %s", strerror(errno));
                    return -1;
                }
                written += chunk;
            } else {
                CKPT_ERROR("write: %s",
                         r < 0 ? strerror(errno) : "0 bytes written");
                return -1;
            }
        } else {
            written += (size_t)r;
        }
    }

    reg->data_size = (uint64_t)written;
    *cur_off += written;
    CKPT_INFO("region %lx-%lx: file_offset=%lu data_size=%lu",
             (unsigned long)reg->start, (unsigned long)reg->end,
             (unsigned long)reg->file_offset, (unsigned long)reg->data_size);
    return 0;
}

/* ================================================================== */
/*  Public API                                                          */
/* ================================================================== */

static int dump_stopped(const char *path, ckpt_regs_t *r, int num_slots, int local_errno);

/* Stops the other threads, dumps and lets them go on */
int ckpt_dump_impl(const char *path, ckpt_regs_t *r)
{
    int local_errno = errno;
    /* One dump at a time. The one that loses waits here, where the winner can
     * stop it; its image has g_busy = 0, so it does not wait when restored. */
    while (__atomic_exchange_n(&g_busy, 1, __ATOMIC_ACQUIRE))
        raw_syscall(SYS_sched_yield, 0, 0, 0, 0, 0, 0);
    struct sigaction old;
    int rc = -1, n = stop_threads(&old);
    if (n >= 0) {
        rc = dump_stopped(path, r, n, local_errno);
        release_threads(&old);
    }
    __atomic_store_n(&g_busy, 0, __ATOMIC_RELEASE);
    if (rc == 0) errno = local_errno;
    return rc;
}

static int dump_stopped(const char *path, ckpt_regs_t *r, int num_slots, int local_errno)
{
    CKPT_INFO("Starting dump to: %s", path);

    /* 1. Capture ROI entry RIP.
     * With the naked ckpt_dump, r->rip ALREADY contains the correct ROI RIP.
     */
    uint64_t roi_rip = r->rip;
    CKPT_INFO("ROI RIP (from naked capture): 0x%lx", roi_rip);

    /* 2. Parse /proc/self/maps */
    static ckpt_region_t regions[MAX_REGIONS];
    int num_regions = parse_maps(regions, MAX_REGIONS, 0);
    if (num_regions < 0) return -1;

    CKPT_INFO("Found %d memory regions", num_regions);

    /* Safely fetch fs_base and gs_base via arch_prctl to avoid illegal instructions on older CPUs */
    syscall(SYS_arch_prctl, ARCH_GET_FS, &r->fs_base);
    syscall(SYS_arch_prctl, ARCH_GET_GS, &r->gs_base);

    /* 3. Open output file.
     * The dump is written to "<path>.tmp" and renamed to <path> only once
     * it is complete, so the final name never refers to a half-written
     * checkpoint (e.g. if the process is killed mid-dump). */
    static char tmp_path[4096];
    if ((size_t)snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= sizeof(tmp_path)) {
        CKPT_ERROR("output path too long");
        return -1;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        CKPT_ERROR("open %s: %s", tmp_path, strerror(errno));
        return -1;
    }

    /* Parse open file descriptors */
    static ckpt_fd_t fds[MAX_FDS];
    int num_fds = parse_fds(fds, MAX_FDS, fd);
    CKPT_INFO("Found %d open file descriptors", num_fds);

    /* 4. Write placeholder header + region descriptors + fd descriptors */
    static ckpt_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = CKPT_MAGIC;
    hdr.version = CKPT_VERSION;
    hdr.num_regions = (uint32_t)num_regions;
    hdr.num_fds = (uint32_t)num_fds;

    /* The header holds the main thread, whichever took the dump. If it was
     * another one, the slot of the main thread gets the dumper's state. */
    memcpy(&hdr.regs, r, sizeof(hdr.regs));
    int self = (int)raw_syscall(SYS_gettid, 0, 0, 0, 0, 0, 0), pid = getpid(), live = 0;
    uint64_t main_clear = get_clear_tid();
    for (int i = 0; i < num_slots; i++) {
        if (g_signalled[i] < 0) continue;
        live++;
        if (g_signalled[i] != pid) continue;
        ckpt_thread_t *t = &g_slots[i].th;
        uint64_t c = t->clear_tid;
        memcpy(&hdr.regs, &t->regs, sizeof(hdr.regs));
        memcpy(&t->regs, r, sizeof(t->regs));
        t->tid = self; t->clear_tid = main_clear;
        main_clear = c;
    }
    hdr.roi_entry_rip = hdr.regs.rip;
    hdr.stack_va = hdr.regs.rsp;
    if (live) {
        hdr.version = CKPT_VERSION_MT;
        hdr.num_threads = (uint32_t)live;
        hdr.main_tid = pid;
        hdr.main_clear_tid = main_clear;
    }
    if (live) CKPT_INFO("Threads: %d", live + 1);

    if (write_all(fd, &hdr, sizeof(hdr)) < 0) {
        CKPT_ERROR("write header: %s", strerror(errno));
        goto fail;
    }
    /* Write region descriptors (placeholders, offsets filled after) */
    if (write_all(fd, regions, num_regions * sizeof(ckpt_region_t)) < 0) {
        CKPT_ERROR("write descriptors: %s", strerror(errno));
        goto fail;
    }

    /* Write FD descriptors */
    if (write_all(fd, fds, num_fds * sizeof(ckpt_fd_t)) < 0) {
        CKPT_ERROR("write fds: %s", strerror(errno));
        goto fail;
    }

    /* 5. Write actual memory payloads and record offsets.
     * cur_off tracks the absolute file position so we never need lseek(SEEK_CUR),
     * which is unreliable on beegfs / NFS.
     * Any failure aborts the dump: after a partial write the offsets of
     * every following region would be wrong. */
    uint64_t cur_off = (uint64_t)CKPT_DATA_OFFSET(num_regions, num_fds);
    for (int i = 0; i < num_regions; i++) {
        if (dump_region_data(fd, &regions[i], &cur_off) < 0) {
            CKPT_ERROR("failed to dump region %d (%s)",
                     i, regions[i].name);
            goto fail;
        }
    }
    if (patch_int_in_image(fd, regions, num_regions, &errno, local_errno) < 0)
        CKPT_WARN("errno not found in the image, the restored program may see a stale errno");
    if (patch_int_in_image(fd, regions, num_regions, &g_busy, 0) < 0)
        CKPT_WARN("dump lock not found in the image");

    /* 5b. Thread block, after the payloads */
    if (live) {
        hdr.threads_offset = cur_off;
        for (int i = 0; i < num_slots; i++) {
            if (g_signalled[i] < 0) continue;
            if (write_all(fd, &g_slots[i].th, sizeof(ckpt_thread_t)) < 0) {
                CKPT_ERROR("write threads: %s", strerror(errno));
                goto fail;
            }
        }
        if (pwrite(fd, &hdr, sizeof(hdr), 0) != (ssize_t)sizeof(hdr)) {
            CKPT_ERROR("pwrite header: %s", strerror(errno));
            goto fail;
        }
    }

    /* 6. Patch region descriptors with correct file_offset / data_size.
     * Use pwrite to avoid depending on the fd's current position. */
    ssize_t desc_sz = (ssize_t)((uint64_t)num_regions * sizeof(ckpt_region_t));
    ssize_t pw = pwrite(fd, regions, (size_t)desc_sz, (off_t)sizeof(ckpt_header_t));
    CKPT_INFO("pwrite descriptors: returned=%ld expected=%ld", (long)pw, (long)desc_sz);
    if (pw != desc_sz) {
        CKPT_ERROR("pwrite descriptors patch: %s", strerror(errno));
        goto fail;
    }

    if (fsync(fd) < 0 && errno != EINVAL) {
        CKPT_ERROR("fsync: %s", strerror(errno));
        goto fail;
    }
    if (close(fd) < 0) {
        fd = -1;
        CKPT_ERROR("close: %s", strerror(errno));
        goto fail;
    }
    fd = -1;
    if (rename(tmp_path, path) < 0) {
        CKPT_ERROR("rename %s -> %s: %s", tmp_path, path, strerror(errno));
        goto fail;
    }

    CKPT_INFO("Dump complete. ROI RIP=0x%lx, RSP=0x%lx",
             roi_rip, r->rsp);
    return 0;

fail:
    if (fd >= 0) close(fd);
    unlink(tmp_path);
    return -1;
}
