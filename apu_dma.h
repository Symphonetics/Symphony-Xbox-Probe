// Symphony Xbox Probe — MCPX APU Bring-Up & GP DMA Mixbin Recorder
// Copyright (c) 2026 Will Bonnett (Synkronicity)
// MCPX bring-up and GP DMA handshake adapted from emusyne-hw-research (raddad772).

#pragma once

#include <hal/audio.h>
#include <hal/debug.h>
#include <hal/video.h>
#include <hal/xbox.h>
#include <windows.h>
#include <xboxkrnl/xboxkrnl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define MAXRAM 0x03FFAFFF

// Scratch RAM layout:
//   0x000000..0x001FFF : GP P-RAM boot image (0x800 words = 8 KB)
//   0x002000..0x23FFFF : Captured 6ch frames (192 dwords = 768 bytes / frame; up to 3061 frames)
#define GP_SCRATCH_PAGES   576u
#define GP_SCRATCH_MAX_SGE (GP_SCRATCH_PAGES - 1u)
#define GP_CAPTURE_BASE    0x002000u
#define GP_FRAME_WORDS     192u // 6 mixbins * 32 samples
#define GP_FRAME_BYTES     (GP_FRAME_WORDS * 4u) // 0x300 bytes

// GP X-RAM mailbox addresses
#define GP_MB_MARK         0x0010u
#define GP_MB_TOTAL_FRAMES 0x0011u
#define GP_MB_TARGET       0x0012u
#define GP_MB_RECORDED     0x0013u
#define GP_MB_ACTIVE       0x0014u
#define GP_DMA_NODE        0x0100u // 7-word DMA descriptor: X:0x0100..0x0106
#define GP_MARK_SYMPHONY   0x594D50u

static volatile uint32_t *const apu = (volatile uint32_t *)0xFE800000u;
static uint32_t apu_rd(uint32_t offset) { return apu[offset / 4]; }
static void apu_wr(uint32_t offset, uint32_t value) { apu[offset / 4] = value; }

static void *alloc_aligned(uint32_t size, uint32_t align, uint32_t *phys)
{
    void *p = MmAllocateContiguousMemoryEx(size, 0, MAXRAM, align, PAGE_READWRITE | PAGE_NOCACHE);
    if (p) {
        memset(p, 0, size);
        *phys = (uint32_t)MmGetPhysicalAddress(p);
    }
    return p;
}
static void *alloc_phys(uint32_t size, uint32_t *phys) { return alloc_aligned(size, 0x4000, phys); }

static int fe_timeouts = 0;
static void fe_write(uint32_t method, uint32_t value)
{
    if (fe_timeouts >= 3) return;
    for (int i = 0; i < 50000; i++) {
        if ((apu_rd(0x20010) & ~3u) >= 0x10) {
            apu_wr(0x20000 + method, value);
            return;
        }
    }
    fe_timeouts++;
    debugPrint("FE TIMEOUT #%d m=0x%X fectl=0x%08X fefse=0x%08X\n",
               fe_timeouts, (unsigned)method,
               (unsigned)apu_rd(0x1100), (unsigned)apu_rd(0x20010));
}


static void fe_settle(void)
{
    uint32_t last = 0;
    for (int i = 0; i < 200; i++) {
        uint32_t now = apu_rd(0x20010) & ~3u;
        if (i && now == last) break;
        last = now;
        Sleep(1);
    }
    Sleep(2);
}

static uint32_t apu_pci_enable(void)
{
    ULONG value = 0;
    HalReadWritePCISpace(0, 5, 4, &value, 4, FALSE);
    if ((value & 6u) != 6u) {
        value |= 6u;
        HalReadWritePCISpace(0, 5, 4, &value, 4, TRUE);
        HalReadWritePCISpace(0, 5, 4, &value, 4, FALSE);
    }
    return (uint32_t)value;
}

