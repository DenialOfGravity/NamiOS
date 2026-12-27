# Learnings: video

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa27 learn video --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-27 13:45 · SYS-27/antigravity · r27-sys25-1 (90EE4F30) · observed
Hardware video codec userland clients (SYS-04 VideoToolbox plug-ins via phone/video/venus_xport.h) match IOService SweetVenus (NamiVenusUserClient) and exchange 96-byte sweet_venus_msg / 64-byte sweet_venus_enc_open / 64-byte sweet_venus_info payloads over selectors SVENUS_SEL_{SEND,RECV,SHUTDOWN,INFO} (0..3); iokit/Kernel/arm/nami/qcom/SweetVenus.cpp dispatches all four selectors through core/nami_video.{h,c} (struct nami_video_ops registered at NAMI_STARTUP_ENTRY rank 220 by qcom/sweet_venus.c, capability sysctl nami.cam.video_caps, fail-closed ENODEV when unregistered), while preserving SweetVenus and kern.sweet_venus_{on,kernel,hevc,hevc10}. In XNU IOKit C++ TUs, copyin is already a macro using __builtin_object_size via IOUserClient.h, so re-declaring extern C copyin fails to compile.
Evidence: task/SYS-27 0d191381: llvm-nm on SweetVenus.cpo (8 _nami_video_* calls, 0 sweet_venus_uc_* calls); NAMI_NO_DRIVERS=1 build 56f5da86 (nami_video.o linked, sweet_venus.o/SweetVenus.cpo omitted); full build 9a2c3423; layer-audit --check (call 0, kpi 0); tools/test_nami_video.c PASS; task/SYS-04:phone/video/venus_xport.h
- confirmed 2026-12-27 14:09 by SYS-27/antigravity on r27-sys27-1 (E080CC00)
