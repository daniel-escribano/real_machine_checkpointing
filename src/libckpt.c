/**
 * libckpt.c - Generic LD_PRELOAD checkpoint library for gem5 SE mode
 *
 * Trigger modes (first one to fire wins):
 *
 *   1. SIGUSR1 (always active):
 *        CKPT_OUTPUT=dump.ckpt LD_PRELOAD=./build/libckpt.so ./your_app &
 *        kill -SIGUSR1 $!
 *
 *   2. Timer (CKPT_AFTER_NS nanoseconds after the library is loaded; armed in
 *      the constructor with a one-shot POSIX timer, timer_create +
 *      SIGEV_THREAD_ID, that sends SIGUSR1 to the main thread; no extra thread):
 *        CKPT_OUTPUT=dump.ckpt CKPT_AFTER_NS=5000000000 \
 *          LD_PRELOAD=./build/libckpt.so ./your_app
 *
 *   3. Symbol hook (CKPT_AT_SYMBOL): fires at the Nth call to any
 *      dynamically-linked symbol.  Uses INT3 breakpoint patching;
 *      the original bytes are restored so the function runs normally
 *      after the dump.
 *        CKPT_OUTPUT=dump.ckpt CKPT_AT_SYMBOL=my_roi_func \
 *          CKPT_AT_SYMBOL_CALL=1 \
 *          LD_PRELOAD=./build/libckpt.so ./your_app
 *      CKPT_AT_SYMBOL_CALL defaults to 1 (first call).
 *
 *   5. Address and count (CKPT_AT_ADDR=[object]+0xOFFSET:N): fires when the
 *      instruction at OFFSET of the object (empty = the executable) is about
 *      to execute for the Nth time, adding up all threads. It is the way to
 *      dump after a number of instructions where perf is not allowed:
 *      tools/insts2addr finds the pair (OFFSET, N) with a software counter.
 *        CKPT_OUTPUT=dump.ckpt CKPT_AT_ADDR=+0x1a2b:350 \
 *          LD_PRELOAD=./build/libckpt.so ./your_app
 *
 *   4. Instruction count (CKPT_AFTER_INSTS user-space instructions retired by
 *      the main thread since the library is loaded): a perf_event counter that
 *      sends SIGUSR1 to that thread on overflow. Needs perf_event_paranoid <= 2.
 *      The count read at the dump is logged (the overflow has some skid).
 *        CKPT_OUTPUT=dump.ckpt CKPT_AFTER_INSTS=5000000000 \
 *          LD_PRELOAD=./build/libckpt.so ./your_app
 *
 * Compilation (handled by Makefile):
 *   gcc -O2 -shared -fPIC -o build/libckpt.so src/libckpt.c \
 *       build/dumper_pic.o build/dumper_asm_pic.o -Isrc -ldl -lpthread
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <stdatomic.h>
#include <ucontext.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <linux/perf_event.h>
#include "checkpoint.h"
#define CKPT_LOG_COMPONENT "libckpt"   /* prefix of every CKPT_* message */
#include "dumper.h"

/* ------------------------------------------------------------------ */
/*  Forward declarations from dumper.c                                  */
/* ------------------------------------------------------------------ */
int ckpt_dump_impl(const char *path, ckpt_regs_t *regs);

/* ------------------------------------------------------------------ */
/*  Global state                                                        */
/* ------------------------------------------------------------------ */
static atomic_int  g_dumped      = 0;   /* 1 once a dump has been taken */
static const char *g_output_path = NULL;
static uint64_t    g_after_ns    = 0;   /* 0 = disabled */
static uint64_t    g_after_insts = 0;   /* 0 = disabled */
static int         g_insts_fd    = -1;  /* perf counter of CKPT_AFTER_INSTS */

