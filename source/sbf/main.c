/*
 * Sega Bass Fishing (MK-51006, USA) - host bootstrap for the recompiled code.
 *
 * Loads 1ST_READ.BIN at 0x8C010000, sets the CPU state the boot ROM and
 * IP.BIN would leave behind, points GD-ROM reads at track 3 of the user's
 * own disc image, and calls the entry point.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
#endif

#include "recompiler/sh4_cpu.h"
#include "hal/dc_hardware.h"
#include "hal/dc_bios.h"
#include "hal/pvr2.h"
#include "platform/platform.h"
#include "game/game_functions.h"
#include "game/bup_functions.h"   /* BUPPGM.BIN, the save module the game loads to 0x8C700000 */

#define DEFAULT_DISC_DIR  "disc"   /* release builds get disc_track from Setup */
#define TRACK3_NAME       "Sega Bass Fishing (USA) (Track 3).bin"
/* GD-ROM commands address sectors by FAD (frame address = LBA + 150), and the
 * BIOS layer passes the game's number straight through, so register track 3 by
 * its FAD. With the plain LBA every read landed 150 sectors early (the game
 * asked for the volume descriptor at FAD 45166 and got zeros). */
#define TRACK3_LBA        (45000u + 150u)
#define SBF_IRQ_HANDLER   0x8C0D8240u

static SH4CPU g_cpu;

/* Deliver an interrupt the way the CPU would: set SSR/SPC/SGR and enter the
 * game's handler at VBR+0x600 through the dispatcher. sh4_poll_irq saves and
 * restores the architectural registers around this call; we must NOT restore
 * the whole SH4CPU struct, or DMAC/TMU/store-queue side effects the handler
 * leaves behind would be undone. */
/* Debug: SBF_DUMP=addr,len prints guest memory once, from the 600th
 * interrupt (~10 s in). For looking at a structure a stalled loop polls. */
static void sbf_debug_dump(SH4CPU *cpu) {
    static int n = 0, at = -1;
    if (at < 0) { const char *a = getenv("SBF_DUMP_AT"); at = a ? atoi(a) : 600; }
    ++n;
    /* SBF_RAMSNAP=path,n1,n2,...: write all of main RAM to path.<n> at
     * those interrupt counts, for diffing game state between moments. */
    { const char *s = getenv("SBF_RAMSNAP");
      if (s) { char path[512]; const char *c = strchr(s, ',');
        size_t pl = c ? (size_t)(c - s) : strlen(s);
        while (c) { int k = atoi(c + 1);
          if (k == n && pl < 400) { memcpy(path, s, pl); sprintf(path + pl, ".%d", k);
            FILE *f = fopen(path, "wb");
            if (f) { fwrite(sh4_get_ram_ptr(), 1, sh4_get_ram_size(), f); fclose(f); printf("[RAMSNAP] %s\n", path); } }
          c = strchr(c + 1, ','); } } }
    if (n != at) return;
    const char *e = getenv("SBF_DUMP");
    if (!e) return;
    uint32_t addr = (uint32_t)strtoul(e, NULL, 0), len = 0x100;
    const char *c = strchr(e, ',');
    if (c) len = (uint32_t)strtoul(c + 1, NULL, 0);
    for (uint32_t i = 0; i < len; i += 16) {
        printf("[DUMP] %08X:", addr + i);
        for (uint32_t j = 0; j < 16; j += 4) printf(" %08X", sh4_read32(cpu, addr + i + j));
        printf("\n");
    }
}

/* Debug: SBF_WDLOG=1 reports when the render watchdog resets the DMA queue.
 * The vblank handler counts, per display list, how many vblanks a list has
 * sat queued (state 2 at 0x0C27DFA4+4i); past 10 it calls 0x8C0DB2C0, which
 * leaves the queue's "current" channel at 7. Checked on every interrupt,
 * reading memory only, so it costs nothing measurable. */
