/*
 * Copyright (c) Souldbminer and Horizon OC Contributors
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms and conditions of the GNU General Public License,
 * version 2, as published by the Free Software Foundation.
 *
 * This program is distributed in the hope it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
 * more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

#include "governor.hpp"
#include "process_management.hpp"
#include <hocclk/clock_manager.h>
namespace governor {

    #define POLL_NS 5'000'000       // 5 ms  – governor poll rate
    #define DOWN_HOLD_TICKS 10      // 50 ms – how long to hold in POLL_NS while ramping down
    #define STEP_UTIL 900           // multiplier for step calculations

    bool isGpuGovernorEnabled = false;
    bool isCpuGovernorEnabled = false;
    bool lastGpuGovernorState = false;
    bool lastCpuGovernorState = false;
    bool lastVrrGovernorState = false;
    bool hasChanged = true;
    bool isCpuGovernorInBoostMode = false;
    bool isVRREnabled = false;

    // Single merged governor thread (CPU + GPU + VRR)
    Thread governorTHREAD;

    void HandleGovernor(bool isBoost)
    {
        // If governing is globally disabled, deactivate all governors and bail.
        if (!config::GetConfigValue(HocClkConfigValue_AllowGoverning)) {
            if (isCpuGovernorEnabled && !isBoost) { board::ResetToStockCpu(); }
            if (isGpuGovernorEnabled) { board::ResetToStockGpu(); }
            isCpuGovernorEnabled  = false;
            isGpuGovernorEnabled  = false;
            isVRREnabled          = false;
            lastCpuGovernorState  = false;
            lastGpuGovernorState  = false;
            lastVrrGovernorState  = false;
            return;
        }

        // Read each priority level as a raw packed value — no chain fallthrough here.
        // The packed u32 encodes three independent component states (CPU/GPU/VRR), each
        // 8 bits wide.  A component value of 0 (DoNotOverride) at one level means
        // "use whatever the next lower-priority level says for THIS component."
        //
        // The previous code did a single chain-fallthrough on the whole packed word:
        // if any component in the temp override was non-zero (e.g. CPU=Disabled,
        // GPU=DoNotOverride → packed=0x0001), the whole word was used and the GPU
        // component stayed 0.  resolve(0, 0) → DoNotOverride → GPU governor disabled,
        // silently ignoring an app-profile GPU=Enabled setting.
        //
        // Fix: read all three levels independently, then resolve each component
        // separately so a DoNotOverride in one component of temp can fall through
        // to the app/global setting for that component while other components honour
        // the temp override.
        u32 tempPacked   = clockManager::gContext.overrideFreqs[HocClkModule_Governor];
        u32 appPacked    = config::GetAutoClockHz(clockManager::gContext.applicationId,
                               HocClkModule_Governor, clockManager::gContext.profile, true);
        u32 globalPacked = config::GetAutoClockHz(HOCCLK_GLOBAL_PROFILE_TID,
                               HocClkModule_Governor, clockManager::gContext.profile, true);

        auto resolveComponent = [](u8 tempVal, u8 appVal, u8 globalVal) -> u8 {
            if (tempVal   != ComponentGovernor_DoNotOverride) return tempVal;
            if (appVal    != ComponentGovernor_DoNotOverride) return appVal;
            if (globalVal != ComponentGovernor_DoNotOverride) return globalVal;
            return ComponentGovernor_DoNotOverride;
        };

        u8 effectiveCpu = resolveComponent(GovernorStateCpu(tempPacked),
                                           GovernorStateCpu(appPacked),
                                           GovernorStateCpu(globalPacked));
        u8 effectiveGpu = resolveComponent(GovernorStateGpu(tempPacked),
                                           GovernorStateGpu(appPacked),
                                           GovernorStateGpu(globalPacked));
        u8 effectiveVrr = resolveComponent(GovernorStateVrr(tempPacked),
                                           GovernorStateVrr(appPacked),
                                           GovernorStateVrr(globalPacked));

        bool newCpuGovernorState = (effectiveCpu == ComponentGovernor_Enabled);
        bool newGpuGovernorState = (effectiveGpu == ComponentGovernor_Enabled);
        bool newVrrGovernorState = (effectiveVrr == ComponentGovernor_Enabled);

        isCpuGovernorEnabled = newCpuGovernorState;
        isGpuGovernorEnabled = newGpuGovernorState;
        isVRREnabled         = newVrrGovernorState;

        // No 100ms sync sleeps needed — everything runs in one thread now.
        // CPU is not reset during boost: stock there is a plain 1785 MHz (no KIP boost
        // clock), and SetClocks leaves the CPU alone during boost, so it would stay there.
        if (newCpuGovernorState == false && lastCpuGovernorState == true && !isBoost)
            board::ResetToStockCpu();
        if (newGpuGovernorState == false && lastGpuGovernorState == true)
            board::ResetToStockGpu();
        if (newVrrGovernorState == false && lastVrrGovernorState == true)
            board::ResetToStockDisplay();

        if (newCpuGovernorState != lastCpuGovernorState || newGpuGovernorState != lastGpuGovernorState || newVrrGovernorState != lastVrrGovernorState) {
            fileUtils::LogLine("[mgr] Governor state changed: CPU %s, GPU %s, VRR %s",
                newCpuGovernorState ? "enabled" : "disabled",
                newGpuGovernorState ? "enabled" : "disabled",
                newVrrGovernorState ? "enabled" : "disabled");
            lastCpuGovernorState = newCpuGovernorState;
            lastGpuGovernorState = newGpuGovernorState;
            lastVrrGovernorState = newVrrGovernorState;
        }
    }

    u32 SchedutilTargetHz(u32 util, u32 tableMaxHz)
    {
        u64 hz = (u64)tableMaxHz * util / STEP_UTIL;
        return (u32)(std::min(hz, static_cast<u64>(tableMaxHz)));
    }

    u32 TableIndexForHz(const clockManager::FreqTable& table, u32 targetHz)
    {
        for (u32 i = 0; i < table.count; i++)
            if (table.list[i] >= targetHz)
                return i;
        return table.count - 1;
    }

    u32 ResolveTargetHz(HocClkModule module)
    {
        u32 hz = clockManager::gContext.overrideFreqs[module];
        if (!hz)
            hz = config::GetAutoClockHz(
                    clockManager::gContext.applicationId, module,
                    clockManager::gContext.profile, false);
        if (!hz)
            hz = config::GetAutoClockHz(
                    HOCCLK_GLOBAL_PROFILE_TID, module,
                    clockManager::gContext.profile, false);
        return hz;
    }

    // Merged governor thread: handles CPU, GPU, and VRR in one loop.
    // Previously three separate threads; merged to save two thread stacks
    // (~16 KB each) and eliminate the 100 ms sync sleeps that were needed
    // to sequence state transitions across threads.
    void GovernorThread(void* arg)
    {
        (void)arg;

        u32 cpuDownHoldRemaining = 0;
        u32 cpuLastHz            = 0;
        u32 gpuDownHoldRemaining = 0;
        u32 gpuLastHz            = 0;
        u32 cpuMinHz             = 0;   // refreshed every governor tick from config
        u8  vrrFocusTick         = 0;
        u8  vrrTick              = 0;
        bool cpuWasInBoost       = false; // tracks previous boost state for exit-edge detection

        for (;;) {
            if (!clockManager::gRunning) {
                svcSleepThread(POLL_NS);
                continue;
            }

            // ── Module-disabled fast path ──────────────────────────────────
            // When the user toggles Enable OFF via the overlay, config::SetEnabled(false)
            // is called through IPC and the tick thread's !enabled path calls
            // board::ResetToStock() to restore hardware clocks.  The governor thread
            // only checks gRunning (sysmodule shutdown), not config::Enabled(), so
            // without this check it keeps running: isCpuGovernorEnabled stays true
            // from the last HandleGovernor() call and the CPU keeps being scaled,
            // completely defeating the Enable toggle.
            //
            // Fix: bail out early when the module is disabled.  No board resets are
            // needed here — the tick thread already handled that.  We do clear all
            // governor state so there is no stale momentum (hold counters, last
            // frequency, boost tracking) when the module is re-enabled.
            if (!config::Enabled()) {
                isCpuGovernorEnabled     = false;
                isGpuGovernorEnabled     = false;
                isVRREnabled             = false;
                isCpuGovernorInBoostMode = false;
                cpuWasInBoost            = false;
                cpuDownHoldRemaining     = 0;
                cpuLastHz                = 0;
                gpuDownHoldRemaining     = 0;
                gpuLastHz                = 0;
                svcSleepThread(POLL_NS);
                continue;
            }

            // ── CPU governor ──────────────────────────────────────────────
            //
            // Read APM mode once here — used both by the governor scaling path
            // and the OverwriteBoostMode maintenance block below.
            u32 cpuApmMode = 0;
            bool cpuInBoost = false;
            {
                Result rc = apmExtGetCurrentPerformanceConfiguration(&cpuApmMode);
                if (R_FAILED(rc)) {
                    // APM unavailable (sleep/wake transition): skip this cycle, same as
                    // the tick thread. Clock calls here could fail and abort the sysmodule.
                    svcSleepThread(POLL_NS);
                    continue;
                }
                cpuInBoost = apmExtIsBoostMode(cpuApmMode);
            }

            // Detect the falling edge of boost (first non-boost tick after boost was active).
            // Used to run one trailing-edge OverwriteBoostMode correction and to signal the
            // tick thread so it arms the debounce immediately rather than waiting up to 50 ms.
            bool cpuJustExitedBoost = (!cpuInBoost && cpuWasInBoost);
            cpuWasInBoost = cpuInBoost;

#ifdef ENABLE_LOGGING
            // Logging builds: one line a second with what the CPU governor sees and decides
            static u64 s_traceNextNs = 0;
            static u32 s_traceLoad = 0, s_traceDesired = 0, s_traceNew = 0, s_traceHold = 0;
            static bool s_traceApplied = false, s_traceDebounce = false;
            static u32 s_traceGpuNew = 0;
            const u64 traceNowNs = armTicksToNs(armGetSystemTick());
            if (traceNowNs >= s_traceNextNs) {
                s_traceNextNs = traceNowNs + 1'000'000'000ULL;
                // hw: requested CPU clock. real / soc: measured clock and SoC temp from the
                // tick thread's last refresh
                const u32 reqMhz  = board::GetHz(HocClkModule_CPU) / 1000000;
                const u32 realMhz = clockManager::gContext.realFreqs[HocClkModule_CPU] / 1000000;
                fileUtils::LogLine("[gov] cpu %s%s%s load %u desired %u new %u hw %u real %u soc %uC hold %u%s",
                    isCpuGovernorEnabled ? "on" : "off", cpuInBoost ? " boost" : "",
                    s_traceDebounce ? " debounce" : "", s_traceLoad, s_traceDesired / 1000000,
                    s_traceNew / 1000000, reqMhz, realMhz,
                    clockManager::gContext.temps[HocClkThermalSensor_SOC] / 1000, s_traceHold,
                    s_traceApplied ? "" : " (not applied)");
                // Only when the request was already the same one sample ago: the measured
                // clock comes from the tick thread and can lag a fresh request.
                // Boost included (stuck at 2135 MHz of a 2601 MHz boost was seen). Once per episode.
                static u32 s_traceLastReq = 0;
                static bool s_traceLowDumped = false;
                const bool cpuLow = reqMhz == s_traceLastReq && realMhz && realMhz * 100 < reqMhz * 85;
                if (cpuLow && !s_traceLowDumped)
                    board::LogCpuClockState(reqMhz, realMhz);
                s_traceLowDumped = cpuLow;
                s_traceLastReq = reqMhz;

                // GPU and RAM. new: the GPU governor's last pick this second (0 = none).
                // hw: requested GPU clock. real / rail / mem: from the tick thread's last refresh
                fileUtils::LogLine("[gov] gpu %s load %u new %u hw %u real %u rail %u mV mem %u",
                    isGpuGovernorEnabled ? "on" : "off",
                    clockManager::gContext.partLoad[HocClkPartLoad_GPU], s_traceGpuNew / 1000000,
                    board::GetHz(HocClkModule_GPU) / 1000000,
                    clockManager::gContext.realFreqs[HocClkModule_GPU] / 1000000,
                    clockManager::gContext.voltages[HocClkVoltage_GPU] / 1000,
                    clockManager::gContext.realFreqs[HocClkModule_MEM] / 1000000);
                s_traceGpuNew = 0;
            }
#endif

            // ── Boost-exit debounce arming (early) ──────────────────────────
            // MUST happen before the isCpuGovernorEnabled scaling block below.
            // On the tick where cpuJustExitedBoost first becomes true, the
            // non-boost scaling path reads s_boostExitDeadlineNs to decide
            // whether to suppress scaling.  If arming were deferred until after
            // the scaling block (the old placement), s_boostExitDeadlineNs would
            // still be 0 on this tick → inDebounce=false → governor scales to
            // 612 MHz → debounce arms one tick too late.  Moving arming here
            // ensures the deadline is set before the scaling check reads it.
            //
            // Also covers the Mariko DVFS settle sleep (300 ms): the tick thread
            // releases gContextMutex for the sleep and cannot arm the debounce
            // until it wakes.  The governor runs every 1–5 ms during that window;
            // arming here ensures the scaling path is suppressed immediately.
            if (cpuJustExitedBoost) {
                std::scoped_lock armLock{clockManager::gContextMutex};
                if (clockManager::s_boostExitDeadlineNs == 0) {
                    clockManager::s_boostExitDeadlineNs =
                        armTicksToNs(armGetSystemTick()) + clockManager::kBoostExitHoldNs;
                }
            }

            if (isCpuGovernorEnabled) {
                if (cpuInBoost) {
                    // Signal the tick thread on the FIRST boost entry so it wakes
                    // immediately (< 1 ms) instead of waiting up to 300 ms for its
                    // normal polling interval.  Without this, there is a window after
                    // boost starts where the governor has already stepped back but the
                    // tick thread hasn't yet applied the boost profile clock — causing
                    // a brief period at whatever frequency the governor left behind.
                    // One signal per boost entry is enough; the guard prevents spamming
                    // leventSignal every 5 ms while boost is continuously held.
                    if (!isCpuGovernorInBoostMode)
                        leventSignal(&clockManager::gTickWakeEvent);

                    isCpuGovernorInBoostMode = true;
                    cpuDownHoldRemaining     = 0;
                    cpuLastHz                = 0;
                    // OverwriteBoostMode clock applied by the block below.
                } else {
                    isCpuGovernorInBoostMode = false;

                    auto& cpuTable = clockManager::gFreqTable[HocClkModule_CPU];
                    if (cpuTable.count > 0) {
                        std::scoped_lock lock{clockManager::gContextMutex};

                        // Suppress CPU scaling during the boost-exit debounce window.
                        //
                        // When TotK pulses APM boost on/off rapidly during loading, the
                        // brief non-boost gaps make cpuInBoost=false for a few ms.  The
                        // tick thread's SetClocks skips CPU via skipCpuForDebounce during
                        // this window, but the governor has no such guard — it sees non-boost,
                        // reads near-zero CPU load (loading screens are IO-bound), and drives
                        // the CPU straight to 612 MHz.  Nobody corrects it back until the
                        // next boost re-entry + tick-thread cycle (up to 50 ms later).
                        //
                        // s_boostExitDeadlineNs is armed by the tick thread on boost exit
                        // and also by the governor itself (cpuJustExitedBoost arming block
                        // above, before this scaling section) for coverage during the DVFS
                        // settle sleep.  Both writers hold gContextMutex.
                        u64 nowNs = armTicksToNs(armGetSystemTick());
                        bool inDebounce = (clockManager::s_boostExitDeadlineNs != 0 &&
                                           nowNs < clockManager::s_boostExitDeadlineNs);
#ifdef ENABLE_LOGGING
                        s_traceDebounce = inDebounce;
#endif
                        // Governor switched off while this thread waited for the lock:
                        // don't write a clock after SetClocks has taken the CPU back.
                        if (inDebounce || !isCpuGovernorEnabled) {
                            // Hold off — reset state so there's no stale momentum
                            // when the debounce expires and scaling resumes.
                            cpuDownHoldRemaining = 0;
                            cpuLastHz            = 0;
                        } else {

                        u32 cpuLoad    = board::GetPartLoad(HocClkPartLoad_CPUMax);
                        u32 tableMaxHz = cpuTable.list[cpuTable.count - 1];
                        u32 targetHz   = ResolveTargetHz(HocClkModule_CPU);
                        u32 maxHz      = clockManager::GetMaxAllowedHz(HocClkModule_CPU, clockManager::gContext.profile);

                        // When no explicit CPU clock is set ("do not override"), cap the
                        // SchedutilTargetHz reference to stock APM CPU frequency (1020 MHz).
                        // Without this, the schedutil curve scales against tableMaxHz (the
                        // OC hardware table max, e.g. 2295 MHz on Mariko), driving the
                        // governor above stock even at moderate load — e.g. 45% load
                        // targets 1147 MHz instead of ~567 MHz, providing no battery saving.
                        // 1020 MHz is the correct stock for all non-boost APM modes.
                        // Boost is handled by the tick thread; the governor does not run
                        // during it.  If the user wants above-stock OC, they should set an
                        // explicit CPU clock in the profile — targetHz will then be non-zero
                        // and this fallback will not apply.
                        static constexpr u32 kStockCpuHz = 1020000000u;
                        u32 scaleMax  = targetHz ? targetHz : kStockCpuHz;
                        u32 desiredHz = SchedutilTargetHz(cpuLoad, scaleMax);

                        if (targetHz && desiredHz > targetHz) desiredHz = targetHz;
                        if (maxHz    && desiredHz > maxHz)    desiredHz = maxHz;

                        u32 newHz = cpuTable.list[TableIndexForHz(cpuTable, desiredHz)];
                        bool goingDown = (cpuLastHz != 0) && (newHz < cpuLastHz);

                        if (!goingDown) {
                            cpuDownHoldRemaining = 0;
                        } else if (cpuDownHoldRemaining == 0) {
                            // Asymmetric hold: scale by drop magnitude relative to table max.
                            // A tiny step (1785→1632) gets ~1 tick (5ms) — low risk, respond fast.
                            // A large step (2295→612) gets up to DOWN_HOLD_TICKS (50ms) — high
                            // risk, hold longer to avoid a costly stutter if load spikes back.
                            // Minimum 1 tick so even a tiny drop gets at least one hold cycle.
                            // Overflow-safe: promote to u64 before multiply since DOWN_HOLD_TICKS
                            // * dropHz can exceed u32 for large drops at high frequencies.
                            u32 dropHz = cpuLastHz - newHz;
                            cpuDownHoldRemaining = (u32)std::max((u32)DOWN_HOLD_TICKS / 2,
                                (u32)((u64)DOWN_HOLD_TICKS * dropHz / tableMaxHz));
                        }

                        if (cpuDownHoldRemaining > 0)
                            cpuDownHoldRemaining--;

                        // Read minimum floor every governor tick so it stays in sync with
                        // the tick thread. Previously re-read every 250ms (50 ticks × 5ms),
                        // meaning a user change via the overlay could be ignored for up to
                        // 250ms while the tick thread picked it up in under 1ms via levent.
                        cpuMinHz = config::GetConfigValue(HocClkConfigValue_CpuGovernorMinimumFreq);

                        if (newHz < cpuMinHz)
                            newHz = cpuMinHz;

                        const bool applyHz = (!goingDown || (cpuDownHoldRemaining == 0)) && clockManager::IsAssignableHz(HocClkModule_CPU, newHz);
#ifdef ENABLE_LOGGING
                        s_traceLoad = cpuLoad; s_traceDesired = desiredHz; s_traceNew = newHz;
                        s_traceHold = cpuDownHoldRemaining; s_traceApplied = applyHz;
#endif
                        if (applyHz) {
                            board::SetHz(HocClkModule_CPU, newHz);
                            clockManager::gContext.freqs[HocClkModule_CPU] = newHz;
                            cpuLastHz = newHz;
                        }
                        } // end !inDebounce
                    }
                }
            } else {
                cpuDownHoldRemaining = 0;
                cpuLastHz            = 0;
            }

            // ── Boost exit edge ───────────────────────────────────────────
            // BUG FIX: CPU boost not working with Boost GPU Override (ow_boost) ON.
            // This used to be an "OverwriteBoostMode CPU maintenance" block that,
            // with ow_boost ON, re-applied the profile CPU clock every 1-5 ms during
            // boost - overwriting the APM / KIP CPU boost clock, so CPU boost never
            // took effect. ow_boost is the *GPU* boost override; the CPU is now left
            // alone during boost (see clockManager::SetClocks skipCpuDueToBoost).
            // Kept: wake the tick thread on the boost-exit edge so it arms the
            // debounce and applies the non-boost profile without waiting a full tick.
            if (cpuJustExitedBoost) {
                leventSignal(&clockManager::gTickWakeEvent);
            }

            // ── GPU governor ──────────────────────────────────────────────
            if (isGpuGovernorEnabled) {
                auto& gpuTable = clockManager::gFreqTable[HocClkModule_GPU];
                if (gpuTable.count > 0) {
                    std::scoped_lock lock{clockManager::gContextMutex};

                    // ow_boost OFF during boost/debounce: suppress GPU governing.
                    u64 gpuNowNs = armTicksToNs(armGetSystemTick());
                    bool gpuInDebounce = (clockManager::s_boostExitDeadlineNs != 0 &&
                                          gpuNowNs < clockManager::s_boostExitDeadlineNs);
                    bool gpuBoostProtected =
                        !(bool)config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode) &&
                        (cpuInBoost || gpuInDebounce);
                    // Governor switched off while this thread waited for the lock
                    if (gpuBoostProtected || !isGpuGovernorEnabled) {
                        gpuDownHoldRemaining = 0;
                        gpuLastHz            = 0;
                    } else {

                    u32 gpuLoad    = board::GetPartLoad(HocClkPartLoad_GPU);
                    u32 tableMaxHz = gpuTable.list[gpuTable.count - 1];
                    u32 targetHz   = ResolveTargetHz(HocClkModule_GPU);
                    u32 maxHz      = clockManager::GetMaxAllowedHz(HocClkModule_GPU, clockManager::gContext.profile);

                    // "Do Not Override" everywhere: cap to APM stock GPU clock for
                    // the current performance configuration (docked, handheld, charging,
                    // etc.).  cpuApmMode is read live each governor tick, so this
                    // automatically adjusts when the console is docked or undocked.
                    // The 384 MHz initialiser is only a safety fallback for the
                    // unlikely case where cpuApmMode isn't in the table; the loop
                    // below overwrites it with the correct value in all normal cases.
                    u32 stockGpuHz = 384000000u; // fallback only — overwritten by loop
                    for (size_t i = 0; hocclk_g_apm_configurations[i].id; ++i) {
                        if (hocclk_g_apm_configurations[i].id == cpuApmMode) {
                            stockGpuHz = hocclk_g_apm_configurations[i].gpu_hz;
                            break;
                        }
                    }
                    u32 scaleMax  = targetHz ? targetHz : stockGpuHz;
                    u32 desiredHz = SchedutilTargetHz(gpuLoad, scaleMax);

                    if (targetHz && desiredHz > targetHz) desiredHz = targetHz;
                    if (maxHz    && desiredHz > maxHz)    desiredHz = maxHz;

                    u32 newHz = gpuTable.list[TableIndexForHz(gpuTable, desiredHz)];
                    bool goingDown = (gpuLastHz != 0) && (newHz < gpuLastHz);

                    if (!goingDown) {
                        gpuDownHoldRemaining = 0;
                    } else if (gpuDownHoldRemaining == 0) {
                        // Same asymmetric hold logic as CPU: proportional to drop magnitude.
                        // Small GPU step → short hold, large GPU step → longer hold.
                        u32 dropHz = gpuLastHz - newHz;
                        gpuDownHoldRemaining = (u32)std::max((u32)DOWN_HOLD_TICKS / 2,
                            (u32)((u64)DOWN_HOLD_TICKS * dropHz / tableMaxHz));
                    }

                    if (gpuDownHoldRemaining > 0)
                        gpuDownHoldRemaining--;

                    // GPU governor minimum floor. Read every tick so an overlay change
                    // applies within one governor cycle (mirrors the CPU floor above).
                    // Clamp newHz UP to the floor, but never above the profile ceiling
                    // (maxHz): GPU has no IsAssignableHz ceiling, so an over-high floor
                    // would otherwise push GPU past its cap. maxHz == 0 or ~0u means
                    // "uncapped" (Uncapped Clocks on / no profile cap). Snap through the
                    // frequency table so newHz always lands on a real, assignable step.
                    u32 gpuMinHz = config::GetConfigValue(HocClkConfigValue_GpuGovernorMinimumFreq);
                    if (gpuMinHz && newHz < gpuMinHz) {
                        u32 flooredHz = gpuMinHz;
                        if (maxHz && maxHz != ~0u && flooredHz > maxHz)
                            flooredHz = maxHz;
                        newHz = gpuTable.list[TableIndexForHz(gpuTable, flooredHz)];
                    }

#ifdef ENABLE_LOGGING
                    s_traceGpuNew = newHz;
#endif
                    if ((!goingDown || (gpuDownHoldRemaining == 0)) && clockManager::IsAssignableHz(HocClkModule_GPU, newHz)) {
                        board::SetHz(HocClkModule_GPU, newHz);
                        clockManager::gContext.freqs[HocClkModule_GPU] = newHz;
                        gpuLastHz = newHz;
                    }
                    } // end !gpuBoostProtected
                }
            } else {
                gpuDownHoldRemaining = 0;
                gpuLastHz            = 0;
            }

            // ── VRR governor ──────────────────────────────────────────────
            if (isVRREnabled && clockManager::gContext.profile != HocClkProfile_Docked
                             && clockManager::gContext.isSaltyNXInstalled) {
                bool skipVrr = false;

                if (++vrrFocusTick > 100) {
                    vrrFocusTick = 0;
                    bool isApplicationOutOfFocus = false;
                    Result rc = processManagement::isApplicationOutOfFocus(&isApplicationOutOfFocus);
                    if (R_FAILED(rc) || isApplicationOutOfFocus) {
                        board::ResetToStockDisplay();
                        skipVrr = true;
                    }
                }

                if (!skipVrr) {
                    u8 fps = integrations::GetSaltyNXFPS();
                    bool vrrSettle = false;

                    if (fps != 254) {
                        std::scoped_lock lock{clockManager::gContextMutex};

                        u32 targetHz = clockManager::gContext.overrideFreqs[HocClkModule_Display];
                        if (!targetHz) {
                            targetHz = config::GetAutoClockHz(clockManager::gContext.applicationId, HocClkModule_Display, clockManager::gContext.profile, false);
                            if (!targetHz)
                                targetHz = config::GetAutoClockHz(HOCCLK_GLOBAL_PROFILE_TID, HocClkModule_Display, clockManager::gContext.profile, false);
                        }

                        u8 maxDisplay = targetHz ? (u8)targetHz : 60;
                        u8 minDisplay = board::GetConsoleType() == HocClkConsoleType_Aula ? 45 : 40;

                        // Governor switched off while this thread waited for the lock
                        if (isVRREnabled && maxDisplay != minDisplay) {
                            if (fps >= minDisplay && fps <= maxDisplay) {
                                board::SetHz(HocClkModule_Display, fps);
                                clockManager::gContext.freqs[HocClkModule_Display] = fps;
                                clockManager::gContext.realFreqs[HocClkModule_Display] = fps;
                            } else {
                                for (u32 i = 0; i < 10; i++) {
                                    u32 compareHz = fps * i;
                                    if (compareHz >= minDisplay && compareHz <= maxDisplay) {
                                        board::SetHz(HocClkModule_Display, compareHz);
                                        clockManager::gContext.freqs[HocClkModule_Display] = compareHz;
                                        clockManager::gContext.realFreqs[HocClkModule_Display] = compareHz;
                                        break;
                                    }
                                }
                            }

                            if (++vrrTick > 50) {
                                vrrTick = 0;
                                board::SetHz(HocClkModule_Display, maxDisplay);
                                vrrSettle = true;
                            }
                        }
                    }

                    // Settle wait after the lock is released, so the tick thread
                    // (and overlay changes) aren't blocked for 50 ms
                    if (vrrSettle)
                        svcSleepThread(50'000'000);
                }
            }

            // Dynamic poll rate: use 1 ms when OverwriteBoostMode is active and the
            // CPU is in boost (or just exited boost for the trailing correction tick).
            // APM can re-assert its own boost clock (1785 MHz) between governor polls;
            // at 5 ms this produces a visible blip on any monitoring tool.  At 1 ms
            // the window shrinks to at most 1 ms — imperceptible in practice.
            //
            // Why not a levent here instead?  The governor detects boost FASTER than
            // the tick thread (5 ms vs 50 ms polling), so there is nothing upstream
            // that could signal the governor earlier than it would detect on its own.
            // The existing gTickWakeEvent signals (governor→tick on boost entry/exit)
            // are already the correct direction.  A dynamic sleep is the only lever
            // that reduces the first-correction latency here.
            //
            // The 1 ms rate is only active when OverwriteBoostMode needs it; all
            // other governor work (CPU scaling, GPU governor, VRR) stays at 5 ms.
            // Now only needed for a governor-owned GPU under Boost GPU Override, so the
            // governor reclaims the GPU (and its minimum-frequency floor) quickly after
            // APM re-asserts its 76.8 MHz boost GPU clock.
            bool needsFastPoll = (cpuInBoost || cpuJustExitedBoost) && isGpuGovernorEnabled &&
                                 (bool)config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode);
            svcSleepThread(needsFastPoll ? 1'000'000ULL : POLL_NS);
        }
    }

    void startThreads() {
        threadCreate(
            &governorTHREAD,
            GovernorThread,
            nullptr,
            NULL,
            0x2000,
            0x3F,
            -2
        );
        threadStart(&governorTHREAD);
    }

    void exitThreads() {
        threadClose(&governorTHREAD);
    }
}
