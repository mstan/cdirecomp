/*
 * runtime.c — CPU-state ABI, exception handling, frame pacing, dispatch-miss
 * accounting. The non-memory half of the contract in cdi_runtime.h.
 *
 * Skeleton state: control-flow plumbing is in place; the pieces that need a
 * running CD-RTOS (boot, pacing, interrupts) FAIL LOUD rather than pretending.
 */
#include "cdi_runtime.h"
#include "debug_server.h"
#include "m68k_interp.h"
#include "cdi_native.h"
#include "cdi_loader_jobs.h"
#include "cdi_drawing_jobs.h"
#include "cdi_memory_jobs.h"
#include "cdi_service_jobs.h"
#include "cdi_board_jobs.h"
#include <retro_presentation/pacing.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

/* Generated dispatch-table lookup (bios/generated/cdrtos_dispatch.c). */
int      game_dispatch_has_addr(uint32_t addr);

/* Is `addr` the entry of a statically recompiled function? (Used by the hybrid
 * interpreter to know when it has re-entered recompiled territory.) */
int dispatch_has_addr(uint32_t addr) {
    addr &= 0xFFFFFFu;
    return game_dispatch_has_addr(addr) || cdi_native_has_address(addr);
}

/* ---- Hybrid interpreter handoff (MC-CDI-011) ----
 * CD-RTOS builds vector stubs and relocates modules into RAM, so indirect
 * control flow reaches code the static recompiler never saw (a "dispatch
 * miss"). Rather than no-op it, interpret the un-recompiled gap on the clean-
 * room m68k_interp until execution re-enters a recompiled function, then resume
 * native there. `ret` is the return address on the guest stack (optional stop).
 * A nested entry has its own interpreter step/bus-error frame. Unsupported
 * instructions fail explicitly; a failed handoff never pretends to return. */
static int s_in_hybrid = 0;
static uint64_t s_hybrid_entries, s_nested_hybrid_entries, s_hybrid_halts;

/* One-shot fallback-reason override for the NEXT interpreter entry. recomp_bus_error
 * dispatches the OS-9 bus handler a moment later via the trampoline (→
 * recomp_top_resume), with no intervening interpreter run, so a one-shot set here
 * is consumed exactly there. Default attribution otherwise comes from the entry. */
static int s_pending_fallback_reason = FB_NONE;

static int hybrid_enter(uint32_t target, uint32_t ret) {
    s_hybrid_entries++;
    if (s_in_hybrid) s_nested_hybrid_entries++;
    s_in_hybrid++;
    genesis_log_dispatch_miss(target);
    int saved_reason = g_fallback_reason;
    g_fallback_reason = FB_DISPATCH_MISS;   /* attribute this run: no compiled function */
    M68kiStatus st = m68k_interp_run_until_known(target, ret);
    g_fallback_reason = saved_reason;
    s_in_hybrid--;

    if (st == (M68kiStatus)M68KI_REENTER) {
        /* This is only an inner native segment boundary: its flat terminal RTS
         * leaves the current guest return on A7. Preserve recomp_call_addr's
         * return-contract flag so the original generated dynamic-call site can
         * pop and validate that slot (including a rewritten OS-9 return). */
        recomp_call_addr(g_cpu.PC);
        return 1;
    }
    if (st == M68KI_OK) {
        /* The interpreter reached `ret` itself, so its RTS/JMP already made the
         * guest PC/A7 authoritative and the generated caller must not pop. */
        g_call_was_hybrid = 1;
        return 1;
    }

    fprintf(stderr, "[hybrid] interp halt(%d) entering $%06X: opcode $%04X at $%06X\n",
            st, target, g_m68ki_bad_op, g_m68ki_bad_pc);
    debug_dump_fault_trail("hybrid interp halt");
    s_hybrid_halts++;
    runtime_report_execution();
    exit(2);
}

/* Depth-0 resume for the top-level trampoline. See cdi_runtime.h. A recompiled
 * entry is dispatched flat-call (its RTS bottoms back to the loop, which then
 * follows [A7] for the next return). A non-entry target is interpreted with NO
 * ret-stop: its RTS self-pops the next return and execution FLOWS into it, so we
 * run until re-entering a recompiled entry, then dispatch that. This is what the
 * loop's plain [A7]-follow gets wrong for the `pea ret; pea tgt; rts` idiom — the
 * hybrid callee pops `ret` itself, and a second [A7]-follow would double-pop. */
