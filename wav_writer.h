// Symphony Xbox Probe — 6-Channel Float32 WAV & Symphony-DAQ Bundle Writer
// Copyright (c) 2026 Will Bonnett (Synkronicity)

#pragma once

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include "apu_dma.h"
#define PROBE_VERSION "0.5.0"

static void write_u16_le(FILE *f, uint16_t v) { fwrite(&v, 2, 1, f); }
static void write_u32_le(FILE *f, uint32_t v) { fwrite(&v, 4, 1, f); }

static int ensure_dir(const char *path)
{
    if (CreateDirectoryA(path, NULL)) return 1;
    DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS) return 1;
    debugPrint("ERR: CreateDirectoryA('%s') failed (err=%lu)\n",
               path, (unsigned long)err);
    return 0;
}

static int write_capture_bundle(const char *root_dir, const char *test_name,
                                uint32_t num_frames, const char *notes)
{
    char dir_path[128], wav_path[160], json_path[160];
    snprintf(dir_path, sizeof(dir_path), "%s\\%s", root_dir, test_name);
    if (!ensure_dir(root_dir) || !ensure_dir(dir_path)) return 0;

    snprintf(wav_path, sizeof(wav_path), "%s\\source.wav", dir_path);
    snprintf(json_path, sizeof(json_path), "%s\\bundle.json", dir_path);

    FILE *wf = fopen(wav_path, "wb");
    if (!wf) {
        debugPrint("ERR: cannot open %s\n", wav_path);
        return 0;
    }

    const uint32_t total_samples = num_frames * 32u;
    const uint16_t channels = 6u;
    const uint32_t rate = 48000u;
    const uint16_t bits = 32u;
    const uint16_t block_align = channels * (bits / 8u);
    const uint32_t byte_rate = rate * block_align;
    const uint32_t data_bytes = total_samples * block_align;

    // RIFF/WAVE IEEE Float32 header
    fwrite("RIFF", 1, 4, wf);
    write_u32_le(wf, 36u + data_bytes);
    fwrite("WAVEfmt ", 1, 8, wf);
    write_u32_le(wf, 16u);
    write_u16_le(wf, 3u); // WAVE_FORMAT_IEEE_FLOAT
    write_u16_le(wf, channels);
    write_u32_le(wf, rate);
    write_u32_le(wf, byte_rate);
    write_u16_le(wf, block_align);
    write_u16_le(wf, bits);
    fwrite("data", 1, 4, wf);
    write_u32_le(wf, data_bytes);

    // Transpose each 192-word GP frame (6 contiguous 32-sample bins) to interleaved 6ch f32
    const volatile uint32_t *src = g_gp_scratch + (GP_CAPTURE_BASE / 4u);
    float frame_out[32 * 6];
    float peak[6] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};

    for (uint32_t fr = 0; fr < num_frames; fr++) {
        const volatile uint32_t *blk = src + (size_t)fr * GP_FRAME_WORDS;
        for (uint32_t s = 0; s < 32u; s++) {
            for (uint32_t ch = 0; ch < 6u; ch++) {
                float val = gp_unpack_sample(blk[ch * 32u + s]);
                frame_out[s * 6u + ch] = val;
                float av = val < 0.0f ? -val : val;
                if (av > peak[ch]) peak[ch] = av;
            }
        }
        fwrite(frame_out, sizeof(float), 32 * 6, wf);
    }
    fclose(wf);

    FILE *jf = fopen(json_path, "w");
    if (jf) {
        fprintf(jf,
                "{\n"
                "  \"schema\": \"symphony-daq/1\",\n"
                "  \"producer\": \"symphony-xbox-probe\",\n"
                "  \"build_id\": \"" PROBE_VERSION "\",\n"
                "  \"test\": \"%s\",\n"
                "  \"source\": { \"rate\": 48000, \"channels\": 6, \"bits\": 32, \"layout\": \"ac3_6ch\" },\n"
                "  \"frames_32\": %u,\n"
                "  \"notes\": \"%s\"\n"
                "}\n",
                test_name, (unsigned)num_frames, notes);
        fclose(jf);
    }

    // Integer fixed-point formatting (nxdk debugPrint omits %f support)
    int pk_m[6];
    for (int ch = 0; ch < 6; ch++) {
        pk_m[ch] = (int)(peak[ch] * 1000.0f + 0.5f);
    }
    debugPrint("\n   pk[FL=%d.%03d FC=%d.%03d FR=%d.%03d BL=%d.%03d BR=%d.%03d LFE=%d.%03d] ",
               pk_m[0] / 1000, pk_m[0] % 1000,
               pk_m[1] / 1000, pk_m[1] % 1000,
               pk_m[2] / 1000, pk_m[2] % 1000,
               pk_m[3] / 1000, pk_m[3] % 1000,
               pk_m[4] / 1000, pk_m[4] % 1000,
               pk_m[5] / 1000, pk_m[5] % 1000);
    return 1;
}