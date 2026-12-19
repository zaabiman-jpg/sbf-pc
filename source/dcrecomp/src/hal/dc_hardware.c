/**
 * Dreamcast Hardware Abstraction Layer Implementation
 *
 * Maps Dreamcast hardware registers and subsystems to modern equivalents.
 * GPU rendering is handled via OpenGL, input via SDL2, sound via SDL2 audio.
 */

#include "hal/dc_hardware.h"
#include "hal/arm7.h"
#include "hal/pvr2.h"
#include "recompiler/sh4_cpu.h"
#include "platform/platform.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

static uint32_t g_trace_vblank;     /* for trace lines */
/* DCRECOMP_FRAMETIME=1: one line per STARTRENDER / FB_R_SOF1 write with the
 * VBlank count and microseconds since that VBlank (frame pacing). */
static uint64_t g_ft_vb_us; static int g_ft = -1;
#define FT_LOG(what, hwp) do { if (g_ft < 0) g_ft = getenv("DCRECOMP_FRAMETIME") ? 1 : 0; \
    if (g_ft) printf("[FT] %s vb %u +%llu\n", what, (unsigned)(hwp)->vblank_count, \
        (unsigned long long)(platform_get_ticks_us() - g_ft_vb_us)); } while (0)


/* Internal hardware state */
struct DCHardware {
    /* Hardware registers (mapped 0x005F6800 - 0x005FA000) */
    uint32_t hw_regs[0x3800 / 4];

    /* System Board state */
    uint32_t sb_istnrm;    /* Normal interrupt status */
    uint32_t sb_istext;    /* External interrupt status */
    uint32_t sb_isterr;    /* Error interrupt status */

    /* PVR state */
    uint32_t pvr_fb_addr1;
    uint32_t pvr_fb_addr2;
    uint32_t pvr_render_addr;
    bool pvr_rendering;
    int frame_count;

    /* Maple (controller) state */
    MapleController controllers[4];
    bool controller_connected[4];

    /* AICA state */
    bool aica_arm_running;

    /* GD-ROM state */
    int gdrom_status;

    /* TA (Tile Accelerator) FIFO buffer */
    uint32_t ta_fifo[32];
    int ta_fifo_pos;

    /* Timing */
    uint64_t vblank_count;
    uint64_t last_vblank_time;
};

/* Register offset calculation */
static inline uint32_t hw_reg_idx(uint32_t addr) {
    if (addr >= 0x005F6800 && addr < 0x005FA000)
        return (addr - 0x005F6800) / 4;
    return 0;
}

uint32_t dc_hw_peek_reg(uint32_t addr) {
    DCHardware *hw = sh4_get_hardware();
    addr &= 0x1FFFFFFF;
    if (!hw || addr < 0x005F6800 || addr >= 0x005FA000)
        return 0;
    return hw->hw_regs[hw_reg_idx(addr)];
}

DCHardware* dc_hw_init(void) {
    DCHardware *hw = (DCHardware *)calloc(1, sizeof(DCHardware));
    if (!hw) return NULL;

    /* Set PVR ID (Holly chip) */
    hw->hw_regs[hw_reg_idx(PVR_ID)] = 0x17FD11DB;

    /* Default framebuffer setup (640x480) */
    hw->pvr_fb_addr1 = 0x00000000;
    hw->pvr_fb_addr2 = 0x00000000;

    /* Connect controller in port 0 */
    hw->controller_connected[0] = true;
    hw->controllers[0].buttons = 0xFFFF; /* All buttons released (active low) */
    hw->controllers[0].ltrig = 0;
    hw->controllers[0].rtrig = 0;
    hw->controllers[0].joyx = 0;
    hw->controllers[0].joyy = 0;

    printf("[HAL] Dreamcast hardware initialized\n");
    return hw;
}

void dc_hw_destroy(DCHardware *hw) {
    if (hw) {
        printf("[HAL] Hardware destroyed (frames rendered: %d)\n", hw->frame_count);
        free(hw);
    }
}

/* Polling detector state */
static uint32_t poll_last_addr = 0;
static int poll_count = 0;
static int poll_reported = 0;

uint32_t dc_hw_read32(DCHardware *hw, uint32_t addr) {
    if (!hw) return 0;

    /* Strip P2 area bits if present */
    uint32_t phys = addr & 0x1FFFFFFF;

    /* Global read counter for heartbeat */
    static uint64_t hw_read_count = 0;
    hw_read_count++;
    if ((hw_read_count & 0xFFFFFFF) == 0) {
        printf("[HEARTBEAT] %llu HW reads, last=0x%08X\n",
               (unsigned long long)hw_read_count, phys);
    }

    /* Detect polling loops */
    if (phys == poll_last_addr) {
        poll_count++;
        if (poll_count == 10 && poll_reported < 50) {
            poll_reported++;
            printf("[POLL] register 0x%08X read 10+ times\n", phys);
        }
        if (poll_count == 1000 && poll_reported < 60) {
            poll_reported++;
            printf("[POLL] register 0x%08X read 1000+ times â€” likely stuck\n", phys);
        }
    } else {
        if (poll_count >= 10 && poll_reported < 60) {
            poll_reported++;
            printf("[POLL] register 0x%08X polled %d times, moving to 0x%08X\n",
                   poll_last_addr, poll_count, phys);
        }
        poll_last_addr = phys;
        poll_count = 1;
    }

    dc_g2_retire_finished(hw);

    switch (phys) {
    case PVR_ID:
        return 0x17FD11DB;

    case PVR_REVISION:
        return 0x00000011;  /* Revision 1.1 */

    case SB_ISTNRM:
        /* VBlank is raised by sh4_poll_irq, which owns the 60Hz clock.
         * Generating it here as well gave us two competing timebases. */
        return hw->sb_istnrm;

    case SB_ISTEXT:
        return hw->sb_istext;

    case SB_ISTERR:
        return hw->sb_isterr;

    case PVR_FB_ADDR1:
        return hw->pvr_fb_addr1;

    case PVR_FB_ADDR2:
        return hw->pvr_fb_addr2;

    case 0x005F688C: { /* SB_FFST - FIFO Status (always report empty/ready) */
        static int ffst_log = 0;
        if (ffst_log < 3) { ffst_log++; printf("[FFST] returning 0\n"); }
        return 0;
    }

    case 0x005F810C: { /* SPG_STATUS - sync pulse generator status */
        /* One line per read.
         *
         * Deriving the line from the millisecond clock looks more honest but
         * is not: the value then changes once per millisecond, so it steps by
         * about 31 lines at a time and a game waiting for one particular line
         * mostly steps straight over it. ChuChu Rocket's frame loop spent
         * 300,000 reads per frame that way.
         *
         * ponytail: the line count no longer measures time, so a game that
         * counts lines to time something will be wrong. None seen yet - they
         * wait for a line or for vblank, and both arrive promptly. Frame pace
         * still comes from the 60Hz VBlank interrupt, not from here. Anchor
         * this to a microsecond clock if a game ever needs the real rate. */
    uint64_t now = platform_get_ticks_ms();
        static uint32_t line = 0;
        line = (line + 1) % 525;
        uint32_t scanline = line;
        uint32_t vsync = (scanline >= 480) ? 1 : 0;  /* VSync during lines 480-524 */
        uint32_t blank = vsync;  /* Blank during VBlank */
        uint32_t fieldnum = (uint32_t)(now / 16) & 1; /* Alternate fields */
        uint32_t result = (scanline & 0x3FF) | (fieldnum << 10) | (blank << 11) | (vsync << 13);
        static int spg_log = 0;
        static uint32_t spg_last = 0;
        if (result != spg_last && spg_log < 20) {
            spg_log++;
            printf("[SPG] scanline=%u vsync=%u blank=%u field=%u val=0x%08X\n",
                   scanline, vsync, blank, fieldnum, result);
            spg_last = result;
        }
        return result;
    }

    default:
        if (phys >= 0x005F6800 && phys < 0x005FA000) {
            return hw->hw_regs[hw_reg_idx(phys)];
        }
        break;
    }

    return 0;
}


/* ---- G2 and PVR DMA ------------------------------------------------------
 *
 * Four G2 channels (AICA, Ext1, Ext2, Dev) and the PVR channel share a layout:
 * seven registers 4 bytes apart holding the device-side address, the root-bus
 * (system RAM) address, the length, direction, trigger select, enable and
 * start. Writing 1 to start runs the transfer; hardware clears it when done
 * and raises a bit in SB_ISTNRM. A game polls the start register to wait, so
 * the clear is the part that matters - a transfer we cannot place still has to
 * finish.
 *
 * ponytail: transfers complete inside the write. Real DMA overlaps with the
 * CPU, and a game that reads the destination before polling would see it early
 * - none do, because on hardware the data is not there yet either. If timing
 * ever matters, this is where a completion deadline would go.
 */
#define DMA_OFF_DEVICE 0x00   /* device-side address (AICA RAM, VRAM, TA) */
#define DMA_OFF_ROOT   0x04   /* system RAM address */
#define DMA_OFF_LEN    0x08
#define DMA_OFF_DIR    0x0C   /* 0 = root -> device, 1 = device -> root */
#define DMA_OFF_START  0x18

/* Where a DMA address points, as a pointer into the memory we own. Returns
 * NULL for anything unmapped, and clamps `len` to what actually fits. */
static uint8_t *dma_resolve(uint32_t addr, uint32_t *len, const char **what) {
    uint32_t phys = addr & 0x1FFFFFFF;

    if (phys >= 0x00800000 && phys < 0x00A00000) {
        uint8_t *aica = sh4_get_aica_ram_ptr();
        uint32_t off = phys - 0x00800000;
        if (!aica) return NULL;
        if (off + *len > DC_AICA_SIZE) *len = DC_AICA_SIZE - off;
        *what = "AICA";
        return aica + off;
    }
    /* 0x04000000 is VRAM as the CPU sees it, 0x11000000 the TA texture path;
     * both land in the same 8MB. */
    uint32_t vram_off = 0xFFFFFFFF;
    if (phys >= 0x04000000 && phys < 0x04800000)      vram_off = phys - 0x04000000;
    else if (phys >= 0x05000000 && phys < 0x05800000) {
        uint32_t off = phys - 0x05000000;
        if (off + *len > DC_VRAM_SIZE) *len = DC_VRAM_SIZE - off;
        *what = "VRAM (32-bit area)";
        return sh4_get_vram32_ptr() + off;
    }
    else if (phys >= 0x11000000 && phys < 0x11800000) vram_off = phys - 0x11000000;
    if (vram_off != 0xFFFFFFFF) {
        uint8_t *vram = sh4_get_vram_ptr();
        if (!vram) return NULL;
        if (vram_off + *len > DC_VRAM_SIZE) *len = DC_VRAM_SIZE - vram_off;
        *what = "VRAM";
        return vram + vram_off;
    }
    if (phys >= DC_RAM_BASE && phys < DC_RAM_BASE + 0x01000000) {
        uint8_t *ram = sh4_get_ram_ptr();
        if (!ram) return NULL;
        *what = "RAM";
        return ram + ((phys - DC_RAM_BASE) & sh4_get_ram_mask());
    }
    return NULL;
}

/* A G2 channel that has copied its data but is not admitting to being done
 * yet. The wait is the point: a driver starts a channel and then records the
 * transfer, and clearing the start bit before it gets that far means the
 * transfer is never in its list to complete.
 *
 * The rate has to be roughly honest, because games time real work against it.
 * ChuChu Rocket locks the descriptor holding its sound driver while the upload
 * to sound RAM is in flight and only releases it from the completion
 * interrupt, then reuses that descriptor for its tone bank about three and a
 * half milliseconds later without waiting - so a transfer that pretends to
 * take longer than the hardware would is a transfer that breaks it. 4MB/s put
 * the 36KB driver upload at nearly nine milliseconds. G2 sustains well over
 * 20MB/s, which is under 1.5ms. This did not on its own fix that game, but
 * the old figure was simply wrong. */
#define G2_BYTES_PER_MS 25000

/* ...and the duration is counted in polls, not milliseconds.
 *
 * A millisecond of ours is not a millisecond of the machine's. The SH-4 side
 * is compiled, not emulated, and nothing paces it, so it covers far more game
 * work per wall-clock millisecond than the hardware would. A transfer told to
 * take one millisecond therefore finishes far later in *game* terms than it
 * ever did on a Dreamcast - and a game that starts a transfer and then does a
 * bounded amount of work before relying on it will lose that race every time.
 *
 * ChuChu Rocket does exactly that: the 36KB sound-driver upload holds its
 * descriptor locked, and the game reuses that descriptor for its tone bank
 * after a short, fixed amount of work. Measured, the completion was delivered
 * 0ms after being raised - delivery was never the problem - but the raise
 * itself waited a wall-clock millisecond, by which time the game had already
 * been past and failed.
 *
 * Polls are a better clock for this. One poll is 256 SH-4 memory accesses,
 * which on hardware is on the order of ten microseconds, so G2 moves roughly
 * this many bytes in one. It scales with what the game is doing rather than
 * with how fast the host happens to be. */
#define G2_BYTES_PER_POLL 250
static struct {
    uint32_t base;
    int      bit;
    uint64_t done_poll;
    int      busy;
} g_g2_busy[5];

static uint64_t g_g2_polls;   /* retire calls, the clock the busy period uses */

/* When the render started by the last STARTRENDER is done (host
 * microseconds), 0 if none is in flight. DCRECOMP_RENDER_US sets how long a
 * render takes; 0 raises render done inside the write, as before. */
static uint64_t g_render_done_us;
static uint64_t render_done_delay_us(void) {
    static long d = -1;
    if (d < 0) { const char *e = getenv("DCRECOMP_RENDER_US"); d = e ? atol(e) : 2000; if (d < 0) d = 0; }
    return (uint64_t)d;
}

static void g2_start_busy(uint32_t base, int bit, uint32_t len) {
    /* DCRECOMP_G2_BPP overrides the rate, for bisecting a game that races its
     * own transfers. */
    static int bpp = -1;
    if (bpp < 0) { const char *e = getenv("DCRECOMP_G2_BPP");
                   bpp = e ? atoi(e) : G2_BYTES_PER_POLL;
                   if (bpp < 1) bpp = G2_BYTES_PER_POLL; }
    uint64_t polls = len / (uint32_t)bpp;
    if (polls < 1) polls = 1;
    for (int i = 0; i < 5; i++) {
        if (g_g2_busy[i].busy && g_g2_busy[i].base != base)
            continue;
        g_g2_busy[i].base = base;
        g_g2_busy[i].bit = bit;
        g_g2_busy[i].done_poll = g_g2_polls + polls;
        g_g2_busy[i].busy = 1;
        return;
    }
}

/* Called from the register read and from the interrupt poll: retire any
 * channel whose time is up, clear its start bit and raise its interrupt. */
/* Called from the tick gate in sh4_poll_irq, not from every poll - it reads
 * the clock, which is the expensive part. */
void dc_g2_retire_finished(DCHardware *hw) {
    if (!hw) return;
    if (g_render_done_us && platform_get_ticks_us() >= g_render_done_us) {
        g_render_done_us = 0;
        hw->sb_istnrm |= (1 << 0) | (1 << 1) | (1 << 2); /* render done: video, isp, tsp */
        hw->pvr_rendering = false;
    }
    uint64_t now = platform_get_ticks_ms();
    g_g2_polls++;
    for (int i = 0; i < 5; i++) {
        if (!g_g2_busy[i].busy || g_g2_polls < g_g2_busy[i].done_poll)
            continue;
        g_g2_busy[i].busy = 0;
        hw->hw_regs[hw_reg_idx(g_g2_busy[i].base + DMA_OFF_START)] = 0;
        hw->hw_regs[hw_reg_idx(g_g2_busy[i].base + DMA_OFF_LEN)] = 0;
        hw->sb_istnrm |= (1u << g_g2_busy[i].bit);
    }
}

