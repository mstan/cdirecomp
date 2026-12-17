/*
 * debug_server.c — always-on ring buffers + threaded TCP debug surface.
 *
 * The recompiler discipline (and the project's global rules) mandate ALWAYS-ON
 * ring buffers that record every relevant event continuously, queried after the
 * fact — never an arm-trace-then-run probe. This file owns:
 *
 *   - the block-trace ring : every executed block's {PC, full register file},
 *     captured from the per-block hook (glue_check_vblank). This is the trail
 *     that turns "it aborted at $FFFFFFFC" into "here are the 256 blocks that
 *     led there." Dumped on any fault (debug_dump_fault_trail).
 *   - the frame ring       : a per-frame snapshot (grows as the runtime grows).
 *   - a threaded TCP server : answers queries from the rings + live CPU state
 *     while the main thread runs. Native build listens on 4380, oracle on 4381
 *     (+1 convention; see TCP.md).
 *
 * Wire protocol: one command per line, '\n'-terminated. JSON object preferred
 * ({"cmd":"read_mem","addr":1024,"len":64}); a bare token (ping) is accepted for
 * the simplest commands. One single-line JSON response per request.
 */
#include "cdi_runtime.h"
#include "cdi_loader_jobs.h"
#include "cdi_drawing_jobs.h"
#include "cdi_memory_jobs.h"
#include "cdi_service_jobs.h"
#include "cdi_streaming_jobs.h"
#include "cdi_board_jobs.h"
#include "debug_server.h"
#include "diagnostics_server.h"
#include "cdi_frontend.h"
#include "cdi_diagnostics.h"
#include "cdi_mod.h"
#include "cosim_state.h"
#include "cdi_media.h"
#include "cdi_audio.h"
#include "cdi_render_profile.h"
#include "cdi_native.h"
#include "mcd212_video.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>

#if defined(CDI_COSIM) && !CDIRECOMP_DEVELOPMENT
#error "co-simulation (CDI_COSIM) requires CDIRECOMP_DEVELOPMENT=ON"
#endif

/* ====================================================================== */
/*  Every build: fallback accounting                                      */
/* ====================================================================== */
int g_fallback_reason = FB_NONE;
/* Process-lifetime physical total: querying/resetting debug reports or restoring
 * a guest snapshot must not erase work that actually ran. The exit report's
 * native/interpreted share reads it in every build. */
static uint64_t s_interpreted_instructions;
uint64_t debug_interpreted_instructions(void) { return s_interpreted_instructions; }

#if !CDIRECOMP_DEVELOPMENT
/* ====================================================================== */
/*  Player build                                                          */
/* ====================================================================== */
/* No ring is recorded and no listener exists. The instruction-entry hook keeps
 * only its interrupt-delivery role: if an unmasked interrupt is pending,
 * recomp_take_irq() builds the exception frame (resume PC = g_cpu.PC) and
 * longjmps to the trampoline (MC-CDI-007). */
void debug_trace_block(void) {
    if (recomp_pending_irq_mask()) recomp_take_irq();
}

void debug_trace_interp(uint32_t pc) {
    (void)pc;
    s_interpreted_instructions++;
}

/* Without an execution history, report the live machine state at the fault. */
void debug_dump_fault_trail(const char *reason) {
    fprintf(stderr, "\n[fault] %s at PC=$%08X SR=$%04X frame=%llu "
                    "(compiled=%llu interpreted=%llu instructions)\n",
            reason ? reason : "fault", g_cpu.PC, g_cpu.SR,
            (unsigned long long)g_frame_count,
            (unsigned long long)g_native_insn_count,
            (unsigned long long)s_interpreted_instructions);
    for (int i = 0; i < 8; i++)
        fprintf(stderr, "  D%d=$%08X  A%d=$%08X\n", i, g_cpu.D[i], i, g_cpu.A[i]);
    fprintf(stderr, "  USP=$%08X SSP=$%08X; execution history is recorded "
                    "by development builds only\n", g_cpu.USP, g_cpu.SSP);
    fflush(stderr);
}

#else /* CDIRECOMP_DEVELOPMENT */

/* Development-only detail kept out of the public renderer interface. */
void mcd212_video_debug_clut(uint32_t out[256]);

#ifdef _WIN32
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  typedef SOCKET sock_t;
  #define BAD_SOCK INVALID_SOCKET
  #define close_sock closesocket
#else
  #include <sys/socket.h>
  #include <netinet/in.h>
  #include <arpa/inet.h>
  #include <unistd.h>
  #include <pthread.h>
  #include <time.h>
  typedef int sock_t;
  #define BAD_SOCK (-1)
  #define close_sock close
#endif

/* ====================================================================== */
/*  Frame ring (per-frame snapshot)                                       */
/* ====================================================================== */
#define CDI_FRAME_RING_LEN 36000   /* ~10 min @ 60 Hz, matching NES/Genesis */

static char s_cosim_session[65];

void debug_server_set_session(const char *session) {
    snprintf(s_cosim_session, sizeof s_cosim_session, "%s", session ? session : "");
}

typedef struct {
    uint64_t  frame;
    M68KState cpu;
    uint16_t  width;
    uint16_t  height;
    uint64_t  argb_hash;
    uint64_t  host_work_ns, host_wait_ns, host_present_ns, field_period_ns;
    uint64_t  ciap_device_ns, ciap_isr_ns, ciap_overlap_ns;
    uint32_t  ciap_entries, ciap_returns, ciap_depth, cost_errors;
    uint64_t driver_requests[2];
    uint32_t  mcd_count;
    uint64_t  mcd_hash;
    /* TODO MC-CDI-015: MCD212 plane/region regs, CDIC state, IKAT input,
     * a WRAM snapshot, last recomp function name. */
} CdiFrameRecord;

static CdiFrameRecord s_frame_ring[CDI_FRAME_RING_LEN];
static uint32_t s_frame_widx = 0;
static uint32_t s_mcd_count = 0;
static uint64_t s_mcd_hash = 0x14650FB0739D0383ULL;
static atomic_ullong s_pause_at_frame;
static void debug_pause_hold(void);
/* Reached request census for the currently compiled ciapdriv program. This
 * identifies original entries only; it does not install a native service or
 * select HLE from an image hash. Frame bitsets refer to stable table indices. */
static uint64_t s_driver_frame_requests[2];
/* One CPU thread owns these accumulators. Nested waits are excluded once;
 * device work inside an ISR is recorded as overlap, not counted twice. */
static struct {
    uint64_t last, work, wait, present, device, isr, overlap, period;
    uint32_t wait_depth, present_depth, device_depth, depth, entries, returns, errors;
    uint32_t frame_sp[16];
} s_cost;
static uint64_t cost_now(void) {
#ifdef _WIN32
    static LARGE_INTEGER frequency;
    LARGE_INTEGER now;
    if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&now);
    uint64_t f=(uint64_t)frequency.QuadPart,t=(uint64_t)now.QuadPart;
    return (t/f)*UINT64_C(1000000000)+(t%f)*UINT64_C(1000000000)/f;
#else
    struct timespec now;clock_gettime(CLOCK_MONOTONIC,&now);
    return (uint64_t)now.tv_sec*UINT64_C(1000000000)+(uint64_t)now.tv_nsec;
#endif
}
static void cost_flush(void) {
    uint64_t now=cost_now(),elapsed=s_cost.last ? now-s_cost.last : 0;
    s_cost.last=now;
    if(s_cost.wait_depth){s_cost.wait+=elapsed;return;}
    s_cost.work+=elapsed;
    if(s_cost.present_depth)s_cost.present+=elapsed;
    if(s_cost.device_depth)s_cost.device+=elapsed;
    if(s_cost.depth)s_cost.isr+=elapsed;
    if(s_cost.depth && s_cost.device_depth)s_cost.overlap+=elapsed;
}
void debug_cost_start(void){memset(&s_cost,0,sizeof s_cost);s_cost.last=cost_now();}
void debug_cost_period(uint64_t ns){s_cost.period=ns;}
void debug_cost_device_begin(void){cost_flush();s_cost.device_depth++;}
void debug_cost_device_end(void){cost_flush();if(s_cost.device_depth)s_cost.device_depth--;else s_cost.errors++;}
void debug_cost_wait_begin(void){cost_flush();s_cost.wait_depth++;}
void debug_cost_wait_end(void){cost_flush();if(s_cost.wait_depth)s_cost.wait_depth--;else s_cost.errors++;}
void debug_cost_present_begin(void){cost_flush();s_cost.present_depth++;}
void debug_cost_present_end(void){cost_flush();if(s_cost.present_depth)s_cost.present_depth--;else s_cost.errors++;}
void debug_cost_ciap_begin(uint32_t frame_sp) {
    cost_flush();s_cost.entries++;
    if(s_cost.depth>=16){s_cost.errors++;return;}
    s_cost.frame_sp[s_cost.depth++]=frame_sp;
}
static void cost_instruction(uint16_t opcode) {
    /* RTE ENTRY is the common compiled/interpreted observation point. The
     * return instruction's own host work is outside this span. Nested RTEs
     * cannot finish a parent CIAP frame. No extra guest-memory reads. */
    if(s_cost.depth && opcode==0x4e73u &&
       g_cpu.A[7]==s_cost.frame_sp[s_cost.depth-1]) {
        cost_flush();s_cost.depth--;s_cost.returns++;
    }
}
static int s_quit_requested;
int debug_server_quit_requested(void){return s_quit_requested;}

void debug_trace_mcd_event(uint8_t area, uint16_t line, uint32_t word) {
    const uint64_t prime = 0x00000100000001B3ULL;
    const uint8_t bytes[7] = {
        area, (uint8_t)line, (uint8_t)(line >> 8),
        (uint8_t)word, (uint8_t)(word >> 8),
        (uint8_t)(word >> 16), (uint8_t)(word >> 24)
    };
    for (size_t i = 0; i < sizeof bytes; i++) {
        s_mcd_hash ^= bytes[i];
        s_mcd_hash *= prime;
    }
    s_mcd_count++;
}

void debug_ring_capture_frame(void) {
    CdiFrameRecord *r = &s_frame_ring[s_frame_widx % CDI_FRAME_RING_LEN];
    r->frame = g_frame_count;
    r->cpu   = g_cpu;
    r->argb_hash = mcd212_framebuffer_hash(&r->width, &r->height, NULL);
    r->mcd_count = s_mcd_count;
    r->mcd_hash = s_mcd_hash;
    cost_flush();
    r->host_work_ns=s_cost.work;r->host_wait_ns=s_cost.wait;r->host_present_ns=s_cost.present;
    r->field_period_ns=s_cost.period;
    r->ciap_device_ns=s_cost.device;r->ciap_isr_ns=s_cost.isr;
    r->ciap_overlap_ns=s_cost.overlap;
    r->ciap_entries=s_cost.entries;r->ciap_returns=s_cost.returns;
    r->ciap_depth=s_cost.depth;r->cost_errors=s_cost.errors;
    r->driver_requests[0]=s_driver_frame_requests[0];
    r->driver_requests[1]=s_driver_frame_requests[1];
    s_driver_frame_requests[0]=s_driver_frame_requests[1]=0;
    s_cost.work=s_cost.wait=s_cost.present=s_cost.device=s_cost.isr=s_cost.overlap=0;
    s_cost.entries=s_cost.returns=s_cost.errors=0;
    s_mcd_count = 0;
    s_mcd_hash = 0x14650FB0739D0383ULL;
    s_frame_widx++;
    debug_server_poll();
}

/* Runs after the completed field's mod hooks (mcd212.c), as before the
 * player/development split. */