void recomp_top_resume(uint32_t addr) {
    addr &= 0xFFFFFFu;
    /* This is the depth-zero trampoline: every C frame from the previous
     * dispatch has either returned normally or was abandoned by the bus/IRQ
     * longjmp landing pad in main.c.  In the latter case hybrid_enter() cannot
     * run its ordinary cleanup, so its recursion guard would otherwise remain
     * stale and reject the next legitimate RAM stub (observed after an IKAT
     * IRQ: TRAP #0 -> $00062C was logged as a dispatch miss).  Re-establish the
     * depth-zero invariant here. Nested calls keep independent step landing
     * pads and return through their own guest-stack contract. */
    s_in_hybrid = 0;
    if (dispatch_has_addr(addr)) {
        recomp_call_addr(addr);              /* recompiled entry: flat-call */
        return;
    }
    /* A generated ROM instruction boundary is covered by the async native
     * resume map and returned above. Reaching this fallback therefore means the
     * PC belongs to RAM or to a genuinely undiscovered ROM CFG. Record only
     * that exact entry, not every instruction the interpreter subsequently
     * executes. */
#if CDIRECOMP_DEVELOPMENT
    debug_record_indirect_target(addr);
#endif
    genesis_log_dispatch_miss(addr);
    /* Attribute this interpreter run: a bus/exception handler dispatched via the
     * trampoline carries a one-shot reason; otherwise it's a plain depth-0 target. */
    g_fallback_reason = s_pending_fallback_reason ? s_pending_fallback_reason : FB_TOP_RESUME;
    s_pending_fallback_reason = FB_NONE;
    M68kiStatus st = m68k_interp_run_until_known(addr, 0);  /* stop_pc=0: no ret-stop */
    if (st == (M68kiStatus)M68KI_REENTER) {
        recomp_call_addr(g_cpu.PC);          /* re-entered recompiled territory */
        return;
    }
    if (st == M68KI_OK) return;              /* interpreted to a clean halt/stop */
    fprintf(stderr, "[top-resume] interp halt(%d) at $%06X: opcode $%04X at $%06X\n",
            st, addr, g_m68ki_bad_op, g_m68ki_bad_pc);
    debug_dump_fault_trail("top-resume interp halt");
    s_hybrid_halts++;
    runtime_report_execution();
    exit(2);
}

/* ---- CPU + ABI globals (generated code references these) ---- */
M68KState g_cpu;
uint64_t  g_frame_count       = 0;
uint64_t  g_total_cycles      = 0;   /* sum of every mcd212_tick input = the SCC68070
                                      * clock the MCD212 runs on; sampled per sequence
                                      * to localize under/over-counts (MC-CDI-009). */
uint64_t  g_native_insn_count = 0;
uint64_t  g_hle_operation_count = 0;
uint32_t  g_cycle_accumulator = 0;
uint32_t  g_vblank_threshold  = 0;
uint32_t  g_audio_cycle_counter = 0;

void runtime_report_execution(void) {
    uint64_t interpreted=debug_interpreted_instructions();
    long double total=(long double)g_native_insn_count+(long double)interpreted;
    double native_percent=total?(double)((long double)g_native_insn_count*100.0L/total):0.0;
    double interpreted_percent=total?(double)((long double)interpreted*100.0L/total):0.0;
    CdiDrawingJobState drawing;CdiMemoryJobState memory;CdiServiceJobState service;
    CdiNativeState modules;
    cdi_drawing_job_state(&drawing);cdi_memory_job_state(&memory);
    cdi_service_job_state(&service);cdi_native_state(&modules);
    fprintf(stderr,"[cdi-execution] cpu unit=instructions native=%llu interpreted=%llu native_percent=%.6f interpreted_percent=%.6f dispatch_misses=%u hybrid_entries=%llu nested_entries=%llu unsupported_halts=%llu\n",
        (unsigned long long)g_native_insn_count,(unsigned long long)interpreted,
        native_percent,interpreted_percent,g_miss_count_any,
        (unsigned long long)s_hybrid_entries,(unsigned long long)s_nested_hybrid_entries,
        (unsigned long long)s_hybrid_halts);
    fprintf(stderr,"[cdi-execution] hle unit=job-operations operations=%llu drawing_declines=%llu memory_declines=%llu service_declines=%llu\n",
        (unsigned long long)g_hle_operation_count,(unsigned long long)drawing.fallbacks,
        (unsigned long long)memory.fallbacks,(unsigned long long)service.fallbacks);
    fprintf(stderr,"[cdi-execution] modules active=%u bindings=%llu guarded_writes=%llu identity_invalidations=%llu identity_rejections=%llu; audio=emulated-XA-ADPCM\n",
        modules.active,(unsigned long long)modules.bindings,(unsigned long long)modules.guarded_writes,
        (unsigned long long)modules.invalidations,(unsigned long long)modules.identity_rejections);
}

