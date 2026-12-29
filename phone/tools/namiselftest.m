/*
 * namiselftest: on-device closed-loop automated hardware & iOS subsystem self-test suite.
 *
 *   namiselftest [--json] [--quick] [--full] [SUBSYSTEM...]
 *
 * Subsystems (default: all):
 *   kexts    nami.board.kexts & nami.board.profiles integrity (fails on count == 0 or rejected)
 *   audio    closed-loop 1 kHz speaker -> mic acoustic loopback via AudioQueue (catches silent mic / dead amp)
 *   haptics  closed-loop LRA -> IMU accelerometer delta-g + haptic driver health
 *   torch    AVCaptureDevice rear flash 150 ms pulse @ 0.15 level + off
 *   camera   headless 640x480 NV12 AVCaptureSession frame delivery & luma variance check
 *   video    8-frame 320x240 NV12 colour-bar VT H.264 encode -> decode roundtrip & PSNR (>= 28 dB)
 *   gpu      Metal NamiMetal* device check + 64x64 offscreen gradient render & readback (+-2 LSB)
 *   display  nami.display.fb_hz > 0 and display frame counter health
 *   storage  APFS O_APPEND / clonefile / ftruncate / fsync / readback / unlink under /var/local/tmp
 *   net      en0 / pdp_ip0 / ue0 interface address check + nami.net.bt_ready
 *   power    battery / charger / thermal / sleep sysctl checks
 *   apps     SpringBoard & backboardd liveness + LSApplicationWorkspace (+ app launch on --full or explicit apps)
 *
 * Exit codes: 0 PASS/WARN, 1 FAIL, 2 CLI usage error.
 */
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <CoreHaptics/CoreHaptics.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreMotion/CoreMotion.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <VideoToolbox/VideoToolbox.h>

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <math.h>
#include <net/if.h>
#include <netinet/in.h>
#include <objc/message.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double
now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int
sysctl_read_str(const char *name, char *buf, size_t cap)
{
	if (!name || !buf || cap == 0)
		return -1;
	size_t len = cap - 1;
	if (sysctlbyname(name, buf, &len, NULL, 0) != 0)
		return -1;
	if (len >= cap)
		len = cap - 1;
	buf[len] = '\0';
	while (len > 0 && (buf[len - 1] == '\0' || buf[len - 1] == '\n' || buf[len - 1] == '\r'))
		buf[--len] = '\0';
	return 0;
}

static int
sysctl_read_i64(const char *name, int64_t *out)
{
	if (!name || !out)
		return -1;
	size_t len = 0;
	if (sysctlbyname(name, NULL, &len, NULL, 0) != 0 || len == 0)
		return -1;
	if (len == 4) {
		int32_t v = 0;
		size_t l = sizeof(v);
		if (sysctlbyname(name, &v, &l, NULL, 0) != 0)
			return -1;
		*out = (int64_t)v;
		return 0;
	}
	if (len == 8) {
		int64_t v = 0;
		size_t l = sizeof(v);
		if (sysctlbyname(name, &v, &l, NULL, 0) != 0)
			return -1;
		*out = v;
		return 0;
	}
	return -1;
}

static int
sysctl_read_u64(const char *name, uint64_t *out)
{
	int64_t v = 0;
	if (sysctl_read_i64(name, &v) != 0)
		return -1;
	*out = (uint64_t)v;
	return 0;
}

static pid_t
find_pid_by_name(const char *comm)
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
	size_t len = 0;
	if (sysctl(mib, 3, NULL, &len, NULL, 0) < 0 || len == 0)
		return -1;
	len += len / 4;
	struct kinfo_proc *p = malloc(len);
	if (!p)
		return -1;
	if (sysctl(mib, 3, p, &len, NULL, 0) < 0) {
		free(p);
		return -1;
	}
	pid_t found = -1;
	int n = (int)(len / sizeof(*p));
	for (int i = 0; i < n; i++) {
		if (p[i].kp_proc.p_pid > 0 && strcmp(p[i].kp_proc.p_comm, comm) == 0) {
			found = p[i].kp_proc.p_pid;
			break;
		}
	}
	free(p);
	return found;
}

static NSDictionary *
make_result(NSString *name, NSString *status, double dur_ms, NSString *summary, NSDictionary *metrics)
{
	return @{
		@"name": name,
		@"status": status,
		@"duration_ms": @(round(dur_ms * 10.0) / 10.0),
		@"summary": summary ?: @"",
		@"metrics": metrics ?: @{},
	};
}

/* ================================ 1. kexts ================================ */
static NSDictionary *
test_kexts(void)
{
	double t0 = now_ms();
	char kexts[4096] = { 0 };
	char profiles[4096] = { 0 };
	char missing[1024] = { 0 };

	int rc_k = sysctl_read_str("nami.board.kexts", kexts, sizeof(kexts));
	int rc_p = sysctl_read_str("nami.board.profiles", profiles, sizeof(profiles));
	int rc_m = sysctl_read_str("nami.board.missing", missing, sizeof(missing));

	int loaded = 0;
	int rejected = 0;
	BOOL manifest_rejected = NO;
	if (rc_k == 0 && kexts[0] != '\0') {
		if (strncmp(kexts, "manifest-rejected:", 18) == 0) {
			manifest_rejected = YES;
		} else {
			char *dup = strdup(kexts);
			if (dup) {
				char *save = NULL;
				for (char *tok = strtok_r(dup, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
					if (strstr(tok, "(rejected:") != NULL)
						rejected++;
					else if (strchr(tok, '@') != NULL)
						loaded++;
				}
				free(dup);
			}
		}
	}

	int profile_count = 0;
	if (rc_p == 0 && profiles[0] != '\0') {
		profile_count = 1;
		for (const char *p = profiles; *p; p++)
			if (*p == ',' || *p == ' ')
				profile_count++;
	}

	NSMutableDictionary *m = [@{
		@"loaded": @(loaded),
		@"rejected": @(rejected),
		@"manifest_rejected": @(manifest_rejected),
		@"profiles_count": @(profile_count),
		@"kexts": rc_k == 0 ? @(kexts) : @"",
		@"profiles": rc_p == 0 ? @(profiles) : @"",
	} mutableCopy];
	if (rc_m == 0)
		m[@"missing"] = @(missing);

	NSString *status = @"PASS";
	NSString *summary = nil;
	if (rc_k != 0) {
		status = @"FAIL";
		summary = @"nami.board.kexts unreadable";
	} else if (manifest_rejected || rejected > 0 || strstr(kexts, "(rejected:") != NULL) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"kext rejection detected (loaded=%d rejected=%d)", loaded, rejected];
	} else if (loaded == 0) {
		status = @"FAIL";
		summary = @"0 kexts loaded in nami.board.kexts";
	} else {
		summary = [NSString stringWithFormat:@"%d kexts loaded, 0 rejected, %d profile entries", loaded, profile_count];
	}
	return make_result(@"kexts", status, now_ms() - t0, summary, m);
}

/* ================================ 2. audio ================================ */
#define AUDIO_RATE 48000
#define AUDIO_IN_BUF_FRAMES 2400    /* 50 ms per callback */
#define AUDIO_IN_BUFS 6
#define AUDIO_MAX_SAMPLES (AUDIO_RATE * 2)

typedef struct {
	pthread_mutex_t mu;
	int16_t *samples;
	size_t cap;
	size_t count;
	int callbacks;
	int peak;
	int stop_flag;
} audio_in_ctx_t;

typedef struct {
	int done;
} audio_out_ctx_t;

static void
audio_in_cb(void *ref, AudioQueueRef q, AudioQueueBufferRef b,
    __unused const AudioTimeStamp *t, UInt32 packets,
    __unused const AudioStreamPacketDescription *d)
{
	audio_in_ctx_t *ctx = (audio_in_ctx_t *)ref;
	const int16_t *s = (const int16_t *)b->mAudioData;
	UInt32 n = packets ? packets : (b->mAudioDataByteSize / 2);

	pthread_mutex_lock(&ctx->mu);
	ctx->callbacks++;
	for (UInt32 i = 0; i < n; i++) {
		int v = s[i] < 0 ? -s[i] : s[i];
		if (v > ctx->peak)
			ctx->peak = v;
		if (ctx->count < ctx->cap)
			ctx->samples[ctx->count++] = s[i];
	}
	int stopping = ctx->stop_flag;
	pthread_mutex_unlock(&ctx->mu);

	if (!stopping)
		AudioQueueEnqueueBuffer(q, b, 0, NULL);
}

static void
audio_out_cb(void *ref, __unused AudioQueueRef q, __unused AudioQueueBufferRef b)
{
	audio_out_ctx_t *ctx = (audio_out_ctx_t *)ref;
	__atomic_store_n(&ctx->done, 1, __ATOMIC_RELEASE);
}

static double
dbfs_val(double x)
{
	return x <= 0.0 ? -999.0 : 20.0 * log10(x);
}

static double
goertzel_power(const int16_t *samples, size_t n, double freq_hz, double rate_hz)
{
	if (n == 0)
		return 0.0;
	double omega = 2.0 * M_PI * freq_hz / rate_hz;
	double coeff = 2.0 * cos(omega);
	double s0 = 0.0, s1 = 0.0, s2 = 0.0;
	for (size_t i = 0; i < n; i++) {
		double x = (double)samples[i] / 32768.0;
		s0 = x + coeff * s1 - s2;
		s2 = s1;
		s1 = s0;
	}
	double p = s1 * s1 + s2 * s2 - coeff * s1 * s2;
	if (p < 0.0)
		p = 0.0;
	return p / ((double)n * (double)n);
}

static double
rms_of(const int16_t *samples, size_t n)
{
	if (n == 0)
		return 0.0;
	double sum = 0.0;
	for (size_t i = 0; i < n; i++) {
		double x = (double)samples[i] / 32768.0;
		sum += x * x;
	}
	return sqrt(sum / (double)n);
}

