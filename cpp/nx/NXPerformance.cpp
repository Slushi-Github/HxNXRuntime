/**
 * @file NXPerformance.cpp
 * @brief Official Nintendo Switch performance control (apm:am + applet).
 *
 * See NXPerformance.h. This file is always part of the NX build; the
 * HXCPP_NX_NO_OVERCLOCK check lives here and swaps the real implementation for
 * stubs, so user code can keep calling the same symbols in both builds.
 *
 * Implementation notes
 * --------------------
 * The system only uses a PerformanceConfiguration while no CPU boost mode is
 * active. FastLoad / Type2 boost modes force their own configuration
 * (0x92220009/0A and 0x9222000B/0C, GPU at 76.8 MHz) and ignore whatever was
 * written with apmSetPerformanceConfiguration().
 *
 * That is why the sequence matters:
 *   1. Leave the boost state with appletSetCpuBoostMode(Normal).
 *      appletCancelCpuBoostMode() does not reliably restore the clocks on
 *      current firmware, so it is not used here.
 *   2. Write the Normal/Boost configurations while the boost mode is off.
 *   3. Enter FastLoad only if the requested profile needs it.
 *
 * The active configuration is re-applied when the applet regains focus (home
 * menu / sleep), because the system switches to a low-power boost mode while
 * the app is in the background and does not undo it on resume.
 *
 * This file only talks to `apm` and `applet`, and only while those services
 * are open. It does not open extra services (clkrst, pcv, ...): doing so on
 * every call churns the service-manager sessions and can leave later service
 * opens (audio, fs) without a free session.
 */

#include "NXPerformance.h"

#ifdef HXCPP_NX_NO_OVERCLOCK

// Disabled at build time: the symbols must still exist so Haxe code links,
// but nothing here touches apm, applet or the clocks.
int nx_perf_is_available(void) { return 0; }
int nx_perf_get_operation_mode(void) { return -1; }
int nx_perf_get_performance_mode(void) { return -1; }
unsigned int nx_perf_get_current_configuration(void) { return 0; }
unsigned int nx_perf_get_configuration(int mode) { (void)mode; return 0; }
int nx_perf_set_configuration(int mode, unsigned int configuration) { (void)mode; (void)configuration; return -1; }
int nx_perf_set_cpu_boost(int mode) { (void)mode; return -1; }
int nx_perf_apply(int profile) { (void)profile; return -1; }
int nx_perf_refresh(void) { return 0; }
int nx_perf_applied_profile(void) { return NxPerfProfile_Default; }
void nx_perf_restore(void) {}
void nx_perf_shutdown(void) {}

#else // HXCPP_NX_NO_OVERCLOCK

#include <switch.h>

// Official PerformanceConfiguration values used by the profiles. See
// https://switchbrew.org/wiki/PTM_services#PerformanceConfiguration.
#define NX_PERF_DOCKED_NORMAL      0x00010001u // 1020 / 768.0 / 1600.0
#define NX_PERF_DOCKED_BOOST       0x00010001u
#define NX_PERF_HANDHELD_NORMAL    0x00020004u // 1020 / 384.0 / 1331.2
#define NX_PERF_HANDHELD_BOOST     0x92220008u // 1020 / 460.8 / 1331.2
#define NX_PERF_HANDHELD_PLUS      0x92220008u // 1020 / 460.8 / 1331.2 (official boost config, used as Normal)
#define NX_PERF_SAVER_DOCKED       0x00020000u // 1020 / 230.4 / 1600.0 (docked only)
#define NX_PERF_SAVER_HANDHELD     0x00020005u // 1020 / 307.2 / 1065.6

static bool sApmReady = false;
static bool sApmOwned = false;
static bool sSaved = false;
static bool sHookRegistered = false;
static bool sReapplying = false;

static u32 sSavedNormal = 0;
static u32 sSavedBoost = 0;
static int sAppliedProfile = NxPerfProfile_Default;
static int sAppliedOperationMode = -1;
static AppletFocusState sLastFocus = AppletFocusState_InFocus;

static AppletHookCookie sHookCookie;

static bool nxPerfAppletActive(void)
{
    // appletGetAppletType() returns the cached type, which is AppletType_None
    // while appletInitialize() has not run (or after appletExit()).
    return appletGetAppletType() != AppletType_None;
}