static int s_rte_pending = 0;
int *g_rte_pending_ptr = &s_rte_pending;
int  g_early_return    = 0;
int  g_rte_resume      = 0;   /* recompiled RTE → resume at g_cpu.PC in the trampoline */

/* ---- Context-switch redirect (MC-CDI-012) ----
 * When a recompiled callee's subtree rewrites its stacked return address (the
 * OS-9 dispatcher resuming a different process at a saved PC), the JSR site that
 * detects it can't just continue at its static continuation — that belongs to
 * the OUTGOING context. Unlike g_rte_pending (which the immediate caller clears
 * to unwind one level), g_redirect_pending propagates up through EVERY C frame
 * uncleared, until the top-level trampoline in main() re-dispatches g_cpu.PC at
 * C-stack depth ~0. This is the faithful model the flat-call scheme lacks: a
 * context switch abandons the outgoing process's C frames rather than returning
 * through them. */
int      g_redirect_pending = 0;
uint32_t g_redirect_addr    = 0;
/* Set by recomp_dispatch_once / recomp_call_func to record whether the LAST
 * dispatched call ran in the hybrid interpreter (1) or was flat-called as a
 * recompiled function (0). A JSR site reads it to decide whether to apply its
 * flat-call JSR-pop: a hybrid callee already advanced the real guest A7/PC, so
 * the caller must NOT pop again (guest-stack dispatcher, stage 1). */
int      g_call_was_hybrid  = 0;

/* Set when the CPU executes STOP (shell idle waits here for an interrupt). The
 * top-level trampoline stops following the guest stack once halted; MC-CDI-007
 * will resume it on an IRQ above the SR I-mask. */
int g_halted = 0;

/* Faulting opcode for the bus/address-error frame's IRC/IR (see cdi_runtime.h). */
uint16_t g_fault_opcode = 0;
/* Faulting DATA address for the bus/address-error frame's TPF (see cdi_runtime.h). */
uint32_t g_fault_addr = 0;

/* Initial supervisor stack pointer, captured at boot (main.c). recomp_push_return
 * clamps A7 back to this when the flat-call model lets the guest stack drift
 * above its base (mirrors segagenesisrecomp's g_game_layout.initial_ssp). */
uint32_t g_recomp_initial_ssp = 0;

/* ---- Interrupt request state ----
 * Devices assert external or SCC68070 on-chip inputs here. Delivery occurs at
 * the universal instruction-entry safepoint and from the persistent STOP loop. */
uint32_t g_irq_pending = 0;
static uint32_t s_irq_onchip_pending = 0;
static uint8_t s_irq_external_vector[8];

void runtime_reset_cpu_interrupt_state(void) {
    g_irq_pending = 0;
    s_irq_onchip_pending = 0;
    memset(s_irq_external_vector, 0, sizeof s_irq_external_vector);
    g_halted = 0;
    g_early_return = 0;
    g_rte_resume = 0;
    g_redirect_pending = 0;
    g_redirect_addr = 0;
    s_rte_pending = 0;
    s_in_hybrid = 0;
    s_pending_fallback_reason = FB_NONE;
    g_cycle_accumulator = 0;
    g_audio_cycle_counter = 0;
}

void cdi_irq_raise(uint8_t level) {
    if (!level || level > 7) return;
    s_irq_external_vector[level] = 0;
    g_irq_pending |= (1u << level);
#if CDIRECOMP_DEVELOPMENT
    debug_record_irq_raise(level);
#endif
}

void cdi_irq_raise_vector(uint8_t level, uint8_t vector) {
    if (!level || level > 7) return;
    s_irq_external_vector[level] = vector;
    g_irq_pending |= (1u << level);
#if CDIRECOMP_DEVELOPMENT
    debug_record_irq_raise(level);
#endif
}

void cdi_irq_clear(uint8_t level) {
    if (!level || level > 7) return;
    g_irq_pending &= ~(1u << level);
    s_irq_external_vector[level] = 0;
}