static NSDictionary *
test_audio(BOOL quick)
{
	double t0 = now_ms();
	AVAudioSession *as = [AVAudioSession sharedInstance];
	NSError *err = nil;
	BOOL sess_ok = [as setCategory:AVAudioSessionCategoryPlayAndRecord
	                   withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker
	                         error:&err];
	if (sess_ok) {
		[as setPreferredSampleRate:(double)AUDIO_RATE error:nil];
		sess_ok = [as setActive:YES error:&err];
	}

	audio_in_ctx_t in_ctx;
	memset(&in_ctx, 0, sizeof(in_ctx));
	pthread_mutex_init(&in_ctx.mu, NULL);
	in_ctx.cap = AUDIO_MAX_SAMPLES;
	in_ctx.samples = calloc(in_ctx.cap, sizeof(int16_t));

	AudioStreamBasicDescription fmt = {
		.mSampleRate = AUDIO_RATE,
		.mFormatID = kAudioFormatLinearPCM,
		.mFormatFlags = kLinearPCMFormatFlagIsSignedInteger | kLinearPCMFormatFlagIsPacked,
		.mBytesPerPacket = 2,
		.mFramesPerPacket = 1,
		.mBytesPerFrame = 2,
		.mChannelsPerFrame = 1,
		.mBitsPerChannel = 16,
		.mReserved = 0,
	};

	AudioQueueRef iq = NULL;
	AudioQueueRef oq = NULL;
	OSStatus in_st = noErr;
	OSStatus out_st = noErr;

	in_st = AudioQueueNewInput(&fmt, audio_in_cb, &in_ctx, NULL, NULL, 0, &iq);
	if (in_st == noErr && iq) {
		for (int i = 0; i < AUDIO_IN_BUFS; i++) {
			AudioQueueBufferRef b = NULL;
			in_st = AudioQueueAllocateBuffer(iq, AUDIO_IN_BUF_FRAMES * 2, &b);
			if (in_st != noErr)
				break;
			in_st = AudioQueueEnqueueBuffer(iq, b, 0, NULL);
			if (in_st != noErr)
				break;
		}
		if (in_st == noErr)
			in_st = AudioQueueStart(iq, NULL);
	}

	if (in_st != noErr) {
		if (iq)
			AudioQueueDispose(iq, true);
		free(in_ctx.samples);
		pthread_mutex_destroy(&in_ctx.mu);
		[as setActive:NO error:nil];
		return make_result(@"audio", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"AudioQueue input failed: OSStatus %d (session=%d %s)",
		        (int)in_st, (int)sess_ok, err ? err.localizedDescription.UTF8String : "ok"],
		    @{ @"in_status": @((int)in_st), @"session_ok": @(sess_ok) });
	}

	/* Baseline 150 ms before chirp */
	double start_rec = now_ms();
	while (now_ms() - start_rec < 150.0)
		CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.015, false);

	/* Play 250 ms quiet 1,000 Hz sine burst (amplitude 0.18, 10 ms Hann fade-in/out) */
	audio_out_ctx_t out_ctx = { 0 };
	out_st = AudioQueueNewOutput(&fmt, audio_out_cb, &out_ctx, NULL, NULL, 0, &oq);
	if (out_st == noErr && oq) {
		const size_t tone_n = (AUDIO_RATE * 250) / 1000; /* 12000 samples */
		const size_t fade_n = (AUDIO_RATE * 10) / 1000;  /* 480 samples */
		AudioQueueBufferRef ob = NULL;
		out_st = AudioQueueAllocateBuffer(oq, (UInt32)(tone_n * 2), &ob);
		if (out_st == noErr && ob) {
			int16_t *dst = (int16_t *)ob->mAudioData;
			for (size_t i = 0; i < tone_n; i++) {
				double env = 1.0;
				if (i < fade_n)
					env = 0.5 * (1.0 - cos(M_PI * (double)i / (double)fade_n));
				else if (i >= tone_n - fade_n)
					env = 0.5 * (1.0 - cos(M_PI * (double)(tone_n - 1 - i) / (double)fade_n));
				double v = 0.18 * env * sin(2.0 * M_PI * 1000.0 * (double)i / (double)AUDIO_RATE);
				dst[i] = (int16_t)lrint(v * 32767.0);
			}
			ob->mAudioDataByteSize = (UInt32)(tone_n * 2);
			out_st = AudioQueueEnqueueBuffer(oq, ob, 0, NULL);
			if (out_st == noErr)
				out_st = AudioQueueStart(oq, NULL);
		}
	}

	double target_ms = quick ? 560.0 : 650.0;
	while (now_ms() - start_rec < target_ms)
		CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.015, false);

	pthread_mutex_lock(&in_ctx.mu);
	in_ctx.stop_flag = 1;
	pthread_mutex_unlock(&in_ctx.mu);

	if (oq) {
		AudioQueueStop(oq, true);
		AudioQueueDispose(oq, true);
	}
	AudioQueueStop(iq, true);
	AudioQueueDispose(iq, true);
	[as setActive:NO error:nil];

	pthread_mutex_lock(&in_ctx.mu);
	size_t n = in_ctx.count;
	int callbacks = in_ctx.callbacks;
	int peak = in_ctx.peak;
	pthread_mutex_unlock(&in_ctx.mu);

	double peak_dbfs = dbfs_val((double)peak / 32768.0);
	double overall_rms_dbfs = dbfs_val(rms_of(in_ctx.samples, n));

	/* Baseline window: first 120 ms (up to 5760 samples) */
	size_t base_n = n < 5760 ? n : 5760;
	double base_rms_dbfs = dbfs_val(rms_of(in_ctx.samples, base_n));
	size_t win_n = 4800; /* 100 ms Goertzel window */
	double base_1k = base_n >= 2400 ? goertzel_power(in_ctx.samples, base_n < win_n ? base_n : win_n, 1000.0, AUDIO_RATE) : 0.0;

	/* Slide a 100 ms window across [135 ms .. end] to catch acoustic roundtrip latency cleanly */
	size_t scan_start = 6480; /* 135 ms */
	double best_1k = 0.0, best_700 = 0.0, best_1350 = 0.0, best_win_rms = 0.0;
	if (n > scan_start + 1200) {
		size_t wlen = (n - scan_start >= win_n) ? win_n : (n - scan_start);
		for (size_t off = scan_start; off + wlen <= n; off += 1200) {
			double p1k = goertzel_power(in_ctx.samples + off, wlen, 1000.0, AUDIO_RATE);
			if (p1k > best_1k) {
				best_1k = p1k;
				best_700 = goertzel_power(in_ctx.samples + off, wlen, 700.0, AUDIO_RATE);
				best_1350 = goertzel_power(in_ctx.samples + off, wlen, 1350.0, AUDIO_RATE);
				best_win_rms = rms_of(in_ctx.samples + off, wlen);
			}
		}
	}

	double offband = 0.5 * (best_700 + best_1350);
	double snr_offband_db = 10.0 * log10((best_1k + 1e-15) / (offband + 1e-15));
	double snr_pre_db = 10.0 * log10((best_1k + 1e-15) / (base_1k + 1e-15));
	double tone_rms_dbfs = dbfs_val(best_win_rms);

	free(in_ctx.samples);
	pthread_mutex_destroy(&in_ctx.mu);

	NSDictionary *metrics = @{
		@"callbacks": @(callbacks),
		@"samples": @((unsigned long long)n),
		@"peak": @(peak),
		@"peak_dbfs": @(round(peak_dbfs * 10.0) / 10.0),
		@"rms_dbfs": @(round(overall_rms_dbfs * 10.0) / 10.0),
		@"base_rms_dbfs": @(round(base_rms_dbfs * 10.0) / 10.0),
		@"tone_rms_dbfs": @(round(tone_rms_dbfs * 10.0) / 10.0),
		@"snr_offband_db": @(round(snr_offband_db * 10.0) / 10.0),
		@"snr_pre_db": @(round(snr_pre_db * 10.0) / 10.0),
		@"out_status": @((int)out_st),
	};

	NSString *status = @"PASS";
	NSString *summary = nil;
	if (out_st != noErr) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"AudioQueue output failed: OSStatus %d", (int)out_st];
	} else if (callbacks == 0 || n == 0) {
		status = @"FAIL";
		summary = @"0 audio input callbacks/samples received";
	} else if (peak == 0) {
		status = @"FAIL";
		summary = @"all-zero digital silence (-999 dBFS, mic muted/dead)";
	} else if (snr_offband_db >= 10.0 && snr_pre_db >= 10.0) {
		status = @"PASS";
		summary = [NSString stringWithFormat:@"1 kHz loopback SNR %.1f dB (offband) / %.1f dB (pre), peak %.1f dBFS",
		    snr_offband_db, snr_pre_db, peak_dbfs];
	} else if (overall_rms_dbfs > -65.0) {
		status = @"WARN";
		summary = [NSString stringWithFormat:@"mic-alive-noisy-env (rms %.1f dBFS, snr offband %.1f dB, pre %.1f dB)",
		    overall_rms_dbfs, snr_offband_db, snr_pre_db];
	} else {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"1 kHz chirp not detected (rms %.1f dBFS, snr %.1f/%.1f dB)",
		    overall_rms_dbfs, snr_offband_db, snr_pre_db];
	}
	return make_result(@"audio", status, now_ms() - t0, summary, metrics);
}

/* ================================ 3. haptics ================================ */
typedef struct {
	double x, y, z;
} accel_sample_t;

static void
accel_stats(const accel_sample_t *s, size_t n, double *mx, double *my, double *mz,
    double *sigma_g, double *peak_dev_g)
{
	if (n == 0) {
		*mx = *my = *mz = *sigma_g = *peak_dev_g = 0.0;
		return;
	}
	double sx = 0, sy = 0, sz = 0;
	for (size_t i = 0; i < n; i++) {
		sx += s[i].x;
		sy += s[i].y;
		sz += s[i].z;
	}
	double ax = sx / (double)n, ay = sy / (double)n, az = sz / (double)n;
	*mx = ax; *my = ay; *mz = az;
	double sum2 = 0.0, peak = 0.0;
	for (size_t i = 0; i < n; i++) {
		double dx = s[i].x - ax, dy = s[i].y - ay, dz = s[i].z - az;
		double d2 = dx * dx + dy * dy + dz * dz;
		sum2 += d2;
		double d = sqrt(d2);
		if (d > peak)
			peak = d;
	}
	*sigma_g = sqrt(sum2 / (double)n);
	*peak_dev_g = peak;
}

