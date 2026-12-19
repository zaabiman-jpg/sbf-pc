/**
 * SH-4 CPU State Implementation
 *
 * Manages CPU state and memory access for statically recompiled
 * Dreamcast/Naomi games. Memory accesses are routed through this layer
 * to handle the memory map, including mirrored regions and hardware registers.
 */

#include "recompiler/sh4_cpu.h"
#include "hal/dc_hardware.h"
#include "hal/pvr2.h"
#include "platform/platform.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Native backtrace of the recompiled call chain.
 *
 * Recompiled functions are ordinary C functions, so the C stack IS the SH-4
 * call chain. cpu->pr and cpu->pc only move on indirect branches, which makes
 * them useless for locating a stall reached through direct calls - this is not.
 * Needs debug info; without a PDB the frames print as bare addresses. */
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#include <intrin.h>
static SH4CPU *g_cpu_ref;

static LONG WINAPI sh4_crash_filter(EXCEPTION_POINTERS *info) {
    printf("[CRASH] exception 0x%08lX at 0x%p\n",
           (unsigned long)info->ExceptionRecord->ExceptionCode,
           info->ExceptionRecord->ExceptionAddress);
    if (info->ExceptionRecord->NumberParameters >= 2)
        printf("[CRASH] accessing 0x%p\n",
               (void *)info->ExceptionRecord->ExceptionInformation[1]);
    if (g_cpu_ref)
        printf("[CRASH] sh4 pc=0x%08X pr=0x%08X sp=0x%08X sr=0x%08X\n",
               g_cpu_ref->pc, g_cpu_ref->pr, g_cpu_ref->r[15], g_cpu_ref->sr);
    fflush(stdout);
    { /* Walk from the faulting context. */
      CONTEXT ctx = *info->ContextRecord;
      STACKFRAME64 f; memset(&f, 0, sizeof f);
      HANDLE proc = GetCurrentProcess(), thr = GetCurrentThread();
      char nbuf[sizeof(SYMBOL_INFO) + 256];
      SYMBOL_INFO *sym = (SYMBOL_INFO *)nbuf;
      SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
      SymInitialize(proc, NULL, TRUE);
      sym->SizeOfStruct = sizeof(SYMBOL_INFO);
      sym->MaxNameLen = 255;
      f.AddrPC.Offset = ctx.Rip;    f.AddrPC.Mode = AddrModeFlat;
      f.AddrFrame.Offset = ctx.Rbp; f.AddrFrame.Mode = AddrModeFlat;
      f.AddrStack.Offset = ctx.Rsp; f.AddrStack.Mode = AddrModeFlat;
      printf("[CRASH] rip=0x%llX rsp=0x%llX rbp=0x%llX\n",
             (unsigned long long)ctx.Rip, (unsigned long long)ctx.Rsp,
             (unsigned long long)ctx.Rbp);
      printf("[CRASH] stack:");
      for (int i = 0; i < 32; i++) {
          if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, thr, &f, &ctx,
                           NULL, SymFunctionTableAccess64, SymGetModuleBase64,
                           NULL))
              break;
          if (!f.AddrPC.Offset) break;
          DWORD64 disp = 0;
          if (SymFromAddr(proc, f.AddrPC.Offset, &disp, sym))
              printf(" %s", sym->Name);
          else
              printf(" 0x%llX", (unsigned long long)f.AddrPC.Offset);
      }
      printf("\n"); }
    sh4_dump_native_stack("crash");
    { void dcrecomp_dump_calltrace(int);
      dcrecomp_dump_calltrace(24); }
    fflush(stdout);
    return EXCEPTION_EXECUTE_HANDLER;
}

void sh4_install_crash_handler(void) {
    SetUnhandledExceptionFilter(sh4_crash_filter);
}

void sh4_dump_native_stack(const char *tag) {
    void *frames[40];
    USHORT n = CaptureStackBackTrace(0, 40, frames, NULL);
    HANDLE proc = GetCurrentProcess();
    static int inited = 0;
    if (!inited) {
        SymSetOptions(SYMOPT_DEFERRED_LOADS | SYMOPT_UNDNAME);
        SymInitialize(proc, NULL, TRUE);
        inited = 1;
    }
    char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO *sym = (SYMBOL_INFO *)buf;
    sym->SizeOfStruct = sizeof(SYMBOL_INFO);
    sym->MaxNameLen = 255;
    printf("[STACK %s]", tag);
    for (USHORT i = 0; i < n; i++) {
        DWORD64 disp = 0;
        if (SymFromAddr(proc, (DWORD64)(uintptr_t)frames[i], &disp, sym))
            printf(" %s", sym->Name);
        else
            printf(" 0x%p", frames[i]);
    }
    printf("\n");
}
#else
void sh4_dump_native_stack(const char *tag) { (void)tag; }
#endif

/* Write watchpoint. Set DCRECOMP_WATCH to an address (hex, 0x-prefixed) and
 * every 32-bit write to it prints the value and the recompiled call chain.
 * Answers "which code sets this flag", which grep cannot when the address is
 * register-relative in the generated C. */
uint32_t g_dbg_snd_last_w; unsigned long g_dbg_snd_ring_w;
static void snd_writer_log(SH4CPU *cpu, uint32_t phys, uint32_t val) {
    { uint32_t o = phys - DC_AICA_BASE; if (o >= 0x1EBF00 && o < 0x1F4000) { g_dbg_snd_last_w = o; g_dbg_snd_ring_w++; } }
    static int on = -1; static uint32_t seen[128][2]; static int n;
    if (on < 0) on = getenv("DCRECOMP_SNDWLOG") ? 1 : 0;
    if (!on) return;
    { uint32_t o = phys - DC_AICA_BASE; if (o >= 0x400 && o < 0x500) { printf("[SNDQ] t=%llu fn=%08X pr=%08X [%03X]=%08X\n", (unsigned long long)platform_get_ticks_ms(), cpu->pc, cpu->pr, o, val); return; } }
    for (int i = 0; i < n; i++) if (seen[i][0] == cpu->pc && seen[i][1] == cpu->pr) return;
    if (n >= 128) return;
    seen[n][0] = cpu->pc; seen[n][1] = cpu->pr; n++;
    printf("[SNDW] t=%llu fn=%08X pr=%08X addr=%06X\n", (unsigned long long)platform_get_ticks_ms(), cpu->pc, cpu->pr, phys - DC_AICA_BASE);
}

unsigned long g_dbg_ftrv, g_dbg_fipr, g_dbg_vram32w, g_dbg_vram64w, g_dbg_sndw;
/* The renderer's copy of rendered frames, for CPU reads of the 32-bit VRAM
 * area (see sh4_cpu.h). */
const uint8_t *(*sh4_vram32_read_hook)(uint32_t off32);
volatile int sh4_vram32_hook_armed;
/* The 32-bit VRAM area (0x05000000: framebuffers, the PVR's object lists
 * and background plane) is kept apart from the 64-bit area the textures live
 * in. On hardware the two are the same memory with the banks interleaved; the
 * game never mixes them, but keeping them in one linear array made its
 * background-plane writes land on top of a texture (the lake map tiles). */
static uint8_t *g_vram32;
static inline uint8_t *vram32_ptr(void) {
    if (!g_vram32) g_vram32 = (uint8_t *)calloc(1, DC_VRAM_SIZE);
    return g_vram32;
}
uint8_t *sh4_get_vram32_ptr(void) { return vram32_ptr(); }
static inline const uint8_t *vram32_src(SH4CPU *cpu, uint32_t phys) {
    if (sh4_vram32_hook_armed && sh4_vram32_read_hook) {
        const uint8_t *s = sh4_vram32_read_hook(phys - 0x05000000);
        if (s) return s;
    }
    return vram32_ptr() + (phys - 0x05000000);
}unsigned g_dbg_v32w_bucket[128], g_dbg_v32r_bucket[128];
static SH4CPU *g_cpu_ref;
static uint64_t g_irq_delivered;
static uint64_t g_irq_masked;
static unsigned g_irq_repeats;
static uint32_t g_watch_addr = 0;
static uint32_t g_watch_addr2 = 0;
static int g_watch_init = 0;

