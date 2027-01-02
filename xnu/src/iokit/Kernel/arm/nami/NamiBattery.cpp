/*
 * Vendor-neutral battery service iOS sees (IOPMPowerSource).
 * sweetbattery=1 with a registered nami_fuelgauge_ops backend: live counted SOC;
 * otherwise a clean static 100 % fallback without hardware dependencies.
 *
 * PWR-21 / SYS-55. Every 5 s, and at once when a cable comes or goes:
 *   charge     counted via the registered hardware fuel-gauge backend (core/nami_battery.h),
 *              times continuous time, minus zero-current offset when NAMI_FG_F_ZERO_CAL is set.
 *   correction from the resting voltage (board OCV tables in /chosen/nami-board/battery-profile)
 *              when that is the better of the two; 100 % only when the charger is seen to finish
 *              at its last voltage step; the empty end from fvss to cutoff mV.
 *              The arithmetic is in NamiBatteryModel.h, tested by tools/tests/battery_model_test.cpp.
 *   reboots    a 2-slot 11-byte record stored via nami_fuelgauge_{read,write}_record(), else the
 *              vendor/Android last SOC if recent, else OCV voltage.
 *   temperature  the battery thermistor (nami_battery_temperature()), else backend fallback.
 *   cycles     learned cycles from nami_fuelgauge_read_health(), plus charge counted in NamiOS.
 *   capacity   board design capacity or learned health; replaced for health once measured over >=40 %.
 * The battery-pack service iOS's battery clients look for (PWR-23) gets its values from here: NamiBatteryPack.cpp.
 */
#if defined(ARM64_BOARD_CONFIG_NAMI)
#include <device/device_types.h> /* io_buf_ptr_t for private OSKext headers */
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <libkern/c++/OSCollectionIterator.h>
#include <pexpert/pexpert.h>
#include <pexpert/arm64/nami_board.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "NamiBatteryModel.h"
#include "NamiBatteryPack.h"

/* Poll every 5 s; cell capacity & OCV/ESR tables come from /chosen/nami-board/battery-profile (SYS-17). */
static const unsigned kPollMs = 5000;

/* Vendor-neutral core battery/charger/fuel-gauge & RTC interfaces (SYS-55). */
#include "nami_battery.h"
extern "C" int sweet_rtc_seconds(uint32_t *secs);
extern "C" void sweet_battery_kick(void);

class NamiBattery : public IOPMPowerSource {
	OSDeclareDefaultStructors(NamiBattery);
public:
	bool init(OSDictionary *dictionary = NULL) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
	/* charge limits, Kiosk/Carrier mode, dates: nothing here acts on them, and nothing may pretend to */
	IOReturn setProperties(OSObject *properties) APPLE_KEXT_OVERRIDE
	{
		return sweet_battery_refuse("source", properties);
	}
private:
	IOWorkLoop *fLoop;
	IOTimerEventSource *fTimer;
	AppleSmartBatteryPack *fPack;
	bool fTimerAdded, fRunning, fReal;
	int fLastMode;
	unsigned fPolls;
	int fShown;             /* % shown to iOS, -1 until the first reading */
	int fSoc;               /* % counted, before the empty end */
	sweetbatt::Gauge fGauge;
	sweetbatt::Empty fEmpty;
	sweetbatt::Polar fPolar;
	bool fSeeded;
	uint64_t fLastTime;     /* continuous time of the last poll */
	int fMa;                /* mean current since the last poll, offset removed, + = charging */
	int fZeroUa;            /* gauge zero error, uA, + = reads as charging */
	bool fZeroKnown;
	unsigned fRestSec;      /* seconds the cell has carried less than 100 mA */
	bool fWasCharging;      /* direction of the last real current: picks the OCV table */
	uint32_t fFullCount;
	int fTempC10;
	bool fTempReal;
	unsigned fDesignCapMah;         /* cell design capacity from /chosen/nami-board/battery-profile */
	unsigned fNominalCapMah;        /* learned capacity, or the design capacity */
	unsigned fCycleCount;
	bool fHealthKnown;
	uint8_t fVendorSig;     /* checksum of vendor/Android gauge live state */
	uint8_t fSaveSeq;
	unsigned fAndroidCycles, fOurCycles;    /* charge taken in, percent of a full one */
	int64_t fCycleUah;      /* part of the next percent */
	int fSavedSoc;
	uint64_t fSavedTime;
	/* capacity check: charge moved since the last good resting voltage */
	int fAnchorSoc;
	int64_t fAnchorUah;
	unsigned fMeasuredCapMah;
	unsigned fLearnedCapMah;        /* learned capacity from backend, 0 = none */
	struct nami_fuelgauge_health fHealth;
	bool fHasHealth;
	unsigned healthMah(void) const { return fMeasuredCapMah ? fMeasuredCapMah : fLearnedCapMah; }