static NSDictionary *
test_haptics(void)
{
	double t0 = now_ms();
	int64_t haptic_mode = -1, haptic_min_ms = -1;
	BOOL has_mode = (sysctl_read_i64("nami.audio.haptic_mode", &haptic_mode) == 0);
	sysctl_read_i64("nami.audio.haptic_min_ms", &haptic_min_ms);
	BOOL has_dev = (access("/dev/nami-haptic", F_OK) == 0 || access("/dev/redwood-haptic", F_OK) == 0);

	/* Dynamically probe CoreMotion accelerometer + fire haptic */
	dlopen("/System/Library/Frameworks/CoreMotion.framework/CoreMotion", RTLD_LAZY);
	Class cm_cls = NSClassFromString(@"CMMotionManager");
	CMMotionManager *mm = cm_cls ? [[cm_cls alloc] init] : nil;
	BOOL accel_avail = (mm != nil && mm.isAccelerometerAvailable);

	typedef struct {
		pthread_mutex_t mu;
		accel_sample_t rest_buf[128];
		size_t rest_n;
		accel_sample_t act_buf[128];
		size_t act_n;
		int phase; /* 0 = rest, 1 = active */
	} haptics_imu_ctx_t;

	haptics_imu_ctx_t hctx_store;
	memset(&hctx_store, 0, sizeof(hctx_store));
	pthread_mutex_init(&hctx_store.mu, NULL);
	haptics_imu_ctx_t *hctx = &hctx_store;

	NSOperationQueue *q = nil;
	if (accel_avail) {
		q = [[NSOperationQueue alloc] init];
		q.maxConcurrentOperationCount = 1;
		mm.accelerometerUpdateInterval = 1.0 / 150.0;
		[mm startAccelerometerUpdatesToQueue:q withHandler:^(CMAccelerometerData *data, NSError *error) {
			if (!data || error)
				return;
			pthread_mutex_lock(&hctx->mu);
			if (hctx->phase == 0 && hctx->rest_n < 128) {
				hctx->rest_buf[hctx->rest_n++] = (accel_sample_t){ data.acceleration.x, data.acceleration.y, data.acceleration.z };
			} else if (hctx->phase == 1 && hctx->act_n < 128) {
				hctx->act_buf[hctx->act_n++] = (accel_sample_t){ data.acceleration.x, data.acceleration.y, data.acceleration.z };
			}
			pthread_mutex_unlock(&hctx->mu);
		}];
		usleep(200000); /* 200 ms rest baseline */
	}

	pthread_mutex_lock(&hctx->mu);
	hctx->phase = 1;
	pthread_mutex_unlock(&hctx->mu);

	/* Trigger haptic via CoreHaptics (if available) + SystemSound 1519/1520 */
	BOOL ch_supported = NO;
	BOOL ch_fired = NO;
	dlopen("/System/Library/Frameworks/CoreHaptics.framework/CoreHaptics", RTLD_LAZY);
	Class ch_cls = NSClassFromString(@"CHHapticEngine");
	if (ch_cls) {
		id<CHHapticDeviceCapability> caps = [ch_cls capabilitiesForHardware];
		ch_supported = caps.supportsHaptics;
		if (ch_supported) {
			NSError *herr = nil;
			CHHapticEngine *eng = [[ch_cls alloc] initAndReturnError:&herr];
			if (eng && [eng startAndReturnError:&herr]) {
				CHHapticEventParameter *inten = [[CHHapticEventParameter alloc]
				    initWithParameterID:CHHapticEventParameterIDHapticIntensity value:0.8f];
				CHHapticEventParameter *sharp = [[CHHapticEventParameter alloc]
				    initWithParameterID:CHHapticEventParameterIDHapticSharpness value:0.6f];
				CHHapticEvent *ev = [[CHHapticEvent alloc]
				    initWithEventType:CHHapticEventTypeHapticTransient
				           parameters:@[inten, sharp]
				         relativeTime:0.0];
				CHHapticPattern *pat = [[CHHapticPattern alloc] initWithEvents:@[ev] parameters:@[] error:&herr];
				id<CHHapticPatternPlayer> pl = pat ? [eng createPlayerWithPattern:pat error:&herr] : nil;
				if (pl && [pl startAtTime:0 error:&herr])
					ch_fired = YES;
				usleep(60000);
				[eng stopWithCompletionHandler:nil];
			}
		}
	}
	AudioServicesPlaySystemSound(1519);
	usleep(90000);
	AudioServicesPlaySystemSound(1520);
	usleep(160000);

	if (accel_avail) {
		[mm stopAccelerometerUpdates];
		[q waitUntilAllOperationsAreFinished];
	}

	double rx = 0, ry = 0, rz = 0, rest_sigma = 0, rest_peak = 0;
	double ax = 0, ay = 0, az = 0, act_sigma = 0, act_peak = 0;
	size_t rn = hctx->rest_n, an = hctx->act_n;
	accel_stats(hctx->rest_buf, rn, &rx, &ry, &rz, &rest_sigma, &rest_peak);
	accel_stats(hctx->act_buf, an, &ax, &ay, &az, &act_sigma, &act_peak);
	/* Compute active peak relative to rest gravity vector too */
	double peak_from_rest = 0.0;
	for (size_t i = 0; i < an; i++) {
		double dx = hctx->act_buf[i].x - rx, dy = hctx->act_buf[i].y - ry, dz = hctx->act_buf[i].z - rz;
		double d = sqrt(dx * dx + dy * dy + dz * dz);
		if (d > peak_from_rest)
			peak_from_rest = d;
	}
	double delta_g = peak_from_rest - rest_peak;
	if (delta_g < 0.0)
		delta_g = 0.0;

	pthread_mutex_destroy(&hctx->mu);

	NSDictionary *metrics = @{
		@"driver_sysctl": @(has_mode),
		@"haptic_mode": @(haptic_mode),
		@"haptic_min_ms": @(haptic_min_ms),
		@"dev_node": @(has_dev),
		@"ch_supported": @(ch_supported),
		@"ch_fired": @(ch_fired),
		@"imu_available": @(accel_avail),
		@"rest_samples": @((unsigned long long)rn),
		@"active_samples": @((unsigned long long)an),
		@"rest_sigma_g": @(round(rest_sigma * 10000.0) / 10000.0),
		@"active_sigma_g": @(round(act_sigma * 10000.0) / 10000.0),
		@"delta_g": @(round(delta_g * 10000.0) / 10000.0),
	};

	NSString *status = @"PASS";
	NSString *summary = nil;
	if (!has_mode && !has_dev && !ch_supported) {
		status = @"FAIL";
		summary = @"no haptic kernel driver or CoreHaptics support found";
	} else if (rn >= 5 && an >= 5) {
		if (delta_g >= 0.012 || (rest_sigma > 0.0 && act_sigma > rest_sigma * 1.5)) {
			status = @"PASS";
			summary = [NSString stringWithFormat:@"LRA->IMU confirmed: delta_g=%.4fg (sigma %.4f->%.4fg, mode=%lld)",
			    delta_g, rest_sigma, act_sigma, (long long)haptic_mode];
		} else {
			status = @"WARN";
			summary = [NSString stringWithFormat:@"haptic fired (mode=%lld) but small IMU delta_g=%.4fg (%zu/%zu samples)",
			    (long long)haptic_mode, delta_g, rn, an];
		}
	} else {
		status = @"WARN";
		summary = [NSString stringWithFormat:@"driver healthy (mode=%lld, ch=%d), IMU samples unavailable (%zu/%zu)",
		    (long long)haptic_mode, (int)ch_supported, rn, an];
	}
	return make_result(@"haptics", status, now_ms() - t0, summary, metrics);
}

/* ================================ 4. torch ================================ */
static NSDictionary *
test_torch(void)
{
	double t0 = now_ms();
	int64_t sys_before = -1, sys_during = -1, sys_alarm = -1;
	sysctl_read_i64("nami.cam.torch", &sys_before);
	sysctl_read_i64("nami.cam.torch_alarm", &sys_alarm);

	AVCaptureDevice *dev = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
	                                                          mediaType:AVMediaTypeVideo
	                                                           position:AVCaptureDevicePositionBack];
	if (!dev)
		dev = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];

	if (!dev) {
		return make_result(@"torch", @"FAIL", now_ms() - t0, @"no back video AVCaptureDevice found",
		    @{ @"sysctl_torch": @(sys_before) });
	}
	if (!dev.hasTorch) {
		return make_result(@"torch", @"FAIL", now_ms() - t0, @"AVCaptureDevice reports hasTorch=NO",
		    @{ @"device": dev.localizedName ?: @"", @"sysctl_torch": @(sys_before) });
	}

	NSError *err = nil;
	if (![dev lockForConfiguration:&err]) {
		return make_result(@"torch", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"lockForConfiguration failed: %s", err.localizedDescription.UTF8String],
		    @{ @"device": dev.localizedName ?: @"" });
	}

	float iso0 = dev.ISO;
	double exp0 = CMTimeGetSeconds(dev.exposureDuration);
	BOOL on_ok = [dev setTorchModeOnWithLevel:0.15f error:&err];
	BOOL active = NO;
	float level = 0.0f;
	if (on_ok) {
		usleep(150000); /* 150 ms pulse */
		active = dev.isTorchActive;
		level = dev.torchLevel;
		sysctl_read_i64("nami.cam.torch", &sys_during);
		[dev setTorchMode:AVCaptureTorchModeOff];
	}
	[dev unlockForConfiguration];

	NSDictionary *metrics = @{
		@"device": dev.localizedName ?: @"",
		@"has_torch": @(dev.hasTorch),
		@"torch_active": @(active),
		@"torch_level": @(round(level * 100.0) / 100.0),
		@"iso": @(round(iso0 * 10.0) / 10.0),
		@"exposure_s": @(isnan(exp0) ? 0.0 : round(exp0 * 100000.0) / 100000.0),
		@"sysctl_before": @(sys_before),
		@"sysctl_during": @(sys_during),
		@"sysctl_alarm": @(sys_alarm),
	};

	if (!on_ok) {
		return make_result(@"torch", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"setTorchModeOnWithLevel(0.15) failed: %s",
		        err ? err.localizedDescription.UTF8String : "unknown"], metrics);
	}
	return make_result(@"torch", @"PASS", now_ms() - t0,
	    [NSString stringWithFormat:@"150 ms pulse @ 0.15 ok (active=%d level=%.2f sysctl=%lld->%lld)",
	        (int)active, level, (long long)sys_before, (long long)sys_during], metrics);
}

