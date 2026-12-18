# HelixSR BYOF (Bring Your Own File) for ViceFX on PS5

This directory contains the open-source tooling and build instructions for running **NVIDIA DLSS Model E** (via [HelixSR](https://github.com/lonewolf0622/HelixSR)) in ViceFX on a jailbroken PS5 **without embedding any proprietary weights, shaders, or DLLs in the repository or in the PS5 payload ELF**.

## How BYOF works

1. The compiled PS5 payload (`vicefx-helixsr-byof.elf`) contains **zero** DLSS weights and **zero** HelixSR shaders.
2. On your PC, you prepare your own local HelixSR 3.4.1 `--vulkan` build (from your own NVIDIA DLSS 310.7.0 DLL) and pack one or more resolution bundles (`HXPS5B01`, `.hxbin`) using [`pack_hxbin.py`](pack_hxbin.py).
3. Copy your `.hxbin` file(s) to `/data/helixsr/` on your PS5:
   - `/data/helixsr/model-e-1920x1080-2560x1440.hxbin` (1080p → 1440p)
   - `/data/helixsr/model-e-1280x720-2560x1440.hxbin` (720p → 1440p)
   - `/data/helixsr/model-e-1920x1080-3840x2160.hxbin` (1080p → 4K)
   - `/data/helixsr/model-e-1280x720-3840x2160.hxbin` (720p → 4K)
4. Launch the payload, open the in-game ViceFX menu (`L1 + R1 + touchpad`), go to **Upscaling**, select **`HELIXSR E`** and set **Game TAA** to **`SKIP`**.

At startup, ViceFX probes `/data/helixsr/` (reading only the 88-byte header of each present `.hxbin` file) and reserves VRAM only for the resolution pairs you actually installed. Missing pairs safely fall back to `GAME TAA`.

## Building the clean BYOF PS5 ELF

From WSL (after setting up the PS5 toolchain per `BUILD.md`):

```bash
bash toolchain/fsr4/build-helixsr-byof-wsl.sh
```

This builds `native/one/vicefx-helixsr-byof.elf` with:
- `G6_FSR4_F4=1 G6_HELIXSR_BYOF=1 G6_HELIXSR_BYOF_ONLY=1 G6_FSR4_FG=1 NODLL=1`
- Zero embedded DLSS/HelixSR/FSR4/Lossless binaries.

If you also have upstream FSR4 `native/m3b3/fsr4/fsr4_f4_data.h` generated locally, set `G6_HELIXSR_BYOF_ONLY=0` to build a combined payload with `FSR4-SOLIZ`, `FSR4`, and `HELIXSR E` (BYOF) side by side.

## Packing your own `.hxbin` bundle

```bash
python3 tools/helixsr-byof/pack_hxbin.py <local-capture-dir> -o <out-dir>
python3 tools/helixsr-byof/pack_hxbin.py --verify <out-dir>/model-e-1920x1080-2560x1440.hxbin
```

Never commit `.hxbin` files, `helixsr.dll`, weights, or SPIR-V shaders — they are gitignored and local-only.