static void sbf_watchdog_log(SH4CPU *cpu) {
    static int on = -1; static uint32_t last = 0xFFFFFFFF; static unsigned n = 0;
    if (on < 0) on = getenv("SBF_WDLOG") ? 1 : 0;
    if (!on) return;
    n++;
    uint32_t ch = sh4_read32(cpu, 0x0C2A9360u);
    { static uint32_t ls[4]; static unsigned since[4];
      for (int i = 0; i < 4; i++) {
          uint32_t s = sh4_read32(cpu, 0x0C27DFA4u + 4u * (uint32_t)i);
          if (s != ls[i]) {
              if (on > 1 || ls[i] == 2)
                  printf("[WD] irq#%u t=%llu list%d %d -> %d (after %u irqs) dmaq: cur=%u/%u head0=%u head1=%u istnrm=%08X\n",
                         n, (unsigned long long)platform_get_ticks_ms(), i, (int)ls[i], (int)s, n - since[i],
                         ch, sh4_read32(cpu, 0x0C2A935Cu), sh4_read32(cpu, 0x0C2A9354u),
                         sh4_read32(cpu, 0x0C2A9358u), sh4_read32(cpu, 0xA05F6900u));
              ls[i] = s; since[i] = n;
          }
      }
      /* A list queued for more than a few interrupts is the stall starting:
       * show what each of the next interrupts was. */
      static int shown = 0;
      for (int i = 0; i < 4; i++)
          if (ls[i] == 2 && n - since[i] > 3 && shown < 40) {
              shown++;
              printf("[WD]   irq#%u level=%d istnrm=%08X istext=%08X sr=%08X c2dst=%08X chcr2=%08X\n", n,
                     (int)((sh4_read32(cpu, 0xFF000028u) - 0x200u) / 0x20u), sh4_read32(cpu, 0xA05F6900u),
                     sh4_read32(cpu, 0xA05F6904u), cpu->ssr, sh4_read32(cpu, 0xA05F6808u),
                     sh4_read32(cpu, 0xFFA0002Cu));
              break;
          }
    }
    if (ch != last) {
        printf("[WD] irq#%u t=%llu cur_chan=%u slot=%u lists=%u,%u,%u,%u istnrm=%08X\n", n,
               (unsigned long long)platform_get_ticks_ms(), ch, sh4_read32(cpu, 0x0C2A935Cu),
               sh4_read32(cpu, 0x0C27DFA4u), sh4_read32(cpu, 0x0C27DFA8u),
               sh4_read32(cpu, 0x0C27DFACu), sh4_read32(cpu, 0x0C27DFB0u),
               sh4_read32(cpu, 0xA05F6900u));
        last = ch;
    }
}

static void sbf_irq(SH4CPU *cpu) {
    sbf_debug_dump(cpu);
    sbf_watchdog_log(cpu);
    uint32_t ssr = cpu->ssr, spc = cpu->spc, sgr = cpu->sgr, pc = cpu->pc;
    cpu->ssr = cpu->sr;
    cpu->spc = cpu->pc;
    cpu->sgr = cpu->r[15];
    cpu->sr |= SR_MD | SR_RB | SR_BL;
    /* On hardware VBR+0x600 (0x8C00FA00) holds a stub the debug monitor
     * installed. The game registers one handler per IRL level in a table the
     * stub reads: VBR+0x21C + (15-level)*4 (it writes +0x224 for level 13 and
     * +0x22C for level 11, e.g. 0x8C0D8240). We do the stub's lookup here. */
    uint32_t intevt = sh4_read32(cpu, 0xFF000028u);
    int level = (int)((intevt - 0x200u) / 0x20u);
    uint32_t handler = 0;
    if (level >= 1 && level <= 15)
        handler = sh4_read32(cpu, cpu->vbr + 0x21Cu + (uint32_t)(15 - level) * 4u);
    {   static int logged = 0;
        if (logged < 6) { logged++;
            printf("[SBF-IRQ] INTEVT=0x%03X level=%d handler=0x%08X\n", intevt, level, handler); } }
    if (!handler) { cpu->ssr = ssr; cpu->spc = spc; cpu->sgr = sgr; cpu->pc = pc; return; }
    cpu->pc = handler;
    cpu->pr = 0;
    sh4_call_indirect(cpu);
    cpu->ssr = ssr; cpu->spc = spc; cpu->sgr = sgr; cpu->pc = pc;
}