	void putNumber(const char *key, UInt32 value);
	void putBool(const char *key, bool value);
	void publish(int percent, unsigned mv, int ma, int instantMa, bool external, bool capable, bool charging, bool full,
	    bool measured);
	void poll(void);
	void readBackendHealth(void);
	void seed(int ocvMv, int ma, bool charging);
	void save(bool force);
	static void timerFired(OSObject *owner, IOTimerEventSource *sender);
	static IOReturn stopPolling(OSObject *owner, void *, void *, void *, void *);
	static IOReturn kicked(OSObject *owner, void *, void *, void *, void *);
public:
	void kick(void);
};
OSDefineMetaClassAndStructors(NamiBattery, IOPMPowerSource);

static NamiBattery *sSweetBattery;     /* set once, never freed: the service is built in */

bool
NamiBattery::init(OSDictionary *dictionary)
{
	/* IOCatalogue calls init(dictionary). This XNU's IOPMPowerSource only
	 * overrides init(void): explicitly run it to allocate its PS dictionary
	 * and symbols, then copy the matching personality into the registry. */
	if (!IOPMPowerSource::init()) {
		return false;
	}
	fLoop = NULL;
	fTimer = NULL;
	fPack = NULL;
	fTimerAdded = fRunning = fReal = false;
	fHasHealth = false;
	bzero(&fHealth, sizeof(fHealth));
	if (dictionary) {
		OSCollectionIterator *it = OSCollectionIterator::withCollection(dictionary);
		if (!it) {
			return false;
		}
		OSObject *object;
		bool ok = true;
		while ((object = it->getNextObject())) {
			const OSSymbol *key = OSDynamicCast(OSSymbol, object);
			if (!key || !setProperty(key, dictionary->getObject(key))) {
				ok = false;
				break;
			}
		}
		it->release();
		if (!ok) {
			return false;
		}
	}
	fLastMode = -1;
	fShown = -1;
	fEmpty.reset();
	fPolar.reset();
	fZeroUa = 15000;        /* initial offset estimate for NAMI_FG_F_ZERO_CAL gauges; refined while idle */
	fTempC10 = 2500;
	const struct nami_battery_profile *bp = nami_board_battery_profile();
	sweetbatt::setProfile(bp);
	fDesignCapMah = sweetbatt::designCapacityMah();
	fNominalCapMah = fDesignCapMah;
	fSavedSoc = fAnchorSoc = -1;
	return true;
}

void
NamiBattery::putNumber(const char *key, UInt32 value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	OSNumber *number = OSNumber::withNumber(value, 32);
	if (symbol && number) {
		setPSProperty(symbol, number);
	}
	OSSafeReleaseNULL(number);
	OSSafeReleaseNULL(symbol);
}

void
NamiBattery::putBool(const char *key, bool value)
{
	const OSSymbol *symbol = OSSymbol::withCString(key);
	if (symbol) {
		setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
		symbol->release();
	}
}