/* --- Symbol-hook state -------------------------------------------- */
static char    g_sym_name[256]  = {0};  /* CKPT_AT_SYMBOL value       */
static void   *g_sym_addr       = NULL; /* resolved address            */
static uint8_t g_sym_orig[16]   = {0};  /* original code (byte 0 becomes INT3) */
static atomic_ulong g_sym_call_count = 0; /* how many times hook fired */
static uint64_t g_sym_target_call = 1;  /* CKPT_AT_SYMBOL_CALL value   */
static const char *g_at_addr    = NULL; /* CKPT_AT_ADDR value          */

/* ------------------------------------------------------------------ */
/*  Helpers: make a page (un)writable                                   */
/* ------------------------------------------------------------------ */
static void page_set_writable(void *addr, int writable)
{
    uintptr_t page = (uintptr_t)addr & ~(uintptr_t)(getpagesize() - 1);
    int prot = PROT_READ | PROT_EXEC | (writable ? PROT_WRITE : 0);
    if (mprotect((void *)page, getpagesize(), prot) != 0)
        CKPT_ERROR("mprotect: %s", strerror(errno));
}

/* ------------------------------------------------------------------ */
/*  Core: fill ckpt_regs_t from kernel ucontext and dump               */
/* ------------------------------------------------------------------ */
static void do_dump_from_ucontext(ucontext_t *uc)
{
    if (atomic_exchange(&g_dumped, 1) != 0) return; /* already dumped */

    /* Read and close the counter first: its descriptor is not part of the
     * program and must not be seen by the dumper. */
    if (g_insts_fd >= 0) {
        uint64_t count = 0;
        ioctl(g_insts_fd, PERF_EVENT_IOC_DISABLE, 0);
        if (read(g_insts_fd, &count, sizeof(count)) == sizeof(count))
            CKPT_INFO("Instructions at dump: %lu (requested %lu)",
                      (unsigned long)count, (unsigned long)g_after_insts);
        close(g_insts_fd);
        g_insts_fd = -1;
    }

    ckpt_regs_t regs;
    ckpt_regs_from_ucontext(&regs, uc);

    /* We are inside a signal handler: only async-signal-safe logging */
    CKPT_INFO("Dumping checkpoint to: %s", g_output_path);
    CKPT_INFO("RIP=0x%lx  RSP=0x%lx", regs.rip, regs.rsp);

    int rc = ckpt_dump_impl(g_output_path, &regs);
    if (rc != 0) {
        CKPT_ERROR("ckpt_dump_impl returned %d", rc);
        _exit(1);
    } else {
        CKPT_INFO("Done! Resuming application.");
        return;
    }
}

/* ------------------------------------------------------------------ */
/*  SIGUSR1 handler                                                     */
/* ------------------------------------------------------------------ */
static void sigusr1_handler(int sig, siginfo_t *info, void *ctx)
{
    (void)sig; (void)info;
    int local_errno = errno;
    do_dump_from_ucontext((ucontext_t *)ctx);
    errno = local_errno;
}

/* ------------------------------------------------------------------ */
/*  Emulation of the instruction under the INT3                         */
/*                                                                      */
/*  Putting the original byte back to step over it would open a window  */
/*  in which other threads run through without being counted, and costs */
/*  a second trap. Instead the handler does what the instruction does.  */
/*  Covers what starts a function or ends a basic block: endbr64, push, */
/*  nop, direct jumps and calls, ret.                                   */
/* ------------------------------------------------------------------ */
static int cond_true(unsigned cc, uint64_t fl)
{
    int cf = fl & 1, pf = (fl >> 2) & 1, zf = (fl >> 6) & 1, sf = (fl >> 7) & 1, of = (fl >> 11) & 1, t;
    switch (cc >> 1) {
        case 0:  t = of; break;
        case 1:  t = cf; break;
        case 2:  t = zf; break;
        case 3:  t = cf | zf; break;
        case 4:  t = sf; break;
        case 5:  t = pf; break;
        case 6:  t = sf != of; break;
        default: t = zf | (sf != of); break;
    }
    return (cc & 1) ? !t : t;
}

/* Execute the instruction b (original bytes) that lives at pc on the state g.
 * Returns 0, touching nothing, if it is not one of the supported ones.
 * g = NULL only asks whether it is supported. */