static void run_dma(DCHardware *hw, uint32_t base, int istnrm_bit,
                    const char *name) {
    uint32_t device = hw->hw_regs[hw_reg_idx(base + DMA_OFF_DEVICE)];
    uint32_t root   = hw->hw_regs[hw_reg_idx(base + DMA_OFF_ROOT)];
    uint32_t len    = hw->hw_regs[hw_reg_idx(base + DMA_OFF_LEN)] & 0x1FFFFFFF;
    uint32_t dir    = hw->hw_regs[hw_reg_idx(base + DMA_OFF_DIR)] & 1;

    static int dma_log = 0;
    int log = dma_log < 24;

    /* The TA FIFO is a register, not memory - feed it packet by packet. */
    if (!dir && (device & 0x1FFFFFFF) >= 0x10000000
             && (device & 0x1FFFFFFF) < 0x10800000) {
        uint32_t srclen = len;
        const char *sw = "?";
        uint8_t *src = dma_resolve(root, &srclen, &sw);
        int packets = 0;
        if (src) {
            for (uint32_t off = 0; off + 32 <= srclen; off += 32) {
                pvr2_ta_write((const uint32_t *)(src + off));
                packets++;
            }
        }
        if (log) {
            dma_log++;
            printf("[%s-DMA] %d packets (%u bytes) to TA FIFO\n",
                   name, packets, len);
        }
    } else {
        uint32_t copy = len;
        const char *dw = "?", *sw = "?";
        uint8_t *devp = dma_resolve(device, &copy, &dw);
        uint8_t *rootp = dma_resolve(root, &copy, &sw);
        if (devp && rootp && copy) {
            { const char *e = getenv("DCRECOMP_WATCHRANGE");
              if (e && dir) { uint32_t wl = (uint32_t)strtoul(e, NULL, 0) & 0x1FFFFFFF, ra = root & 0x1FFFFFFF;
                  if (ra <= wl && ra + copy > wl) printf("[RANGE] %s-DMA writes 0x%08X..+0x%X\n", name, root, copy); } }
            sh4_guard_check("before G2 DMA"); if (dir) memcpy(rootp, devp, copy);
            else     memcpy(devp, rootp, copy);
            if (log) {
                dma_log++;
                printf("[%s-DMA] %u bytes %s 0x%08X(%s) %s 0x%08X(%s)\n",
                       name, copy, dir ? "from" : "to", device, dw,
                       dir ? "to" : "from", root, sw);
            }
        } else if (log) {
            dma_log++;
            printf("[%s-DMA] unmapped: device 0x%08X dest %s, root 0x%08X %s, len %u\n",
                   name, device, devp ? "ok" : "no", root, rootp ? "ok" : "no", len);
        }
    }

    /* The data has moved, but the channel is still busy as far as the game
     * is concerned - see the note on g2_busy. */
    g2_start_busy(base, istnrm_bit, len);
}

static int hw_write_log = 0;

/* SH4 DMAC register indices (0xFFA00000 base, 4 bytes each) */
#define DMAC_SAR2_IDX  8   /* Source Address Register ch2 (0xFFA00020) */

/* Host time spent per frame in rendering, buffer swap and event pumping,
 * printed with the [FRAME] line (microseconds, reset every 60 frames). */
static uint64_t g_prof_render_us, g_prof_swap_us, g_prof_events_us;

static int64_t aica_pos_at(int ch, uint64_t t_us);
void dc_hw_write32(DCHardware *hw, uint32_t addr, uint32_t val) {
    if (!hw) return;

    uint32_t phys = addr & 0x1FFFFFFF;

    if (hw_write_log < 100) {
        hw_write_log++;
        printf("[HW] write32 phys=0x%08X val=0x%08X\n", phys, val);
    }
    /* Always log DMA-related writes */
    if (phys >= 0x005F7C00 && phys <= 0x005F7C18) {
        printf("[PVR-DMA] write 0x%08X = 0x%08X\n", phys, val);
    }

    /* SB_MDST - Maple DMA start/status */
    if (phys == 0x005F6C18) {
        if (val & 1) {
            uint32_t mdstar = hw->hw_regs[hw_reg_idx(0x005F6C04)];
            sh4_guard_check("before maple DMA"); dc_maple_dma(hw, mdstar); sh4_guard_check("maple DMA");
            hw->hw_regs[hw_reg_idx(0x005F6C18)] = 0;
            hw->sb_istnrm |= (1 << 12); /* Maple DMA complete */
        }
        return;
    }

    switch (phys) {
    case PVR_SOFTRESET:
        if (val & 1) {
            printf("[PVR] Soft reset\n");
        }
        break;

    case PVR_STARTRENDER:
        /* The previous frame's render ends before a new one starts. */
        if (g_render_done_us) { g_render_done_us = 0; hw->sb_istnrm |= (1 << 0) | (1 << 1) | (1 << 2); hw->pvr_rendering = false; }
        { static int n = 0; if (n < 30 && getenv("DCRECOMP_TAORDER")) { n++; printf("[TAORDER] STARTRENDER\n"); } }
        FT_LOG("SR", hw);
        hw->pvr_rendering = true;
        hw->frame_count++;
        { static int every = -1; if (every < 0) { const char *e = getenv("DCRECOMP_FRAMESTATS"); every = e ? atoi(e) : 0; }
          if (every > 0 && (hw->frame_count % every == 0 || hw->frame_count % every == 1)) {
            int pkts, verts, polys; pvr2_ta_get_stats(&pkts, &verts, &polys);
            { extern uint32_t g_ta_hash; printf("[FSTAT] hash %08X ftrv %lu fipr %lu\n", g_ta_hash, g_dbg_ftrv, g_dbg_fipr); g_ta_hash = 2166136261u; g_dbg_ftrv = g_dbg_fipr = 0; }
            #define R_(a) hw->hw_regs[hw_reg_idx(a)]
            printf("[FSTAT] frame %d: %d pkts %d verts %d polys  PARAM=%06X REGION=%06X FB_W_SOF1=%06X FB_W_CTRL=%X FB_R_SOF1=%06X FB_R_CTRL=%X SCALER=%X\n",
                   hw->frame_count, pkts, verts, polys, R_(0x005F8020), R_(0x005F802C), R_(0x005F8060), R_(0x005F8048),
                   R_(0x005F8050), R_(0x005F8044), R_(0x005F80F4));
            #undef R_
          } }
        if (hw->frame_count <= 3) {
            int pkts, verts, polys;
            pvr2_ta_get_stats(&pkts, &verts, &polys);
            printf("[PVR] STARTRENDER frame %d: %d packets, %d verts, %d polys\n",
                   hw->frame_count, pkts, verts, polys);
        }
        /* Render submitted geometry via OpenGL */
        { static int skip = -1; if (skip < 0) skip = getenv("DCRECOMP_NO_RENDER") ? 1 : 0;
          uint64_t t0 = platform_get_ticks_us();
          if (!skip) pvr2_render_frame();
          g_prof_render_us += platform_get_ticks_us() - t0; }

        /* Take the picture before the swap, while the frame is still the back
         * buffer. */
        { static const char *shot = NULL; static long want = 0; static long n = 0;
          static int checked = 0;
          if (!checked) {
              checked = 1;
              shot = getenv("DCRECOMP_SCREENSHOT");
              const char *w = getenv("DCRECOMP_SCREENSHOT_FRAME");
              want = w ? atol(w) : 1;
          }
          /* DCRECOMP_SCREENSHOT_EVERY=N: also <path>.<frame>.ppm every N frames. */
          static long every = -1;
          if (every < 0) { const char *e = getenv("DCRECOMP_SCREENSHOT_EVERY"); every = e ? atol(e) : 0; }
          /* sram.flag: dump sound RAM (and channel 0's position) to sram.bin */
          if ((n % 15) == 0) { FILE *sf = fopen("sram.flag", "rb"); if (sf) { fclose(sf); remove("sram.flag");
              const uint8_t *sr = sh4_get_aica_ram_ptr(); FILE *o = fopen("sram.bin", "wb");
              if (sr && o) { fwrite(sr, 1, 2 * 1024 * 1024, o); }
              if (o) fclose(o);
              printf("[SRAM] dumped; ch0 pos %lld\n", (long long)aica_pos_at(0, platform_get_ticks_us())); } }
          /* ram.flag: dump main RAM to ram.bin */
          if ((n % 15) == 0) { FILE *rf = fopen("ram.flag", "rb"); if (rf) { fclose(rf); remove("ram.flag");
              const uint8_t *mr = sh4_get_ram_ptr(); FILE *o = fopen("ram.bin", "wb");
              if (mr && o) fwrite(mr, 1, 16 * 1024 * 1024, o);
              if (o) fclose(o); printf("[RAM] dumped\n"); } }
          /* burst.flag: the next 12 frames, each one (for chasing flicker) */
          { static int burst, bnum; if (shot && (n % 15) == 0) { FILE *bf = fopen("burst.flag", "rb"); if (bf) { fclose(bf); remove("burst.flag"); { const char *bn = getenv("DCRECOMP_BURST"); burst = bn ? atoi(bn) : 12; } bnum = 0; } }
            if (burst > 0 && shot) { burst--; char p[600]; snprintf(p, sizeof p, "%s.burst%03d.ppm", shot, bnum++); pvr2_screenshot(p); } }
          if (every > 0 && shot && (n + 1) % every == 0) {
              char p[600]; snprintf(p, sizeof p, "%s.%05ld.ppm", shot, n + 1);
              pvr2_screenshot(p);
          }
          if (shot && ++n == want) {
              pvr2_screenshot(shot);
              if (every <= 0) shot = NULL;
          } }
        { uint64_t t0 = platform_get_ticks_us(); platform_swap_buffers(); g_prof_swap_us += platform_get_ticks_us() - t0; }
        /* No TA reset here: the TA may already hold part of the next frame.
         * TA_LIST_INIT is what starts a new one. */
        /* Poll input events to keep window responsive */
        { uint64_t t0 = platform_get_ticks_us(); platform_poll_events(hw); g_prof_events_us += platform_get_ticks_us() - t0; }
        /* Signal render complete via interrupt */
        { static unsigned frames = 0; static uint64_t t0 = 0;
          uint64_t now = platform_get_ticks_ms();
          if (!t0) t0 = now;
          if (++frames % 60 == 0) {
              printf("[FRAME] host time per 60 frames: render %llums swap %llums events %llums\n",
                     (unsigned long long)(g_prof_render_us / 1000), (unsigned long long)(g_prof_swap_us / 1000),
                     (unsigned long long)(g_prof_events_us / 1000));
              g_prof_render_us = g_prof_swap_us = g_prof_events_us = 0;
              static uint64_t lt = 0; static unsigned lv = 0;
                printf("[FRAME] %u rendered, last 60 at %.1f fps, %.1f vblanks/s\n", frames,
                       60000.0 / (double)(now - (lt ? lt : t0) + 1),
                       (hw->vblank_count - lv) * 1000.0 / (double)(now - (lt ? lt : t0) + 1));
                lt = now; lv = hw->vblank_count; } }
        /* Render done comes when the PVR would have finished, not inside the
         * STARTRENDER write. Raised at once, the interrupt reached the game
         * before the code right after its STARTRENDER call had marked the
         * render as in flight (SBF sets a flag there that the handler
         * clears), so the mark stuck, the game waited for the next VBlank
         * instead, and about one frame in six was dropped in play (48-53 fps
         * where the Dreamcast runs 60). dc_g2_retire_finished raises it. */
        if (render_done_delay_us()) g_render_done_us = platform_get_ticks_us() + render_done_delay_us();
        else { hw->sb_istnrm |= (1 << 0) | (1 << 1) | (1 << 2); hw->pvr_rendering = false; }
        break;

    case PVR_FB_ADDR1:
        FT_LOG("FB", hw);
        hw->pvr_fb_addr1 = val; hw->hw_regs[hw_reg_idx(PVR_FB_ADDR1)] = val; /* also readable by the renderer */
        break;

    case PVR_FB_ADDR2:
        hw->pvr_fb_addr2 = val; hw->hw_regs[hw_reg_idx(PVR_FB_ADDR2)] = val; /* also readable by the renderer */
        break;

    case PVR_FB_RENDER:
        hw->pvr_render_addr = val; hw->hw_regs[hw_reg_idx(PVR_FB_RENDER)] = val; /* also readable by the renderer */
        break;

    case SB_ISTNRM:
        /* Writing 1 bits clears them */
        { static int n = 0, on = -1;
          if (on < 0) on = getenv("DCRECOMP_ACKLOG") ? 1 : 0;
          if (on && n < 100000 && (val & (1u << 19))) {
              n++;
              printf("[ACK] t=%llu ISTNRM write %08X (pending %08X)\n",
                     (unsigned long long)platform_get_ticks_ms(), val, hw->sb_istnrm);
          } }
        hw->sb_istnrm &= ~val;
        break;

    case SB_ISTEXT:
        hw->sb_istext &= ~val;
        break;

    case SB_ISTERR:
        hw->sb_isterr &= ~val;
        break;

    case AICA_ARM_RESET:
        hw->aica_arm_running = !(val & 1);
        printf("[AICA] ARM %s\n", hw->aica_arm_running ? "started" : "reset");
        break;

    case TA_LIST_INIT:
        { static int n = 0; if (n < 30 && getenv("DCRECOMP_TAORDER")) { n++; printf("[TAORDER] TA_LIST_INIT\n"); } }
        hw->ta_fifo_pos = 0;
        pvr2_ta_reset();
        break;

    /* G2 channels: AICA, Ext1, Ext2, Dev - and the PVR channel. */
    case 0x005F7818: if (val & 1) run_dma(hw, 0x005F7800, 15, "AICA"); return;
    case 0x005F7838: if (val & 1) run_dma(hw, 0x005F7820, 16, "EXT1"); return;
    case 0x005F7858: if (val & 1) run_dma(hw, 0x005F7840, 17, "EXT2"); return;
    case 0x005F7878: if (val & 1) run_dma(hw, 0x005F7860, 18, "DEV");  return;

    case SB_C2DST:
        if (val & 1) {
            /* CH2-DMA: SH4 DMAC Channel 2 â†’ PVR (TA FIFO or VRAM)
             * Source: SH4 DMAC SAR2 register (system RAM address)
             * Dest:   SB_C2DSTAT (PVR address, default 0x10000000 = TA FIFO)
             * Length: SB_C2DLEN */
            uint32_t c2d_dest = hw->hw_regs[hw_reg_idx(SB_C2DSTAT)];
            uint32_t c2d_len  = hw->hw_regs[hw_reg_idx(SB_C2DLEN)];
            uint32_t c2d_src  = sh4_get_dmac_reg(DMAC_SAR2_IDX);
            uint32_t ram_mask = sh4_get_ram_mask();

            static int ch2_log = 0, ch2_max = -1;
            if (ch2_max < 0) { const char *e = getenv("DCRECOMP_CH2LOG"); ch2_max = e ? atoi(e) : 20; }
            if (ch2_log < ch2_max) {
                ch2_log++;
                printf("[CH2-DMA] t=%llu TRIGGER: src=0x%08X dest=0x%08X len=%u\n",
                       (unsigned long long)platform_get_ticks_ms(), c2d_src, c2d_dest, c2d_len);
            }

            if (c2d_len > 0) {
                uint8_t *ram = sh4_get_ram_ptr();
                if (ram) {
                    uint32_t src_offset = (c2d_src & 0x1FFFFFFF) & ram_mask;
                    uint32_t dest_phys = c2d_dest & 0x1FFFFFFF;

                    if (dest_phys >= 0x10000000 && dest_phys < 0x10800000) {
                        FT_LOG("TA", hw);
                        /* DMA to TA FIFO â€” send as 32-byte packets */
                        int packets = 0;
                        for (uint32_t off = 0; off + 32 <= c2d_len; off += 32) {
                            const uint32_t *pkt = (const uint32_t *)(ram + ((src_offset + off) & ram_mask));
                            pvr2_ta_write(pkt);
                            packets++;
                        }
                        FT_LOG("TAend", hw);
                        if (ch2_log <= 20) {
                            printf("[CH2-DMA] Sent %d packets (%u bytes) to TA FIFO\n",
                                   packets, c2d_len);
                        }
                    } else if (dest_phys >= 0x11000000 && dest_phys < 0x12000000) {
                        /* DMA to TA texture path â†’ VRAM write */
                        uint8_t *vram = sh4_get_vram_ptr();
                        if (vram) {
                            uint32_t vram_offset = dest_phys - 0x11000000;
                            uint32_t copy_len = c2d_len;
                            if (vram_offset + copy_len > DC_VRAM_SIZE)
                                copy_len = DC_VRAM_SIZE - vram_offset;
                            memcpy(vram + vram_offset, ram + src_offset, copy_len);
                            if (ch2_log <= 20)
                                printf("[CH2-DMA] Texture upload: %u bytes to VRAM[0x%06X]\n",
                                       copy_len, vram_offset);
                        }
                    } else if (dest_phys >= DC_VRAM_BASE && dest_phys < DC_VRAM_BASE + DC_VRAM_SIZE) {
                        /* DMA to VRAM (direct) */
                        uint8_t *vram = sh4_get_vram_ptr();
                        if (vram) {
                            uint32_t vram_offset = dest_phys - DC_VRAM_BASE;
                            uint32_t copy_len = c2d_len;
                            if (vram_offset + copy_len > DC_VRAM_SIZE)
                                copy_len = DC_VRAM_SIZE - vram_offset;
                            memcpy(vram + vram_offset, ram + src_offset, copy_len);
                            if (ch2_log <= 20)
                                printf("[CH2-DMA] Direct VRAM: %u bytes to VRAM[0x%06X]\n",
                                       copy_len, vram_offset);
                        }
                    } else {
                        if (ch2_log <= 20)
                            printf("[CH2-DMA] Unknown dest 0x%08X (len=%u)\n",
                                   c2d_dest, c2d_len);
                    }
                }
            }

            /* Update SB_C2DSTAT to reflect end position */
            hw->hw_regs[hw_reg_idx(SB_C2DSTAT)] = c2d_dest + c2d_len;
            hw->hw_regs[hw_reg_idx(SB_C2DLEN)] = 0;
            hw->sb_istnrm |= (1 << 19); /* CH2-DMA complete interrupt */
            hw->hw_regs[hw_reg_idx(SB_C2DST)] = 0;
        }
        break;

    case SB_SDST:
        if (val & 1) {
            /* Sort-DMA: system RAM â†’ TA with sorting */
            uint32_t sd_tag  = hw->hw_regs[hw_reg_idx(SB_SDSTAG)];
            uint32_t sd_star = hw->hw_regs[hw_reg_idx(SB_SDSTAR)];
            uint32_t sd_len  = hw->hw_regs[hw_reg_idx(SB_SDLEN)];
            uint32_t sd_dir  = hw->hw_regs[hw_reg_idx(SB_SDDIR)];
            printf("[SORT-DMA] TRIGGER: tag=0x%08X star=0x%08X len=%u dir=%u\n",
                   sd_tag, sd_star, sd_len, sd_dir);
            if (sd_dir == 0 && sd_len > 0) {
                uint8_t *ram = sh4_get_ram_ptr();
                if (ram) {
                    /* Sort-DMA uses a table of pointers (sort table) to
                     * traverse linked list entries and send to TA in sorted order.
                     * For now, do a simple linear DMA from sd_star to TA. */
                    uint32_t ram_offset = sd_star & 0x00FFFFFF;
                    int packets = 0;
                    for (uint32_t off = 0; off + 32 <= sd_len; off += 32) {
                        const uint32_t *pkt = (const uint32_t *)(ram + ram_offset + off);
                        pvr2_ta_write(pkt);
                        packets++;
                    }
                    printf("[SORT-DMA] Sent %d packets (%u bytes) to TA\n",
                           packets, sd_len);
                }
            }
            hw->sb_istnrm |= (1 << 20); /* Sort-DMA complete */
            hw->hw_regs[hw_reg_idx(SB_SDST)] = 0;
        }
        break;

    /* SB_MDST handled above the switch via if-check */

    case SB_PDST:
        if (val & 1) {
            /* PVR DMA trigger - transfer data from system RAM to TA FIFO */
            uint32_t pvr_addr = hw->hw_regs[hw_reg_idx(SB_PDSTAP)];
            uint32_t sys_addr = hw->hw_regs[hw_reg_idx(SB_PDSTAR)];
            uint32_t length   = hw->hw_regs[hw_reg_idx(SB_PDLEN)];
            uint32_t dir      = hw->hw_regs[hw_reg_idx(SB_PDDIR)];
            printf("[PVR-DMA] TRIGGER: sys=0x%08X pvr=0x%08X len=%u dir=%u\n",
                   sys_addr, pvr_addr, length, dir);
            if (dir == 0 && length > 0) {
                /* DMA to PVR (TA FIFO or VRAM) */
                uint8_t *ram = sh4_get_ram_ptr();
                if (ram) {
                    /* System address needs P1/P2 strip */
                    uint32_t ram_offset = sys_addr & 0x00FFFFFF;
                    uint32_t bytes = length;
                    int packets = 0;
                    if (pvr_addr >= 0x10000000 && pvr_addr < 0x10800000) {
                        /* DMA to TA FIFO - send as 32-byte packets */
                        for (uint32_t off = 0; off + 32 <= bytes; off += 32) {
                            const uint32_t *pkt = (const uint32_t *)(ram + ram_offset + off);
                            pvr2_ta_write(pkt);
                            packets++;
                        }
                        printf("[PVR-DMA] Sent %d packets (%u bytes) to TA FIFO\n",
                               packets, bytes);
                    } else {
                        printf("[PVR-DMA] Non-TA destination 0x%08X (len=%u) - TODO\n",
                               pvr_addr, bytes);
                    }
                }
            }
            /* Signal DMA complete */
            hw->sb_istnrm |= (1 << 11); /* PVR-DMA complete */
            hw->hw_regs[hw_reg_idx(SB_PDST)] = 0; /* Clear start bit */
        }
        break;

    default:
        if (phys >= 0x005F6800 && phys < 0x005FA000) {
            hw->hw_regs[hw_reg_idx(phys)] = val;
        }
        /* TA FIFO writes (0x10000000 - 0x107FFFFF)
         * Direct word-by-word writes accumulate into 32-byte packets.
         * NOTE: Only process if TA list has been initialized (ta_fifo_pos >= 0).
         * Scattered writes to random offsets are likely VRAM/texture ops, not TA. */
        if (phys >= 0x10000000 && phys < 0x10800000) {
            static int ta_direct_count = 0;
            ta_direct_count++;
            if (ta_direct_count <= 5) {
                printf("[TA-DIRECT] word #%d to 0x%08X val=0x%08X (fifo_pos=%d)\n",
                       ta_direct_count, phys, val, hw->ta_fifo_pos);
            } else if (ta_direct_count == 1000) {
                printf("[TA-DIRECT] 1000 direct writes to TA range (suppressing)\n");
            }
            /* Accumulate into FIFO and dispatch 32-byte packets */
            hw->ta_fifo[hw->ta_fifo_pos & 7] = val;
            hw->ta_fifo_pos++;
            if ((hw->ta_fifo_pos & 7) == 0) {
                pvr2_ta_write(hw->ta_fifo);
            }
        }
        break;
    }
}

