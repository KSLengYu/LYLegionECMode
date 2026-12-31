// Copyright (c) 2026 KSLengYu
// SPDX-License-Identifier: MIT

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <i386/proc_reg.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/sysctl.h>
#include <mach/kmod.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>

namespace {

constexpr uint32_t kMsrTempTarget = 0x1A2;
constexpr uint32_t kMsrPkgThermStatus = 0x1B1;
constexpr uint32_t kMsrRaplUnit = 0x606;
constexpr uint32_t kMsrPkgPowerLimit = 0x610;
constexpr uint32_t kMsrPkgEnergy = 0x611;

constexpr int kModeQuiet = 1;
constexpr int kModeBalanced = 2;
constexpr int kModePerformance = 3;
constexpr int kModeExtreme = 0xE0;
constexpr int kModeCustom = 0xFF;

constexpr uint64_t kTau56s = 0x6FULL;

constexpr uint32_t kWmaeFan1Rpm = 0x04030001u;
constexpr uint32_t kWmaeFan2Rpm = 0x04030002u;
constexpr uint32_t kMaxValidFanRpm = 15000u;
constexpr int kCustomSyncMaxRetries = 3;
constexpr uint64_t kModeSwitchMinIntervalNs = 100000000ULL;
constexpr uint64_t kExpectedRaplTimeUnit = 0xAULL;
constexpr uint32_t kMaxValidRaplPwrShift = 7u;

IOLock *gLock = nullptr;
IOACPIPlatformDevice *gGzfd = nullptr;
IOACPIPlatformDevice *gSen1 = nullptr;
IOMemoryMap *gMchMap = nullptr;
volatile uint32_t *gMchPl = nullptr;
IONotifier *gSleepWakeNote = nullptr;
thread_call_t gTick = nullptr;

bool gDisabled = false;
bool gMchSaved = false;
bool gMchLocked = false;
uint64_t gMchOriginal = 0;
uint64_t gLastWant = 0;

int gModeVal = kModeBalanced;
int gAcOnline = 1;
int gPl = 1;
int gGuard = 1;
int gPlApplied = 0;
int gCustomPl1 = 70;
int gCustomPl2 = 125;
int gCustomSyncPending = 0;
int gPollNow = 0;
bool gBootPolled = false;

int gTargetPl1W = 70;
int gTargetPl2W = 125;
int gActivePl1W = 70;
int gActivePl2W = 125;
int gHwMaxPl1W = 0;
int gHwMaxPl2W = 0;

int gGuardCapW = 0;
int gHotSeconds = 0;
int gCoolSeconds = 0;
int gSkinGuard = 1;
int gSen1C = -1;
int gFanPoll = 1;
int gFan1Rpm = -1;
int gFan2Rpm = -1;
int gSkinCapW = 0;
int gSkinHotSeconds = 0;
int gSkinCoolSeconds = 0;
int gEppSync = 1;
int gLastSyncedEpp = -1;
int gLastEppMode = -1;
int gLastEppAc = -1;
int gEppState = 0;
bool gEppForceSync = false;
int gTargetEpp = -1;
int gEppSeq = 0;
int gPkgTempC = -1;
int gPkgW = -1;
uint32_t gLastEnergy = 0;
uint64_t gLastEnergyTime = 0;

uint32_t gMchRewrites = 0;
uint32_t gConflictHits = 0;
uint32_t gWakeCount = 0;
uint32_t gTickCount = 0;

volatile uint32_t gWakePending = 0;
volatile uint32_t gStopping = 0;
volatile uint32_t gTickActive = 0;
uint32_t gEppGen = 0;
uint64_t gLastModeWriteNs = 0;
uint64_t gLastModeReadNs = 0;
bool gModeSwitching = false;
bool gRaplUnitBadLogged = false;

char gStatus[512] = "starting";

inline int minInt(int a, int b) { return a < b ? a : b; }
inline int maxInt(int a, int b) { return a > b ? a : b; }

inline bool isValidMode(int mode) {
    return mode == kModeQuiet || mode == kModeBalanced || mode == kModePerformance ||
           mode == kModeExtreme || mode == kModeCustom;
}

const char *modeName(int mode) {
    switch (mode) {
        case kModeQuiet: return "quiet";
        case kModeBalanced: return "balanced";
        case kModePerformance: return "performance";
        case kModeExtreme: return "extreme";
        case kModeCustom: return "custom";
        default: return "unknown";
    }
}

uint64_t rdmsr64(uint32_t msr, bool *ok) {
    uint32_t lo = 0, hi = 0;
    bool r = (rdmsr_carefully(msr, &lo, &hi) == 0);
    if (ok) *ok = r;
    return (static_cast<uint64_t>(hi) << 32) | lo;
}

int pkgTempC() {
    bool ok1 = false, ok2 = false;
    uint64_t tt = rdmsr64(kMsrTempTarget, &ok1);
    uint64_t ts = rdmsr64(kMsrPkgThermStatus, &ok2);
    if (!ok1 || !ok2) return -1;
    int tjMax = static_cast<int>((tt >> 16) & 0xFF);
    int delta = static_cast<int>((ts >> 16) & 0x7F);
    return tjMax - delta;
}

// Caller must hold gLock.
IOACPIPlatformDevice *getGzfdDevice() {
    if (gGzfd) return gGzfd;
    IORegistryEntry *entry = IORegistryEntry::fromPath("IOACPIPlane:/_SB/GZFD");
    if (!entry) return nullptr;
    IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, entry);
    if (!dev) {
        entry->release();
        return nullptr;
    }
    gGzfd = dev; // retained by fromPath
    return gGzfd;
}

