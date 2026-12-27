// SPDX-License-Identifier: GPL-3.0-only
/* Includes sweetfp.c, which is translated from fairplay-decrypt (GPL-3.0, see CREDITS.md). */
/*
 * namifpcd — instant kqueue (EVFILT_VNODE) FairPlay decrypt daemon for iOS 27.3 App Store installs.
 *
 * installd leaves App Store downloads encrypted (LC_ENCRYPTION_INFO_64
 * cryptid=1, SC_Info sinf + supf). Stock iOS runs them only when the
 * device's FairPlay stack can produce the account keys; on this bring-up the
 * owner's account key lives at /var/local/lib/sweetfp/cred.bin (SFPD_CRED),
 * and sweetfpdecrypt's embedded engine (phone/store/sweetfp.c) decrypts them
 * and recomputes every CS_CodeDirectory page hash in-place.
 *
 * Each decrypted binary is replaced with a fresh vnode (temp copy in the same
 * directory + rename, mode/owner preserved): XNU caches a vnode's code
 * signature, so an in-place overwrite makes the next exec die with CS_INVALID.
 *
 * USR-20 event-driven watcher:
 *   - Watches SFPD_ROOT (/var/containers/Bundle/Application) via kqueue() +
 *     EVFILT_VNODE (NOTE_WRITE | NOTE_EXTEND | NOTE_LINK | NOTE_RENAME |
 *     NOTE_ATTRIB | NOTE_DELETE | NOTE_REVOKE). XNU's VFS layer (kpi_vfs.c)
 *     posts NOTE_WRITE on mkdir/rename/create for apfs_rw automatically.
 *   - Also attaches short-lived O_EVTONLY vnode watches to newly created <UUID>
 *     bundle directories so moving <App>.app into <UUID>/ wakes namifpcd in
 *     milliseconds instead of waiting for a 5 s poll interval.
 *   - Coalesces rapid bursts (~50 ms) and keeps a safety-net fallback timeout
 *     (SFPD_INTERVAL, default 10 s when idle, 250 ms while a new container is
 *     still settling) with 0% idle CPU.
 *
 * launchd job org.iosonpixel.sweetfpw: RunAtLoad + KeepAlive {SuccessfulExit: false}.
 *
 * Env: SFPD_CRED (default /var/local/lib/sweetfp/cred.bin),
 *      SFPD_ROOT (default /var/containers/Bundle/Application),
 *      SFPD_INTERVAL seconds (default 10 fallback),
 *      SFPD_POLL_ONLY=1 (disable kqueue and fall back to polling).
 * CLI: --once (single pass, no loop).
 */
#define SFD_NO_MAIN 1
#include "sweetfp.c"

#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/time.h>
#include <time.h>

#define MAX_CLEAN_DIRS         1024
#define MAX_WATCHED_DIRS       64
#define RAPID_SETTLE_SECS      5
#define PLACEHOLDER_WATCH_SECS 1800
#define NAMIFPCD_MEMLIMIT_MB   256

extern int memorystatus_control(uint32_t command, int32_t pid, uint32_t flags, void *buffer, size_t buffersize);
#define MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES 7
#define MEMORYSTATUS_MEMLIMIT_ATTR_FATAL         0x1

typedef struct {
	int32_t  memlimit_active;
	uint32_t memlimit_active_attr;
	int32_t  memlimit_inactive;
	uint32_t memlimit_inactive_attr;
} nami_memlimit_props_t;

static void raise_jetsam_limit(int32_t mb) {
	nami_memlimit_props_t p = {
		mb, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL,
		mb, MEMORYSTATUS_MEMLIMIT_ATTR_FATAL,
	};
	(void)memorystatus_control(MEMORYSTATUS_CMD_SET_MEMLIMIT_PROPERTIES, getpid(), 0, &p, sizeof(p));
}

#define VNODE_NOTES (NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | \
                     NOTE_RENAME | NOTE_DELETE | NOTE_REVOKE)

struct clean_dir {
	ino_t ino;
	time_t mtime_sec;
	long mtime_nsec;
};

