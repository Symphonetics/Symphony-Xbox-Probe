// Symphony Xbox Probe — Hardware-Verified MCPX APU Acquisition Suite
// Copyright (c) 2026 Will Bonnett (Synkronicity)

#include <hal/debug.h>
#include <hal/video.h>
#include <hal/xbox.h>
#include <nxdk/mount.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include "apu_dma.h"
#include "wav_writer.h"

#define PROBE_ROOT "E:\\symphony-probe"

static void build_test_waveforms(void)
{
    const double two_pi = 6.28318530717958647692;

    // 1. Exact coherent 997.000 Hz sine @ 48 kHz (997 integer cycles in 48,000 samples)
    //    Peak = 0.7071 * 32767 = 23170 (-3.01 dBFS)
    int16_t *sine997 = (int16_t *)(g_samples + SRC_SINE997_OFF);
    for (uint32_t i = 0; i < SRC_SINE997_SAMPLES; i++) {
        double v = sin(two_pi * 997.0 * (double)i / 48000.0) * 23170.0;
        sine997[i] = (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
    }

    // 2. Single-sample Dirac impulse at index 0 of 4096-sample loop (+0.5 FS = 0x4000)
    int16_t *imp = (int16_t *)(g_samples + SRC_IMPULSE_OFF);
    memset(imp, 0, SRC_IMPULSE_SAMPLES * sizeof(int16_t));
    imp[0] = 0x4000;

    // 3. Exact coherent 5987.000 Hz sine @ 48 kHz (5987 integer cycles in 48,000 samples)
    //    High-frequency non-power-of-2 tone for fingerprinting the MCPX resampler kernel.
    int16_t *sine5987 = (int16_t *)(g_samples + SRC_SINE5987_OFF);
    for (uint32_t i = 0; i < SRC_SINE5987_SAMPLES; i++) {
        double v = sin(two_pi * 5987.0 * (double)i / 48000.0) * 23170.0;
        sine5987[i] = (int16_t)(v >= 0.0 ? v + 0.5 : v - 0.5);
    }
}

static void run_t01_997hz_fl(void)
{
    debugPrint("[1/6] t01_997hz_fl (997Hz -3dBFS -> FL)... ");
    apu_voice_t v = voice_new_mono(SRC_SINE997_OFF, SRC_SINE997_SAMPLES);
    voice_vol_route(&v, 0, 0);
    voice_bin_route(&v, 0, 0);
    int h = voice_start(&v);
    Sleep(50);
    int ok = gp_capture_frames(1500);
    voice_stop(h);
    Sleep(20);
    if (ok && write_capture_bundle(PROBE_ROOT, "t01_997hz_fl", 1500, "997 Hz -3dBFS coherent sine on mixbin 0 (FL)"))
        debugPrint("OK\n");
    else
        debugPrint("FAIL\n");
}

static void run_t02_chan_id_6ch(void)
{
    debugPrint("[2/6] t02_chan_id_6ch (6ch sequential ID)... ");
    apu_voice_t v = voice_new_mono(SRC_SINE997_OFF, SRC_SINE997_SAMPLES);
    gp_x_wr(GP_DMA_NODE + 0u, 0x004000u);
    gp_x_wr(GP_DMA_NODE + 1u, g_dma_ctrl);
    gp_x_wr(GP_DMA_NODE + 2u, GP_FRAME_WORDS);
    gp_x_wr(GP_DMA_NODE + 3u, 0x001400u);
    gp_x_wr(GP_DMA_NODE + 4u, 0x000000u);
    gp_x_wr(GP_DMA_NODE + 5u, GP_CAPTURE_BASE);
    gp_x_wr(GP_DMA_NODE + 6u, g_dma_wrap);
    gp_x_wr(GP_MB_TARGET, 1500u);
    gp_x_wr(GP_MB_RECORDED, 0u);
    gp_x_wr(GP_MB_ACTIVE, 1u);

    int timed_out = 0;
    for (int ch = 0; ch < 6; ch++) {
        apu_voice_t vc = v;
        voice_vol_route(&vc, 0, 0);
        voice_bin_route(&vc, 0, ch);
        int h = voice_start(&vc);
        uint32_t target = (uint32_t)(ch + 1) * 250u;
        int ms = 0;
        while (gp_x_rd(GP_MB_ACTIVE) != 0 && gp_x_rd(GP_MB_RECORDED) < target && ms < 3000) {
            Sleep(1);
            ms++;
        }
        voice_stop(h);
        if (ms >= 3000) { timed_out = 1; break; }
    }
    int ms = 0;
    while (!timed_out && gp_x_rd(GP_MB_ACTIVE) != 0 && ms < 2000) { Sleep(1); ms++; }
    if (timed_out || ms >= 2000) {
        debugPrint("TIMEOUT (rec=%u/1500) FAIL\n", (unsigned)gp_x_rd(GP_MB_RECORDED));
        return;
    }
    Sleep(20);
    if (write_capture_bundle(PROBE_ROOT, "t02_chan_id_6ch", 1500, "997 Hz stepped sequentially across mixbins 0..5"))
        debugPrint("OK\n");
    else
        debugPrint("FAIL\n");
}


static void run_t03_impulse_6ch(void)
{
    debugPrint("[3/6] t03_impulse_6ch (Dirac + 1.5dB steps)... ");
    static const uint32_t atts[6] = {0x000u, 0x060u, 0x0C0u, 0x120u, 0x180u, 0x1E0u};
    apu_voice_t v = voice_new_mono(SRC_IMPULSE_OFF, SRC_IMPULSE_SAMPLES);
    for (int ch = 0; ch < 6; ch++) {
        voice_vol_route(&v, ch, atts[ch]);
        voice_bin_route(&v, ch, ch);
    }
    int h = voice_start(&v);
    Sleep(20);
    int ok = gp_capture_frames(256);
    voice_stop(h);
    Sleep(20);
    if (ok && write_capture_bundle(PROBE_ROOT, "t03_impulse_6ch", 256, "Dirac impulse routed to mixbins 0..5 with 1.5dB stepped attenuation"))
        debugPrint("OK\n");
    else
        debugPrint("FAIL\n");
}

static void run_t04_pitch_resample(void)
{
    debugPrint("[4/6] t04_pitch_resample (+4096 FL, -4096 FR)... ");
    apu_voice_t v_hi = voice_new_mono(SRC_SINE997_OFF, SRC_SINE997_SAMPLES);
    v_hi.pitch = 4096;
    voice_vol_route(&v_hi, 0, 0);
    voice_bin_route(&v_hi, 0, 0);

    apu_voice_t v_lo = voice_new_mono(SRC_SINE997_OFF, SRC_SINE997_SAMPLES);
    v_lo.pitch = -4096;
    voice_vol_route(&v_lo, 0, 0);
    voice_bin_route(&v_lo, 0, 2);

    int h1 = voice_start(&v_hi);
    int h2 = voice_start(&v_lo);
    Sleep(50);
    int ok = gp_capture_frames(1500);
    voice_stop(h1);
    voice_stop(h2);
    Sleep(20);
    if (ok && write_capture_bundle(PROBE_ROOT, "t04_pitch_resample", 1500, "997 Hz pitched +4096 (FL) and -4096 (FR)"))
        debugPrint("OK\n");
    else
        debugPrint("FAIL\n");
}

static void run_t05_frac_pitch_up(void)
{
    debugPrint("[5/6] t05_frac_pitch_up (5987Hz +1337 -> FL)... ");
    apu_voice_t v = voice_new_mono(SRC_SINE5987_OFF, SRC_SINE5987_SAMPLES);
    v.pitch = 1337; // 2^(1337/4096) ~= 1.25389x -> ~7507.1 Hz
    voice_vol_route(&v, 0, 0);
    voice_bin_route(&v, 0, 0);
    int h = voice_start(&v);
    Sleep(50);
    int ok = gp_capture_frames(1500);
    voice_stop(h);
    Sleep(20);
    if (ok && write_capture_bundle(PROBE_ROOT, "t05_frac_pitch_up", 1500, "5987 Hz -3dBFS fractional pitch +1337 on FL (~7507.1 Hz)"))
        debugPrint("OK\n");
    else
        debugPrint("FAIL\n");
}

static void run_t06_frac_pitch_dn(void)
{
    debugPrint("[6/6] t06_frac_pitch_dn (5987Hz -1337 -> FL)... ");
    apu_voice_t v = voice_new_mono(SRC_SINE5987_OFF, SRC_SINE5987_SAMPLES);
    v.pitch = -1337; // 2^(-1337/4096) ~= 0.79752x -> ~4774.7 Hz
    voice_vol_route(&v, 0, 0);
    voice_bin_route(&v, 0, 0);
    int h = voice_start(&v);
    Sleep(50);
    int ok = gp_capture_frames(1500);
    voice_stop(h);
    Sleep(20);
    if (ok && write_capture_bundle(PROBE_ROOT, "t06_frac_pitch_dn", 1500, "5987 Hz -3dBFS fractional pitch -1337 on FL (~4774.7 Hz)"))
        debugPrint("OK\n");
    else
        debugPrint("FAIL\n");
}

int main(void)
{
    XVideoSetMode(640, 480, 32, REFRESH_DEFAULT);
    debugPrint("================================================\n");
    debugPrint(" Symphony Xbox Probe v" PROBE_VERSION " (GP DMA Recorder)\n");
    debugPrint("================================================\n");

    debugPrint("[0/7] Mounting E:...\n");
    if (!nxIsDriveMounted('E')) {
        int mounted = nxMountDrive('E', "\\Device\\Harddisk0\\Partition1\\");
		debugPrint("[0/7] nxMountDrive('E') -> %d\n", mounted);
    }
	
	if (!ensure_dir(PROBE_ROOT)) {
    debugPrint("ERR: Could not create %s. Halting.\n", PROBE_ROOT);
    while (1) Sleep(1000);
    }

    if (!apu_dma_init()) {
        debugPrint("Init failed. Halting.\n");
        while (1) Sleep(1000);
    }

    debugPrint("Generating coherent 48 kHz test waveforms...\n");
    build_test_waveforms();

    run_t01_997hz_fl();
    run_t02_chan_id_6ch();
    run_t03_impulse_6ch();
    run_t04_pitch_resample();
    run_t05_frac_pitch_up();
    run_t06_frac_pitch_dn();

    debugPrint("\nAll 6 tests complete! Bundles written to %s\n", PROBE_ROOT);
    debugPrint("Rebooting to dashboard in 10s for FTP...\n");
	Sleep(10000);
	apu_quiesce();
	XReboot();
	return 0;
}