// ---------------------------------------------------------------- APU buffers & SGE sample pages
// 64 sample pages (256 KB) mapped to SGE entries 0..63:
//   Pages  0..23 (0x00000..0x17FFF): 48,000-sample (1.000s) exact 997 Hz S16 sine loop
//   Pages 24..25 (0x18000..0x19FFF): 4,096-sample S16 single-sample Dirac impulse loop
//   Pages 32..55 (0x20000..0x37FFF): 48,000-sample (1.000s) exact 5987 Hz S16 sine loop
#define SAMPLE_PAGES         64u
#define SRC_SINE997_OFF      0x00000u
#define SRC_SINE997_SAMPLES  48000u
#define SRC_IMPULSE_OFF      0x18000u
#define SRC_IMPULSE_SAMPLES  4096u
#define SRC_SINE5987_OFF     0x20000u
#define SRC_SINE5987_SAMPLES 48000u

static uint8_t *g_voices, *g_sge, *g_ssl, *g_hrtf_t, *g_hrtf_c, *g_notify, *g_samples, *g_silence;
static uint32_t g_voices_p, g_sge_p, g_ssl_p, g_hrtf_t_p, g_hrtf_c_p, g_notify_p, g_samples_p, g_silence_p;
static volatile uint32_t *g_gp_scratch = NULL;
static int g_fmt2_msb_aligned = 1; // auto-detected via 1-frame canary
static uint32_t g_dma_ctrl = 0x004be2u;
static uint32_t g_dma_wrap = 0x3fffffu;

// ---------------------------------------------------------------- Voice helpers
typedef struct {
    uint32_t vol[3];
    uint32_t vbin, fmt, env0, enva, misc, fca, fcb, base, hrtf, on, end;
    uint32_t env1, envf, lfo_delay, lfo_env, lfo_mod;
    int16_t pitch;
    int three_d;
} apu_voice_t;

#define FMT_S16         ((1u << 30) | (1u << 28))
#define FMT_LOOP        (1u << 25)
#define FMT_HEADROOM(h) ((uint32_t)(h) << 13)

static void voice_vol_route(apu_voice_t *v, int route, uint32_t att)
{
    att &= 0xfffu;
    if (route < 6) {
        uint32_t *w = &v->vol[route / 2];
        int shift = (route & 1) ? 20 : 4;
        *w = (*w & ~(0xfffu << shift)) | (att << shift);
    } else {
        int shift = (route == 6) ? 0 : 16;
        for (int k = 0; k < 3; k++) {
            v->vol[k] = (v->vol[k] & ~(0xfu << shift)) | (((att >> (4 * k)) & 15u) << shift);
        }
    }
}

static void voice_bin_route(apu_voice_t *v, int route, int bin)
{
    static const int shift[6] = {0, 5, 10, 16, 21, 26};
    if (route < 6) {
        v->vbin = (v->vbin & ~(31u << shift[route])) | ((uint32_t)bin << shift[route]);
    } else {
        v->fmt = (v->fmt & ~(31u << (route == 6 ? 0 : 5))) | ((uint32_t)bin << (route == 6 ? 0 : 5));
    }
}

static apu_voice_t voice_new_mono(uint32_t base_bytes, uint32_t num_samples)
{
    apu_voice_t v;
    memset(&v, 0, sizeof(v));
    v.vol[0] = v.vol[1] = v.vol[2] = 0xffffffffu;
    v.fmt = FMT_S16 | FMT_LOOP | FMT_HEADROOM(7) | (31u << 5) | 31u;
    v.vbin = 0x7fffffffu & ~0x8000u;
    v.enva = 0xffu << 24;
    v.base = base_bytes;
    v.hrtf = 0xffffu;
    v.on = 2u << 28;
    v.end = num_samples - 1u;
    return v;
}

