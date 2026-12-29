/*
 * sctl / sysctl: read or write one or more sysctls (toybox has no sysctl; Apple's is not on the image).
 *   sctl [-n] [-q] NAME...               read one or more sysctls in order ("NAME: VALUE", or "VALUE" with -n)
 *   sctl [-n] [-q] NAME=VALUE...         write one or more sysctls ("NAME: OLD -> NEW", or "NEW" with -n)
 *   sctl [-n] [-q] NAME VALUE            legacy 2-arg write when VALUE is not an existing sysctl OID
 *   sctl [-f] [-n] [-q] -a [PREFIX]      every readable sysctl starting with PREFIX (default nami.)
 *   walks the kernel's OID tree with {0,2} next + {0,1} name (ws-tools-state).
 *   read:  "NAME: VALUE"            (int/quad in decimal; strings as-is; opaque data as hex bytes)
 *   write: "NAME: OLD -> NEW"       (VALUE decimal or 0x hex, optional leading '-'; a string for string sysctls)
 * The output is parsed by tools/agent/sweetmon/collector.py ("NAME: INT") and agent scripts; keep its shape.
 * Rewrite of the original int-only sctl (2026-10-29, source not in git): long string sysctls (nami.net.bb_stats,
 * nami.net.ssr_state, ...) were read into a 4-byte buffer and failed with ENOMEM; "0x10" was atoi()'d to 0 and
 * written silently. Now the buffer is sized by a first sysctlbyname(NULL) call and retried on ENOMEM, the type comes
 * from the kernel's OID format (sysctl {0,3} name2oid + {0,4} oidfmt), and a bad VALUE is an error (exit 2).
 * Exit: 0 ok, 1 sysctl failed (perror), 2 usage / bad value.
 */
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>

#define K_INT 2
#define K_STRING 3
#define K_QUAD 4
#define K_OPAQUE 5

static int opt_values_only = 0; /* -n: print values without "NAME: " */
static int opt_quiet = 0;       /* -q: suppress error diagnostics */

static int oid_exists(const char *name)
{
	int qoid[2 + CTL_MAXNAME] = { 0, 3 };
	size_t ol = sizeof(qoid) - 2 * sizeof(int);
	if (name == NULL || name[0] == '\0') {
		return 0;
	}
	return sysctl(qoid, 2, qoid + 2, &ol, (void *)name, strlen(name)) == 0 && ol >= sizeof(int);
}

static int looks_like_oid(const char *s)
{
	static const char *const prefixes[] = {
		"nami.", "kern.", "hw.", "net.", "vm.", "machdep.", "debug.", "vfs.", "user.", "security.", NULL
	};
	if (s == NULL) {
		return 0;
	}
	for (size_t i = 0; prefixes[i] != NULL; i++) {
		size_t pl = strlen(prefixes[i]);
		if (strncmp(s, prefixes[i], pl) == 0 && s[pl] != '\0') {
			return 1;
		}
	}
	return 0;
}

static int kind_of(const char *name, size_t *len, int *uns)
{
	int qoid[2 + CTL_MAXNAME] = { 0, 3 };
	size_t ol = sizeof(qoid) - 2 * sizeof(int);
	*uns = 0;
	if (sysctl(qoid, 2, qoid + 2, &ol, (void *)name, strlen(name)) == 0 && ol >= sizeof(int)) {
		int fq[2 + CTL_MAXNAME];
		unsigned char fmt[256];
		size_t fl = sizeof(fmt) - 1;
		fq[0] = 0;
		fq[1] = 4;
		memcpy(fq + 2, qoid + 2, ol);
		if (sysctl(fq, 2 + (u_int)(ol / sizeof(int)), fmt, &fl, NULL, 0) == 0 && fl > sizeof(u_int)) {
			fmt[fl] = 0;
			u_int k;
			memcpy(&k, fmt, sizeof(k));
			const char *f = (const char *)fmt + sizeof(u_int);
			*uns = strchr(f, 'U') != NULL;
			k &= CTLTYPE;
			if (k == K_INT || k == K_STRING || k == K_QUAD) {
				return (int)k;
			}
			return K_OPAQUE;
		}
	}
	/* no OID format: guess from the size */
	return *len == 4 ? K_INT : *len == 8 ? K_QUAD : K_STRING;
}