static uint32_t translate_addr_cpu(SH4CPU *cpu, uint32_t addr);
static SH4CPU *g_cpu_ref;
static void watch_check(uint32_t addr, uint32_t val) {
    /* DCRECOMP_FTWATCH=addr (+DCRECOMP_FTWATCHLEN): one short line per write,
     * interleaved with the DCRECOMP_FRAMETIME trace. */
    { static int on = -1; static uint32_t lo, hi;
      if (on < 0) { const char *e = getenv("DCRECOMP_FTWATCH"); on = e ? 1 : 0;
          if (e) { const char *l = getenv("DCRECOMP_FTWATCHLEN"); lo = (uint32_t)strtoul(e, NULL, 0) & 0x1FFFFFFF;
                   hi = lo + (l ? (uint32_t)strtoul(l, NULL, 0) : 4); } }
      if (on && (addr & 0x1FFFFFFF) >= lo && (addr & 0x1FFFFFFF) < hi)
          printf("[FT] W %08X=%X pr=%08X sr=%08X\n", addr, val, g_cpu_ref ? g_cpu_ref->pr : 0, g_cpu_ref ? g_cpu_ref->sr : 0); }
    { static int rl = -2; static uint32_t lo, hi;
      if (rl == -2) { const char *e = getenv("DCRECOMP_WATCHRANGE");
          if (e) { const char *l = getenv("DCRECOMP_WATCHLEN");
                   lo = (uint32_t)strtoul(e, NULL, 0); hi = lo + (l ? (uint32_t)strtoul(l, NULL, 0) : 0x20); rl = 1; }
          else rl = 0; }
      if (rl == 1) { uint32_t a = addr & 0x1FFFFFFF;
          { uint32_t t = translate_addr_cpu(g_cpu_ref, addr);   /* where it really lands */
            if (t >= 0x0C000000 && t < 0x10000000) { if (a != (t & 0x1FFFFFFF) && (a < 0x0C000000 || a >= 0x10000000)) a = 0x0C000000 | (t & 0x00FFFFFF); else a = 0x0C000000 | (a & 0x00FFFFFF); } }
          static int zero = -1; if (zero < 0) zero = getenv("DCRECOMP_WATCHZERO") ? 1 : 0;
          if ((val || zero) && a >= (lo & 0x1FFFFFFF) && a < (hi & 0x1FFFFFFF)) {
              static int n = 0, skip = -1;
              if (skip < 0) { const char *s = getenv("DCRECOMP_WATCHSKIP"); skip = s ? atoi(s) : 0; }
              static int mx = -1; if (mx < 0) { const char *m = getenv("DCRECOMP_WATCHMAX"); mx = m ? atoi(m) : 24; }
              if (++n > skip && n < skip + mx) {
                  printf("[RANGE] t=%llu irq=%llu 0x%08X = 0x%08X (last pc=0x%08X pr=0x%08X r15=0x%08X)\n",
                         (unsigned long long)platform_get_ticks_ms(), (unsigned long long)g_irq_delivered, addr, val,
                         g_cpu_ref ? g_cpu_ref->pc : 0, g_cpu_ref ? g_cpu_ref->pr : 0, g_cpu_ref ? g_cpu_ref->r[15] : 0);
                  if (g_cpu_ref) printf("        r3=%08X r4=%08X r5=%08X r6=%08X r7=%08X r11=%08X r12=%08X r13=%08X r14=%08X\n",
                         g_cpu_ref->r[3], g_cpu_ref->r[4], g_cpu_ref->r[5], g_cpu_ref->r[6], g_cpu_ref->r[7],
                         g_cpu_ref->r[11], g_cpu_ref->r[12], g_cpu_ref->r[13], g_cpu_ref->r[14]);
                  sh4_dump_native_stack("range");
              } } } }
    if (!g_watch_init) {
        const char *e = getenv("DCRECOMP_WATCH");
        g_watch_addr = e ? (uint32_t)strtoul(e, NULL, 0) : 0;
        const char *e2 = getenv("DCRECOMP_WATCH2");
        g_watch_addr2 = e2 ? (uint32_t)strtoul(e2, NULL, 0) : 0;
        g_watch_init = 1;
    }
    int hit = (g_watch_addr  && (addr & 0x1FFFFFFF) == (g_watch_addr  & 0x1FFFFFFF))
           || (g_watch_addr2 && (addr & 0x1FFFFFFF) == (g_watch_addr2 & 0x1FFFFFFF));
    if (hit) {
        static unsigned long n = 0;
        n++;
        if (n <= 60 || (n % 5000) == 0) {
            printf("[WATCH] t=%llu irq=%llu masked=%llu sr=%08X write 0x%08X = 0x%08X\n", (unsigned long long)platform_get_ticks_ms(), (unsigned long long)g_irq_delivered, (unsigned long long)g_irq_masked, g_cpu_ref ? g_cpu_ref->sr : 0, addr, val);
            sh4_dump_native_stack("watch");
        }
    }
}

/* External hardware reference (set during init) */
static DCHardware *g_hardware = NULL;
static SH4CPU *g_cpu_ref = NULL;

/* TMU time base: set when TCNTn is written */
static uint64_t tmu_write_time_ms[3] = {0, 0, 0};

/* ========== Interrupt delivery ==========
 *
 * See sh4_cpu.h. The handler is called from sh4_read32, i.e. between the
 * memory accesses of recompiled code rather than between SH-4 instructions.
 * That is close enough to hardware, with one catch: recompiled code keeps all
 * live state in cpu->r[] instead of C locals, so a handler that runs mid
 * sequence would clobber whatever function it interrupted. Real hardware
 * avoids this by banking r0-r7 on interrupt entry. We save and restore the
 * whole architectural register file, which covers the banked half plus r8-r15
 * and the FP state.
 *
 * Deliberately NOT saved: dmac_regs, tmu_regs, sq/qacr, cycles and running.
 * Those are hardware side effects the handler is supposed to leave behind.
 */
typedef struct {
    uint32_t r[16];
    uint32_t pr, sr, gbr, mach, macl, fpul, fpscr;
    float fr[16], xf[16];
} SH4IrqFrame;

static void (*g_irq_handler)(SH4CPU *cpu) = NULL;
static uint32_t g_intevt = 0;   /* INTEVT (0xFF000028) of the interrupt being delivered */
static uint64_t g_last_vblank_ms = 0;
static int g_in_irq = 0;   /* nesting depth of delivered interrupts */
static uint64_t g_irq_delivered = 0;
static uint64_t g_irq_reentrant = 0;   /* skipped because a handler was running */
static uint64_t g_irq_masked = 0;      /* skipped because SR.BL or SR.IMASK blocked it */
static unsigned g_irq_repeats = 0;     /* deliveries since the pending set last emptied */


void sh4_set_irq_handler(void (*handler)(SH4CPU *cpu)) {
    g_irq_handler = handler;
    printf("[IRQ] handler %s\n", handler ? "registered" : "cleared");
}

/* Which IRL level Holly is routing VBlank-IN to, per SB_IML6/4/2NRM.
 * Zero means the game has not routed it anywhere, so nothing should fire. */
static int vblank_irl_level(void) {
    const uint32_t VBL_IN = 1u << 3;
    uint32_t pend = dc_hw_get_istnrm(g_hardware);
    if (!pend)
        return 0;

    /* Whatever the game has routed, at the level it routed it to. VBlank is
     * not special - a DMA completion or an end-of-list the game is waiting on
     * has to reach it too, and waiting for the next VBlank to deliver one is
     * how a transfer that finished instantly still takes a frame. */
    if (pend & dc_hw_read32(g_hardware, SB_IML6NRM)) return 13;
    if (pend & dc_hw_read32(g_hardware, SB_IML4NRM)) return 11;
    if (pend & dc_hw_read32(g_hardware, SB_IML2NRM)) return 9;

    /* External sources - GD-ROM, AICA, modem - have their own status and mask
     * registers and are just as able to be what a game is waiting on. */
    { uint32_t ext = dc_hw_get_istext(g_hardware);
      if (ext) {
          if (ext & dc_hw_read32(g_hardware, SB_IML6EXT)) return 13;
          if (ext & dc_hw_read32(g_hardware, SB_IML4EXT)) return 11;
          if (ext & dc_hw_read32(g_hardware, SB_IML2EXT)) return 9;
      } }
    if (!(pend & VBL_IN))
        return 0;
    /* Holly's three interrupt levels are wired to SH-4 IRL 13, 11 and 9 - not
     * to 6, 4 and 2, which are just what the registers are named after. Getting
     * this wrong matters: a game that masks to IMASK=8 around video setup still
     * expects VBlank, because IRL 13 is above the mask. Treating it as level 6
     * blocked it, and the vblank wait in the middle of the mode change never
     * finished. */
    if (dc_hw_read32(g_hardware, SB_IML6NRM) & VBL_IN) return 13;
    if (dc_hw_read32(g_hardware, SB_IML4NRM) & VBL_IN) return 11;
    if (dc_hw_read32(g_hardware, SB_IML2NRM) & VBL_IN) return 9;

    /* Nothing routed. On hardware the BIOS programs these before handing
     * control to the game, and we bypass the BIOS - Crazy Taxi happens to set
     * them itself, Mushiking never touches them. Treating unrouted as "never
     * deliver" would mean such a game gets no interrupts at all, so assume the
     * mid IRL. The SR.BL and SR.IMASK checks below still do the real work of
     * keeping us out of critical sections. */
    return 11;
}

/* Frames the game is owed for time a device spent that we did not, and the
 * remainder that has not yet added up to one. */
/* The pending set as of the last delivery decision - see the back-off below. */
static uint32_t g_last_pend = 0;

static unsigned g_owed_vblanks = 0;
static uint32_t g_read_seq = 0;   /* memory accesses: see sh4_read8 */
static uint32_t g_ft_last_read;   /* DCRECOMP_FRAMETIME: last 32-bit read, sampled at VBlank */
/* Cheap profile counters, printed with the heartbeat: TSC cycles spent
 * stepping the sound side, polls, and polls that ran inside a handler. */
static uint64_t g_prof_aica, g_prof_polls, g_prof_vbchecks, g_prof_vbraised, g_prof_inirq, g_prof_maxgap;
extern uint32_t g_write_seq;
static uint32_t g_prof_wregion[256], g_prof_wa0[256];
static uint32_t g_owed_ms = 0;

void sh4_credit_elapsed_ms(uint32_t ms) {
    g_owed_ms += ms;
    g_owed_vblanks += g_owed_ms / 16;
    g_owed_ms %= 16;
    /* A second's worth is more than any single wait needs, and capping keeps a
     * bad length from parking us in the poll loop. */
    if (g_owed_vblanks > 60)
        g_owed_vblanks = 60;
}

uint64_t dc_aica_arm_instructions(void);   /* hal/dc_hardware.c */