static long load_file(const char *path, uint8_t *dst, long max) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    long n = (long)fread(dst, 1, (size_t)max, f);
    fclose(f);
    return n;
}

#ifdef _WIN32
/* Debug: SBF_SAMPLE=1 runs a sampling profiler. A second thread stops the
 * main thread every millisecond, records its instruction pointer, and every
 * five seconds prints the host functions the samples fell in. This sees host
 * code the guest-side counters cannot (a loop that never reads memory). */
#include <windows.h>
#include <dbghelp.h>
#define SBF_SAMPLE_SLOTS 4096
static HANDLE g_main_thread;
static DWORD WINAPI sbf_sampler(LPVOID arg) {
    (void)arg;
    static DWORD64 pcs[SBF_SAMPLE_SLOTS]; static unsigned cnt[SBF_SAMPLE_SLOTS];
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, NULL, TRUE);
    DWORD start = GetTickCount();
    unsigned total = 0;
    timeBeginPeriod(1);
    for (;;) {
        Sleep(1);
        if (SuspendThread(g_main_thread) == (DWORD)-1) continue;
        CONTEXT ctx; ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_main_thread, &ctx)) {
            /* Bucket by function: resolve the symbol start now. */
            char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
            si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
            DWORD64 key = ctx.Rip, disp = 0;
            /* Copy the top of its stack while it is stopped (no locks taken),
             * then, once it runs again, find the innermost recompiled guest
             * function in it: that says what the game is doing, where the
             * instruction pointer alone mostly says "in a memory read". */
            static uint64_t stk[2048]; SIZE_T got = 0;
            ReadProcessMemory(proc, (LPCVOID)ctx.Rsp, stk, sizeof stk, &got);
            ResumeThread(g_main_thread);
            static uintptr_t lo, hi;
            if (!lo) { HMODULE m = GetModuleHandleA(NULL); IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)((char *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
                       lo = (uintptr_t)m; hi = lo + nt->OptionalHeader.SizeOfImage; }
            int guest = getenv("SBF_SAMPLE")[0] == '2';
            if (guest) {
                for (SIZE_T w = 0; w < got / 8; w++)
                    if (stk[w] >= lo && stk[w] < hi && SymFromAddr(proc, stk[w], &disp, si) &&
                        (strncmp(si->Name, "impl_", 5) == 0 || strncmp(si->Name, "func_", 5) == 0)) { key = si->Address; break; }
            } else if (SymFromAddr(proc, ctx.Rip, &disp, si)) key = si->Address;
            unsigned h = (unsigned)(key * 2654435761u) % SBF_SAMPLE_SLOTS;
            while (pcs[h] && pcs[h] != key) h = (h + 1) % SBF_SAMPLE_SLOTS;
            pcs[h] = key; cnt[h]++; total++;
        } else ResumeThread(g_main_thread);
        if (GetTickCount() - start >= 5000) {
            start = GetTickCount();
            printf("[SAMPLE] %u samples, top host functions:\n", total);
            for (int k = 0; k < 15; k++) {
                int best = -1;
                for (int i = 0; i < SBF_SAMPLE_SLOTS; i++)
                    if (cnt[i] && (best < 0 || cnt[i] > cnt[best])) best = i;
                if (best < 0) break;
                char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
                si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
                DWORD64 disp = 0;
                printf("[SAMPLE]   %5.1f%% %s\n", 100.0 * cnt[best] / total,
                       SymFromAddr(proc, pcs[best], &disp, si) ? si->Name : "?");
                cnt[best] = 0;
            }
            memset(pcs, 0, sizeof pcs); memset(cnt, 0, sizeof cnt); total = 0;
            fflush(stdout);
        }
    }
    return 0;
}
static void sbf_start_sampler(void) {
    if (!getenv("SBF_SAMPLE")) return;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                    &g_main_thread, THREAD_ALL_ACCESS, FALSE, 0);
    CreateThread(NULL, 0, sbf_sampler, NULL, 0, NULL);
}
#else
static void sbf_start_sampler(void) {}
#endif