/* read NAME into a malloc'd buffer sized by a NULL probe; ENOMEM (the value grew) = bigger buffer, again */
static char *get(const char *name, size_t *outlen)
{
	size_t len = 0;
	if (sysctlbyname(name, NULL, &len, NULL, 0) != 0) {
		return NULL;
	}
	for (int i = 0; i < 6; i++) {
		size_t cap = len + len / 2 + 64;
		char *b = malloc(cap + 1);
		if (b == NULL) {
			errno = ENOMEM;
			return NULL;
		}
		size_t l = cap;
		if (sysctlbyname(name, b, &l, NULL, 0) == 0) {
			b[l] = 0;
			*outlen = l;
			return b;
		}
		int e = errno;
		free(b);
		if (e != ENOMEM) {
			errno = e;
			return NULL;
		}
		len = cap * 2;
	}
	errno = ENOMEM;
	return NULL;
}

static void show(int kind, int uns, const char *b, size_t l)
{
	if (kind == K_INT && l >= 4) {
		int32_t v;
		memcpy(&v, b, 4);
		uns ? printf("%u", (uint32_t)v) : printf("%d", v);
	} else if (kind == K_QUAD && l >= 8) {
		int64_t v;
		memcpy(&v, b, 8);
		uns ? printf("%llu", (unsigned long long)v) : printf("%lld", (long long)v);
	} else if (kind == K_STRING) {
		while (l && (b[l - 1] == 0 || b[l - 1] == '\n')) {
			l--;
		}
		fwrite(b, 1, l, stdout);
	} else {
		for (size_t i = 0; i < l; i++) {
			printf("%02x", (unsigned char)b[i]);
		}
	}
}

/* decimal or 0x hex, optional '-', nothing after it */
static int parse(const char *s, long long *v)
{
	const char *p = s;
	int neg = 0;
	if (*p == '-') {
		neg = 1;
		p++;
	}
	int base = 10;
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		base = 16;
		p += 2;
	}
	if (*p == 0 || *p == '-' || *p == '+') {
		return -1;
	}
	char *end;
	errno = 0;
	unsigned long long u = strtoull(p, &end, base);
	if (errno || *end) {
		return -1;
	}
	if (neg && u > (unsigned long long)LLONG_MAX + 1) {
		return -1;
	}
	*v = neg ? (long long)(0 - u) : (long long)u;
	return 0;
}

/* Unsafe/side-effecting OIDs skipped by `sctl -a` (stability L5: unbounded walk wedges CPU0). */
static const char *const unsafe_oid_prefixes[] = {
	"debug.",
	"kern.panic",
	"kern.reboot",
	"kern.halt",
	"kern.kdebug",
	"kern.dtrace",
	"kern.stackshot",
	"kern.microstackshot",
	"kern.skywalk",
	"kern.coredump",
	"kern.sleep",
	"kern.hibernate",
	"kern.jetsam",
	"kern.proc",
	"kern.allproc",
	"nami.power.bcl_test",
	"nami.power.chg_dump",
	"nami.audio.haptic",
	"nami.cam.torch",
	"nami.gpu.gpuhang_dump",
	"nami.net.ssr_notify",
	"nami.usb.reattach",
	"nami.net.bt_recover",
	"nami.display.pace_dump",
	"nami.sched.clpc_dump",
	"machdep.cpu.halt",
	"machdep.panic",
	"vm.memory_pressure",
	"vm.drop_",
	NULL,
};

static int oid_is_unsafe(const char *name)
{
	for (size_t i = 0; unsafe_oid_prefixes[i] != NULL; i++) {
		const char *p = unsafe_oid_prefixes[i];
		size_t pl = strlen(p);
		if (strncmp(name, p, pl) == 0) {
			return 1;
		}
	}
	return 0;
}