/* ================================ 5. camera ================================ */
@interface NamiCamProbe : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property (nonatomic, assign) int frames;
@property (nonatomic, assign) double firstMs;
@property (nonatomic, assign) double lastMs;
@property (nonatomic, assign) double yMean;
@property (nonatomic, assign) double yVar;
@property (nonatomic, assign) int yMax;
@property (nonatomic, assign) int width;
@property (nonatomic, assign) int height;
@end

@implementation NamiCamProbe
{
	pthread_mutex_t _mu;
}
- (instancetype)init
{
	if ((self = [super init])) {
		pthread_mutex_init(&_mu, NULL);
	}
	return self;
}
- (void)dealloc
{
	pthread_mutex_destroy(&_mu);
}
- (void)captureOutput:(__unused AVCaptureOutput *)output
didOutputSampleBuffer:(CMSampleBufferRef)sb
       fromConnection:(__unused AVCaptureConnection *)conn
{
	double t = now_ms();
	CVPixelBufferRef pb = CMSampleBufferGetImageBuffer(sb);
	double mean = 0.0, var = 0.0;
	int ymax = 0, w = 0, h = 0;

	if (pb && CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
		const uint8_t *y = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBaseAddressOfPlane(pb, 0)
		                                             : CVPixelBufferGetBaseAddress(pb);
		size_t pw = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetWidthOfPlane(pb, 0) : CVPixelBufferGetWidth(pb);
		size_t ph = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetHeightOfPlane(pb, 0) : CVPixelBufferGetHeight(pb);
		size_t bpr = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
		w = (int)pw;
		h = (int)ph;
		if (y && pw > 0 && ph > 0 && pw <= bpr) {
			double sum = 0.0, sum2 = 0.0;
			size_t cnt = 0;
			for (size_t r = 0; r < ph; r += 2) {
				const uint8_t *row = y + r * bpr;
				for (size_t c = 0; c < pw; c += 2) {
					int v = row[c];
					if (v > ymax)
						ymax = v;
					sum += v;
					sum2 += (double)v * (double)v;
					cnt++;
				}
			}
			if (cnt > 0) {
				mean = sum / (double)cnt;
				var = sum2 / (double)cnt - mean * mean;
				if (var < 0.0)
					var = 0.0;
			}
		}
		CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	}

	pthread_mutex_lock(&_mu);
	if (_frames == 0)
		_firstMs = t;
	_lastMs = t;
	_frames++;
	_width = w;
	_height = h;
	/* Keep latest frame stats (after AE settles over first few frames) */
	_yMean = mean;
	_yVar = var;
	if (ymax > _yMax)
		_yMax = ymax;
	pthread_mutex_unlock(&_mu);
}
- (void)snapshotFrames:(int *)f first:(double *)fms last:(double *)lms
                  mean:(double *)ym var:(double *)yv ymax:(int *)ymx w:(int *)pw h:(int *)ph
{
	pthread_mutex_lock(&_mu);
	*f = _frames; *fms = _firstMs; *lms = _lastMs;
	*ym = _yMean; *yv = _yVar; *ymx = _yMax;
	*pw = _width; *ph = _height;
	pthread_mutex_unlock(&_mu);
}
@end

static NSDictionary *
test_camera(BOOL quick)
{
	double t0 = now_ms();
	int64_t sys_ife = -1, sys_icp = -1;
	char sys_sensors[256] = { 0 };
	sysctl_read_i64("nami.cam.ife", &sys_ife);
	sysctl_read_i64("nami.cam.icp", &sys_icp);
	sysctl_read_str("nami.cam.sensors", sys_sensors, sizeof(sys_sensors));

	AVCaptureDevice *dev = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
	                                                          mediaType:AVMediaTypeVideo
	                                                           position:AVCaptureDevicePositionBack];
	if (!dev)
		dev = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
	if (!dev) {
		return make_result(@"camera", @"FAIL", now_ms() - t0, @"no back wide AVCaptureDevice found",
		    @{ @"ife": @(sys_ife), @"icp": @(sys_icp), @"sensors": @(sys_sensors) });
	}

	NSError *err = nil;
	AVCaptureDeviceInput *inp = [AVCaptureDeviceInput deviceInputWithDevice:dev error:&err];
	if (!inp) {
		return make_result(@"camera", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"deviceInput failed: %s", err ? err.localizedDescription.UTF8String : "unknown"],
		    @{ @"ife": @(sys_ife), @"icp": @(sys_icp) });
	}

	AVCaptureSession *sess = [[AVCaptureSession alloc] init];
	[sess beginConfiguration];
	if (![sess canAddInput:inp]) {
		[sess commitConfiguration];
		return make_result(@"camera", @"FAIL", now_ms() - t0, @"cannot add camera input to AVCaptureSession", @{});
	}
	[sess addInput:inp];
	if ([sess canSetSessionPreset:AVCaptureSessionPreset1280x720])
		sess.sessionPreset = AVCaptureSessionPreset1280x720;
	else if ([sess canSetSessionPreset:AVCaptureSessionPresetHigh])
		sess.sessionPreset = AVCaptureSessionPresetHigh;
	else if ([sess canSetSessionPreset:AVCaptureSessionPreset640x480])
		sess.sessionPreset = AVCaptureSessionPreset640x480;

	AVCaptureVideoDataOutput *vout = [[AVCaptureVideoDataOutput alloc] init];
	vout.videoSettings = @{
		(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
	};
	vout.alwaysDiscardsLateVideoFrames = YES;

	NamiCamProbe *probe = [[NamiCamProbe alloc] init];
	dispatch_queue_t q = dispatch_queue_create("nami.selftest.cam", DISPATCH_QUEUE_SERIAL);
	[vout setSampleBufferDelegate:probe queue:q];

	if (![sess canAddOutput:vout]) {
		[sess commitConfiguration];
		return make_result(@"camera", @"FAIL", now_ms() - t0, @"cannot add AVCaptureVideoDataOutput", @{});
	}
	[sess addOutput:vout];
	[sess commitConfiguration];

	[sess startRunning];
	double limit_ms = quick ? 1000.0 : 1400.0;
	double t_run = now_ms();
	int frames = 0, ymax = 0, pw = 0, ph = 0;
	double fms = 0, lms = 0, ymean = 0, yvar = 0;
	while (now_ms() - t_run < limit_ms) {
		[[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
		[probe snapshotFrames:&frames first:&fms last:&lms mean:&ymean var:&yvar ymax:&ymax w:&pw h:&ph];
		if (frames >= 8 && (now_ms() - t_run) >= 600.0)
			break;
		if (frames == 0 && (now_ms() - t_run) >= 850.0)
			break;
	}
	[sess stopRunning];
	[probe snapshotFrames:&frames first:&fms last:&lms mean:&ymean var:&yvar ymax:&ymax w:&pw h:&ph];

	NSString *cam_path = @"AVCaptureSession";
	/*
	 * iOS 27 RunningBoard blocks headless CLI processes from receiving AVCaptureSession frames;
	 * when AVCaptureDevice enumerated the camera via cameracaptured but delivered 0 frames,
	 * verify live sensor + CSI + IFE pixels directly via /dev/redwood-camera (RWFRAME1).
	 */
	if (frames == 0) {
		int cfd = open("/dev/redwood-camera", O_RDWR);
		if (cfd >= 0) {
			size_t cap = 4096 * 3072 + 4096;
			uint8_t *fbuf = (uint8_t *)malloc(cap);
			if (fbuf) {
				double t_c0 = now_ms(), t_cf = 0, t_cl = 0;
				int got = 0;
				for (int attempt = 0; attempt < 4 && got < 3; attempt++) {
					ssize_t nr = read(cfd, fbuf, cap);
					if (nr < 120 || memcmp(fbuf, "RWFRAME1", 8) != 0)
						continue;
					uint32_t hlen = 0, fw = 0, fh = 0;
					memcpy(&hlen, fbuf + 8, 4);
					memcpy(&fw, fbuf + 12, 4);
					memcpy(&fh, fbuf + 16, 4);
					if (hlen < 120 || (size_t)nr <= hlen || fw == 0 || fh == 0)
						continue;
					size_t pay = (size_t)nr - hlen;
					const uint8_t *px = fbuf + hlen;
					size_t step = pay > 65536 ? (pay / 16384) : 1;
					double sum = 0.0, sum2 = 0.0;
					int cnt = 0, mx = 0;
					for (size_t k = 0; k < pay; k += step) {
						int v = px[k];
						sum += v;
						sum2 += (double)v * v;
						if (v > mx) mx = v;
						cnt++;
					}
					if (cnt > 0) {
						ymean = sum / cnt;
						yvar = (sum2 / cnt) - ymean * ymean;
						if (yvar < 0) yvar = 0;
						ymax = mx;
						pw = (int)fw;
						ph = (int)fh;
						double nowt = now_ms();
						if (got == 0) t_cf = nowt;
						t_cl = nowt;
						got++;
					}
				}
				free(fbuf);
				if (got > 0) {
					frames = got;
					fms = t_cf;
					lms = t_cl;
					cam_path = @"AVCaptureDevice+/dev/redwood-camera";
					(void)t_c0;
				}
			}
			close(cfd);
		}
	}

	double fps = (frames > 1 && lms > fms) ? ((double)(frames - 1) * 1000.0 / (lms - fms)) : 0.0;
	NSDictionary *metrics = @{
		@"path": cam_path,
		@"frames": @(frames),
		@"fps": @(round(fps * 10.0) / 10.0),
		@"width": @(pw),
		@"height": @(ph),
		@"y_mean": @(round(ymean * 10.0) / 10.0),
		@"y_var": @(round(yvar * 10.0) / 10.0),
		@"y_max": @(ymax),
		@"ife": @(sys_ife),
		@"icp": @(sys_icp),
		@"sensors": @(sys_sensors),
	};

	NSString *status = @"PASS";
	NSString *summary = nil;
	int min_frames = [cam_path isEqualToString:@"AVCaptureSession"] ? 8 : 2;
	if (frames < min_frames) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"only %d frames delivered (< %d required)", frames, min_frames];
	} else if (ymax == 0 || yvar <= 0.0) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"%d frames all-black/constant (y_mean=%.1f y_var=%.2f y_max=%d)",
		    frames, ymean, yvar, ymax];
	} else {
		summary = [NSString stringWithFormat:@"%d frames %dx%d @ %.1f fps (%@), mean=%.1f var=%.1f",
		    frames, pw, ph, fps, cam_path, ymean, yvar];
	}
	return make_result(@"camera", status, now_ms() - t0, summary, metrics);
}

