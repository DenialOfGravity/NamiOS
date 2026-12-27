# Learnings: sched

Hints from working sessions, not verified documentation: each entry says what was seen, on which image, how (evidence) and how sure. Check before relying on one; add `confirmed` or `CONTRADICTED` under it (`pa27 learn sched --confirm N` / `--contradict N WHY`) instead of editing it.

### L1 · 2026-12-27 12:17 · SYS-21/antigravity · r27-sys20-1 (6D945E52) · observed
On NamiOS (MAX_CPU_CLUSTERS=2, !HAS_CLUSTER, !HAS_MCORE), ml_parse_cpu_topology() in xnu/src/osfmk/arm64/machine_routines.c computes phys_cluster_id = (cpu->cluster_type == CLUSTER_TYPE_P), so CLUSTER_TYPE_M would collide with CLUSTER_TYPE_E at phys_cluster_id=0; mapping lowest FDT capacity-dmips-mhz tier to 'E' and all higher tiers (M/P) to XNU 'P' (and single-tier homogeneous CPUs to CLUSTER_TYPE_SMP/0) cleanly handles 1-, 2-, and 3-cluster ARM64 SoCs on XNU's 2-type Edge scheduler. Note Pixel 5 SM7250 DTB itself has 3 /cpus/cpu-map clusters (cluster0:0..5, cluster1:6, cluster2:7) with 2 distinct capacity-dmips-mhz tiers (0x400 and 0x6cc).
Evidence: xnu/src/osfmk/arm64/machine_routines.c:1308, core/nami_cpu_topo.{c,h}, tools/tests/test_sys21_cpu_topo.py (9/9 pass incl. real merged Pixel 5 DTB), builds/xnu/task_SYS-21-b1f571b2a7