static int oid_is_readable_leaf(const int *mib, size_t cn)
{
	int fq[2 + CTL_MAXNAME];
	unsigned char fmt[256];
	size_t fl = sizeof(fmt) - 1;
	fq[0] = 0;
	fq[1] = 4;
	memcpy(fq + 2, mib, cn * sizeof(int));
	if (sysctl(fq, 2 + (u_int)cn, fmt, &fl, NULL, 0) != 0 || fl < sizeof(u_int)) {
		return 0;
	}
	u_int k;
	memcpy(&k, fmt, sizeof(k));
	if ((k & CTLTYPE) == CTLTYPE_NODE) {
		return 0;
	}
	if ((k & CTLFLAG_RD) == 0) {
		return 0;
	}
	return 1;
}

/* -a: walk the OID tree from the top node of PREFIX (e.g. "nami.") with {0,2} next, names via {0,1} */
static int list_all(const char *prefix, int force)
{
	int is_nami = (strcmp(prefix, "nami") == 0 || strncmp(prefix, "nami.", 5) == 0);
	if (!force && !is_nami) {
		const char *dot0 = strchr(prefix, '.');
		if (prefix[0] == '\0' || dot0 == NULL || dot0[1] == '\0') {
			fprintf(stderr,
			    "sctl: -a requires 'nami.' or a targeted prefix after '<top>.' (e.g. 'kern.ipc'); "
			    "unbounded walks can wedge CPU0 (stability L5). Pass '-f -a PREFIX' to override.\n");
			return 2;
		}
	}
	char top[64];
	snprintf(top, sizeof(top), "%s", prefix);
	char *dot = strchr(top, '.');
	if (dot)
		*dot = 0;
	int cur[CTL_MAXNAME];
	size_t cn = CTL_MAXNAME;
	if (sysctlnametomib(top, cur, &cn) != 0) {
		if (!opt_quiet)
			perror(top);
		return 1;
	}
	int n = 0;
	for (int guard = 0; guard < 100000; guard++) {
		int q[2 + CTL_MAXNAME] = { 0, 2 }, next[CTL_MAXNAME];
		memcpy(q + 2, cur, cn * sizeof(int));
		size_t nl = sizeof(next);
		if (sysctl(q, (u_int)(cn + 2), next, &nl, NULL, 0) != 0)
			break;
		cn = nl / sizeof(int);
		memcpy(cur, next, nl);
		int nq[2 + CTL_MAXNAME] = { 0, 1 };
		memcpy(nq + 2, cur, cn * sizeof(int));
		char name[512];
		size_t sl = sizeof(name) - 1;
		if (sysctl(nq, (u_int)(cn + 2), name, &sl, NULL, 0) != 0)
			continue;
		name[sl] = 0;
		if (strncmp(name, top, strlen(top)) != 0 || name[strlen(top)] != '.')
			break;
		if (strncmp(name, prefix, strlen(prefix)) != 0)
			continue;
		if (!force && oid_is_unsafe(name))
			continue;
		if (!oid_is_readable_leaf(cur, cn))
			continue;
		size_t l = 0;
		char *v = get(name, &l);
		if (!v)
			continue;
		int uns, kind = kind_of(name, &l, &uns);
		if (!opt_values_only)
			printf("%s: ", name);
		show(kind, uns, v, l);
		printf("\n");
		free(v);
		n++;
	}
	return n ? 0 : 1;
}

static int read_one(const char *name)
{
	size_t l = 0;
	char *old = get(name, &l);
	if (old == NULL) {
		if (!opt_quiet) {
			fprintf(stderr, "sysctlbyname(%s): %s\n", name, strerror(errno));
		}
		return 1;
	}
	int uns;
	int kind = kind_of(name, &l, &uns);
	if (!opt_values_only)
		printf("%s: ", name);
	show(kind, uns, old, l);
	printf("\n");
	free(old);
	return 0;
}