static int g_next_2d_voice = 64;
static int voice_start(const apu_voice_t *v)
{
    int handle = g_next_2d_voice++;
    if (g_next_2d_voice >= 250) g_next_2d_voice = 64;
    fe_write(0x2f8, (uint32_t)handle);
    fe_write(0x2fc, 1);
    fe_write(0x304, v->fmt);
    fe_write(0x318, v->misc);
    fe_write(0x308, v->env0);
    fe_write(0x30c, v->enva);
    fe_write(0x310, v->env1);
    fe_write(0x314, v->envf);
    fe_write(0x350, v->lfo_delay);
    fe_write(0x36c, v->lfo_env);
    fe_write(0x370, v->lfo_mod);
    fe_write(0x374, v->fca);
    fe_write(0x378, v->fcb);
    fe_write(0x300, v->vbin);
    fe_write(0x360, v->vol[0]);
    fe_write(0x364, v->vol[1]);
    fe_write(0x368, v->vol[2]);
    fe_write(0x37c, (uint32_t)(uint16_t)v->pitch << 16);
    fe_write(0x31c, v->hrtf);
    fe_write(0x3a0, v->base);
    fe_write(0x3a4, 0);
    fe_write(0x3dc, v->end);
    fe_write(0x3d8, 0);
    fe_write(0x120, (1u << 16) | 0xffffu);
    fe_write(0x124, v->on | (uint32_t)handle);
    fe_write(0x140, (uint32_t)handle);
    fe_write(0x2fc, 0);
    return handle;
}

static void voice_stop(int handle) { fe_write(0x128, (uint32_t)handle); }

// ---------------------------------------------------------------- AC'97 silence clock
extern AC97_DEVICE ac97Device;
static int ac97_rings_contiguous(void)
{
    const ULONG s0 = MmGetPhysicalAddress((PVOID)&ac97Device.pcmSpdifDescriptor[0]);
    const ULONG s1 = MmGetPhysicalAddress((PVOID)&ac97Device.pcmSpdifDescriptor[31]);
    const ULONG p0 = MmGetPhysicalAddress((PVOID)&ac97Device.pcmOutDescriptor[0]);
    const ULONG p1 = MmGetPhysicalAddress((PVOID)&ac97Device.pcmOutDescriptor[31]);
    return (s1 - s0 == 31 * 8) && (p1 - p0 == 31 * 8);
}

static void ac97_own_rings(void)
{
    debugPrint("[init] ac97_own_rings() fallback active\n");
    uint32_t ring_p = 0;
    uint32_t *ring = (uint32_t *)alloc_aligned(0x1000, 0x1000, &ring_p);
    if (!ring) return;
    for (int k = 0; k < 64; k++) {
        ring[k * 2] = g_silence_p;
        ring[k * 2 + 1] = 2048u; // no IOC bit
    }
    volatile uint32_t *mmio = (volatile uint32_t *)0xfec00000u;
    volatile uint8_t *pb = (volatile uint8_t *)0xfec00000u;
    mmio[0x170 >> 2] = ring_p;
    mmio[0x110 >> 2] = ring_p + 0x100;
    pb[0x115] = 31;
    pb[0x175] = 31;
}


static void silence_callback(void *device, void *data)
{
    (void)device;
    (void)data;
    XAudioProvideSamples(g_silence, 4096, 0);
}

// ---------------------------------------------------------------- GP X-RAM & DMA recorder micro-kernel
static uint32_t gp_x_rd(uint32_t addr) { return apu_rd(0x30000u + addr * 4u) & 0xffffffu; }
static void gp_x_wr(uint32_t addr, uint32_t v) { apu_wr(0x30000u + addr * 4u, v & 0xffffffu); }
static void gp_reset(uint32_t v) { apu_wr(0x3fffcu, v); }

typedef struct {
    volatile uint32_t *buf;
    unsigned n;
} dsp_asm_t;

static void emit1(dsp_asm_t *a, uint32_t w) { a->buf[a->n++] = w & 0xffffffu; }
static void emit2(dsp_asm_t *a, uint32_t w0, uint32_t w1) { emit1(a, w0); emit1(a, w1); }

