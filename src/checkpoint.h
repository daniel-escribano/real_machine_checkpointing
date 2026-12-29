/**
 * checkpoint.h - Shared protocol between the target application
 *                and the custom loader (checkpoint/restore PoC)
 *
 * Context: gem5 SE mode, x86-64, one or more threads, ASLR off
 * Strategy: Option 2 - Raw memory dump + custom loader
 *
 * The dump file layout is:
 *   [ckpt_header_t]
 *   [N x ckpt_region_t]   (region descriptors, N == header.num_regions)
 *   [M x ckpt_fd_t]       (open file descriptors, M == header.num_fds)
 *   [raw bytes for each region, in order]
 *   [T x ckpt_thread_t]   (T == header.num_threads, at header.threads_offset)
 *
 * header.regs is always the main thread (tid == pid). The other threads, if
 * any, are the T entries of the last block. A checkpoint with T > 0 has
 * version 3, so that a reader that would silently drop them rejects it;
 * one-thread checkpoints stay version 2, with the same layout as before.
 */

#ifndef CHECKPOINT_H
#define CHECKPOINT_H

#include <stdint.h>
#include <sys/types.h>

/* ------------------------------------------------------------------ */
/*  Magic + version                                                      */
/* ------------------------------------------------------------------ */
#define CKPT_MAGIC   0x474D35434B505400ULL  /* "GM5CKPT\0" */
/* v2: added the FD block (num_fds) and the FPU state (fpregs) */
#define CKPT_VERSION 2
/* v3: v2 plus the thread block (num_threads > 0) */
#define CKPT_VERSION_MT 3

/* ------------------------------------------------------------------ */
/*  x86-64 general-purpose + special registers                          */
/* ------------------------------------------------------------------ */
typedef struct {
    /* General purpose */
    uint64_t rax, rbx, rcx, rdx;
    uint64_t rsi, rdi, rbp, rsp;
    uint64_t r8,  r9,  r10, r11;
    uint64_t r12, r13, r14, r15;
    /* Control */
    uint64_t rip;
    uint64_t rflags;
    /* Segment selectors (values at checkpoint time) */
    uint64_t cs, ss, ds, es, fs, gs;
    /* FS/GS base (TLS) */
    uint64_t fs_base, gs_base;
    /* FPU / Vector registers (XMM/YMM) */
    uint32_t fpregs_size;
    uint8_t fpregs[4096] __attribute__((aligned(64)));
} ckpt_regs_t;

/* ------------------------------------------------------------------ */
/*  Description of one contiguous virtual-memory region                 */
/* ------------------------------------------------------------------ */
#define CKPT_PROT_R  0x01
#define CKPT_PROT_W  0x02
#define CKPT_PROT_X  0x04

#define CKPT_FLAG_ANONYMOUS  0x01   /* not backed by a file */
#define CKPT_FLAG_STACK      0x02   /* this is the stack region */
#define CKPT_FLAG_HEAP       0x04
#define CKPT_FLAG_TEXT       0x08   /* .text/.rodata - usually skip payload */
#define CKPT_FLAG_DATA       0x10   /* .data/.bss */
#define CKPT_FLAG_SKIP       0x80   /* loader should mmap but NOT overwrite */

typedef struct {
    uint64_t start;       /* region start VA */
    uint64_t end;         /* region end VA   (exclusive) */
    uint32_t prot;        /* CKPT_PROT_* bitmask */
    uint32_t flags;       /* CKPT_FLAG_* bitmask */
    uint64_t file_offset; /* offset into the dump file where raw bytes start */
    uint64_t data_size;   /* number of raw bytes stored (may == 0 for SKIP)  */
    char     name[64];    /* /proc/maps name field, for diagnostics */
} ckpt_region_t;

/* ------------------------------------------------------------------ */
/*  Description of an open file descriptor                              */
/* ------------------------------------------------------------------ */
/* Pseudo-descriptor (fd == CKPT_FD_CWD) holding the working directory, so
 * that relative paths opened during the ROI resolve like on the host. */
#define CKPT_FD_CWD (-100)

typedef struct {
    int fd;               /* Original file descriptor number (or CKPT_FD_CWD) */
    int flags;            /* Open flags (O_RDONLY, O_WRONLY, etc.) */
    off_t offset;         /* Current read/write head position */
    char path[256];       /* Absolute path to the file */
} ckpt_fd_t;

/* ------------------------------------------------------------------ */
/*  Top-level file header                                               */
/* ------------------------------------------------------------------ */
typedef struct {
    uint64_t     magic;
    uint32_t     version;
    uint32_t     num_regions;
    uint32_t     num_fds;        /* Number of open file descriptors */
    ckpt_regs_t  regs;           /* CPU state at ROI entry */
    uint64_t     roi_entry_rip;  /* RIP we want to jump to after restore */
    uint64_t     stack_va;       /* the stack VA we saved (for the loader) */
    uint64_t     brk;            /* program break, 0 = not recorded (gem5
                                    then uses the end of the [heap]) */
    uint32_t     num_threads;    /* threads besides the main one (0 in v2) */
    int32_t      main_tid;       /* host tid of the main thread, v3 only */
    uint64_t     threads_offset; /* file offset of the thread block, v3 only */
    uint64_t     main_clear_tid; /* clear_child_tid of the main thread, v3 only */
    uint8_t      padding[8];     /* reserved, must be zero */
} ckpt_header_t;

/* ------------------------------------------------------------------ */
/*  One thread besides the main one                                     */
/*                                                                      */
/*  A thread stopped inside a restartable syscall (futex wait of a      */
/*  mutex, condition variable or join) has rip AT the syscall           */
/*  instruction and the syscall number in rax: resuming it re-issues    */
/*  the wait, so no kernel futex queue has to be saved.                 */
/* ------------------------------------------------------------------ */
typedef struct {
    int32_t      tid;            /* host tid (diagnostic) */
    uint32_t     reserved;
    uint64_t     clear_tid;      /* clear_child_tid: zeroed and futex-woken
                                    when the thread exits (pthread_join) */
    uint8_t      padding[48];
    ckpt_regs_t  regs;
} ckpt_thread_t;

/* gem5 (src/sim/rmc_checkpoint.hh) reads and writes this same layout */
_Static_assert(sizeof(ckpt_header_t) == 4480, "ckpt_header_t layout changed");
_Static_assert(sizeof(ckpt_thread_t) == 4416, "ckpt_thread_t layout changed");

/* ------------------------------------------------------------------ */
/*  Convenience: offsets for regions and fds                          */
/* ------------------------------------------------------------------ */
#define CKPT_REGIONS_OFFSET  (sizeof(ckpt_header_t))
#define CKPT_FDS_OFFSET(num_regions) (CKPT_REGIONS_OFFSET + (num_regions)*sizeof(ckpt_region_t))
#define CKPT_DATA_OFFSET(num_regions, num_fds) (CKPT_FDS_OFFSET(num_regions) + (num_fds)*sizeof(ckpt_fd_t))

#endif /* CHECKPOINT_H */