/* ========== PVR GPU ========== */

void dc_pvr_init(DCHardware *hw) {
    printf("[PVR] PowerVR2 initialized\n");
    hw->pvr_rendering = false;
    hw->frame_count = 0;
}

void dc_pvr_start_render(DCHardware *hw) {
    hw->pvr_rendering = true;
    hw->frame_count++;
}

void dc_pvr_submit_vertex(DCHardware *hw, const PVRVertex *vtx) {
    (void)hw;
    (void)vtx;
    /* TODO: Buffer vertex for rendering via OpenGL */
}

void dc_pvr_begin_list(DCHardware *hw, PVRListType type) {
    (void)hw;
    (void)type;
    /* TODO: Begin polygon list submission */
}

void dc_pvr_end_list(DCHardware *hw) {
    (void)hw;
    /* TODO: End polygon list */
}

/* ---- AICA registers ----------------------------------------------------
 *
 * 0x00700000-0x00707FFF. Mostly channel state the ARM7 owns; the one that
 * matters to us is 0x00702C00, whose bit 0 holds that processor in reset. */
#define AICA_REG_SIZE   0x8000
#define AICA_ARM_RESET_OFF  0x2C00

/* The AICA has an interrupt controller of its own. SCI* is the ARM's side and
 * MCI* the SH-4's, both using the same bit numbering. The driver reports a
 * command finished by raising a bit in MCIPD, which reaches the SH-4 as the G2
 * AICA interrupt - that reply is the thing a game sits waiting for. */
#define AICA_TIMER_A    0x2890
#define AICA_TIMER_B    0x2894
#define AICA_TIMER_C    0x2898
#define AICA_SCIEB      0x289C
#define AICA_SCIPD      0x28A0
#define AICA_SCIRE      0x28A4
#define AICA_MCIEB      0x28B4
#define AICA_MCIPD      0x28B8
#define AICA_MCIRE      0x28BC
#define AICA_SCILV0     0x28A8
#define AICA_SCILV1     0x28AC
#define AICA_SCILV2     0x28B0
#define AICA_INTREQ     0x2D00
#define AICA_INTCLEAR   0x2D04
#define AICA_INT_TIMER_A  6

static unsigned g_timer_a_fires;   /* Timer A overflows, ever */
static unsigned g_timer_fires[3];  /* A, B, C overflows (AICATRACE prints them) */
static unsigned g_aica_keyons;   /* channels actually started, ever */
static uint32_t g_aica_regs[AICA_REG_SIZE / 4];
static ARM7     g_arm7;
static bool     g_arm7_wired;

static uint32_t *aica_reg(uint32_t off) {
    return &g_aica_regs[(off & (AICA_REG_SIZE - 1)) / 4];
}

/* Timer A counts the AICA's 44.1kHz sample clock - 44.1 samples per
 * millisecond - and it does that whether or not the processor beside it is
 * getting any work done. Driving it from the microsecond clock keeps the two
 * independent, which is how the hardware is: an earlier version advanced it
 * from instructions retired, and then a processor running at a fifth of its
 * clock got a timer running at a fifth of its rate.
 *
 * The millisecond clock is no good for this. On Windows it is GetTickCount64
 * and moves in 15.6ms steps, so a timer driven off it fires sixty-odd times a
 * second at best. ChuChu Rocket's driver programs Timer A for a thousand and
 * counts those interrupts to sequence its own initialisation.
 *
 * A period can be as short as 44 samples, so catching up across a long gap
 * means several overflows; the driver only sees one interrupt for them, which
 * is what the hardware would do too - SCIPD is a bit, not a count. */
static void aica_advance_timer_a(void) {
    static uint64_t last_us;
    static uint32_t frac_us;

    uint64_t now_us = platform_get_ticks_us();
    if (!last_us) { last_us = now_us; return; }

    uint64_t elapsed = now_us - last_us + frac_us;
    uint32_t samples = (uint32_t)(elapsed * 441 / 10000);   /* 44.1 per ms */
    if (!samples)
        return;
    frac_us = (uint32_t)(elapsed - (uint64_t)samples * 10000 / 441);
    last_us = now_us;

    /* Timers A, B and C are the same counter three times over, raising SCIPD
     * bits 6, 7 and 8. Sega Bass Fishing's driver ticks off Timer B and never
     * enables A, so emulating A alone left it with no interrupt at all. Each
     * keeps its own remainder so a prescaled timer does not lose samples. */
    static uint32_t rem[3];
    for (int t = 0; t < 3; t++) {
        uint32_t *tr = aica_reg(AICA_TIMER_A + 4 * t);
        uint32_t shift = (*tr >> 8) & 7;
        uint32_t total = rem[t] + samples;
        uint32_t ticks = total >> shift;
        rem[t] = total & ((1u << shift) - 1);
        uint32_t count = (*tr & 0xFF) + ticks;
        if (count > 0xFF) {
            if (t == 0) g_timer_a_fires++;
            g_timer_fires[t]++;
            *aica_reg(AICA_SCIPD) |= 1u << (AICA_INT_TIMER_A + t);
            count &= 0xFF;
        }
        *tr = (*tr & ~0xFFu) | count;
    }
    arm7_set_fiq(&g_arm7, (*aica_reg(AICA_SCIPD) & *aica_reg(AICA_SCIEB)) != 0);
}

/* FIQ tracks pending-and-enabled continuously: the driver clears SCIPD through
 * SCIRE and expects the line to drop with it. */
static void aica_refresh_fiq(void) {
    arm7_set_fiq(&g_arm7, (*aica_reg(AICA_SCIPD) & *aica_reg(AICA_SCIEB)) != 0);
}

/* The three SCILV registers are bit-planes, not values: for pending interrupt
 * N, its priority level is bit N of each, low plane first. The driver's FIQ
 * handler reads that level out of INTRequest to decide what actually fired, so
 * a handler that always reads zero has nothing to dispatch on and spins. */
static uint32_t aica_int_level(void) {
    uint32_t pending = g_aica_regs[AICA_SCIPD / 4] & g_aica_regs[AICA_SCIEB / 4];
    if (!pending)
        return 0;
    int n = 0;
    while (!(pending & (1u << n)))
        n++;
    return ((g_aica_regs[AICA_SCILV0 / 4] >> n) & 1) |
           (((g_aica_regs[AICA_SCILV1 / 4] >> n) & 1) << 1) |
           (((g_aica_regs[AICA_SCILV2 / 4] >> n) & 1) << 2);
}

/* ---- Channel playback position ------------------------------------------
 *
 * Nothing is mixed yet, but a driver that streams audio needs to see its
 * channels move: it reads a channel's current address (CA) through the
 * monitor registers to learn how much of a ring buffer has played, and only
 * then asks the game for the next chunk. With CA stuck at zero, Sega Bass
 * Fishing's title music read three chunks from disc and stopped, and the
 * title screen, which runs off the music, stopped with it.
 *
 * So each channel keeps the time it was keyed on, and CA is worked out from
 * elapsed time and the channel's pitch, wrapping between the loop points. */
static int g_in_arm7;
#define AICA_MSLC   0x280C      /* bits 13-8: channel the monitor shows */
#define AICA_MON_LP 0x2810      /* bit 15: loop end passed since last read */
#define AICA_MON_CA 0x2814      /* current address, samples from SA */

static struct {
    bool     playing;
    uint64_t start_us;
    uint32_t loops_seen;        /* wraps already reported through LP */
    /* mixer */
    bool     sounding;          /* playing, or releasing after key-off */
    uint64_t rel_us;            /* key-off time, 0 while held */
    uint32_t dec_pos;           /* ADPCM: next sample index to decode */
    int32_t  prev, quant;       /* ADPCM decoder state */
    bool     loop_saved;
    int32_t  loop_prev, loop_quant;
    int64_t  ci[2];             /* mixer: the last two samples fetched (index, value) */
    int32_t  cv[2];
} g_aica_ch[64];

static double aica_ch_rate(int ch) {
    uint32_t r = g_aica_regs[(ch * 0x80 + 0x18) / 4];
    int oct = (int)((r >> 11) & 0xF);
    if (oct & 8) oct -= 16;
    double rate = 44100.0 * (1024 + (r & 0x3FF)) / 1024.0;
    return oct >= 0 ? rate * (double)(1u << oct) : rate / (double)(1u << -oct);
}

/* Position of channel ch now, in samples from its start address, plus how
 * many times it has gone round its loop. A channel without loop stops (and
 * keys off) at its end address. */
static uint32_t aica_ch_pos(int ch, uint32_t *wraps) {
    *wraps = 0;
    if (!g_aica_ch[ch].playing) return 0;
    uint32_t w0 = g_aica_regs[(ch * 0x80) / 4];
    uint32_t lsa = g_aica_regs[(ch * 0x80 + 0x08) / 4] & 0xFFFF;
    uint32_t lea = g_aica_regs[(ch * 0x80 + 0x0C) / 4] & 0xFFFF;
    double el = (double)(platform_get_ticks_us() - g_aica_ch[ch].start_us) / 1e6;
    uint64_t pos = (uint64_t)(el * aica_ch_rate(ch));
    if (lea == 0 || pos < lea) return (uint32_t)pos;
    if (!(w0 & 0x200)) {        /* LPCTL off: one shot, now finished */
        g_aica_ch[ch].playing = false;
        return lea;
    }
    uint32_t len = lea > lsa ? lea - lsa : 1;
    uint64_t over = pos - lea;
    *wraps = (uint32_t)(over / len) + 1;
    return lsa + (uint32_t)(over % len);
}