/* ---- Launching from Explorer ----------------------------------------------
 * A double-click starts sbf.exe with its own folder (build-opt) as the
 * working folder, and every path here (extracted/, settings.ini, vmu_a1.bin)
 * is relative to the project folder. So: move to the folder that holds
 * extracted/1ST_READ.BIN, searching up from the exe; send the log to sbf.log
 * when there is no one reading a console; and say why in a message box when
 * the game cannot start, instead of a window that flashes and closes. */
static int sbf_have_console_reader;

static void sbf_fatal(const char *fmt, ...) {
    char msg[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    fprintf(stderr, "%s\n", msg);
    printf("[SBF] FATAL: %s\n", msg);
    fflush(stdout);
#ifdef _WIN32
    MessageBoxA(NULL, msg, "Sega Bass Fishing (recomp)", MB_OK | MB_ICONERROR);
#endif
    exit(1);
}

static int sbf_file_exists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}

static void sbf_find_project_folder(void) {
    if (sbf_file_exists("extracted/1ST_READ.BIN")) return;
#ifdef _WIN32
    char dir[MAX_PATH];
    DWORD n = GetModuleFileNameA(NULL, dir, sizeof dir);
    if (!n || n >= sizeof dir) return;
    for (int up = 0; up < 4; up++) {
        char *slash = strrchr(dir, '\\');
        if (!slash) return;
        *slash = 0;
        char probe[MAX_PATH + 64];
        snprintf(probe, sizeof probe, "%s\\extracted\\1ST_READ.BIN", dir);
        if (sbf_file_exists(probe)) { _chdir(dir); return; }
    }
#endif
}

static void sbf_setup_log(void) {
#ifdef _WIN32
    /* Started from Explorer (or a shortcut): stdout is a console nobody asked
     * for. Log to sbf.log instead and drop the console window. A run with its
     * output redirected, or SBF_CONSOLE=1, keeps stdout as it is. */
    if (_isatty(_fileno(stdout)) && !getenv("SBF_CONSOLE")) {
        DWORD procs[2];
        int own_console = GetConsoleProcessList(procs, 2) <= 1;   /* not run from a shell */
        if (own_console) {
            freopen("sbf.log", "w", stdout);
            freopen("sbf.log", "a", stderr);
            FreeConsole();
            return;
        }
    }
#endif
    sbf_have_console_reader = 1;
}