static unsigned assemble_gp_dma_recorder(volatile uint32_t *to)
{
    dsp_asm_t a = {to, 0};

    // Cold boot: clear DMA config and status, publish mark, zero counters
    emit2(&a, 0x08f497u, 0x000000u);          // movep #0, x:$ffffd7 (DMA cfg)
    emit2(&a, 0x08f485u, 0x000fffu);          // movep #$fff, x:$ffffc5 (clear status)
    emit2(&a, 0x44f400u, GP_MARK_SYMPHONY);   // move #MARK, x0
    emit2(&a, 0x447000u, GP_MB_MARK);         // move x0, x:$0010
    emit1(&a, 0x200013u);                     // clr a
    emit2(&a, 0x547000u, GP_MB_TOTAL_FRAMES); // move a1, x:$0011
    emit2(&a, 0x547000u, GP_MB_RECORDED);     // move a1, x:$0013
    emit2(&a, 0x547000u, GP_MB_ACTIVE);       // move a1, x:$0014

    // Per-frame loop
    const unsigned loop_pc = a.n;
    emit2(&a, 0x08f484u, 0x000001u);          // movep #1, x:$ffffc4 (frame done)
    const unsigned wait_frame_pc = a.n;
    emit2(&a, 0x0a8581u, wait_frame_pc);      // jclr #1, x:$ffffc5, wait_frame
    emit2(&a, 0x08f485u, 0x000002u);          // movep #2, x:$ffffc5 (clear frame start)

    // X:0x11 += 1 (heartbeat)
    emit2(&a, 0x56f000u, GP_MB_TOTAL_FRAMES); // move x:$0011, a
    emit2(&a, 0x0140c0u, 0x000001u);          // add #1, a
    emit2(&a, 0x547000u, GP_MB_TOTAL_FRAMES); // move a1, x:$0011

    // If X:0x14 (active) == 0, stay idle
    emit2(&a, 0x56f000u, GP_MB_ACTIVE);       // move x:$0014, a
    emit1(&a, 0x200003u);                     // tst a
    emit1(&a, 0x0ea000u | (loop_pc & 0xfffu)); // jeq loop_pc

    // Kick 1-node DMA chain at X:0x0100 (192 words from X:0x1400 -> Scratch RAM)
    emit2(&a, 0x56f400u, GP_DMA_NODE);        // move #$000100, a
    emit2(&a, 0x08f496u, 0x000002u);          // movep #2, x:$ffffd6 (stop)
    emit2(&a, 0x0cd624u, 0x000000u);          // brset #4, x:$ffffd6, * (wait RUN=0)
    emit2(&a, 0x08f496u, 0x000003u);          // movep #3, x:$ffffd6 (freeze)
    emit2(&a, 0x0cd603u, 0x000000u);          // brclr #3, x:$ffffd6, * (wait FROZEN=1)
    emit1(&a, 0x08ce15u);                     // movep a, x:$ffffd5 (start node)
    emit1(&a, 0x08ce14u);                     // movep a, x:$ffffd4 (next node)
    emit2(&a, 0x08f496u, 0x000004u);          // movep #4, x:$ffffd6 (unfreeze)
    emit2(&a, 0x0cd623u, 0x000000u);          // brset #3, x:$ffffd6, * (wait FROZEN=0)
    emit2(&a, 0x08f496u, 0x000001u);          // movep #1, x:$ffffd6 (start DMA)
    const unsigned wait_dma_pc = a.n;
    emit2(&a, 0x0a8587u, wait_dma_pc);        // jclr #7, x:$ffffc5, wait_dma (wait EOC)
    emit2(&a, 0x08f485u, 0x000080u);          // movep #$80, x:$ffffc5 (clear EOC)

    // Advance descriptor scratch byte base (X:0x0105) by 768 bytes (0x300)
    emit2(&a, 0x56f000u, GP_DMA_NODE + 5u);   // move x:$0105, a
    emit2(&a, 0x0140c0u, GP_FRAME_BYTES);     // add #$000300, a
    emit2(&a, 0x547000u, GP_DMA_NODE + 5u);   // move a1, x:$0105

    // X:0x13 += 1; if recorded < target (X:0x12), loop
    emit2(&a, 0x56f000u, GP_MB_RECORDED);     // move x:$0013, a
    emit2(&a, 0x0140c0u, 0x000001u);          // add #1, a
    emit2(&a, 0x547000u, GP_MB_RECORDED);     // move a1, x:$0013
    emit2(&a, 0x44f000u, GP_MB_TARGET);       // move x:$0012, x0
    emit1(&a, 0x200045u);                     // cmp x0, a
    emit1(&a, 0x0e9000u | (loop_pc & 0xfffu)); // jlt loop_pc

    // Target reached: clear active flag and return to idle frame loop
    emit1(&a, 0x200013u);                     // clr a
    emit2(&a, 0x547000u, GP_MB_ACTIVE);       // move a1, x:$0014
    emit1(&a, 0x0c0000u | (loop_pc & 0xfffu)); // jmp loop_pc

    return a.n;
}

