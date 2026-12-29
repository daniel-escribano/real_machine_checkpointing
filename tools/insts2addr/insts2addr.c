/* insts2addr.c - DynamoRIO client: which (address, count) of the executable is
 * reached after N instructions of the program, adding up all its threads.
 *
 * libckpt.so then dumps there natively (CKPT_AT_ADDR), without perf or
 * privileges. Counting is done by software, so it is exact and works wherever
 * the program runs, but slowly. Use tools/insts2addr/insts2addr.sh.
 *
 * Client options: <N> <max_hits> <max_drift> <result file>
 *
 * Every basic block of the executable has at most one marker: its first
 * instruction that libckpt can emulate (keep supported() equal to emulate() in
 * src/libckpt.c). Past N instructions, the first marker that has run at most
 * max_hits times is chosen: each of its runs costs a signal in the dump. If
 * there is none in max_drift instructions, the least executed one seen.
 */
#include <stdint.h>
#include <string.h>
#include "dr_api.h"
#include "drmgr.h"
#include "drreg.h"
#include "drx.h"
#include "drhashtable.h"

static int64 g_left;                    /* instructions executed - N */
static uint64 g_n, g_max_hits, g_max_drift;
static const char *g_out;
static app_pc g_lo, g_hi, g_bias;
static hashtable_t g_slots;             /* marker pc -> its uint64 counter */
static void *g_mutex;
static struct { app_pc pc; uint64 hits; int64 drift; } g_best;
static bool g_done;

static bool supported(const byte *b)
{
    return (b[0] == 0xf3 && b[1] == 0x0f && b[2] == 0x1e && b[3] == 0xfa) ||
           b[0] == 0x90 || (b[0] >= 0x50 && b[0] <= 0x57) ||
           (b[0] == 0x41 && b[1] >= 0x50 && b[1] <= 0x57) ||
           (b[0] >= 0x70 && b[0] <= 0x7f) || (b[0] == 0x0f && b[1] >= 0x80 && b[1] <= 0x8f) ||
           b[0] == 0xeb || b[0] == 0xe9 || b[0] == 0xe8 || b[0] == 0xc3 || (b[0] == 0xf3 && b[1] == 0xc3);
}

static void write_result(void)
{
    file_t f = dr_open_file(g_out, DR_FILE_WRITE_OVERWRITE);
    DR_ASSERT_MSG(f != INVALID_FILE, "cannot write the result file");
    if (g_best.pc)
        dr_fprintf(f, "ADDR=+0x%lx:%lu\nINSTS=%ld\n", (unsigned long)(g_best.pc - g_bias),
                   (unsigned long)g_best.hits, (long)(g_best.drift + (int64)g_n));
    else
        dr_fprintf(f, "TOTAL=%ld\n", (long)(g_left + (int64)g_n));
    dr_close_file(f);
}

static void at_marker(app_pc pc, uint64 *slot)
{
    dr_mutex_lock(g_mutex);
    uint64 hits = *slot;
    int64 drift = g_left;
    if (!g_done && drift >= 0) {
        if (!g_best.pc || hits < g_best.hits) {
            g_best.pc = pc; g_best.hits = hits; g_best.drift = drift;
        }
        if (g_best.hits <= g_max_hits || (uint64)drift > g_max_drift) {
            g_done = true;
            write_result();
            dr_mutex_unlock(g_mutex);
            dr_exit_process(0);
        }
    }
    dr_mutex_unlock(g_mutex);
}

typedef struct { uint count; app_pc marker; uint64 *slot; } bb_t;

static dr_emit_flags_t analyse(void *dc, void *tag, instrlist_t *bb, bool trace, bool xl, void **user)
{
    bb_t *d = dr_thread_alloc(dc, sizeof(*d));
    memset(d, 0, sizeof(*d));
    for (instr_t *i = instrlist_first_app(bb); i; i = instr_get_next_app(i)) {
        d->count++;
        app_pc pc = instr_get_app_pc(i);
        if (!d->marker && pc >= g_lo && pc < g_hi && supported(pc)) d->marker = pc;
    }
    if (d->marker) {
        drhashtable_lock(&g_slots);
        d->slot = drhashtable_lookup(&g_slots, d->marker);
        if (!d->slot) {
            d->slot = dr_custom_alloc(NULL, DR_ALLOC_CACHE_REACHABLE, sizeof(uint64),
                                      DR_MEMPROT_READ | DR_MEMPROT_WRITE, NULL);
            *d->slot = 0;
            drhashtable_add(&g_slots, d->marker, d->slot);
        }
        drhashtable_unlock(&g_slots);
    }
    *user = d;
    return DR_EMIT_DEFAULT;
}

static dr_emit_flags_t insert(void *dc, void *tag, instrlist_t *bb, instr_t *i, bool trace, bool xl, void *user)
{
    bb_t *d = user;
    if (drmgr_is_first_instr(dc, i))
        drx_insert_counter_update(dc, bb, i, SPILL_SLOT_MAX + 1, &g_left, (int)d->count,
                                  DRX_COUNTER_64BIT | DRX_COUNTER_LOCK);
    if (d->marker && instr_is_app(i) && instr_get_app_pc(i) == d->marker) {
        drx_insert_counter_update(dc, bb, i, SPILL_SLOT_MAX + 1, d->slot, 1,
                                  DRX_COUNTER_64BIT | DRX_COUNTER_LOCK);
        instr_t *skip = INSTR_CREATE_label(dc);
        drreg_reserve_aflags(dc, bb, i);
        instrlist_meta_preinsert(bb, i, INSTR_CREATE_cmp(dc, OPND_CREATE_ABSMEM(&g_left, OPSZ_8), OPND_CREATE_INT8(0)));
        instrlist_meta_preinsert(bb, i, INSTR_CREATE_jcc(dc, OP_jl, opnd_create_instr(skip)));
        dr_insert_clean_call(dc, bb, i, at_marker, false, 2, OPND_CREATE_INTPTR(d->marker), OPND_CREATE_INTPTR(d->slot));
        instrlist_meta_preinsert(bb, i, skip);
        drreg_unreserve_aflags(dc, bb, i);
    }
    if (drmgr_is_last_instr(dc, i)) dr_thread_free(dc, d, sizeof(*d));
    return DR_EMIT_DEFAULT;
}

static void at_exit(void)
{
    if (!g_done) write_result();
    dr_mutex_destroy(g_mutex);
    drx_exit();
    drreg_exit();
    drmgr_exit();
}

DR_EXPORT void dr_client_main(client_id_t id, int argc, const char *argv[])
{
    DR_ASSERT_MSG(argc == 5, "usage: <N> <max_hits> <max_drift> <result file>");
    dr_sscanf(argv[1], "%llu", &g_n);
    dr_sscanf(argv[2], "%llu", &g_max_hits);
    dr_sscanf(argv[3], "%llu", &g_max_drift);
    g_out = argv[4];
    g_left = -(int64)g_n;
    module_data_t *m = dr_get_main_module();
    g_lo = m->start;
    g_hi = m->end;
    g_bias = (app_pc)(m->start - m->preferred_base);
    dr_free_module_data(m);
    drreg_options_t ops = { sizeof(ops), 2, false };
    drmgr_init();
    drreg_init(&ops);
    drx_init();
    g_mutex = dr_mutex_create();
    /* synch = false: analyse() already holds the lock over lookup + add */
    drhashtable_init_ex(&g_slots, 16, HASH_INTPTR, false, false, NULL, NULL, NULL);
    drmgr_register_bb_instrumentation_event(analyse, insert, NULL);
    drmgr_register_exit_event(at_exit);
}