int main(int argc, char **argv) {
    sbf_find_project_folder();
    sbf_setup_log();
    sbf_start_sampler();
    const char *exe = argc > 1 ? argv[1] : "extracted/1ST_READ.BIN";
    /* The disc folder: the second argument, else disc_path in settings.ini
     * (or DCRECOMP_DISC_PATH), else the folder it was set up from. */
    static char disc_buf[512];   /* platform_setting's buffer is reused */
    { const char *d = argc > 2 ? argv[2] : platform_setting("disc_path");
      snprintf(disc_buf, sizeof disc_buf, "%s", d && *d ? d : DEFAULT_DISC_DIR); }
    const char *disc_dir = disc_buf;
    char track_path[1024];
    snprintf(track_path, sizeof track_path, "%s/%s", disc_dir, TRACK3_NAME);
    /* disc_track (written by the release setup): the high-density data track
     * itself, whatever the dump calls it (a .cue's track 3, a .gdi's track03). */
    { const char *t = platform_setting("disc_track");
      if (t && *t) snprintf(track_path, sizeof track_path, "%s", t); }
    if (!sbf_file_exists(exe))
        sbf_fatal("Cannot find the game program %s.\n\nsbf.exe looks for it in the sbf-recomp folder "
                  "(the folder above build-opt).", exe);
    if (!sbf_file_exists(track_path))
        sbf_fatal("Cannot open the disc image:\n%s\n\nSet disc_path in settings.ini to the folder that holds "
                  "the .cue and the Track .bin files (or disc_track to the data track itself; running Setup again writes it).", track_path);

    /* Buffered log. Unbuffered, every printf was a kernel write, and that cost
     * 99% of the run (~15 fps). The heartbeat flushes, so a killed run keeps
     * all but its last fraction of a second; SBF_UNBUFFERED_LOG=1 restores
     * line-by-line output for chasing a crash. */
    if (getenv("SBF_UNBUFFERED_LOG")) setvbuf(stdout, NULL, _IONBF, 0);
    else setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    printf("[SBF] Sega Bass Fishing recomp bootstrap\n");

    sh4_install_crash_handler();
    sh4_init(&g_cpu);
    /* The save module (BUPPGM.BIN) and a memory card in port A, socket 1
     * (DCRECOMP_VMU, default vmu_a1.bin next to the exe's working folder).
     * On by default since Round 11; SBF_SAVE=0 runs with no card. */
    const char *save = getenv("SBF_SAVE");
    if (!save || strcmp(save, "0") != 0) {
        sh4_register_code_module(bup_find_function);
        /* Its tasks switch stacks with the game's setjmp/longjmp. */
        sh4_sjlj_set_longjmp(0x8C0BAF90u, func_8C0BAF90);
        if (!getenv("DCRECOMP_VMU")) putenv("DCRECOMP_VMU=vmu_a1.bin");
    }
    sh4_set_cpu_ref(&g_cpu);

    DCHardware *hw = dc_hw_init();
    if (!hw) sbf_fatal("dc_hw_init failed");
    sh4_set_hardware(hw);

    if (platform_init(640, 480, "Sega Bass Fishing (recomp)") != 0)
        printf("[SBF] platform_init failed or headless; continuing\n");
    /* Loads the GL entry points (glewInit) and sets up the PVR renderer. In a
     * headless build this is a stub. Must come after platform_init made the
     * GL context, or the first PVR register write calls a NULL GL pointer. */
    if (pvr2_render_init(640, 480) != 0)
        printf("[SBF] pvr2_render_init failed; continuing without rendering\n");
    /* The tile accelerator's triangle buffers. Without this they have no
     * storage and every polygon the game sends is dropped. */
    pvr2_ta_init();

    long n = load_file(exe, g_cpu.ram + (GAME_LOAD_ADDR & g_cpu.ram_mask), 0x00FF0000);
    if (n <= 0) sbf_fatal("Cannot read %s", exe);
    printf("[SBF] loaded %s: %ld bytes at 0x%08X\n", exe, n, GAME_LOAD_ADDR);

    sh4_bios_install_vectors(&g_cpu);
    sh4_bios_set_gdrom_track(track_path, TRACK3_LBA);

    /* State after the boot ROM and IP.BIN bootstrap. */
    g_cpu.sr    = 0x600000F0u;   /* MD=1, RB=1, IMASK=15 */
    g_cpu.fpscr = 0x00040001u;   /* DN=1, round to zero */
    g_cpu.r[15] = 0x8C00F400u;   /* boot stack */
    g_cpu.vbr   = 0x8C00F400u;
    g_cpu.pc    = GAME_LOAD_ADDR;
    g_cpu.pr    = 0;

    sh4_set_irq_handler(sbf_irq);

    /* 0x8C010000-0x8C01FFFF is a Sega debug-monitor stub (relocated at run
     * time to 0x8C004000). It probes the serial port, installs exception
     * vectors at 0x8C00F400, then "launches" the game by loading a register
     * context with PC 0x0C020000 and executing RTE. Only 0x8C020000 onwards is
     * recompiled (see GAME_8C020000.BIN); the game's own crt0 is there: it
     * clears BSS, loads its stack, calls init (0x8C0CBF38) and main
     * (0x8C04B30C). The whole 1ST_READ.BIN is still loaded so RAM matches. */
    g_cpu.pc = 0x8C020000u;
    printf("[SBF] entering func_8C020000 (game crt0)\n");
    func_8C020000(&g_cpu);
    printf("[SBF] entry point returned (pc=0x%08X pr=0x%08X)\n", g_cpu.pc, g_cpu.pr);

    platform_shutdown();
    dc_hw_destroy(hw);
    return 0;
}