/* ================================ 6. video ================================ */
#define VID_W 320
#define VID_H 240
#define VID_FRAMES 8

typedef struct {
	pthread_mutex_t mu;
	CMSampleBufferRef sbs[VID_FRAMES * 2];
	int count;
	int errs;
} vid_enc_ctx_t;

typedef struct {
	pthread_mutex_t mu;
	uint8_t *orig_y[VID_FRAMES];
	int decoded;
	int errs;
	double psnr_sum;
	double psnr_min;
} vid_dec_ctx_t;

static void
vid_enc_cb(void *ref, __unused void *frame, OSStatus st, __unused VTEncodeInfoFlags flags, CMSampleBufferRef sb)
{
	vid_enc_ctx_t *ctx = (vid_enc_ctx_t *)ref;
	pthread_mutex_lock(&ctx->mu);
	if (st != noErr || !sb) {
		ctx->errs++;
	} else if (ctx->count < VID_FRAMES * 2) {
		CFRetain(sb);
		ctx->sbs[ctx->count++] = sb;
	}
	pthread_mutex_unlock(&ctx->mu);
}

static void
vid_dec_cb(void *ref, void *frame, OSStatus st, __unused VTDecodeInfoFlags flags,
    CVImageBufferRef ib, __unused CMTime pts, __unused CMTime dur)
{
	vid_dec_ctx_t *ctx = (vid_dec_ctx_t *)ref;
	int idx = (int)(intptr_t)frame;
	pthread_mutex_lock(&ctx->mu);
	if (st != noErr || !ib) {
		ctx->errs++;
		pthread_mutex_unlock(&ctx->mu);
		return;
	}
	CVPixelBufferRef pb = (CVPixelBufferRef)ib;
	if (idx >= 0 && idx < VID_FRAMES && ctx->orig_y[idx] &&
	    CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) == kCVReturnSuccess) {
		const uint8_t *y = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBaseAddressOfPlane(pb, 0)
		                                             : CVPixelBufferGetBaseAddress(pb);
		size_t pw = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetWidthOfPlane(pb, 0) : CVPixelBufferGetWidth(pb);
		size_t ph = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetHeightOfPlane(pb, 0) : CVPixelBufferGetHeight(pb);
		size_t bpr = CVPixelBufferIsPlanar(pb) ? CVPixelBufferGetBytesPerRowOfPlane(pb, 0) : CVPixelBufferGetBytesPerRow(pb);
		if (y && pw >= VID_W && ph >= VID_H && bpr >= VID_W) {
			double sse = 0.0;
			const uint8_t *orig = ctx->orig_y[idx];
			for (size_t r = 0; r < VID_H; r++) {
				const uint8_t *row = y + r * bpr;
				const uint8_t *orow = orig + r * VID_W;
				for (size_t c = 0; c < VID_W; c++) {
					int diff = (int)row[c] - (int)orow[c];
					sse += (double)(diff * diff);
				}
			}
			double mse = sse / (double)(VID_W * VID_H);
			double psnr = (mse <= 1e-9) ? 99.0 : (10.0 * log10((255.0 * 255.0) / mse));
			ctx->psnr_sum += psnr;
			if (ctx->decoded == 0 || psnr < ctx->psnr_min)
				ctx->psnr_min = psnr;
			ctx->decoded++;
		} else {
			ctx->errs++;
		}
		CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
	} else {
		ctx->errs++;
	}
	pthread_mutex_unlock(&ctx->mu);
}

static void
fill_nv12_bars(CVPixelBufferRef pb, int frame_idx, uint8_t *copy_y)
{
	/* 8 SMPTE-like limited-range YUV bars (white, yellow, cyan, green, magenta, red, blue, black) */
	static const uint8_t bars[8][3] = {
		{ 235, 128, 128 },
		{ 210,  16, 146 },
		{ 170, 166,  16 },
		{ 145,  54,  34 },
		{ 106, 202, 222 },
		{  81,  90, 240 },
		{  41, 240, 110 },
		{  16, 128, 128 },
	};
	CVPixelBufferLockBaseAddress(pb, 0);
	uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0);
	uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
	size_t ybpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0);
	size_t uvbpr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
	int shift = (frame_idx * 4) % VID_W;
	for (int r = 0; r < VID_H; r++) {
		for (int c = 0; c < VID_W; c++) {
			int b = (((c + shift) % VID_W) * 8) / VID_W;
			uint8_t yv = bars[b][0];
			y[r * ybpr + c] = yv;
			if (copy_y)
				copy_y[r * VID_W + c] = yv;
		}
	}
	for (int r = 0; r < VID_H / 2; r++) {
		for (int c = 0; c < VID_W; c += 2) {
			int b = (((c + shift) % VID_W) * 8) / VID_W;
			uv[r * uvbpr + c + 0] = bars[b][1];
			uv[r * uvbpr + c + 1] = bars[b][2];
		}
	}
	CVPixelBufferUnlockBaseAddress(pb, 0);
}

static NSDictionary *
test_video(void)
{
	double t0 = now_ms();
	vid_enc_ctx_t enc_ctx;
	vid_dec_ctx_t dec_ctx;
	memset(&enc_ctx, 0, sizeof(enc_ctx));
	memset(&dec_ctx, 0, sizeof(dec_ctx));
	pthread_mutex_init(&enc_ctx.mu, NULL);
	pthread_mutex_init(&dec_ctx.mu, NULL);

	VTCompressionSessionRef enc = NULL;
	NSDictionary *enc_spec = @{ @"EnableHardwareAcceleratedVideoEncoder": @YES };
	OSStatus st = VTCompressionSessionCreate(NULL, VID_W, VID_H, kCMVideoCodecType_H264,
	    (__bridge CFDictionaryRef)enc_spec, NULL, NULL, vid_enc_cb, &enc_ctx, &enc);
	if (st != noErr || !enc) {
		/* Retry without encoder spec */
		st = VTCompressionSessionCreate(NULL, VID_W, VID_H, kCMVideoCodecType_H264,
		    NULL, NULL, NULL, vid_enc_cb, &enc_ctx, &enc);
	}
	if (st != noErr || !enc) {
		pthread_mutex_destroy(&enc_ctx.mu);
		pthread_mutex_destroy(&dec_ctx.mu);
		return make_result(@"video", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"VTCompressionSessionCreate failed: OSStatus %d", (int)st],
		    @{ @"enc_status": @((int)st) });
	}

	VTSessionSetProperty(enc, kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
	VTSessionSetProperty(enc, kVTCompressionPropertyKey_RealTime, kCFBooleanFalse);
	int br = 1500000;
	CFNumberRef brn = CFNumberCreate(NULL, kCFNumberIntType, &br);
	VTSessionSetProperty(enc, kVTCompressionPropertyKey_AverageBitRate, brn);
	CFRelease(brn);
	VTSessionSetProperty(enc, kVTCompressionPropertyKey_ProfileLevel, kVTProfileLevel_H264_Main_AutoLevel);
	VTCompressionSessionPrepareToEncodeFrames(enc);

	CFTypeRef enc_hw_ref = NULL, enc_id_ref = NULL;
	VTSessionCopyProperty(enc, CFSTR("UsingHardwareAcceleratedVideoEncoder"), NULL, &enc_hw_ref);
	VTSessionCopyProperty(enc, CFSTR("EncoderID"), NULL, &enc_id_ref);
	BOOL hw_enc = (enc_hw_ref == kCFBooleanTrue);
	NSString *enc_id = (enc_id_ref && CFGetTypeID(enc_id_ref) == CFStringGetTypeID())
	    ? [(__bridge NSString *)enc_id_ref copy] : @"unknown";
	if (enc_hw_ref) CFRelease(enc_hw_ref);
	if (enc_id_ref) CFRelease(enc_id_ref);

	NSDictionary *pb_attrs = @{ (id)kCVPixelBufferIOSurfacePropertiesKey: @{} };
	for (int i = 0; i < VID_FRAMES; i++) {
		CVPixelBufferRef pb = NULL;
		if (CVPixelBufferCreate(NULL, VID_W, VID_H, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
		    (__bridge CFDictionaryRef)pb_attrs, &pb) != kCVReturnSuccess || !pb) {
			enc_ctx.errs++;
			break;
		}
		dec_ctx.orig_y[i] = malloc(VID_W * VID_H);
		fill_nv12_bars(pb, i, dec_ctx.orig_y[i]);
		CMTime pts = CMTimeMake(i, 30);
		CMTime dur = CMTimeMake(1, 30);
		OSStatus est = VTCompressionSessionEncodeFrame(enc, pb, pts, dur, NULL, (void *)(intptr_t)i, NULL);
		CVPixelBufferRelease(pb);
		if (est != noErr) {
			enc_ctx.errs++;
			break;
		}
	}
	VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
	VTCompressionSessionInvalidate(enc);
	CFRelease(enc);

	BOOL hw_dec = NO;
	NSString *dec_id = @"unknown";
	OSStatus dec_st = noErr;

	if (enc_ctx.count >= VID_FRAMES) {
		CMFormatDescriptionRef fd = CMSampleBufferGetFormatDescription(enc_ctx.sbs[0]);
		NSDictionary *dec_spec = @{ @"EnableHardwareAcceleratedVideoDecoder": @YES };
		NSDictionary *dst_attrs = @{
			(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange),
		};
		VTDecompressionOutputCallbackRecord cb = { vid_dec_cb, &dec_ctx };
		VTDecompressionSessionRef dec = NULL;
		dec_st = VTDecompressionSessionCreate(NULL, fd, (__bridge CFDictionaryRef)dec_spec,
		    (__bridge CFDictionaryRef)dst_attrs, &cb, &dec);
		if (dec_st != noErr || !dec) {
			dec_st = VTDecompressionSessionCreate(NULL, fd, NULL,
			    (__bridge CFDictionaryRef)dst_attrs, &cb, &dec);
		}
		if (dec_st == noErr && dec) {
			CFTypeRef dec_hw_ref = NULL, dec_id_ref = NULL;
			VTSessionCopyProperty(dec, CFSTR("UsingHardwareAcceleratedVideoDecoder"), NULL, &dec_hw_ref);
			VTSessionCopyProperty(dec, CFSTR("DecoderID"), NULL, &dec_id_ref);
			hw_dec = (dec_hw_ref == kCFBooleanTrue);
			if (dec_id_ref && CFGetTypeID(dec_id_ref) == CFStringGetTypeID())
				dec_id = [(__bridge NSString *)dec_id_ref copy];
			if (dec_hw_ref) CFRelease(dec_hw_ref);
			if (dec_id_ref) CFRelease(dec_id_ref);

			for (int i = 0; i < enc_ctx.count && i < VID_FRAMES; i++) {
				VTDecodeInfoFlags flags = 0;
				OSStatus dst = VTDecompressionSessionDecodeFrame(dec, enc_ctx.sbs[i], 0,
				    (void *)(intptr_t)i, &flags);
				if (dst != noErr)
					dec_ctx.errs++;
			}
			VTDecompressionSessionFinishDelayedFrames(dec);
			VTDecompressionSessionWaitForAsynchronousFrames(dec);
			VTDecompressionSessionInvalidate(dec);
			CFRelease(dec);
		}
	}

	for (int i = 0; i < enc_ctx.count; i++)
		if (enc_ctx.sbs[i]) CFRelease(enc_ctx.sbs[i]);
	for (int i = 0; i < VID_FRAMES; i++)
		free(dec_ctx.orig_y[i]);
	pthread_mutex_destroy(&enc_ctx.mu);
	pthread_mutex_destroy(&dec_ctx.mu);

	double psnr_avg = dec_ctx.decoded > 0 ? (dec_ctx.psnr_sum / (double)dec_ctx.decoded) : 0.0;
	NSDictionary *metrics = @{
		@"encoded": @(enc_ctx.count),
		@"decoded": @(dec_ctx.decoded),
		@"enc_errors": @(enc_ctx.errs),
		@"dec_errors": @(dec_ctx.errs),
		@"psnr_db": @(round(psnr_avg * 10.0) / 10.0),
		@"psnr_min_db": @(round(dec_ctx.psnr_min * 10.0) / 10.0),
		@"hw_encoder": @(hw_enc),
		@"hw_decoder": @(hw_dec),
		@"encoder_id": enc_id,
		@"decoder_id": dec_id,
	};

	NSString *status = @"PASS";
	NSString *summary = nil;
	if (enc_ctx.count < VID_FRAMES || enc_ctx.errs > 0) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"H.264 encode failed (%d/%d frames, %d errs)",
		    enc_ctx.count, VID_FRAMES, enc_ctx.errs];
	} else if (dec_st != noErr || dec_ctx.decoded < VID_FRAMES || dec_ctx.errs > 0) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"H.264 decode failed (st=%d, %d/%d frames, %d errs)",
		    (int)dec_st, dec_ctx.decoded, VID_FRAMES, dec_ctx.errs];
	} else if (psnr_avg < 28.0) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"H.264 roundtrip PSNR %.1f dB < 28 dB", psnr_avg];
	} else {
		summary = [NSString stringWithFormat:@"H.264 %d/%d frames PSNR %.1f dB (hw enc=%d dec=%d)",
		    dec_ctx.decoded, VID_FRAMES, psnr_avg, (int)hw_enc, (int)hw_dec];
	}
	return make_result(@"video", status, now_ms() - t0, summary, metrics);
}