static int write_one(const char *name, const char *val)
{
	size_t l = 0;
	char *old = get(name, &l);
	if (old == NULL) {
		if (!opt_quiet) {
			fprintf(stderr, "sysctlbyname(%s): %s\n", name, strerror(errno));
		}
		return 1;
	}
	int uns;
	int kind = kind_of(name, &l, &uns);
	const void *nv;
	size_t nl;
	int32_t i32;
	int64_t i64;
	if (kind == K_STRING) {
		nv = val;
		nl = strlen(val) + 1;
	} else {
		long long v;
		if (kind == K_OPAQUE || parse(val, &v) != 0) {
			if (!opt_quiet) {
				fprintf(stderr, "sctl: bad value '%s' for %s (decimal or 0x hex%s)\n", val, name,
				    kind == K_OPAQUE ? "; opaque sysctls are read-only here" : "");
			}
			free(old);
			return 2;
		}
		if (kind == K_INT) {
			if (v < INT32_MIN || v > (long long)UINT32_MAX) {
				if (!opt_quiet) {
					fprintf(stderr, "sctl: %s is a 32-bit sysctl; '%s' does not fit\n", name, val);
				}
				free(old);
				return 2;
			}
			i32 = (int32_t)(uint32_t)v;
			nv = &i32;
			nl = 4;
		} else {
			i64 = v;
			nv = &i64;
			nl = 8;
		}
	}
	if (sysctlbyname(name, NULL, NULL, (void *)nv, nl) != 0) {
		if (!opt_quiet) {
			fprintf(stderr, "sysctlbyname(%s): %s\n", name, strerror(errno));
		}
		free(old);
		return 1;
	}
	size_t l2 = 0;
	char *now = get(name, &l2);
	if (opt_values_only) {
		if (now)
			show(kind, uns, now, l2);
		else
			printf("?");
		printf("\n");
	} else {
		printf("%s: ", name);
		show(kind, uns, old, l);
		printf(" -> ");
		if (now)
			show(kind, uns, now, l2);
		else
			printf("?");
		printf("\n");
	}
	free(now);
	free(old);
	return 0;
}

static int handle_arg(const char *arg)
{
	const char *eq = strchr(arg, '=');
	if (eq != NULL) {
		size_t nlen = (size_t)(eq - arg);
		if (nlen == 0 || nlen >= 512) {
			if (!opt_quiet)
				fprintf(stderr, "sctl: invalid assignment '%s'\n", arg);
			return 2;
		}
		char name[512];
		memcpy(name, arg, nlen);
		name[nlen] = '\0';
		return write_one(name, eq + 1);
	}
	return read_one(arg);
}

static void usage(void)
{
	fprintf(stderr,
	    "usage: sctl [-n] [-q] NAME... | sctl [-n] [-q] NAME=VALUE... | "
	    "sctl [-n] [-q] NAME VALUE | sctl [-f] [-n] [-q] -a [PREFIX]\n");
}

int main(int argc, char **argv)
{
	int force = 0;
	int list_mode = 0;
	int argi = 1;

	while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
		if (strcmp(argv[argi], "--") == 0) {
			argi++;
			break;
		}
		const char *p = argv[argi] + 1;
		while (*p) {
			switch (*p) {
			case 'a': list_mode = 1; break;
			case 'f': force = 1; break;
			case 'n': opt_values_only = 1; break;
			case 'q': opt_quiet = 1; break;
			case 'w': break; /* BSD sysctl -w compatibility */
			default:
				usage();
				return 2;
			}
			p++;
		}
		argi++;
	}

	int nargs = argc - argi;
	if (list_mode) {
		if (nargs > 1) {
			usage();
			return 2;
		}
		return list_all(nargs == 1 ? argv[argi] : "nami.", force);
	}
	if (nargs < 1) {
		usage();
		return 2;
	}
	if (nargs == 2 && strchr(argv[argi], '=') == NULL && strchr(argv[argi + 1], '=') == NULL) {
		/* Disambiguate legacy 2-arg write (`sctl NAME VALUE`) from 2-arg read (`sctl OID1 OID2`):
		 * only treat as multi-read when argv[2] looks like a sysctl name AND is an existing OID. */
		if (!(looks_like_oid(argv[argi + 1]) && oid_exists(argv[argi + 1]))) {
			return write_one(argv[argi], argv[argi + 1]);
		}
	}

	int rc = 0;
	for (int i = argi; i < argc; i++) {
		int r = handle_arg(argv[i]);
		if (r != 0 && (rc == 0 || r > rc)) {
			rc = r;
		}
	}
	return rc;
}