void sh4_poll_irq(SH4CPU *cpu) {
    if (!g_hardware) return;
    /* ponytail: no nested interrupts. Hardware allows a handler that lowers
     * SR.IMASK to be interrupted again; we just drop the second one, which
     * costs a frame at worst. If a handler ever needs to wait on a later
     * interrupt, this guard is what deadlocks and this is where to fix it. */
    /* DCRECOMP_STACKMS=N: the recompiled call chain every N ms.
     *
     * Above the re-entrancy guard on purpose. The other samplers are driven
     * by interrupts and by read volume, and this one used to sit below the
     * guard - so all three went blind in the one case worth sampling, a run
     * stuck inside its own interrupt handler. */
    { static unsigned stick = 0; static int ms = -1; static uint64_t next;
      if (ms < 0) { const char *e = getenv("DCRECOMP_STACKMS");
                    ms = e ? atoi(e) : 0; }
      if (ms > 0 && (++stick & 0x0F) == 0) {
          uint64_t now = platform_get_ticks_ms();
          if (now >= next) {
              next = now + (uint64_t)ms;
              printf("[SAMPLE t=%llums arm7=%lluk irq=%llu reent=%llu%s] ",
                     (unsigned long long)now,
                     (unsigned long long)(dc_aica_arm_instructions() / 1000),
                     (unsigned long long)g_irq_delivered,
                     (unsigned long long)g_irq_reentrant,
                     g_in_irq ? " IN-HANDLER" : "");
              sh4_dump_native_stack("sample");
          } } }
    /* The sound processor is a separate chip and keeps running while the SH-4
     * is inside an interrupt handler, so step it above the re-entrancy guard.
     * Below it, the driver stopped dead for the whole of every handler and lost
     * most of its execution: ChuChu Rocket's spends enough time in there to
     * hold the driver to a fraction of its clock, and the driver counts Timer A
     * interrupts to sequence its own initialisation.
     *
     * These read the clock, which is the expensive part of a poll, so moving
     * them behind the tick gate below is tempting. It is wrong: it makes the
     * sound processor's response thirty-two times less prompt, and what the
     * sound path races is latency, not throughput. */
    { uint64_t t0 = __rdtsc();
      dc_g2_retire_finished(g_hardware);
      dc_aica_update(g_hardware);   /* steps the sound processor */
      g_prof_aica += __rdtsc() - t0; g_prof_polls++;
      { static uint64_t last; if (last && t0 - last > g_prof_maxgap) g_prof_maxgap = t0 - last; last = t0; } }

    /* Inside a handler, VBlank still has to be raised: a handler that
     * clears SR.BL and runs on (SBF's pause menu does its whole loop from
     * one) waits on flags only the next VBlank sets. Delivery below then
     * nests, as on the real CPU, if the guest has unmasked. */
    if (g_in_irq) { g_irq_reentrant++; g_prof_inirq++; }

    /* Raising is on the clock; delivering is not. With nothing pending the
     * only question is whether 16ms have passed, and asking costs a clock read
     * - so ask at the old rate. With something pending the question is whether
     * the game has unmasked, which needs no clock and wants asking every time:
     * a game masks and unmasks around every list it shares with its handler,
     * so it is unmasked for only a small part of the time and a coarse check
     * lands inside a critical section almost every time. */
    /* Raising VBlank is on the clock, and the clock is the expensive part, so
     * ask at the old rate. It has to be asked unconditionally: we raise bits a
     * game may never route or clear - a DMA completion it does not use, say -
     * and gating the clock on "nothing pending" would let one of those stop
     * VBlank for good. */

    { static unsigned tick = 0;
      if ((++tick & 0x1F) == 0) {
          /* DCRECOMP_VBLANK_POLLS=N raises VBlank every N polls instead of
           * every 16ms.
           *
           * The wall clock is the default and gives the right frame rate, but
           * it makes the machine non-repeatable: the SH-4 is compiled and
           * unpaced, so how much game work falls between two VBlanks depends
           * on host load, and a game whose behaviour turns on a race between
           * an interrupt and its own progress takes a different path every
           * run. ChuChu Rocket's tone bank load is such a race, and nothing
           * tunes while the input keeps moving. Counting polls makes runs
           * repeatable, at the cost of tying frame pace to host speed - for
           * bisecting a race, not for playing. One poll is 256 accesses. */
          static int vpolls = -1;
          if (vpolls < 0) { const char *e = getenv("DCRECOMP_VBLANK_POLLS");
                            vpolls = e ? atoi(e) : 0; }
          if (vpolls > 0) {
              static unsigned since;
              if (++since >= (unsigned)vpolls) { since = 0; dc_pvr_wait_vblank(g_hardware); }
          } else {
          /* A fixed 59.94 Hz schedule in microseconds. "16 ms since the last
           * one" drifted to 62.5 Hz, and the GD-ROM credit below came on top
           * of it, so a game ran ~30% fast. Now a credited VBlank moves the
           * schedule forward instead: loading still costs the game the time
           * a disc read takes, and the long-run rate stays at 60. */
          uint64_t now = platform_get_ticks_us();
          g_prof_vbchecks++;
          static uint64_t next_us = 0;
          const uint64_t period = 16683;   /* NTSC field */
          if (next_us == 0) next_us = now + period;
          (void)g_last_vblank_ms;
          if (now >= next_us) {
              next_us += period;
              if (now > next_us + 100000) next_us = now + period;  /* host stalled: resync, don't burst */
              g_prof_vbraised++;
              dc_pvr_wait_vblank(g_hardware);  /* raises SB_ISTNRM VBlank-IN */
              { static int ft = -1; if (ft < 0) ft = getenv("DCRECOMP_FRAMETIME") ? 1 : 0; if (ft) printf("[FT] vblank pc=%08X pr=%08X sr=%08X rd=%08X n=%u\n", cpu->pc, cpu->pr, cpu->sr, g_ft_last_read, g_read_seq); }
          } else if (g_owed_vblanks) {
              g_owed_vblanks--;
              next_us += period;
              { static int ft = -1; if (ft < 0) ft = getenv("DCRECOMP_FRAMETIME") ? 1 : 0; if (ft) printf("[FT] owed vblank (%u left)\n", g_owed_vblanks); }
              dc_pvr_wait_vblank(g_hardware);
          }
          }
      } }
    if (!g_irq_handler) return;
    if (g_in_irq && ((cpu->sr & SR_BL) || g_in_irq >= 4)) return;

    /* Respect the CPU's own masking. Delivering into a critical section the
     * game had closed leaves it re-entered halfway through its own bookkeeping,
     * which is exactly as broken as it sounds. SR.BL blocks everything; SR.IMASK
     * blocks any level at or below it. The interrupt stays pending and gets
     * delivered on a later poll. */
    /* Delivering is free - no clock - so it happens on every check. What we
     * are usually waiting for is not time passing but the game leaving a
     * critical section, and it enters and leaves those constantly. */
    int level = vblank_irl_level();
    if (level == 0) { g_irq_masked++; g_irq_repeats = 0; return; }
    if (cpu->sr & SR_BL) { g_irq_masked++; return; }
    if ((int)((cpu->sr & SR_IMASK) >> 4) >= level) {
        g_irq_masked++;
        if (!getenv("DCRECOMP_IGNORE_IMASK")) return;
    }

    /* A bit nothing ever clears would otherwise be delivered on every check
     * forever, so deliveries that leave something still pending back off to
     * one in sixty-four.
     *
     * The back-off has to be keyed on *which* bits are pending, not just on
     * whether any are. Resetting only when the pending set empties means a
     * single stuck bit - a DMA completion the game does not route, say - holds
     * the counter up for good, and then everything else is throttled with it,
     * including whatever the game is actually waiting for. That cost ChuChu
     * Rocket its tone bank: the sound library reuses one descriptor for the
     * driver and the sample bank, and the release that frees it comes from an
     * interrupt. Throttled, that interrupt arrived 451ms late, the bank load
     * found the descriptor still busy, and sound init failed.
     *
     * So: any change in the pending set is new work and gets delivered at
     * once. Only an unchanging set backs off. */
    { uint32_t pend_now = dc_hw_get_istnrm(g_hardware) ^ dc_hw_get_istext(g_hardware);
      if (pend_now != g_last_pend) { g_last_pend = pend_now; g_irq_repeats = 0; } }
    if (g_irq_repeats > 8 && (g_irq_repeats & 0x3F))
        { g_irq_repeats++; return; }
    g_irq_repeats++;

    SH4IrqFrame f;
    memcpy(f.r, cpu->r, sizeof f.r);
    f.pr = cpu->pr; f.sr = cpu->sr; f.gbr = cpu->gbr;
    f.mach = cpu->mach; f.macl = cpu->macl;
    f.fpul = cpu->fpul; f.fpscr = cpu->fpscr;
    memcpy(f.fr, cpu->fr, sizeof f.fr);
    memcpy(f.xf, cpu->xf, sizeof f.xf);

    /* Where is the game actually spending its time? Set DCRECOMP_STACKEVERY=N
     * and every Nth interrupt prints the recompiled call chain it interrupted.
     * A game that has stopped making progress shows the same chain every time. */
    { static int every = -1, n = 0;
      if (every < 0) { const char *e = getenv("DCRECOMP_STACKEVERY");
                       every = e ? atoi(e) : 0; }
      if (every > 0 && (++n % every) == 0) sh4_dump_native_stack("irq"); }

    /* INTEVT: the code a handler at VBR+0x600 reads to tell sources apart.
     * Holly's IRL lines arrive as 0x200 + level*0x20 (0x320/0x360/0x3A0). */
    g_intevt = 0x200u + (uint32_t)level * 0x20u;

    g_in_irq++;
    g_irq_delivered++;
    g_irq_handler(cpu);
    g_in_irq--;

    memcpy(cpu->r, f.r, sizeof f.r);
    cpu->pr = f.pr; cpu->sr = f.sr; cpu->gbr = f.gbr;
    cpu->mach = f.mach; cpu->macl = f.macl;
    cpu->fpul = f.fpul; cpu->fpscr = f.fpscr;
    memcpy(cpu->fr, f.fr, sizeof f.fr);
    memcpy(cpu->xf, f.xf, sizeof f.xf);
}

DCHardware *sh4_get_hardware(void) {
    return g_hardware;
}

void sh4_set_hardware(DCHardware *hw) {
    g_hardware = hw;
}

void sh4_set_cpu_ref(SH4CPU *cpu) {
    g_cpu_ref = cpu;
}

uint8_t *sh4_get_ram_ptr(void) {
    return g_cpu_ref ? g_cpu_ref->ram : NULL;
}