void debug_frame_hold_check(void) {
    uint64_t stop = atomic_load_explicit(&s_pause_at_frame, memory_order_acquire);
    if (stop && g_frame_count >= stop) {
        atomic_store_explicit(&s_pause_at_frame, 0, memory_order_release);
        debug_pause_hold();
    }
}

/* ====================================================================== */
/*  Block-trace ring (every executed block: PC + full register file)      */
/* ====================================================================== */
#define CDI_TRACE_RING_LEN (1u << 20)   /* 1048576 blocks (~92 MB) — holds [1,~1M)
                                           from seq 1 so heavily-recompiled (coarse-
                                           native) builds can be re-aligned from the
                                           aligned start, where mid-stream realign of
                                           a low-interp stream is unreliable. Bumped
                                           1<<19 -> 1<<20: boot now reaches the IRQ
                                           frontier at ~seq 575k, past the old cap. */
#define CDI_TRACE_MASK     (CDI_TRACE_RING_LEN - 1u)

typedef struct {
    uint64_t  seq;     /* monotonic block index since boot */
    M68KState cpu;     /* full register file AT block entry (PC live) */
    uint16_t  opcode;  /* instruction word at cpu.PC, sampled at entry */
    uint64_t  total_cyc; /* g_total_cycles at block entry — diff vs CeDImu totalCycleCount
                            per seq to localize a sub-frame cycle drift (MC-CDI-009). */
    uint32_t  frame;   /* g_frame_count at block entry — diff display-timing vs
                          the oracle's GetTotalFrameCount() per seq, so a device-
                          clock drift (invisible to register alignment during a
                          spin loop) is localizable. (MC-CDI-007 timing.) */
    uint32_t  a7_top;  /* longword at [A7] (stack top) at block entry. Folded
                          into the realign alignment key so a caller / context-
                          switch split (identical registers but a different
                          pushed return address) can't hide behind register
                          alignment — and so fill/copy loops can be told apart
                          from in-place poll loops. */
    uint64_t  ram0_h;  /* MC-CDI-016: incremental FNV-1a hash of g_ram0 at block
                          entry (COSIM-SPEC.md §3). Only meaningfully populated
                          when built with CDI_COSIM (default ON); 0 otherwise. */
    uint64_t  ram1_h;  /* same, g_ram1. */
} CdiTraceRecord;

static CdiTraceRecord s_trace_ring[CDI_TRACE_RING_LEN];
static uint64_t       s_trace_seq = 0;   /* number of blocks captured */

uint64_t debug_trace_sequence(void) {
    return s_trace_seq;
}
int debug_trace_point(uint64_t seq,uint32_t *pc,uint64_t *cycles) {
    if(seq>=s_trace_seq || s_trace_seq-seq>CDI_TRACE_RING_LEN)return 0;
    const CdiTraceRecord *r=&s_trace_ring[seq&CDI_TRACE_MASK];
    *pc=r->cpu.PC;*cycles=r->total_cyc;return 1;
}

/* Side-effect-free big-endian longword read of guest memory. debug_peek8 lives
 * in cdi_bus.c and, unlike m68k_read, does NOT touch g_last_access_addr — so
 * sampling [A7] on the hot trace path can't perturb the address-error frame's
 * captured fault address. Unmapped bytes read back as 0. */
int debug_peek8(uint32_t addr, uint8_t *out);   /* cdi_bus.c */
static uint32_t debug_peek_be32(uint32_t addr) {
    uint8_t b0 = 0, b1 = 0, b2 = 0, b3 = 0;
    debug_peek8(addr,     &b0); debug_peek8(addr + 1, &b1);
    debug_peek8(addr + 2, &b2); debug_peek8(addr + 3, &b3);
    return ((uint32_t)b0 << 24) | ((uint32_t)b1 << 16) | ((uint32_t)b2 << 8) | (uint32_t)b3;
}

static uint16_t debug_peek_be16(uint32_t addr) {
    uint8_t b0 = 0, b1 = 0;
    debug_peek8(addr, &b0); debug_peek8(addr + 1, &b1);
    return ((uint16_t)b0 << 8) | (uint16_t)b1;
}

enum { DRIVER_REQUEST_CAPACITY=128 };
typedef struct {
    uint64_t frame;
    uint32_t caller,sp,d0,d2,d3,a0,a1,a2,a4,a6;
    uint8_t path_mode,path_mode_valid;
} DriverRequestSample;
typedef struct {
    uint64_t calls;
    uint16_t selector;
    uint8_t entry,path_mode;
    DriverRequestSample first,last;
} DriverRequest;
static DriverRequest s_driver_requests[DRIVER_REQUEST_CAPACITY];
static uint32_t s_driver_request_count;
static uint64_t s_driver_request_calls[7],s_driver_request_overflow;
static const uint32_t driver_request_pc[]={
    0x4278ac,0x427d4e,0x427836,0x427f9c,0x427fae,0x428c5c,0x427840
};
static const char *const driver_request_name[]={
    "Init","Read","Write","GetStat","SetStat","Term","Error"
};
static void driver_request_census(const CdiTraceRecord *trace) {
    uint32_t pc=trace->cpu.PC;
    if(pc<0x4277ea || pc>=0x42c798)return;
    unsigned entry=0;
    while(entry<7 && driver_request_pc[entry]!=pc)entry++;
    if(entry==7)return;
    s_driver_request_calls[entry]++;
    uint8_t mode=255;
    int valid=debug_peek8(trace->cpu.A[1]+0x81u,&mode);
    uint16_t selector=(entry==3 || entry==4)?(uint16_t)trace->cpu.D[0]:0;
    uint32_t index=0;
    while(index<s_driver_request_count &&
          (s_driver_requests[index].entry!=entry ||
           s_driver_requests[index].selector!=selector ||
           s_driver_requests[index].path_mode!=mode))index++;
    if(index==DRIVER_REQUEST_CAPACITY){s_driver_request_overflow++;return;}
    if(index==s_driver_request_count) {
        s_driver_request_count++;
        s_driver_requests[index].entry=(uint8_t)entry;
        s_driver_requests[index].selector=selector;
        s_driver_requests[index].path_mode=mode;
    }
    DriverRequestSample sample={
        .frame=g_frame_count+1,.caller=trace->a7_top,.sp=trace->cpu.A[7],
        .d0=trace->cpu.D[0],.d2=trace->cpu.D[2],.d3=trace->cpu.D[3],
        .a0=trace->cpu.A[0],.a1=trace->cpu.A[1],.a2=trace->cpu.A[2],
        .a4=trace->cpu.A[4],.a6=trace->cpu.A[6],
        .path_mode=mode,.path_mode_valid=(uint8_t)valid};
    DriverRequest *row=&s_driver_requests[index];
    if(!row->calls)row->first=sample;
    row->calls++;row->last=sample;
    s_driver_frame_requests[index/64]|=UINT64_C(1)<<(index%64);
}

/* When non-zero, freeze the run once this many blocks have been traced, leaving
 * the rings intact for diffing — the deterministic analogue of --fault-hold for
 * a boot that no longer faults (the bus error is now handled, so execution runs
 * past the window of interest and would otherwise evict it). Set via --stop-seq. */
uint64_t g_stop_seq = 0;
uint64_t g_stop_frame = 0;

/* Immediate debugger freeze requested by the TCP server. Unlike --stop-seq,
 * this is not an armed future capture: the rings have already been recording,
 * and `pause` asks the CPU thread to park at its very next traced instruction
 * so the just-observed history cannot be overwritten while it is queried. */
static atomic_int s_pause_requested;
static int s_resumable_pause;
static int s_frontend_active;
static DiagServer *s_server;
static void debug_pause_hold(void);

/* Set (never cleared — holds are forever) when cdi_fault_hold parks a thread,
 * so status can report "held":1. Distinct from g_halted, which is the 68k
 * STOP-instruction flag and toggles constantly while the kernel idles. */
static volatile int s_debug_held;

/* Armed PC-stops (`stop_pc` over TCP): freeze the run the (skip+1)-th time
 * execution reaches an armed PC, optionally `delay` further instructions
 * later so post-context lands in the ring too. This is the deterministic
 * anchor for windows a poll+pause race can never catch — the interesting
 * call sits seconds before any pollable state change, so by the time a
 * poller sees the change the ring has already evicted it. Slots only ever
 * transition armed->consumed; there is no resume, matching the
 * pause/fault-hold post-mortem doctrine. */
#define CDI_STOPPC_MAX 8
typedef struct { uint32_t pc; uint32_t skip; uint32_t delay; } CdiStopPc;
static CdiStopPc  s_stoppc[CDI_STOPPC_MAX];
static atomic_int s_stoppc_armed;   /* count of armed slots — hot-path gate */
atomic_uint g_debug_native_observation_epoch;
int debug_native_job_allowed(uint32_t first, uint32_t limit) {
#ifdef CDI_COSIM
    (void)first; (void)limit;
    return 0;
#else
    if (g_stop_seq) return 0;
    if (atomic_load_explicit(&s_stoppc_armed, memory_order_acquire)) {
        for (int i = 0; i < CDI_STOPPC_MAX; i++)
            if (s_stoppc[i].pc >= first && s_stoppc[i].pc < limit) return 0;
    }
    return 1;
#endif
}

static void debug_check_stop_pc(void) {
    for (int i = 0; i < CDI_STOPPC_MAX; i++) {
        if (!s_stoppc[i].pc || s_stoppc[i].pc != g_cpu.PC) continue;
        if (s_stoppc[i].skip) { s_stoppc[i].skip--; continue; }
        s_stoppc[i].pc = 0;
        atomic_fetch_sub_explicit(&s_stoppc_armed, 1, memory_order_relaxed);
        if (s_stoppc[i].delay) {
            g_stop_seq = s_trace_seq + s_stoppc[i].delay;
            atomic_fetch_add_explicit(&g_debug_native_observation_epoch,1,memory_order_release);
        }
        else cdi_fault_hold();
        return;
    }
}

/* Hot path: one per executed block. Kept to a single struct copy. */
void debug_trace_block(void) {
    /* IRQ delivery safepoint (MC-CDI-007). This runs at EVERY instruction ENTRY
     * in both tiers (the recompiled code emits debug_trace_block() after setting
     * g_cpu.PC; the interpreter calls it at the top of m68k_interp_step) — the
     * one universal per-instruction boundary with g_cpu.PC = the instruction
     * about to execute. If an unmasked interrupt is pending, recomp_take_irq()
     * builds the exception frame (resume PC = g_cpu.PC) and longjmps to the
     * trampoline WITHOUT returning — so the deferred instruction is neither
     * traced nor seq-counted here (the handler's first instruction takes this
     * seq), exactly as the CeDImu oracle jumps straight from the last poll
     * instruction to the handler. External and SCC68070 on-chip requests live
     * in separate pending masks, so the fast gate must cover both; otherwise a
     * timer interrupt can remain queued without reaching the delivery path. */
    if (recomp_pending_irq_mask()) recomp_take_irq();

    CdiTraceRecord *r = &s_trace_ring[s_trace_seq & CDI_TRACE_MASK];
    r->seq = s_trace_seq;
#ifdef CDI_COSIM
    /* MC-CDI-016 fault injection (COSIM-SPEC.md §5): fire BEFORE this seq's
     * state is captured below, so a hit at this exact seq is visible in the
     * very record it targets (registers AND the RAM hash) — never one seq
     * late. */
    cdi_cosim_maybe_inject(s_trace_seq);
#endif
    r->cpu = g_cpu;
    r->opcode = debug_peek_be16(g_cpu.PC);
    cost_instruction(r->opcode);
    r->frame = (uint32_t)g_frame_count;
    r->total_cyc = g_total_cycles;
    r->a7_top = debug_peek_be32(g_cpu.A[7]);
    driver_request_census(r);
#ifdef CDI_COSIM
    /* MC-CDI-016: incremental page-hash of both RAM banks (COSIM-SPEC.md
     * §3a) — O(pages dirtied since the last capture), kept off the hot path
     * when nothing changed. */
    r->ram0_h = cdi_cosim_ram_hash(0);
    r->ram1_h = cdi_cosim_ram_hash(1);
#else
    r->ram0_h = 0;
    r->ram1_h = 0;
#endif
    s_trace_seq++;
    if (atomic_load_explicit(&s_stoppc_armed, memory_order_acquire))
        debug_check_stop_pc();
    if ((s_trace_seq & 4095u)==0)debug_server_poll();
    if(s_quit_requested && g_recomp_irq_armed)longjmp(g_recomp_irq_env,1);
    if (atomic_exchange_explicit(&s_pause_requested, 0, memory_order_acq_rel))
        debug_pause_hold();
    if (g_stop_seq && s_trace_seq >= g_stop_seq) cdi_fault_hold();
}