void
NamiBattery::publish(int percent, unsigned mv, int ma, int instantMa, bool external, bool capable, bool charging,
    bool full, bool measured)
{
	/* Apple's own gauges publish CurrentCapacity in percent of MaxCapacity = 100, and mAh in AppleRaw*. */
	const unsigned rawMah = fSeeded ? (unsigned)(fGauge.uah / 1000) : fNominalCapMah * (unsigned)percent / 100u;
	setBatteryInstalled(true);
	setCurrentCapacity((unsigned)percent);
	setMaxCapacity(100);
	setExternalConnected(external);
	setExternalChargeCapable(capable);
	setIsCharging(charging);
	setAtWarnLevel(measured && !external && percent <= 10);
	setAtCriticalLevel(measured && fEmpty.critical);
	setVoltage(mv);
	setAmperage(ma);
	setTimeRemaining(-1); /* Unknown; never publish zero minutes on error. */
	setCycleCount(fCycleCount);
	putBool("FullyCharged", full);
	putBool("AppleRawExternalConnected", external);
	putNumber("AppleRawCurrentCapacity", rawMah);
	putNumber("AppleRawMaxCapacity", fNominalCapMah);
	if (healthMah()) {
		putNumber("NominalChargeCapacity", healthMah());
	}
	putNumber("DesignCapacity", fDesignCapMah);
	putNumber("InstantAmperage", (UInt32)instantMa);
	putNumber("Temperature", (UInt32)fTempC10);     /* centi-degrees C */
	putBool("SweetBatteryHardwareSampleValid", measured);
	/* no full charge, resting voltage or valid record behind the number yet */
	putBool("SweetBatterySOCEstimated", !measured || fGauge.sigma > 500);
	putNumber("SweetBatterySOCErrorCentiPercent", measured ? (UInt32)fGauge.sigma : 10000);
	putBool("SweetBatteryCurrentOffsetMeasured", fZeroKnown);
	putBool("SweetBatteryTemperatureEstimated", !fTempReal);
	putBool("SweetBatteryHealthFromAndroid", fHealthKnown);
	putBool("SweetBatteryFallback", !measured);
	if (fMeasuredCapMah) {
		putNumber("SweetBatteryMeasuredCapacity", fMeasuredCapMah);
	}

	const OSSymbol *adKey = OSSymbol::withCString("AdapterDetails");
	if (adKey) {
		unsigned adMa = 0, adMv = 0;
		uint32_t family = 0;
		const char *desc = "usb";
		OSDictionary *ad = OSDictionary::withCapacity(6);
		if (ad) {
			if (external && measured && nami_charger_get_adapter(&adMa, &adMv, &family, &desc) == 1) {
				const struct { const char *key; UInt32 value; } num[] = {
					{ "Watts", (adMv * adMa + 500000u) / 1000000u },
					{ "Current", adMa }, { "Voltage", adMv }, { "FamilyCode", family },
				};
				for (unsigned i = 0; i < sizeof(num) / sizeof(num[0]); ++i) {
					OSNumber *number = OSNumber::withNumber(num[i].value, 32);
					if (number) {
						ad->setObject(num[i].key, number);
						number->release();
					}
				}
				OSString *text = OSString::withCString(desc);
				if (text) {
					ad->setObject("Description", text);
					text->release();
				}
				bool isWireless = nami_adapter_family_is_wireless(family);
				ad->setObject("IsWireless", isWireless ? kOSBooleanTrue : kOSBooleanFalse);
			}
			setPSProperty(adKey, ad);
			ad->release();
		}
		adKey->release();
	}

	/* IOPMCopyBatteryInfo's per-source compatibility dictionary, mAh. */
	OSDictionary *legacy = OSDictionary::withCapacity(7);
	if (legacy) {
		const char *keys[] = {kIOBatteryCurrentChargeKey, kIOBatteryCapacityKey,
		    kIOBatteryVoltageKey, kIOBatteryAmperageKey, kIOBatteryCycleCountKey,
		    kIOBatteryFlagsKey};
		UInt32 values[] = {rawMah, fNominalCapMah, mv, (UInt32)ma, fCycleCount,
		    (UInt32)(kIOBatteryInstalled | (external ? kIOBatteryChargerConnect : 0) |
		    (charging ? kIOBatteryCharge : 0))};
		for (unsigned i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
			OSNumber *number = OSNumber::withNumber(values[i], 32);
			if (number) {
				legacy->setObject(keys[i], number);
				number->release();
			}
		}
		setLegacyIOBatteryInfo(legacy);
		legacy->release();
	}
	if (fPack && measured) {
		const SweetPackData data = { percent, (int)mv, ma, instantMa, fTempC10, rawMah, fDesignCapMah, healthMah(),
			fHealthKnown ? (int)fCycleCount : -1, full, fTempReal };
		fPack->update(data);
	}
	updateStatus(); /* Flush PS properties and send 0xe0024100 on change. */
	int mode = measured ? 1 : 0;
	if (mode != fLastMode) {
		IOLog("SWEET BATTERY: %s, %d%% %umV external=%d charging=%d\n",
		    measured ? nami_fuelgauge_name() : "static fallback",
		    percent, mv, external, charging);
		fLastMode = mode;
	}
}