void cdi_irq_raise_onchip(uint8_t input) {
    uint8_t lir = periph_lir();
    uint8_t level = input == 1 ? (uint8_t)((lir >> 4) & 7) :
                    input == 2 ? (uint8_t)(lir & 7) : 0;
    cdi_irq_raise_onchip_level(level);
}

void cdi_irq_raise_onchip_level(uint8_t level) {
    if (!level || level > 7) return;
    s_irq_onchip_pending |= 1u << level;
#if CDIRECOMP_DEVELOPMENT
    debug_record_irq_raise(level);
#endif
}

/* ---- Dispatch-miss monitor ---- */
uint32_t g_miss_count_any = 0;
uint32_t g_main_reset_count = 0;
uint32_t g_miss_last_addr = 0;
uint64_t g_miss_last_frame = 0;
uint32_t g_miss_unique_addrs[CDI_MAX_MISS_UNIQUE];
int      g_miss_unique_count = 0;

void genesis_log_dispatch_miss(uint32_t addr) {
    g_miss_count_any++;
    g_miss_last_addr  = addr;
    g_miss_last_frame = g_frame_count;
    for (int i = 0; i < g_miss_unique_count; i++)
        if (g_miss_unique_addrs[i] == addr) return;
    /* Counts above remain exhaustive. Once bounded address detail fills,
     * don't print the same unretained targets on every fallback entry. */
    if (g_miss_unique_count >= CDI_MAX_MISS_UNIQUE) return;
    g_miss_unique_addrs[g_miss_unique_count++] = addr;
    fprintf(stderr, "[dispatch-miss] no generated function at $%08X (frame %llu)\n",
            addr, (unsigned long long)g_frame_count);
}

/* Generated dispatch calls this before logging a miss. We treat a miss as a
 * hybrid-interpreter handoff: the target was reached via a recomp JSR/exception
 * that left a return address on the guest stack, so interpret from there. */
int game_dispatch_override(uint32_t addr) {
    if (cdi_native_dispatch(addr)) { g_call_was_hybrid=0;return 1; }
#if CDIRECOMP_DEVELOPMENT
    debug_record_indirect_target(addr);   /* trace-guided discovery seed */
#endif
    return hybrid_enter(addr, m68k_read32(g_cpu.A[7]));
}

/* JSR/BSR return-address push onto the guest supervisor stack. The flat-call
 * model returns control via the C stack (RTS = C `return`), so this exists to
 * keep the guest A7 frame consistent for code that inspects or pops the return
 * address. Mirrors segagenesisrecomp glue.c. */
void recomp_push_return(uint32_t ret_addr) {
    /* A faithful JSR/BSR push: A7 -= 4; [A7] = return. NO clamp.
     *
     * The old code reset A7 to the boot SSP whenever A7 > initial_ssp (a flat-
     * call band-aid). That is wrong once OS-9's dispatcher switches to another
     * task's stack (MOVE.L Dn,A7 to a HIGHER address, then JSRs on it): the
     * clamp dragged A7 from the new stack ($2CD8) back to $14FC, corrupting it —
     * the divergence at JSR $40433A -> $40636A. Removing it lets the boot run
     * faithfully through the context switch; validated no-divergence over
     * [1,421871) (844 benign re-syncs) up to the first real OS-9 TRAP #0. (Full
     * guest-A7 authority — RTS popping [A7] — is the dispatcher migration; this
     * push is already correct on its own.) */
    g_cpu.A[7] -= 4;
    m68k_write32(g_cpu.A[7], ret_addr & 0xFFFFFFu);
}

/* ---- Runtime init ---- */
void runtime_init(void) {
    memset(&g_cpu, 0, sizeof g_cpu);
    cdi_loader_reset();
    cdi_native_reset();
    cdi_drawing_reset();
    cdi_memory_reset();
    cdi_service_reset();
    /* SCC68070 reset entry costs 43 processor clocks. Native seeds the
     * post-reset registers directly, so carry that exception
     * time in the first generated instruction's accumulator: seq 0 remains the
     * pre-instruction timestamp, while seq 1 observes reset + opcode time.
     * This phase matters to every
     * cycle-driven peripheral, notably the SCC68070 timer. */
    g_cycle_accumulator = 43;
    /* TODO MC-CDI-001: load CD-RTOS system ROM, run the OS-9 module loader to
     * relocate the boot module (cdi_hotel) into RAM, then seed g_cpu.A[7]/PC
     * from its execution entry. Until then there is no valid start state. */
}

