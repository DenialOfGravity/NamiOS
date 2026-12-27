# NamiOS Documentation

- [../CONTRIBUTING.md](../CONTRIBUTING.md) — upstream contribution guide and PR standards (for both human contributors and AI coding agents)
- [namios-architecture.md](namios-architecture.md) — NamiOS layering, naming, board data, and modular design
- [porting-to-your-device.md](porting-to-your-device.md) — step-by-step guide to porting NamiOS to a new ARM64 device (FDT pull, `device.toml`, bootfish, QEMU smoke test, RAM-boot bring-up)
- [building-and-releasing-kexts.md](building-and-releasing-kexts.md) — writing, auditing, packaging, and releasing NamiOS drivers/kexts and the planned drop-in kext installer pipeline
- [tools.md](tools.md) — every script and on-phone program, grouped by purpose (diagnostics, benchmarks, builds, checks); made by `tools/agent/tools-doc.py`
- [ios27-bringup.md](ios27-bringup.md) — iOS 27.3 (`24C69`) vs iOS 16.7.16 analysis, non-PAC `arm64e` strategy, and reference port findings
- [learnings/INDEX.md](learnings/INDEX.md) — live engineering learnings index
- [../devices/redfin/device.conf](../devices/redfin/device.conf) — Pixel 5 reference subsystem status
- [../tasks/INDEX.md](../tasks/INDEX.md) — phased bring-up roadmap