/* Snapshot the most recent `count` trace records (oldest-first) into `out`.
 * Returns the number filled. Reads are racy vs the running main thread but a
 * snapshot is all a debugger needs. */
static int trace_tail(CdiTraceRecord *out, int count) {
    uint64_t total = s_trace_seq;
    if (count > CDI_TRACE_RING_LEN) count = CDI_TRACE_RING_LEN;
    if ((uint64_t)count > total) count = (int)total;
    uint64_t start = total - (uint64_t)count;
    for (int i = 0; i < count; i++)
        out[i] = s_trace_ring[(start + (uint64_t)i) & CDI_TRACE_MASK];
    return count;
}

/* Snapshot `count` records starting at sequence `from` (forward). Records older
 * than the ring window have been evicted and are skipped. Returns the number
 * filled; *first_seq receives the seq of out[0]. Used for first-divergence
 * paging from the start of the run (vs the tail). */
static int trace_range(CdiTraceRecord *out, uint64_t from, int count, uint64_t *first_seq) {
    uint64_t total = s_trace_seq;
    uint64_t oldest = total > CDI_TRACE_RING_LEN ? total - CDI_TRACE_RING_LEN : 0;
    if (from < oldest) from = oldest;
    if (count > CDI_TRACE_RING_LEN) count = CDI_TRACE_RING_LEN;
    int n = 0;
    for (uint64_t s = from; s < total && n < count; s++, n++)
        out[n] = s_trace_ring[s & CDI_TRACE_MASK];
    *first_seq = from;
    return n;
}

/* ====================================================================== */
/*  Store ring (every guest memory write: PC + addr + value + block seq)   */
/* ====================================================================== */
/* Always-on per-write log so a memory-divergence (a cell read back with the
 * wrong value) can be chased to its WRITER without re-running: query the most
 * recent store covering an address before a given seq. ~1M records (~32 MB). */
#define CDI_STORE_RING_LEN (1u << 20)
#define CDI_STORE_MASK     (CDI_STORE_RING_LEN - 1u)

typedef struct {
    uint64_t seq;      /* block seq in flight when the store happened */
    uint32_t pc;       /* g_cpu.PC at the store (the writing instruction) */
    uint32_t addr;     /* guest address written */
    uint32_t val;      /* value written (low `size` bytes meaningful) */
    uint32_t frame;    /* guest field at the write */
    uint8_t  size;     /* 1, 2, or 4 */
} CdiStoreRecord;

static CdiStoreRecord s_store_ring[CDI_STORE_RING_LEN];
static uint64_t       s_store_count = 0;

void debug_trace_store(uint32_t addr, uint32_t val, int size) {
    CdiStoreRecord *r = &s_store_ring[s_store_count & CDI_STORE_MASK];
    r->seq  = s_trace_seq;
    r->pc   = g_cpu.PC;
    r->addr = addr;
    r->val  = val;
    r->frame = (uint32_t)g_frame_count;
    r->size = (uint8_t)size;
    s_store_count++;
}

/* ====================================================================== */
/*  IRQ-raise ring (every cdi_irq_raise: seq + PC + level)                 */
/* ====================================================================== */
/* Always-on log of device IRQ assertions so the RAISE boundary can be diffed
 * against the oracle's TAKE boundary (MC-CDI-007). Raises are rare (a handful
 * per second of boot), so a tiny ring + a remembered first-raise suffices. */
#define CDI_IRQ_RING_LEN 256u
typedef struct { uint64_t seq; uint32_t pc; uint8_t level; } CdiIrqRecord;
static CdiIrqRecord s_irq_ring[CDI_IRQ_RING_LEN];
static uint64_t     s_irq_count     = 0;
static uint64_t     s_irq_first_seq = 0;
static uint32_t     s_irq_first_pc  = 0;
static uint8_t      s_irq_first_lvl = 0;

void debug_record_irq_raise(uint8_t level) {
    if (s_irq_count == 0) {
        s_irq_first_seq = s_trace_seq;
        s_irq_first_pc  = g_cpu.PC;
        s_irq_first_lvl = level;
    }
    CdiIrqRecord *r = &s_irq_ring[s_irq_count % CDI_IRQ_RING_LEN];
    r->seq   = s_trace_seq;
    r->pc    = g_cpu.PC;
    r->level = level;
    s_irq_count++;
}

static void resp_irq_events(char *out, int outlen) {
    int n = snprintf(out, outlen,
        "{\"ok\":true,\"count\":%llu,\"first_seq\":%llu,\"first_pc\":%u,\"first_level\":%u,\"events\":[",
        (unsigned long long)s_irq_count, (unsigned long long)s_irq_first_seq,
        s_irq_first_pc, s_irq_first_lvl);
    uint64_t total  = s_irq_count;
    uint64_t oldest = total > CDI_IRQ_RING_LEN ? total - CDI_IRQ_RING_LEN : 0;
    int first = 1;
    for (uint64_t i = oldest; i < total && n < outlen - 80; i++) {
        const CdiIrqRecord *r = &s_irq_ring[i % CDI_IRQ_RING_LEN];
        n += snprintf(out + n, outlen - n, "%s{\"seq\":%llu,\"pc\":%u,\"level\":%u}",
                      first ? "" : ",", (unsigned long long)r->seq, r->pc, r->level);
        first = 0;
    }
    snprintf(out + n, outlen - n, "]}");
}

/* ====================================================================== */
/*  Interpreter-fallback classifier (always-on; per-PC + reason + region)  */
/* ====================================================================== */
/* A live aggregation keyed by PC (open-addressing hash) rather than a ring:
 * we want totals over the whole run, and distinct interpreted PCs are bounded
 * by code size (thousands), not by instruction count. Each slot accumulates the
 * interpreted-instruction count at that PC and an OR-mask of the reasons seen. */
#define CDI_FB_HASH_LEN  (1u << 16)            /* 65536 distinct PCs — ample for OS code */
#define CDI_FB_HASH_MASK (CDI_FB_HASH_LEN - 1u)

enum { FB_REG_VECTORS = 0, FB_REG_RAM0, FB_REG_RAM1, FB_REG_ROM, FB_REG_OTHER, FB_REGION_COUNT };

typedef struct {
    uint32_t pc;            /* interpreted PC (valid only when count > 0) */
    uint64_t count;         /* interpreted instructions executed at this PC */
    uint16_t reason_mask;   /* OR of (1u << reason) observed at this PC */
} CdiFbSlot;

static CdiFbSlot s_fb_hash[CDI_FB_HASH_LEN];
static uint64_t  s_fb_total = 0;                    /* interpreted instructions since the last report reset */
static uint64_t  s_fb_by_reason[FB_REASON_COUNT];
static uint64_t  s_fb_by_region[FB_REGION_COUNT];
static uint32_t  s_fb_distinct = 0;
static uint64_t  s_fb_dropped  = 0;                 /* instrs lost when the table is full */

static int fb_region_of(uint32_t pc) {
    pc &= 0xFFFFFFu;
    if (pc < 0x000400u)                                           return FB_REG_VECTORS; /* 256 exception vectors */
    if (pc < CDI_RAM0_SIZE)                                       return FB_REG_RAM0;    /* 0x000400..0x07FFFF */
    if (pc >= CDI_RAM1_BASE && pc < CDI_RAM1_BASE + CDI_RAM1_SIZE) return FB_REG_RAM1;
    if (pc >= CDI_ROM_BASE  && pc < CDI_ROM_BASE  + CDI_ROM_SIZE)  return FB_REG_ROM;
    return FB_REG_OTHER;
}

void debug_trace_interp(uint32_t pc) {
    pc &= 0xFFFFFFu;
    int reason = g_fallback_reason;
    if (reason < 0 || reason >= FB_REASON_COUNT) reason = FB_NONE;
    s_fb_total++;
    s_interpreted_instructions++;
    s_fb_by_reason[reason]++;
    s_fb_by_region[fb_region_of(pc)]++;

    /* Open-addressing (linear-probe) insert/update keyed by pc. count==0 marks
     * an empty slot (PC 0 is the reset-SSP word, never executed as code). */
    uint32_t h = (pc * 2654435761u) & CDI_FB_HASH_MASK;
    for (uint32_t probe = 0; probe < CDI_FB_HASH_LEN; probe++) {
        CdiFbSlot *s = &s_fb_hash[(h + probe) & CDI_FB_HASH_MASK];
        if (s->count == 0) {                       /* empty: claim it */
            s->pc = pc;
            s->count = 1;
            s->reason_mask = (uint16_t)(1u << reason);
            s_fb_distinct++;
            return;
        }
        if (s->pc == pc) {                         /* existing PC: accumulate */
            s->count++;
            s->reason_mask |= (uint16_t)(1u << reason);
            return;
        }
    }
    s_fb_dropped++;                                /* table full (not expected for OS code) */
}

static void fb_reset(void) {
    memset(s_fb_hash, 0, sizeof s_fb_hash);
    memset(s_fb_by_reason, 0, sizeof s_fb_by_reason);
    memset(s_fb_by_region, 0, sizeof s_fb_by_region);
    s_fb_total = 0; s_fb_distinct = 0; s_fb_dropped = 0;
}

/* ---- Uncovered-entry set (trace-guided discovery seeds) ----
 * Distinct targets absent from both exact dispatch and the async native resume
 * map. A flat array with linear dedup is fine — this is per-dispatch, not
 * per-instruction. */
#define CDI_IT_MAX 16384
static uint32_t s_it_addr[CDI_IT_MAX];
static int      s_it_count = 0;

void debug_record_indirect_target(uint32_t addr) {
    addr &= 0xFFFFFFu;
    cdi_native_record_target(addr);
    for (int i = 0; i < s_it_count; i++)
        if (s_it_addr[i] == addr) return;
    if (s_it_count < CDI_IT_MAX) s_it_addr[s_it_count++] = addr;
}

/* ---- fault trail: dump the executed path into an abort ---- */
void debug_dump_fault_trail(const char *reason) {
    enum { N = 24 };
    static CdiTraceRecord tail[N];     /* static: avoid stack use during a fault */
    int n = trace_tail(tail, N);
    fprintf(stderr, "\n[fault-trail] %s — last %d executed blocks "
                    "(of %llu total):\n", reason ? reason : "fault", n,
            (unsigned long long)s_trace_seq);
    for (int i = 0; i < n; i++) {
        const M68KState *c = &tail[i].cpu;
        fprintf(stderr, "  #%llu  PC=$%08X  SR=$%04X  D0=$%08X A0=$%08X A6=$%08X A7=$%08X\n",
                (unsigned long long)tail[i].seq, c->PC, c->SR,
                c->D[0], c->A[0], c->A[6], c->A[7]);
    }
    fflush(stderr);
}