SH4CPU *sh4_get_cpu(void) { return g_cpu_ref; }

/* Debug: DCRECOMP_GUARD=addr reports (once per change) when the RAM word
 * there changes, naming the place that noticed: for catching writes that
 * do not go through the CPU's store paths. */
void sh4_guard_check(const char *where) {
    static int on = -1; static uint32_t off, last; static int have;
    if (on < 0) { const char *e = getenv("DCRECOMP_GUARD"); on = e ? 1 : 0; if (e) off = (uint32_t)strtoul(e, NULL, 0) & 0xFFFFFF; }
    if (!on || !g_cpu_ref) return;
    uint32_t v = *(uint32_t *)(g_cpu_ref->ram + (off & g_cpu_ref->ram_mask));
    if (have && v != last)
        printf("[GUARD] %06X: %08X -> %08X, noticed after %s (pc %08X pr %08X)\n", off, last, v, where, g_cpu_ref->pc, g_cpu_ref->pr);
    last = v; have = 1;
}

uint8_t *sh4_get_vram_ptr(void) {
    return g_cpu_ref ? g_cpu_ref->vram : NULL;
}

uint8_t *sh4_get_aica_ram_ptr(void) {
    return g_cpu_ref ? g_cpu_ref->aica_ram : NULL;
}

/* Words the sound driver would have published. Overriding the read rather than
 * writing sound RAM keeps the value out of reach of the DMA that uploads the
 * driver, which lands on top of it. */
#define AICA_PUBLISHED_MAX 8
static struct { uint32_t offset, value, after_ms; } g_aica_published[AICA_PUBLISHED_MAX];
static int g_aica_published_n = 0;

/* When the sound processor was let go, and how long the driver takes to have
 * something to say. A hundred milliseconds is six frames: long enough for the
 * game to go round its wait loop with interrupts open, which is what it is
 * really there for, and short enough that nobody notices. */
static uint64_t g_aica_arm_released_ms = 0;

#define STUBBED_MAX 16
static struct { uint32_t addr, value; } g_stubbed[STUBBED_MAX];
static int g_stubbed_n = 0;

void sh4_stub_function(uint32_t addr, uint32_t value) {
    if (g_stubbed_n >= STUBBED_MAX)
        return;
    g_stubbed[g_stubbed_n].addr = addr & 0x1FFFFFFF;
    g_stubbed[g_stubbed_n].value = value;
    g_stubbed_n++;
    printf("[STUB] func_%08X answered with %u instead of run\n", addr, value);
}

bool sh4_stubbed_function(uint32_t addr, uint32_t *value) {
    addr &= 0x1FFFFFFF;
    for (int i = 0; i < g_stubbed_n; i++)
        if (g_stubbed[i].addr == addr) {
            *value = g_stubbed[i].value;
            return true;
        }
    return false;
}

/* The pair a register number names: even is this bank, odd is the other. */
static float *fmov_pair(SH4CPU *cpu, int n) {
    return (n & 1) ? &cpu->xf[n & 0xE] : &cpu->fr[n & 0xE];
}

void sh4_fmov_reg(SH4CPU *cpu, int n, int m) {
    if (cpu->fpscr & FPSCR_SZ) {
        float *d = fmov_pair(cpu, n), *s = fmov_pair(cpu, m);
        d[0] = s[0];
        d[1] = s[1];
    } else {
        cpu->fr[n] = cpu->fr[m];
    }
}

void sh4_fmov_load(SH4CPU *cpu, int n, uint32_t addr) {
    if (cpu->fpscr & FPSCR_SZ) {
        float *d = fmov_pair(cpu, n);
        d[0] = sh4_read_float(cpu, addr);
        d[1] = sh4_read_float(cpu, addr + 4);
    } else {
        cpu->fr[n] = sh4_read_float(cpu, addr);
    }
}

void sh4_fmov_store(SH4CPU *cpu, int m, uint32_t addr) {
    if (cpu->fpscr & FPSCR_SZ) {
        float *s = fmov_pair(cpu, m);
        sh4_write_float(cpu, addr, s[0]);
        sh4_write_float(cpu, addr + 4, s[1]);
    } else {
        sh4_write_float(cpu, addr, cpu->fr[m]);
    }
}

void sh4_fmov_load_inc(SH4CPU *cpu, int n, int m) {
    uint32_t addr = cpu->r[m];
    sh4_fmov_load(cpu, n, addr);
    cpu->r[m] += (cpu->fpscr & FPSCR_SZ) ? 8 : 4;
}

void sh4_fmov_store_dec(SH4CPU *cpu, int m, int n) {
    cpu->r[n] -= (cpu->fpscr & FPSCR_SZ) ? 8 : 4;
    sh4_fmov_store(cpu, m, cpu->r[n]);
}

/* DIV1 Rm,Rn, straight out of the SH-4 manual. Q and M live in SR; each step
 * shifts the dividend left through T, then adds or subtracts the divisor
 * depending on the previous Q and on M, and recomputes Q from whether that
 * carried. T ends up as (Q == M), which is what the next step shifts in. */
void sh4_div1(SH4CPU *cpu, int n, int m) {
    uint32_t divisor = cpu->r[m];
    unsigned old_q = (cpu->sr & SR_Q) ? 1u : 0u;
    unsigned mbit  = (cpu->sr & SR_M) ? 1u : 0u;
    unsigned q     = (cpu->r[n] & 0x80000000u) ? 1u : 0u;
    unsigned carry;
    uint32_t before;

    cpu->r[n] = (cpu->r[n] << 1) | ((cpu->sr & SR_T) ? 1u : 0u);

    before = cpu->r[n];
    if (old_q == mbit) {
        cpu->r[n] -= divisor;
        carry = (cpu->r[n] > before) ? 1u : 0u;
    } else {
        cpu->r[n] += divisor;
        carry = (cpu->r[n] < before) ? 1u : 0u;
    }

    /* The manual writes the new Q as four cases on (old_q, M, Q). Written out,
     * the dependence on old_q cancels and what is left is Q ^ carry ^ M. */
    q = q ^ carry ^ mbit;

    if (q) cpu->sr |= SR_Q; else cpu->sr &= ~SR_Q;
    if (q == mbit) cpu->sr |= SR_T; else cpu->sr &= ~SR_T;
}

void sh4_frchg(SH4CPU *cpu) {
    for (int i = 0; i < 16; i++) {
        float t = cpu->fr[i];
        cpu->fr[i] = cpu->xf[i];
        cpu->xf[i] = t;
    }
    cpu->fpscr ^= FPSCR_FR;
}

void sh4_aica_arm_released(void) {
    g_aica_arm_released_ms = platform_get_ticks_ms();
    if (!g_aica_arm_released_ms)
        g_aica_arm_released_ms = 1;
}

static int aica_driver_up_for(uint32_t ms) {
    return g_aica_arm_released_ms &&
           platform_get_ticks_ms() - g_aica_arm_released_ms >= ms;
}

void sh4_aica_publish(uint32_t offset, uint32_t value, uint32_t after_ms) {
    if (g_aica_published_n >= AICA_PUBLISHED_MAX)
        return;
    g_aica_published[g_aica_published_n].offset = offset;
    g_aica_published[g_aica_published_n].value = value;
    g_aica_published[g_aica_published_n].after_ms = after_ms;
    g_aica_published_n++;
    printf("[AICA] sound RAM +0x%X reads as 0x%08X, %ums after the processor "
           "starts (driver stub)\n", offset, value, after_ms);
}

uint32_t sh4_get_ram_size(void) {
    return g_cpu_ref ? g_cpu_ref->ram_size : 0;
}

uint32_t sh4_get_ram_mask(void) {
    return g_cpu_ref ? g_cpu_ref->ram_mask : 0;
}

uint32_t sh4_get_dmac_reg(int idx) {
    if (!g_cpu_ref || idx < 0 || idx >= 17) return 0;
    return g_cpu_ref->dmac_regs[idx];
}

void sh4_init_ex(SH4CPU *cpu, uint32_t ram_size) {
    sh4_install_crash_handler();
    memset(cpu, 0, sizeof(SH4CPU));

    /* Set RAM size and mask */
    cpu->ram_size = ram_size;
    cpu->ram_mask = ram_size - 1;

    /* Allocate memory regions */
    cpu->ram = (uint8_t *)calloc(1, ram_size);
    cpu->vram = (uint8_t *)calloc(1, DC_VRAM_SIZE);
    cpu->aica_ram = (uint8_t *)calloc(1, DC_AICA_SIZE);

    if (!cpu->ram || !cpu->vram || !cpu->aica_ram) {
        fprintf(stderr, "FATAL: Failed to allocate memory (RAM=%uMB)\n",
                ram_size / (1024 * 1024));
        exit(1);
    }

    printf("[SH4] Allocated %uMB RAM, %uMB VRAM, %uMB AICA\n",
           ram_size / (1024 * 1024),
           DC_VRAM_SIZE / (1024 * 1024),
           DC_AICA_SIZE / (1024 * 1024));

    sh4_reset(cpu);
}

void sh4_init(SH4CPU *cpu) {
    sh4_init_ex(cpu, DC_RAM_SIZE);
}

void sh4_reset(SH4CPU *cpu) {
    /* Reset registers to power-on defaults */
    memset(cpu->r, 0, sizeof(cpu->r));
    memset(cpu->r_bank, 0, sizeof(cpu->r_bank));

    cpu->sr = 0x700000F0;   /* MD=1, RB=1, BL=1, IMASK=0xF */
    cpu->gbr = 0;
    cpu->vbr = 0;
    cpu->mach = 0;
    cpu->macl = 0;
    cpu->pr = 0;
    cpu->pc = GAME_LOAD_ADDR;

    /* FPU defaults */
    cpu->fpscr = 0x00040001; /* DN=1, RM=nearest */

    /* QACR defaults: route SQ0/SQ1 to TA FIFO area (0x10000000) */
    cpu->qacr[0] = 0x10;
    cpu->qacr[1] = 0x10;
    cpu->fpul = 0;
    memset(cpu->fr, 0, sizeof(cpu->fr));
    memset(cpu->xf, 0, sizeof(cpu->xf));

    /* Stack pointer */
    cpu->r[15] = 0x8C00F400;

    cpu->running = true;
    cpu->cycles = 0;
    cpu->delay_slot = 0;

    /* MMU starts disabled */
    cpu->mmucr = 0;

    printf("[MMU] Initialized (heuristic P0/P3 -> RAM mapping active)\n");
}