// Caller must hold gLock.
bool callGzfd(const char *methodName, uint32_t methodId, const void *buf, uint32_t len, uint32_t *outNum) {
    IOACPIPlatformDevice *dev = getGzfdDevice();
    if (!dev) return false;

    OSNumber *arg0 = OSNumber::withNumber(0ULL, 32);
    OSNumber *arg1 = OSNumber::withNumber(methodId, 32);
    OSData *arg2 = OSData::withBytes(buf, len);
    OSObject *result = nullptr;
    bool ok = false;

    if (arg0 && arg1 && arg2) {
        OSObject *params[3] = {arg0, arg1, arg2};
        IOReturn ret = dev->evaluateObject(methodName, &result, params, 3);
        if (ret == kIOReturnSuccess) {
            ok = true;
            if (outNum) {
                if (OSNumber *num = OSDynamicCast(OSNumber, result)) {
                    *outNum = num->unsigned32BitValue();
                } else if (OSData *data = OSDynamicCast(OSData, result)) {
                    if (data->getLength() >= sizeof(uint32_t)) {
                        const uint8_t *b = static_cast<const uint8_t *>(data->getBytesNoCopy());
                        *outNum = static_cast<uint32_t>(b[0]) |
                                  (static_cast<uint32_t>(b[1]) << 8) |
                                  (static_cast<uint32_t>(b[2]) << 16) |
                                  (static_cast<uint32_t>(b[3]) << 24);
                    } else {
                        ok = false;
                    }
                } else {
                    ok = false;
                }
            }
        }
    }

    if (result) result->release();
    if (arg0) arg0->release();
    if (arg1) arg1->release();
    if (arg2) arg2->release();
    return ok;
}

// Caller must hold gLock.
bool callWmaa(uint32_t methodId, uint32_t argVal, uint32_t *outNum) {
    return callGzfd("WMAA", methodId, &argVal, sizeof(argVal), outNum);
}

// Caller must hold gLock.
bool callWmaeSet(uint32_t featureId, uint32_t value) {
    uint32_t args[2] = {featureId, value};
    return callGzfd("WMAE", 0x12, args, sizeof(args), nullptr);
}

// Caller must hold gLock.
bool callWmaeGet(uint32_t featureId, uint32_t *outNum) {
    uint32_t args[2] = {featureId, 0};
    return callGzfd("WMAE", 0x11, args, sizeof(args), outNum);
}

// Caller must hold gLock.
IOACPIPlatformDevice *getSen1Device() {
    if (gSen1) return gSen1;
    IORegistryEntry *entry = IORegistryEntry::fromPath("IOACPIPlane:/_SB/IETM/SEN1");
    if (!entry) return nullptr;
    IOACPIPlatformDevice *dev = OSDynamicCast(IOACPIPlatformDevice, entry);
    if (!dev) {
        entry->release();
        return nullptr;
    }
    gSen1 = dev; // retained by fromPath
    return gSen1;
}

// Caller must hold gLock.
int readSen1TempC() {
    IOACPIPlatformDevice *dev = getSen1Device();
    if (!dev) return -1;
    OSObject *result = nullptr;
    int tempC = -1;
    if (dev->evaluateObject("_TMP", &result) == kIOReturnSuccess) {
        OSNumber *num = OSDynamicCast(OSNumber, result);
        if (num) {
            uint32_t raw = num->unsigned32BitValue();
            if (raw >= 2732u && raw <= 4200u) {
                tempC = (static_cast<int>(raw) - 2732 + 5) / 10;
            }
        }
    }
    if (result) result->release();
    return tempC;
}

void skinPolicyForMode(int mode, bool ac, int *outThreshC, int *outFloorW) {
    if (mode == kModeQuiet) {
        *outThreshC = 52;
        *outFloorW = ac ? 35 : 25;
    } else if (mode == kModeBalanced) {
        *outThreshC = 55;
        *outFloorW = ac ? 45 : 30;
    } else {
        *outThreshC = 0;
        *outFloorW = 0;
    }
}

int computeTargetEpp(int mode, bool ac) {
    if (!ac) {
        if (mode == kModeQuiet) return 184;
        if (mode == kModePerformance) return 84;
        return 128;
    }
    switch (mode) {
        case kModeQuiet: return 153;
        case kModeBalanced: return 64;
        case kModePerformance: return 32;
        case kModeExtreme: return 0;
        case kModeCustom: return 32;
        default: return 64;
    }
}

// Caller must hold gLock.
bool mapMchbar() {
    if (gMchPl) return true;
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return false;
    OSIterator *it = IOService::getMatchingServices(match);
    match->release();
    if (!it) return false;

    IOPCIDevice *host = nullptr;
    while (OSObject *o = it->getNextObject()) {
        IOPCIDevice *d = OSDynamicCast(IOPCIDevice, o);
        if (d && d->getBusNumber() == 0 && d->getDeviceNumber() == 0 && d->getFunctionNumber() == 0 &&
            (d->configRead32(0) & 0xFFFFU) == 0x8086U) {
            host = d;
            break;
        }
    }
    if (!host) {
        it->release();
        return false;
    }

    uint32_t barLo = host->configRead32(0x48);
    uint32_t barHi = host->configRead32(0x4C);
    it->release();
    if (barLo == 0xFFFFFFFFu || barHi == 0xFFFFFFFFu) return false;
    uint64_t bar = (static_cast<uint64_t>(barHi) << 32) | barLo;
    if (!(bar & 1ULL)) return false;
    uint64_t physBase = bar & 0x7FFFFFE0000ULL;
    if (physBase == 0) return false;

    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(physBase + 0x5000ULL,
                                                                     0x1000, kIODirectionInOut);
    if (!md) return false;
    gMchMap = md->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    md->release();
    if (!gMchMap) return false;

    gMchPl = reinterpret_cast<volatile uint32_t *>(gMchMap->getVirtualAddress() + 0x9A0);
    gMchOriginal = (static_cast<uint64_t>(gMchPl[1]) << 32) | gMchPl[0];
    gMchSaved = true;
    if (gMchOriginal >> 63) {
        gMchLocked = true;
        gPl = 0;
        IOLog("LegionECMode: MCHBAR power limit locked (0x%llx); pl disabled\n",
              static_cast<unsigned long long>(gMchOriginal));
    } else {
        IOLog("LegionECMode: MCHBAR power limit at boot 0x%llx\n",
              static_cast<unsigned long long>(gMchOriginal));
    }
    return true;
}