/* KEY_ON_EX applies every channel's KEY_ON bit at once. */
static void aica_key_on_ex(void) {
    uint64_t now = platform_get_ticks_us();
    for (int ch = 0; ch < 64; ch++) {
        bool on = (g_aica_regs[(ch * 0x80) / 4] & 0x4000) != 0;
        if (on && !g_aica_ch[ch].playing) {
            g_aica_ch[ch].playing = true;
            g_aica_ch[ch].start_us = now;
            g_aica_ch[ch].loops_seen = 0;
            g_aica_ch[ch].sounding = true;
            g_aica_ch[ch].rel_us = 0;
            g_aica_ch[ch].dec_pos = 0;
            g_aica_ch[ch].prev = 0;
            g_aica_ch[ch].quant = 0x7F;
            g_aica_ch[ch].loop_saved = false;
            g_aica_ch[ch].ci[0] = g_aica_ch[ch].ci[1] = -1;
        } else if (!on && g_aica_ch[ch].playing) {
            g_aica_ch[ch].playing = false;
            if (g_aica_ch[ch].sounding && !g_aica_ch[ch].rel_us) g_aica_ch[ch].rel_us = now;
        }
    }
}

/* ---- Mixer ----------------------------------------------------------------
 *
 * Every channel is played from the same timeline as CA above (key-on time and
 * pitch), so what is heard is what the driver believes has played. Direct
 * send only: TL, DISDL and DIPAN set the level, and the effects DSP (reverb)
 * is not run. The envelope is reduced to a release fade after key-off. */
static const int32_t k_adpcm_qs[8] = { 0x0E6, 0x0E6, 0x0E6, 0x0E6, 0x133, 0x199, 0x200, 0x266 };
static const int32_t k_adpcm_scale[16] = { 1, 3, 5, 7, 9, 11, 13, 15, -1, -3, -5, -7, -9, -11, -13, -15 };

/* Sample index of channel ch at time t, or -1 once a one-shot has ended.
 * *frac (if given) gets the position between that sample and the next, and
 * *next the index of the next one (the loop start after the loop end). */
static int64_t aica_pos_at2(int ch, uint64_t t_us, double *frac, int64_t *next);

static int64_t aica_pos_at(int ch, uint64_t t_us) {
    uint32_t base = (uint32_t)ch * 0x80u / 4u;
    uint32_t w0 = g_aica_regs[base];
    uint32_t lsa = g_aica_regs[base + 2] & 0xFFFF;
    uint32_t lea = g_aica_regs[base + 3] & 0xFFFF;
    if (t_us < g_aica_ch[ch].start_us) return 0;
    uint64_t pos = (uint64_t)((double)(t_us - g_aica_ch[ch].start_us) * 1e-6 * aica_ch_rate(ch));
    if (lea == 0 || pos < lea) return (int64_t)pos;
    if (!(w0 & 0x200)) return -1;
    uint32_t len = lea > lsa ? lea - lsa : 1;
    return (int64_t)(lsa + (pos - lea) % len);
}

static int64_t aica_pos_at2(int ch, uint64_t t_us, double *frac, int64_t *next) {
    uint32_t base = (uint32_t)ch * 0x80u / 4u;
    uint32_t w0 = g_aica_regs[base];
    uint32_t lsa = g_aica_regs[base + 2] & 0xFFFF;
    uint32_t lea = g_aica_regs[base + 3] & 0xFFFF;
    *frac = 0.0;
    if (t_us < g_aica_ch[ch].start_us) { *next = 0; return 0; }
    double pf = (double)(t_us - g_aica_ch[ch].start_us) * 1e-6 * aica_ch_rate(ch);
    uint64_t pos = (uint64_t)pf;
    *frac = pf - (double)pos;
    int64_t r;
    if (lea == 0 || pos < lea) r = (int64_t)pos;
    else if (!(w0 & 0x200)) return -1;
    else { uint32_t len = lea > lsa ? lea - lsa : 1; r = (int64_t)(lsa + (pos - lea) % len); }
    *next = r + 1;
    if (lea && *next >= (int64_t)lea) *next = (w0 & 0x200) ? (int64_t)lsa : r;
    return r;
}

static int32_t aica_sample(int ch, uint32_t pos, const uint8_t *ram);

/* The sample at index i through a two-entry cache, so the interpolating mixer
 * can ask for i and i+1 without stepping the ADPCM decoder backwards. */
static int32_t aica_sample_cached(int ch, int64_t i, const uint8_t *ram) {
    if (g_aica_ch[ch].ci[1] == i) return g_aica_ch[ch].cv[1];
    if (g_aica_ch[ch].ci[0] == i) return g_aica_ch[ch].cv[0];
    int32_t v = aica_sample(ch, (uint32_t)i, ram);
    g_aica_ch[ch].ci[0] = g_aica_ch[ch].ci[1]; g_aica_ch[ch].cv[0] = g_aica_ch[ch].cv[1];
    g_aica_ch[ch].ci[1] = i; g_aica_ch[ch].cv[1] = v;
    return v;
}

static int32_t aica_sample(int ch, uint32_t pos, const uint8_t *ram) {
    uint32_t base = (uint32_t)ch * 0x80u / 4u;
    uint32_t w0 = g_aica_regs[base];
    uint32_t sa = ((w0 & 0x7F) << 16) | (g_aica_regs[base + 1] & 0xFFFF);
    int fmt = (int)((w0 >> 7) & 3);
    if (fmt == 0) {
        uint32_t a = (sa + pos * 2) & 0x1FFFFE;
        return (int16_t)(ram[a] | ram[a + 1] << 8);
    }
    if (fmt == 1) return (int32_t)(int8_t)ram[(sa + pos) & 0x1FFFFF] << 8;
    /* Yamaha ADPCM: decode forward from where we were; restart at the loop
     * start (with the state saved there) or from the top when it goes back. */
    uint32_t lsa = g_aica_regs[base + 2] & 0xFFFF;
    /* The mixer runs at 44.1 kHz, so a slower channel asks for the same
     * sample more than once. That is the last one decoded: hand it back.
     * Treating it as a step backwards restarted the decoder at the loop start
     * and, past 4096 samples, skipped ahead with the wrong state - the hiss
     * over the intro music. */
    if (pos + 1 == g_aica_ch[ch].dec_pos) return g_aica_ch[ch].prev;
    static int cont = -1; if (cont < 0) cont = getenv("DCRECOMP_ADPCM_CONT") ? 1 : 0;
    static int alog = -1; static unsigned an; if (alog < 0) alog = getenv("DCRECOMP_ADPCMLOG") ? 1 : 0;
    if (alog && an < 200 && (pos < g_aica_ch[ch].dec_pos || pos - g_aica_ch[ch].dec_pos > 4096)) {
        an++; printf("[ADPCM] ch%d %s pos %u dec_pos %u lsa %u saved %d prev %d quant %d\n", ch,
               pos < g_aica_ch[ch].dec_pos ? "back" : "jump", pos, g_aica_ch[ch].dec_pos, lsa,
               (int)g_aica_ch[ch].loop_saved, g_aica_ch[ch].prev, g_aica_ch[ch].quant); }
    if (cont && pos < g_aica_ch[ch].dec_pos && pos <= lsa + 64 && g_aica_ch[ch].loop_saved) {
        g_aica_ch[ch].dec_pos = lsa;   /* a wrap: keep the decoder state running */
    } else
    if (pos < g_aica_ch[ch].dec_pos) {
        if (g_aica_ch[ch].loop_saved && pos >= lsa) {
            g_aica_ch[ch].dec_pos = lsa;
            g_aica_ch[ch].prev = g_aica_ch[ch].loop_prev;
            g_aica_ch[ch].quant = g_aica_ch[ch].loop_quant;
        } else {
            /* No saved loop state: carry on from here rather than decode
             * the whole sample again (that cost a wrap's worth of decoding
             * per output sample on a short loop, and slowed the demo to 3 fps). */
            g_aica_ch[ch].dec_pos = pos;
        }
    }
    if (pos - g_aica_ch[ch].dec_pos > 4096) {      /* far jump: don't spin */
        if (!g_aica_ch[ch].loop_saved && g_aica_ch[ch].dec_pos <= lsa && pos >= lsa) {
            g_aica_ch[ch].loop_saved = true;
            g_aica_ch[ch].loop_prev = g_aica_ch[ch].prev;
            g_aica_ch[ch].loop_quant = g_aica_ch[ch].quant;
        }
        g_aica_ch[ch].dec_pos = pos;
    }
    while (g_aica_ch[ch].dec_pos <= pos) {
        uint32_t i = g_aica_ch[ch].dec_pos;
        if (i == lsa && !g_aica_ch[ch].loop_saved) {
            g_aica_ch[ch].loop_saved = true;
            g_aica_ch[ch].loop_prev = g_aica_ch[ch].prev;
            g_aica_ch[ch].loop_quant = g_aica_ch[ch].quant;
        }
        uint8_t b = ram[(sa + i / 2) & 0x1FFFFF];
        int n = (i & 1) ? (b >> 4) : (b & 0xF);
        /* The step is rounded toward zero, as the chip does (MAME, flycast).
         * Rounding down (>> 3 of a negative) added a -0.5 bias per falling
         * step: long loops drifted thousands below zero and clipped - the
         * crackle under the intro and the lure screen. */
        int32_t d = g_aica_ch[ch].quant * (k_adpcm_scale[n & 7] & 0xF) / 8;
        int32_t p = g_aica_ch[ch].prev + ((n & 8) ? -d : d);
        if (p > 32767) p = 32767; if (p < -32768) p = -32768;
        g_aica_ch[ch].prev = p;
        int32_t q = (g_aica_ch[ch].quant * k_adpcm_qs[n & 7]) >> 8;
        if (q < 0x7F) q = 0x7F; if (q > 0x6000) q = 0x6000;
        g_aica_ch[ch].quant = q;
        g_aica_ch[ch].dec_pos++;
    }
    return g_aica_ch[ch].prev;
}

/* ---- Effects DSP ----------------------------------------------------------
 *
 * The AICA's DSP runs a 128-step microprogram once per 44.1 kHz sample. The
 * sound driver loads it (MPRO 0x3400, COEF 0x3000, MADRS 0x3200) and points it
 * at a ring buffer in sound RAM (RBP/RBL, 0x2804); games use it for reverb and
 * echo. Inputs are the channels' effect sends (ISEL/IMXL, MIXS), outputs are
 * the 16 EFREGs, which EFSDL/EFPAN at 0x2000+4n mix into the output. This
 * follows the documented instruction format as MAME's interpreter has it.
 * DCRECOMP_NO_DSP=1 turns it off. */
static struct {
    int32_t temp[128], mems[32], mixs[16], efreg[16];
    int32_t memval[4];
    int32_t frc, yreg, adrs;
    uint32_t dec;
    int last;      /* steps to run: up to the last non-empty one, -1 = recount */
} g_dsp = { .last = -1 };

static uint16_t dsp_pack(int32_t val) {
    int sign = (val >> 23) & 1;
    uint32_t temp = (uint32_t)(val ^ (val << 1)) & 0xFFFFFF;
    int exponent = 0;
    for (int k = 0; k < 12; k++) { if (temp & 0x800000) break; temp <<= 1; exponent++; }
    if (exponent < 12) val = (val << exponent) & 0x3FFFFF; else val <<= 11;
    val >>= 11; val &= 0x7FF;
    return (uint16_t)((sign << 15) | (exponent << 11) | val);
}

static int32_t dsp_unpack(uint16_t val) {
    int sign = (val >> 15) & 1, exponent = (val >> 11) & 0xF, mantissa = val & 0x7FF;
    int32_t uval = mantissa << 11;
    if (exponent > 11) { exponent = 11; uval |= sign << 22; }
    else uval |= (sign ^ 1) << 22;
    uval |= sign << 23;
    uval = (int32_t)((uint32_t)uval << 8) >> 8;
    return uval >> exponent;
}

static inline int32_t sx24(int32_t v) { return (int32_t)((uint32_t)v << 8) >> 8; }

static void dsp_sample(uint8_t *aram) {
    const uint32_t *R = g_aica_regs;
    if (g_dsp.last < 0) {
        g_dsp.last = 0;
        for (int st = 127; st >= 0; st--) {
            const uint32_t *ip = &R[0x3400 / 4 + st * 4];
            if ((ip[0] | ip[1] | ip[2] | ip[3]) & 0xFFFF) { g_dsp.last = st + 1; break; }
        }
        static int logged; if (logged < 6) { logged++;
            uint32_t c0 = R[0x2804 / 4]; int outs = 0;
            for (int n = 0; n < 16; n++) if ((R[0x2000 / 4 + n] >> 8) & 0xF) outs++;
            printf("[DSP] program of %d steps, ring buffer at 0x%06X, %u words, %d EFREG outputs on\n",
                   g_dsp.last, (c0 & 0xFFF) << 11, 8192u << ((c0 >> 13) & 3), outs); }
    }
    memset(g_dsp.efreg, 0, sizeof g_dsp.efreg);
    uint32_t c = R[0x2804 / 4];
    uint32_t rbp = c & 0xFFF, rbl = 8192u << ((c >> 13) & 3);
    uint16_t *ram16 = (uint16_t *)aram;
    int32_t acc = 0, shifted = 0;
    for (int step = 0; step < g_dsp.last; step++) {
        const uint32_t *ip = &R[0x3400 / 4 + step * 4];
        uint32_t i0 = ip[0] & 0xFFFF, i1 = ip[1] & 0xFFFF, i2 = ip[2] & 0xFFFF, i3 = ip[3] & 0xFFFF;
        uint32_t TRA = (i0 >> 9) & 0x7F, TWT = (i0 >> 8) & 1, TWA = (i0 >> 1) & 0x7F;
        uint32_t XSEL = (i1 >> 15) & 1, YSEL = (i1 >> 13) & 3, IRA = (i1 >> 7) & 0x3F, IWT = (i1 >> 6) & 1, IWA = (i1 >> 1) & 0x1F;
        uint32_t TABLE = (i2 >> 15) & 1, MWT = (i2 >> 14) & 1, MRD = (i2 >> 13) & 1, EWT = (i2 >> 12) & 1, EWA = (i2 >> 8) & 0xF;
        uint32_t ADRL = (i2 >> 7) & 1, FRCL = (i2 >> 6) & 1, SHIFT = (i2 >> 4) & 3, YRL = (i2 >> 3) & 1, NEGB = (i2 >> 2) & 1, ZERO = (i2 >> 1) & 1, BSEL = i2 & 1;
        uint32_t NOFL = (i3 >> 15) & 1, COEF = (i3 >> 9) & 0x3F, MASA = (i3 >> 2) & 0x1F, ADREB = (i3 >> 1) & 1, NXADR = i3 & 1;

        int32_t inputs;
        if (IRA <= 0x1F) inputs = g_dsp.mems[IRA];
        else if (IRA <= 0x2F) inputs = g_dsp.mixs[IRA - 0x20] << 4;
        else inputs = 0;                      /* EXTS: no CD audio */
        inputs = sx24(inputs);
        if (IWT) { g_dsp.mems[IWA] = g_dsp.memval[step & 3]; if (IRA == IWA) inputs = g_dsp.memval[step & 3]; }

        int32_t b = 0;
        if (!ZERO) { b = BSEL ? acc : sx24(g_dsp.temp[(TRA + g_dsp.dec) & 0x7F]); if (NEGB) b = -b; }
        int32_t x = XSEL ? inputs : sx24(g_dsp.temp[(TRA + g_dsp.dec) & 0x7F]);
        int32_t y;
        if (YSEL == 0) y = g_dsp.frc;
        else if (YSEL == 1) y = (int32_t)((R[0x3000 / 4 + COEF] & 0xFFFF) >> 3);
        else if (YSEL == 2) y = (g_dsp.yreg >> 11) & 0x1FFF;
        else y = (g_dsp.yreg >> 4) & 0x0FFF;
        if (YRL) g_dsp.yreg = inputs;

        if (SHIFT == 0)      { shifted = acc; if (shifted > 0x7FFFFF) shifted = 0x7FFFFF; if (shifted < -0x800000) shifted = -0x800000; }
        else if (SHIFT == 1) { shifted = acc * 2; if (shifted > 0x7FFFFF) shifted = 0x7FFFFF; if (shifted < -0x800000) shifted = -0x800000; }
        else if (SHIFT == 2) shifted = sx24(acc * 2);
        else                 shifted = sx24(acc);

        y = (int32_t)((uint32_t)y << 19) >> 19;
        acc = (int32_t)(((int64_t)x * (int64_t)y) >> 12) + b;

        if (TWT) g_dsp.temp[(TWA + g_dsp.dec) & 0x7F] = shifted;
        if (FRCL) g_dsp.frc = SHIFT == 3 ? (shifted & 0x0FFF) : ((shifted >> 11) & 0x1FFF);

        if (MRD || MWT) {
            uint32_t addr = R[0x3200 / 4 + MASA] & 0xFFFF;
            if (!TABLE) addr += g_dsp.dec;
            if (ADREB) addr += (uint32_t)g_dsp.adrs & 0x0FFF;
            if (NXADR) addr++;
            addr = TABLE ? (addr & 0xFFFF) : (addr & (rbl - 1));
            addr = (addr + (rbp << 10)) & 0xFFFFF;          /* words in 2 MB */
            if (MRD && (step & 1))
                g_dsp.memval[(step + 2) & 3] = NOFL ? (int32_t)(int16_t)ram16[addr] << 8 : dsp_unpack(ram16[addr]);
            if (MWT && (step & 1))
                ram16[addr] = NOFL ? (uint16_t)(shifted >> 8) : dsp_pack(shifted);
        }
        if (ADRL) g_dsp.adrs = SHIFT == 3 ? ((shifted >> 12) & 0xFFF) : (inputs >> 16);
        if (EWT) g_dsp.efreg[EWA] += shifted >> 8;
    }
    g_dsp.dec--;
    memset(g_dsp.mixs, 0, sizeof g_dsp.mixs);
}