void
NamiBattery::readBackendHealth(void)
{
	bzero(&fHealth, sizeof(fHealth));
	fHasHealth = (nami_fuelgauge_read_health(&fHealth) == 0);
	if (!fHasHealth) {
		return;
	}
	fVendorSig = fHealth.vendor_sig;
	if (fHealth.learned_cap_mah >= 2000u && fHealth.learned_cap_mah <= 15000u) {
		fNominalCapMah = fLearnedCapMah = fHealth.learned_cap_mah;
	}
	if (fHealth.health_known) {
		fAndroidCycles = fHealth.android_cycles;
		fHealthKnown = true;
	}
}

/* Our record, two copies written in turn, so a reset in the middle of a write leaves the other one. */
static const unsigned kSaveLen = sweetbatt::kRecordLen;

void
NamiBattery::save(bool force)
{
	int soc = fGauge.soc();
	uint64_t ns = 0;
	absolutetime_to_nanoseconds(mach_continuous_time() - fSavedTime, &ns);
	int moved = soc - fSavedSoc;
	if (!force && moved < 10 && moved > -10 && ns < 60ull * NSEC_PER_SEC) {
		return;
	}
	uint32_t rtc = 0;
	(void)sweet_rtc_seconds(&rtc);
	fSaveSeq = (fSaveSeq + 1) & 3;
	const sweetbatt::Record record = { (unsigned)soc, (unsigned)fGauge.sigma, rtc, fOurCycles, fMeasuredCapMah,
		fSaveSeq, fVendorSig };
	uint8_t rec[kSaveLen];
	sweetbatt::recordPack(&record, rec);
	(void)nami_fuelgauge_write_record((uint32_t)(fSaveSeq & 1u), rec, kSaveLen);
	fSavedSoc = soc;
	fSavedTime = mach_continuous_time();
}

/* The first charge value after boot. */
void
NamiBattery::seed(int ocvMv, int ma, bool charging)
{
	readBackendHealth();
	fGauge.capUah = (int64_t)fNominalCapMah * 1000;
	int volt = sweetbatt::socFromOcv(ocvMv, fTempC10, charging);
	int voltSigma = sweetbatt::ocvSigma(ocvMv, ma, fPolar.mv(ma), 0, fTempC10, charging);
	uint32_t now = 0;
	bool clock = sweet_rtc_seconds(&now) == 0;

	int soc = -1, sigma = 0;
	uint32_t age = 0;
	const char *from = "voltage";
	sweetbatt::Record best = {}, r = {};
	bool have = false;
	for (uint32_t slot = 0; slot < 2u; ++slot) {
		uint8_t b[kSaveLen];
		if (nami_fuelgauge_read_record(slot, b, kSaveLen) == 0 &&
		    sweetbatt::recordParse(b, now, &r) &&
		    (!have || ((r.seq - best.seq) & 3) == 1)) {
			best = r;
			have = true;
		}
	}
	if (have) {
		/* cycles and capacity stay true when Android has run in between: it counts its own */
		fSaveSeq = best.seq;
		fOurCycles = best.cycles;
		fMeasuredCapMah = best.capMah;
	}
	if (have && best.android == fVendorSig) {
		soc = (int)best.soc;
		sigma = (int)best.sigma;
		age = clock && best.rtc && now >= best.rtc ? now - best.rtc : 3600;
		from = "our record";
	}
	fCycleCount = (fAndroidCycles + fOurCycles) / 100;
	if (soc < 0 && fHasHealth && fHealth.has_vendor_soc && fHealth.vendor_soc_pct <= 100u) {
		/* Android ran last: its value counts if it is fresh on the same RTC. */
		uint32_t then = fHealth.vendor_rtc;
		if (clock && then && now >= then && now - then < 1800) {
			soc = (int)fHealth.vendor_soc_pct * 100;
			sigma = 200;
			age = now - then;
			from = "Android's record";
		}
	}
	if (soc >= 0) {
		/* What happened in between is not known: it may have charged while off. 2 % per minute after the first 3. */
		sigma += age <= 180 ? 50 : age >= 1800 ? 3000 : (int)(age - 180) * 200 / 60;
		fGauge.set(soc, sigma);
		(void)fGauge.voltage(volt, voltSigma, fPolar.mv(ma));
	} else {
		fGauge.set(volt, voltSigma);
	}
	fSeeded = true;
	fFullCount = nami_charger_full_count();
	IOLog("SWEET BATTERY: starts at %d.%02d%% +-%d.%02d%% from %s (record %d, %u s old; voltage says %d.%02d%% +-%d.%02d%% "
	    "at %d mV %+d mA %d.%d C; %u mAh, %u cycles)\n", fGauge.soc() / 100, fGauge.soc() % 100, fGauge.sigma / 100,
	    fGauge.sigma % 100, from, soc, age, volt / 100, volt % 100, voltSigma / 100, voltSigma % 100, ocvMv, ma,
	    fTempC10 / 100, sweetbatt::absi(fTempC10) % 100 / 10, fNominalCapMah, fCycleCount);
}