static int canary_match(uint32_t raw, int *msb_out)
{
    if ((raw & 0xffffff00u) == (GP_MARK_SYMPHONY << 8)) { *msb_out = 1; return 1; }
    if ((raw & 0x00ffffffu) == GP_MARK_SYMPHONY)        { *msb_out = 0; return 1; }
    return 0;
}

static uint32_t gp_run_canary(uint32_t ctrl, uint32_t count,
                              uint32_t w4, uint32_t w5, uint32_t w6,
                              uint32_t check_off)
{
    volatile uint32_t *dst = g_gp_scratch + (check_off / 4u);
    dst[0] = 0xDEADBEEFu;
    gp_x_wr(GP_DMA_NODE + 0u, 0x004000u);
    gp_x_wr(GP_DMA_NODE + 1u, ctrl);
    gp_x_wr(GP_DMA_NODE + 2u, count);
    gp_x_wr(GP_DMA_NODE + 3u, GP_MB_MARK);
    gp_x_wr(GP_DMA_NODE + 4u, w4);
    gp_x_wr(GP_DMA_NODE + 5u, w5);
    gp_x_wr(GP_DMA_NODE + 6u, w6);
    gp_x_wr(GP_MB_TARGET, 1u);
    gp_x_wr(GP_MB_RECORDED, 0u);
    gp_x_wr(GP_MB_ACTIVE, 1u);
    for (int t = 0; t < 200 && gp_x_rd(GP_MB_ACTIVE) != 0; t++) Sleep(1);
    return dst[0];
}