/* ---- Frame pacing / interrupts (need a running CD-RTOS) ---- */
/* Emitted at each instruction's END for cycle accounting. We drain the
 * accumulated cycles into the MCD212 display-timing model so its DA bit (which
 * the boot polls) advances with execution. Trace sampling lives at instruction
 * ENTRY (debug_trace_block), so this is purely the cycle/VSYNC checkpoint. */
void glue_check_vblank(void) {
    mcd212_tick(g_cycle_accumulator);
    g_cycle_accumulator = 0;
}
void runtime_defer_exception_cycles(uint32_t cycles) {
    /* The runtime schedules exception entry and the handler's first instruction
     * in one device-time quantum. A second exception raised by that first
     * instruction belongs to the following quantum, so finish any older batch
     * before replacing it. */
    if (g_cycle_accumulator) glue_check_vblank();
    g_cycle_accumulator = cycles;
    g_audio_cycle_counter += cycles;
}
void glue_yield_for_vblank(void)        { /* TODO MC-CDI-007: fiber yield for frame pacing */ }
void glue_yield_for_interrupt_poll(void){ /* TODO MC-CDI-007 */ }
void runtime_request_vblank(void)       { /* TODO MC-CDI-007 */ }

/* Player pacing (MC-CDI-007). A stopped SCC68070 is serviced in 25-cycle
 * quanta, and timer IRQs periodically wake the shell into active execution.
 * Pace the complete cycle stream rather than only STOP quanta; otherwise those
 * active bursts make the display/RTC run faster than wall time. Deadlines come
 * from recomp-presentation-core's catch-up pacer (the PSX host policy): it
 * carries finite debt and re-anchors only after CDI_PACE_MAX_DEBT_CHUNKS of
 * sustained host stall (~200 ms). Fixed-sequence co-sim leaves pacing
 * disabled. OS waiting stays here: Windows uses a waitable timer, avoiding
 * Sleep(1)'s legacy 15.6-ms granularity. */
#define CDI_CPU_HZ 15104900.0
#define CDI_PACE_CHUNK_CYCLES 151049u  /* almost exactly 10 ms */
#define CDI_PACE_MAX_DEBT_CHUNKS 20u   /* ~200 ms of retained debt */

static int      s_realtime_pacing;
static double   s_realtime_speed = 1.0;
static uint64_t s_pace_pending_cycles;
static double   s_pace_fraction;       /* sub-tick remainder of the guest period */
static RetroCatchupPacer s_pacer;

#ifdef _WIN32
static uint64_t host_frequency(void) {
    static LARGE_INTEGER freq;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    return (uint64_t)freq.QuadPart;
}

static uint64_t host_ticks(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return (uint64_t)now.QuadPart;
}

static void host_wait_until(uint64_t deadline) {
    static HANDLE timer;
    const double frequency = (double)host_frequency();
    if (!timer) {
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
        timer = CreateWaitableTimerExW(NULL, NULL,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timer) timer = CreateWaitableTimerW(NULL, TRUE, NULL);
    }
    for (;;) {
        uint64_t now = host_ticks();
        if (now >= deadline) break;
        double remaining = (double)(deadline - now) / frequency;
        if (remaining > 0.0015 && timer) {
            LARGE_INTEGER due;
            /* Leave ~0.5 ms for scheduler jitter/yielding; relative timers use
             * negative 100-ns intervals. */
            double wait_s = remaining - 0.0005;
            due.QuadPart = -(LONGLONG)(wait_s * 10000000.0);
            if (due.QuadPart == 0) due.QuadPart = -1;
            if (SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE))
                WaitForSingleObject(timer, INFINITE);
            else
                SwitchToThread();
        } else {
            SwitchToThread();
        }
    }
}
#else
static uint64_t host_frequency(void) { return 1000000000ull; }

static uint64_t host_ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void host_wait_until(uint64_t deadline) {
    for (;;) {
        uint64_t now = host_ticks();
        if (now >= deadline) break;
        uint64_t remaining = deadline - now;
        struct timespec ts;
        ts.tv_sec = (time_t)(remaining / 1000000000ull);
        ts.tv_nsec = (long)(remaining % 1000000000ull);
        nanosleep(&ts, NULL);
    }
}
#endif