inline void writeMch(uint64_t v) {
    gMchPl[0] = static_cast<uint32_t>(v);
    gMchPl[1] = static_cast<uint32_t>(v >> 32);
}

// Verified factory profiles from Legion 5 Pro 2025 (255HX + RTX 5070)
// LENOVO_CAPABILITY_DATA_01 & BIOS SSD1 GDDV Block #2 (APAT).
void computeTargetPl(int mode, bool ac, int *outPl1, int *outPl2) {
    if (!ac) {
        if (mode == kModeQuiet) {
            *outPl1 = 35;
            *outPl2 = 60;
        } else {
            *outPl1 = 45;
            *outPl2 = 65;
        }
        return;
    }

    switch (mode) {
        case kModeQuiet:
            *outPl1 = 55;
            *outPl2 = 65;
            break;
        case kModeBalanced:
            *outPl1 = 70;
            *outPl2 = 125;
            break;
        case kModePerformance:
            *outPl1 = 120;
            *outPl2 = 185;
            break;
        case kModeExtreme:
            *outPl1 = 130;
            *outPl2 = 190;
            break;
        case kModeCustom:
            *outPl1 = gCustomPl1;
            *outPl2 = gCustomPl2;
            break;
        default:
            *outPl1 = 70;
            *outPl2 = 125;
            break;
    }
}

uint64_t buildMchPlValue(uint64_t msr610, uint32_t pwrShift, int pl1W, int pl2W) {
    uint64_t base = msr610 & ~(1ULL << 63);
    uint64_t raw1 = 0;
    uint64_t raw2 = 0;
    if (pl1W > 0) {
        raw1 = (pwrShift > kMaxValidRaplPwrShift) ? 0x7FFFULL : (static_cast<uint64_t>(pl1W) << pwrShift);
        if (raw1 > 0x7FFFULL) raw1 = 0x7FFFULL;
    }
    if (pl2W > 0) {
        raw2 = (pwrShift > kMaxValidRaplPwrShift) ? 0x7FFFULL : (static_cast<uint64_t>(pl2W) << pwrShift);
        if (raw2 > 0x7FFFULL) raw2 = 0x7FFFULL;
    }
    uint64_t lo = (base & ~0x00FE7FFFULL) | raw1 | (1ULL << 15) | (1ULL << 16) | (kTau56s << 17);
    uint64_t hi = (base & ~(0x7FFFULL << 32)) | (raw2 << 32) | (1ULL << 47);
    return (hi & 0xFFFFFFFF00000000ULL) | (lo & 0x00000000FFFFFFFFULL);
}

// Caller must hold gLock.
void syncCustomPlLocked() {
    bool ok1 = callWmaeSet(0x01020000, static_cast<uint32_t>(gCustomPl1));
    bool ok2 = callWmaeSet(0x01010000, static_cast<uint32_t>(gCustomPl2));
    if (ok1 && ok2) {
        gCustomSyncPending = 0;
    } else if (gCustomSyncPending > 0) {
        gCustomSyncPending--;
    }
}

// Caller must hold gLock.
void updateStatusLocked() {
    const char *mchState = gMchLocked ? "locked" : (gMchPl ? "mapped" : "unmapped");
    const char *conflictTag = (gConflictHits >= 2) ? " CONFLICT(add -legioncpunopl)" : "";
    char sen1Buf[16];
    if (gSen1C >= 0) snprintf(sen1Buf, sizeof(sen1Buf), "%d C", gSen1C);
    else snprintf(sen1Buf, sizeof(sen1Buf), "n/a");
    char eppBuf[24];
    if (!gEppSync) snprintf(eppBuf, sizeof(eppBuf), "0");
    else if (gEppState == 1 && gLastSyncedEpp >= 0) snprintf(eppBuf, sizeof(eppBuf), "1 (%d)", gLastSyncedEpp);
    else if (gEppState == 2 && gLastSyncedEpp >= 0) snprintf(eppBuf, sizeof(eppBuf), "1 (relay %d)", gLastSyncedEpp);
    else snprintf(eppBuf, sizeof(eppBuf), "1 (wait)");
    char fanBuf[32];
    if (gFan1Rpm >= 0 || gFan2Rpm >= 0) snprintf(fanBuf, sizeof(fanBuf), "%d/%d rpm", gFan1Rpm, gFan2Rpm);
    else snprintf(fanBuf, sizeof(fanBuf), "n/a");
    snprintf(gStatus, sizeof(gStatus),
             "mode 0x%x (%s), ac %d, pl %d, target %d/%d W, active %d/%d W, tau 56 s, hw_max %d/%d W, "
             "guard %d (cap %d W), skin %d (sen1 %s, cap %d W), epp %s, pkg %d C %d W, mchbar %s%s, rewrites %u, wakes %u, fan %s",
             gModeVal, modeName(gModeVal), gAcOnline, gPlApplied,
             gTargetPl1W, gTargetPl2W, gActivePl1W, gActivePl2W,
             gHwMaxPl1W, gHwMaxPl2W, gGuard, gGuardCapW,
             gSkinGuard, sen1Buf, gSkinCapW, eppBuf,
             gPkgTempC, gPkgW, mchState, conflictTag, gMchRewrites, gWakeCount, fanBuf);
}