static int apu_dma_init(void)
{
    apu_pci_enable();
	debugPrint("[1/7] PCI enabled\n");
	
    g_voices  = (uint8_t *)alloc_phys(256 * 128, &g_voices_p);
    g_sge     = (uint8_t *)alloc_phys(0x4000, &g_sge_p);
    g_ssl     = (uint8_t *)alloc_phys(0x4000, &g_ssl_p);
    g_hrtf_t  = (uint8_t *)alloc_phys(0x4000, &g_hrtf_t_p);
    g_hrtf_c  = (uint8_t *)alloc_phys(0x4000, &g_hrtf_c_p);
    g_notify  = (uint8_t *)alloc_phys(0x4000, &g_notify_p);
    g_samples = (uint8_t *)alloc_phys(SAMPLE_PAGES * 0x1000u, &g_samples_p);
    g_silence = (uint8_t *)alloc_aligned(0x2000, 0x1000, &g_silence_p);

    if (!g_voices || !g_sge || !g_ssl || !g_hrtf_t || !g_hrtf_c || !g_notify || !g_samples || !g_silence) {
        debugPrint("ERR: APU table allocation failed\n");
        return 0;
    }
	debugPrint("[2/7] Buffers allocated\n");


    // Halt & reset APU in DirectSound bring-up order
    apu_wr(0x1004, 0);
    apu_wr(0x1510, apu_rd(0x1510) | 1u);
    apu_wr(0x1100, (apu_rd(0x1100) & ~0x60u) | 0x80u);
    apu_wr(0x2000, apu_rd(0x2000) & ~0x18u);
    for (uint32_t list = 0x2054; list <= 0x2074; list += 4) apu_wr(list, 0xffffu);
    apu_wr(0x3fffc, 0);
    apu_wr(0x5fffc, 1);

    apu_wr(0x1100, 0x88u);
    apu_wr(0x2000, 0);
    apu_wr(0x1500, 0);
    apu_wr(0x1504, 0);
    apu_wr(0x1508, 0x800040u);
    apu_wr(0x150c, 0);
    apu_wr(0x2008, 0x800u);
    apu_wr(0x200c, 0);
    apu_wr(0x2010, 0x800u);
    apu_wr(0x2014, 0x400u);
    apu_wr(0x2018, 0x7ffu);
    apu_wr(0x201c, 0);
    apu_wr(0x2020, 0x600u);
    apu_wr(0x2024, 0x100u);
    apu_wr(0x2028, 0x100u);
    apu_wr(0x402c, 0x600u);
    apu_wr(0x403c, 0x3800u);

    apu_wr(0x1104, 0xffu);
    apu_wr(0x1108, 0x3fu);
    apu_wr(0x111c, 0x7fu);
    apu_wr(0x1124, 0x1fffu);
    apu_wr(0x1138, 0x7ffu);
    apu_wr(0x1158, 0x20u);
    apu_wr(0x112c, 0);
    apu_wr(0x1130, 0x08000000u);
    apu_wr(0x1140, 0);
    apu_wr(0x1144, 0x08000000u);
    apu_wr(0x1150, 0);
    apu_wr(0x1154, 0x08000000u);

    apu_wr(0x1510, apu_rd(0x1510) & ~1u);
    apu_wr(0x1100, apu_rd(0x1100) & ~0xe0u);
    apu_wr(0x1100, apu_rd(0x1100) | 0x1007u);
    apu_wr(0x2000, apu_rd(0x2000) | 7u);

    for (int n = 0; n < 256; n++) ((volatile uint32_t *)(g_voices + n * 128))[0x7c / 4] = (uint32_t)n;
    apu_wr(0x202c, g_voices_p);
    apu_wr(0x2038, g_hrtf_t_p);
    apu_wr(0x203c, g_hrtf_c_p);
    apu_wr(0x2030, g_sge_p);
    apu_wr(0x2034, g_ssl_p);
    apu_wr(0x115c, g_notify_p);
    
	debugPrint("[3/7] APU reset OK (fectl=0x%08X fefse=0x%08X)\n",
           (unsigned)apu_rd(0x1100), (unsigned)apu_rd(0x20010));
    fe_write(0x2a4, 0xfffu);
    fe_write(0x2b0, 0xfffu);
    fe_write(0x2a0, 0xfffu);
    fe_write(0x2a8, 0xfffu);
    fe_write(0x2ac, 0xfffu);
    fe_write(0x804, 0x7ffu);
    fe_write(0x808, g_silence_p);
    for (uint32_t p = 0; p < SAMPLE_PAGES; p++) {
        fe_write(0x804, p);
        fe_write(0x808, g_samples_p + p * 0x1000u);
    }
    fe_write(0x2c0, 16u | (17u << 8) | (18u << 16) | (19u << 24));
    fe_write(0x280, 0);
    for (int bin = 0; bin < 32; bin++) fe_write(0x200u + 4u * (uint32_t)bin, 0);
    fe_settle();

    debugPrint("[4/7] FE setup done (timeouts=%d)\n", fe_timeouts);
    if (fe_timeouts > 0) return 0;

    // Start AC'97 silent stream so 48 kHz APU clock ticks on real hardware
	debugPrint("[4a/7] Calling XAudioInit...\n");
    XAudioInit(16, 2, silence_callback, NULL);
	int contig = ac97_rings_contiguous();
	debugPrint("[4b/7] XAudioInit OK (contig=%d)\n", contig);
    if (!contig) {
		ac97_own_rings();
	} else {
		// Prime 4 silence buffers before starting DMA so LVI != CIV
		for (int k = 0; k < 4; k++) {
			XAudioProvideSamples(g_silence, 4096, 0);
		}
	}
	debugPrint("[4c/7] Calling XAudioPlay...\n");
    XAudioPlay();
    debugPrint("[5/7] XAudioPlay OK\n");

    // Enable XGSCNT sample clock (auto-probe SECTL bits 3..4: 0x08 vs 0x18)
    uint32_t sectl_modes[2] = {0x08u, 0x18u};
    uint32_t delta = 0;
    for (int m = 0; m < 2; m++) {
        apu_wr(0x2000, (apu_rd(0x2000) & ~0x18u) | sectl_modes[m]);
        uint32_t t0 = apu_rd(0x200c);
        Sleep(40);
        delta = apu_rd(0x200c) - t0;
        if (delta > 100) {
            debugPrint("APU clock OK (SECTL=0x%02X, XGSCNT + %u in 40ms)\n",
                       (unsigned)(apu_rd(0x2000) & 0xffu), (unsigned)delta);
            break;
        }
    }
    if (delta <= 100) {
        debugPrint("WARN: XGSCNT did not advance (delta=%u)\n", (unsigned)delta);
    }

    // Allocate GP FIFO + 576-page scratch capture buffer (2.25 MB)
    uint32_t fifo_table_p = 0, fifo_p = 0, scratch_table_p = 0, scratch_p = 0;
    uint32_t *fifo_table = (uint32_t *)alloc_phys(0x1000, &fifo_table_p);
    uint32_t *scratch_table = (uint32_t *)alloc_phys((GP_SCRATCH_MAX_SGE + 1u) * 8u + 0x1000u, &scratch_table_p);
    uint8_t *fifo = (uint8_t *)alloc_aligned(0x2000, 0x1000, &fifo_p);
    uint32_t *scratch = (uint32_t *)alloc_phys(GP_SCRATCH_PAGES * 0x1000u, &scratch_p);
    if (!fifo_table || !scratch_table || !fifo || !scratch) {
        debugPrint("ERR: GP scratch allocation failed\n");
        return 0;
    }

    for (int p = 0; p < 2; p++) fifo_table[p * 2] = fifo_p + (uint32_t)p * 0x1000u;
    for (uint32_t e = 0; e <= GP_SCRATCH_MAX_SGE; e++) scratch_table[e * 2] = scratch_p + e * 0x1000u;

    const unsigned words = assemble_gp_dma_recorder(scratch);
    for (unsigned k = words; k < 0x800u; k++) scratch[k] = 0;
    g_gp_scratch = scratch;

    // Configure GP tables and release GP (RST 0 -> RST 1 -> FF10/FF14 -> RST 3)
    gp_reset(0);
    apu_wr(0x2044, fifo_table_p);
    apu_wr(0x3ff00, 0);
    apu_wr(0x3ff04, 0);
    apu_wr(0x20d8, 1);
    apu_wr(0x1148, 1);
    apu_wr(0x3024, 0);
    apu_wr(0x3028, 0x2000);
    for (uint32_t p = 0; p < 2; p++) { fe_write(0x1800, p); fe_write(0x1808, fifo_p + p * 0x1000u); }
    fe_write(0x1000, 0);
    fe_write(0x1004, 0x2000);
    fe_settle();
    apu_wr(0x2040, scratch_table_p);
    apu_wr(0x20d4, GP_SCRATCH_MAX_SGE);

    gp_reset(1);
    apu_wr(0x3ff10, 1);
    apu_wr(0x3ff14, 0xffu);
    for (uint32_t f = 0; f < 4; f++) apu_wr(0x302c + f * 0x10u, apu_rd(0x3024 + f * 0x10u));
    debugPrint("[6/7] Releasing GP...\n");
	gp_reset(3);

    Sleep(30);
    uint32_t mark = gp_x_rd(GP_MB_MARK);
    uint32_t f0 = gp_x_rd(GP_MB_TOTAL_FRAMES);
    Sleep(100);
    uint32_t f1 = gp_x_rd(GP_MB_TOTAL_FRAMES);
    debugPrint("GP boot: mark=0x%06X (%u words) frames/100ms=%u\n",
               (unsigned)mark, words, (unsigned)((f1 - f0) & 0xffffffu));
    if (mark != GP_MARK_SYMPHONY) {
        debugPrint("ERR: GP recorder did not boot!\n");
        return 0;
    }

    // 1-frame canary + 2x2 bisection (word4 vs word5, Page 0 vs Page 2, 0x4BE2 vs retail 0x59C2/0x59D2)
    uint32_t c0 = gp_run_canary(0x004be2u, 1u, 0u, GP_CAPTURE_BASE, 0x3fffffu, GP_CAPTURE_BASE);
    uint32_t s0_after = g_gp_scratch[0]; // untouched boot opcode is 0x0008F497
    if (canary_match(c0, &g_fmt2_msb_aligned)) {
        debugPrint("[7/7] DMA canary 0x4BE2 OK: raw=0x%08X -> %s\n",
                   (unsigned)c0, g_fmt2_msb_aligned ? "MSB [31:8]" : "LSB [23:0]");
        return 1;
    }

    uint32_t p0_w4   = gp_run_canary(0x004be2u, 1u,  0x0800u, 0u,              0x3fffffu, 0x0800u);
    uint32_t p0_w5   = gp_run_canary(0x004be2u, 1u,  0u,      0x0800u,         0x3fffffu, 0x0800u);
    uint32_t p0_59c2 = gp_run_canary(0x0059c2u, 32u, 0u,      0x0800u,         0x0007ffu, 0x0800u);
    uint32_t p2_59c2 = gp_run_canary(0x0059c2u, 32u, 0u,      GP_CAPTURE_BASE, 0x0007ffu, GP_CAPTURE_BASE);
    uint32_t p2_59d2 = gp_run_canary(0x0059d2u, 32u, 0u,      GP_CAPTURE_BASE, 0x0007ffu, GP_CAPTURE_BASE);

    debugPrint("Canary matrix (expect 0x594D5000 or 0x00594D50):\n");
    debugPrint("  s0=0x%08X p0_w4=0x%08X p0_w5=0x%08X\n",
               (unsigned)s0_after, (unsigned)p0_w4, (unsigned)p0_w5);
    debugPrint("  p0_59c2=0x%08X p2_59c2=0x%08X p2_59d2=0x%08X\n",
               (unsigned)p0_59c2, (unsigned)p2_59c2, (unsigned)p2_59d2);

    if (canary_match(p2_59c2, &g_fmt2_msb_aligned)) {
        g_dma_ctrl = 0x0059c2u;
        g_dma_wrap = 0x0007ffu;
        debugPrint("[7/7] Adopted retail 0x0059C2: raw=0x%08X -> %s\n",
                   (unsigned)p2_59c2, g_fmt2_msb_aligned ? "MSB [31:8]" : "LSB [23:0]");
        return 1;
    }

    debugPrint("ERR: No Page-2 DMA mode landed cleanly.\n");
    return 0;
}