void dc_aica_mix(void) {
    static uint64_t mixed_to = 0;
    static int16_t buf[2 * 4096];
    { static int off = -1; if (off < 0) off = getenv("DCRECOMP_NO_MIX") ? 1 : 0; if (off) return; }
    uint64_t now = platform_get_ticks_us();
    if (!mixed_to) { static int16_t z[2 * 2646]; platform_audio_queue(z, 2646); mixed_to = now; return; }
    /* Keep the device about 60 ms ahead; if it has fallen far behind (a
     * stall), skip rather than play the backlog late. */
    if (platform_audio_queued_ms() > 200) { mixed_to = now; return; }
    if (now - mixed_to > 250000) mixed_to = now - 20000;
    const uint8_t *ram = sh4_get_aica_ram_ptr();
    if (!ram) return;
    int frames = (int)((now - mixed_to) * 44100 / 1000000);
    if (frames <= 0) return;
    if (frames > 4096) frames = 4096;
    int mvol = (int)(g_aica_regs[0x2800 / 4] & 0xF);
    double master = mvol ? pow(10.0, -(15 - mvol) * 3.0 / 20.0) : 0.0;
    /* MN (bit 15 of the master register): mono, every pan setting ignored.
     * The Sound screen's OUTPUT MONO sets it; without this it changed nothing. */
    int mono = (g_aica_regs[0x2800 / 4] & 0x8000) != 0;

    { static int lg = -1; static unsigned n; if (lg < 0) { const char *e = getenv("DCRECOMP_MIXLOG"); lg = e ? atoi(e) : 0; }
      if (lg > 0 && ++n % (unsigned)lg == 0) {
        printf("[MIX] t=%llums mvol %d%s keyons %d:", (unsigned long long)(now / 1000), mvol, mono ? " mono" : "", g_aica_keyons);
        for (int ch = 0; ch < 64; ch++) if (g_aica_ch[ch].sounding) {
            uint32_t b = (uint32_t)ch * 0x20u;
            printf(" ch%d(f%u lp%u lsa%u lea%u %.0fHz pos%u", ch, (g_aica_regs[b] >> 7) & 3, (g_aica_regs[b] >> 9) & 1, g_aica_regs[b + 2] & 0xFFFF, g_aica_regs[b + 3] & 0xFFFF, aica_ch_rate(ch), (unsigned)aica_pos_at(ch, now));
            printf(" r28 %04X flv %04X %04X %04X %04X %04X fe %04X %04X env %04X %04X lfo %04X",
                   g_aica_regs[b + 10] & 0xFFFF, g_aica_regs[b + 11] & 0xFFFF, g_aica_regs[b + 12] & 0xFFFF,
                   g_aica_regs[b + 13] & 0xFFFF, g_aica_regs[b + 14] & 0xFFFF, g_aica_regs[b + 15] & 0xFFFF,
                   g_aica_regs[b + 16] & 0xFFFF, g_aica_regs[b + 17] & 0xFFFF,
                   g_aica_regs[b + 4] & 0xFFFF, g_aica_regs[b + 5] & 0xFFFF, g_aica_regs[b + 7] & 0xFFFF);
            printf(" sa%06X dl%u tl%u pan%02X%s)",
                   ((g_aica_regs[b] & 0x7F) << 16) | (g_aica_regs[b + 1] & 0xFFFF),
                   (g_aica_regs[b + 9] >> 8) & 0xF, (g_aica_regs[b + 10] >> 8) & 0xFF, g_aica_regs[b + 9] & 0x1F,
                   g_aica_ch[ch].rel_us ? " rel" : ""); }
        printf("\n"); } }
    static float acc[2 * 4096];
    memset(acc, 0, sizeof(float) * 2 * (size_t)frames);
    static int nodsp = -1; if (nodsp < 0) nodsp = getenv("DCRECOMP_NO_DSP") ? 1 : 0;
    static int interp = -1; if (interp < 0) interp = getenv("DCRECOMP_NO_INTERP") ? 0 : 1;
    static float fx[4096][16];          /* effect sends per frame, by ISEL */
    int use_dsp = !nodsp && g_dsp.last != 0;
    if (use_dsp) memset(fx, 0, sizeof(fx[0]) * (size_t)frames);
    for (int ch = 0; ch < 64; ch++) {
        if (!g_aica_ch[ch].sounding) continue;
        uint32_t base = (uint32_t)ch * 0x80u / 4u;
        uint32_t r24 = g_aica_regs[base + 0x24 / 4], r28 = g_aica_regs[base + 0x28 / 4];
        int disdl = (int)((r24 >> 8) & 0xF), dipan = (int)(r24 & 0x1F), tl = (int)((r28 >> 8) & 0xFF);
        uint32_t r20 = g_aica_regs[base + 0x20 / 4];
        int imxl = use_dsp ? (int)((r20 >> 4) & 0xF) : 0, isel = (int)(r20 & 0xF);
        if (!disdl && !imxl) continue;
        double tlv = pow(10.0, -(tl * 0.375) / 20.0);
        double vol = disdl ? tlv * pow(10.0, -((15 - disdl) * 3.0) / 20.0) : 0.0;
        float fxv = imxl ? (float)(tlv * pow(10.0, -((15 - imxl) * 3.0) / 20.0)) : 0.0f;
        double pan_att = pow(10.0, -((dipan & 0xF) * 3.0) / 20.0);
        if ((dipan & 0xF) == 0xF) pan_att = 0.0;
        if (mono) pan_att = 1.0;
        double vl = vol, vr = vol;
        if (dipan & 0x10) vl *= pan_att; else vr *= pan_att;
        int rr = (int)(g_aica_regs[base + 0x14 / 4] & 0x1F);
        double rel_us = rr ? 8.0e6 / pow(2.0, rr / 2.0) : 1e9;
        for (int i = 0; i < frames; i++) {
            uint64_t t = mixed_to + (uint64_t)i * 1000000 / 44100;
            double env = 1.0;
            if (g_aica_ch[ch].rel_us && t > g_aica_ch[ch].rel_us) {
                env = 1.0 - (double)(t - g_aica_ch[ch].rel_us) / rel_us;
                if (env <= 0) { g_aica_ch[ch].sounding = false; break; }
            }
            double frac; int64_t nx;
            int64_t pos = aica_pos_at2(ch, t, &frac, &nx);
            if (pos < 0) { g_aica_ch[ch].sounding = false; break; }
            /* Linear interpolation between samples, as the chip does: holding
             * each sample of a 16-22 kHz channel left a gritty image band. */
            int32_t s0 = aica_sample_cached(ch, pos, ram);
            int32_t s1 = interp && nx != pos ? aica_sample_cached(ch, nx, ram) : s0;
            float s = (float)((s0 + (s1 - s0) * frac) * env);
            acc[2 * i] += s * (float)vl;
            acc[2 * i + 1] += s * (float)vr;
            if (fxv != 0.0f) fx[i][isel] += s * fxv;
        }
    }
    if (use_dsp) {
        uint8_t *aram = sh4_get_aica_ram_ptr();
        float efl[16], efr[16];
        for (int n = 0; n < 16; n++) {
            uint32_t e = g_aica_regs[0x2000 / 4 + n];
            int sdl = (int)((e >> 8) & 0xF), pan = (int)(e & 0x1F);
            double v = sdl ? pow(10.0, -((15 - sdl) * 3.0) / 20.0) : 0.0;
            double pa = (pan & 0xF) == 0xF ? 0.0 : pow(10.0, -((pan & 0xF) * 3.0) / 20.0);
            if (mono) pa = 1.0;
            efl[n] = (float)(pan & 0x10 ? v * pa : v);
            efr[n] = (float)(pan & 0x10 ? v : v * pa);
        }
        for (int i = 0; i < frames; i++) {
            for (int k = 0; k < 16; k++) {
                float m = fx[i][k] * 16.0f;                  /* 16-bit -> 20-bit MIXS */
                g_dsp.mixs[k] = (int32_t)(m > 524287.f ? 524287.f : m < -524288.f ? -524288.f : m);
            }
            dsp_sample(aram);
            for (int n = 0; n < 16; n++) if (g_dsp.efreg[n]) {
                float e = (float)(int16_t)(g_dsp.efreg[n] > 32767 ? 32767 : g_dsp.efreg[n] < -32768 ? -32768 : g_dsp.efreg[n]);
                acc[2 * i] += e * efl[n];
                acc[2 * i + 1] += e * efr[n];
            }
        }
    }
    for (int i = 0; i < 2 * frames; i++) {
        float v = acc[i] * (float)master;
        buf[i] = (int16_t)(v > 32767.f ? 32767 : v < -32768.f ? -32768 : v);
    }
    platform_audio_queue(buf, frames);
    /* DCRECOMP_PCMDUMP=path: the mix as raw 44.1 kHz stereo s16, for checking */
    { static FILE *pf; static int tried;
      if (!tried) { tried = 1; const char *p = getenv("DCRECOMP_PCMDUMP"); if (p) pf = fopen(p, "wb"); }
      if (pf) { fwrite(buf, 4, (size_t)frames, pf); fflush(pf); } }
    mixed_to += (uint64_t)frames * 1000000 / 44100;
}

static int g_no_early_mix = -1;

uint32_t dc_aica_reg_read(uint32_t off) {
    if (g_no_early_mix < 0) g_no_early_mix = getenv("DCRECOMP_NO_EARLY_MIX") ? 1 : 0;   /* A/B only */
    off &= AICA_REG_SIZE - 1;
    if (off == AICA_INTREQ)
        return aica_int_level();
    if (off == AICA_MON_CA || off == AICA_MON_LP) {
        /* Whoever reads the play position is about to refill the sample
         * just behind it (the music streams are rings the game tops up).
         * Mix up to now first: mixing only once per frame let the refill
         * overwrite samples not yet mixed, a click every frame - the static
         * over the music. */
        { static int busy; if (!busy && !g_no_early_mix) { busy = 1; dc_aica_mix(); busy = 0; } }
        int ch = (int)((g_aica_regs[AICA_MSLC / 4] >> 8) & 0x3F);
        uint32_t wraps, pos = aica_ch_pos(ch, &wraps);
        { static int lg = -1; static unsigned n; if (lg < 0) lg = getenv("DCRECOMP_CALOG") ? 1 : 0;
          if (lg && (++n % 200) == 0)
              printf("[CA] t=%llu %s ch%d pos=%u wraps=%u playing=%d arm=%d\n", (unsigned long long)platform_get_ticks_ms(),
                     off == AICA_MON_CA ? "CA" : "LP", ch, pos, wraps, g_aica_ch[ch].playing, g_in_arm7); }
        if (off == AICA_MON_CA)
            return pos & 0xFFFF;
        uint32_t v = g_aica_regs[off / 4] & 0x7FFF;
        if (wraps > g_aica_ch[ch].loops_seen) {   /* LP clears on read */
            g_aica_ch[ch].loops_seen = wraps;
            v |= 0x8000;
        }
        /* Envelope: attack done while playing, fully released when not. */
        v = (v & ~0x7FFFu) | (g_aica_ch[ch].playing ? 0 : 0x1FFF) | (g_aica_ch[ch].playing ? 0 : (3u << 13));
        return v;
    }
    return g_aica_regs[off / 4];
}

/* Set while the sound processor is the one running, so the trace below can say
 * which side of the mailbox a write came from. */
static int g_in_arm7_unused_;

void dc_aica_reg_write(uint32_t off, uint32_t val) {
    off &= AICA_REG_SIZE - 1;
    if (off >= 0x3400 && off < 0x3C00) g_dsp.last = -1;   /* program changed */
    { static int n, m; if (getenv("DCRECOMP_DSPLOG")) {
        if (off >= 0x3000 && off < 0x4600 && val && n < 60) { n++; printf("[DSPW] %04X = %08X\n", off, val); }
        if (((off < 0x2000 && (off & 0x7F) == 0x20 && (val & 0xF0)) || (off >= 0x2000 && off < 0x2048 && (val & 0xF00)) || off == 0x2804) && m < 60) { m++; printf("[DSPW] send/out %04X = %08X\n", off, val); } } }

    /* Channel registers are 64 blocks of 0x80 below 0x2000. Bit 15 of a
     * block's first word is KEY_ON_EX: writing it with bit 14 set starts the
     * channel playing. If nothing here ever fires, there is nothing to mix. */
    if (off < 0x2000 && (off & 0x7F) == 0 && (val & 0x8000)) {
        if (val & 0x4000 && ++g_aica_keyons == 1)
            printf("[AICA] first channel started - the driver is playing something\n");
        static int keyons;
        static int on = -1;      /* DCRECOMP_AICATRACE=n: the first n key-ons (default 24) */
        if (on < 0) { const char *e = getenv("DCRECOMP_AICATRACE"); on = e ? (atoi(e) > 1 ? atoi(e) : 24) : 0; }
        if (on && keyons < on && (val & 0x4000)) {
            uint32_t ch = off >> 7;
            uint32_t sa = ((val & 0x7F) << 16) | (g_aica_regs[(off + 4) / 4] & 0xFFFF);
            printf("[AICA] vblank %u ch%02u KEY%s  fmt=%u loop=%u start=%06X "
                   "lsa=%04X lea=%04X tB=%u TB=%04X\n", (unsigned)g_trace_vblank,
                   ch, (val & 0x4000) ? "ON " : "OFF",
                   (val >> 7) & 3, (val >> 9) & 1, sa,
                   g_aica_regs[(off + 8) / 4] & 0xFFFF,
                   g_aica_regs[(off + 12) / 4] & 0xFFFF, g_timer_fires[1], *aica_reg(AICA_TIMER_B));
            keyons++;
        }
    }

    if (off >= 0x2800 && off <= 0x2D10) {
        static int traced;
        static int on = -1;
        if (on < 0) on = getenv("DCRECOMP_AICATRACE") ? 1 : 0;
        if (on && traced < 60) {
            printf("[AICA] %s writes %04X = %08X\n",
                   g_in_arm7 ? "driver" : "SH-4 ", off, val);
            traced++;
        }
    }
    uint32_t prev = g_aica_regs[off / 4];
    /* KEY_ON_EX is a strobe, not stored state. */
    g_aica_regs[off / 4] = (off < 0x2000 && (off & 0x7F) == 0) ? (val & ~0x8000u) : val;
    if (off < 0x2000 && (off & 0x7F) == 0 && (val & 0x8000))
        aica_key_on_ex();

    if (off == AICA_ARM_RESET_OFF && (prev & 1) && !(val & 1)) {
        /* Released. The driver the game uploaded into sound RAM starts running
         * for real, on the processor it was built for. */
        if (!g_arm7_wired) {
            arm7_init(&g_arm7, sh4_get_aica_ram_ptr(), 2 * 1024 * 1024);
            g_arm7_wired = true;
        }
        arm7_set_reset(&g_arm7, false);
        printf("[AICA] sound processor released - running its driver\n");
        sh4_aica_arm_released();
    } else if (off == AICA_ARM_RESET_OFF && (val & 1)) {
        arm7_set_reset(&g_arm7, true);
    } else if (off == AICA_SCIRE) {
        static int acks;
        if (getenv("DCRECOMP_ARM7") && acks < 8) {
            printf("[ARM7] driver acknowledges SCIPD bits %04X (pending %04X)%s\n",
                   val, *aica_reg(AICA_SCIPD),
                   ++acks == 8 ? " - servicing normally, quietening" : "");
        }
        *aica_reg(AICA_SCIPD) &= ~val;      /* SCIPD clears through SCIRE */
        aica_refresh_fiq();
    } else if (off == AICA_INTCLEAR) {
        aica_refresh_fiq();
    } else if (off == AICA_MCIRE) {
        *aica_reg(AICA_MCIPD) &= ~val;
    } else if (off == AICA_SCIPD || off == AICA_SCIEB) {
        if (off == AICA_SCIEB && getenv("DCRECOMP_ARM7"))
            printf("[ARM7] driver enables SCIEB=%04X  timers A=%04X B=%04X C=%04X\n",
                   val, *aica_reg(AICA_TIMER_A), *aica_reg(AICA_TIMER_B),
                   *aica_reg(AICA_TIMER_C));
        aica_refresh_fiq();
    } else if (off == AICA_MCIPD && (val & *aica_reg(AICA_MCIEB))) {
        /* The driver answering the SH-4. This is an *external* interrupt -
         * SB_ISTEXT bit 1, summarised into SB_ISTNRM bit 30 - the same shape
         * as the GD-ROM's completion signal above.
         *
         * It was wired to SB_ISTNRM bit 15 before, which is the G2 channel-0
         * DMA-end bit and belongs to the transfer, not the chip. Nothing the
         * game does clears bit 15 on its behalf, so raising it there stalled
         * the SH-4 in its handler and had to be kept behind a switch. On the
         * external line the game's own dispatcher acknowledges it. */
        dc_hw_signal_aica(sh4_get_hardware());
    }
}