void sh4_destroy(SH4CPU *cpu) {
    free(cpu->ram);
    free(cpu->vram);
    free(cpu->aica_ram);
    cpu->ram = NULL;
    cpu->vram = NULL;
    cpu->aica_ram = NULL;
}

/* ========== Memory Access ========== */

static uint32_t translate_addr_cpu(SH4CPU *cpu, uint32_t addr) {
    /* P2 area (0xA0000000-0xBFFFFFFF): kernel, uncached */
    if (addr >= 0xA0000000 && addr < 0xC0000000) {
        return addr & ADDR_MASK_P1;
    }

    /* P1 area (0x80000000-0x9FFFFFFF): kernel, cached */
    if (addr >= 0x80000000 && addr < 0xA0000000) {
        uint32_t phys = addr & ADDR_MASK_P1;
        if (phys < 0x01000000) return phys;
        if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) return phys;
        if (phys >= 0x05000000 && phys < 0x05800000) return phys;
        if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) return phys;
        if (phys >= 0x005F6800 && phys < 0x005FA000) return phys;
        return DC_RAM_BASE + (addr & cpu->ram_mask);
    }

    /* P4 area (0xE0000000-0xFFFFFFFF): on-chip resources */
    if (addr >= 0xE0000000) {
        return 0xFFFFFFFF;
    }

    /* P0/U0 and P3: use TLB if MMU enabled */
    if (cpu && (cpu->mmucr & 1)) {
        for (int i = 0; i < 64; i++) {
            uint32_t entry_addr = cpu->utlb_addr[i];
            if (!(entry_addr & 0x100)) continue;

            uint32_t entry_data = cpu->utlb_data1[i];
            int sz = ((entry_data >> 6) & 2) | ((entry_data >> 4) & 1);
            uint32_t page_mask;
            switch (sz) {
            case 0: page_mask = 0xFFFFFC00; break;
            case 1: page_mask = 0xFFFFF000; break;
            case 2: page_mask = 0xFFFF0000; break;
            case 3: page_mask = 0xFFF00000; break;
            default: page_mask = 0xFFF00000; break;
            }

            uint32_t vpn = entry_addr & page_mask;
            if ((addr & page_mask) == vpn) {
                uint32_t ppn = entry_data & 0x1FFFFC00;
                uint32_t offset = addr & ~page_mask;
                return ppn | offset;
            }
        }
    }

    /* Direct map with heuristics */
    uint32_t raw_phys = addr & ADDR_MASK_P1;
    if (raw_phys < 0x01000000) return raw_phys;
    if (raw_phys >= DC_VRAM_BASE && raw_phys < DC_VRAM_BASE + DC_VRAM_SIZE)
        return raw_phys;
    if (raw_phys >= 0x05000000 && raw_phys < 0x05800000)
        return raw_phys;
    if (raw_phys >= DC_RAM_BASE && raw_phys < DC_RAM_BASE + (cpu ? cpu->ram_size : DC_RAM_SIZE))
        return raw_phys;

    return DC_RAM_BASE + (addr & (cpu ? cpu->ram_mask : DC_RAM_MASK_16MB));
}

static uint32_t translate_addr(uint32_t addr) {
    return translate_addr_cpu(g_cpu_ref, addr);
}

static bool is_hw_register(uint32_t phys_addr) {
    if (phys_addr >= 0x005F6800 && phys_addr < 0x005FA000)
        return true;
    if (phys_addr >= 0x10000000 && phys_addr < 0x10800000)
        return true;
    if (phys_addr >= 0x10800000 && phys_addr < 0x11000000)
        return true;
    return false;
}

/* Memory traffic is what advances time here: every 256th access polls for
 * interrupts, ticks the 60Hz clock and runs the sound processor. */

/* Debug: DCRECOMP_RWATCH=addr and DCRECOMP_RWATCHLEN=n report reads of that
 * range: each distinct (pr) reader once, with the native call chain. For
 * finding the code that consumes a value, which a write watch cannot. */
static uint32_t g_rw_lo = 1, g_rw_hi = 0;
static void rwatch_init(void) {
    const char *e = getenv("DCRECOMP_RWATCH");
    if (!e) { g_rw_lo = 0xFFFFFFFFu; g_rw_hi = 0; return; }
    const char *l = getenv("DCRECOMP_RWATCHLEN");
    g_rw_lo = (uint32_t)strtoul(e, NULL, 0) & 0x1FFFFFFF;
    g_rw_hi = g_rw_lo + (l ? (uint32_t)strtoul(l, NULL, 0) : 4);
}
static void rwatch_hit(SH4CPU *cpu, uint32_t addr, int size) {
    static uint32_t seen[64]; static int ns = 0;
    static long after = -1; if (after < 0) { const char *a = getenv("DCRECOMP_RWATCHAFTER"); after = a ? atol(a) : 0; }
    if (after && platform_get_ticks_ms() < (uint64_t)after) return;
    for (int i = 0; i < ns; i++) if (seen[i] == cpu->pr) return;
    if (ns >= 64) return;
    seen[ns++] = cpu->pr;
    printf("[RWATCH] read%d 0x%08X pr=0x%08X r4=%08X r14=%08X\n", size * 8, addr, cpu->pr, cpu->r[4], cpu->r[14]);
    sh4_dump_native_stack("rwatch");
}
#define RWATCH(cpu, addr, size) do { g_ft_last_read = (addr); if (g_rw_lo == 1) rwatch_init(); \
    uint32_t a_ = (addr) & 0x1FFFFFFF; if (a_ >= g_rw_lo && a_ < g_rw_hi) rwatch_hit(cpu, addr, size); } while (0)
uint8_t sh4_read8(SH4CPU *cpu, uint32_t addr) {
    RWATCH(cpu, addr, 1);
    if ((++g_read_seq & 0xFF) == 0) sh4_poll_irq(cpu);
    uint32_t phys = translate_addr(addr);

    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) {
        return cpu->ram[phys & cpu->ram_mask];
    }
    if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
        return cpu->vram[phys - DC_VRAM_BASE];
    }
    if (phys >= 0x05000000 && phys < 0x05800000) {
        return *vram32_src(cpu, phys);
    }
    if (phys >= DC_AICA_BASE && phys < DC_AICA_BASE + DC_AICA_SIZE) {
        return cpu->aica_ram[phys - DC_AICA_BASE];
    }
    if (is_hw_register(phys) && g_hardware) {
        uint32_t aligned = phys & ~3;
        uint32_t val = dc_hw_read32(g_hardware, aligned);
        int shift = (phys & 3) * 8;
        return (val >> shift) & 0xFF;
    }
    return 0;
}

uint16_t sh4_read16(SH4CPU *cpu, uint32_t addr) {
    RWATCH(cpu, addr, 2);
    if ((++g_read_seq & 0xFF) == 0) sh4_poll_irq(cpu);
    uint32_t phys = translate_addr(addr);

    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) {
        return *(uint16_t *)(cpu->ram + (phys & cpu->ram_mask));
    }
    if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
        return *(uint16_t *)(cpu->vram + (phys - DC_VRAM_BASE));
    }
    if (phys >= 0x05000000 && phys < 0x05800000) {
        return *(const uint16_t *)vram32_src(cpu, phys);
    }
    if (phys >= 0x00700000 && phys < 0x00710000)   /* AICA registers, as read32 */
        return (uint16_t)(dc_aica_reg_read((phys - 0x00700000) & ~3u) >> ((phys & 2) * 8));
    if (phys >= DC_AICA_BASE && phys < DC_AICA_BASE + DC_AICA_SIZE) {
        return *(uint16_t *)(cpu->aica_ram + (phys - DC_AICA_BASE));
    }
    if (is_hw_register(phys) && g_hardware) {
        uint32_t aligned = phys & ~3;
        uint32_t val = dc_hw_read32(g_hardware, aligned);
        int shift = (phys & 2) * 8;
        return (val >> shift) & 0xFFFF;
    }
    return 0;
}