/** Re-applies the active profile when the applet comes back to the foreground. */
static void nxPerfAppletHook(AppletHookType type, void *param)
{
    (void)param;

    if (sReapplying || sAppliedProfile == NxPerfProfile_Default)
        return;

    bool reapplied = false;

    if (type == AppletHookType_OnFocusState)
    {
        if (appletGetFocusState() == AppletFocusState_InFocus)
            reapplied = true;
    }
    else if (type == AppletHookType_OnResume)
    {
        reapplied = true;
    }

    if (!reapplied)
        return;

    sReapplying = true;
    nx_perf_apply(sAppliedProfile);
    sReapplying = false;
}

static void nxPerfEnsureHook(void)
{
    if (sHookRegistered)
        return;

    appletHook(&sHookCookie, nxPerfAppletHook, NULL);
    sHookRegistered = true;
}

/**
 * Initializes apm only when nobody else did (appletInitialize usually does).
 */
static Result nxPerfEnsureService(void)
{
    if (sApmReady)
        return 0;

    if (!serviceIsActive(apmGetServiceSession()))
    {
        Result rc = apmInitialize();
        if (R_FAILED(rc))
            return rc;
        sApmOwned = true;
    }

    sApmReady = true;
    return 0;
}

/**
 * Captures both performance modes exactly once, before the first change.
 */
static void nxPerfCaptureState(void)
{
    if (sSaved)
        return;

    u32 normal = 0;
    u32 boost = 0;

    if (R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &normal)))
        normal = 0;
    if (R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Boost, &boost)))
        boost = 0;

    sSavedNormal = normal;
    sSavedBoost = boost;
    sSaved = true;
}

int nx_perf_is_available(void)
{
    return R_SUCCEEDED(nxPerfEnsureService()) ? 1 : 0;
}

int nx_perf_get_operation_mode(void)
{
    return (int)appletGetOperationMode();
}

int nx_perf_get_performance_mode(void)
{
    if (R_FAILED(nxPerfEnsureService()))
        return -1;

    ApmPerformanceMode mode = ApmPerformanceMode_Invalid;
    if (R_FAILED(apmGetPerformanceMode(&mode)))
        return -1;

    return (int)mode;
}

u32 nx_perf_get_current_configuration(void)
{
    u32 configuration = 0;

    // applet exposes the active configuration (7.0.0+). Fall back to apm when
    // the applet command is not available on the running firmware.
    if (R_SUCCEEDED(appletGetCurrentPerformanceConfiguration(&configuration)))
        return configuration;

    if (R_FAILED(nxPerfEnsureService()))
        return 0;

    if (R_FAILED(apmGetPerformanceConfiguration(ApmPerformanceMode_Normal, &configuration)))
        return 0;

    return configuration;
}

u32 nx_perf_get_configuration(int mode)
{
    if (R_FAILED(nxPerfEnsureService()))
        return 0;

    u32 configuration = 0;
    if (R_FAILED(apmGetPerformanceConfiguration((ApmPerformanceMode)mode, &configuration)))
        return 0;

    return configuration;
}

int nx_perf_set_configuration(int mode, u32 configuration)
{
    Result rc = nxPerfEnsureService();
    if (R_FAILED(rc))
        return rc;

    nxPerfCaptureState();

    rc = apmSetPerformanceConfiguration((ApmPerformanceMode)mode, configuration);
    if (R_SUCCEEDED(rc))
    {
        // A raw write is not a managed profile; do not let refresh() override it.
        sAppliedProfile = NxPerfProfile_Default;
        sAppliedOperationMode = -1;
    }

    return rc;
}

int nx_perf_set_cpu_boost(int mode)
{
    Result rc = nxPerfEnsureService();
    if (R_FAILED(rc))
        return rc;

    nxPerfCaptureState();

    return appletSetCpuBoostMode((ApmCpuBoostMode)mode);
}