void runtime_set_realtime_pacing(int enabled) {
    const char *speed = getenv("CDI_PACE_SPEED");
    s_realtime_pacing = enabled != 0;
    s_realtime_speed = speed ? strtod(speed, NULL) : 1.0;
    if (s_realtime_speed < 1.0 || s_realtime_speed > 32.0)
        s_realtime_speed = 1.0;
    s_pace_pending_cycles = 0;
    s_pace_fraction = 0.0;
    s_pacer.next_deadline = 0;
}

void runtime_pace_cycles(uint32_t cycles) {
    if (!s_realtime_pacing) return;
    s_pace_pending_cycles += cycles;
    if (s_pace_pending_cycles < CDI_PACE_CHUNK_CYCLES) return;

    /* Guest cycles -> host counter ticks, keeping the fractional tick so the
     * cadence does not accumulate truncation error. */
    double ticks = (double)s_pace_pending_cycles * (double)host_frequency() /
                   (CDI_CPU_HZ * s_realtime_speed) + s_pace_fraction;
    uint64_t period = (uint64_t)ticks;
    s_pace_fraction = ticks - (double)period;
    s_pace_pending_cycles = 0;
    uint64_t deadline = retro_catchup_frame_deadline(&s_pacer, host_ticks(), period,
                                                     CDI_PACE_MAX_DEBT_CHUNKS);
    if (!deadline) return;
#if CDIRECOMP_DEVELOPMENT
    debug_cost_wait_begin();
#endif
    host_wait_until(deadline);
#if CDIRECOMP_DEVELOPMENT
    debug_cost_wait_end();
#endif
}

unsigned runtime_pacing_quiet_quanta(unsigned maximum) {
    if(!s_realtime_pacing)return maximum;
    if(s_pace_pending_cycles>=CDI_PACE_CHUNK_CYCLES)return 0;
    uint64_t quiet=(CDI_PACE_CHUNK_CYCLES-s_pace_pending_cycles-1u)/25u;
    return quiet<maximum?(unsigned)quiet:maximum;
}

/* Full-SR write with the 68000 A7<->stack-pointer swap. When the S bit flips,
 * A7 aliases a different physical stack pointer: save the current A7 to the
 * outgoing shadow and load the incoming one. See cdi_runtime.h. */
void m68k_set_sr(uint16_t new_sr) {
    uint16_t old = g_cpu.SR;
    g_cpu.SR = new_sr;
    if ((old ^ new_sr) & SR_S) {
        if (old & SR_S) {                 /* supervisor -> user */
            g_cpu.SSP = g_cpu.A[7];
            g_cpu.A[7] = g_cpu.USP;
        } else {                          /* user -> supervisor */
            g_cpu.USP = g_cpu.A[7];
            g_cpu.A[7] = g_cpu.SSP;
        }
    }
}

/* ---- Privileged / exception semantics ---- */
void genesis_reset_devices(void) {
    /* RESET instruction: re-initialise MCD212 / CDIC / SLAVE. TODO MC-CDI-008. */
}
void genesis_stop_until_interrupt(uint16_t sr_imm) {
    m68k_set_sr(sr_imm);   /* STOP loads SR (privileged) — swap A7 if S changes */
    g_halted = 1;   /* the top-level trampoline stops here; MC-CDI-007 will
                     * wake on an IRQ above the I-mask and clear this. */
}
/* SCC68070 exception entry. Frame offsets follow the 68070 hardware manual,
 * section 2.8.2. Build the final frame in ascending address order after one
 * stack reservation instead of reproducing another emulator's push sequence. */
static uint32_t build_exception_frame(uint8_t vec) {
    const int access_fault = vec == 2 || vec == 3;
    const uint32_t transfer_program_fault = g_last_access_addr;
    uint16_t sr = g_cpu.SR;
    uint32_t frame;

    m68k_set_sr((uint16_t)(g_cpu.SR | SR_S));
    g_cpu.A[7] -= access_fault ? 34u : 8u;
    frame = g_cpu.A[7];

    m68k_write16(frame + 0, sr);
    m68k_write32(frame + 2, g_cpu.PC);
    m68k_write16(frame + 6, (uint16_t)((access_fault ? 0xF000u : 0u) |
                                       ((uint16_t)vec << 2)));

    if (access_fault) {
        m68k_write16(frame + 8, 0);                    /* special status word */
        m68k_write16(frame + 10, 0);                   /* MOVEM progress mask */
        m68k_write16(frame + 12, 0);                   /* internal information */
        m68k_write16(frame + 14, 0);                   /* internal information */
        m68k_write32(frame + 16, 0);                   /* transfer pipe data */
        m68k_write32(frame + 20, transfer_program_fault);
        m68k_write32(frame + 24, 0);                   /* data input buffer */
        m68k_write16(frame + 28, g_fault_opcode);      /* instruction register */
        m68k_write16(frame + 30, g_fault_opcode);      /* instruction register C */
        m68k_write16(frame + 32, 0);                   /* internal information */
    }

    uint32_t handler = m68k_read32((uint32_t)vec << 2);
    g_cpu.PC = handler;
    return handler;
}