/* ====================================================================== */
/*  Side-effect-free memory peek (defined in cdi_bus.c)                    */
/* ====================================================================== */
int debug_peek8(uint32_t addr, uint8_t *out);   /* 1 = readable, 0 = MMIO/unmapped */

/* ====================================================================== */
/*  Tiny JSON-ish request parsing                                         */
/* ====================================================================== */
/* Extract the string value of "key":"value" into buf. Returns 1 on success. */
static int json_str(const char *s, const char *key, char *buf, int buflen) {
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return 0;
    p++;
    int i = 0;
    while (*p && *p != '"' && i < buflen - 1) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') buf[i++] = '\n';
            else if (*p == 'r') buf[i++] = '\r';
            else if (*p == 't') buf[i++] = '\t';
            else buf[i++] = *p;
            p++;
        } else {
            buf[i++] = *p++;
        }
    }
    buf[i] = 0;
    return 1;
}
/* Extract the integer value of "key":N (decimal or 0x hex). Returns 1 on hit. */
static int json_int(const char *s, const char *key, uint64_t *out) {
    char pat[32];
    snprintf(pat, sizeof pat, "\"%s\"", key);
    const char *p = strstr(s, pat);
    if (!p) return 0;
    p = strchr(p + strlen(pat), ':');
    if (!p) return 0;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    *out = (uint64_t)strtoull(p, NULL, 0);
    return 1;
}
/* Resolve the command token: JSON "cmd":"x", else the first bare word. */
static void parse_cmd(const char *line, char *cmd, int cmdlen) {
    if (json_str(line, "cmd", cmd, cmdlen)) return;
    int i = 0;
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && i < cmdlen - 1)
        cmd[i++] = *p++;
    cmd[i] = 0;
}

/* ====================================================================== */
/*  Command handlers — write a single-line JSON response into `out`        */
/* ====================================================================== */
static void resp_registers(char *out, int outlen) {
    int n = snprintf(out, outlen, "{\"ok\":true,\"pc\":%u,\"sr\":%u,\"usp\":%u",
                     g_cpu.PC, g_cpu.SR, g_cpu.USP);
    for (int i = 0; i < 8 && n < outlen; i++)
        n += snprintf(out + n, outlen - n, ",\"d%d\":%u", i, g_cpu.D[i]);
    for (int i = 0; i < 8 && n < outlen; i++)
        n += snprintf(out + n, outlen - n, ",\"a%d\":%u", i, g_cpu.A[i]);
    snprintf(out + n, outlen - n, "}");
}

static void resp_status(char *out, int outlen) {
    snprintf(out, outlen,
        "{\"ok\":true,\"cpu_profile\":\"native-os9-clean-room-fallback\",\"insns\":%llu,\"blocks\":%llu,\"interp\":%llu,\"frame\":%llu,\"pc\":%u,"
        "\"halted\":%d,\"held\":%d,\"paused\":%d,\"faulted\":%d,\"pending\":%d,\"input\":%u,\"miss_count\":%u,\"miss_last\":%u,\"irq_pending\":%u,"
        "\"irq_raises\":%llu,\"irq_first_seq\":%llu,\"main_resets\":%u}",
        (unsigned long long)g_native_insn_count, (unsigned long long)s_trace_seq,
        (unsigned long long)s_fb_total,
        (unsigned long long)g_frame_count, g_cpu.PC,
        g_halted, s_debug_held, s_debug_held && s_resumable_pause, s_debug_held && !s_resumable_pause,
        atomic_load(&s_pause_requested),cdi_input_get(), g_miss_count_any, g_miss_last_addr,
        recomp_pending_irq_mask(),
        (unsigned long long)s_irq_count, (unsigned long long)s_irq_first_seq,
        g_main_reset_count);
}

static void resp_pause(char *out, int outlen) {
    if(!s_debug_held)atomic_store_explicit(&s_pause_requested, 1, memory_order_release);
    snprintf(out, outlen,
             "{\"ok\":true,\"pause_requested\":true,\"seq\":%llu}",
             (unsigned long long)s_trace_seq);
}

/* Stop at a completed field without changing player pacing or disabling the
 * frontend, unlike the startup-only --stop-frame investigation profile. */
static void resp_stop_frame(const char *line, char *out, int outlen) {
    uint64_t frame = 0;
    if (!json_int(line, "frame", &frame) || (frame && frame <= g_frame_count)) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"future frame required (0 clears)\"}");
        return;
    }
    atomic_store_explicit(&s_pause_at_frame, frame, memory_order_release);
    snprintf(out, outlen, "{\"ok\":true,\"frame\":%llu}", (unsigned long long)frame);
}

/* stop_pc: arm a PC-stop. Params: pc (required), skip (hits to ignore first,
 * default 0), delay (extra instructions to run past the hit before holding,
 * default 0 = hold at the hit, with the armed PC's record already captured
 * but the instruction not yet executed). {"clear":1} disarms every slot. */
static void resp_stop_pc(const char *line, char *out, int outlen) {
    uint64_t clr = 0;
    if (json_int(line, "clear", &clr) && clr) {
        for (int i = 0; i < CDI_STOPPC_MAX; i++) s_stoppc[i].pc = 0;
        atomic_store_explicit(&s_stoppc_armed, 0, memory_order_release);
        snprintf(out, outlen, "{\"ok\":true,\"cleared\":true}");
        return;
    }
    uint64_t pc = 0, skip = 0, delay = 0;
    if (!json_int(line, "pc", &pc) || !pc) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"pc required\"}");
        return;
    }
    json_int(line, "skip", &skip);
    json_int(line, "delay", &delay);
    for (int i = 0; i < CDI_STOPPC_MAX; i++) {
        if (s_stoppc[i].pc) continue;
        s_stoppc[i].skip  = (uint32_t)skip;
        s_stoppc[i].delay = (uint32_t)delay;
        s_stoppc[i].pc    = (uint32_t)pc;   /* pc last: scan gate below */
        atomic_fetch_add_explicit(&s_stoppc_armed, 1, memory_order_release);
        atomic_fetch_add_explicit(&g_debug_native_observation_epoch,1,memory_order_release);
        snprintf(out, outlen,
                 "{\"ok\":true,\"slot\":%d,\"pc\":%llu,\"skip\":%llu,\"delay\":%llu}",
                 i, (unsigned long long)pc, (unsigned long long)skip,
                 (unsigned long long)delay);
        return;
    }
    snprintf(out, outlen, "{\"ok\":false,\"error\":\"no free stop slot\"}");
}

static void resp_video_frame(char *out, int outlen) {
    uint16_t width, height;
    uint64_t generation;
    uint64_t hash = mcd212_framebuffer_hash(&width, &height, &generation);
    snprintf(out, outlen,
        "{\"ok\":true,\"width\":%u,\"height\":%u,\"generation\":%llu,"
        "\"argb_fnv1a\":\"%016llx\"}",
        width, height, (unsigned long long)generation,
        (unsigned long long)hash);
}

static void resp_audio_state(char *out, int outlen) {
    CdiAudioState state;
    cdi_audio_debug_state(&state);
    snprintf(out, outlen,
        "{\"ok\":true,\"rate\":%u,\"channels\":%u,\"sectors\":%llu,"
        "\"sample_frames\":%llu,\"queued_frames\":%u,"
        "\"dropped_frames\":%llu,\"pcm_fnv1a\":\"%016llx\"}",
        CDI_AUDIO_OUTPUT_RATE, CDI_AUDIO_OUTPUT_CHANNELS,
        (unsigned long long)state.sectors,
        (unsigned long long)state.sample_frames, state.queued_frames,
        (unsigned long long)state.dropped_frames,
        (unsigned long long)state.pcm_fnv1a);
}

static void resp_audio_delivery(char *out, int outlen) {
    CdiAudioDelivery d;
    int open = cdi_frontend_audio_delivery(&d);
    snprintf(out, outlen,
        "{\"ok\":true,\"open\":%s,\"core\":\"recomp-audio-core\",\"source_hz\":%u,"
        "\"device_hz\":%d,\"fill_ms\":%.3f,\"correction\":%.6f,"
        "\"pushed_frames\":%llu,\"pulled_frames\":%llu,\"underrun_events\":%llu,"
        "\"overflow_drops\":%llu,\"silence_frames\":%llu}",
        open ? "true" : "false", CDI_AUDIO_OUTPUT_RATE, d.device_hz, d.fill_ms, d.correction,
        d.pushed_frames, d.pulled_frames, d.underrun_events, d.overflow_drops,
        d.silence_frames);
}

/* Completed-frame history is the video-domain equivalent of the instruction
 * trace ring.  It lets a native/oracle framebuffer mismatch be localized to
 * its first field without repeatedly arming and rerunning either observer. */
static int request_sample_json(const DriverRequestSample *s,char *out,int length) {
    return snprintf(out,length,
        "{\"frame\":%llu,\"caller\":%u,\"sp\":%u,\"d0\":%u,\"d2\":%u,\"d3\":%u,"
        "\"a0\":%u,\"a1\":%u,\"a2\":%u,\"a4\":%u,\"a6\":%u,\"path_mode\":%u,\"path_mode_valid\":%u}",
        (unsigned long long)s->frame,s->caller,s->sp,s->d0,s->d2,s->d3,
        s->a0,s->a1,s->a2,s->a4,s->a6,s->path_mode,s->path_mode_valid);
}
static void resp_driver_requests(const char *line,char *out,int outlen) {
    uint64_t from=0,count=32;json_int(line,"from",&from);json_int(line,"count",&count);
    if(count>32)count=32;
    int n=snprintf(out,outlen,"{\"ok\":true,\"program\":\"ciapdriv@4277ea\","
        "\"total\":%u,\"overflow\":%llu,\"calls\":[",s_driver_request_count,
        (unsigned long long)s_driver_request_overflow);
    for(unsigned i=0;i<7;i++)n+=snprintf(out+n,outlen-n,"%s%llu",i?",":"",(unsigned long long)s_driver_request_calls[i]);
    n+=snprintf(out+n,outlen-n,"],\"records\":[");
    unsigned emitted=0;
    for(uint64_t i=from;i<s_driver_request_count && emitted<count && n<outlen-1200;i++) {
        const DriverRequest *r=&s_driver_requests[i];
        n+=snprintf(out+n,outlen-n,"%s{\"index\":%u,\"entry\":\"%s\",\"selector\":%u,"
            "\"path_mode\":%u,\"calls\":%llu,\"first\":",emitted?",":"",(unsigned)i,
            driver_request_name[r->entry],r->selector,r->path_mode,(unsigned long long)r->calls);
        n+=request_sample_json(&r->first,out+n,outlen-n);
        n+=snprintf(out+n,outlen-n,",\"last\":");
        n+=request_sample_json(&r->last,out+n,outlen-n);
        n+=snprintf(out+n,outlen-n,"}");emitted++;
    }
    snprintf(out+n,outlen-n,"]}");
}