uint32_t sh4_read32(SH4CPU *cpu, uint32_t addr) {
    RWATCH(cpu, addr, 4);
    /* P4 control registers */
    if (addr >= 0xFF000000) {
        switch (addr) {
        case 0xFF000010: return cpu->mmucr;
        case 0xFF000028: return g_intevt;
        case 0xFF000038: return cpu->qacr[0];
        case 0xFF00003C: return cpu->qacr[1];
        }
        if (addr >= 0xFFA00000 && addr <= 0xFFA00040) {
            uint32_t idx = (addr - 0xFFA00000) / 4;
            if (idx < 17) return cpu->dmac_regs[idx];
        }
        if (addr >= 0xFFD80000 && addr <= 0xFFD8002F) {
            /* TMU registers:
             * 0xFFD80000: TOCR, 0xFFD80004: TSTR
             * 0xFFD80008: TCOR0, 0xFFD8000C: TCNT0, 0xFFD80010: TCR0
             * 0xFFD80014: TCOR1, 0xFFD80018: TCNT1, 0xFFD8001C: TCR1
             * 0xFFD80020: TCOR2, 0xFFD80024: TCNT2, 0xFFD80028: TCR2 */
            uint32_t idx = (addr - 0xFFD80000) / 4;
            if (idx < 12) {
                /* For TCNT0/1/2 (indices 3, 6, 9): simulate countdown.
                 * Naomi Pclk = 50MHz. With prescaler /4 (TCR default),
                 * timer ticks at 12.5MHz = 12500 ticks/ms. */
                if (idx == 3 || idx == 6 || idx == 9) {
                    int ch = (idx == 3) ? 0 : (idx == 6) ? 1 : 2;
                    uint64_t now = platform_get_ticks_ms();
                    uint64_t base = tmu_write_time_ms[ch];
                    if (base == 0) base = now; /* first read before any write */
                    uint64_t elapsed_ms = now - base;
                    /* Decrement by elapsed ticks (12500 per ms for ~50MHz/4) */
                    uint64_t ticks64 = elapsed_ms * 12500;
                    uint32_t val = cpu->tmu_regs[idx];
                    if (ticks64 >= (uint64_t)val) {
                        /* Timer underflowed - reload and reset time base */
                        uint32_t reload = cpu->tmu_regs[idx - 1]; /* TCORn */
                        if (reload == 0) reload = 0xFFFFFFFF;
                        cpu->tmu_regs[idx] = reload;
                        tmu_write_time_ms[ch] = now;
                    }
                    /* Return the stored value minus elapsed (computed on the fly) */
                    uint32_t result = cpu->tmu_regs[idx];
                    if (ticks64 < (uint64_t)result) {
                        result -= (uint32_t)ticks64;
                    }
                    return result;
                }
                return cpu->tmu_regs[idx];
            }
        }
        return 0;
    }

    /* UTLB arrays */
    if (addr >= 0xF6000000 && addr < 0xF7000000) {
        return cpu->utlb_addr[(addr >> 8) & 63];
    }
    if (addr >= 0xF7000000 && addr < 0xF7800000) {
        return cpu->utlb_data1[(addr >> 8) & 63];
    }
    if (addr >= 0xF7800000 && addr < 0xF8000000) {
        return cpu->utlb_data2[(addr >> 8) & 63];
    }

    uint32_t phys = translate_addr(addr);

    g_read_seq++;
    /* Check often. sh4_poll_irq consults the clock only when it has to, so
     * the cost of a check with nothing pending is a load and a branch - and
     * the thing we are usually waiting for is not the clock but the game
     * leaving a critical section, which it does and undoes constantly.
     *
     * Every width of read drives this, not just this one. The whole machine's
     * sense of time hangs off it - interrupt delivery, the 60Hz clock, the
     * sound processor's instruction budget - so a loop that happens to poll
     * its flag with a byte read used to stop all three dead. That is what made
     * an interrupt take most of a second to arrive during ChuChu Rocket's
     * sound init, and it is the same starvation Crazy Taxi's init sits in. */
    if ((g_read_seq & 0xFF) == 0) sh4_poll_irq(cpu);
    if ((g_read_seq & 0x3FFFF) == 0 && getenv("DCRECOMP_PROF")) {
        { static uint64_t last_tsc, last_aica, last_polls, lvc, lvr, lin, lms; static uint32_t lws; uint64_t now_tsc = __rdtsc();
          uint64_t ms = platform_get_ticks_ms();
          if (last_tsc) printf("[PROF] %llums: aica %.0f%%, %llu polls (%llu in handler), %llu vblank checks, %llu raised, max poll gap %.1fms, %u writes\n",
              (unsigned long long)(ms - lms),
              100.0 * (double)(g_prof_aica - last_aica) / (double)(now_tsc - last_tsc),
              (unsigned long long)(g_prof_polls - last_polls), (unsigned long long)(g_prof_inirq - lin),
              (unsigned long long)(g_prof_vbchecks - lvc), (unsigned long long)(g_prof_vbraised - lvr),
              (double)g_prof_maxgap * (double)(ms - lms) / (double)(now_tsc - last_tsc), g_write_seq - lws);
          g_prof_maxgap = 0; lws = g_write_seq;
          for (int i = 0; i < 256; i++) if (g_prof_wregion[i] > 1000) printf("   writes to %02Xxxxxxx: %u\n", i, g_prof_wregion[i]);
          for (int i = 0; i < 256; i++) if (g_prof_wa0[i] > 1000) printf("   writes to A0%02Xxxxx: %u\n", i, g_prof_wa0[i]);
          memset(g_prof_wregion, 0, sizeof g_prof_wregion); memset(g_prof_wa0, 0, sizeof g_prof_wa0);
          last_tsc = now_tsc; last_aica = g_prof_aica; last_polls = g_prof_polls;
          lvc = g_prof_vbchecks; lvr = g_prof_vbraised; lin = g_prof_inirq; lms = ms; } }
    if ((g_read_seq & 0x3FFFFF) == 0) {
        fflush(stdout);  /* buffered logs: keep what a killed run printed */
        printf("[HEARTBEAT] t=%llums arm7=%lluk read32 #%uM addr=0x%08X pc=0x%08X pr=0x%08X sr=0x%08X irq=%llu reent=%llu masked=%llu\n",
               (unsigned long long)platform_get_ticks_ms(),
               (unsigned long long)(dc_aica_arm_instructions() / 1000),
               g_read_seq >> 20, addr, cpu->pc, cpu->pr, cpu->sr,
               (unsigned long long)g_irq_delivered,
               (unsigned long long)g_irq_reentrant,
               (unsigned long long)g_irq_masked);
        /* Set DCRECOMP_STACK_TRACE=1 to get the recompiled call chain with
         * each heartbeat. Symbol resolution is slow enough to distort timing,
         * so it stays off unless asked for. */
        static int trace = -1;
        if (trace < 0) trace = getenv("DCRECOMP_STACK_TRACE") ? 1 : 0;
        if (trace) sh4_dump_native_stack("heartbeat");
    }

    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) {
        return *(uint32_t *)(cpu->ram + (phys & cpu->ram_mask));
    }
    if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
        return *(uint32_t *)(cpu->vram + (phys - DC_VRAM_BASE));
    }
    if (phys >= 0x05000000 && phys < 0x05800000) {
        return *(const uint32_t *)vram32_src(cpu, phys);
    }
    if (phys >= DC_AICA_BASE && phys < DC_AICA_BASE + DC_AICA_SIZE) {
        uint32_t off = phys - DC_AICA_BASE;
        uint32_t v = *(uint32_t *)(cpu->aica_ram + off);
        { static int on = -1; static uint32_t seen[96]; static int n; if (on < 0) on = getenv("DCRECOMP_SNDRLOG") ? 1 : 0;
          if (on && off < 0x10000) { int k; for (k = 0; k < n && seen[k] != off; k++) {} if (k == n && n < 96) { seen[n++] = off;
            printf("[SNDR] t=%llu fn=%08X pr=%08X [%05X]=%08X\n", (unsigned long long)platform_get_ticks_ms(), cpu->pc, cpu->pr, off, v); } } }
        /* Only answer while nothing has written the word - if the game puts
         * its own value there, that is the real state and it wins - and only
         * once the driver would have been up to write it. */
        /* Answer once the driver would have got round to this one. The
         * delays are what make it work: a driver clears the requests already
         * queued for it as it starts and only then reports itself ready, so
         * the game's wait for "ready" is time its own handler gets to notice
         * those requests finishing. Announce everything at once and the game
         * walks out of that wait with the work still outstanding. */
        for (int i = 0; i < g_aica_published_n; i++)
            if (g_aica_published[i].offset == off &&
                aica_driver_up_for(g_aica_published[i].after_ms))
                return g_aica_published[i].value;
        /* A word in sound RAM read over and over is the CPU waiting on the
         * sound driver, which runs on a processor we do not have. Naming the
         * address and the value it is stuck on is the first thing anyone
         * needs. Set DCRECOMP_AICAPOLL to see them. */
        { static int dl = -1; if (dl < 0) dl = getenv("DCRECOMP_AICAREADS") ? 1 : 0;
          if (dl && g_in_irq) { static uint32_t seen[64]; static int ns = 0; int k;
            for (k = 0; k < ns; k++) if (seen[k] == off) break;
            if (k == ns && ns < 64) { seen[ns++] = off;
                printf("[AICARD] handler reads +0x%X = 0x%08X\n", off, v); } } }
        static int aicalog = -1;
        if (aicalog < 0) aicalog = getenv("DCRECOMP_AICAPOLL") ? 1 : 0;
        if (aicalog) {
            static uint32_t last = 0; static unsigned n = 0; static int said = 0;
            if (phys == last) {
                if (++n == 20000 && said < 12) {
                    said++;
                    printf("[AICA] 0x%08X read %u times, stuck on 0x%08X\n", phys, n, v);
                }
            } else { last = phys; n = 1; }
        }
        return v;
    }
    if (phys >= 0x00700000 && phys < 0x00710000) {
        uint32_t v = dc_aica_reg_read(phys - 0x00700000);
        { static int dl = -1; if (dl < 0) dl = getenv("DCRECOMP_AICAREADS") ? 1 : 0;
          if (dl) { static uint32_t seen[64]; static int ns = 0; int k;
            for (k = 0; k < ns; k++) if (seen[k] == phys) break;
            if (k == ns && ns < 64) { seen[ns++] = phys;
                printf("[AICAREG] read 0x%08X = 0x%08X%s\n", phys, v,
                       g_in_irq ? "  (in handler)" : ""); } } }
        return v;
    }
    if (is_hw_register(phys) && g_hardware) {
        return dc_hw_read32(g_hardware, phys);
    }
    return 0;
}

float sh4_read_float(SH4CPU *cpu, uint32_t addr) {
    union { uint32_t u; float f; } conv;
    conv.u = sh4_read32(cpu, addr);
    return conv.f;
}