uint32_t dc_hw_get_istnrm(DCHardware *hw) {
    return hw ? hw->sb_istnrm : 0;
}

uint32_t dc_hw_get_istext(DCHardware *hw) {
    return hw ? hw->sb_istext : 0;
}

void dc_hw_raise_istnrm(int bit) {
    DCHardware *hw = sh4_get_hardware();
    if (hw)
        hw->sb_istnrm |= (1u << bit);
}

/* DCRECOMP_INPUT="vblank:buttons:length,..." presses controller-1 buttons
 * at a given VBlank for a number of VBlanks, so a run can get past a title
 * screen without a person at the keyboard. Buttons are letters: s=Start,
 * a, b, x, y, u/d/l/r = d-pad. Example: "1500:s:8,1800:a:8". */
static void dc_input_script(DCHardware *hw) {
    static int parsed = 0, n = 0;
    /* Letters: s a b x y = buttons, u d l r = d-pad, L R = triggers,
     * ^ v < > = analog stick at full deflection. */
    static struct { unsigned at, len; uint16_t bits; uint8_t an; } ev[256];
    if (!parsed) {
        parsed = 1;
        const char *e = getenv("DCRECOMP_INPUT");
        while (e && *e && n < 64) {
            unsigned at = (unsigned)strtoul(e, (char **)&e, 10);
            if (*e != ':') break;
            e++;
            uint16_t bits = 0; uint8_t an = 0;
            for (; *e && *e != ':'; e++)
                switch (*e) {
                case 'L': an |= 1; break;
                case 'R': an |= 2; break;
                case '^': an |= 4; break;
                case 'v': an |= 8; break;
                case '<': an |= 16; break;
                case '>': an |= 32; break;
                case 's': bits |= CONT_START; break;
                case 'a': bits |= CONT_A; break;
                case 'b': bits |= CONT_B; break;
                case 'x': bits |= CONT_X; break;
                case 'y': bits |= CONT_Y; break;
                case 'u': bits |= CONT_DPAD_UP; break;
                case 'd': bits |= CONT_DPAD_DOWN; break;
                case 'l': bits |= CONT_DPAD_LEFT; break;
                case 'r': bits |= CONT_DPAD_RIGHT; break;
                }
            unsigned len = 6;
            if (*e == ':') { e++; len = (unsigned)strtoul(e, (char **)&e, 10); }
            ev[n].at = at; ev[n].len = len; ev[n].bits = bits; ev[n].an = an; n++;
            if (*e == ',') e++;
        }
    }
    /* DCRECOMP_INPUT_FILE=path: a debugging aid. Every 15 VBlanks, if the
     * file exists, its letters (same as above) are pressed for 20 VBlanks (or the number in the file)
     * and the file is deleted, so a script can step through menus while
     * looking at screenshots. */
    g_trace_vblank = (uint32_t)hw->vblank_count;
    { static const char *pf = (const char *)1;
      if (pf == (const char *)1) pf = getenv("DCRECOMP_INPUT_FILE");
      if (pf && hw->vblank_count % 15 == 0) {
          /* drop finished presses so a long session never fills the list */
          int k2 = 0;
          for (int i = 0; i < n; i++)
              if (hw->vblank_count < ev[i].at + ev[i].len) ev[k2++] = ev[i];
          n = k2;
      }
      if (pf && hw->vblank_count % 15 == 0 && n < 256) {
          FILE *fp = fopen(pf, "rb");
          if (fp) {
              char buf[32] = {0};
              size_t got = fread(buf, 1, sizeof buf - 1, fp);
              fclose(fp);
              remove(pf);
              uint16_t bits = 0; uint8_t an = 0;
              for (size_t k = 0; k < got; k++)
                  switch (buf[k]) {
                  case 's': bits |= CONT_START; break;  case 'a': bits |= CONT_A; break;
                  case 'e': bits |= CONT_A | (pvr2_start_prompt_shown() ? CONT_START : 0); break;  /* the keyboard's Enter */
                  case 'b': bits |= CONT_B; break;      case 'x': bits |= CONT_X; break;
                  case 'y': bits |= CONT_Y; break;      case 'u': bits |= CONT_DPAD_UP; break;
                  case 'd': bits |= CONT_DPAD_DOWN; break; case 'l': bits |= CONT_DPAD_LEFT; break;
                  case 'r': bits |= CONT_DPAD_RIGHT; break; case 'L': an |= 1; break; case 'R': an |= 2; break;
                  case '^': an |= 4; break; case 'v': an |= 8; break;
                  case '<': an |= 16; break; case '>': an |= 32; break;
                  case 'h': an |= 64; break; case 'g': an |= 128; break;   /* R / L trigger half way */
                  }
              unsigned plen2 = 20; for (size_t k = 0; k < got; k++) if (buf[k] >= '0' && buf[k] <= '9') { plen2 = (unsigned)atoi(buf + k); break; }
              ev[n].at = hw->vblank_count + 1; ev[n].len = plen2; ev[n].bits = bits; ev[n].an = an; n++;
              printf("[INPUT] file at vblank %u: %s\n", (unsigned)hw->vblank_count, buf);
          }
      } }
    uint16_t held = 0; uint8_t an = 0;
    for (int i = 0; i < n; i++)
        if (hw->vblank_count >= ev[i].at && hw->vblank_count < ev[i].at + ev[i].len) {
            held |= ev[i].bits; an |= ev[i].an;
        }
    /* DCRECOMP_VIRTUAL_PAD=1: press through an SDL virtual gamepad instead,
     * so a test goes through the same SDL gamepad code a real pad does. */
    if (platform_virtual_pad(held, (an & 1) ? 255 : (an & 128) ? 128 : 0,
                             (an & 2) ? 255 : (an & 64) ? 128 : 0,
                             (an & 16) ? -127 : (an & 32) ? 127 : 0,
                             (an & 4) ? -127 : (an & 8) ? 127 : 0))
        return;
    static uint8_t last_an = 0;
    if (an != last_an) {
        MapleController *c = &hw->controllers[0];
        c->ltrig = (an & 1) ? 255 : (an & 128) ? 128 : 0;
        c->rtrig = (an & 2) ? 255 : (an & 64) ? 128 : 0;
        c->joyy = (an & 4) ? -127 : (an & 8) ? 127 : 0;
        c->joyx = (an & 16) ? -127 : (an & 32) ? 127 : 0;
        printf("[INPUT] vblank %u: analog %02X\n", (unsigned)hw->vblank_count, an);
        last_an = an;
    }
    static uint16_t last = 0;
    if (held != last) {
        hw->controllers[0].buttons = (uint16_t)((hw->controllers[0].buttons | last) & ~held);
        printf("[INPUT] vblank %u: buttons held %04X\n", hw->vblank_count, held);
        last = held;
    }
}

/* DCRECOMP_WATCHDOG=1 (Windows): if VBlanks stop for 3 seconds, sample the
 * game thread's instruction pointer a few times and print the native
 * functions it is in (needs the .pdb next to the exe). A hang in translated
 * code usually sits in a loop that touches no guest memory, where nothing
 * else in the runtime gets a chance to report. */
#ifdef _WIN32
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
static volatile unsigned g_wd_vblanks;
static HANDLE g_wd_thread;
#include <tlhelp32.h>
/* Debug: with DCRECOMP_WATCHDOG and DCRECOMP_HWBP=guest address, a hardware
 * write breakpoint on that RAM word in every thread; each hit prints the
 * native call chain. Catches writes that bypass the CPU's store paths. */
static LONG CALLBACK hwbp_handler(EXCEPTION_POINTERS *ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP || !(ep->ContextRecord->Dr6 & 1))
        return EXCEPTION_CONTINUE_SEARCH;
    static int n = 0;
    if (n++ < 40) {
        HANDLE proc = GetCurrentProcess();
        printf("[HWBP] write hit #%d in thread %lu, word now %08X:\n", n, GetCurrentThreadId(), *(volatile uint32_t *)(uintptr_t)ep->ContextRecord->Dr0);
        void *frames[12]; USHORT nf = CaptureStackBackTrace(0, 12, frames, NULL);
        char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
        for (USHORT k = 0; k < nf; k++) {
            memset(buf, 0, sizeof buf); si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255; DWORD64 d = 0;
            if (SymFromAddr(proc, (DWORD64)(uintptr_t)frames[k], &d, si)) printf("[HWBP]   %s+0x%llX\n", si->Name, (unsigned long long)d);
        }
        SH4CPU *c = sh4_get_cpu(); if (c) printf("[HWBP]   guest pc %08X pr %08X\n", c->pc, c->pr);
        fflush(stdout);
    }
    ep->ContextRecord->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}
static void hwbp_arm(uintptr_t where) {
    AddVectoredExceptionHandler(1, hwbp_handler);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    THREADENTRY32 te; te.dwSize = sizeof te; int armed = 0;
    if (snap != INVALID_HANDLE_VALUE && Thread32First(snap, &te)) do {
        if (te.th32OwnerProcessID != GetCurrentProcessId() || te.th32ThreadID == GetCurrentThreadId()) continue;
        HANDLE t = OpenThread(THREAD_GET_CONTEXT | THREAD_SET_CONTEXT | THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
        if (!t) continue;
        SuspendThread(t);
        CONTEXT ctx; memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(t, &ctx)) {
            ctx.Dr0 = where; ctx.Dr7 = (ctx.Dr7 & ~0xF0003ull) | 1 | (1ull << 16) | (3ull << 18);
            if (SetThreadContext(t, &ctx)) armed++;
        }
        ResumeThread(t); CloseHandle(t);
    } while (Thread32Next(snap, &te));
    if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
    printf("[HWBP] write breakpoint at %p in %d threads\n", (void *)where, armed);
}

static DWORD WINAPI dc_watchdog(LPVOID arg) {
    (void)arg;
    HANDLE proc = GetCurrentProcess();
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(proc, NULL, TRUE);
    { const char *e = getenv("DCRECOMP_HWBP"); uint8_t *ram = sh4_get_ram_ptr();
      if (e && ram) { Sleep(2000); hwbp_arm((uintptr_t)(ram + ((uint32_t)strtoul(e, NULL, 0) & 0xFFFFFF))); } }
    unsigned last = g_wd_vblanks; int still = 0, reported = 0;
    for (;;) {
        Sleep(500);
        if (g_wd_vblanks != last) { last = g_wd_vblanks; still = 0; reported = 0; continue; }
        if (++still < 6 || reported) continue;
        reported = 1;
        printf("[WATCHDOG] no VBlank for 3 s (at %u); game thread is in:\n", last);
        for (int k = 0; k < 8; k++) {
            CONTEXT ctx; memset(&ctx, 0, sizeof ctx); ctx.ContextFlags = CONTEXT_CONTROL;
            if (SuspendThread(g_wd_thread) == (DWORD)-1) break;
            BOOL ok = GetThreadContext(g_wd_thread, &ctx);
            ResumeThread(g_wd_thread);
            if (!ok) break;
            char buf[sizeof(SYMBOL_INFO) + 256]; SYMBOL_INFO *si = (SYMBOL_INFO *)buf;
            memset(buf, 0, sizeof buf); si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
            DWORD64 disp = 0;
            if (SymFromAddr(proc, ctx.Rip, &disp, si))
                printf("[WATCHDOG]   %s+0x%llX\n", si->Name, (unsigned long long)disp);
            else
                printf("[WATCHDOG]   rip %llX\n", (unsigned long long)ctx.Rip);
            Sleep(37);
        }
        /* and the guest state: registers, plus main RAM in watchdog_ram.bin */
        { SH4CPU *c = sh4_get_cpu(); const uint8_t *ram = sh4_get_ram_ptr();
          if (c) { const char *ge = getenv("DCRECOMP_GUARD"); if (ge) { uint32_t go = (uint32_t)strtoul(ge, NULL, 0) & 0xFFFFFF; printf("[WATCHDOG] guard word: cpu->ram %08X, ram ptr %08X, read32 %08X (ram %p/%p)\n", *(uint32_t *)(c->ram + go), *(const uint32_t *)(ram + go), sh4_read32(c, 0x0C000000 | go), (void *)c->ram, (const void *)ram); }
            printf("[WATCHDOG] guest r0-r15:"); for (int k = 0; k < 16; k++) printf(" %08X", c->r[k]); printf(" pr %08X\n", c->pr); }
          if (ram) { FILE *f = fopen("watchdog_ram.bin", "wb"); if (f) { fwrite(ram, 1, 16 * 1024 * 1024, f); fclose(f); printf("[WATCHDOG] RAM written to watchdog_ram.bin\n"); } } }
        fflush(stdout);
    }
    return 0;
}
static void dc_watchdog_tick(void) {
    static int state = -1;
    if (state < 0) {
        state = getenv("DCRECOMP_WATCHDOG") ? 1 : 0;
        if (state) {
            DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(),
                            &g_wd_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
            CreateThread(NULL, 0, dc_watchdog, NULL, 0, NULL);
        }
    }
    g_wd_vblanks++;
}
#else
static void dc_watchdog_tick(void) {}
#endif