void
NamiBattery::poll(void)
{
	uint64_t now = mach_continuous_time(), ns = 0;
	absolutetime_to_nanoseconds(now - fLastTime, &ns);
	uint64_t ms = fLastTime ? ns / 1000000 : 0;

	struct nami_fuelgauge_sample samp;
	bzero(&samp, sizeof(samp));
	bool valid = fReal && (nami_fuelgauge_sample(ms, &samp) == 0) &&
	    samp.mv >= 2800 && samp.mv <= 4600;
	if (!valid) {
		if (fShown < 0) {
			publish(100, 4200, 0, 0, true, true, false, true, false);
		}
		return;         /* one bad read: keep the last values; the next poll counts the time it missed */
	}
	int mv = samp.mv;
	bool external = samp.external;
	bool suspended = samp.suspended;
	bool capable = samp.capable;
	bool terminated = samp.terminated;
	int c10 = 0;
	if (nami_battery_temperature(&c10) == 0) {
		fTempC10 = c10;
		fTempReal = true;
	} else if (!fTempReal) {
		fTempC10 = samp.fallback_temp_c10 ? samp.fallback_temp_c10 : 2500;
	}

	bool useZeroCal = (samp.flags & NAMI_FG_F_ZERO_CAL) != 0;
	int zeroUa = useZeroCal ? fZeroUa : 0;
	int instant = (samp.instant_ua - zeroUa) / 1000;
	int ma = samp.has_mean_ua ? (samp.mean_ua - zeroUa) / 1000 : instant;
	int vMean = samp.has_mean_mv ? samp.mean_mv : mv;

	/* Terminated: the cell is disconnected, so what the gauge reads is its own zero error. */
	bool idle = terminated && sweetbatt::absi(ma) < 40;
	if (idle) {
		if (useZeroCal) {
			int reading = ma * 1000 + fZeroUa;
			fZeroUa = sweetbatt::clampi((fZeroUa * 15 + reading) / 16, -40000, 40000);
			fZeroKnown = fRestSec > 120;
		} else {
			fZeroKnown = true;
		}
		ma = 0;
	}
	if (ma > 100 || ma < -100) {
		fWasCharging = ma > 0;
	}
	fRestSec = ma > 100 || ma < -100 ? 0 : fRestSec + (unsigned)(ms / 1000);
	fMa = ma;
	fPolar.update(ma, ms);
	int ocv = vMean - ma * sweetbatt::rbatMohm(fTempC10) / 1000;

	if (!fSeeded) {
		seed(ocv, ma, fWasCharging);
	} else {
		fGauge.count(ma, ms);
		/* Cycles counted from the charge that went in: 100 % of it is one. */
		if (ma > 0 && !idle) {
			fCycleUah += (int64_t)ma * (int64_t)ms / 3600;
			fOurCycles += (unsigned)(fCycleUah / (fGauge.capUah / 100));
			fCycleUah %= fGauge.capUah / 100;
			fCycleCount = (fAndroidCycles + fOurCycles) / 100;
		}
	}
	int volt = sweetbatt::socFromOcv(ocv, fTempC10, fWasCharging);
	int voltSigma = sweetbatt::ocvSigma(ocv, ma, fPolar.mv(ma), fRestSec, fTempC10, fWasCharging);
	int before = fGauge.soc();
	if (fGauge.voltage(volt, voltSigma, fPolar.mv(ma)) && sweetbatt::absi(fGauge.soc() - before) >= 50) {
		IOLog("SWEET BATTERY: corrected %d.%02d%% -> %d.%02d%% by voltage (%d mV %+d mA, rest %u s, says %d.%02d%% "
		    "+-%d.%02d%%)\n", before / 100, before % 100, fGauge.soc() / 100, fGauge.soc() % 100, ocv, ma, fRestSec,
		    volt / 100, volt % 100, voltSigma / 100, voltSigma % 100);
	}

	/* Capacity check, never used for the percentage. A cell that is still settling is no measure. */
	bool good = fRestSec >= 1800 && voltSigma <= 160 && fPolar.mv(ma) <= 8;
	uint32_t fulls = nami_charger_full_count();
	bool fullNow = fulls != fFullCount;
	if (fAnchorSoc >= 0) {
		fAnchorUah += (int64_t)ma * (int64_t)ms / 3600;
	}
	if (good || fullNow) {
		int here = fullNow ? 10000 : volt, delta = fAnchorSoc >= 0 ? here - fAnchorSoc : 0;
		if (delta >= 4000 || delta <= -4000) {
			unsigned cap = (unsigned)(fAnchorUah * 10 / delta);
			bool ok = cap >= 2000 && cap <= 4540;
			IOLog("SWEET BATTERY: %lld mAh between %d%% and %d%%: capacity %u mAh%s\n", fAnchorUah / 1000,
			    fAnchorSoc / 100, here / 100, cap, ok ? "" : " (not believed)");
			if (ok) {
				/* +-4 % each: the mean of several is better than the last */
				fMeasuredCapMah = fMeasuredCapMah ? (fMeasuredCapMah * 3 + cap) / 4 : cap;
				fSavedSoc = -10000;     /* save it now */
			}
			fAnchorSoc = -1;
		}
		if (fAnchorSoc < 0 || fullNow) {
			fAnchorSoc = here;
			fAnchorUah = 0;
		}
	}
	if (fullNow) {
		IOLog("SWEET BATTERY: full charge: counted %d.%02d%% -> 100%%\n", fGauge.soc() / 100, fGauge.soc() % 100);
		fFullCount = fulls;
		fGauge.set(10000, 50);
	}
	fLastTime = now;
	nami_charger_set_soc(fGauge.soc());

	/* Shown: 1 % per poll, except after a gap (sleep), and never against the current. */
	fSoc = (fGauge.soc() + 50) / 100;
	if (fShown < 0 || ms > 60000) {
		fShown = fSoc;
	} else if (fSoc > fShown && (ma > -50 || external)) {
		fShown++;
	} else if (fSoc < fShown && ma < 50) {
		fShown--;
	}
	fShown = fEmpty.apply(fShown, vMean, ocv, external && !suspended);
	/* The bolt when the cell really gains charge: a weak port can drain it with the charger on. */
	bool charging = capable && ma > 30;
	bool full = terminated && fGauge.soc() >= 9700;
	if ((fPolls++ % 12u) == 0) {
		IOLog("SWEET BATTERY: %dmV %+dmA ocv %d (%d.%02d%% +-%d.%02d) count %d.%02d%% +-%d.%02d (%lld mAh) shown %d%% ext=%d "
		    "chg=%d hw=%u temp %d.%dC zero %d uA%s rest %us gap %llums\n", vMean, ma, ocv, volt / 100, volt % 100,
		    voltSigma / 100, voltSigma % 100, fGauge.soc() / 100, fGauge.soc() % 100, fGauge.sigma / 100,
		    fGauge.sigma % 100, fGauge.uah / 1000, fShown, external, charging, samp.hw_state, fTempC10 / 100,
		    sweetbatt::absi(fTempC10) % 100 / 10, zeroUa, fZeroKnown ? "" : " (assumed)", fRestSec, ms);
	}
	save(fullNow);
	publish(fShown, (unsigned)mv, ma, instant, external, capable, charging, full, true);
}