struct watch_dir {
	int fd;
	ino_t ino;
	time_t first_seen;
};

static struct clean_dir g_clean[MAX_CLEAN_DIRS];
static size_t g_nclean;

static struct watch_dir g_watch[MAX_WATCHED_DIRS];
static size_t g_nwatch;

static time_t mono_sec(void) {
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) return ts.tv_sec;
	return time(NULL);
}

static int is_clean_dir(const struct stat *st) {
	for (size_t i = 0; i < g_nclean; i++) {
		if (g_clean[i].ino == st->st_ino &&
		    g_clean[i].mtime_sec == st->st_mtimespec.tv_sec &&
		    g_clean[i].mtime_nsec == st->st_mtimespec.tv_nsec) {
			return 1;
		}
	}
	return 0;
}

static void mark_clean_dir(const struct stat *st) {
	for (size_t i = 0; i < g_nclean; i++) {
		if (g_clean[i].ino == st->st_ino) {
			g_clean[i].mtime_sec = st->st_mtimespec.tv_sec;
			g_clean[i].mtime_nsec = st->st_mtimespec.tv_nsec;
			return;
		}
	}
	if (g_nclean < MAX_CLEAN_DIRS) {
		g_clean[g_nclean].ino = st->st_ino;
		g_clean[g_nclean].mtime_sec = st->st_mtimespec.tv_sec;
		g_clean[g_nclean].mtime_nsec = st->st_mtimespec.tv_nsec;
		g_nclean++;
	}
}

static int kq_add_vnode(int kq, int fd, void *udata) {
	if (kq < 0 || fd < 0) return -1;
	struct kevent ev;
	EV_SET(&ev, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, VNODE_NOTES, 0, udata);
	return kevent(kq, &ev, 1, NULL, 0, NULL);
}

static void unwatch_index(size_t idx) {
	if (idx >= g_nwatch) return;
	if (g_watch[idx].fd >= 0) close(g_watch[idx].fd);
	g_watch[idx] = g_watch[g_nwatch - 1];
	g_nwatch--;
}

static void unwatch_ino(ino_t ino) {
	for (size_t i = 0; i < g_nwatch; i++) {
		if (g_watch[i].ino == ino) {
			unwatch_index(i);
			return;
		}
	}
}

static time_t watch_subdir(int kq, const char *path, ino_t ino, time_t now) {
	for (size_t i = 0; i < g_nwatch; i++) {
		if (g_watch[i].ino == ino) return g_watch[i].first_seen;
	}
	if (kq < 0) return now;
	if (g_nwatch >= MAX_WATCHED_DIRS) {
		/* Evict oldest watch */
		size_t oldest = 0;
		for (size_t i = 1; i < g_nwatch; i++) {
			if (g_watch[i].first_seen < g_watch[oldest].first_seen) oldest = i;
		}
		unwatch_index(oldest);
	}
	int fd = open(path, O_EVTONLY);
	if (fd < 0) return now;
	if (kq_add_vnode(kq, fd, (void *)(uintptr_t)2) != 0) {
		close(fd);
		return now;
	}
	g_watch[g_nwatch].fd = fd;
	g_watch[g_nwatch].ino = ino;
	g_watch[g_nwatch].first_seen = now;
	g_nwatch++;
	return now;
}

static void prune_expired_watches(time_t now) {
	for (size_t i = 0; i < g_nwatch; ) {
		if (now - g_watch[i].first_seen >= PLACEHOLDER_WATCH_SECS) {
			unwatch_index(i);
		} else {
			i++;
		}
	}
}