static int emulate(const uint8_t *b, uint64_t pc, greg_t *g)
{
    static const int regs[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                  REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15 };
    enum { NOP, PUSH, JCC, JMP, CALL, RET } op;
    unsigned len, arg = 0;
    int64_t rel = 0;
    int32_t r32;
    if (b[0] == 0xf3 && b[1] == 0x0f && b[2] == 0x1e && b[3] == 0xfa) { op = NOP; len = 4; }      /* endbr64 */
    else if (b[0] == 0x90) { op = NOP; len = 1; }
    else if (b[0] >= 0x50 && b[0] <= 0x57) { op = PUSH; len = 1; arg = b[0] - 0x50; }
    else if (b[0] == 0x41 && b[1] >= 0x50 && b[1] <= 0x57) { op = PUSH; len = 2; arg = 8 + b[1] - 0x50; }
    else if (b[0] >= 0x70 && b[0] <= 0x7f) { op = JCC; len = 2; arg = b[0] & 15; rel = (int8_t)b[1]; }
    else if (b[0] == 0x0f && b[1] >= 0x80 && b[1] <= 0x8f) { op = JCC; len = 6; arg = b[1] & 15; memcpy(&r32, b + 2, 4); rel = r32; }
    else if (b[0] == 0xeb) { op = JMP; len = 2; rel = (int8_t)b[1]; }
    else if (b[0] == 0xe9) { op = JMP; len = 5; memcpy(&r32, b + 1, 4); rel = r32; }
    else if (b[0] == 0xe8) { op = CALL; len = 5; memcpy(&r32, b + 1, 4); rel = r32; }
    else if (b[0] == 0xc3) { op = RET; len = 1; }
    else if (b[0] == 0xf3 && b[1] == 0xc3) { op = RET; len = 2; }
    else return 0;
    if (!g) return 1;

    uint64_t next = pc + len;
    /* The signal frame is below the 128-byte red zone: writing at rsp-8 is safe */
    if (op == PUSH || op == CALL) {
        uint64_t v = op == CALL ? next : (uint64_t)g[regs[arg]];
        g[REG_RSP] -= 8;
        *(uint64_t *)(uintptr_t)g[REG_RSP] = v;
    }
    if (op == JMP || op == CALL || (op == JCC && cond_true(arg, (uint64_t)g[REG_EFL]))) next += (uint64_t)rel;
    if (op == RET) {
        next = *(uint64_t *)(uintptr_t)g[REG_RSP];
        g[REG_RSP] += 8;
    }
    g[REG_RIP] = (greg_t)next;
    return 1;
}

static void set_code_byte(uint8_t v)
{
    page_set_writable(g_sym_addr, 1);
    *(volatile uint8_t *)g_sym_addr = v;
    page_set_writable(g_sym_addr, 0);
}