void sh4_write8(SH4CPU *cpu, uint32_t addr, uint8_t val) {
    watch_check(addr, (uint32_t)val);
    uint32_t phys = translate_addr(addr);

    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) {
        cpu->ram[phys & cpu->ram_mask] = val;
        return;
    }
    if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
        cpu->vram[phys - DC_VRAM_BASE] = val;
        return;
    }
    if (phys >= 0x05000000 && phys < 0x05800000) {
        vram32_ptr()[phys - 0x05000000] = val;
        return;
    }
    if (phys >= DC_AICA_BASE && phys < DC_AICA_BASE + DC_AICA_SIZE) {
        cpu->aica_ram[phys - DC_AICA_BASE] = val; g_dbg_sndw++; snd_writer_log(cpu, phys, (uint32_t)val);
        return;
    }
    if (is_hw_register(phys) && g_hardware) {
        uint32_t aligned = phys & ~3;
        uint32_t cur = dc_hw_read32(g_hardware, aligned);
        int shift = (phys & 3) * 8;
        cur &= ~(0xFF << shift);
        cur |= (uint32_t)val << shift;
        dc_hw_write32(g_hardware, aligned, cur);
    }
}

void sh4_write16(SH4CPU *cpu, uint32_t addr, uint16_t val) {
    watch_check(addr, (uint32_t)val);
    uint32_t phys = translate_addr(addr);

    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) {
        *(uint16_t *)(cpu->ram + (phys & cpu->ram_mask)) = val;
        return;
    }
    if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
        *(uint16_t *)(cpu->vram + (phys - DC_VRAM_BASE)) = val;
        return;
    }
    if (phys >= 0x05000000 && phys < 0x05800000) {
        *(uint16_t *)(vram32_ptr() + (phys - 0x05000000)) = val; g_dbg_vram32w++;
        return;
    }
    if (phys >= DC_AICA_BASE && phys < DC_AICA_BASE + DC_AICA_SIZE) {
        *(uint16_t *)(cpu->aica_ram + (phys - DC_AICA_BASE)) = val; g_dbg_sndw++; snd_writer_log(cpu, phys, (uint32_t)val);
        return;
    }
    /* AICA registers are 16 bits wide at a 4-byte stride; a 16-bit store to
     * one was dropped here (only 32-bit stores reached them), so a driver
     * loading the effects DSP that way loaded nothing. */
    if (phys >= 0x00700000 && phys < 0x00710000) {
        if (!(phys & 2)) dc_aica_reg_write(phys - 0x00700000, val);
        return;
    }
    if (is_hw_register(phys) && g_hardware) {
        uint32_t aligned = phys & ~3;
        uint32_t cur = dc_hw_read32(g_hardware, aligned);
        int shift = (phys & 2) * 8;
        cur &= ~(0xFFFF << shift);
        cur |= (uint32_t)val << shift;
        dc_hw_write32(g_hardware, aligned, cur);
    }
}

uint32_t g_write_seq = 0;

void sh4_write32(SH4CPU *cpu, uint32_t addr, uint32_t val) {
    watch_check(addr, val);
    g_write_seq++;
    g_prof_wregion[(addr >> 24) & 0xFF]++;
    if ((addr >> 24) == 0xA0) g_prof_wa0[(addr >> 16) & 0xFF]++;

    /* Handle ALL P4 area (0xE0000000+) BEFORE address translation */
    if (addr >= 0xE0000000) {
        /* Store Queue writes (0xE0000000-0xE3FFFFFF) */
        if (addr <= 0xE3FFFFFF) {
            int sq_idx = (addr >> 5) & 1;
            int word_idx = (addr >> 2) & 7;
            cpu->sq[sq_idx][word_idx] = val;
            return;
        }

        /* UTLB Address Array writes */
        if (addr >= 0xF6000000 && addr < 0xF7000000) {
            int entry = (addr >> 8) & 63;
            cpu->utlb_addr[entry] = val;
            static int utlb_log = 0;
            if (utlb_log < 20) {
                utlb_log++;
                printf("[UTLB] addr[%d] = 0x%08X (VPN=0x%08X V=%d)\n",
                       entry, val, val & 0xFFFFFC00, (val >> 8) & 1);
            }
            return;
        }
        /* UTLB Data Array 1 writes */
        if (addr >= 0xF7000000 && addr < 0xF7800000) {
            int entry = (addr >> 8) & 63;
            cpu->utlb_data1[entry] = val;
            static int utlb_d1_log = 0;
            if (utlb_d1_log < 20) {
                utlb_d1_log++;
                int sz = ((val >> 6) & 2) | ((val >> 4) & 1);
                static const char *sz_names[] = {"1KB", "4KB", "64KB", "1MB"};
                printf("[UTLB] data1[%d] = 0x%08X (PPN=0x%08X sz=%s)\n",
                       entry, val, val & 0x1FFFFC00, sz_names[sz]);
            }
            return;
        }
        /* UTLB Data Array 2 writes */
        if (addr >= 0xF7800000 && addr < 0xF8000000) {
            cpu->utlb_data2[(addr >> 8) & 63] = val;
            return;
        }

        /* P4 control registers (0xFF000000+) */
        if (addr >= 0xFF000000) {
            switch (addr) {
            case 0xFF000010: {
                int old_at = cpu->mmucr & 1;
                int new_at = val & 1;
                cpu->mmucr = val;
                if (val & 4) {
                    for (int i = 0; i < 64; i++)
                        cpu->utlb_addr[i] &= ~0x100;
                    cpu->mmucr &= ~4;
                    printf("[MMU] TLB invalidated\n");
                }
                if (old_at != new_at) {
                    printf("[MMU] Address translation %s (MMUCR=0x%08X seq=%u)\n",
                           new_at ? "ENABLED" : "DISABLED", cpu->mmucr, g_write_seq);
                }
                return;
            }
            case 0xFF000038: cpu->qacr[0] = val; return;
            case 0xFF00003C: cpu->qacr[1] = val; return;
            }
            if (addr >= 0xFFA00000 && addr <= 0xFFA00040) {
                uint32_t idx = (addr - 0xFFA00000) / 4;
                if (idx < 17) cpu->dmac_regs[idx] = val;
                return;
            }
            if (addr >= 0xFFD80000 && addr <= 0xFFD8002F) {
                uint32_t idx = (addr - 0xFFD80000) / 4;
                if (idx < 12) {
                    cpu->tmu_regs[idx] = val;
                    /* Reset time base when TCNTn is written */
                    if (idx == 3 || idx == 6 || idx == 9) {
                        int ch = (idx == 3) ? 0 : (idx == 6) ? 1 : 2;
                        tmu_write_time_ms[ch] = platform_get_ticks_ms();
                    }
                }
                return;
            }
            return;
        }
        return;
    }

    /* Normal address translation */
    uint32_t phys = translate_addr(addr);

    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + cpu->ram_size) {
        /* (Upstream dropped writes to 0x0C1733A4-0x0C1733B3 and guarded
         * 0x0C2FB7A4, a fix for some other game's allocator. In SBF that is
         * plain heap: the dropped writes left a zero-sized free block and the
         * allocator spun for ever entering Lodge in the rain.) */
        *(uint32_t *)(cpu->ram + (phys & cpu->ram_mask)) = val;
        return;
    }
    if (phys >= DC_VRAM_BASE && phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
        *(uint32_t *)(cpu->vram + (phys - DC_VRAM_BASE)) = val; g_dbg_vram64w++;
        return;
    }
    if (phys >= 0x05000000 && phys < 0x05800000) {
        *(uint32_t *)(vram32_ptr() + (phys - 0x05000000)) = val; g_dbg_vram32w++;
        return;
    }
    if (phys >= DC_AICA_BASE && phys < DC_AICA_BASE + DC_AICA_SIZE) {
        *(uint32_t *)(cpu->aica_ram + (phys - DC_AICA_BASE)) = val; g_dbg_sndw++; snd_writer_log(cpu, phys, (uint32_t)val);
        return;
    }
    if (phys >= 0x00700000 && phys < 0x00710000) {
        dc_aica_reg_write(phys - 0x00700000, val);
        return;
    }
    if (is_hw_register(phys) && g_hardware) {
        /* Log the first write to each distinct register. "Which hardware has
         * the game actually programmed" is otherwise invisible - and a game
         * that shows nothing has usually not programmed the part you assume. */
        static int hwlog = -1;
        if (hwlog < 0) hwlog = getenv("DCRECOMP_HWREG") ? 1 : 0;
        if (hwlog) { static uint32_t seen[512]; static int nseen = 0; int i;
          for (i = 0; i < nseen; i++) if (seen[i] == phys) break;
          if (i == nseen && nseen < 512) {
              seen[nseen++] = phys;
              printf("[HWREG] first write 0x%08X = 0x%08X\n", phys, val);
          } }
        dc_hw_write32(g_hardware, phys, val);
    }
}

void sh4_write_float(SH4CPU *cpu, uint32_t addr, float val) {
    union { float f; uint32_t u; } conv;
    conv.f = val;
    sh4_write32(cpu, addr, conv.u);
}

/* ========== Store Queue Prefetch ========== */

static int sq_log_count = 0;

