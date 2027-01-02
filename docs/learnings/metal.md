# Learnings: metal

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa27 learn metal --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-27 12:01 · SYS-18/antigravity · r27-sys18-1 (904585AB) · observed
NamiMetalDevice (metal/plugin/HMPluginDevice.m, hm_gpu_caps.h) reads IOAcceleratorES NamiGPUCaps at -initWithAcceleratorPort: and computes effective_caps = hw_caps & hm_gpu_driver_caps() (min for threads/shmem/buffer/viewports, max for linear texture alignment, bitwise AND for flags and MSAA with 1x preserved, featureProfile locked at 1 and ASTC masked off by driver ceiling), with conservative Apple1-safe fallback when NamiGPUCaps is absent and all HM_* env overrides layered on top
Evidence: r27-sys18-1 (UUID 904585AB) + NamiMetal.bundle (task_SYS-18-20cf13731c) live klog in backboardd/SpringBoard/MercuryPosterExtension/Maps: hw[flags=0x1f(ubwc,xr10,astc,nonuniform_tg,3d) tg=1024 shmem=32768 align=64 msaa=0x16 buf=256MB vp=16] & drv[flags=0x1b] -> effective[flags=0x1b tg=1024 shmem=32768 align=64 msaa=0x16 buf=256MB vp=16 fp=1], supportsFamily 1001 1002 3001; hm_caps_test 0 failures

### L2 · 2027-01-02 19:33 · SYS-78/antigravity · r27-redfin-t1-1 (4E7DC238) · observed
Mali-G710 Valhall tile-buffer blend/load: leaving pipeline rt_format[0]=0 causes Valhall LD_TILE / lower_shader_blend to decode RGBA16Float (MTL format 115) Control Center blur targets as MALI_RGBA8_TB, turning Liquid Glass blurs neon magenta with grid artifacts. Initializing rt_format[0] and resolving format variants (including RGBA16F/BGR5A1/B5G6R5 + Mesa 26.2.6 float fixed-function blend promotion) restores clean frosted blur.
Evidence: cheetah v12 screen-v12-cc2.png + metal/mali/{c_api_mali.cpp,compile_mali.c} (396349fc)