/* ------------------------------------------------------------------ */
/*  SIGTRAP handler -- fired by INT3 at the hooked symbol               */
/*                                                                      */
/*  INT3 is a 1-byte instruction (0xCC).  When it executes, the CPU    */
/*  pushes RIP pointing to the NEXT byte, so we subtract 1 to get the  */
/*  true start of the hooked function.                                  */
/*                                                                      */
/*  On each call (from any thread):                                     */
/*    - increment call counter                                           */
/*    - if counter == target: restore the original byte, dump and        */
/*      continue (the code runs normally after the handler returns)     */
/*    - otherwise: emulate the instruction and continue. If it cannot be */
/*      emulated, step over it and re-arm (see below)                   */
/* ------------------------------------------------------------------ */
static void sigtrap_handler(int sig, siginfo_t *info, void *ctx)
{
    (void)sig; (void)info;
    ucontext_t *uc = (ucontext_t *)ctx;

    /* RIP after INT3 points one byte past the breakpoint */
    uintptr_t bp_addr = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP] - 1;

    if ((void *)bp_addr != g_sym_addr) {
        /* Not our breakpoint -- let default handler take it */
        CKPT_FATAL("SIGTRAP at unexpected addr 0x%lx, re-raising with the default action",
                 (unsigned long)bp_addr);
        struct sigaction dfl = { .sa_handler = SIG_DFL };
        sigaction(SIGTRAP, &dfl, NULL);
        raise(SIGTRAP);
        return;
    }

    uint64_t call_no = atomic_fetch_add(&g_sym_call_count, 1) + 1;
    if (call_no != g_sym_target_call && emulate(g_sym_orig, bp_addr, uc->uc_mcontext.gregs))
        return;

    /* Rewind RIP back to the hooked instruction, with its original byte */
    set_code_byte(g_sym_orig[0]);
    uc->uc_mcontext.gregs[REG_RIP] = (greg_t)bp_addr;

    if (call_no < g_sym_target_call) {
        /* Not yet the target call -- re-arm breakpoint after single-step.
         * We use TF (Trap Flag, bit 8 of RFLAGS) to single-step over the
         * first instruction, then reinstall INT3 in the SIGTRAP that fires. */
        uc->uc_mcontext.gregs[REG_EFL] |= (1 << 8); /* set TF */
        return;
    }
    if (call_no > g_sym_target_call) return;    /* another thread is dumping */

    CKPT_INFO("'%s' reached %lu times", g_sym_name, (unsigned long)call_no);
    /* This IS the target call -- dump checkpoint */
    do_dump_from_ucontext(uc);
    /* Return: kernel restores regs from ucontext, execution continues at
     * the original function (original byte already restored above). */
}

/* ------------------------------------------------------------------ */
/*  Single-step SIGTRAP re-arm handler                                  */
/*  After TF fires we reinstall INT3 and clear TF.                      */
/* ------------------------------------------------------------------ */
static __thread int g_rearm_pending __attribute__((tls_model("initial-exec"))) = 0;

static void sigtrap_rearm_or_hook(int sig, siginfo_t *info, void *ctx)
{
    ucontext_t *uc = (ucontext_t *)ctx;
    int local_errno = errno;
    if (g_rearm_pending) {
        /* We're here because of TF single-step -- reinstall INT3 */
        g_rearm_pending = 0;
        uc->uc_mcontext.gregs[REG_EFL] &= ~(greg_t)(1 << 8); /* clear TF */

        if (atomic_load(&g_sym_call_count) < g_sym_target_call) set_code_byte(0xCC);
        errno = local_errno;
        return;
    }

    /* Normal breakpoint hit */
    sigtrap_handler(sig, info, ctx);
    errno = local_errno;
    /* If TF was set by sigtrap_handler (not-yet-target call), mark rearm */
    if (uc->uc_mcontext.gregs[REG_EFL] & (1 << 8))
        g_rearm_pending = 1;
}

/* ------------------------------------------------------------------ */
/*  Symbol resolution: dlsym first, then in-process ELF symtab parser  */
/* ------------------------------------------------------------------ */
#include <link.h>
#include <elf.h>
#include <sys/stat.h>

/*
 * elf_find_symbol: mmap the ELF file and walk its .symtab section
 * to find the symbol's value (VA offset for PIE, absolute for non-PIE).
 * Returns the symbol's runtime address, or NULL if not found.
 */