void m68k_raise_exception_frame(uint8_t vec) {
    build_exception_frame(vec);   /* caller (the interpreter) resumes at the handler */
}

/* ---- Recompiled-tier bus error (MC-CDI-004, recomp half) ----
 * The faulting access in cdi_bus.c has already set g_last_access_addr to the
 * unmapped address (TPF). We cannot return into the half-executed recompiled C
 * function, so build the vector-2 frame here and longjmp to the trampoline's
 * landing pad, which dispatches the handler g_cpu.PC now points at. Disarm first
 * so a fault while building the frame (e.g. a stray push) fails loud rather than
 * recursing — main() re-arms in the setjmp landing. See cdi_runtime.h. */
jmp_buf g_recomp_bus_env;
int     g_recomp_bus_armed = 0;

int recomp_bus_error(uint32_t addr) {
    if (!g_recomp_bus_armed) return 0;   /* no recomp landing pad: fail loud upstream */
    g_recomp_bus_armed = 0;

    uint32_t tpf = g_last_access_addr;    /* the unmapped address (TPF), set by the accessor */

    /* The SCC68070 long frame contains the post-fetch PC and current opcode.
     * g_cpu.PC holds the faulting instruction's address at generated-code entry;
     * decode it to recover its length and opcode. If undecodable, stack the
     * instruction address itself rather than fabricate a length. */
    M68KInstr ins;
    int len = m68k_interp_decode_at(g_cpu.PC, &ins);
    g_fault_opcode = len ? ins.words[0] : (uint16_t)0;
    uint32_t post_fetch = (g_cpu.PC + (uint32_t)(len ? len : 0)) & 0xFFFFFFu;

    g_last_access_addr = tpf;             /* restore TPF (decode read through the bus) */
    g_cpu.PC = post_fetch;                /* stacked PC = post-fetch PC */
    build_exception_frame(2);             /* long frame; sets g_cpu.PC = handler */
    /* Apply exception time with the handler's first instruction. */
    runtime_defer_exception_cycles(158);
    s_pending_fallback_reason = FB_BUS_HANDLER;  /* the handler runs in the interpreter next */
    longjmp(g_recomp_bus_env, 1);
    return 1;                             /* unreachable */
}

/* ---- Level-triggered external-interrupt delivery (MC-CDI-007) ----
 * See cdi_runtime.h for the design. The top-level trampoline arms the landing
 * pad; the per-instruction ENTRY safepoint calls recomp_take_irq(). */
jmp_buf g_recomp_irq_env;
int     g_recomp_irq_armed = 0;

int recomp_pending_irq_level(void) {
    /* Highest set level in the pending bitmask (bit N = level N asserted). */
    for (int lvl = 7; lvl >= 1; lvl--)
        if ((g_irq_pending | s_irq_onchip_pending) & (1u << lvl)) return lvl;
    return 0;
}

uint32_t recomp_pending_irq_mask(void) {
    return g_irq_pending | s_irq_onchip_pending;
}