// Caller must hold gLock.
void applyPowerLimitLocked() {
    if (!gPl || gMchLocked) {
        if (!gPl && gPlApplied && gMchSaved && !gMchLocked && gMchPl) {
            writeMch(gMchOriginal);
            gPlApplied = 0;
            gConflictHits = 0;
            gLastWant = 0;
        }
        return;
    }

    if (!mapMchbar() || gMchLocked) return;

    bool okUnit = false, ok610 = false;
    uint64_t unit = rdmsr64(kMsrRaplUnit, &okUnit);
    uint64_t msr610 = rdmsr64(kMsrPkgPowerLimit, &ok610);
    if (!okUnit || !ok610) return;

    uint32_t pwrShift = static_cast<uint32_t>(unit & 0xFULL);
    uint64_t timeUnit = (unit >> 16) & 0xFULL;
    if (pwrShift > kMaxValidRaplPwrShift || timeUnit != kExpectedRaplTimeUnit) {
        if (!gRaplUnitBadLogged) {
            gRaplUnitBadLogged = true;
            IOLog("LegionECMode: unexpected MSR_RAPL_POWER_UNIT 0x%llx; skipping MCHBAR write\n",
                  static_cast<unsigned long long>(unit));
        }
        return;
    }
    gRaplUnitBadLogged = false;

    int hwMax1 = static_cast<int>((msr610 & 0x7FFFULL) >> pwrShift);
    int hwMax2 = static_cast<int>(((msr610 >> 32) & 0x7FFFULL) >> pwrShift);
    gHwMaxPl1W = hwMax1;
    gHwMaxPl2W = hwMax2;

    int tgt1 = 0, tgt2 = 0;
    computeTargetPl(gModeVal, gAcOnline != 0, &tgt1, &tgt2);
    if (hwMax1 > 0) tgt1 = minInt(tgt1, hwMax1);
    if (hwMax2 > 0) tgt2 = minInt(tgt2, hwMax2);
    if (tgt2 < tgt1) tgt2 = tgt1;
    gTargetPl1W = tgt1;
    gTargetPl2W = tgt2;

    int act1 = tgt1;
    int act2 = tgt2;
    if (gGuardCapW > 0) {
        act1 = minInt(act1, gGuardCapW);
        act2 = minInt(act2, gGuardCapW);
        if (act2 < act1) act2 = act1;
    }
    if (gSkinCapW > 0) {
        act1 = minInt(act1, gSkinCapW);
        act2 = minInt(act2, gSkinCapW + 15);
        if (act2 < act1) act2 = act1;
    }
    gActivePl1W = act1;
    gActivePl2W = act2;

    uint64_t cur = (static_cast<uint64_t>(gMchPl[1]) << 32) | gMchPl[0];
    if (cur >> 63) {
        gMchLocked = true;
        gPl = 0;
        gPlApplied = 0;
        gConflictHits = 0;
        gLastWant = 0;
        IOLog("LegionECMode: MCHBAR power limit locked (0x%llx); pl disabled\n",
              static_cast<unsigned long long>(cur));
        return;
    }

    uint64_t want = buildMchPlValue(msr610, pwrShift, act1, act2);
    uint64_t msrNoLock = msr610 & ~(1ULL << 63);

    if (gPlApplied && gLastWant == want && cur != want && cur == msrNoLock && want != msrNoLock) {
        gConflictHits++;
    } else if (cur == want) {
        gConflictHits = 0;
    }

    if (cur != want) {
        writeMch(want);
        gMchRewrites++;
    }
    gLastWant = want;
    gPlApplied = 1;
}

IOReturn sleepWakeHandler(void *, void *, UInt32 messageType, IOService *, void *, vm_size_t) {
    if (messageType == kIOMessageSystemHasPoweredOn) {
        __atomic_store_n(&gWakePending, 1u, __ATOMIC_RELEASE);
    }
    return kIOReturnSuccess;
}