void dc_pvr_wait_vblank(DCHardware *hw) {
    hw->vblank_count++;
    g_ft_vb_us = platform_get_ticks_us();
    dc_watchdog_tick();
    sh4_guard_check("vblank");
    /* Debug: with DCRECOMP_WATCHDOG set, a file named ramdump.flag makes the
     * next half-second VBlank write main RAM to ramdump.bin (and delete it). */
    if ((hw->vblank_count % 30) == 0 && getenv("DCRECOMP_WATCHDOG")) {
        FILE *ff = fopen("ramdump.flag", "rb");
        if (ff) { fclose(ff); remove("ramdump.flag");
            FILE *f = fopen("ramdump.bin", "wb");
            if (f) { fwrite(sh4_get_ram_ptr(), 1, 16 * 1024 * 1024, f); fclose(f); }
            printf("[DEBUG] RAM written to ramdump.bin at vblank %u\n", (unsigned)hw->vblank_count); }
    }
    dc_input_script(hw);
    dc_aica_mix();
    { static int on = -1; if (on < 0) on = getenv("DCRECOMP_ADXLOG") ? 1 : 0;
      if (on && hw->vblank_count % 15 == 0) { const uint8_t *r = sh4_get_ram_ptr(); uint32_t h = 0x271BA0;
        extern uint32_t g_dbg_snd_last_w; extern unsigned long g_dbg_snd_ring_w; (void)h; (void)r; uint32_t wr;
        { const uint8_t *q = r + 0x126A58; { uint32_t so = *(const uint32_t *)(q + 20); if (so) { const uint8_t *s = r + (so & 0xFFFFFF); uint32_t vt = *(const uint32_t *)s; printf("[ADXSJ] t=%llu obj %08X:", (unsigned long long)platform_get_ticks_ms(), so); for (int k = 1; k < 12; k++) printf(" %X", *(const uint32_t *)(s + k * 4)); printf("\n"); } } printf("[ADX] t=%llu st=%u lim=%u err=%d pos=%u same=%d low=%d mode=%u ch13pos=%u\n", (unsigned long long)platform_get_ticks_ms(), q[1], *(const uint32_t *)(q + 56), *(const int16_t *)(q + 96), *(const uint32_t *)(q + 100), *(const int16_t *)(q + 104), *(const int16_t *)(q + 106), q[109], aica_ch_pos(13, &wr)); } (void)g_dbg_snd_last_w; g_dbg_snd_ring_w = 0; } }
    /* DCRECOMP_VBLOG=N: every N vblanks, how many renders and TA packets. */
    { static int every = -1; if (every < 0) { const char *e = getenv("DCRECOMP_VBLOG"); every = e ? atoi(e) : 0; }
      if (every > 0 && hw->vblank_count % (unsigned)every == 0) {
          int pkts, verts, polys; pvr2_ta_get_stats(&pkts, &verts, &polys);
          const uint8_t *vr = sh4_get_vram_ptr(); uint32_t fh = 2166136261u;
          uint32_t fa = hw->pvr_fb_addr1 & 0x7FFFFF;
          if (vr) for (uint32_t i = 0; i < 640u * 480u * 2u && fa + i < 0x800000u; i += 64) fh = (fh ^ vr[fa + i]) * 16777619u;
          printf("[VB] vblank %u: renders %d, TA now %d pkts %d polys, istnrm %08X fb1 %06X ctrl %X hash %08X\n",
                 (unsigned)hw->vblank_count, hw->frame_count, pkts, polys, hw->sb_istnrm,
                 hw->pvr_fb_addr1, hw->hw_regs[hw_reg_idx(PVR_FB_R_CTRL)], fh);
          printf("[VB]   cpu writes: vram32 %lu vram64 %lu sound-ram %lu, keyons %u\n", g_dbg_vram32w, g_dbg_vram64w, g_dbg_sndw, g_aica_keyons); g_dbg_vram32w = g_dbg_vram64w = g_dbg_sndw = 0;
          { const uint8_t *sr = sh4_get_aica_ram_ptr(); if (sr) { printf("[VB]   arm pc %08X cpsr %08X  queue:", g_arm7.r[15], g_arm7.cpsr);
              for (int q = 0x400; q < 0x500; q += 4) printf("%s%08X", (q & 0x3F) ? " " : "\n      ", *(const uint32_t *)(sr + q)); printf("\n"); } }
          fflush(stdout);
          /* DCRECOMP_FBDUMP=path: also write the scanout buffer (RGB565) */
          const char *fd = getenv("DCRECOMP_FBDUMP");
          if (fd && vr) { char p[600]; snprintf(p, sizeof p, "%s.%05u.ppm", fd, (unsigned)hw->vblank_count);
              FILE *o = fopen(p, "wb");
              if (o) { fprintf(o, "P6\n640 480\n255\n");
                  for (uint32_t i = 0; i < 640u * 480u; i++) { uint32_t a = fa + i * 2; uint16_t px = a + 1 < 0x800000u ? (uint16_t)(vr[a] | vr[a + 1] << 8) : 0;
                      unsigned char rgb[3] = { (unsigned char)((px >> 11) << 3), (unsigned char)(((px >> 5) & 63) << 2), (unsigned char)((px & 31) << 3) };
                      fwrite(rgb, 1, 3, o); }
                  fclose(o); } }
      } }

    /* Scan out whatever is in the framebuffer. A game fills VRAM either through
     * the tile accelerator or by writing it directly, and until it reaches its
     * render loop only the latter has happened - so presenting here is what
     * makes early frames visible at all. */
    static int nopresent = -1;
    if (nopresent < 0) nopresent = getenv("DCRECOMP_NO_PRESENT") ? 1 : 0;
    if (!nopresent && !pvr2_ta_has_drawn() &&
        pvr2_present_framebuffer(hw->pvr_fb_addr1,
                                 hw->hw_regs[hw_reg_idx(PVR_FB_R_CTRL)],
                                 DC_SCREEN_W, DC_SCREEN_H) > 0)
        platform_swap_buffers();
    platform_poll_events(hw);
    /* Set VBLANK interrupt */
    hw->sb_istnrm |= (1 << 3); /* VBlank-IN */
    /* VBlank-OUT and the H-blank line interrupt come once a frame too. They
     * were never raised; a game that enables them and counts them waited
     * forever. Raised with VBlank-IN for now - the order within a frame is
     * right, the spacing is not. DCRECOMP_NO_VBOUT turns this off. */
    { static int off = -1; if (off < 0) off = getenv("DCRECOMP_NO_VBOUT") ? 1 : 0;
      if (!off) hw->sb_istnrm |= (1 << 4) | (1 << 5); }
}

/* ========== Maple (Controllers) ========== */

void dc_maple_init(DCHardware *hw) {
    printf("[MAPLE] Controller bus initialized\n");
    hw->controller_connected[0] = true;
}

void dc_maple_poll(DCHardware *hw) {
    /* TODO: Read from SDL2 game controller */
    /* For now, controllers maintain their current state */
    (void)hw;
}

/* ---- VMU (memory card) in the first controller's slot 1 ----------------
 * 256 blocks of 512 bytes, kept in the file DCRECOMP_VMU names (no
 * variable, no card) and formatted on first use the way a
 * new card comes: root block 255, FAT 254, 13 directory blocks 253-241,
 * 200 user blocks. */
#define VMU_BLOCKS 256
static uint8_t g_vmu[VMU_BLOCKS * 512];
static int g_vmu_state = -1;
static char g_vmu_path[512];

static void vmu_put16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static void vmu_format(void) {
    memset(g_vmu, 0, sizeof g_vmu);
    uint8_t *root = g_vmu + 255 * 512;
    memset(root, 0x55, 16);
    static const uint8_t ts[8] = { 0x20, 0x26, 0x01, 0x01, 0x00, 0x00, 0x00, 0x03 };
    memcpy(root + 0x30, ts, 8);          /* BCD format date */
    vmu_put16(root + 0x46, 254);         /* FAT block */
    vmu_put16(root + 0x48, 1);
    vmu_put16(root + 0x4A, 253);         /* directory */
    vmu_put16(root + 0x4C, 13);
    vmu_put16(root + 0x4E, 0);           /* icon */
    vmu_put16(root + 0x50, 200);         /* user blocks */
    vmu_put16(root + 0x52, 31);
    vmu_put16(root + 0x56, 128);
    uint8_t *fat = g_vmu + 254 * 512;
    for (int b = 0; b < VMU_BLOCKS; b++) vmu_put16(fat + b * 2, 0xFFFC);   /* free */
    vmu_put16(fat + 255 * 2, 0xFFFA);
    vmu_put16(fat + 254 * 2, 0xFFFA);
    for (int b = 253; b > 241; b--) vmu_put16(fat + b * 2, (unsigned)(b - 1));
    vmu_put16(fat + 241 * 2, 0xFFFA);
}

static int vmu_present(void) {
    if (g_vmu_state >= 0) return g_vmu_state;
    /* Only with DCRECOMP_VMU=path: a game that finds a card goes on to use
     * its save library, and that has to be running for it to finish. */
    const char *p = getenv("DCRECOMP_VMU");
    if (!p || !*p) return g_vmu_state = 0;
    snprintf(g_vmu_path, sizeof g_vmu_path, "%s", p);
    FILE *f = fopen(g_vmu_path, "rb");
    size_t got = 0;
    if (f) { got = fread(g_vmu, 1, sizeof g_vmu, f); fclose(f); }
    if (got != sizeof g_vmu) {
        vmu_format();
        printf("[VMU] %s: new formatted card\n", g_vmu_path);
    } else {
        printf("[VMU] %s: loaded\n", g_vmu_path);
    }
    return g_vmu_state = 1;
}

static void vmu_save(void) {
    FILE *f = fopen(g_vmu_path, "wb");
    if (!f) { printf("[VMU] can't write %s\n", g_vmu_path); return; }
    fwrite(g_vmu, 1, sizeof g_vmu, f);
    fclose(f);
}

static uint32_t vmu_bswap(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}

/* One maple frame for the VMU. Returns the reply's code and fills its data
 * words (after the header) and their count. Function codes and data words
 * are laid out as the memory card puts them on the bus. */
#define VMU_FN_STORAGE 0x02000000u
#define VMU_FN_LCD     0x04000000u
#define VMU_FN_CLOCK   0x08000000u
static uint32_t vmu_command(uint32_t command, const uint32_t *req, uint32_t req_words,
                            uint32_t *out, uint32_t *out_words) {
    static int vlog = 0;
    *out_words = 0;
    if (vlog < 200 && getenv("DCRECOMP_VMULOG")) {
        vlog++;
        printf("[VMU] cmd %02X fn %08X loc %08X words %u\n", command,
               req_words > 0 ? req[0] : 0, req_words > 1 ? req[1] : 0, req_words);
    }
    switch (command) {
    case 0x01: {   /* device info */
        out[0] = VMU_FN_STORAGE | VMU_FN_LCD | VMU_FN_CLOCK;
        out[1] = 0x403F7E7E;   /* clock */
        out[2] = 0x00100500;   /* LCD: 48x32 mono */
        out[3] = 0x00410F00;   /* storage: 512-byte blocks, 4 write phases */
        uint8_t *b = (uint8_t *)&out[4];
        memset(b, 0x20, 2 + 30 + 60);
        b[0] = 0xFF; b[1] = 0;
        memcpy(b + 2, "Visual Memory", 13);
        memcpy(b + 32, "Produced By or Under License From SEGA ENTERPRISES,LTD.", 55);
        b[92] = 0x7C; b[93] = 0x00;   /* standby 12.4 mA */
        b[94] = 0x82; b[95] = 0x00;   /* max 13 mA */
        *out_words = 0x1C;
        return 0x05;
    }
    case 0x03: case 0x04: case 0x05:   /* reset, kill, all status */
        return 0x07;
    case 0x09:     /* condition: the clock function reports its buttons */
        if (req_words > 0 && req[0] == VMU_FN_CLOCK) {
            out[0] = VMU_FN_CLOCK; out[1] = 0xFF; *out_words = 2;
            return 0x08;
        }
        return 0xFE;   /* function not supported */
    case 0x0A: {   /* media info */
        if (req_words > 0 && req[0] != VMU_FN_STORAGE) return 0xFE;
        uint8_t *b = (uint8_t *)&out[1];
        out[0] = VMU_FN_STORAGE;
        memset(b, 0, 24);
        vmu_put16(b + 0, 255);   /* last block */
        vmu_put16(b + 2, 0);     /* partition */
        vmu_put16(b + 4, 255);   /* system (root) block */
        vmu_put16(b + 6, 254);   /* FAT */
        vmu_put16(b + 8, 1);
        vmu_put16(b + 10, 253);  /* directory */
        vmu_put16(b + 12, 13);
        b[14] = 0; b[15] = 0;    /* icon, reserved */
        vmu_put16(b + 16, 200);  /* save area: blocks 0-199 */
        vmu_put16(b + 18, 31);
        *out_words = 7;
        return 0x08;
    }
    case 0x0B: {   /* block read */
        if (req_words < 2 || req[0] != VMU_FN_STORAGE) return 0xFE;
        uint32_t blk = vmu_bswap(req[1]) & 0xFFFF;
        if (blk >= VMU_BLOCKS) return 0xFC;
        out[0] = VMU_FN_STORAGE;
        out[1] = req[1];
        memcpy(&out[2], g_vmu + blk * 512, 512);
        *out_words = 2 + 128;
        return 0x08;
    }
    case 0x0C: {   /* block write: storage writes a quarter block per phase */
        if (req_words > 0 && req[0] == VMU_FN_LCD) return 0x07;   /* LCD picture */
        if (req_words < 2 || req[0] != VMU_FN_STORAGE) return 0xFE;
        uint32_t sw = vmu_bswap(req[1]);
        uint32_t blk = sw & 0xFFFF, phase = (sw >> 16) & 0xFF;
        uint32_t bytes = (req_words - 2) * 4;
        uint32_t at = blk * 512 + phase * 128;
        if (blk >= VMU_BLOCKS || at + bytes > sizeof g_vmu) return 0xFC;
        memcpy(g_vmu + at, &req[2], bytes);
        vmu_save();
        return 0x07;
    }
    case 0x0D:     /* get last error / write complete */
        return 0x07;
    case 0x0E:     /* block erase? reply ok */
        return 0x07;
    default:
        return 0xFD;   /* unknown command */
    }
}

