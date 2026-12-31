# RetroArch PS3 Unified Edition (`SSNE10001`)

**RetroArch PS3 Unified Edition** is a PlayStation 3–specialized, **3-core unified RetroArch 1.22.2** distribution built entirely with the open-source **PSL1GHT (`ps3dev`)** toolchain and the open-source **`rsx-cgc`** shader compiler (Title ID: `SSNE10001`, compatible with both **CFW** and **PS3HEN**).

Rather than a generic console port, this build is engineered end-to-end for the PlayStation 3's **Cell Broadband Engine (3.2 GHz in-order PPU + 6×SPU + AltiVec VMX)**, **256 MiB XDR main RAM**, and **256 MiB RSX GDDR3 VRAM**—combining low-level memory, audio, input, and RSX driver breakthroughs with three deeply optimized arcade cores to deliver full-speed 60 FPS gameplay on stock PS3 clocks without sacrificing stability or visual fidelity.

> **[Download the Latest PKG Release](https://github.com/liujiny/retroarch-ps3-unified/releases/latest)**

---

## 1. Unified 3-Core Architecture

A single `SSNE10001` package bundles three PS3-tuned arcade cores linked against the same hardened RetroArch PS3 frontend, with automatic per-ROM `.self` history tracking and seamless cross-core switching:

| Bundled Core (`.self`) | Source Repository | Key Highlights |
| :--- | :--- | :--- |
| **`fbneo_cv1k_libretro_psl1ght.self`** | [liujiny/fbneo-libretro-ps3](https://github.com/liujiny/fbneo-libretro-ps3) | **Cave CV1000 Dedicated Core**: Universal SH-3 PPC64 dynamic recompiler covering all 32 CV1000 drivers in one core, **5×SPU asynchronous double-buffered EPIC12** rendering, **6th-SPU YMZ770 audio offloading**, and a 960 KiB RSX Flash 9-word M2MF DMA cache. |
| **`fbneo_libretro_psl1ght.self`** | [liujiny/fbneo-libretro-ps3](https://github.com/liujiny/fbneo-libretro-ps3) | **FinalBurn Neo Main Core**: Full RSX VRAM residency for PGM2 (`kov3`, `kof98umh`, `orleg2`, `kov2nl`, `ddpdojt`) with ARM9 static recompilation / fast Thumb loop; Namco NB1/NB2 (`nebulray`, `machbrkr`) boot OOM fixes & row-band speedups; full-speed Cell PPU optimizations and big-endian fixes across Midway T/W-Unit & DCS2K, Sega System 16B/18/32, Taito F3 / TC0480SCP / TC0100SCN, Eolith E1-32XS, Kaneko SKNS, DECO MLC/32/156, CPS3, Psikyo SH-2, Toaplan 1, and Metro i4x00. |
| **`mame2003_plus_libretro_psl1ght.self`** | [liujiny/mame2003-plus-libretro-ps3](https://github.com/liujiny/mame2003-plus-libretro-ps3) | **MAME 2003-Plus Enhanced Core**: Live LV2 memory-aware XDR-first / RSX VRAM fallback ROM caching; full-speed Taito F3 (`ktiger2`, `tcobra2`, etc.) with 6 split L1i-resident scanline kernels, single-alpha specialization, and savestate palette self-healing; ES5505/ES5506, Irem M-92, NeoGeo, PsikyoSH, Data East DECO16/32 (`tattass` 14 MHz ARM2 fix & `thndzone` speedup), Raiden II, per-frame input caching, and 20+ big-endian GFX/audio/boot fixes. |

---

## 2. Key Improvements & Technical Advancements

### Cell PPU Low-Level Performance & Memory Engineering
- **Global Cell PPU AltiVec `memcpy` / `memmove` / `memset` Override (`libretro-common/memmap/ps3_mem.c`)**
  - PSL1GHT's default newlib `libc` falls back to byte-by-byte loops whenever either address is not 8-byte aligned, and otherwise copies only 8 scalar bytes at a time without prefetching.
  - This build ships a clean-room AltiVec replacement linked ahead of `libc` for the frontend and all 3 cores: 16B-aligned destinations with **128B full cache-line unrolling (8×`lvx`/`stvx`)**, arbitrary unaligned source assembly via **`lvsl` + `vperm`**, `+512 B` `dcbt` read-ahead prefetching, and **zero `dcbz` instructions** so it is 100% safe for uncached write-combined RSX VRAM.
- **+28 MiB Free XDR RAM & Zero-Extra-XDR `GCM_LOCATION_CELL` Frame Texture Pool (`gfx/drivers/rsx_gfx.c`)**
  - Shrunk `rsxInit()`'s oversized 32 MiB `HOST_SIZE` down to **4 MiB**, immediately reclaiming **28 MiB of XDR main memory** for large arcade ROMs and recompilers.
  - Repurposed the idle `[1 MiB, 3 MiB)` mapped region inside `host_addr` as a **2 MiB (`4 × 512 KiB`) `GCM_LOCATION_CELL` ring pool** for arcade game frame textures. PPU writes stay in fast cached XDR (128B compact row copy + `dcbst` + `sync`) while RSX samples directly over FlexIO—eliminating uncached VRAM write stalls and freeing additional local GDDR3 VRAM. Menu textures and oversized frames (`> 512 KiB`) fall back seamlessly to `GCM_LOCATION_RSX`.
- **75.6% Smaller Frontend TOC & Strict Binary Quality Gates**
  - Separate `sinc_resampler.o` compilation (`-DRARCH_SINC_OBJECT`) plus `-mno-sum-in-toc -fno-data-sections -fno-merge-constants -Wl,--no-toc-sort` keeps `.toc1`/`.got` well within ELF64 limits even when statically linking full FinalBurn Neo and MAME 2003-Plus archives.

### RSX Graphics Stability, Bandwidth Optimization & Built-In CRT Shaders
- **Zero Per-Frame Shader Self-Modification Races (RSX Overclock–Safe)**
  - Eliminated per-frame subchannel-3 `rsxInlineTransfer()` fragment-program constant patching that caused intermittent RSX channel hangs ("audio-only black screen") on reloads and overclocked RSX GPUs.
  - All 4 built-in CRT shaders cache `(tex_w, tex_h, out_w, out_h, is_vert)` and patch VRAM microcode via CPU (`rsx_patch_fp_const_cpu()`) only when geometry or rotation actually changes, guarded by `rsx_wait_rsx_idle()` and `eieio`/`sync` barriers.
- **Rock-Solid Flip Pacing, Core Switching & Aspect Ratio Safety**
  - Hardware display flips are locked to `GCM_FLIP_VSYNC` with strict anti-stacking guards and clean `ps3_rsx_drain_before_exitspawn()` + recursive RSX context locking across `Close Content` and cross-core `exitspawn` transitions.
  - Signed-coordinate clamped viewports/scissors (`rsx_apply_clamped_viewport()`) prevent unsigned underflow GPU hangs when rapidly cycling aspect ratios; `rsx_vertex_t` is compacted from 128 B to 32 B (**-75% vertex VRAM**).
- **128B-Aligned Compact Row Uploads & Dirty-Mask On-Demand Clears**
  - `rsx_load_texture_data()` strips off-screen padding from padded core framebuffers (e.g., Taito F3's `1,792 B` pitch compacted to `1,280 B`), cutting ~29% wasted upload bandwidth.
  - A per-surface `surface_dirty_mask` skips redundant full-screen `rsx_clear_surface()` calls once both display buffers are clean during steady gameplay (automatically re-arming for menus, OSD messages, FPS counters, overlays, widgets, and viewport/rotation changes), and removes redundant per-frame `GCM_CLEAR_Z` calls when depth testing is disabled.
- **4 Built-In Rotation-Aware FP16 (`half3`) RSX CRT Shaders**
  - Compiled via open-source `rsx-cgc` and selectable live from the Quick Menu or **Settings → Video → RSX CRT Filter**:
    - **`zfast-crt (Sharp)`** — single-tap Quilez sharp-bilinear subpixel warp
    - **`crt-gdv-mini (Dynamic)`** — 2-tap brightness-adaptive Gaussian scanlines
    - **`fakelottes (Shadow Mask)`** — 3-tap staggered arcade RGB shadow mask with soft bloom
    - **`crt-easymode`** — crisp scanlines and RGB aperture mask
  - All four shaders automatically orient scanlines and masks for **90° / 270° vertical (TATE) arcade games**.

### Anti-Crackle Audio & Zero-Waste Input
- **Smooth Underrun Fade-Out, Reprime Hysteresis & 64-Frame Crossfade-In (`audio/drivers/ps3_audio.c`)**
  - Replaces abrupt `memset(..., 0)` underrun dropouts with exponential decay (`× 0.97f` with denormal flush), a 2-block (~10.7 ms) reprime hysteresis (bounded by patience counter), and a 64-frame linear crossfade-in on recovery to suppress pops and crackles during transient load spikes.
  - Defaults PS3 resampling to **`AUDIO_RESAMPLER_CC`** (`configuration.c`) alongside AltiVec `s16_to_float` / `float_to_s16` sample conversion.
- **Fast-Return Input Path (`input/drivers/ps3_input.c` & Core Bitmask Caching)**
  - Skips full USB keyboard polling/diffing and returns immediately when no USB keyboard is connected (`kb_any_connected`).
  - MAME 2003-Plus caches per-port `RETRO_DEVICE_ID_JOYPAD_MASK` bitmasks and analog axes once per frame, eliminating hundreds of redundant `input_cb` / `strcmp` calls every VBLANK.

### Modern PS3 Quality-of-Life Features
- **Native Read-Only NTFS / exFAT USB Drives**: Supports >4 GiB files and external ROM libraries with cold-boot spin-up retry and automatic on-demand remounting; automatically unmounts NTFS caches when launching internal-HDD ROMs to preserve XDR headroom.
- **Live In-Game XMB / Ozone Switching**: Switch between XMB and Ozone directly from the Quick Menu without restarting the running core, with override-safe setting persistence (`config_keep_past_overrides`).
- **Full-Screen RSX GPU Screenshots**: `rsx_read_viewport()` captures the final composited output including CRT shaders, overlays, and menus.
- **Lightweight Bilingual UI (EN / ZH-CN)**: Trims unused language blobs (`HAVE_PS3_LANG_CHS_ONLY`) for lower RAM footprint while keeping multiMAN return support and Salamander missing-core fallback.

---

## 3. Installation & Quick Start

1. **Download**: Grab the latest `SSNE10001_RetroArch_Unified_*.pkg` from [Releases](https://github.com/liujiny/retroarch-ps3-unified/releases/latest).
2. **Install on PS3 (CFW / PS3HEN)**: Copy the `.pkg` to a USB drive or `/dev_hdd0/packages/` via FTP and install via **Package Manager** (installing over previous releases preserves your saves, playlists, and configuration).
3. **Add ROMs**: Place your legally dumped arcade `.zip` ROMs (no ROMs or BIOS files are included) on internal HDD (`/dev_hdd0/ROMS/`, `/dev_hdd0/mameroms/`, etc.) or an external **FAT32 / NTFS / exFAT** USB drive.
4. **In-Game Shortcuts**:
   - Press **`L3 + R3`** to open the Quick Menu.
   - Switch built-in CRT shaders live under **Quick Menu** or **Settings → Video → RSX CRT Filter**.
   - Switch between **XMB** and **Ozone** live from **Quick Menu → Menu Driver**.

---

## 4. Source Repositories & Build Pipeline

This unified distribution is built from three companion repositories:
- **Frontend & Unified Packaging**: [`liujiny/retroarch-ps3-unified`](https://github.com/liujiny/retroarch-ps3-unified) (this repository)
- **FinalBurn Neo (CV1K & Main Cores)**: [`liujiny/fbneo-libretro-ps3`](https://github.com/liujiny/fbneo-libretro-ps3)
- **MAME 2003-Plus**: [`liujiny/mame2003-plus-libretro-ps3`](https://github.com/liujiny/mame2003-plus-libretro-ps3)

Builds are compiled inside an open-source **`ps3dev` / `PSL1GHT`** Docker environment (`ppu-gcc 13.2.0`, `spu-gcc`, `rsx-cgc`). All 9 RSXS shaders, USB drive libraries, ~198 parallel frontend translation units, Salamander `EBOOT.BIN`, and the 3 core `.self` binaries pass automated link/symbol/zero-probe/AltiVec verification gates before packaging into `UP0001-SSNE10001_00-0000000000000001`.

---

## 5. Acknowledgements & Credits

This project stands on the shoulders of many outstanding open-source projects and PS3 homebrew developers. Sincere thanks to:

- **[RetroArch / libretro](https://github.com/libretro/RetroArch)** — for the libretro architecture, XMB/Ozone menu drivers, and the foundational PSL1GHT port.
- **[RetroRSX (`HunterBowTen/retroarch-ps3`)](https://github.com/HunterBowTen/retroarch-ps3)** — for invaluable PS3 PSL1GHT engineering references and ported fixes, including RSX stability and synchronization improvements, TOC reduction flags, `libco` `r2` context fixes, live XMB/Ozone hot-switching, override-safe config persistence, RSX GPU screenshots, the read-only USB drive hook architecture, and built-in CRT filter UX.
- **[TEE IIW CUBE PS3 (`TheErsysEnding/TEE-IIW-CUBE-PS3`)](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3)** & **[HarissaCube (`kernel64/HarissaCube`)](https://github.com/kernel64/HarissaCube)** — whose PS3 low-level techniques (`ps3_mem.cpp` and `ps3_audio.cpp`) inspired our clean-room Cell PPU AltiVec unaligned `memcpy`/`memmove`/`memset` implementation (safe for uncached RSX VRAM) and smooth audio underrun fade-out/fade-in anti-crackle logic.
- **[ps3dev / PSL1GHT](https://github.com/ps3dev/PSL1GHT)** & **[ps3toolchain](https://github.com/ps3dev/ps3toolchain)** — for the open-source PPU/SPU toolchain, `libgcm_sys`, `librsx`, and `rsx-cgc` shader compiler.
- **[FinalBurn Neo (`finalburnneo/FBNeo`)](https://github.com/finalburnneo/FBNeo)** — for the premier arcade emulation core and continuous upstream big-endian fixes.
- **[MAME 2003-Plus (`libretro/mame2003-plus-libretro`)](https://github.com/libretro/mame2003-plus-libretro)** — for maintaining a fast, classic, high-compatibility arcade core.
- **[ManaGunZ (`Zarh/ManaGunZ`)](https://github.com/Zarh/ManaGunZ)**, **[Estwald (`Estwald/libntfs_ext`)](https://github.com/Estwald/libntfs_ext)** & **[ChaN (`FatFs`)](http://elm-chan.org/fsw/ff/)** — for read-only NTFS and exFAT USB storage support on PS3.
- **Original CRT Shader Authors** — **Greg Hogan (`SoltanGris42`)** (`zfast-crt`), **`guest.r`** (`crt-gdv-mini` / `crt-guest-advanced`), **Timothy Lottes** (`fakelottes`), and **EasyMode** (`crt-easymode`).
- **Community Hardware Testers** — for extensive real-PS3 testing (CFW, PS3HEN, and overclocked RSX setups) across dozens of arcade boards and detailed bug/performance reports.

---

## License

RetroArch PS3 Unified Edition is licensed under the **GNU General Public License v3.0 (GPL-3.0)** — see [`COPYING`](COPYING). Bundled cores and third-party components (FinalBurn Neo, MAME 2003-Plus, FatFs, `libntfs_ext`, and CRT shaders) retain their respective licenses.