void tick(thread_call_param_t, thread_call_param_t) {
    __atomic_add_fetch(&gTickActive, 1u, __ATOMIC_ACQ_REL);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE) || !gLock) {
        __atomic_sub_fetch(&gTickActive, 1u, __ATOMIC_ACQ_REL);
        return;
    }

    int pushEpp = -1;
    int pushMode = 0;
    int pushAc = 1;
    uint32_t pushGen = 0;

    IOLockLock(gLock);
    if (!__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        bool wakeDue = (__atomic_exchange_n(&gWakePending, 0u, __ATOMIC_ACQ_REL) != 0);
        if (wakeDue) {
            gLastEnergyTime = 0;
            gWakeCount++;
            gPollNow = 1;
        }

        uint64_t upAbs = 0, upNs = 0;
        clock_get_uptime(&upAbs);
        absolutetime_to_nanoseconds(upAbs, &upNs);
        uint64_t upSec = upNs / NSEC_PER_SEC;

        bool doPoll = !gBootPolled || gPollNow || wakeDue || (upSec >= 35 && (gTickCount % 2 == 0));
        if (doPoll) {
            gBootPolled = true;
            gPollNow = 0;
            uint32_t hwMode = 0;
            int oldMode = gModeVal;
            if (callWmaa(0x2D, 0, &hwMode)) {
                gModeVal = static_cast<int>(hwMode);
                if (gModeVal != oldMode) {
                    gSkinCapW = 0;
                    gSkinHotSeconds = 0;
                    gSkinCoolSeconds = 0;
                }
            }
            uint32_t acVal = 1;
            if (callWmaa(0x3E, 0, &acVal)) {
                gAcOnline = (acVal != 0) ? 1 : 0;
            }
            gSen1C = readSen1TempC();
            if (gFanPoll) {
                uint32_t rpm = 0;
                if (callWmaeGet(kWmaeFan1Rpm, &rpm) && rpm <= kMaxValidFanRpm) {
                    __atomic_store_n(&gFan1Rpm, static_cast<int>(rpm), __ATOMIC_RELEASE);
                } else {
                    __atomic_store_n(&gFan1Rpm, -1, __ATOMIC_RELEASE);
                }
                rpm = 0;
                if (callWmaeGet(kWmaeFan2Rpm, &rpm) && rpm <= kMaxValidFanRpm) {
                    __atomic_store_n(&gFan2Rpm, static_cast<int>(rpm), __ATOMIC_RELEASE);
                } else {
                    __atomic_store_n(&gFan2Rpm, -1, __ATOMIC_RELEASE);
                }
            }
        }
        gTickCount++;

        if (gModeVal == kModeCustom && gAcOnline && gCustomSyncPending > 0) {
            syncCustomPlLocked();
        }

        gPkgTempC = pkgTempC();
        bool okUnit = false, okEnergy = false;
        uint64_t unit = rdmsr64(kMsrRaplUnit, &okUnit);
        uint64_t energy64 = rdmsr64(kMsrPkgEnergy, &okEnergy);
        if (okUnit && okEnergy) {
            uint32_t energy = static_cast<uint32_t>(energy64);
            uint64_t nowAbs = 0;
            clock_get_uptime(&nowAbs);
            if (gLastEnergyTime) {
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(nowAbs - gLastEnergyTime, &ns);
                uint64_t eShift = (unit >> 8) & 0x1FULL;
                if (ns && eShift < 32) {
                    uint64_t uj = (static_cast<uint64_t>(energy - gLastEnergy) * 1000000ULL) >> eShift;
                    gPkgW = static_cast<int>((uj * 1000ULL) / ns);
                }
            }
            gLastEnergy = energy;
            gLastEnergyTime = nowAbs;
        }

        if (!gPl || !gGuard || gMchLocked) {
            gGuardCapW = 0;
            gHotSeconds = 0;
            gCoolSeconds = 0;
        } else {
            gHotSeconds = (gPkgTempC >= 100) ? (gHotSeconds + 1) : 0;
            if (gHotSeconds >= 60) {
                int baseW = gGuardCapW ? gGuardCapW : maxInt(gPkgW, 55);
                gGuardCapW = maxInt(20, baseW - 10);
                gHotSeconds = 0;
                IOLog("LegionECMode: pkg %d C for 60 s at %d W, capping PL at %d W\n",
                      gPkgTempC, gPkgW, gGuardCapW);
            }
            if (gGuardCapW > 0) {
                gCoolSeconds = (gPkgTempC >= 0 && gPkgTempC < 90) ? (gCoolSeconds + 1) : 0;
                if (gCoolSeconds >= 30) {
                    gGuardCapW += 5;
                    gCoolSeconds = 0;
                    if (gTargetPl2W > 0 && gGuardCapW >= gTargetPl2W) {
                        gGuardCapW = 0;
                    }
                }
            }
        }

        int skinThresh = 0, skinFloor = 0;
        skinPolicyForMode(gModeVal, gAcOnline != 0, &skinThresh, &skinFloor);
        if (!gPl || !gSkinGuard || gMchLocked || gSen1C < 0 || skinThresh <= 0 || upSec < 35) {
            gSkinCapW = 0;
            gSkinHotSeconds = 0;
            gSkinCoolSeconds = 0;
        } else {
            if (gSen1C >= skinThresh) {
                gSkinHotSeconds++;
                gSkinCoolSeconds = 0;
                if (gSkinHotSeconds >= 10) {
                    int baseW = gSkinCapW ? gSkinCapW : maxInt(gTargetPl1W, skinFloor);
                    int nextCap = maxInt(skinFloor, baseW - 5);
                    if (nextCap != gSkinCapW) {
                        gSkinCapW = nextCap;
                        IOLog("LegionECMode: SEN1 %d C >= %d C, skin cap %d W\n",
                              gSen1C, skinThresh, gSkinCapW);
                    }
                    gSkinHotSeconds = 0;
                }
            } else if (gSkinCapW > 0 && gSen1C <= skinThresh - 3) {
                gSkinCoolSeconds++;
                gSkinHotSeconds = 0;
                if (gSkinCoolSeconds >= 20) {
                    gSkinCapW += 5;
                    gSkinCoolSeconds = 0;
                    if (gTargetPl1W > 0 && gSkinCapW >= gTargetPl1W) {
                        gSkinCapW = 0;
                    }
                }
            } else {
                gSkinHotSeconds = 0;
                gSkinCoolSeconds = 0;
            }
        }

        if (gEppSync) {
            if (gEppForceSync || wakeDue || (upSec >= 35 && (gModeVal != gLastEppMode || gAcOnline != gLastEppAc))) {
                pushEpp = computeTargetEpp(gModeVal, gAcOnline != 0);
                pushMode = gModeVal;
                pushAc = gAcOnline;
                pushGen = gEppGen;
                gEppForceSync = false;
            }
        } else {
            gEppForceSync = false;
            __atomic_store_n(&gTargetEpp, -1, __ATOMIC_RELEASE);
            gEppState = 0;
        }

        applyPowerLimitLocked();
        updateStatusLocked();
    }
    IOLockUnlock(gLock);

    if (pushEpp >= 0 && !__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        int eppVal = pushEpp;
        int sret = sysctlbyname("debug.legioncpu.epp", nullptr, nullptr, &eppVal, sizeof(eppVal));
        IOLockLock(gLock);
        if (!__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE) && gEppSync && gEppGen == pushGen) {
            gLastEppMode = pushMode;
            gLastEppAc = pushAc;
            gLastSyncedEpp = pushEpp;
            if (sret == 0) {
                __atomic_store_n(&gTargetEpp, -1, __ATOMIC_RELEASE);
                gEppState = 1;
            } else {
                // Keep non-zero fallback on relay because missing-CTLFLAG_KERN errno is unverified on target XNU.
                __atomic_store_n(&gTargetEpp, pushEpp, __ATOMIC_RELEASE);
                __atomic_add_fetch(&gEppSeq, 1, __ATOMIC_RELEASE);
                gEppState = 2;
            }
            updateStatusLocked();
        }
        IOLockUnlock(gLock);
    }

    IOLockLock(gLock);
    if (!__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE) && gTick) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(1, NSEC_PER_SEC, &deadline);
        thread_call_enter_delayed(gTick, deadline);
    }
    IOLockUnlock(gLock);
    __atomic_sub_fetch(&gTickActive, 1u, __ATOMIC_ACQ_REL);
}