static void *elf_find_symbol(const char *exe_path, const char *name)
{
    int fd = open(exe_path, O_RDONLY);
    if (fd < 0) return NULL;

    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return NULL; }

    void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) return NULL;

    void *result = NULL;

    Elf64_Ehdr *ehdr = (Elf64_Ehdr *)map;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0) goto done;

    Elf64_Shdr *shdrs  = (Elf64_Shdr *)((char *)map + ehdr->e_shoff);
    Elf64_Shdr *shstrtab_hdr = &shdrs[ehdr->e_shstrndx];
    const char *shstrtab = (const char *)map + shstrtab_hdr->sh_offset;

    Elf64_Shdr *symtab_hdr  = NULL;
    Elf64_Shdr *strtab_hdr  = NULL;

    for (int i = 0; i < ehdr->e_shnum; i++) {
        const char *sname = shstrtab + shdrs[i].sh_name;
        if (shdrs[i].sh_type == SHT_SYMTAB && strcmp(sname, ".symtab") == 0)
            symtab_hdr = &shdrs[i];
        if (shdrs[i].sh_type == SHT_STRTAB && strcmp(sname, ".strtab") == 0)
            strtab_hdr = &shdrs[i];
    }

    if (!symtab_hdr || !strtab_hdr) goto done;

    Elf64_Sym  *syms    = (Elf64_Sym  *)((char *)map + symtab_hdr->sh_offset);
    const char *strtab  = (const char *)((char *)map + strtab_hdr->sh_offset);
    size_t      nsyms   = symtab_hdr->sh_size / sizeof(Elf64_Sym);

    /* Get load base and compute slide from ELF LOAD segment p_vaddr */
    uintptr_t load_base = 0;
    {
        FILE *fm = fopen("/proc/self/maps", "r");
        if (fm) {
            char line[512];
            while (fgets(line, sizeof(line), fm)) {
                if (strstr(line, exe_path) && strstr(line, "r-xp")) {
                    sscanf(line, "%lx", &load_base);
                    break;
                }
            }
            fclose(fm);
        }
    }

    /* Find the executable PT_LOAD segment's p_vaddr to compute the slide.
     * We look for PF_X (execute bit) -- that's the text segment.
     * slide = load_base - p_vaddr
     * runtime_addr = sym.st_value + slide
     */
    uintptr_t slide = 0;
    if (load_base > 0) {
        Elf64_Phdr *phdrs = (Elf64_Phdr *)((char *)map + ehdr->e_phoff);
        uintptr_t text_vaddr = 0;
        int found = 0;
        for (int i = 0; i < ehdr->e_phnum; i++) {
            if (phdrs[i].p_type == PT_LOAD && (phdrs[i].p_flags & 0x1 /*PF_X*/)) {
                text_vaddr = (uintptr_t)phdrs[i].p_vaddr;
                found = 1;
                break;
            }
        }
        if (!found) {
            /* Fallback: use first PT_LOAD */
            for (int i = 0; i < ehdr->e_phnum; i++) {
                if (phdrs[i].p_type == PT_LOAD) {
                    text_vaddr = (uintptr_t)phdrs[i].p_vaddr;
                    break;
                }
            }
        }
        /* For the text segment in a PIE binary the slide is:
         * actual_text_base - text_vaddr
         * load_base comes from the /proc/self/maps r-xp line, which is page
         * aligned, so p_vaddr has to be rounded down to its page too. */
        slide = load_base - (text_vaddr & ~(uintptr_t)(getpagesize() - 1));
    }

    for (size_t i = 0; i < nsyms; i++) {
        if (syms[i].st_value == 0) continue;
        if (ELF64_ST_TYPE(syms[i].st_info) != STT_FUNC &&
            ELF64_ST_TYPE(syms[i].st_info) != STT_NOTYPE) continue;
        const char *sname = strtab + syms[i].st_name;
        if (strcmp(sname, name) == 0) {
            uintptr_t val  = (uintptr_t)syms[i].st_value;
            uintptr_t addr = val + slide;
            CKPT_INFO("Found '%s' via ELF symtab: val=0x%lx slide=0x%lx -> %p",
                    name, val, slide, (void *)addr);
            result = (void *)addr;
            break;
        }
    }

done:
    munmap(map, (size_t)st.st_size);
    return result;
}