static uint64_t scan_root(const char *root, int kq, int initial_scan, int *had_err, int *has_pending) {
	uint64_t before = g_pages;
	*had_err = 0;
	*has_pending = 0;
	time_t now = mono_sec();

	DIR *d = opendir(root);
	if (!d) {
		fprintf(stderr, "namifpcd: opendir %s: %s\n", root, strerror(errno));
		*had_err = 1;
		return 0;
	}
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		const char *nm = de->d_name;
		if (nm[0] == '.') continue;
		char path[4096];
		snprintf(path, sizeof(path), "%s/%s", root, nm);
		struct stat st;
		if (lstat(path, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
		if (is_clean_dir(&st)) continue;

		uint32_t err_before = g_err;
		uint32_t cnt_before = g_count;
		walk(path); /* recurses; SC_Info dirs trigger decrypt_one */

		int saw_bins = (g_count > cnt_before);
		if (g_err == err_before) {
			if (saw_bins) {
				/* Re-stat after walk (decryption renames inside bundle may update mtime). */
				struct stat st_after;
				if (lstat(path, &st_after) == 0) mark_clean_dir(&st_after);
				else mark_clean_dir(&st);
				unwatch_ino(st.st_ino);
			} else if (initial_scan) {
				/* Existing dir without SC_Info at daemon startup (could be an in-flight
				 * placeholder if namifpcd just restarted): keep an O_EVTONLY watch for it. */
				(void)watch_subdir(kq, path, st.st_ino, now);
			} else {
				/* Brand-new UUID placeholder with no SC_Info/binaries yet (large downloads
				 * can take minutes before installd swaps the real <App>.app in). Keep the
				 * O_EVTONLY kqueue watch open for PLACEHOLDER_WATCH_SECS with 0% idle CPU,
				 * and only use rapid 250ms polling for RAPID_SETTLE_SECS. */
				time_t first = watch_subdir(kq, path, st.st_ino, now);
				if (now - first < RAPID_SETTLE_SECS) {
					*has_pending = 1;
				} else if (now - first >= PLACEHOLDER_WATCH_SECS) {
					mark_clean_dir(&st);
					unwatch_ino(st.st_ino);
				}
			}
		} else {
			*had_err = 1;
			time_t first = watch_subdir(kq, path, st.st_ino, now);
			if (now - first < RAPID_SETTLE_SECS) {
				*has_pending = 1;
			} else {
				/* Persistent error (e.g., different Apple ID): back off to fallback interval */
				unwatch_ino(st.st_ino);
			}
		}
	}
	closedir(d);
	prune_expired_watches(now);
	return g_pages - before;
}

static int reopen_root_watch(int kq, const char *root, int *root_fd_io) {
	if (*root_fd_io >= 0) {
		close(*root_fd_io);
		*root_fd_io = -1;
	}
	if (kq < 0) return -1;
	int fd = open(root, O_EVTONLY);
	if (fd < 0) return -1;
	if (kq_add_vnode(kq, fd, (void *)(uintptr_t)1) != 0) {
		close(fd);
		return -1;
	}
	*root_fd_io = fd;
	return 0;
}

int main(int argc, char **argv) {
	raise_jetsam_limit(NAMIFPCD_MEMLIMIT_MB);
	int once = 0;
	for (int i = 1; i < argc; i++)
		if (strcmp(argv[i], "--once") == 0) once = 1;

	const char *credp = getenv("SFPD_CRED");
	if (!credp || !*credp) credp = "/var/local/lib/sweetfp/cred.bin";
	uint64_t csz = 0;
	uint8_t *cred = readfile(credp, &csz);
	if (!cred || csz != 16) {
		fprintf(stderr, "namifpcd: credential %s missing or not 16 bytes\n", credp);
		return 2;
	}
	g_cred = cred;

	const char *root = getenv("SFPD_ROOT");
	if (!root || !*root) root = "/var/containers/Bundle/Application";

	int poll_only = 0;
	const char *po = getenv("SFPD_POLL_ONLY");
	if (po && *po && strcmp(po, "0") != 0) poll_only = 1;

	int interval = poll_only ? 5 : 10;
	const char *iv = getenv("SFPD_INTERVAL");
	if (iv && *iv) interval = atoi(iv);
	if (interval < 1) interval = 1;

	int kq = -1;
	int root_fd = -1;
	if (!once && !poll_only) {
		kq = kqueue();
		if (kq >= 0) {
			if (reopen_root_watch(kq, root, &root_fd) != 0) {
				fprintf(stderr, "namifpcd: kqueue watch %s pending (%s)\n", root, strerror(errno));
			}
		}
	}

	printf("namifpcd: root=%s cred=%s mode=%s fallback=%ds memlimit=%dMB\n",
	       root, credp, (kq >= 0 && root_fd >= 0) ? "kqueue" : "poll", interval, NAMIFPCD_MEMLIMIT_MB);
	fflush(stdout);

	int initial_scan = 1;
	int root_clean = 0;
	int has_pending = 0;
	ino_t last_root_ino = 0;
	time_t last_root_sec = 0;
	long last_root_nsec = 0;
	int force_scan = 1;

	for (;;) {
		struct stat rst;
		int do_scan = force_scan || has_pending;
		if (!do_scan) {
			if (!root_clean || stat(root, &rst) != 0 ||
			    rst.st_ino != last_root_ino ||
			    rst.st_mtimespec.tv_sec != last_root_sec ||
			    rst.st_mtimespec.tv_nsec != last_root_nsec) {
				do_scan = 1;
			}
		}
		force_scan = 0;

		if (do_scan) {
			uint32_t reh_before = g_rehashed;
			int had_err = 0;
			int pending_now = 0;
			uint64_t pages = scan_root(root, kq, initial_scan, &had_err, &pending_now);
			initial_scan = 0;
			has_pending = pending_now;
			uint32_t reh = g_rehashed - reh_before;
			if (pages > 0 || reh > 0) {
				printf("namifpcd: decrypted %llu pages, rehashed %u binaries (total pages=%llu rehashed=%u errors=%u)\n",
				       (unsigned long long)pages, reh, (unsigned long long)g_pages, g_rehashed, g_err);
				fflush(stdout);
			}
			if (!had_err && !has_pending && stat(root, &rst) == 0) {
				last_root_ino = rst.st_ino;
				last_root_sec = rst.st_mtimespec.tv_sec;
				last_root_nsec = rst.st_mtimespec.tv_nsec;
				root_clean = 1;
			} else {
				root_clean = 0;
			}
		}
		if (once) break;

		if (kq >= 0) {
			if (root_fd < 0) reopen_root_watch(kq, root, &root_fd);
			struct kevent evs[16];
			struct timespec ts;
			if (has_pending) {
				ts.tv_sec = 0;
				ts.tv_nsec = 250 * 1000 * 1000L; /* 250 ms while a new bundle settles */
			} else {
				ts.tv_sec = interval;
				ts.tv_nsec = 0;
			}
			int nev = kevent(kq, NULL, 0, evs, 16, &ts);
			if (nev > 0) {
				int root_gone = 0;
				for (int i = 0; i < nev; i++) {
					uintptr_t tag = (uintptr_t)evs[i].udata;
					if (tag == 1 && (evs[i].fflags & (NOTE_DELETE | NOTE_RENAME | NOTE_REVOKE))) {
						root_gone = 1;
					} else if (tag == 2 && (evs[i].fflags & (NOTE_DELETE | NOTE_REVOKE))) {
						for (size_t w = 0; w < g_nwatch; w++) {
							if ((uintptr_t)g_watch[w].fd == evs[i].ident) {
								unwatch_index(w);
								break;
							}
						}
					}
				}
				if (root_gone) reopen_root_watch(kq, root, &root_fd);
				/* Coalesce burst of installd writes for 50 ms before scanning */
				struct timespec coal = { 0, 50 * 1000 * 1000L };
				while (kevent(kq, NULL, 0, evs, 16, &coal) > 0) {
					coal.tv_sec = 0;
					coal.tv_nsec = 20 * 1000 * 1000L;
				}
				force_scan = 1;
			} else if (nev == 0 && g_nwatch > 0) {
				/* Safety net for long-running download placeholders whose inner bundle
				 * may be populated without updating Application/'s mtime. */
				force_scan = 1;
			}
		} else {
			sleep((unsigned)interval);
		}
	}

	while (g_nwatch > 0) unwatch_index(0);
	if (root_fd >= 0) close(root_fd);
	if (kq >= 0) close(kq);
	return 0;
}