uint64_t uptimeNsNow() {
    uint64_t upAbs = 0, upNs = 0;
    clock_get_uptime(&upAbs);
    absolutetime_to_nanoseconds(upAbs, &upNs);
    return upNs;
}

int sysctlAtomicIntRdHandler(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) {
    int val = __atomic_load_n(static_cast<int *>(arg1), __ATOMIC_ACQUIRE);
    return sysctl_handle_int(oidp, &val, 0, req);
}

int sysctlStatusHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    char buf[sizeof(gStatus)];
    if (!gLock) return ENXIO;
    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    strlcpy(buf, gStatus, sizeof(buf));
    IOLockUnlock(gLock);
    return sysctl_handle_string(oidp, buf, sizeof(buf), req);
}

int sysctlModeHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    if (!gLock) return ENXIO;
    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    if (!req->newptr) {
        uint64_t nowNs = uptimeNsNow();
        if (gLastModeReadNs == 0 || nowNs < gLastModeReadNs || nowNs - gLastModeReadNs >= kModeSwitchMinIntervalNs) {
            uint32_t hwMode = 0;
            if (callWmaa(0x2D, 0, &hwMode)) {
                gModeVal = static_cast<int>(hwMode);
            }
            gLastModeReadNs = nowNs;
        }
    }
    int val = gModeVal;
    IOLockUnlock(gLock);

    int err = sysctl_handle_int(oidp, &val, 0, req);
    if (err || !req->newptr) return err;

    if (!isValidMode(val)) return EINVAL;

    bool ok = false;
    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    uint64_t nowNs = uptimeNsNow();
    if (gModeSwitching || (gLastModeWriteNs != 0 && nowNs >= gLastModeWriteNs &&
                           nowNs - gLastModeWriteNs < kModeSwitchMinIntervalNs)) {
        IOLockUnlock(gLock);
        return EBUSY;
    }
    gModeSwitching = true;
    gLastModeWriteNs = nowNs;

    uint32_t curMode = static_cast<uint32_t>(gModeVal);
    callWmaa(0x2D, 0, &curMode);
    bool bounced = false;
    if (static_cast<int>(curMode) == kModeCustom && val != kModeCustom && val != kModeBalanced) {
        bounced = callWmaa(0x2C, static_cast<uint32_t>(kModeBalanced), nullptr);
        if (bounced) {
            IOLockUnlock(gLock);
            IOSleep(20);
            IOLockLock(gLock);
            if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
                gModeSwitching = false;
                IOLockUnlock(gLock);
                return ENXIO;
            }
        }
    }
    ok = callWmaa(0x2C, static_cast<uint32_t>(val), nullptr);
    if (ok) {
        uint32_t hwMode = 0;
        if (callWmaa(0x2D, 0, &hwMode)) {
            gModeVal = static_cast<int>(hwMode);
        } else {
            gModeVal = val;
        }
        gPollNow = 1;
        gSkinCapW = 0;
        gSkinHotSeconds = 0;
        gSkinCoolSeconds = 0;
        if (gEppSync) gEppForceSync = true;
        if (gModeVal == kModeCustom) {
            gCustomSyncPending = kCustomSyncMaxRetries;
            if (gAcOnline) syncCustomPlLocked();
        }
        applyPowerLimitLocked();
        updateStatusLocked();
    } else if (bounced) {
        uint32_t hwMode = static_cast<uint32_t>(kModeBalanced);
        if (!callWmaa(0x2D, 0, &hwMode)) hwMode = static_cast<uint32_t>(kModeBalanced);
        gModeVal = static_cast<int>(hwMode);
        gPollNow = 1;
        gSkinCapW = 0;
        gSkinHotSeconds = 0;
        gSkinCoolSeconds = 0;
        if (gEppSync) gEppForceSync = true;
        applyPowerLimitLocked();
        updateStatusLocked();
    }
    gModeSwitching = false;
    IOLockUnlock(gLock);
    return ok ? 0 : EIO;
}

int sysctlBoolHandler(struct sysctl_oid *oidp, void *arg1, int, struct sysctl_req *req) {
    int *target = static_cast<int *>(arg1);
    if (!gLock) return ENXIO;
    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    int v = *target;
    IOLockUnlock(gLock);

    int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr) return err;
    if (v != 0 && v != 1) return EINVAL;

    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    if (target == &gPl && v == 1 && gMchLocked) {
        IOLockUnlock(gLock);
        return ENOTSUP;
    }
    *target = v;
    if (target == &gEppSync) {
        if (v == 1) {
            gEppForceSync = true;
        } else {
            gEppGen++;
            gEppForceSync = false;
            __atomic_store_n(&gTargetEpp, -1, __ATOMIC_RELEASE);
            gEppState = 0;
        }
    } else if (target == &gSkinGuard && v == 0) {
        gSkinCapW = 0;
        gSkinHotSeconds = 0;
        gSkinCoolSeconds = 0;
    }
    gPollNow = 1;
    applyPowerLimitLocked();
    updateStatusLocked();
    IOLockUnlock(gLock);
    return 0;
}

int sysctlCustomPlHandler(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req) {
    char buf[32];
    if (!gLock) return ENXIO;
    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    snprintf(buf, sizeof(buf), "%d,%d", gCustomPl1, gCustomPl2);
    IOLockUnlock(gLock);

    int err = sysctl_handle_string(oidp, buf, sizeof(buf), req);
    if (err || !req->newptr) return err;

    const char *p = buf;
    int vals[2] = {0, 0};
    for (int i = 0; i < 2; i++) {
        int n = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9' && digits < 4) {
            n = n * 10 + (*p - '0');
            p++;
            digits++;
        }
        if (!digits) return EINVAL;
        vals[i] = n;
        if (i == 0 && *p++ != ',') return EINVAL;
    }
    if (*p && *p != '\n') return EINVAL;

    int pl1 = vals[0];
    int pl2 = vals[1];
    if (pl1 < 50 || pl1 > 135 || pl2 < 60 || pl2 > 195 || pl2 < pl1) return EINVAL;

    IOLockLock(gLock);
    if (__atomic_load_n(&gStopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(gLock);
        return ENXIO;
    }
    gCustomPl1 = pl1;
    gCustomPl2 = pl2;
    gCustomSyncPending = kCustomSyncMaxRetries;
    gPollNow = 1;
    if (gModeVal == kModeCustom && gAcOnline) {
        syncCustomPlLocked();
    }
    applyPowerLimitLocked();
    updateStatusLocked();
    IOLockUnlock(gLock);
    return 0;
}

} // namespace