static void resp_frame_hashes(const char *line, char *out, int outlen) {
    uint64_t from = 0, count = 64;
    int have_from = json_int(line, "from", &from);
    json_int(line, "count", &count);
    if (count > 512) count = 512;

    uint64_t total = s_frame_widx;
    uint64_t oldest = total > CDI_FRAME_RING_LEN ? total - CDI_FRAME_RING_LEN : 0;
    uint64_t start = have_from ? oldest : (total > count ? total - count : oldest);
    int n = snprintf(out, outlen, "{\"ok\":true,\"total\":%llu,\"records\":[",
                     (unsigned long long)total);
    uint64_t emitted = 0;
    for (uint64_t i = start; i < total && emitted < count && n < outlen - 896; i++) {
        CdiFrameRecord r = s_frame_ring[i % CDI_FRAME_RING_LEN];
        if (have_from && r.frame < from) continue;
        n += snprintf(out + n, outlen - n,
                      "%s{\"frame\":%llu,\"width\":%u,\"height\":%u,"
                      "\"argb_fnv1a\":\"%016llx\",\"mcd_count\":%u,"
                      "\"mcd_fnv1a\":\"%016llx\","
                      "\"host_work_ns\":%llu,\"host_wait_ns\":%llu,\"host_present_ns\":%llu,\"period_ns\":%llu,"
                      "\"ciap_device_ns\":%llu,\"ciap_isr_ns\":%llu,\"ciap_overlap_ns\":%llu,"
                      "\"ciap_entries\":%u,\"ciap_returns\":%u,\"ciap_depth\":%u,\"cost_errors\":%u,"
                      "\"driver_requests_lo\":\"%016llx\",\"driver_requests_hi\":\"%016llx\"}",
                      emitted ? "," : "", (unsigned long long)r.frame,
                      r.width, r.height, (unsigned long long)r.argb_hash,
                      r.mcd_count, (unsigned long long)r.mcd_hash,
                      (unsigned long long)r.host_work_ns,(unsigned long long)r.host_wait_ns,
                      (unsigned long long)r.host_present_ns,(unsigned long long)r.field_period_ns,(unsigned long long)r.ciap_device_ns,
                      (unsigned long long)r.ciap_isr_ns,(unsigned long long)r.ciap_overlap_ns,
                      r.ciap_entries,r.ciap_returns,r.ciap_depth,r.cost_errors,
                      (unsigned long long)r.driver_requests[0],(unsigned long long)r.driver_requests[1]);
        emitted++;
    }
    snprintf(out + n, outlen - n, "]}");
}

/* Read-only framebuffer inspection for UI-path coverage.  A full 768x560
 * ARGB frame does not fit in the line-oriented debug response buffer, so
 * expose one canonical scanline at a time.  The copy comes from the same
 * atomically published front buffer consumed by the SDL frontend; querying it
 * never advances or mutates the guest. */
/* Raw decoded plane rows and per-pixel composition verdicts (always-on
 * snapshots from compose_line): {"cmd":"video_plane","plane":0|1,"y":N} ->
 * argb hex row; plane 2 -> verdict byte hex row. */
static void resp_video_plane(const char *line, char *out, int outlen) {
    static uint32_t row[MCD212_VIDEO_MAX_WIDTH];
    static uint8_t verdict[MCD212_VIDEO_MAX_WIDTH];
    uint64_t plane = 0, y = 0;
    unsigned width;
    json_int(line, "plane", &plane);
    if (!json_int(line, "y", &y)) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"y required\"}");
        return;
    }
    if (plane == 2) {
        width = mcd212_video_debug_verdict_row((unsigned)y, verdict,
                                               MCD212_VIDEO_MAX_WIDTH);
        int n = snprintf(out, outlen,
                         "{\"ok\":true,\"plane\":2,\"y\":%llu,\"width\":%u,\"verdict\":\"",
                         (unsigned long long)y, width);
        for (unsigned x = 0; x < width && n < outlen - 8; x++)
            n += snprintf(out + n, outlen - n, "%02X", verdict[x]);
        snprintf(out + n, outlen - n, "\"}");
        return;
    }
    width = mcd212_video_debug_plane_row((int)plane, (unsigned)y, row,
                                         MCD212_VIDEO_MAX_WIDTH);
    if (!width) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"bad plane/y\"}");
        return;
    }
    int n = snprintf(out, outlen,
                     "{\"ok\":true,\"plane\":%llu,\"y\":%llu,\"width\":%u,\"argb\":\"",
                     (unsigned long long)plane, (unsigned long long)y, width);
    for (unsigned x = 0; x < width && n < outlen - 12; x++)
        n += snprintf(out + n, outlen - n, "%08X", row[x]);
    snprintf(out + n, outlen - n, "\"}");
}

static void resp_video_scanline(const char *line, char *out, int outlen) {
    static uint32_t frame[MCD212_VIDEO_MAX_WIDTH * MCD212_VIDEO_MAX_HEIGHT];
    uint16_t width = 0, height = 0;
    uint64_t generation = 0, raw_y = 0;
    mcd212_framebuffer_info(&width, &height, &generation);
    if (!json_int(line, "y", &raw_y) || raw_y >= height) {
        snprintf(out, outlen,
                 "{\"ok\":false,\"error\":\"y out of range\",\"width\":%u,\"height\":%u}",
                 width, height);
        return;
    }
    mcd212_render_frame(frame);
    int n = snprintf(out, outlen,
                     "{\"ok\":true,\"width\":%u,\"height\":%u,"
                     "\"generation\":%llu,\"y\":%llu,\"argb\":\"",
                     width, height, (unsigned long long)generation,
                     (unsigned long long)raw_y);
    const uint32_t *row = frame + (size_t)raw_y * width;
    for (uint16_t x = 0; x < width && n < outlen - 12; x++)
        n += snprintf(out + n, outlen - n, "%08X", row[x]);
    snprintf(out + n, outlen - n, "\"}");
}

static void resp_video_state(char *out, int outlen) {
    uint16_t r[32], active;
    Mcd212VideoCursorState cursor;
    Mcd212VideoDebugState video;
    uint8_t csr1r, csr2r;
    uint32_t vline;
    mcd212_debug_state(r, &csr1r, &csr2r, &vline, &active);
    mcd212_video_debug_cursor(&cursor);
    mcd212_video_debug_state(&video);
    int n = snprintf(out, outlen,
        "{\"ok\":true,\"csr1r\":%u,\"csr2r\":%u,\"csr1w\":%u,"
        "\"csr2w\":%u,\"dcr1\":%u,\"dcr2\":%u,\"ddr1\":%u,"
        "\"ddr2\":%u,\"vsr1\":%u,\"vsr2\":%u,\"dcp1\":%u,"
        "\"dcp2\":%u,\"vline\":%u,\"active_line\":%u,"
        "\"cursor_x\":%u,\"cursor_y\":%u,\"cursor_enabled\":%u,"
        "\"cursor_color\":%u,\"cursor_double\":%u,"
        "\"cursor_blink_type\":%u,\"cursor_blink_on\":%u,"
        "\"cursor_blink_off\":%u,"
        "\"coding_a\":%u,\"coding_b\":%u,"
        "\"image_type_a\":%u,\"image_type_b\":%u,"
        "\"pixel_repeat_a\":%u,\"pixel_repeat_b\":%u,"
        "\"bpp_a\":%u,\"bpp_b\":%u,"
        "\"transparency_a\":%u,\"transparency_b\":%u,"
        "\"mix\":%u,\"plane_b_front\":%u,\"clut_bank\":%u,"
        "\"backdrop\":%u,\"clut_select_high\":%u,"
        "\"two_mattes\":%u,\"external_video\":%u,"
        "\"dyuv_a\":%u,\"dyuv_b\":%u,"
        "\"transparent_a\":%u,\"transparent_b\":%u,"
        "\"mask_a\":%u,\"mask_b\":%u,"
        "\"hold_enabled_a\":%u,\"hold_enabled_b\":%u,"
        "\"hold_factor_a\":%u,\"hold_factor_b\":%u,"
        "\"icf_a\":%u,\"icf_b\":%u,"
        "\"plane_line_first_a\":%u,\"plane_line_first_b\":%u,"
        "\"plane_line_nonblack_a\":%u,\"plane_line_nonblack_b\":%u,"
        "\"plane_line_fnv1a_a\":\"%016llx\","
        "\"plane_line_fnv1a_b\":\"%016llx\","
        "\"clut_fnv1a\":\"%016llx\","
        "\"scanout_jobs\":%llu,\"fused_jobs\":%llu,\"reused_jobs\":%llu,"
        "\"cursor_pattern\":\"",
        csr1r, csr2r, r[0x10], r[0x00], r[0x12], r[0x02],
        r[0x18], r[0x08], r[0x14], r[0x04], r[0x1A], r[0x0A],
        vline, active, cursor.x, cursor.y, cursor.enabled, cursor.color,
        cursor.double_resolution, cursor.blink_type, cursor.blink_on,
        cursor.blink_off, video.coding[0], video.coding[1],
        video.image_type[0], video.image_type[1],
        video.pixel_repeat[0], video.pixel_repeat[1],
        video.bpp[0], video.bpp[1],
        video.transparency[0], video.transparency[1], video.mix,
        video.plane_b_front, video.clut_bank, video.backdrop,
        video.clut_select_high, video.two_mattes, video.external_video,
        video.dyuv_start[0], video.dyuv_start[1],
        video.transparent_color[0], video.transparent_color[1],
        video.mask_color[0], video.mask_color[1],
        video.hold_enabled[0], video.hold_enabled[1],
        video.hold_factor[0], video.hold_factor[1],
        video.icf[0], video.icf[1],
        video.plane_line_first[0], video.plane_line_first[1],
        video.plane_line_nonblack[0], video.plane_line_nonblack[1],
        (unsigned long long)video.plane_line_hash[0],
        (unsigned long long)video.plane_line_hash[1],
        (unsigned long long)video.clut_hash,
        (unsigned long long)video.scanout_jobs,
        (unsigned long long)video.fused_jobs,
        (unsigned long long)video.reused_jobs);
    for (int i = 0; i < 16 && n < outlen - 8; i++)
        n += snprintf(out + n, outlen - n, "%04X", cursor.pattern[i]);
    snprintf(out + n, outlen - n, "\"}");
}

static void resp_video_clut(char *out, int outlen) {
    uint32_t clut[256];
    int n;
    mcd212_video_debug_clut(clut);
    n = snprintf(out, outlen, "{\"ok\":true,\"colors\":[");
    for (int i = 0; i < 256 && n < outlen - 24; i++)
        n += snprintf(out + n, outlen - n, "%s%u", i ? "," : "", clut[i]);
    snprintf(out + n, outlen - n, "]}");
}

/* set_input: permanent deterministic controller surface. `mask` uses the
 * CDI_INPUT_* ABI; named fields may be supplied instead for human clients.
 * This only publishes host state. The CPU thread generates a real timed IKAT
 * channel-A packet and IRQ, so tests exercise the guest input driver. */
static void resp_set_input(const char *line, char *out, int outlen) {
    uint64_t raw = 0, value = 0, raw_x = 0, raw_y = 0;
    uint32_t mask = 0;
    int pending_x, pending_y;
    if (json_int(line, "mask", &raw)) {
        mask = (uint32_t)raw;
    } else {
        if (json_int(line, "left",  &value) && value) mask |= CDI_INPUT_LEFT;
        if (json_int(line, "up",    &value) && value) mask |= CDI_INPUT_UP;
        if (json_int(line, "right", &value) && value) mask |= CDI_INPUT_RIGHT;
        if (json_int(line, "down",  &value) && value) mask |= CDI_INPUT_DOWN;
        if (json_int(line, "btn1",  &value) && value) mask |= CDI_INPUT_BTN1;
        if (json_int(line, "btn2",  &value) && value) mask |= CDI_INPUT_BTN2;
    }
    cdi_input_set(mask);
    {
        int have_x = json_int(line, "dx", &raw_x);
        int have_y = json_int(line, "dy", &raw_y);
        if (have_x || have_y)
            cdi_input_add_relative((int)(int64_t)raw_x,
                                   (int)(int64_t)raw_y);
    }
    cdi_input_pending_relative(&pending_x, &pending_y);
    snprintf(out, outlen,
             "{\"ok\":true,\"input\":%u,\"pending_dx\":%d,\"pending_dy\":%d}",
             cdi_input_get(), pending_x, pending_y);
}