void recomp_take_irq(void) {
    int lvl = recomp_pending_irq_level();
    if (lvl <= 0) return;
    int ipm = (g_cpu.SR >> 8) & 7;
    /* Mask levels at or below IPM; level 7 is non-maskable. */
    if (lvl != 7 && lvl <= ipm) return;
    if (!g_recomp_irq_armed) return;   /* no landing pad → cannot deliver safely */

    /* Consume the pending edge before delivery. The device re-raises it only
     * on a new interrupt condition, preventing an immediate duplicate entry. */
    int onchip = (s_irq_onchip_pending & (1u << lvl)) != 0;
    if (onchip) s_irq_onchip_pending &= ~(1u << lvl);
    else g_irq_pending &= ~(1u << lvl);
    /* Any accepted external or on-chip interrupt clears the STOP latch. */
    g_halted = 0;

    /* External autovector = 24 + level (vector 26 for the IKAT level-2 line).
     * build_exception_frame stacks SR, the resume PC (g_cpu.PC — the not-yet-
     * executed instruction at this boundary), and the vector-offset word, enters
     * supervisor, and sets g_cpu.PC = read32(vec<<2) = the OS-9 handler. */
    uint8_t vec = onchip ? (uint8_t)(56 + lvl) : s_irq_external_vector[lvl];
    if (!onchip && !vec) vec = (uint8_t)(24 + lvl);
    if (!onchip) s_irq_external_vector[lvl] = 0;
    build_exception_frame(vec);
#if CDIRECOMP_DEVELOPMENT
    if(!onchip && cdic_debug_irq_matches((unsigned)lvl,vec))
        debug_cost_ciap_begin(g_cpu.A[7]);
#endif
    /* Defer the 65-cycle autovector cost into the first ISR instruction. */
    runtime_defer_exception_cycles(65);
    s_pending_fallback_reason = FB_EXCEPTION;   /* the ISR runs in the interpreter next */
    longjmp(g_recomp_irq_env, 1);
}

void m68k_trap_vector(uint8_t vec) {
    /* Every vector — including TRAP #0 (vec 0x20), the OS-9 system-call gateway —
     * goes through the real exception frame + the kernel's installed handler in
     * the vector table. No HLE: the recompiled CD-RTOS kernel services the call
     * (MC-CDI-001). For TRAP #0 the emit has already advanced g_cpu.PC to the
     * inline OS9 service-code word, so build_exception_frame stacks that address;
     * the kernel's F$ dispatcher reads the code there and RTEs past it. */
    uint32_t handler = build_exception_frame(vec);
    /* Address/bus errors reaching this common path queue their 158-cycle
     * exception-entry cost for the handler's first instruction. TRAP #0 does
     * not add anything here: the generated/interpreted TRAP site already queues
     * its 52-cycle cost. */
    if (vec == 2 || vec == 3)
        runtime_defer_exception_cycles(158);
    call_by_address(handler);     /* recompiled handler, or dispatch-miss → RAM-built stub
                                   * needs the hybrid interpreter (MC-CDI-011) */
}
void m68k_illegal_trap(uint32_t pc, uint16_t opcode) {
    fprintf(stderr, "[trap] ILLEGAL/A-line/F-line opcode 0x%04X at PC=$%08X\n", opcode, pc);
    debug_dump_fault_trail("illegal opcode");
    abort();
}

/* MOVEC control-register access. The SCC68070 control-register model is not
 * built yet (TODO MC-CDI-006). Fail loud with the exact control code rather
 * than fabricate a value — the ROM's MOVEC sites are CPU-type-gated cache
 * control (CACR, code 0x002) that never executes on the SCC68070, so reaching
 * here is a genuine surprise worth stopping on. */
uint32_t m68k_movec_read(uint16_t cc) {
    fprintf(stderr, "[movec] read of unmodelled control register 0x%03X at PC=$%08X (TODO MC-CDI-006)\n",
            cc, g_cpu.PC);
    debug_dump_fault_trail("movec read");
    abort();
}
void m68k_movec_write(uint16_t cc, uint32_t val) {
    fprintf(stderr, "[movec] write 0x%08X to unmodelled control register 0x%03X at PC=$%08X (TODO MC-CDI-006)\n",
            val, cc, g_cpu.PC);
    debug_dump_fault_trail("movec write");
    abort();
}

/* ---- Interpreter fallbacks for unresolved dynamic control flow (MC-CDI-011) ----
 * Emitted by generated code at computed JMP sites and unresolved calls. Both
 * route through the same clean-room interpreter handoff. JMP has no fresh
 * return push (the enclosing function's return is already on the stack); a
 * call's return address is at [A7]. */
void hybrid_jmp_interpret(uint32_t target_pc) {
    hybrid_enter(target_pc, m68k_read32(g_cpu.A[7]));
}
void hybrid_call_interpret(uint32_t target_pc) {
    hybrid_enter(target_pc, m68k_read32(g_cpu.A[7]));
}

/* ---- misc ---- */
void log_on_change(const char *label, uint32_t value) {
    static uint32_t last = 0; static const char *last_label = NULL;
    if (label != last_label || value != last) {
        fprintf(stderr, "[log] %s = 0x%08X\n", label, value);
        last = value; last_label = label;
    }
}