SYSCTL_NODE(_debug, OID_AUTO, legionec, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "Legion EC power mode control");
SYSCTL_PROC(_debug_legionec, OID_AUTO, mode,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY | CTLFLAG_LOCKED,
            &gModeVal, 0, sysctlModeHandler, "I",
            "Legion EC mode (1=Quiet, 2=Balanced, 3=Performance, 224=Extreme, 255=Custom)");
SYSCTL_PROC(_debug_legionec, OID_AUTO, pl,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gPl, 0, sysctlBoolHandler, "I",
            "1=manage MCHBAR PL1/PL2/Tau per mode, 0=restore boot value");
SYSCTL_PROC(_debug_legionec, OID_AUTO, guard,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gGuard, 0, sysctlBoolHandler, "I",
            "1=step PL down after 60 s at >=100 C, 0=disabled");
SYSCTL_PROC(_debug_legionec, OID_AUTO, skin_guard,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gSkinGuard, 0, sysctlBoolHandler, "I",
            "1=SEN1 skin-temp PL cap (Quiet 52 C / Balanced 55 C), 0=disabled");
SYSCTL_PROC(_debug_legionec, OID_AUTO, epp,
            CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            &gEppSync, 0, sysctlBoolHandler, "I",
            "1=sync per-mode EPP to debug.legioncpu.epp, 0=disabled");
SYSCTL_PROC(_debug_legionec, OID_AUTO, target_epp,
            CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            &gTargetEpp, 0, sysctlAtomicIntRdHandler, "I",
            "Target HWP EPP for current mode (-1=inactive)");
SYSCTL_PROC(_debug_legionec, OID_AUTO, epp_seq,
            CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            &gEppSeq, 0, sysctlAtomicIntRdHandler, "I",
            "Monotonic counter incremented on EPP sync requests");
SYSCTL_PROC(_debug_legionec, OID_AUTO, fan1_rpm,
            CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            &gFan1Rpm, 0, sysctlAtomicIntRdHandler, "I",
            "CPU fan (Fan 1) speed in RPM (-1=unavailable)");
SYSCTL_PROC(_debug_legionec, OID_AUTO, fan2_rpm,
            CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED,
            &gFan2Rpm, 0, sysctlAtomicIntRdHandler, "I",
            "GPU fan (Fan 2) speed in RPM (-1=unavailable)");
SYSCTL_PROC(_debug_legionec, OID_AUTO, custom_pl,
            CTLTYPE_STRING | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlCustomPlHandler, "A",
            "Custom mode PL1,PL2 watts (e.g. 70,125)");
SYSCTL_PROC(_debug_legionec, OID_AUTO, status,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlStatusHandler, "A", "LegionECMode status");

static void unregisterSysctls() {
    sysctl_unregister_oid(&sysctl__debug_legionec_status);
    sysctl_unregister_oid(&sysctl__debug_legionec_custom_pl);
    sysctl_unregister_oid(&sysctl__debug_legionec_fan2_rpm);
    sysctl_unregister_oid(&sysctl__debug_legionec_fan1_rpm);
    sysctl_unregister_oid(&sysctl__debug_legionec_epp_seq);
    sysctl_unregister_oid(&sysctl__debug_legionec_target_epp);
    sysctl_unregister_oid(&sysctl__debug_legionec_epp);
    sysctl_unregister_oid(&sysctl__debug_legionec_skin_guard);
    sysctl_unregister_oid(&sysctl__debug_legionec_guard);
    sysctl_unregister_oid(&sysctl__debug_legionec_pl);
    sysctl_unregister_oid(&sysctl__debug_legionec_mode);
    sysctl_unregister_oid(&sysctl__debug_legionec);
}

class LegionECMode : public IOService {
    OSDeclareDefaultStructors(LegionECMode)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
};

#define super IOService
OSDefineMetaClassAndStructors(LegionECMode, IOService)