static void *resolve_symbol(const char *name)
{
    /* Try 1: normal dlsym across all loaded objects */
    void *addr = dlsym(RTLD_DEFAULT, name);
    if (addr) return addr;

    /* Try 2: explicitly open the main executable's dynsym */
    char exe_path[512] = {0};
    ssize_t n = readlink("/proc/self/exe", exe_path, sizeof(exe_path) - 1);
    if (n > 0) {
        void *h = dlopen(exe_path, RTLD_NOW | RTLD_NOLOAD);
        if (!h) h = dlopen(exe_path, RTLD_NOW | RTLD_GLOBAL);
        if (h) {
            addr = dlsym(h, name);
            if (addr) return addr;
        }

        /* Try 3: parse .symtab directly (catches non-exported/static symbols)
         * NOTE: we do this in-process with mmap -- no fork, no popen. */
        addr = elf_find_symbol(exe_path, name);
        if (addr) return addr;
    }

    return NULL;
}

/* ------------------------------------------------------------------ */
/*  Install INT3 breakpoint at the resolved symbol address              */
/* ------------------------------------------------------------------ */
/* Address of offset `off` inside the executable segment of `object` (path
 * ending; "" = the executable, always the first one listed). NULL if none. */
struct obj_query { const char *object; uint64_t off; void *addr; int index; };
static int find_object(struct dl_phdr_info *info, size_t size, void *data)
{
    (void)size;
    struct obj_query *q = data;
    int first = q->index++ == 0;
    size_t ln = strlen(info->dlpi_name), lo = strlen(q->object);
    if (lo == 0 ? !first : (ln < lo || strcmp(info->dlpi_name + ln - lo, q->object) != 0)) return 0;
    for (int i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type == PT_LOAD && (ph->p_flags & PF_X) &&
            q->off >= ph->p_vaddr && q->off < ph->p_vaddr + ph->p_filesz)
            q->addr = (void *)(info->dlpi_addr + q->off);
    }
    return 1;
}

/* CKPT_AT_ADDR=[object]+0xOFFSET:N, OFFSET = ELF virtual address (what objdump
 * shows). Fatal if wrong: it was asked for and would never fire. */
static void parse_at_addr(void)
{
    static char object[512];
    const char *plus = strrchr(g_at_addr, '+');
    char *end = NULL;
    struct obj_query q = { object, 0, NULL, 0 };
    if (plus && (size_t)(plus - g_at_addr) < sizeof(object)) {
        memcpy(object, g_at_addr, (size_t)(plus - g_at_addr));
        q.off = strtoull(plus + 1, &end, 16);
        if (end != plus + 1 && *end == ':') g_sym_target_call = strtoull(end + 1, &end, 10);
        else end = NULL;
    }
    if (!end || *end || g_sym_target_call < 1) {
        CKPT_FATAL("CKPT_AT_ADDR=%s: expected [object]+0xOFFSET:N", g_at_addr);
        _exit(1);
    }
    dl_iterate_phdr(find_object, &q);
    if (!q.addr) {
        CKPT_FATAL("CKPT_AT_ADDR=%s: not in the code of that object", g_at_addr);
        _exit(1);
    }
    g_sym_addr = q.addr;
    strncpy(g_sym_name, g_at_addr, sizeof(g_sym_name) - 1);
}

static void install_symbol_hook(void)
{
    if (g_at_addr) parse_at_addr();
    else g_sym_addr = resolve_symbol(g_sym_name);
    if (!g_sym_addr) {
        CKPT_WARN("symbol '%s' not found", g_sym_name);
        return;
    }

    CKPT_INFO("Hooking '%s' @ %p (will fire on call #%lu)",
            g_sym_name, g_sym_addr, (unsigned long)g_sym_target_call);

    /* Save the original code */
    size_t in_page = (size_t)getpagesize() - ((uintptr_t)g_sym_addr & (uintptr_t)(getpagesize() - 1));
    memcpy(g_sym_orig, g_sym_addr, in_page < sizeof(g_sym_orig) ? in_page : sizeof(g_sym_orig));
    if (!emulate(g_sym_orig, 0, NULL) && g_sym_target_call > 1)
        CKPT_WARN("the instruction at %p is single-stepped: with several threads some executions may not be counted",
                  g_sym_addr);

    /* Install SIGTRAP handler */
    struct sigaction sa = {0};
    sa.sa_flags     = SA_SIGINFO | SA_RESTART;
    sa.sa_sigaction = sigtrap_rearm_or_hook;
    sigfillset(&sa.sa_mask);     /* another dump must not stop a thread inside the handler */
    sigaction(SIGTRAP, &sa, NULL);

    set_code_byte(0xCC);

    CKPT_INFO("INT3 installed at %p (orig byte=0x%02x)",
            g_sym_addr, g_sym_orig[0]);
}