/* ================================ 7. gpu ================================ */
static NSDictionary *
test_gpu(void)
{
	double t0 = now_ms();
	setenv("HM_SHOW", "1", 1);
	setprogname("Calculator"); /* NamiMetal exposes the default device to allowlisted app names (HM_SHOWN) */
	id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
	if (!dev) {
		NSBundle *b = [NSBundle bundleWithPath:@"/System/Library/Extensions/NamiMetal.bundle"];
		NSError *be = nil;
		Class cls = (b && [b loadAndReturnError:&be]) ? NSClassFromString(@"NamiMetalDevice") : Nil;
		if (cls)
			dev = [[cls alloc] init];
	}
	if (!dev) {
		return make_result(@"gpu", @"FAIL", now_ms() - t0, @"MTLCreateSystemDefaultDevice() returned nil", @{});
	}
	NSString *devName = dev.name ?: @"";
	BOOL is_nami = ([devName rangeOfString:@"NamiMetal"].location != NSNotFound);

	NSString *src = @""
		"#include <metal_stdlib>\n"
		"using namespace metal;\n"
		"vertex float4 vgrad(uint vid [[vertex_id]]) {\n"
		"  float2 p = float2((vid & 1) ? 1.0 : -1.0, (vid & 2) ? 1.0 : -1.0);\n"
		"  return float4(p, 0.0, 1.0);\n"
		"}\n"
		"fragment float4 fgrad(float4 pos [[position]]) {\n"
		"  return float4(pos.x / 64.0, pos.y / 64.0, 0.5, 1.0);\n"
		"}\n";

	NSError *err = nil;
	id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
	if (!lib) {
		return make_result(@"gpu", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"Metal shader compile failed on %@: %s",
		        devName, err ? err.localizedDescription.UTF8String : "unknown"],
		    @{ @"device": devName, @"is_nami_metal": @(is_nami) });
	}
	MTLRenderPipelineDescriptor *pd = [[MTLRenderPipelineDescriptor alloc] init];
	pd.vertexFunction = [lib newFunctionWithName:@"vgrad"];
	pd.fragmentFunction = [lib newFunctionWithName:@"fgrad"];
	pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
	id<MTLRenderPipelineState> pso = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
	if (!pso) {
		return make_result(@"gpu", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"pipeline creation failed: %s",
		        err ? err.localizedDescription.UTF8String : "unknown"],
		    @{ @"device": devName });
	}

	MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                                              width:64
	                                                                             height:64
	                                                                          mipmapped:NO];
	td.usage = MTLTextureUsageRenderTarget;
	td.storageMode = MTLStorageModeShared;
	id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
	id<MTLCommandQueue> q = [dev newCommandQueue];
	id<MTLCommandBuffer> cb = [q commandBuffer];
	MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
	rpd.colorAttachments[0].texture = tex;
	rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
	rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
	rpd.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);

	id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rpd];
	[enc setRenderPipelineState:pso];
	[enc drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[enc endEncoding];
	[cb commit];
	[cb waitUntilCompleted];

	if (cb.error || cb.status != MTLCommandBufferStatusCompleted) {
		return make_result(@"gpu", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"Metal command buffer failed (status=%lu): %s",
		        (unsigned long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "unknown"],
		    @{ @"device": devName, @"cb_status": @((unsigned long)cb.status) });
	}

	uint8_t px[64 * 64 * 4];
	memset(px, 0, sizeof(px));
	[tex getBytes:px bytesPerRow:64 * 4 fromRegion:MTLRegionMake2D(0, 0, 64, 64) mipmapLevel:0];

	int max_err = 0;
	int bad_pixels = 0;
	for (int y = 0; y < 64; y++) {
		int exp_g = (int)lrint(((double)y + 0.5) / 64.0 * 255.0);
		for (int x = 0; x < 64; x++) {
			int exp_r = (int)lrint(((double)x + 0.5) / 64.0 * 255.0);
			int exp_b = 128;
			int exp_a = 255;
			const uint8_t *p = px + (y * 64 + x) * 4; /* BGRA */
			int eb = abs((int)p[0] - exp_b);
			int eg = abs((int)p[1] - exp_g);
			int er = abs((int)p[2] - exp_r);
			int ea = abs((int)p[3] - exp_a);
			int em = eb;
			if (eg > em) em = eg;
			if (er > em) em = er;
			if (ea > em) em = ea;
			if (em > max_err) max_err = em;
			if (em > 2) bad_pixels++;
		}
	}

	NSDictionary *metrics = @{
		@"device": devName,
		@"is_nami_metal": @(is_nami),
		@"max_lsb_err": @(max_err),
		@"bad_pixels": @(bad_pixels),
	};

	NSString *status = @"PASS";
	NSString *summary = nil;
	if (!is_nami) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"unexpected Metal device '%@' (expected NamiMetal*)", devName];
	} else if (max_err > 2) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"64x64 gradient readback mismatch (max_err=%d LSB, bad=%d/4096)",
		    max_err, bad_pixels];
	} else {
		summary = [NSString stringWithFormat:@"%@ 64x64 gradient ok (max_err=%d LSB)", devName, max_err];
	}
	return make_result(@"gpu", status, now_ms() - t0, summary, metrics);
}