bool LegionECMode::start(IOService *provider) {
    if (!super::start(provider)) return false;

    gDisabled = false;
    gMchSaved = false;
    gMchLocked = false;
    gMchOriginal = 0;
    gLastWant = 0;
    gModeVal = kModeBalanced;
    gAcOnline = 1;
    gPl = 1;
    gGuard = 1;
    gSkinGuard = 1;
    gEppSync = 1;
    gFanPoll = 1;
    gPlApplied = 0;
    gCustomPl1 = 70;
    gCustomPl2 = 125;
    gCustomSyncPending = 0;
    gPollNow = 0;
    gBootPolled = false;
    gTargetPl1W = 70;
    gTargetPl2W = 125;
    gActivePl1W = 70;
    gActivePl2W = 125;
    gHwMaxPl1W = 0;
    gHwMaxPl2W = 0;
    gGuardCapW = 0;
    gHotSeconds = 0;
    gCoolSeconds = 0;
    gSen1C = -1;
    __atomic_store_n(&gFan1Rpm, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&gFan2Rpm, -1, __ATOMIC_RELEASE);
    gSkinCapW = 0;
    gSkinHotSeconds = 0;
    gSkinCoolSeconds = 0;
    gLastSyncedEpp = -1;
    gLastEppMode = -1;
    gLastEppAc = -1;
    gEppState = 0;
    gEppForceSync = false;
    __atomic_store_n(&gTargetEpp, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&gEppSeq, 0, __ATOMIC_RELEASE);
    gPkgTempC = -1;
    gPkgW = -1;
    gLastEnergy = 0;
    gLastEnergyTime = 0;
    gMchRewrites = 0;
    gConflictHits = 0;
    gWakeCount = 0;
    gTickCount = 0;
    gEppGen = 0;
    gLastModeWriteNs = 0;
    gLastModeReadNs = 0;
    gModeSwitching = false;
    gRaplUnitBadLogged = false;
    strlcpy(gStatus, "starting", sizeof(gStatus));
    __atomic_store_n(&gStopping, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gTickActive, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gWakePending, 0u, __ATOMIC_RELEASE);

    int flag = 0;
    if (PE_parse_boot_argn("-legionecoff", &flag, sizeof(flag))) {
        gDisabled = true;
        IOLog("LegionECMode: disabled by -legionecoff\n");
        return false;
    }
    if (PE_parse_boot_argn("-legionecnopl", &flag, sizeof(flag))) {
        gPl = 0;
    }
    if (PE_parse_boot_argn("-legionecnoguard", &flag, sizeof(flag))) {
        gGuard = 0;
    }
    if (PE_parse_boot_argn("-legionecnoepp", &flag, sizeof(flag))) {
        gEppSync = 0;
    }
    if (PE_parse_boot_argn("-legionecnoskin", &flag, sizeof(flag))) {
        gSkinGuard = 0;
    }
    if (PE_parse_boot_argn("-legionecnofan", &flag, sizeof(flag))) {
        gFanPoll = 0;
    }

    if (!gLock) {
        gLock = IOLockAlloc();
        if (!gLock) return false;
    }

    sysctl_register_oid(&sysctl__debug_legionec);
    sysctl_register_oid(&sysctl__debug_legionec_mode);
    sysctl_register_oid(&sysctl__debug_legionec_pl);
    sysctl_register_oid(&sysctl__debug_legionec_guard);
    sysctl_register_oid(&sysctl__debug_legionec_skin_guard);
    sysctl_register_oid(&sysctl__debug_legionec_epp);
    sysctl_register_oid(&sysctl__debug_legionec_target_epp);
    sysctl_register_oid(&sysctl__debug_legionec_epp_seq);
    sysctl_register_oid(&sysctl__debug_legionec_fan1_rpm);
    sysctl_register_oid(&sysctl__debug_legionec_fan2_rpm);
    sysctl_register_oid(&sysctl__debug_legionec_custom_pl);
    sysctl_register_oid(&sysctl__debug_legionec_status);

    gSleepWakeNote = registerPrioritySleepWakeInterest(sleepWakeHandler, nullptr, nullptr);
    if (!gSleepWakeNote) {
        IOLog("LegionECMode: failed to register sleep/wake interest\n");
    }
    gTick = thread_call_allocate(tick, nullptr);
    if (!gTick) {
        IOLog("LegionECMode: failed to allocate tick thread_call\n");
        if (gSleepWakeNote) {
            gSleepWakeNote->remove();
            gSleepWakeNote = nullptr;
        }
        unregisterSysctls();
        IOLockFree(gLock);
        gLock = nullptr;
        return false;
    }
    uint64_t deadline = 0;
    clock_interval_to_deadline(3, NSEC_PER_SEC, &deadline);
    thread_call_enter_delayed(gTick, deadline);

    registerService();
    IOLog("LegionECMode: v2.0.5 started (pl=%d, guard=%d, skin=%d, epp=%d, fan=%d)\n",
          gPl, gGuard, gSkinGuard, gEppSync, gFanPoll);
    return true;
}

void LegionECMode::stop(IOService *provider) {
    if (gDisabled) {
        super::stop(provider);
        return;
    }

    thread_call_t tc = nullptr;
    if (gLock) {
        IOLockLock(gLock);
        __atomic_store_n(&gStopping, 1u, __ATOMIC_RELEASE);
        tc = gTick;
        gTick = nullptr;
        IOLockUnlock(gLock);
    } else {
        __atomic_store_n(&gStopping, 1u, __ATOMIC_RELEASE);
        tc = gTick;
        gTick = nullptr;
    }

    bool tickDrained = true;
    if (tc) {
        thread_call_cancel(tc);
        tickDrained = false;
        for (int waitIter = 0; waitIter < 400; ++waitIter) {
            thread_call_cancel(tc);
            if (__atomic_load_n(&gTickActive, __ATOMIC_ACQUIRE) == 0 && thread_call_free(tc)) {
                tickDrained = true;
                break;
            }
            IOSleep(5);
        }
        if (!tickDrained) {
            IOLog("LegionECMode: thread_call_free timed out on stop\n");
        }
    }

    if (gSleepWakeNote) {
        gSleepWakeNote->remove();
        gSleepWakeNote = nullptr;
    }

    unregisterSysctls();

    if (gLock) {
        IOLockLock(gLock);
        if (gPlApplied && gMchSaved && !gMchLocked && gMchPl) {
            writeMch(gMchOriginal);
            gPlApplied = 0;
        }
        gMchPl = nullptr;
        if (gMchMap) {
            gMchMap->release();
            gMchMap = nullptr;
        }
        if (gSen1) {
            gSen1->release();
            gSen1 = nullptr;
        }
        if (gGzfd) {
            gGzfd->release();
            gGzfd = nullptr;
        }
        IOLockUnlock(gLock);
        if (tickDrained) {
            IOLockFree(gLock);
            gLock = nullptr;
        }
    }

    super::stop(provider);
}

extern "C" {
kern_return_t _start(kmod_info_t *ki, void *data);
kern_return_t _stop(kmod_info_t *ki, void *data);
kern_return_t (*_realmain)(kmod_info_t *ki, void *data) = nullptr;
kern_return_t (*_antimain)(kmod_info_t *ki, void *data) = nullptr;
__attribute__((visibility("default")))
KMOD_EXPLICIT_DECL(org.kslengyu.LegionECMode, "2.0.5", _start, _stop)
}
