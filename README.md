# Symphony Xbox Probe (`v0.5.0`)

A bare-metal Original Xbox hardware benchmark for the MCPX Audio Processing Unit (APU). It drives deterministic 48 kHz test signals through the Voice Processor (VP), captures the raw 24-bit mixbin output directly from the Global Processor (GP) into RAM via DMA, and writes lossless 6-channel Float32 WAV bundles (`source.wav` + `bundle.json`) to `E:\symphony-probe\`.

No optical cables, capture cards, or DACs are required. Every capture is bit-exact straight out of MCPX silicon (or an emulator's APU).

## What It Tests

| Bundle | Test | What It Verifies |
| :--- | :--- | :--- |
| `t01_997hz_fl` | 997 Hz `-3.01 dBFS` coherent sine → Mixbin 0 (FL) | Unity gain law, 16-bit SINAD/ENOB, DMA frame continuity |
| `t02_chan_id_6ch` | 997 Hz stepped across Mixbins `0..5` | 6-channel routing order (`FL, FC, FR, BL, BR, LFE`) & isolation |
| `t03_impulse_6ch` | Single-sample Dirac impulse + `1.5 dB` steps | VP attenuation ladder accuracy & impulse alignment |
| `t04_pitch_resample` | 997 Hz pitched `+4096` (2x) and `-4096` (0.5x) | Octave pitch scaling & resampler artifacts |
| `t05_frac_pitch_up` | 5987 Hz pitched `+1337` (~7507 Hz) | Fractional upward resampler kernel & imaging spurs |
| `t06_frac_pitch_dn` | 5987 Hz pitched `-1337` (~4775 Hz) | Fractional downward resampler kernel & imaging spurs |

## Quickstart (Retail Softmodded / Hardmodded Xbox)

### 1. Download
Download the latest release (`default.xbe`) from the **Releases** page.

### 2. Copy to Your Xbox via FTP
1. Boot your Xbox into your dashboard (UnleashX, XBMC4Gamers, etc.) and note its IP address.
2. Connect from your PC with an FTP client (such as FileZilla or WinSCP) using your dashboard's FTP credentials (commonly `xbox` / `xbox`, port `21`).
3. Create a folder at `E:\Apps\Symphony-Xbox-Probe\` and upload `default.xbe` into it.

### 3. Run the Probe
1. On your Xbox, launch **Symphony Xbox Probe** from your Apps menu.
2. The probe runs automatically (~15 seconds total). You will see `[0/7]` through `[7/7]` hardware bring-up checks, followed by `[1/6]` through `[6/6]` test completions with peak readouts.
3. When all 6 tests finish, the console waits 10 seconds and automatically reboots back to your dashboard.

### 4. Pull Your Results
1. Reconnect to your Xbox via FTP.
2. Download the entire `E:\symphony-probe\` folder to your PC (for example, `C:\symphony-probe-results\`).
3. You should see 6 subfolders (`t01_997hz_fl` through `t06_frac_pitch_dn`), each containing `source.wav` and `bundle.json`.
4. Analyze the bundles with **Symphony-DAQ** (see the Symphony-DAQ README).

## Running on an Emulator (Xemu / Emusyne)

Package `default.xbe` into an Xbox ISO (`.xiso` / `.iso` via `extract-xiso`), boot it in your emulator, and extract `E:\symphony-probe\` from the emulator's virtual HDD image (or run the same XBE from your emulated dashboard) to compare emulator output directly against retail silicon.

## Building from Source (Linux / WSL2 + `nxdk`)

```bash
eval "$(/path/to/nxdk/bin/activate -s)"
make clean && make -j"$(nproc)"