static void resp_ikat_state(char *out, int outlen) {
    uint8_t regs[15], remaining[4];
    double pointer_ns;
    int packets;
    slave_debug_state(regs, remaining, &pointer_ns, &packets);
    int n = snprintf(out, outlen,
        "{\"ok\":true,\"input\":%u,\"pointer_ns\":%.0f,\"cursor_packets\":%d,"
        "\"out_remaining\":[%u,%u,%u,%u],\"regs\":[",
        cdi_input_get(), pointer_ns, packets,
        remaining[0], remaining[1], remaining[2], remaining[3]);
    for (int i = 0; i < 15 && n < outlen - 16; i++)
        n += snprintf(out + n, outlen - n, "%s%u", i ? "," : "", regs[i]);
    snprintf(out + n, outlen - n, "]}");
}

static void resp_ikat_events(char *out, int outlen) {
    CdiIkatEvent events[64];
    uint64_t total;
    int count = slave_debug_events(events, 64, &total);
    int n = snprintf(out, outlen, "{\"ok\":true,\"total\":%llu,\"events\":[",
                     (unsigned long long)total);
    for (int i = 0; i < count && n < outlen - 128; i++) {
        CdiIkatEvent *e = &events[i];
        n += snprintf(out + n, outlen - n,
            "%s{\"seq\":%llu,\"trace_seq\":%llu,\"pc\":%u,"
            "\"frame\":%llu,\"cycles\":%llu,\"type\":%u,"
            "\"channel\":%u,\"data\":\"",
            i ? "," : "", (unsigned long long)e->seq,
            (unsigned long long)e->trace_seq, e->pc,
            (unsigned long long)e->frame, (unsigned long long)e->cycles,
            e->type, e->channel);
        for (unsigned j = 0; j < e->length && n < outlen - 8; j++)
            n += snprintf(out + n, outlen - n, "%02X", e->data[j]);
        n += snprintf(out + n, outlen - n, "\"}");
    }
    snprintf(out + n, outlen - n, "]}");
}

static void resp_ciap_events(const char *line, char *out, int outlen) {
    uint64_t from = UINT64_MAX, count = 128;
    uint64_t filter_offset = UINT64_MAX, frame_min = 0;
    json_int(line, "from", &from);
    json_int(line, "count", &count);
    json_int(line, "offset", &filter_offset);
    json_int(line, "frame_min", &frame_min);
    if (count > 256) count = 256;

    CdiCiapEvent events[256];
    uint64_t total = 0, oldest = 0;
    int got;
    if (filter_offset == UINT64_MAX && frame_min == 0) {
        got = cdic_debug_events(events, (int)count, from, &total, &oldest);
    } else {
        CdiCiapEvent page[256];
        uint64_t cursor;
        int page_count;
        got = 0;
        cdic_debug_events(page, 0, UINT64_MAX, &total, &oldest);
        cursor = from == UINT64_MAX ? oldest : from;
        if (cursor < oldest) cursor = oldest;
        while (cursor < total && got < (int)count) {
            page_count = cdic_debug_events(page, 256, cursor, NULL, NULL);
            if (!page_count) break;
            for (int i = 0; i < page_count && got < (int)count; i++) {
                if ((filter_offset == UINT64_MAX ||
                     page[i].offset == filter_offset) &&
                    page[i].frame >= frame_min)
                    events[got++] = page[i];
            }
            cursor = page[page_count - 1].seq + 1;
        }
    }
    int n = snprintf(out, outlen,
        "{\"ok\":true,\"total\":%llu,\"oldest\":%llu,\"events\":[",
        (unsigned long long)total, (unsigned long long)oldest);
    for (int i = 0; i < got && n < outlen - 192; i++) {
        const CdiCiapEvent *e = &events[i];
        n += snprintf(out + n, outlen - n,
            "%s{\"seq\":%llu,\"trace_seq\":%llu,\"pc\":%u,"
            "\"frame\":%llu,\"cycles\":%llu,\"offset\":%u,"
            "\"size\":%u,\"write\":%u,\"value\":%u}",
            i ? "," : "", (unsigned long long)e->seq,
            (unsigned long long)e->trace_seq, e->pc,
            (unsigned long long)e->frame, (unsigned long long)e->cycles,
            e->offset, e->size, e->write, e->value);
    }
    snprintf(out + n, outlen - n, "]}");
}

static void resp_ciap_state(char *out, int outlen) {
    uint32_t drive_lba, last_lba;
    uint8_t file, channel, submode, coding;
    int selected, running, waiting_ack;
    CdiCiapState state;
    cdic_debug_state(&drive_lba, &last_lba, &file, &channel, &submode,
                     &coding, &selected, &running, &waiting_ack);
    cdic_debug_snapshot(&state);
    snprintf(out, outlen,
        "{\"ok\":true,\"drive_lba\":%u,\"last_lba\":%u,"
        "\"file\":%u,\"channel\":%u,\"submode\":%u,"
        "\"coding\":%u,\"selected\":%d,\"running\":%d,"
        "\"waiting_ack\":%d,\"bman\":%u,\"isr\":%u,\"ier\":%u,"
        "\"ccr\":%u,\"apcr\":%u,\"astat\":%u,\"channel_mask\":%u,"
        "\"armed\":%u,\"q_reporting\":%u,\"selection_active\":%u,"
        "\"prime_pending\":%u,\"data_deliveries\":%llu,"
        "\"locator_deliveries\":%llu,\"held_ticks\":%llu}",
        drive_lba, last_lba, file, channel, submode, coding, selected,
        running, waiting_ack, state.bman, state.isr, state.ier, state.ccr,
        state.apcr, state.astat, state.channel_mask, state.armed,
        state.q_reporting, state.selection_active, state.prime_pending,
        (unsigned long long)state.data_deliveries,
        (unsigned long long)state.locator_deliveries,
        (unsigned long long)state.held_ticks);
}

static void resp_disc_state(char *out, int outlen) {
    snprintf(out, outlen,
        "{\"ok\":true,\"present\":%d,\"sectors\":%u,\"track_mode\":%d}",
        cdi_media_present(), cdi_media_sector_count(), cdi_media_track_mode());
}

static void resp_native_state(char *out, int outlen) {
    CdiNativeState state;
    cdi_native_state(&state);
    snprintf(out, outlen,
        "{\"ok\":true,\"compiled\":%u,\"active\":%u,\"bindings\":%llu,"
        "\"invalidations\":%llu,\"dispatches\":%llu,\"identity_rejections\":%llu,\"guarded_writes\":%llu}",
        state.compiled, state.active, (unsigned long long)state.bindings,
        (unsigned long long)state.invalidations, (unsigned long long)state.dispatches,
        (unsigned long long)state.identity_rejections,(unsigned long long)state.guarded_writes);
}

static void resp_native_events(const char *line,char *out,int outlen) {
    uint64_t from=UINT64_MAX,count=64,total,oldest;
    json_int(line,"from",&from);json_int(line,"count",&count);
    if (count>256) count=256;
    CdiNativeEvent events[256];
    int got=cdi_native_events(events,(int)count,from,&total,&oldest);
    int n=snprintf(out,outlen,"{\"ok\":true,\"total\":%llu,\"oldest\":%llu,\"events\":[",
                   (unsigned long long)total,(unsigned long long)oldest);
    for (int i=0;i<got && n<outlen-256;i++) {
        const CdiNativeEvent *e=&events[i];
        n+=snprintf(out+n,outlen-n,
            "%s{\"seq\":%llu,\"trace_seq\":%llu,\"frame\":%llu,\"cycles\":%llu,\"epoch\":%llu,"
            "\"pc\":%u,\"base\":%u,\"size\":%u,\"module\":%u,\"type\":%u}",i?",":"",
            (unsigned long long)e->seq,(unsigned long long)e->trace_seq,(unsigned long long)e->frame,
            (unsigned long long)e->cycles,(unsigned long long)e->epoch,e->pc,e->base,e->size,e->module,e->type);
    }
    snprintf(out+n,outlen-n,"]}");
}
static void resp_module_targets(const char *line,char *out,int outlen) {
    uint64_t from=0,count=64,dropped;
    uint32_t total;
    json_int(line,"from",&from);json_int(line,"count",&count);
    if (count>256) count=256;
    CdiNativeTarget targets[256];
    int got=from>UINT32_MAX?0:cdi_native_targets(targets,(int)count,(uint32_t)from,&total,&dropped);
    if (from>UINT32_MAX) cdi_native_targets(NULL,0,0,&total,&dropped);
    int n=snprintf(out,outlen,"{\"ok\":true,\"total\":%u,\"dropped\":%llu,\"targets\":[",total,(unsigned long long)dropped);
    for (int i=0;i<got && n<outlen-384;i++) {
        const CdiNativeTarget *t=&targets[i];
        n+=snprintf(out+n,outlen-n,"%s{\"module\":%u,\"offset\":%u,\"base\":%u,\"epoch\":%llu,"
            "\"frame\":%llu,\"trace_seq\":%llu,\"hits\":%llu,\"sha256\":\"",i?",":"",t->module,t->offset,t->base,
            (unsigned long long)t->epoch,(unsigned long long)t->frame,(unsigned long long)t->trace_seq,(unsigned long long)t->hits);
        for (unsigned b=0;b<32;b++) n+=snprintf(out+n,outlen-n,"%02x",g_cdi_native_modules[t->module].sha256[b]);
        n+=snprintf(out+n,outlen-n,"\"}");
    }
    snprintf(out+n,outlen-n,"]}");
}

static void resp_mount_disc(const char *line, char *out, int outlen) {
    char path[1024];
    if (!json_str(line, "path", path, sizeof path)) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"missing path\"}");
        return;
    }
    if (!cdi_media_mount(path)) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"disc mount failed\"}");
        return;
    }
    resp_disc_state(out, outlen);
}

static void resp_eject_disc(char *out, int outlen) {
    cdi_media_eject();
    resp_disc_state(out, outlen);
}

static void resp_miss(char *out, int outlen) {
    int n = snprintf(out, outlen,
        "{\"ok\":true,\"count\":%u,\"last_addr\":%u,\"last_frame\":%llu,\"unique\":[",
        g_miss_count_any, g_miss_last_addr, (unsigned long long)g_miss_last_frame);
    for (int i = 0; i < g_miss_unique_count && n < outlen; i++)
        n += snprintf(out + n, outlen - n, "%s%u", i ? "," : "", g_miss_unique_addrs[i]);
    snprintf(out + n, outlen - n, "]}");
}

static void resp_read_mem(const char *line, char *out, int outlen) {
    uint64_t addr = 0, len = 16;
    if (!json_int(line, "addr", &addr)) { snprintf(out, outlen, "{\"ok\":false,\"error\":\"addr required\"}"); return; }
    json_int(line, "len", &len);
    if (len > 4096) len = 4096;
    int n = snprintf(out, outlen, "{\"ok\":true,\"addr\":%u,\"bytes\":\"", (uint32_t)addr);
    for (uint64_t i = 0; i < len && n < outlen - 4; i++) {
        uint8_t b;
        if (debug_peek8((uint32_t)(addr + i), &b)) n += snprintf(out + n, outlen - n, "%02X", b);
        else                                       n += snprintf(out + n, outlen - n, "--");
    }
    snprintf(out + n, outlen - n, "\"}");
}