int nx_perf_apply(int profile)
{
    if (profile < NxPerfProfile_Default || profile > NxPerfProfile_PerformancePlus)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    if (profile == NxPerfProfile_Default)
    {
        nx_perf_restore();
        return 0;
    }

    Result rc = nxPerfEnsureService();
    if (R_FAILED(rc))
        return rc;

    nxPerfCaptureState();
    nxPerfEnsureHook();

    bool docked = appletGetOperationMode() == AppletOperationMode_Console;

    u32 normal = 0;
    u32 boost = 0;
    bool fastLoad = false;

    switch (profile)
    {
    case NxPerfProfile_Performance:
        normal = docked ? NX_PERF_DOCKED_NORMAL : NX_PERF_HANDHELD_NORMAL;
        boost = docked ? NX_PERF_DOCKED_BOOST : NX_PERF_HANDHELD_BOOST;
        break;

    case NxPerfProfile_FastLoad:
        normal = docked ? NX_PERF_DOCKED_NORMAL : NX_PERF_HANDHELD_NORMAL;
        boost = docked ? NX_PERF_DOCKED_BOOST : NX_PERF_HANDHELD_BOOST;
        fastLoad = true;
        break;

    case NxPerfProfile_PowerSaver:
        normal = docked ? NX_PERF_SAVER_DOCKED : NX_PERF_SAVER_HANDHELD;
        boost = normal;
        break;

    case NxPerfProfile_PerformancePlus:
        // 0x92220008 is the official handheld configuration with the GPU at
        // 460.8 MHz (CPU 1020, RAM 1331.2). It is marked as a boost config, but
        // apm accepts it as the Normal configuration (that is how commercial
        // games request it; libnx notes that official apps do not use mode 1).
        // Docked already runs at 768 MHz, so it keeps the docked config.
        normal = docked ? NX_PERF_DOCKED_NORMAL : NX_PERF_HANDHELD_PLUS;
        boost = docked ? NX_PERF_DOCKED_BOOST : NX_PERF_HANDHELD_PLUS;
        break;

    default:
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    // Step 1: leave the boost state. A boost mode forces its own low-GPU
    // configuration and makes the writes below ineffective, so this has to
    // happen first. Set(Normal) is the reliable way to clear it.
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);

    // Give the system a moment to actually leave the boost state.
    svcSleepThread(2000000ULL); // 2 ms

    // Step 2: write both performance configurations while boost is off.
    Result rcNormal = apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, normal);
    if (R_FAILED(rcNormal))
        return rcNormal;

    apmSetPerformanceConfiguration(ApmPerformanceMode_Boost, boost);

    // Step 3: enter FastLoad only if requested. The system installs its own
    // 0x92220009/0x9222000A configuration for it, so it must not be written
    // by hand (apm rejects those values as a Boost configuration).
    if (fastLoad)
        appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);

    sAppliedProfile = profile;
    sAppliedOperationMode = (int)appletGetOperationMode();

    return 0;
}

int nx_perf_refresh(void)
{
    if (sAppliedProfile == NxPerfProfile_Default)
        return 0;

    // Catch a focus change even if the applet hook was not registered in time.
    AppletFocusState focus = appletGetFocusState();
    if (focus == AppletFocusState_InFocus && sLastFocus != AppletFocusState_InFocus)
    {
        sLastFocus = focus;
        return nx_perf_apply(sAppliedProfile);
    }
    sLastFocus = focus;

    if ((int)appletGetOperationMode() == sAppliedOperationMode)
        return 0;

    return nx_perf_apply(sAppliedProfile);
}

int nx_perf_applied_profile(void)
{
    return sAppliedProfile;
}

void nx_perf_restore(void)
{
    if (!sSaved || !sApmReady)
    {
        sAppliedProfile = NxPerfProfile_Default;
        sAppliedOperationMode = -1;
        return;
    }

    // If the applet service is already gone (shutdown path), there is nothing
    // safe left to call; the system restores the clocks when the process exits.
    if (!nxPerfAppletActive())
    {
        sAppliedProfile = NxPerfProfile_Default;
        sAppliedOperationMode = -1;
        return;
    }

    // Clear the boost state first so the restored configurations are the ones
    // the system actually uses.
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);

    svcSleepThread(2000000ULL); // 2 ms

    if (sSavedNormal != 0)
        apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, sSavedNormal);
    if (sSavedBoost != 0)
        apmSetPerformanceConfiguration(ApmPerformanceMode_Boost, sSavedBoost);

    sAppliedProfile = NxPerfProfile_Default;
    sAppliedOperationMode = -1;
}

void nx_perf_shutdown(void)
{
    nx_perf_restore();

    if (sHookRegistered)
    {
        appletUnhook(&sHookCookie);
        sHookRegistered = false;
    }

    if (sApmOwned)
    {
        apmExit();
        sApmOwned = false;
    }

    sApmReady = false;
    sSaved = false;
}

#endif // HXCPP_NX_NO_OVERCLOCK