static int gp_capture_frames(uint32_t num_frames)
{
    if (num_frames == 0 || num_frames > 3000u) return 0;
    while (gp_x_rd(GP_MB_ACTIVE) != 0) Sleep(1);

    gp_x_wr(GP_DMA_NODE + 0u, 0x004000u);
    gp_x_wr(GP_DMA_NODE + 1u, g_dma_ctrl);
    gp_x_wr(GP_DMA_NODE + 2u, GP_FRAME_WORDS); // 192 words = 6ch * 32 samples
    gp_x_wr(GP_DMA_NODE + 3u, 0x001400u);      // Mixbins 0..5
    gp_x_wr(GP_DMA_NODE + 4u, 0x000000u);
    gp_x_wr(GP_DMA_NODE + 5u, GP_CAPTURE_BASE);
    gp_x_wr(GP_DMA_NODE + 6u, g_dma_wrap);
    gp_x_wr(GP_MB_TARGET, num_frames);
    gp_x_wr(GP_MB_RECORDED, 0u);
    gp_x_wr(GP_MB_ACTIVE, 1u);

    for (int ms = 0; ms < 8000; ms++) {
        if (gp_x_rd(GP_MB_ACTIVE) == 0) return 1;
        Sleep(1);
    }
    debugPrint("ERR: GP capture timed out (recorded=%u/%u)\n",
               (unsigned)gp_x_rd(GP_MB_RECORDED), (unsigned)num_frames);
    return 0;
}

static void apu_quiesce(void)
{
    gp_reset(0);
    apu_wr(0x5fffc, 1);
    apu_wr(0x1004, 0);
    apu_wr(0x2000, apu_rd(0x2000) & ~0x18u);
}

static inline float gp_unpack_sample(uint32_t raw)
{
    int32_t s24 = g_fmt2_msb_aligned ? ((int32_t)raw >> 8) : (((int32_t)(raw << 8)) >> 8);
    return (float)s24 * (1.0f / 8388608.0f);
}