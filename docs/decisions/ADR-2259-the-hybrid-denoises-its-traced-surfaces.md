# ADR-2259: the hybrid denoises its traced surfaces; a denoise build lists OIDN's licence

- Status: Accepted (2026-11-28), eng/hybrid-rt-h5 (Hybrid RT H5.1–H5.3)
- Code: `pathtrace/hybrid_frame.{hpp,cpp}` (`denoiseHoldout`), `app/hybrid_cli.cpp` (`--pt-denoise`),
  `cmake/Install.cmake` (OIDN in THIRD-PARTY.md), `tools/rt_lab.py` (case 13's denoised arm, SSIM)
- Tests: `tests/unit/test_pathtrace_hybrid.cpp` (`[adr2259]`), lab case 13

## Decision

1. **The build.** OIDN 2.3.3 stays optional (ADR-353): `-DAVGEN_PATHTRACE_DENOISE=ON`, with
   `-DCPM_oidn_prebuilt_SOURCE=<dir>` pointing CPM at the prebuilt archive the coordinator fetched and verified. It is
   never committed and never copied into the tree. The default build is OFF, and both configurations are gated.
2. **Licences.** A build with OIDN lists OIDN's Apache-2.0 licence and its bundled oneTBB's in the generated
   THIRD-PARTY.md, and its preamble says the denoiser is dynamically linked.
3. **Packages.** A package build (`AVGEN_DEV_SOURCE_PATHS=OFF`) refuses OIDN for now. The dylibs are linked by an
   absolute rpath into the CPM cache, which a package cannot carry.
4. **The hybrid denoises before the hand-over** (`denoiseHoldout`).
   - The filter sees exactly what the traced frame will hold: each surface pixel's mean over the samples that hit,
     with its albedo and normal.
   - The raster's pixels (fewer than half the samples hit) are black, with black albedo and a zero normal. This keeps
     the filter from smearing a surface into the sky the raster draws.
   - Only surface radiance changes. Depth, ids, coverage, emission and roughness are untouched, and a test holds that.
   - `--pt-denoise` (or the project's `pathtrace.denoise`) asks for it. A build without OIDN refuses, with the
     configure flag in the message.
5. **Measured (lab case 13, 480x270, Cornell box):**
   - 16 spp denoised reaches SSIM 0.962 against 1,024 spp, against a bar of 0.95. Raw 16 spp is 0.648.
   - The whole denoised 16 spp job took 0.62 s at that size (0.13 s of it the render). OIDN runs on its CPU device, so
     the denoiser takes no GPU lock.