/* A cable came or went: publish it now instead of at the next poll. Thread context. */
IOReturn
NamiBattery::kicked(OSObject *owner, void *, void *, void *, void *)
{
	NamiBattery *self = OSDynamicCast(NamiBattery, owner);
	if (self && self->fRunning) {
		self->poll();
		self->fTimer->setTimeoutMS(kPollMs);
	}
	return kIOReturnSuccess;
}

void
NamiBattery::kick(void)
{
	if (fLoop && fTimerAdded) {
		(void)fLoop->runAction(&NamiBattery::kicked, this);
	}
}

extern "C" void
sweet_battery_kick(void)
{
	if (sSweetBattery) {
		sSweetBattery->kick();
	}
}

void
NamiBattery::timerFired(OSObject *owner, IOTimerEventSource *sender)
{
	NamiBattery *self = OSDynamicCast(NamiBattery, owner);
	if (self && self->fRunning) {
		self->poll();
		sender->setTimeoutMS(kPollMs);
	}
}

bool
NamiBattery::start(IOService *provider)
{
	if (!IOPMPowerSource::start(provider)) {
		return false;
	}
	const struct nami_battery_profile *bp = nami_board_battery_profile();
	if (bp == NULL) {
		IOLog("SWEET BATTERY: no /chosen/nami-board/battery-profile; using conservative %u mAh defaults\n",
		    fDesignCapMah);
	} else {
		IOLog("SWEET BATTERY: board profile loaded (%u mAh, %u OCV rows, FV max %u mV)\n",
		    bp->design_capacity_mah, bp->ocv_rows, bp->fv_max_mv);
	}
	int real = 0;
	(void)PE_parse_boot_argn("sweetbattery", &real, sizeof(real));
	if (real == 1 && nami_fuelgauge_available()) {
		fReal = (nami_fuelgauge_probe() == 0);
	}
	int pack = 1;
	(void)PE_parse_boot_argn("sweetbattpack", &pack, sizeof(pack));
	if (fReal && pack) {
		fPack = AppleSmartBatteryPack::create(this);
		if (fPack) {
			putNumber("BatteryPackCount", 1);       /* powerlogd merges the pack's data only with this */
		}
	}
	/* Publish a complete source and pack BEFORE registerService wakes powerd. */
	poll();
	if (fReal) {
		fLoop = IOWorkLoop::workLoop();
		fTimer = IOTimerEventSource::timerEventSource(this, &NamiBattery::timerFired);
		if (fLoop && fTimer && fLoop->addEventSource(fTimer) == kIOReturnSuccess) {
			fTimerAdded = true;
			fRunning = true;
			fTimer->setTimeoutMS(kPollMs);
		} else {
			fReal = false;
			poll();
			IOLog("SWEET BATTERY: timer unavailable; static fallback\n");
		}
	}
	sSweetBattery = this;
	nami_charger_external_start();
	if (fPack) {
		fPack->publishServices();
	}
	registerService();
	return true;
}

void
NamiBattery::stop(IOService *provider)
{
	if (fLoop && fTimerAdded) {
		/* Serialize against a running timer callback, including rearming. */
		(void)fLoop->runAction(&NamiBattery::stopPolling, this);
		fLoop->removeEventSource(fTimer);
		fTimerAdded = false;
	}
	IOPMPowerSource::stop(provider);
}

IOReturn
NamiBattery::stopPolling(OSObject *owner, void *, void *, void *, void *)
{
	NamiBattery *self = OSDynamicCast(NamiBattery, owner);
	if (!self) {
		return kIOReturnBadArgument;
	}
	self->fRunning = false;
	self->fTimer->cancelTimeout();
	self->fTimer->disable();
	return kIOReturnSuccess;
}

void
NamiBattery::free(void)
{
	OSSafeReleaseNULL(fTimer);
	OSSafeReleaseNULL(fLoop);
	OSSafeReleaseNULL(fPack);
	IOPMPowerSource::free();
}
#endif /* ARM64_BOARD_CONFIG_NAMI */