static void resp_trace(const char *line, char *out, int outlen) {
    uint64_t count = 16, from = 0;
    json_int(line, "count", &count);
    if (count > 256) count = 256;
    static CdiTraceRecord recs[256];
    int got;
    uint64_t first = 0;
    int have_from = json_int(line, "from", &from);
    if (have_from) got = trace_range(recs, from, (int)count, &first);   /* forward from seq */
    else           got = trace_tail(recs, (int)count);                  /* most-recent tail */
    int n = snprintf(out, outlen, "{\"ok\":true,\"total\":%llu,\"records\":[",
                     (unsigned long long)s_trace_seq);
    for (int i = 0; i < got && n < outlen - 400; i++) {
        const M68KState *c = &recs[i].cpu;
        n += snprintf(out + n, outlen - n,
            "%s{\"seq\":%llu,\"pc\":%u,\"op\":%u,\"sr\":%u", i ? "," : "",
            (unsigned long long)recs[i].seq, c->PC, recs[i].opcode, c->SR);
        for (int r = 0; r < 8; r++) n += snprintf(out + n, outlen - n, ",\"d%d\":%u", r, c->D[r]);
        for (int r = 0; r < 8; r++) n += snprintf(out + n, outlen - n, ",\"a%d\":%u", r, c->A[r]);
        n += snprintf(out + n, outlen - n, ",\"a7top\":%u,\"frame\":%u,\"tcyc\":%llu",
                      recs[i].a7_top, recs[i].frame, (unsigned long long)recs[i].total_cyc);
        /* MC-CDI-016 (COSIM-SPEC.md §2a/§4): usp/ssp must be emitted in the
         * CANONICAL form (matching the oracle, which is always canonical via
         * its A7-alias). The native M68KState stores the INACTIVE shadow in
         * .USP/.SSP — the ACTIVE role's live value is in .A[7] and the
         * matching shadow field is stale. Raw-emitting .USP/.SSP would
         * false-diverge against the oracle throughout supervisor mode.
         * ram0_h/ram1_h are 64-bit hashes emitted as lowercase 16-char hex
         * STRINGS (not JSON numbers) to avoid float precision loss; the
         * coordinator parses them with int(x, 16). */
        {
            uint32_t _s = c->SR & 0x2000u;   /* S (supervisor) bit */
            uint32_t emit_ssp = _s ? c->A[7] : c->SSP;
            uint32_t emit_usp = _s ? c->USP  : c->A[7];
            n += snprintf(out + n, outlen - n,
                          ",\"usp\":%u,\"ssp\":%u,\"ram0_h\":\"%016llx\",\"ram1_h\":\"%016llx\"",
                          emit_usp, emit_ssp,
                          (unsigned long long)recs[i].ram0_h, (unsigned long long)recs[i].ram1_h);
        }
        n += snprintf(out + n, outlen - n, "}");
    }
    snprintf(out + n, outlen - n, "]}");
}

/* Compact MC-CDI-009 view of the same always-on ring. `tcyc` is sampled at
 * instruction entry, so record N costs tcyc[N+1]-tcyc[N]. */
static void resp_cycle_trace(const char *line, char *out, int outlen) {
    uint64_t count = 16, from = 0;
    json_int(line, "count", &count);
    if (count > 512) count = 512;
    static CdiTraceRecord recs[512];
    int got;
    uint64_t first = 0;
    int have_from = json_int(line, "from", &from);
    if (have_from) got = trace_range(recs, from, (int)count, &first);
    else           got = trace_tail(recs, (int)count);
    int n = snprintf(out, outlen, "{\"ok\":true,\"total\":%llu,\"records\":[",
                     (unsigned long long)s_trace_seq);
    for (int i = 0; i < got && n < outlen - 128; i++) {
        n += snprintf(out + n, outlen - n,
                      "%s{\"seq\":%llu,\"pc\":%u,\"op\":%u,\"cycle_seam\":0,\"tcyc\":%llu}",
                      i ? "," : "", (unsigned long long)recs[i].seq,
                      recs[i].cpu.PC, recs[i].opcode,
                      (unsigned long long)recs[i].total_cyc);
    }
    snprintf(out + n, outlen - n, "]}");
}

/* stores: chase a memory-divergence to its writer. Params:
 *   addr   (required) the byte whose writers we want
 *   before (optional) only stores with seq < before (default: all)
 *   from   (optional) scan forward from a store cursor; returns next cursor
 *   count  (optional) how many most-recent matches to return (default 16, max 64)
 * Returns matches oldest-first (so the LAST element is the most recent writer),
 * scanning the ring backward. A store matches if its [addr, addr+size) covers
 * the queried byte. */
static void resp_stores(const char *line, char *out, int outlen) {
    uint64_t addr = 0, before = 0, from = 0, count = 16;
    if (!json_int(line, "addr", &addr)) { snprintf(out, outlen, "{\"ok\":false,\"error\":\"addr required\"}"); return; }
    int have_before = json_int(line, "before", &before);
    int have_from = json_int(line, "from", &from);
    if (have_from && have_before) {
        snprintf(out, outlen, "{\"ok\":false,\"error\":\"from and before are mutually exclusive\"}");
        return;
    }
    json_int(line, "count", &count);
    if (count > 64) count = 64;

    uint64_t total  = s_store_count;
    uint64_t oldest = total > CDI_STORE_RING_LEN ? total - CDI_STORE_RING_LEN : 0;
    static CdiStoreRecord hits[64];
    uint64_t indices[64];
    int nh = 0;
    uint64_t next = total;
    if (have_from) {
        uint64_t i = from < oldest ? oldest : from;
        if (i > total) i = total;
        for (; i < total && nh < (int)count; i++) {
            const CdiStoreRecord *r = &s_store_ring[i & CDI_STORE_MASK];
            if (addr >= r->addr && addr < (uint64_t)r->addr + r->size) {
                indices[nh] = i;
                hits[nh++] = *r;
            }
        }
        next = i;
    } else {
    /* scan backward; collect up to `count` most-recent covering stores */
    for (uint64_t i = total; i > oldest && nh < (int)count; ) {
        i--;
        const CdiStoreRecord *r = &s_store_ring[i & CDI_STORE_MASK];
        if (have_before && r->seq >= before) continue;
        if (addr >= r->addr && addr < (uint64_t)r->addr + r->size) {
            indices[nh] = i;
            hits[nh++] = *r;
        }
    }
    }
    int n = snprintf(out, outlen, "{\"ok\":true,\"addr\":%u,\"total\":%llu,\"oldest\":%llu,\"next\":%llu,\"records\":[",
                     (uint32_t)addr, (unsigned long long)total, (unsigned long long)oldest,
                     (unsigned long long)next);
    /* emit oldest-first (reverse of the backward scan) */
    for (int j = 0; j < nh && n < outlen - 200; j++) {
        int k = have_from ? j : nh - 1 - j;
        const CdiStoreRecord *r = &hits[k];
        n += snprintf(out + n, outlen - n,
            "%s{\"store\":%llu,\"seq\":%llu,\"frame\":%u,\"pc\":%u,\"addr\":%u,\"val\":%u,\"size\":%u}",
            j ? "," : "", (unsigned long long)indices[k], (unsigned long long)r->seq,
            r->frame, r->pc, r->addr, r->val, r->size);
    }
    snprintf(out + n, outlen - n, "]}");
}

/* interp_report: classify the hybrid-interpreter fallback. Params:
 *   count  (optional) top PCs by instruction count to return (default 40, max 200)
 *   reason (optional) restrict the top-PC list to PCs that saw this reason index
 *   reset  (optional) zero ALL counters AFTER building the response (window scoping)
 * by_reason / by_region are arrays indexed by the FB_* / FB_REG_* enums (the
 * client labels them). `native` is g_native_insn_count for the recompiled-vs-
 * interpreted ratio. Always-on aggregate; reads are racy but monotonic. */
static void resp_interp_report(const char *line, char *out, int outlen) {
    uint64_t count = 40, reason_filter = 0, reset = 0;
    json_int(line, "count", &count);
    int have_reason = json_int(line, "reason", &reason_filter);
    json_int(line, "reset", &reset);
    if (count > 200) count = 200;

    /* Top-K by count: insertion into a descending buffer (O(distinct * cap)). */
    static CdiFbSlot top[200];
    int cap = (int)count, have = 0;
    for (uint32_t i = 0; i < CDI_FB_HASH_LEN; i++) {
        const CdiFbSlot *s = &s_fb_hash[i];
        if (s->count == 0) continue;
        if (have_reason && !(s->reason_mask & (1u << (uint32_t)reason_filter))) continue;
        if (have < cap) {
            int j = have++;
            while (j > 0 && top[j - 1].count < s->count) { top[j] = top[j - 1]; j--; }
            top[j] = *s;
        } else if (cap > 0 && s->count > top[have - 1].count) {
            int j = have - 1;
            while (j > 0 && top[j - 1].count < s->count) { top[j] = top[j - 1]; j--; }
            top[j] = *s;
        }
    }

    int n = snprintf(out, outlen,
        "{\"ok\":true,\"total\":%llu,\"native\":%llu,\"distinct\":%u,\"dropped\":%llu,"
        "\"by_reason\":[",
        (unsigned long long)s_fb_total, (unsigned long long)g_native_insn_count,
        s_fb_distinct, (unsigned long long)s_fb_dropped);
    for (int r = 0; r < FB_REASON_COUNT && n < outlen; r++)
        n += snprintf(out + n, outlen - n, "%s%llu", r ? "," : "",
                      (unsigned long long)s_fb_by_reason[r]);
    n += snprintf(out + n, outlen - n, "],\"by_region\":[");
    for (int r = 0; r < FB_REGION_COUNT && n < outlen; r++)
        n += snprintf(out + n, outlen - n, "%s%llu", r ? "," : "",
                      (unsigned long long)s_fb_by_region[r]);
    n += snprintf(out + n, outlen - n, "],\"top\":[");
    for (int k = 0; k < have && n < outlen - 96; k++)
        n += snprintf(out + n, outlen - n,
            "%s{\"pc\":%u,\"count\":%llu,\"reasons\":%u,\"region\":%d}",
            k ? "," : "", top[k].pc, (unsigned long long)top[k].count,
            top[k].reason_mask, fb_region_of(top[k].pc));
    snprintf(out + n, outlen - n, "]}");

    if (reset) fb_reset();
}

/* indirect_targets: distinct genuinely uncovered control-flow entries. Emitted
 * unsorted; the collector sorts + filters in-ROM. Capped by the 64K response
 * buffer (count is small). */
static void resp_indirect_targets(char *out, int outlen) {
    int n = snprintf(out, outlen, "{\"ok\":true,\"count\":%d,\"targets\":[", s_it_count);
    for (int i = 0; i < s_it_count && n < outlen - 16; i++)
        n += snprintf(out + n, outlen - n, "%s%u", i ? "," : "", s_it_addr[i]);
    snprintf(out + n, outlen - n, "]}");
}

#ifdef CDI_COSIM
/* cosim_full_ram_hash (MC-CDI-016, COSIM-SPEC.md §5): recompute BOTH bank
 * hashes from scratch over live RAM — NOT the incremental page_hash array —
 * and return them alongside the INCREMENTAL hash (cdi_cosim_ram_hash, dirty-
 * page refresh + fold) taken at the SAME instant. Gate 4 compares ram*_h vs
 * ram*_h_inc from this one response, which is immune to the one-instruction
 * skew between the parked machine state (pre-seq-N) and the last captured
 * ring record (pre-seq-(N-1)); a mismatch = a missed RAM-write-hook site
 * (COSIM-SPEC.md §3b). */