/* ------------------------------------------------------------------ */
/*  Timer: raise SIGUSR1 after CKPT_AFTER_NS nanoseconds               */
/* ------------------------------------------------------------------ */

/* arm_dump_timer: arma un temporizador POSIX de un solo disparo que envia SIGUSR1
 *   al hilo actual pasados `ns` nanosegundos (CLOCK_MONOTONIC, relativo).
 *   ns:       > 0 (un it_value a cero desarmaria el temporizador).
 *   tid_out:  recibe el TID del kernel del hilo al que se enviara la senal.
 *   Devuelve: 0 si ok; -1 si falla, con errno valido de timer_create/settime
 *             y la causa ya registrada con ckpt_log.
 */
static int arm_dump_timer(uint64_t ns, pid_t *tid_out){
    pid_t tid = gettid();
    struct sigevent sev = {0};
    sev.sigev_notify = SIGEV_THREAD_ID;
    sev.sigev_signo = SIGUSR1;
    sev.sigev_value.sival_int = 0;
    sev._sigev_un._tid = tid;

    timer_t timerid;
    if (timer_create(CLOCK_MONOTONIC, &sev, &timerid) != 0) {
        int err = errno;                 /* copiar antes de llamar a nada mas */
        CKPT_ERROR("timer_create: errno=%d (%s)", err, strerror(err));
        errno = err;
        return -1;
    }

    struct itimerspec its = {0};
    its.it_value.tv_sec = ns / 1000000000ULL;
    its.it_value.tv_nsec = ns % 1000000000ULL;

    if (timer_settime(timerid, 0, &its, NULL) != 0) {
        int err = errno;                 /* antes de timer_delete, que puede pisarlo */
        timer_delete(timerid);
        CKPT_ERROR("timer_settime: errno=%d (%s)", err, strerror(err));
        errno = err;
        return -1;
    }
    *tid_out = tid;
    return 0;
}
/* ------------------------------------------------------------------ */
/*  Instruction counter: raise SIGUSR1 after CKPT_AFTER_INSTS          */
/* ------------------------------------------------------------------ */

/* arm_dump_counter: one-shot overflow of a user-space instruction counter of the
 *   current thread. Returns 0 if ok; -1 with the cause already logged.
 */