/* Process Maple DMA command table */void dc_maple_dma(DCHardware *hw, uint32_t mdstar) {
    uint8_t *ram = sh4_get_ram_ptr();
    if (!ram) return;

    uint32_t addr = mdstar & 0x1FFFFFFF;
    bool last = false;
    int cmd_count = 0;
    static int maple_log = 0;

    { static int nd = 0; nd++; const char *e = getenv("DCRECOMP_MAPLEDUMP"); if (e && nd >= atoi(e) && nd < atoi(e) + 12) { printf("[MAPLEDUMP] #%d at %08X:", nd, addr); for (int k = 0; k < 24; k++) printf(" %08X", *(uint32_t *)(ram + ((addr + k * 4) & 0x01FFFFFF))); printf("\n"); } }
    while (!last && cmd_count < 32) {
        cmd_count++;

        /* Read DMA descriptor */
        uint32_t header_1 = *(uint32_t *)(ram + (addr & 0x01FFFFFF));
        uint32_t header_2 = *(uint32_t *)(ram + ((addr + 4) & 0x01FFFFFF)) & 0x1FFFFFE0;

        last = (header_1 >> 31) & 1;
        uint32_t plen = (header_1 & 0xFF) + 1;  /* length in 32-bit words */
        uint32_t maple_op = (header_1 >> 8) & 7;
        uint32_t bus = (header_1 >> 16) & 3;

        if (maple_op == 0) {
            /* MP_Start - process Maple frame */
            uint32_t *p_data = (uint32_t *)(ram + ((addr + 8) & 0x01FFFFFF));
            uint32_t frame_header = p_data[0];
            uint32_t command = frame_header & 0xFF;
            uint32_t reci = (frame_header >> 8) & 0xFF;
            uint32_t port = reci >> 6;

            /* Response destination */
            uint32_t *resp = (uint32_t *)(ram + (header_2 & 0x01FFFFFF));

            if (maple_log < 40) {
                maple_log++;
                printf("[MAPLE] bus=%u cmd=0x%02X port=%u reci=0x%02X resp_before=0x%08X resp_addr=0x%08X\n",
                       bus, command, port, reci, resp[0], header_2);
            }

            /* Maple response: byte0=response_code, byte1=src, byte2=dst, byte3=len_words */
            uint32_t src_addr = reci;
            uint32_t dst_addr = (frame_header >> 16) & 0xFF;
                /* A reply goes back to whoever asked: its destination byte
                 * (bits 15-8) is the request's sender and its source byte
                 * (bits 23-16) is this device. The console replies below
                 * had the two swapped, so a game that checks who answered
                 * (Sega Bass Fishing does) never took the controller's
                 * buttons. The Naomi JVS replies keep their old layout. */
            uint8_t *resp_bytes = (uint8_t *)resp;
            uint8_t *in_bytes = (uint8_t *)p_data;

            /* Check if port has a connected device */
            bool has_device = (port < 4) && hw->controller_connected[port];

            { static int sublog = 0; if ((reci & 0x1F) && sublog < 30 && getenv("DCRECOMP_VMULOG")) { sublog++; printf("[VMU] request to %02X cmd %02X (vmu %d)\n", reci, command, vmu_present()); } }
            /* The memory card in the first controller's slot 1. */
            if (has_device && port == 0 && (reci & 0x1F) == 0x01 && vmu_present()) {
                static uint32_t vout[2 + 128 + 4];
                uint32_t nwords = 0;
                uint32_t req_words = (frame_header >> 24) & 0xFF;
                uint32_t code = vmu_command(command, &p_data[1], req_words, vout, &nwords);
                if (code >= 0xFC) {
                    resp[0] = code | (dst_addr << 8) | (src_addr << 16);
                } else {
                    resp[0] = code | (dst_addr << 8) | (src_addr << 16) | (nwords << 24);
                    memcpy(&resp[1], vout, nwords * 4);
                }
                addr += 8 + plen * 4;
                continue;
            }
            /* A controller tells the bus which of its slots hold something:
             * low bits of its address in every reply. */
            if ((reci & 0x1F) == 0 && port == 0 && has_device && vmu_present())
                src_addr |= 0x01;
            /* Non-main-unit subdevices (reci & 0x1F != 0) or no device â†’ -1 */
            if (!has_device || (reci & 0x1F) != 0) {
                resp[0] = (uint32_t)-1;
            } else {
                MapleController *ctrl = &hw->controllers[port];
                switch (command) {
                case 0x01: { /* MDC_DeviceRequest - get device info */
                    /* MDRS_DeviceStatus (0x05), 28 words of device info */
                    resp[0] = 0x05 | (dst_addr << 8) | (src_addr << 16) | (0x1C << 24);
                    /* Function types: controller (bit 0) */
                    /* Layout of a real controller's reply: the function
                     * mask, then one data word per function (the
                     * controller's says which buttons and axes it has),
                     * then region, connector direction, a 30-byte name, a
                     * 60-byte licence and two 16-bit power figures. The
                     * old reply put the capability word in the wrong
                     * slot, so the pad library saw a controller with no
                     * buttons and the game ignored every press. */
                    resp[1] = 0x01000000;  /* functions: controller */
                    resp[2] = 0xFE060F00;  /* controller: buttons, triggers, stick */
                    resp[3] = 0;
                    resp[4] = 0;
                    {
                        uint8_t *b = (uint8_t *)&resp[5];
                        memset(b, 0x20, 2 + 30 + 60);
                        b[0] = 0xFF;   /* region: all */
                        b[1] = 0;      /* connector direction */
                        memcpy(b + 2, "Dreamcast Controller          ", 30);
                        memcpy(b + 32, "Produced By or Under License From SEGA ENTERPRISES,LTD.     ", 60);
                        b[92] = 0xAE; b[93] = 0x01;   /* standby 43 mA */
                        b[94] = 0xF4; b[95] = 0x01;   /* max 50 mA */
                    }
                    break;
                }

                case 0x03: /* MDC_DeviceReset */
                    resp[0] = 0x07 | (dst_addr << 8) | (src_addr << 16) | (0x00 << 24);
                    break;

                case 0x05: /* MDC_AllStatusReq */
                    resp[0] = 0x07 | (dst_addr << 8) | (src_addr << 16) | (0x00 << 24);
                    break;

                case 0x09: { /* MDC_GetCondition */
                    /* Request data[1] = function type to query */
                    uint32_t func_type = p_data[1];
                    if ((func_type & 0x01000000) || func_type == 0x01) {
                        /* Controller condition: 3 data words */
                        resp[0] = 0x08 | (dst_addr << 8) | (src_addr << 16) | (0x03 << 24);
                        resp[1] = 0x01000000; /* ft = Controller */
                        /* Condition data word 1:
                         * bits[15:0] = buttons (active LOW - 0xFFFF = all released)
                         * bits[23:16] = R trigger (0-255)
                         * bits[31:24] = L trigger (0-255) */
                        resp[2] = (uint32_t)ctrl->buttons
                                | ((uint32_t)ctrl->rtrig << 16)
                                | ((uint32_t)ctrl->ltrig << 24);
                        /* Condition data word 2:
                         * bits[7:0]   = joystick X (0=left, 128=center, 255=right)
                         * bits[15:8]  = joystick Y (0=up, 128=center, 255=down)
                         * bits[23:16] = joy2 X
                         * bits[31:24] = joy2 Y */
                        resp[3] = (uint32_t)(uint8_t)(ctrl->joyx + 128)
                                | ((uint32_t)(uint8_t)(ctrl->joyy + 128) << 8)
                                | ((uint32_t)(uint8_t)(ctrl->joy2x + 128) << 16)
                                | ((uint32_t)(uint8_t)(ctrl->joy2y + 128) << 24);
                    } else {
                        resp[0] = (uint32_t)-1; /* Unknown function type */
                    }
                    break;
                }

                /* === Naomi JVS commands (0x80+) === */
                case 0x80: { /* MDC_JVSUploadFirmware */
                    uint8_t sum = 0;
                    for (uint32_t i = 4; i < plen * 4; i++)
                        sum += in_bytes[i];
                    resp[0] = 0x80 | (src_addr << 8) | (dst_addr << 16) | (0x01 << 24);
                    resp[1] = (uint32_t)sum;
                    resp[2] = 0x07 | (src_addr << 8) | (dst_addr << 16) | (0x00 << 24);
                    break;
                }

                case 0x82: { /* MDC_JVSGetId */
                    static const char MIE_ID[56] = "315-6149    COPYRIGHT SEGA ENTERPRISES CO,LTD.  1998";
                    resp[0] = 0x83 | (src_addr << 8) | (dst_addr << 16) | (0x07 << 24);
                    memcpy(&resp[1], MIE_ID, 28);
                    resp[8] = 0x83 | (src_addr << 8) | (dst_addr << 16) | (0x05 << 24);
                    memcpy(&resp[9], MIE_ID + 28, 20);
                    break;
                }

                case 0x84: /* MDC_JVSSelfTest */
                    resp[0] = 0x85 | (src_addr << 8) | (dst_addr << 16) | (0x01 << 24);
                    resp[1] = 0;
                    break;

                case 0x86: { /* MDC_JVSCommand */
                    uint8_t subcmd = in_bytes[4];
                    if (maple_log < 20) {
                        maple_log++;
                        printf("[JVS] subcmd=0x%02X\n", subcmd);
                    }
                    /* Generic OK response for all JVS subcommands */
                    resp[0] = 0x87 | (src_addr << 8) | (dst_addr << 16) | (0x01 << 24);
                    resp[1] = 0;
                    if (subcmd == 0x15) {
                        /* Read controls: return 14 words */
                        resp[0] = 0x87 | (src_addr << 8) | (dst_addr << 16) | (0x0E << 24);
                        resp[1] = 0x00000001;
                        for (int i = 2; i <= 14; i++) resp[i] = 0;
                    }
                    break;
                }

                default:
                    resp[0] = (uint32_t)-1;
                    break;
                }
            }
        }
        { const char *e = getenv("DCRECOMP_MAPLEDUMP"); static int nr = 0; if (e && maple_op == 0 && (nr < 6 || (nr < 400 && nr % 100 == 0) || ++nr < 0)) { nr++; uint32_t *rr = (uint32_t *)(ram + (header_2 & 0x01FFFFFF)); uint32_t bb = *(uint32_t *)(ram + 0x2752A4) & 0xFFFFFF; printf("[MAPLERESP] %08X: %08X %08X %08X %08X  base %08X mode10C4=%08X port0bits=%08X\n", header_2, rr[0], rr[1], rr[2], rr[3], bb, bb ? *(uint32_t *)(ram + bb + 0x10C4) : 0, bb ? *(uint32_t *)(ram + bb + 4) : 0); } }
        /* else: NOP, Reset, SDCKB - just skip */

        /* Advance to next descriptor. Only a start entry carries a reply
         * address and a frame; NOP, reset and the other control entries
         * are one word. Sega Bass Fishing pads its list with NOPs (0x700)
         * right before the request to the memory card, so stepping over
         * them as if they were frames lost the card's frame and wrote
         * replies to address 0. */
        addr += (maple_op == 0) ? 8 + plen * 4 : 4;
    }
}

MapleController* dc_maple_get_controller(DCHardware *hw, int port) {
    if (port < 0 || port >= 4) return NULL;
    if (!hw->controller_connected[port]) return NULL;
    return &hw->controllers[port];
}

/* ========== AICA Sound ========== */

void dc_aica_init(DCHardware *hw) {
    printf("[AICA] Sound processor initialized\n");
    hw->aica_arm_running = false;
}

void dc_aica_write_channel(DCHardware *hw, int ch, uint32_t offset, uint32_t val) {
    (void)hw;
    (void)ch;
    (void)offset;
    (void)val;
    /* TODO: Implement AICA channel control */
}

/* Timer A is the driver's heartbeat. The counter runs off the 44.1kHz sample
 * clock through a prescaler, and wraps past 0xFF into an interrupt.
 *
 * ponytail: driven off the wall clock rather than a cycle count, because
 * nothing here counts SH-4 cycles to pace it against. That makes the tick rate
 * right on average and jittery instant to instant, which a sound driver
 * tolerates - it is counting interrupts, not timing them. ARM7_IPS below is the
 * knob if the driver turns out to care.
 */
/* The real part runs at 2.8MHz. Pace it off the wall clock rather than off
 * how often the SH-4 happens to poll: tying it to the poll rate made the sound
 * processor's speed a function of what the game was doing, and during sound
 * init - which is exactly when the driver has work to do - the SH-4 polls
 * rarely enough to starve it to about 97k instructions a second. The driver
 * then took over a second to answer a request the game expected in
 * microseconds, and the tone bank load gave up before it landed. */
#define ARM7_HZ   2800000
/* Big on purpose. The processor only advances when the SH-4 reaches
 * dc_aica_update, which happens once per 256 SH-4 memory accesses - so the
 * busier the SH-4, the more the sound chip runs, which is exactly backwards.
 * When the game is *waiting* on the driver it does almost no memory access,
 * the driver is called sixty times a second instead of thousands, and the wait
 * can never end: the thing being waited for only runs when the waiter is busy.
 *
 * A burst large enough to clear a whole tick's debt in one call ought to break
 * that loop. Tried at 50000 and it did not - the processor is not
 * debt-limited, so the shortfall is upstream of this. Left at a size that
 * cannot stall the SH-4 noticeably. */
#define ARM7_MAX_BURST 4000
/* One tick of the coarsest clock we run on. GetTickCount64 moves in 15.6ms
 * steps, so a debt ceiling below 15.6ms x 2.8MHz = ~44k instructions throws
 * away most of every tick and the processor crawls at a twentieth of its
 * speed - which starved ChuChu Rocket's driver of the Timer A interrupts its
 * initialisation counts on. */
#define ARM7_MAX_DEBT  64000    /* was 20000. Bigger is worse past this: the
                                 * processor only advances inside an SH-4
                                 * memory access, so a large catch-up burst
                                 * stalls the SH-4, which delays the next
                                 * poll, which grows the debt again. Letting
                                 * it reach 600k cost the SH-4 six sevenths
                                 * of its memory traffic and the game stopped
                                 * rendering entirely. */

void dc_aica_update(DCHardware *hw) {
    (void)hw;
    if (!g_arm7.running)
        return;

    aica_advance_timer_a();

    uint64_t now = platform_get_ticks_ms();

    /* Instructions owed for the time that has actually passed, kept as a debt
     * rather than a per-call quota.
     *
     * The processor only advances when the SH-4 gets here, so anything that
     * stalls the SH-4 - a printf in a trace build, a slow frame - is time the
     * sound processor loses. Capping each burst and throwing the rest away
     * made that permanent: with tracing on, the driver fell far enough behind
     * that the game's tone bank load overtook it and failed, so turning on the
     * instrumentation was enough to break the thing being instrumented.
     * Carrying the debt lets it catch up on the next poll instead. */
    static uint64_t arm_last_ms;
    static int64_t  arm_debt;
    if (!arm_last_ms) arm_last_ms = now;
    {
        /* DCRECOMP_ARM7_HZ / _BURST / _DEBT override these, for working out
         * whether a game is racing the sound processor. */
        static int hz = -1, maxburst, maxdebt;
        if (hz < 0) { const char *e;
                      e = getenv("DCRECOMP_ARM7_HZ");    hz = e ? atoi(e) : ARM7_HZ;
                      e = getenv("DCRECOMP_ARM7_BURST"); maxburst = e ? atoi(e) : ARM7_MAX_BURST;
                      e = getenv("DCRECOMP_ARM7_DEBT");  maxdebt = e ? atoi(e) : ARM7_MAX_DEBT;
                      if (hz < 1) hz = ARM7_HZ;
                      if (maxburst < 1) maxburst = ARM7_MAX_BURST;
                      if (maxdebt < 1) maxdebt = ARM7_MAX_DEBT; }
        arm_debt += (int64_t)(now - arm_last_ms) * (hz / 1000);
        arm_last_ms = now;
        if (arm_debt > maxdebt) arm_debt = maxdebt;
        int burst = arm_debt > maxburst ? maxburst : (int)arm_debt;
        if (burst > 0) {
            g_in_arm7 = 1;
            arm7_run(&g_arm7, burst);
            g_in_arm7 = 0;
            arm_debt -= burst;
        }
    }

    /* DCRECOMP_ARM7=1: is the driver running code, and is it going anywhere? */
    static int report = -1;
    if (report < 0) report = getenv("DCRECOMP_ARM7") ? 1 : 0;
    if (report) {
        static uint64_t next_ms;
        static uint64_t last_instrs;
        if (now >= next_ms) {
            next_ms = now + 1000;
            printf("[ARM7] pc=%08X cpsr=%08X mode=%02X  +%llu instrs  "
                   "scipd=%04X scieb=%04X mcipd=%04X\n",
                   g_arm7.r[15], g_arm7.cpsr, g_arm7.cpsr & 0x1F,
                   (unsigned long long)(g_arm7.instructions - last_instrs),
                   *aica_reg(AICA_SCIPD), *aica_reg(AICA_SCIEB),
                   *aica_reg(AICA_MCIPD));
            last_instrs = g_arm7.instructions;
            arm7_dump_polled_regs();
            arm7_dump_polled_ram();
            printf("[ARM7] timerA fires=%u  ta=%04X  fiq_taken=%llu\n",
                   g_timer_a_fires, *aica_reg(AICA_TIMER_A),
                   (unsigned long long)arm7_fiq_count(&g_arm7));
            { const uint8_t *ram = sh4_get_aica_ram_ptr();
              if (ram) {
                  printf("[ARM7] mailbox 12200:");
                  for (int i = 0; i < 8; i++)
                      printf(" %08X", ((const uint32_t *)(ram + 0x12200))[i]);
                  printf("\n[ARM7] reply 12400: %08X   EXEC 000F8: %08X\n",
                         *(const uint32_t *)(ram + 0x12400),
                         *(const uint32_t *)(ram + 0xF8));
              } }
        }
    }
}

/* ========== GD-ROM ========== */

/* The drive signals completion with an external interrupt: SB_ISTEXT bit 0,
 * summarised into SB_ISTNRM bit 30. A game's interrupt dispatcher is what then
 * runs the driver's completion callback, so a command that finishes without
 * this is a command the driver never learns about. */
void dc_gdrom_signal_complete(DCHardware *hw) {
    if (!hw) return;
    hw->sb_istext |= 1u;          /* external: GD-ROM */
    hw->sb_istnrm |= (1u << 30);  /* summary bit for external interrupts */
    hw->sb_istnrm |= (1u << 14);  /* G1 DMA end - how a DMAREAD finishes */
}

/* The AICA signals the SH-4 the same way the drive does: an external
 * interrupt, SB_ISTEXT bit 1, summarised into SB_ISTNRM bit 30. */
void dc_hw_signal_aica(DCHardware *hw) {
    if (!hw) return;
    hw->sb_istext |= (1u << 1);
    hw->sb_istnrm |= (1u << 30);
}

void dc_gdrom_init(DCHardware *hw) {
    printf("[GDROM] Drive initialized\n");
    hw->gdrom_status = 0;
}

int dc_gdrom_read_sectors(DCHardware *hw, uint32_t lba, uint32_t count, void *buf) {
    (void)hw;
    (void)lba;
    (void)count;
    (void)buf;
    /* TODO: Read from extracted disc files */
    return 0;
}

/* For the heartbeat: how much work the sound processor has done. */
uint64_t dc_aica_arm_instructions(void) { return arm7_instruction_count(&g_arm7); }

/* One-shot: what is the sound processor doing right now? */
void dc_aica_arm_state(void) {
    printf("[AICA] driver pc=%08X mode=%02X scipd=%04X scieb=%04X intreq=%u\n",
           g_arm7.r[15], g_arm7.cpsr & 0x1F,
           g_aica_regs[AICA_SCIPD / 4], g_aica_regs[AICA_SCIEB / 4],
           aica_int_level());
    arm7_dump_polled_regs();
}