static void resp_cosim_full_ram_hash(char *out, int outlen) {
    uint64_t r0 = cdi_cosim_full_ram_hash(0);
    uint64_t r1 = cdi_cosim_full_ram_hash(1);
    uint64_t r0i = cdi_cosim_ram_hash(0);
    uint64_t r1i = cdi_cosim_ram_hash(1);
    snprintf(out, outlen,
        "{\"ok\":true,\"seq\":%llu,\"ram0_h\":\"%016llx\",\"ram1_h\":\"%016llx\","
        "\"ram0_h_inc\":\"%016llx\",\"ram1_h_inc\":\"%016llx\"}",
        (unsigned long long)s_trace_seq, (unsigned long long)r0, (unsigned long long)r1,
        (unsigned long long)r0i, (unsigned long long)r1i);
}
#endif

/* Returns 1 to keep the connection open, 0 to close it (quit). */
static int handle_line(const char *line, char *out, int outlen) {
    char cmd[32];
    parse_cmd(line, cmd, sizeof cmd);

    if (!strcmp(cmd, "ping"))               snprintf(out, outlen, "{\"ok\":true,\"pong\":true,\"session\":\"%s\"}", s_cosim_session);
    else if (!strcmp(cmd, "status"))        resp_status(out, outlen);
    else if (!strcmp(cmd,"resume")) {
        if(s_debug_held && !s_resumable_pause)snprintf(out,outlen,"{\"ok\":false,\"error\":\"fatal fault hold cannot resume\"}");
        else {s_resumable_pause=0;snprintf(out,outlen,"{\"ok\":true,\"resume_requested\":true}");}
    }
    else if (!strcmp(cmd,"capture")) { char path[1024]={0};json_str(line,"path",path,sizeof path);int ok=cdi_frontend_capture(path);snprintf(out,outlen,"{\"ok\":%s}",ok?"true":"false"); }
    else if (!strcmp(cmd,"runtime_quit")) {s_quit_requested=1;s_resumable_pause=0;snprintf(out,outlen,"{\"ok\":true,\"quit_requested\":true}");}
    else if (!strcmp(cmd, "pause"))         resp_pause(out, outlen);
    else if (!strcmp(cmd, "stop_frame"))    resp_stop_frame(line, out, outlen);
    else if (!strcmp(cmd, "stop_pc"))       resp_stop_pc(line, out, outlen);
    else if (!strcmp(cmd, "set_input"))     resp_set_input(line, out, outlen);
    else if (!strcmp(cmd, "emu_ikat_state")) resp_ikat_state(out, outlen);
    else if (!strcmp(cmd, "ikat_events"))    resp_ikat_events(out, outlen);
    else if (!strcmp(cmd, "ciap_events"))    resp_ciap_events(line, out, outlen);
    else if (!strcmp(cmd, "ciap_state"))     resp_ciap_state(out, outlen);
    else if (!strcmp(cmd, "native_state"))   resp_native_state(out, outlen);
    else if (!strcmp(cmd, "native_events"))  resp_native_events(line, out, outlen);
    else if (!strcmp(cmd, "module_targets")) resp_module_targets(line, out, outlen);
    else if (!strcmp(cmd, "video_frame"))    resp_video_frame(out, outlen);
    else if (!strcmp(cmd, "audio_state"))    resp_audio_state(out, outlen);
    else if (!strcmp(cmd, "audio_delivery")) resp_audio_delivery(out, outlen);
    else if (!strcmp(cmd, "render_state")) cdi_render_profile_state(out,outlen);
    else if (!strcmp(cmd, "frame_hashes"))   resp_frame_hashes(line, out, outlen);
    else if (!strcmp(cmd, "driver_requests")) resp_driver_requests(line,out,outlen);
    else if (!strcmp(cmd, "video_scanline")) resp_video_scanline(line, out, outlen);
    else if (!strcmp(cmd, "video_plane"))    resp_video_plane(line, out, outlen);
    else if (!strcmp(cmd, "video_state"))    resp_video_state(out, outlen);
    else if (!strcmp(cmd, "loader_jobs")) {
        CdiLoaderJobState job;
        cdi_loader_job_state(&job);
        snprintf(out,outlen,"{\"ok\":true,\"spans\":%llu,\"words\":%llu,\"interrupted\":%llu,\"yielded\":%llu}",
            (unsigned long long)job.spans,(unsigned long long)job.words,
            (unsigned long long)job.interrupted,(unsigned long long)job.yielded);
    }
    else if (!strcmp(cmd, "drawing_jobs")) {
        CdiDrawingJobState job;cdi_drawing_job_state(&job);
        snprintf(out,outlen,"{\"ok\":true,\"jobs\":%llu,\"empty_checks\":%llu,\"callbacks\":%llu,\"interrupted\":%llu,\"fallbacks\":%llu}",
            (unsigned long long)job.jobs,(unsigned long long)job.empty_checks,
            (unsigned long long)job.callbacks,(unsigned long long)job.interrupted,(unsigned long long)job.fallbacks);
    }
    else if (!strcmp(cmd, "memory_jobs")) {
        CdiMemoryJobState job;cdi_memory_job_state(&job);
        snprintf(out,outlen,"{\"ok\":true,\"jobs\":%llu,\"bytes\":%llu,\"rows\":%llu,\"interrupted\":%llu,\"fallbacks\":%llu}",
            (unsigned long long)job.jobs,(unsigned long long)job.bytes,(unsigned long long)job.rows,
            (unsigned long long)job.interrupted,(unsigned long long)job.fallbacks);
    }
    else if (!strcmp(cmd, "service_jobs")) {
        CdiServiceJobState job;cdi_service_job_state(&job);
        snprintf(out,outlen,"{\"ok\":true,\"jobs\":%llu,\"errors\":%llu,\"interrupted\":%llu,\"fallbacks\":%llu}",
            (unsigned long long)job.jobs,(unsigned long long)job.errors,
            (unsigned long long)job.interrupted,(unsigned long long)job.fallbacks);
    }
    else if (!strcmp(cmd, "streaming_jobs")) {
        CdiStreamingJobState job;cdi_streaming_job_state(&job);
        snprintf(out,outlen,"{\"ok\":true,\"jobs\":%llu,\"deferred_quanta\":%llu,\"materializations\":%llu}",
            (unsigned long long)job.jobs,(unsigned long long)job.deferred_quanta,
            (unsigned long long)job.materializations);
    }
    else if (!strcmp(cmd, "board_jobs")) {
        CdiBoardJobState job;cdi_board_job_state(&job);
        snprintf(out,outlen,"{\"ok\":true,\"jobs\":%llu,\"quiet_quanta\":%llu,\"faithful_quanta\":%llu,\"observation_exits\":%llu}",
            (unsigned long long)job.jobs,(unsigned long long)job.quiet_quanta,
            (unsigned long long)job.faithful_quanta,(unsigned long long)job.observation_exits);
    }
    else if (!strcmp(cmd, "video_clut"))     resp_video_clut(out, outlen);
    else if (!strcmp(cmd, "disc_state"))     resp_disc_state(out, outlen);
    else if (!strcmp(cmd, "mount_disc"))     resp_mount_disc(line, out, outlen);
    else if (!strcmp(cmd, "eject_disc"))     resp_eject_disc(out, outlen);
    else if (!strcmp(cmd, "irq_events"))    resp_irq_events(out, outlen);
    else if (!strcmp(cmd, "get_registers")) resp_registers(out, outlen);
    else if (!strcmp(cmd, "read_mem"))      resp_read_mem(line, out, outlen);
    else if (!strcmp(cmd, "trace"))         resp_trace(line, out, outlen);
    else if (!strcmp(cmd, "cycle_trace"))   resp_cycle_trace(line, out, outlen);
    else if (!strcmp(cmd, "stores"))        resp_stores(line, out, outlen);
    else if (!strcmp(cmd, "interp_report")) resp_interp_report(line, out, outlen);
    else if (!strcmp(cmd, "indirect_targets")) resp_indirect_targets(out, outlen);
    else if (!strcmp(cmd, "dispatch_miss_info")) resp_miss(out, outlen);
#ifdef CDI_COSIM
    else if (!strcmp(cmd, "cosim_full_ram_hash")) resp_cosim_full_ram_hash(out, outlen);
#endif
    else if (!strcmp(cmd, "quit"))        { snprintf(out, outlen, "{\"ok\":true,\"bye\":true}"); return 0; }
    else snprintf(out, outlen, "{\"ok\":false,\"error\":\"unknown cmd '%s'\"}", cmd);
    return 1;
}

/* ====================================================================== */
/*  Threaded TCP server                                                   */
/* ====================================================================== */
static int s_port = 0;

static void shared_command(void *user,DiagServer *server,const char *line) {
    (void)user;char out[65536];
    int keep=handle_line(line,out,sizeof out);
    diag_server_reply(server,out);
    if(!keep)diag_server_disconnect(server);
}
void debug_server_init(int port) {
    s_port=port;s_server=diag_server_create((uint16_t)port);
    if(getenv("CDI_START_PAUSED"))atomic_store(&s_pause_requested,1);
    if(!s_server || !diag_server_raw_handler(s_server,shared_command,NULL)) {
        fprintf(stderr,"[dbg] shared diagnostics transport failed on :%d\n",port);abort();
    }
}
void debug_server_poll(void) {
    if(s_server && !diag_server_poll(s_server)){fprintf(stderr,"[dbg] transport failure\n");abort();}
}
void debug_server_frontend_active(int active) {s_frontend_active=active;}
static void debug_pause_hold(void) {
    debug_cost_wait_begin();
    cdi_streaming_sync();cdi_loader_sync_cpu();cdi_drawing_sync_cpu();cdi_service_sync_cpu();
    s_debug_held=1;s_resumable_pause=1;
    while(s_resumable_pause) {
        debug_server_poll();
        if(s_frontend_active && !cdi_frontend_pump()){s_quit_requested=1;s_resumable_pause=0;}
#ifdef _WIN32
        Sleep(1);
#else
        struct timespec ts={0,1000000};nanosleep(&ts,NULL);
#endif
    }
    s_debug_held=0;
    debug_cost_wait_end();
}
/* When set (--fault-hold), a fatal fault freezes the process here instead of
 * aborting, so the always-on rings stay queryable at the fault point (the whole
 * boot trace is preserved for first-divergence). The server thread keeps
 * answering while the main thread is parked. */
int g_hold_on_fault = 0;
int debug_board_job_allowed(void) {
    return debug_native_job_allowed(0,UINT32_MAX) &&
        !atomic_load_explicit(&s_pause_requested,memory_order_acquire);
}

void cdi_fault_hold(void) {
    cdi_streaming_sync();
    cdi_loader_sync_cpu();
    cdi_drawing_sync_cpu();
    cdi_service_sync_cpu();
    s_debug_held = 1;   /* status reports "held":1 — distinct from g_halted (STOP) */
    fprintf(stderr, "[fault-hold] frozen at fault; rings live on :%d for inspection. "
                    "Ctrl-C to exit.\n", s_port);
    fflush(stderr);
    for (;;) {
#ifdef _WIN32
        debug_server_poll();Sleep(1);
#else
        debug_server_poll();struct timespec ts = { 0, 1000000 }; nanosleep(&ts, NULL);
#endif
    }
}

#endif /* CDIRECOMP_DEVELOPMENT */