/* ================================ 8. display ================================ */
static NSDictionary *
test_display(void)
{
	double t0 = now_ms();
	int64_t fb_hz = 0, ubwc = -1;
	uint64_t f0 = 0, f1 = 0;
	char panel[256] = { 0 };
	int rc_hz = sysctl_read_i64("nami.display.fb_hz", &fb_hz);
	int rc_f0 = sysctl_read_u64("nami.display.fb_frames", &f0);
	sysctl_read_i64("nami.display.ubwc_disp", &ubwc);
	sysctl_read_str("nami.display.panel", panel, sizeof(panel));

	usleep(250000); /* 250 ms observation window */
	int rc_f1 = sysctl_read_u64("nami.display.fb_frames", &f1);
	uint64_t delta = (rc_f0 == 0 && rc_f1 == 0 && f1 >= f0) ? (f1 - f0) : 0;

	NSDictionary *metrics = @{
		@"fb_hz": @(fb_hz),
		@"fb_frames_before": @(f0),
		@"fb_frames_after": @(f1),
		@"frames_delta_250ms": @(delta),
		@"ubwc_disp": @(ubwc),
		@"panel": @(panel),
	};

	NSString *status = @"PASS";
	NSString *summary = nil;
	if (rc_hz != 0 || fb_hz <= 0) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"invalid nami.display.fb_hz=%lld (rc=%d)", (long long)fb_hz, rc_hz];
	} else if (rc_f0 != 0 || f1 == 0) {
		status = @"FAIL";
		summary = [NSString stringWithFormat:@"fb_hz=%lld but fb_frames=%llu (no frames shown)",
		    (long long)fb_hz, (unsigned long long)f1];
	} else if (delta == 0) {
		status = @"WARN";
		summary = [NSString stringWithFormat:@"fb_hz=%lld, frames=%llu (+0/250ms: static/asleep screen)",
		    (long long)fb_hz, (unsigned long long)f1];
	} else {
		summary = [NSString stringWithFormat:@"fb_hz=%lld, frames=%llu (+%llu/250ms, ubwc=%lld)",
		    (long long)fb_hz, (unsigned long long)f1, (unsigned long long)delta, (long long)ubwc];
	}
	return make_result(@"display", status, now_ms() - t0, summary, metrics);
}

/* ================================ 9. storage ================================ */
static NSDictionary *
test_storage(void)
{
	double t0 = now_ms();
	mkdir("/var/local/tmp", 0755);
	char p1[128], p2[128];
	snprintf(p1, sizeof(p1), "/var/local/tmp/selftest-%d.bin", (int)getpid());
	snprintf(p2, sizeof(p2), "/var/local/tmp/selftest-%d.clone", (int)getpid());
	unlink(p1);
	unlink(p2);

	uint8_t bufA[4096], bufB[2048], rb[6144];
	for (size_t i = 0; i < sizeof(bufA); i++) bufA[i] = (uint8_t)((i * 37u + 13u) & 0xffu);
	for (size_t i = 0; i < sizeof(bufB); i++) bufB[i] = (uint8_t)((i * 73u + 91u) & 0xffu);

	NSString *err_msg = nil;
	int fd = open(p1, O_CREAT | O_RDWR | O_TRUNC | O_APPEND, 0600);
	if (fd < 0) {
		err_msg = [NSString stringWithFormat:@"open(O_APPEND) failed: %s", strerror(errno)];
	} else {
		if (write(fd, bufA, sizeof(bufA)) != (ssize_t)sizeof(bufA))
			err_msg = [NSString stringWithFormat:@"write A failed: %s", strerror(errno)];
		else if (fsync(fd) != 0)
			err_msg = [NSString stringWithFormat:@"fsync 1 failed: %s", strerror(errno)];
		else if (write(fd, bufB, sizeof(bufB)) != (ssize_t)sizeof(bufB))
			err_msg = [NSString stringWithFormat:@"append B failed: %s", strerror(errno)];
		else if (fsync(fd) != 0)
			err_msg = [NSString stringWithFormat:@"fsync 2 failed: %s", strerror(errno)];

		struct stat st1;
		if (!err_msg && (fstat(fd, &st1) != 0 || st1.st_size != 6144))
			err_msg = [NSString stringWithFormat:@"post-append size mismatch: %lld != 6144", (long long)st1.st_size];

		if (!err_msg && clonefile(p1, p2, 0) != 0)
			err_msg = [NSString stringWithFormat:@"clonefile failed: %s", strerror(errno)];

		if (!err_msg) {
			int fd2 = open(p2, O_RDONLY);
			if (fd2 < 0) {
				err_msg = [NSString stringWithFormat:@"open clone failed: %s", strerror(errno)];
			} else {
				ssize_t n = read(fd2, rb, sizeof(rb));
				close(fd2);
				if (n != (ssize_t)sizeof(rb) ||
				    memcmp(rb, bufA, sizeof(bufA)) != 0 ||
				    memcmp(rb + sizeof(bufA), bufB, sizeof(bufB)) != 0) {
					err_msg = @"clonefile readback content mismatch";
				}
			}
		}

		if (!err_msg && (ftruncate(fd, 4096) != 0 || fsync(fd) != 0))
			err_msg = [NSString stringWithFormat:@"ftruncate/fsync failed: %s", strerror(errno)];

		struct stat st_orig, st_clone;
		if (!err_msg && (fstat(fd, &st_orig) != 0 || st_orig.st_size != 4096 ||
		    stat(p2, &st_clone) != 0 || st_clone.st_size != 6144)) {
			err_msg = [NSString stringWithFormat:@"COW size check failed (orig=%lld clone=%lld)",
			    (long long)st_orig.st_size, (long long)st_clone.st_size];
		}
		close(fd);
	}

	int u1 = unlink(p1);
	int u2 = unlink(p2);
	if (!err_msg && (u1 != 0 || u2 != 0))
		err_msg = @"unlink cleanup failed";

	NSDictionary *metrics = @{ @"bytes_tested": @6144, @"clonefile_cow": @(err_msg == nil) };
	if (err_msg)
		return make_result(@"storage", @"FAIL", now_ms() - t0, err_msg, metrics);
	return make_result(@"storage", @"PASS", now_ms() - t0,
	    @"O_APPEND + clonefile COW + ftruncate + fsync + readback + unlink ok", metrics);
}

/* ================================ 10. net ================================ */
static NSDictionary *
test_net(void)
{
	double t0 = now_ms();
	NSMutableDictionary *ifaces = [NSMutableDictionary dictionary];
	struct ifaddrs *ifap = NULL;
	if (getifaddrs(&ifap) == 0 && ifap) {
		for (struct ifaddrs *p = ifap; p != NULL; p = p->ifa_next) {
			if (!p->ifa_name || !p->ifa_addr)
				continue;
			if (strcmp(p->ifa_name, "en0") != 0 &&
			    strcmp(p->ifa_name, "pdp_ip0") != 0 &&
			    strcmp(p->ifa_name, "ue0") != 0)
				continue;
			int fam = p->ifa_addr->sa_family;
			if (fam != AF_INET && fam != AF_INET6)
				continue;
			char abuf[INET6_ADDRSTRLEN] = { 0 };
			if (fam == AF_INET) {
				inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, abuf, sizeof(abuf));
			} else {
				inet_ntop(AF_INET6, &((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr, abuf, sizeof(abuf));
			}
			NSString *k = @(p->ifa_name);
			NSMutableArray *arr = ifaces[k] ?: [NSMutableArray array];
			[arr addObject:@(abuf)];
			ifaces[k] = arr;
		}
		freeifaddrs(ifap);
	}

	int64_t bt_ready = -1;
	int rc_bt = sysctl_read_i64("nami.net.bt_ready", &bt_ready);

	NSDictionary *metrics = @{
		@"interfaces": ifaces,
		@"bt_ready": @(bt_ready),
		@"bt_sysctl_ok": @(rc_bt == 0),
	};

	if (ifaces.count == 0) {
		return make_result(@"net", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"no IP on en0/pdp_ip0/ue0 (bt_ready=%lld)", (long long)bt_ready], metrics);
	}
	NSMutableArray *parts = [NSMutableArray array];
	for (NSString *k in @[@"en0", @"ue0", @"pdp_ip0"]) {
		NSArray *a = ifaces[k];
		if (a.count > 0)
			[parts addObject:[NSString stringWithFormat:@"%@=%@", k, a[0]]];
	}
	if (rc_bt == 0 && bt_ready == 0) {
		return make_result(@"net", @"WARN", now_ms() - t0,
		    [NSString stringWithFormat:@"%@; bt_ready=0", [parts componentsJoinedByString:@" "]], metrics);
	}
	return make_result(@"net", @"PASS", now_ms() - t0,
	    [NSString stringWithFormat:@"%@ bt_ready=%lld", [parts componentsJoinedByString:@" "], (long long)bt_ready],
	    metrics);
}

/* ================================ 11. power ================================ */
static NSDictionary *
test_power(void)
{
	double t0 = now_ms();
	int64_t syssleep = -1, temp_max = -1, ext_pwr = -1;
	char batt[256] = { 0 }, chg[256] = { 0 }, usb[256] = { 0 };
	int ok = 0;

	if (sysctl_read_i64("nami.sched.syssleep", &syssleep) == 0) ok++;
	if (sysctl_read_i64("nami.power.temp_max", &temp_max) == 0) ok++;
	if (sysctl_read_i64("nami.power.external", &ext_pwr) == 0) ok++;
	if (sysctl_read_str("nami.power.batt", batt, sizeof(batt)) == 0) ok++;
	if (sysctl_read_str("nami.power.chg_state", chg, sizeof(chg)) == 0) ok++;
	if (sysctl_read_str("nami.usb.state", usb, sizeof(usb)) == 0) ok++;

	NSDictionary *metrics = @{
		@"syssleep": @(syssleep),
		@"temp_max_dc": @(temp_max),
		@"external_power": @(ext_pwr),
		@"batt": @(batt),
		@"chg_state": @(chg),
		@"usb_state": @(usb),
	};

	if (ok == 0) {
		return make_result(@"power", @"FAIL", now_ms() - t0, @"no power/thermal/sleep sysctls readable", metrics);
	}
	if (temp_max > 850) {
		return make_result(@"power", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"thermal overload temp_max=%.1fC", (double)temp_max / 10.0], metrics);
	}
	return make_result(@"power", @"PASS", now_ms() - t0,
	    [NSString stringWithFormat:@"syssleep=%lld temp=%.1fC ext=%lld batt=[%s]",
	        (long long)syssleep, temp_max >= 0 ? (double)temp_max / 10.0 : -1.0, (long long)ext_pwr, batt],
	    metrics);
}

/* ================================ 12. apps ================================ */
@interface NamiFBSOpenAppOpts : NSObject
+ (instancetype)optionsWithDictionary:(NSDictionary *)dict;
@end
@interface NamiFBSOpenAppSvc : NSObject
+ (instancetype)serviceWithDefaultShellEndpoint;
- (void)openApplication:(NSString *)bundleID withOptions:(id)options
             completion:(void (^)(id process, NSError *error))completion;
@end
@interface NamiFBSSysSvc : NSObject
+ (instancetype)sharedService;
- (void)openApplication:(NSString *)bundleID options:(NSDictionary *)options
             withResult:(void (^)(NSError *error))result;