static int arm_dump_counter(uint64_t insts)
{
    struct perf_event_attr attr = {0};
    attr.size           = sizeof(attr);
    attr.type           = PERF_TYPE_HARDWARE;
    attr.config         = PERF_COUNT_HW_INSTRUCTIONS;
    attr.sample_period  = insts;
    attr.disabled       = 1;
    attr.pinned         = 1;
    attr.exclude_kernel = 1;
    attr.exclude_hv     = 1;
    attr.wakeup_events  = 1;

    int fd = (int)syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
    if (fd < 0) {
        CKPT_ERROR("perf_event_open: errno=%d (%s); is perf_event_paranoid <= 2?",
                   errno, strerror(errno));
        return -1;
    }
    /* Out of the low range, so the program gets the same descriptor numbers */
    int high = fcntl(fd, F_DUPFD_CLOEXEC, 900);
    if (high >= 0) { close(fd); fd = high; }

    struct f_owner_ex owner = { .type = F_OWNER_TID, .pid = gettid() };
    if (fcntl(fd, F_SETOWN_EX, &owner) != 0 ||
        fcntl(fd, F_SETSIG, SIGUSR1) != 0 ||
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_ASYNC) != 0) {
        CKPT_ERROR("fcntl on the perf counter: errno=%d (%s)", errno, strerror(errno));
        close(fd);
        return -1;
    }
    g_insts_fd = fd;
    if (ioctl(fd, PERF_EVENT_IOC_RESET, 0) != 0 || ioctl(fd, PERF_EVENT_IOC_REFRESH, 1) != 0) {
        CKPT_ERROR("ioctl on the perf counter: errno=%d (%s)", errno, strerror(errno));
        g_insts_fd = -1;
        close(fd);
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/*  Constructor: runs when the .so is loaded by the dynamic linker     */
/* ------------------------------------------------------------------ */
__attribute__((constructor))
static void libckpt_init(void)
{
    /* CRITICAL: remove ourselves from the environment immediately so that
     * no child process (shells, nm, make, etc.) inherits LD_PRELOAD and
     * causes a fork bomb by re-loading libckpt.so recursively. */
    unsetenv("LD_PRELOAD");

    extern char *program_invocation_short_name;

    g_output_path = getenv("CKPT_OUTPUT");
    if (!g_output_path) {
        static char dynamic_path[256];
        snprintf(dynamic_path, sizeof(dynamic_path), "dump_%s.ckpt", program_invocation_short_name);
        g_output_path = dynamic_path;
    }

    const char *after_str = getenv("CKPT_AFTER_NS");
    if (after_str) g_after_ns = (uint64_t)strtoull(after_str, NULL, 10);

    const char *insts_str = getenv("CKPT_AFTER_INSTS");
    if (insts_str) g_after_insts = (uint64_t)strtoull(insts_str, NULL, 10);

    const char *sym_str = getenv("CKPT_AT_SYMBOL");
    if (sym_str) {
        strncpy(g_sym_name, sym_str, sizeof(g_sym_name) - 1);
        const char *call_str = getenv("CKPT_AT_SYMBOL_CALL");
        long n = call_str ? strtol(call_str, NULL, 10) : 1;
        g_sym_target_call = n < 1 ? 1 : (uint64_t)n;
    }

    g_at_addr = getenv("CKPT_AT_ADDR");

    /* Install SIGUSR1 handler (always available) */
    struct sigaction sa = {0};
    sa.sa_flags     = SA_SIGINFO | SA_RESTART;
    sa.sa_sigaction = sigusr1_handler;
    sigfillset(&sa.sa_mask);     /* another dump must not stop a thread inside the handler */
    sigaction(SIGUSR1, &sa, NULL);

    CKPT_INFO("Initialized. Output=%s  AfterNs=%lu  Symbol=%s(call#%lu)",
            g_output_path, (unsigned long)g_after_ns,
            g_sym_name[0] ? g_sym_name : "(none)", (unsigned long)g_sym_target_call);
    CKPT_INFO("PID=%d  send SIGUSR1 to trigger manually.",
            (int)getpid());

    /* Install symbol hook if requested */
    if (g_sym_name[0] || g_at_addr)
        install_symbol_hook();

    /* Arm the one-shot POSIX timer if requested */
    if (g_after_ns > 0) {
        pid_t tid;
        if (arm_dump_timer(g_after_ns, &tid) != 0) {
            /* arm_dump_timer ya ha logueado que llamada fallo y por que */
            CKPT_FATAL("CKPT_AFTER_NS=%lu requested but the timer could not be armed, exiting",
                       (unsigned long)g_after_ns);
            _exit(1);
        }
        CKPT_INFO("Timer armed (%lu ns, tid %d).",
                 (unsigned long)g_after_ns, (int)tid);
    }

    /* Last, so that the constructor itself is not counted */
    if (g_after_insts > 0) {
        CKPT_INFO("Counter armed (%lu instructions).", (unsigned long)g_after_insts);
        if (arm_dump_counter(g_after_insts) != 0) {
            CKPT_FATAL("CKPT_AFTER_INSTS=%lu requested but the counter could not be armed, exiting",
                       (unsigned long)g_after_insts);
            _exit(1);
        }
    }
}