void sh4_sq_prefetch(SH4CPU *cpu, uint32_t addr) {
    if (addr < 0xE0000000 || addr > 0xE3FFFFFF) return;

    /* A store queue burst goes wherever QACR says, and QACR is a register the
     * game sets. Zero sends the whole burst to the bottom of area 0, which is
     * nothing - and since the store queue is how a game feeds the tile
     * accelerator, a game whose QACR is wrong renders nothing and looks like a
     * dozen other faults. Say so once. */
    { static unsigned long n = 0, lost = 0; static int said = 0;
      uint32_t q = cpu->qacr[(addr >> 5) & 1];
      uint32_t d = (((q >> 2) & 7) << 26) | (addr & 0x03FFFFE0);
      n++;
      if (d < 0x00100000) lost++;
      if (!said && n >= 2000 && lost * 2 > n) {
          said = 1;
          printf("[SQ] %lu of %lu store queue bursts are going nowhere: QACR "
                 "is 0x%X/0x%X, so the destination computes to 0x%08X. "
                 "Geometry written to the store queue is being discarded.\n",
                 lost, n, cpu->qacr[0], cpu->qacr[1], d);
      } }

    if (sq_log_count < 5) {
        sq_log_count++;
        printf("[SQ] prefetch addr=0x%08X qacr0=0x%X qacr1=0x%X\n",
               addr, cpu->qacr[0], cpu->qacr[1]);
    }

    int sq_idx = (addr >> 5) & 1;
    uint32_t qacr = cpu->qacr[sq_idx];
    uint32_t dest = (((qacr >> 2) & 7) << 26) | (addr & 0x03FFFFE0);

    if (dest >= 0x10000000 && dest < 0x10800000) {
        pvr2_ta_write(cpu->sq[sq_idx]);
    } else if (dest >= DC_VRAM_BASE && dest < DC_VRAM_BASE + DC_VRAM_SIZE) {
        uint32_t offset = dest - DC_VRAM_BASE;
        if (offset + 32 <= DC_VRAM_SIZE) {
            memcpy(cpu->vram + offset, cpu->sq[sq_idx], 32);
        }
    } else {
        for (int i = 0; i < 8; i++) {
            sh4_write32(cpu, dest + i * 4, cpu->sq[sq_idx][i]);
        }
    }
}

/* ---- run-time code images (--module) ---- */
static SH4ModuleLookup g_modules[8];
static int g_n_modules;

void sh4_register_code_module(SH4ModuleLookup lookup) {
    if (lookup && g_n_modules < 8) g_modules[g_n_modules++] = lookup;
}

SH4ModuleFunc sh4_find_module_function(uint32_t addr) {
    for (int i = 0; i < g_n_modules; i++) {
        SH4ModuleFunc f = g_modules[i](addr);
        if (f) return f;
    }
    return NULL;
}

/* ---- setjmp/longjmp between SH-4 stacks (cooperative tasks) -------------
 * Some libraries run tasks on stacks of their own and switch between them
 * with setjmp/longjmp. In translated code a longjmp restores the SH-4
 * registers but not the native call stack, so it can't resume anything.
 *
 * Here every native context is a fiber. A call to the game's setjmp (marked
 * by static_recompile.py --setjmp) also takes a native setjmp in the calling
 * function's own frame and records which fiber did it. The game's longjmp
 * (sh4_sjlj_set_longjmp) runs its own register restore, then:
 *   - buffer owned by this fiber: native longjmp to that frame;
 *   - owned by another fiber: hand it the buffer and switch to it; it does
 *     the native longjmp on its own stack when it wakes;
 *   - a buffer no setjmp filled (a new task, built by hand with a fresh
 *     stack and its entry point as pr): start a new fiber at that pr.
 * A recorded buffer only counts while its saved sp and pr still match, so a
 * task slot reused for a new task isn't mistaken for the old one. */
#include <setjmp.h>
#ifdef _WIN32
#include <windows.h>
typedef struct { uint32_t buf, sp, pr; void *fiber; int used; jmp_buf nb; } SjEntry;
typedef struct { void *fiber; SjEntry *pending; } SjFiber;
static SjEntry g_sj[64];
static SjFiber g_sjf[64];
static int g_n_sjf;
static uint32_t g_lj_addr;
static SH4ModuleFunc g_lj_fn;
static SH4CPU *g_sj_cpu;
static int g_sj_log = -1;

void sh4_sjlj_set_longjmp(uint32_t addr, SH4ModuleFunc fn) {
    g_lj_addr = (addr & 0x1FFFFFFF) | 0x80000000;
    g_lj_fn = fn;
}

static SjFiber *sj_self(void) {
    if (!IsThreadAFiber()) ConvertThreadToFiber(NULL);
    void *f = GetCurrentFiber();
    for (int i = 0; i < g_n_sjf; i++)
        if (g_sjf[i].fiber == f) return &g_sjf[i];
    if (g_n_sjf >= 64) { printf("[SJLJ] too many fibers\n"); abort(); }
    g_sjf[g_n_sjf].fiber = f;
    g_sjf[g_n_sjf].pending = NULL;
    return &g_sjf[g_n_sjf++];
}

static SjFiber *sj_fiber_rec(void *f) {
    for (int i = 0; i < g_n_sjf; i++)
        if (g_sjf[i].fiber == f) return &g_sjf[i];
    return NULL;
}

void *sh4_sjlj_setjmp(SH4CPU *cpu, uint32_t buf) {
    buf = (buf & 0x1FFFFFFF) | 0x80000000;
    SjFiber *me = sj_self();
    SjEntry *e = NULL, *free_e = NULL;
    for (int i = 0; i < 64; i++) {
        if (g_sj[i].used && g_sj[i].buf == buf) { e = &g_sj[i]; break; }
        if (!g_sj[i].used && !free_e) free_e = &g_sj[i];
    }
    if (!e) e = free_e;
    if (!e) { printf("[SJLJ] out of buffers\n"); return NULL; }
    e->used = 1;
    e->buf = buf;
    e->fiber = me->fiber;
    e->sp = sh4_read32(cpu, buf);
    e->pr = sh4_read32(cpu, buf + 8);
    if (g_sj_log < 0) { const char *le = getenv("DCRECOMP_SJLOG"); g_sj_log = le ? (atoi(le) > 1 ? atoi(le) : 40) : 0; }
    if (g_sj_log > 0) { g_sj_log--; printf("[SJLJ] setjmp %08X sp %08X pr %08X fiber %p\n", buf, e->sp, e->pr, me->fiber); }
    return &e->nb;
}

void sh4_call_indirect(SH4CPU *cpu);
static void CALLBACK sj_task_start(void *arg) {
    (void)arg;
    SH4CPU *cpu = g_sj_cpu;
    sj_self();
    cpu->pc = cpu->pr;
    sh4_call_indirect(cpu);
    /* A task whose entry returned: nothing can resume it. Park it. */
    printf("[SJLJ] task fiber's entry returned (pr %08X)\n", cpu->pr);
    for (;;) SwitchToFiber(g_sjf[0].fiber);
}

int sh4_sjlj_intercept(SH4CPU *cpu) {
    { static int on = -1; static uint32_t seen[256]; static int n; if (on < 0) on = getenv("DCRECOMP_BUPCALLS") ? 1 : 0;
      if (on && (cpu->pr & 0x1FF00000) == 0x0C700000 && (cpu->pc & 0x1FF00000) != 0x0C700000) { uint32_t key = cpu->pc ^ (cpu->pr << 7); int k; for (k = 0; k < n && seen[k] != key; k++) {} if (k == n && n < 256) { seen[n++] = key; printf("[BUPCALL] t=%llu %08X from %08X r4=%08X r5=%08X\n", (unsigned long long)platform_get_ticks_ms(), cpu->pc, cpu->pr, cpu->r[4], cpu->r[5]); } } }
    if (!g_lj_addr || ((cpu->pc & 0x1FFFFFFF) | 0x80000000) != g_lj_addr) return 0;
    uint32_t buf = (cpu->r[4] & 0x1FFFFFFF) | 0x80000000;
    g_sj_cpu = cpu;
    g_lj_fn(cpu);                      /* the game's own register restore */
    SjFiber *me = sj_self();
    SjEntry *e = NULL;
    for (int i = 0; i < 64; i++)
        if (g_sj[i].used && g_sj[i].buf == buf) { e = &g_sj[i]; break; }
    if (e && (cpu->r[15] != e->sp || cpu->pr != e->pr)) { e->used = 0; e = NULL; }   /* reused slot */
    if (g_sj_log < 0) { const char *le = getenv("DCRECOMP_SJLOG"); g_sj_log = le ? (atoi(le) > 1 ? atoi(le) : 40) : 0; }
    if (g_sj_log > 0) { g_sj_log--; printf("[SJLJ] longjmp %08X -> %s sp %08X pr %08X\n", buf, e ? (e->fiber == me->fiber ? "same fiber" : "fiber") : "new task", cpu->r[15], cpu->pr); }
    if (e && e->fiber == me->fiber) longjmp(e->nb, 1);
    if (e) {
        SjFiber *t = sj_fiber_rec(e->fiber);
        t->pending = e;
        SwitchToFiber(t->fiber);
    } else {
        void *f = CreateFiberEx(64 * 1024, 16 * 1024 * 1024, 0, sj_task_start, NULL);
        if (!f) { printf("[SJLJ] CreateFiber failed\n"); return 1; }
        SwitchToFiber(f);
    }
    /* Woken: someone longjmp'd to one of this fiber's buffers. */
    SjEntry *p = me->pending;
    me->pending = NULL;
    if (p) longjmp(p->nb, 1);
    return 1;
}
#else
void sh4_sjlj_set_longjmp(uint32_t addr, SH4ModuleFunc fn) { (void)addr; (void)fn; }
void *sh4_sjlj_setjmp(SH4CPU *cpu, uint32_t buf) { (void)cpu; (void)buf; return NULL; }
int sh4_sjlj_intercept(SH4CPU *cpu) {
    { static int on = -1; static uint32_t seen[256]; static int n; if (on < 0) on = getenv("DCRECOMP_BUPCALLS") ? 1 : 0;
      if (on && (cpu->pr & 0x1FF00000) == 0x0C700000 && (cpu->pc & 0x1FF00000) != 0x0C700000) { uint32_t key = cpu->pc ^ (cpu->pr << 7); int k; for (k = 0; k < n && seen[k] != key; k++) {} if (k == n && n < 256) { seen[n++] = key; printf("[BUPCALL] t=%llu %08X from %08X r4=%08X r5=%08X\n", (unsigned long long)platform_get_ticks_ms(), cpu->pc, cpu->pr, cpu->r[4], cpu->r[5]); } } } (void)cpu; return 0; }
#endif