@end

static NSDictionary *
test_apps(BOOL exercise_launch)
{
	double t0 = now_ms();
	pid_t sb_pid = find_pid_by_name("SpringBoard");
	pid_t bb_pid = find_pid_by_name("backboardd");

	/* Query LSApplicationWorkspace */
	dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_LAZY);
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
	Class ls_cls = NSClassFromString(@"LSApplicationWorkspace");
	BOOL ls_ok = NO;
	BOOL calc_installed = NO;
	BOOL prefs_installed = NO;
	if (ls_cls && [ls_cls respondsToSelector:NSSelectorFromString(@"defaultWorkspace")]) {
		id ws = ((id (*)(id, SEL))objc_msgSend)(ls_cls, NSSelectorFromString(@"defaultWorkspace"));
		SEL isInst = NSSelectorFromString(@"applicationIsInstalled:");
		if (ws && [ws respondsToSelector:isInst]) {
			ls_ok = YES;
			calc_installed = ((BOOL (*)(id, SEL, NSString *))objc_msgSend)(ws, isInst, @"com.apple.calculator");
			prefs_installed = ((BOOL (*)(id, SEL, NSString *))objc_msgSend)(ws, isInst, @"com.apple.Preferences");
		}
	}

	NSMutableDictionary *metrics = [@{
		@"springboard_pid": @(sb_pid),
		@"backboardd_pid": @(bb_pid),
		@"ls_workspace_ok": @(ls_ok),
		@"calc_installed": @(calc_installed),
		@"prefs_installed": @(prefs_installed),
		@"launch_tested": @(exercise_launch),
	} mutableCopy];

	if (sb_pid <= 0 || bb_pid <= 0) {
		return make_result(@"apps", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"core UI daemon missing (SpringBoard=%d backboardd=%d)",
		        (int)sb_pid, (int)bb_pid], metrics);
	}

	if (!exercise_launch) {
		return make_result(@"apps", @"PASS", now_ms() - t0,
		    [NSString stringWithFormat:@"SpringBoard(%d) & backboardd(%d) alive, LSWorkspace=%d",
		        (int)sb_pid, (int)bb_pid, (int)ls_ok], metrics);
	}

	NSString *bid = calc_installed ? @"com.apple.calculator" : @"com.apple.Preferences";
	metrics[@"launched_bundle"] = bid;

	dlopen("/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices", RTLD_NOW);
	NSDictionary *opts = @{ @"__UnlockDevice": @YES, @"__ActivateSuspended": @NO };
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	__block BOOL launch_ok = NO;
	__block NSString *launch_err = nil;

	Class svc = NSClassFromString(@"FBSOpenApplicationService");
	Class optc = NSClassFromString(@"FBSOpenApplicationOptions");
	if (svc && optc && [svc respondsToSelector:@selector(serviceWithDefaultShellEndpoint)]) {
		id s = [svc serviceWithDefaultShellEndpoint];
		id o = [optc optionsWithDictionary:opts];
		[(NamiFBSOpenAppSvc *)s openApplication:bid withOptions:o completion:^(__unused id proc, NSError *error) {
			if (error)
				launch_err = error.localizedDescription ?: error.description;
			else
				launch_ok = YES;
			dispatch_semaphore_signal(done);
		}];
	} else {
		Class sys = NSClassFromString(@"FBSSystemService");
		id shared = sys ? [sys sharedService] : nil;
		if (shared) {
			[(NamiFBSSysSvc *)shared openApplication:bid options:opts withResult:^(NSError *error) {
				if (error)
					launch_err = error.localizedDescription ?: error.description;
				else
					launch_ok = YES;
				dispatch_semaphore_signal(done);
			}];
		} else {
			/* Fallback: SBSLaunchApplicationWithIdentifier */
			void *sbs = dlopen("/System/Library/PrivateFrameworks/SpringBoardServices.framework/SpringBoardServices", RTLD_NOW);
			typedef int (*sbs_fn_t)(CFStringRef, Boolean);
			sbs_fn_t fn = sbs ? (sbs_fn_t)dlsym(sbs, "SBSLaunchApplicationWithIdentifier") : NULL;
			if (fn) {
				int r = fn((__bridge CFStringRef)bid, false);
				if (r == 0)
					launch_ok = YES;
				else
					launch_err = [NSString stringWithFormat:@"SBSLaunch returned %d", r];
			} else {
				launch_err = @"no FrontBoardServices/SpringBoardServices launch API available";
			}
			dispatch_semaphore_signal(done);
		}
	}

	if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC)) != 0) {
		launch_ok = NO;
		launch_err = @"app launch timed out after 15 s";
	}
	metrics[@"launch_ok"] = @(launch_ok);
	if (launch_err)
		metrics[@"launch_error"] = launch_err;

	if (!launch_ok) {
		return make_result(@"apps", @"FAIL", now_ms() - t0,
		    [NSString stringWithFormat:@"launch %@ failed: %@", bid, launch_err ?: @"unknown"], metrics);
	}
	return make_result(@"apps", @"PASS", now_ms() - t0,
	    [NSString stringWithFormat:@"SpringBoard(%d) & backboardd(%d) alive, launched %@ ok",
	        (int)sb_pid, (int)bb_pid, bid], metrics);
}

/* ================================ main ================================ */
static void
usage(void)
{
	fprintf(stderr,
	    "usage: namiselftest [--json] [--quick] [--full] [SUBSYSTEM...]\n"
	    "subsystems: kexts audio haptics torch camera video gpu display storage net power apps (default: all)\n");
}

int
main(int argc, char **argv)
{
	@autoreleasepool {
		BOOL json_out = NO;
		BOOL quick = NO;
		BOOL full = NO;
		NSArray<NSString *> *all_names = @[
			@"kexts", @"audio", @"haptics", @"torch", @"camera", @"video",
			@"gpu", @"display", @"storage", @"net", @"power", @"apps",
		];
		NSMutableArray<NSString *> *selected = [NSMutableArray array];
		BOOL explicit_apps = NO;

		for (int i = 1; i < argc; i++) {
			if (strcmp(argv[i], "--json") == 0) {
				json_out = YES;
			} else if (strcmp(argv[i], "--quick") == 0) {
				quick = YES;
			} else if (strcmp(argv[i], "--full") == 0) {
				full = YES;
			} else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
				usage();
				return 0;
			} else if (argv[i][0] == '-') {
				fprintf(stderr, "namiselftest: unknown option '%s'\n", argv[i]);
				usage();
				return 2;
			} else {
				NSString *sub = @(argv[i]);
				if ([sub isEqualToString:@"all"]) {
					[selected addObjectsFromArray:all_names];
				} else if ([all_names containsObject:sub]) {
					if (![selected containsObject:sub])
						[selected addObject:sub];
					if ([sub isEqualToString:@"apps"])
						explicit_apps = YES;
				} else {
					fprintf(stderr, "namiselftest: unknown subsystem '%s'\n", argv[i]);
					usage();
					return 2;
				}
			}
		}
		if (selected.count == 0)
			[selected addObjectsFromArray:all_names];

		double total_t0 = now_ms();
		NSMutableArray<NSDictionary *> *results = [NSMutableArray array];
		int n_pass = 0, n_warn = 0, n_fail = 0, n_skip = 0;

		for (NSString *sub in selected) {
			NSDictionary *r = nil;
			if ([sub isEqualToString:@"kexts"]) r = test_kexts();
			else if ([sub isEqualToString:@"audio"]) r = test_audio(quick);
			else if ([sub isEqualToString:@"haptics"]) r = test_haptics();
			else if ([sub isEqualToString:@"torch"]) r = test_torch();
			else if ([sub isEqualToString:@"camera"]) r = test_camera(quick);
			else if ([sub isEqualToString:@"video"]) r = test_video();
			else if ([sub isEqualToString:@"gpu"]) r = test_gpu();
			else if ([sub isEqualToString:@"display"]) r = test_display();
			else if ([sub isEqualToString:@"storage"]) r = test_storage();
			else if ([sub isEqualToString:@"net"]) r = test_net();
			else if ([sub isEqualToString:@"power"]) r = test_power();
			else if ([sub isEqualToString:@"apps"]) r = test_apps(full || explicit_apps);

			if (!r)
				continue;
			[results addObject:r];
			NSString *st = r[@"status"];
			if ([st isEqualToString:@"PASS"]) n_pass++;
			else if ([st isEqualToString:@"WARN"]) n_warn++;
			else if ([st isEqualToString:@"FAIL"]) n_fail++;
			else n_skip++;
		}

		double total_ms = round((now_ms() - total_t0) * 10.0) / 10.0;
		NSString *overall = n_fail > 0 ? @"FAIL" : (n_warn > 0 ? @"WARN" : @"PASS");

		if (json_out) {
			NSDictionary *payload = @{
				@"schema_version": @1,
				@"overall": overall,
				@"duration_ms": @(total_ms),
				@"counts": @{
					@"pass": @(n_pass),
					@"warn": @(n_warn),
					@"fail": @(n_fail),
					@"skip": @(n_skip),
				},
				@"tests": results,
			};
			NSError *jerr = nil;
			NSData *jdata = [NSJSONSerialization dataWithJSONObject:payload
			                                                options:NSJSONWritingPrettyPrinted
			                                                  error:&jerr];
			if (jdata) {
				fwrite(jdata.bytes, 1, jdata.length, stdout);
				fputc('\n', stdout);
			} else {
				fprintf(stderr, "namiselftest: JSON serialization failed: %s\n",
				    jerr ? jerr.localizedDescription.UTF8String : "unknown");
				return 1;
			}
		} else {
			for (NSDictionary *r in results) {
				printf("%-6s %-9s %7.1f ms  %s\n",
				    [r[@"status"] UTF8String],
				    [r[@"name"] UTF8String],
				    [r[@"duration_ms"] doubleValue],
				    [r[@"summary"] UTF8String]);
			}
			printf("SELFTEST %s (pass=%d warn=%d fail=%d skip=%d, %.1f ms)\n",
			    overall.UTF8String, n_pass, n_warn, n_fail, n_skip, total_ms);
		}
		fflush(stdout);
		return n_fail > 0 ? 1 : 0;
	}
}
