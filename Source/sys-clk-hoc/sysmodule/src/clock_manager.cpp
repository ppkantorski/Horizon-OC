/*
 * Copyright (c) Souldbminer, Lightos_ and Horizon OC Contributors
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

/* --------------------------------------------------------------------------
 * "THE BEER-WARE LICENSE" (Revision 42):
 * <p-sam@d3vs.net>, <natinusala@gmail.com>, <m4x@m4xw.net>
 * wrote this file. As long as you retain this notice you can do whatever you
 * want with this stuff. If you meet any of us some day, and you think this
 * stuff is worth it, you can buy us a beer in return.  - The sys-clk authors
 * --------------------------------------------------------------------------
 */

#include "clock_manager.hpp"
#include <atomic>
#include <cstring>
#include "file_utils.hpp"
#include "board/board.hpp"
#include "process_management.hpp"
#include "errors.hpp"
#include "ipc_service.hpp"
#include <i2c.h>
#include "board/display_refresh_rate.hpp"
#include <cstdio>
#include <crc32.h>
#include "config.hpp"
#include "integrations.hpp"
#include <nxExt/cpp/lockable_mutex.h>
#include "governor.hpp"
#include "kip.hpp"

#define HOSPPC_HAS_BOOST (hosversionAtLeast(7,0,0))

namespace clockManager {


    bool gRunning = false;
    bool gPrevEnabled = true; // matches main()'s initial config::SetEnabled(true)
    bool gPrevIsBoost = false;

    // Zero-initialized → starts unsignaled, no autoclear.  Signaled by the
    // IPC thread (SetEnabled/SetOverride/SetProfiles/SetConfigValues/
    // SetProfileGovernors) and by SetRunning(false) for clean shutdown.
    // Waited on with a timeout in WaitForNextTick() so the tick wakes either
    // when triggered by IPC or when the normal polling interval expires.
    LEvent gTickWakeEvent = {};
    s32  s_lastDvfsOffset = INT32_MIN; // sentinel: "never applied"

    // RAM on stock: DVFSReset (GPU table restored, GPU clock re-applied) already ran for it, in
    // this DVFS mode. HandleFreqReset(MEM) runs on every SetClocks without a RAM override, but
    // the reset is needed once per return to stock (repeated, it re-wrote PCV's table on every
    // settings change). Cleared by a RAM override, an app / profile change and on / off.
    // (Upstream's didHijackPcv looked like the same guard, but was dead code: passed by value.)
    bool s_memResetDone = false;
    u32  s_memResetMode = 0;

    // Boost-exit debounce.  Set to a future deadline when boost ends; while active,
    // SetClocks() skips the CPU module so the boost-clock holds during TotK-style
    // rapid APM pulse gaps.  Cleared to 0 the tick it expires, which also forces
    // one final SetClocks() call so the non-boost profile is applied cleanly.
    u64  s_boostExitDeadlineNs = 0;
    // Last stock EMC clock derived from the live APM performance configuration.
    // A change here (independent of the coarse dock state) re-applies MEM so a
    // dock/undock that completes during sleep can't leave EMC stuck at the
    // previous mode's clock when MEM is on "do not override".
    u32  s_lastApmStockMemHz = 0;
    LockableMutex gContextMutex;                                             // guards gContext (tick + governor threads)
    LockableMutex gSnapshotMutex;                                            // guards gContextSnapshot (tick + IPC thread only)
    HocClkContext gContext = {};
    HocClkContext gContextSnapshot = {};  // IPC-visible snapshot; updated at end of each Tick()
    FreqTable gFreqTable[HocClkModule_EnumMax];
#ifdef ENABLE_LOGGING
    std::uint64_t gLastTempLogNs = 0;
    std::uint64_t gLastFreqLogNs = 0;
    std::uint64_t gLastPowerLogNs = 0;
#endif
    std::uint64_t gLastCsvWriteNs = 0;

    bool IsAssignableHz(HocClkModule module, std::uint32_t hz)
    {
        switch (module) {
        case HocClkModule_CPU:
            return hz >= 500000000;
        case HocClkModule_MEM:
            return hz >= 665600000;
        default:
            return true;
        }
    }

    std::uint32_t GetMaxAllowedHz(HocClkModule module, HocClkProfile profile)
    {
        if (config::GetConfigValue(HocClkConfigValue_UncappedClocks)) {
            return ~0; // Integer limit, uncapped clocks ON
        } else {
            if (module == HocClkModule_GPU) {
                if (profile < HocClkProfile_HandheldCharging) {
                    switch (board::GetSocType()) {
                    case HocClkSocType_Erista:
                        return 460800000;
                    case HocClkSocType_Mariko:
                        if (board::GetConsoleType() == HocClkConsoleType_Hoag) {
                            switch (config::GetConfigValue(KipConfigValue_marikoGpuUV)) {
                            case 0:
                            case 1:
                            case 2:
                                return 614400000;
                            case 3:
                            case 4:
                                return 768000000;
                            default:
                                return 614400000;
                            }
                        } else {
                            switch (config::GetConfigValue(KipConfigValue_marikoGpuUV)) {
                            case 0:
                                return 614400000;
                            case 1:
                                return 691200000;
                            case 2:
                                return 768000000;
                            case 3:
                                return 844800000;
                            case 4:
                                return 921600000;
                            default:
                                return 614400000;
                            }
                        }
                    default:
                        return 460800000;
                    }
                } else if (profile <= HocClkProfile_HandheldChargingUSB) {
                    switch (board::GetSocType()) {
                    case HocClkSocType_Erista:
                        return 768000000;
                    case HocClkSocType_Mariko:
                        switch (config::GetConfigValue(KipConfigValue_marikoGpuUV)) {
                        case 0:
                            return 844800000;
                        case 1:
                            return 921600000;
                        case 2:
                            return 998400000;
                        case 3:
                            return 1075200000;
                        case 4:
                            return 1152000000;
                        default:
                            return 844800000;
                        }
                    default:
                        return 768000000;
                    }
                }
            } else if (module == HocClkModule_CPU) {
                if (profile < HocClkProfile_HandheldCharging && board::GetSocType() == HocClkSocType_Erista) {
                    return 1581000000;
                } else {
                    return ~0;
                }
            }
        }
        return 0;
    }

    std::uint32_t GetNearestHz(HocClkModule module, std::uint32_t inHz, std::uint32_t maxHz)
    {
        std::uint32_t *freqs = &gFreqTable[module].list[0];
        size_t count = gFreqTable[module].count - 1;

        size_t i = 0;
        while (i < count) {
            if (maxHz > 0 && freqs[i] >= maxHz) {
                break;
            }
            if (inHz <= ((std::uint64_t)freqs[i] + freqs[i + 1]) / 2) {
                break;
            }
            i++;
        }

        return freqs[i];
    }

    void ResetToStockClocks()
    {
        board::ResetToStockCpu();
        if (config::GetConfigValue(HocClkConfigValue_LiveCpuUv)) {
            if (board::GetSocType() == HocClkSocType_Erista)
                board::SetDfllTunings(config::GetConfigValue(KipConfigValue_eristaCpuUV), 0, 1581000000);
            else
                board::SetDfllTunings(config::GetConfigValue(KipConfigValue_marikoCpuUVLow), config::GetConfigValue(KipConfigValue_marikoCpuUVHigh), board::CalculateTbreak(config::GetConfigValue(KipConfigValue_tableConf)));
        }

        board::ResetToStockGpu();
    }

    bool ConfigIntervalTimeout(HocClkConfigValue intervalMsConfigValue, std::uint64_t ns, std::uint64_t *lastLogNs)
    {
        std::uint64_t logInterval = config::GetConfigValue(intervalMsConfigValue) * 1000000ULL;
        bool shouldLog = logInterval && ((ns - *lastLogNs) > logInterval);

        if (shouldLog) {
            *lastLogNs = ns;
        }

        return shouldLog;
    }

    void RefreshFreqTableRow(HocClkModule module)
    {
        std::scoped_lock lock{gContextMutex};

        std::uint32_t freqs[HOCCLK_FREQ_LIST_MAX];
        std::uint32_t count;

        fileUtils::LogLine("[mgr] %s freq list refresh", board::GetModuleName(module, true));
        board::GetFreqList(module, &freqs[0], HOCCLK_FREQ_LIST_MAX, &count);

        std::uint32_t *hz = &gFreqTable[module].list[0];
        gFreqTable[module].count = 0;
        for (std::uint32_t i = 0; i < count; i++) {
            if (!IsAssignableHz(module, freqs[i])) {
                continue;
            }

            *hz = freqs[i];
            fileUtils::LogLine("[mgr] %02u - %u - %u.%u MHz", gFreqTable[module].count, *hz, *hz / 1000000, *hz / 100000 - *hz / 1000000 * 10);

            gFreqTable[module].count++;
            hz++;
        }

        fileUtils::LogLine("[mgr] count = %u", gFreqTable[module].count);
    }

    void HandleSafetyFeatures()
    {
        if (config::GetConfigValue(HocClkConfigValue_HandheldTDP) && (gContext.profile != HocClkProfile_Docked)) {
            if (board::GetConsoleType() == HocClkConsoleType_Hoag) {
                if (board::GetPowerMw(HocClkPowerSensor_Avg) < -(int)config::GetConfigValue(HocClkConfigValue_LiteTDPLimit)) {
                    ResetToStockClocks();
                    return;
                }
            } else {
                if (board::GetPowerMw(HocClkPowerSensor_Avg) < -(int)config::GetConfigValue(HocClkConfigValue_HandheldTDPLimit)) {
                    ResetToStockClocks();
                    return;
                }
            }
        }

        if (((tmp451TempSoc() / 1000) > (int)config::GetConfigValue(HocClkConfigValue_ThermalThrottleThreshold)) && config::GetConfigValue(HocClkConfigValue_ThermalThrottle)) {
            ResetToStockClocks();
            return;
        }
    }

    // The CPU stuck far from the clock PCV set: its DFLL left at another voltage, so it runs
    // faster or slower than asked (seen: 1020 MHz set, ~1.2-1.83 GHz measured after a game
    // exit; a 2601 MHz boost stuck at 2135 MHz), until the next DVFS reset. After 3 s of it,
    // the clock is asked for again, as that reset does, which puts the DFLL back.
    // Above the set clock outside boost: nobody asks for that, so it counts as it is. Below it,
    // or during boost: only when the DFLL's own oscillator is off its target too
    // (board::CpuDfllOffTarget), so throttling (the clock slowed down elsewhere) is left alone.
    // A changing clock, and the boost start / exit windows, start the count again.
    // Above the set clock with the DFLL pinned at its LUT min, the regulator missed the DFLL's
    // last write and asking for the clock again can't fix it: board::RequestCpuClockAgain
    // makes the DFLL write the regulator again instead.
    void CheckCpuStuck(bool isBoost, bool settling)
    {
        static u64 s_sinceNs = 0;
        static u32 s_reqHz = 0;
        const u32 reqHz  = gContext.freqs[HocClkModule_CPU];
        const u32 realHz = gContext.realFreqs[HocClkModule_CPU];
        const bool high = static_cast<u64>(realHz) * 100 > static_cast<u64>(reqHz) * 115;
        const bool low  = static_cast<u64>(realHz) * 100 < static_cast<u64>(reqHz) * 85;
        // A lost regulator write at the LUT min can be a single LUT step (e.g. 775 instead of
        // 760 mV): only ~4% fast (seen: 1785 MHz set, ~1860 measured, for minutes). With the
        // DFLL pinned at its min, 3% above counts too. RequestCpuClockAgain reads the regulator
        // before doing anything, so a clock that is a little high for another reason costs one
        // read every 3 s and nothing else.
        const bool slightlyHigh = !high && !isBoost &&
            static_cast<u64>(realHz) * 100 > static_cast<u64>(reqHz) * 103 && board::CpuDfllAtLutMin();
        bool stuck = false;
        if (!settling && reqHz && realHz && reqHz == s_reqHz && (high || low || slightlyHigh)) {
            if ((high || slightlyHigh) && !isBoost)
                stuck = true;
            else
                stuck = board::CpuDfllOffTarget(realHz) == (high ? 1 : -1);
        }
        if (!stuck) {
            s_sinceNs = 0;
            s_reqHz = reqHz;
            return;
        }
        const u64 nowNs = armTicksToNs(armGetSystemTick());
        if (!s_sinceNs) {
            s_sinceNs = nowNs;
            return;
        }
        if (nowNs - s_sinceNs < 3'000'000'000ULL)
            return;
        s_sinceNs = 0;
#ifdef ENABLE_LOGGING
        board::LogCpuClockState(reqHz / 1000000, realHz / 1000000);   // the DFLL as it was
#endif
        fileUtils::LogLine("[mgr] CPU at %u MHz, %u MHz set%s: set again", realHz / 1000000, reqHz / 1000000,
                           isBoost ? " (boost)" : "");
        board::RequestCpuClockAgain();
    }

    void HandleMiscFeatures()
    {
        // CPU RAM-OC floor still in the LUT (PCV sets the DFLL up again on wake). Every tick:
        // a few MMIO reads, and RAM can be overclocked again right after wake.
        board::CheckCpuMinVolt();

        static u32 tick = 0;
        if(++tick > 10) {
            tick = 0;
            if (config::GetConfigValue(HocClkConfigValue_BatteryChargeCurrent)) {
                I2c_Bq24193_SetFastChargeCurrentLimit(config::GetConfigValue(HocClkConfigValue_BatteryChargeCurrent));
            }
            // Display rail (MAX77620 LDO0): only set when it isn't at the configured voltage
            // (in the register's 25 mV steps). Read back on every check, so a rail reset
            // elsewhere (display re-init, wake) is still corrected; a failed read sets it as
            // before. Set through PCV (board::SetDisplayVoltage), not a raw I2C write.
            {
                const u32 displayMv = config::GetConfigValue(HocClkConfigValue_DisplayVoltage);
                const u32 wantMv = I2c_BuckConverter_MultiplierToMvOut(&I2c_Display,
                    I2c_BuckConverter_MvOutToMultiplier(&I2c_Display, displayMv));
                if (I2c_BuckConverter_GetMvOut(&I2c_Display) != wantMv)
                    board::SetDisplayVoltage(displayMv);
            }

            if(config::GetConfigValue(HocClkConfigValue_LiveCpuUv)) {
                board::HandleCpuUv();
            }
        }
    }

    // SoCs that support RAM-OC GPU-voltage DVFS via the PCV GPU voltage-table
    // hijack. Both Mariko and Erista locate the table at the same regulator
    // signature + offset (CacheGpuVoltTable), and SyncGpuVoltTable /
    // PcvHijackGpuVolts operate only on the cached table - they no-op safely if
    // the table was not found (voltTableAddress == 0). The per-SoC voltage
    // values come from board::GetMinimumGpuVmin, which has its own Mariko/Erista
    // branches.
    static inline bool GpuVoltDvfsSoc()
    {
        HocClkSocType soc = board::GetSocType();
        return soc == HocClkSocType_Mariko || soc == HocClkSocType_Erista;
    }

    // PCV only re-evaluates its voltage table on a GPU clock-rate change, so the
    // current frequency is set again (same-freq -> same-freq still re-reads the table):
    // PCV then moves the rail through its own regulator driver, with its ramp-timed
    // settle. board::GetHz (live hardware read) so it also works with no GPU override
    // (gContext.freqs[GPU] is 0 then); GetNearestHz snaps to a valid table entry.
    static void ReapplyGpuClock()
    {
        u32 gpuHz = board::GetHz(HocClkModule_GPU);
        if (gpuHz) {
            u32 maxHz = GetMaxAllowedHz(HocClkModule_GPU, gContext.profile);
            board::SetHz(HocClkModule_GPU, GetNearestHz(HocClkModule_GPU, gpuHz, maxHz));
        }
    }

    // The GPU table entry next to hz: one step below (the lowest entry: one step above), so
    // always a clock the table and the profile cap already allow. 0 when there is none.
    static u32 GpuNeighbourHz(u32 hz)
    {
        const auto& t = gFreqTable[HocClkModule_GPU];
        if (!hz || t.count < 2)
            return 0;
        u32 i = 0;
        while (i + 1 < t.count && t.list[i] < hz)
            i++;
        return i > 0 ? t.list[i - 1] : t.list[1];
    }

    // Makes PCV re-read the GPU voltage table at hz: a real rate change (to the neighbouring
    // table step) and back, since PCV can leave a same-rate request alone. Never through ~0u:
    // clkrst caps it to the highest GPU clock in its frequency table, so the GPU briefly runs
    // above the profile cap and any tested clock, which can be unstable (more so with RAM OC).
    static void BounceGpu(u32 hz)
    {
        if (!hz)
            return;
        const u32 other = GpuNeighbourHz(hz);
        if (other && other != hz)
            board::SetHz(HocClkModule_GPU, other);
        board::SetHz(HocClkModule_GPU, hz);
    }

    // The GPU rail is at the DVFS floor: within 10 mV (the regulators step 5 / 6.25 mV and PCV
    // rounds to a step). Read only (Mariko: the buck converter's register, Erista: PCV's
    // regulator service), never written. True when it can't be read (0), as 2.6.0 went on then.
    static bool GpuRailAtFloor(u32 vminMv)
    {
        const u32 uv = board::GetVoltage(HocClkVoltage_GPU);
        return !uv || uv + 10000 >= vminMv * 1000;
    }

    // CPU RAM-OC DVFS (Mariko): floors the CPU voltage for the RAM clock memHz (0 at or below
    // 1600 MHz: PCV's LUT restored). With the GPU hijack DVFS mode (same switch) and a KIP.
    static void SyncCpuVmin(u32 memHz)
    {
        if (board::GetSocType() != HocClkSocType_Mariko)
            return;
        u32 vmin = 0;
        if (kip::kipAvailable && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack)
            vmin = board::GetMinimumCpuVmin(memHz / 1000000);
        board::ApplyCpuMinVolt(vmin, false);
    }

    // Raises the CPU floor and the GPU rail for memTargetHz before the RAM clock goes up. False
    // when the GPU rail didn't get there: then the RAM clock stays where it is this tick (tried
    // again next tick).
    bool DVFSBeforeSet(u32 memTargetHz)
    {
        SyncCpuVmin(memTargetHz);

        s32 dvfsOffset = config::GetConfigValue(HocClkConfigValue_DVFSOffset);
        // SyncGpuVoltTable applies max(original[i], rawFloor + offset) for every
        // table entry.  The offset shifts the floor (negative = lower floor, less
        // forced raise); natural voltages above the adjusted floor are never changed.
        // vmin (adjusted floor) is reported in gContext.voltages[GPU].
        u32 rawFloor = board::GetMinimumGpuVmin(memTargetHz / 1000000, board::GetGpuSpeedoBracket());
        s32 adjusted = (s32)rawFloor + dvfsOffset;
        u32 vmin = (u32)std::max(0, std::min(1000, adjusted));

        fileUtils::LogLine("[dvfs] DVFSBeforeSet: memHz=%u, rawFloor=%u, offset=%d, vmin=%u",
            memTargetHz, rawFloor, dvfsOffset, vmin);

        board::SyncGpuVoltTable(dvfsOffset, rawFloor);

        // Raise the GPU rail BEFORE the RAM clock goes up (both SoCs, as hoc-clk does).
        // Through PCV, not a direct I2C write: PCV owns the regulator, and a write behind
        // its back leaves its cached voltage code (the base of its next settle time)
        // wrong and can race its own I2C transactions.
        ReapplyGpuClock();

        // PCV can leave a same-frequency request alone. Then force a real change and back
        // (as DVFSVoltUpdate does): it applies the floored table on the way. Still short of
        // the floor (e.g. no voltage table found): the RAM clock doesn't go up on a rail that
        // isn't ready for it, and the forced change waits 2 s before the next try (each one
        // moves the GPU clock); the plain request above is still made every tick.
        if (vmin && !GpuRailAtFloor(vmin)) {
            static u64 s_forceAfterNs = 0;
            const u64 nowNs = armTicksToNs(armGetSystemTick());
            if (nowNs < s_forceAfterNs)
                return false;

            BounceGpu(board::GetHz(HocClkModule_GPU));
            if (!GpuRailAtFloor(vmin)) {
                s_forceAfterNs = nowNs + 2'000'000'000ULL;
                fileUtils::LogLine("[dvfs] DVFSBeforeSet: GPU rail %u uV, floor %u mV -> RAM clock not raised, retried in 2 s",
                    board::GetVoltage(HocClkVoltage_GPU), vmin);
                return false;
            }
        }

        gContext.voltages[HocClkVoltage_GPU] = vmin * 1000;
        return true;
    }

    void DVFSAfterSet(u32 memTargetHz)
    {
        s32 dvfsOffset = config::GetConfigValue(HocClkConfigValue_DVFSOffset);
        u32 rawFloor = board::GetMinimumGpuVmin(memTargetHz / 1000000, board::GetGpuSpeedoBracket());
#ifdef ENABLE_LOGGING
        s32 adjusted = (s32)rawFloor + dvfsOffset;
        u32 vmin = (u32)std::max(0, std::min(1000, adjusted));

        fileUtils::LogLine("[dvfs] DVFSAfterSet: memHz=%u, rawFloor=%u, offset=%d, vmin=%u",
            memTargetHz, rawFloor, dvfsOffset, vmin);
#endif

        // SyncGpuVoltTable applies max(original[i], rawFloor + offset) for every
        // entry — offset shifts the floor, natural voltages above it are untouched.
        // PcvHijackGpuVolts(0) in DVFSReset/hasChanged still handles table restore.
        board::SyncGpuVoltTable(dvfsOffset, rawFloor);

        // Lower the GPU rail AFTER the RAM clock went down, and the CPU floor.
        ReapplyGpuClock();
        SyncCpuVmin(memTargetHz);

        fileUtils::LogLine("[dvfs] DVFSAfterSet: done");
    }

    // Called after a GPU clock change to keep the voltage table in sync.
    // Uses the CURRENT MEM frequency to compute the floor — NOT the GPU frequency.
    void DVFSVoltUpdate()
    {
        s32 dvfsOffset = config::GetConfigValue(HocClkConfigValue_DVFSOffset);
        u32 memHz = gContext.freqs[HocClkModule_MEM];
        u32 rawFloor = board::GetMinimumGpuVmin(memHz / 1000000, board::GetGpuSpeedoBracket());
#ifdef ENABLE_LOGGING
        s32 adjusted = (s32)rawFloor + dvfsOffset;
        u32 vmin = (u32)std::max(0, std::min(1000, adjusted));

        fileUtils::LogLine("[dvfs] DVFSVoltUpdate: memHz=%u, rawFloor=%u, offset=%d, vmin=%u",
            memHz, rawFloor, dvfsOffset, vmin);
#endif

        board::SyncGpuVoltTable(dvfsOffset, rawFloor);

        // The SetHz(GPU) that triggered this function already ran with the old table.
        // Bounce to force PCV to traverse the freshly-written table now.
        BounceGpu(board::GetHz(HocClkModule_GPU));
    }

    // GPU clock the GPU governor currently wants, with its minimum-frequency
    // floor applied (snapped to a real table step, never above the profile cap).
    static u32 GovernorOwnedGpuHz()
    {
        u32 hz = gContext.freqs[HocClkModule_GPU];
        if (!hz)
            hz = board::GetHz(HocClkModule_GPU);

        auto& gpuTable = gFreqTable[HocClkModule_GPU];
        u32 gpuMinHz = config::GetConfigValue(HocClkConfigValue_GpuGovernorMinimumFreq);
        if (gpuTable.count > 0 && gpuMinHz && hz < gpuMinHz) {
            u32 maxHz = GetMaxAllowedHz(HocClkModule_GPU, gContext.profile);
            u32 flooredHz = gpuMinHz;
            if (maxHz && maxHz != ~0u && flooredHz > maxHz)
                flooredHz = maxHz;
            hz = gpuTable.list[gpuTable.count - 1];
            for (u32 i = 0; i < gpuTable.count; i++) {
                if (gpuTable.list[i] >= flooredHz) { hz = gpuTable.list[i]; break; }
            }
        }
        return hz;
    }

    void DVFSReset()
    {
        board::ApplyCpuMinVolt(0, false);   // CPU LUT restored (no-op when not floored)
        if (GpuVoltDvfsSoc() && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
            fileUtils::LogLine("[dvfs] DVFSReset: un-hijacking");
            board::PcvHijackGpuVolts(0);

            // BUG FIX: GPU governor minimum frequency ignored with Boost GPU Override.
            // DVFSReset used to force the GPU to the profile target or to the APM
            // stock clock (76.8 MHz during boost). With ow_boost ON, SetClocks runs on
            // every tick during boost, so this path yanked a governor-owned GPU below
            // its configured minimum over and over. When the GPU governor owns the GPU,
            // only re-apply its current (floored) clock so PCV re-reads the restored
            // voltage table, and leave frequency selection to the governor.
            if (governor::isGpuGovernorEnabled) {
                u32 govHz = GovernorOwnedGpuHz();
                fileUtils::LogLine("[dvfs] DVFSReset: GPU governor active, re-applying %u", govHz);
                if (govHz) {
                    board::SetHz(HocClkModule_GPU, govHz);
                    gContext.freqs[HocClkModule_GPU] = govHz;
                }
                s_lastDvfsOffset = INT32_MIN; // force re-apply when DVFS re-enables
                fileUtils::LogLine("[dvfs] DVFSReset: done");
                return;
            }

            u32 targetHz = gContext.overrideFreqs[HocClkModule_GPU];
            if (!targetHz) {
                targetHz = config::GetAutoClockHz(gContext.applicationId, HocClkModule_GPU, gContext.profile, false);
                if (!targetHz) {
                    targetHz = config::GetAutoClockHz(HOCCLK_GLOBAL_PROFILE_TID, HocClkModule_GPU, gContext.profile, false);
                }
            }
            u32 maxHz = GetMaxAllowedHz(HocClkModule_GPU, gContext.profile);
            u32 nearestHz = GetNearestHz(HocClkModule_GPU, targetHz, maxHz);

            fileUtils::LogLine("[dvfs] DVFSReset: targetHz=%u nearestHz=%u", targetHz, nearestHz);
            if (targetHz) {
                BounceGpu(nearestHz);
            } else {
                // A real rate change first (PCV re-reads the restored table), then stock
                const u32 other = GpuNeighbourHz(board::GetHz(HocClkModule_GPU));
                if (other)
                    board::SetHz(HocClkModule_GPU, other);
                board::ResetToStockGpu();
            }
            s_lastDvfsOffset = INT32_MIN; // force re-apply when DVFS re-enables
            fileUtils::LogLine("[dvfs] DVFSReset: done");
        }
    }

    void HandleFreqReset(HocClkModule module, bool isBoost)
    {
        switch (module) {
        case HocClkModule_CPU:
            if (!(isBoost || (config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode) && isBoost)))
                board::ResetToStockCpu();
            if (config::GetConfigValue(HocClkConfigValue_LiveCpuUv)) {
                if (board::GetSocType() == HocClkSocType_Erista)
                    board::SetDfllTunings(config::GetConfigValue(KipConfigValue_eristaCpuUV), 0, 1581000000);
                else
                    board::SetDfllTunings(config::GetConfigValue(KipConfigValue_marikoCpuUVLow), config::GetConfigValue(KipConfigValue_marikoCpuUVHigh), board::CalculateTbreak(config::GetConfigValue(KipConfigValue_tableConf)));
            }
            break;
        case HocClkModule_GPU:
            board::ResetToStockGpu();
            break;
        case HocClkModule_MEM:
            board::ResetToStockMem();
            // When ow_boost is OFF and boost (or its debounce) is active, skip
            // DVFSReset: it would write the profile/override GPU clock through the
            // MEM module path, overriding the 76 MHz APM throttle.
            // When ow_boost is ON the configured clock wins, so DVFSReset runs normally.
            // Once per return to stock (s_memResetDone).
            if (!( !(bool)config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode) &&
                   (isBoost || s_boostExitDeadlineNs != 0) )) {
                const u32 dvfsMode = (u32)config::GetConfigValue(HocClkConfigValue_DVFSMode);
                if (!s_memResetDone || s_memResetMode != dvfsMode) {
                    DVFSReset();
                    s_memResetDone = true;
                    s_memResetMode = dvfsMode;
                }
            }
            break;
        case HocClkModule_Display:
            if (config::GetConfigValue(HocClkConfigValue_OverwriteRefreshRate)) {
                board::ResetToStockDisplay();
            }
            break;
        default:
            break;
        }
    }

    void SetClocks(bool isBoost)
    {
        std::uint32_t targetHz = 0;
        std::uint32_t maxHz = 0;
        std::uint32_t nearestHz = 0;

        // BUG FIX: Clock drops (CPU/GPU fall to stock randomly in games).
        //
        // Root cause: the early "return" here exited SetClocks() entirely
        // whenever the system was in boost mode and OverwriteBoostMode was
        // off, leaving GPU and MEM completely unmanaged.
        //
        // The problematic sequence:
        //   1. App/profile change → RefreshContext() calls ResetToStock() +
        //      WaitForNextTick(), then re-reads hardware (now at stock) into
        //      gContext.freqs.  Returns true.
        //   2. SetClocks() called with isBoost=true (common at game launch).
        //   3. Old code returned early → GPU/MEM left at stock.
        //   4. gContext.freqs[GPU/MEM] == board::GetHz(GPU/MEM) == stock.
        //   5. Next tick: RefreshContext() detects no change → SetClocks()
        //      never called again → GPU/MEM permanently stuck at stock
        //      until some other incidental change triggered a new call.
        //
        // Fix: replace the early return with a flag that skips only CPU
        // (which is the only thing boost mode should control).  GPU and
        // MEM continue to be applied normally.
        //
        // BUG FIX: CPU boost not working with Boost GPU Override (ow_boost) ON.
        // ow_boost is the "Boost GPU Override" toggle: it only lets the profile
        // GPU clock win over APM's 76.8 MHz boost throttle. It used to also make
        // the profile CPU clock (and the governor's maintenance loop) overwrite
        // the CPU boost clock, so CPU boost never took effect while it was ON.
        // CPU is now always left to APM / the KIP boost clock during boost,
        // regardless of ow_boost.
        bool skipCpuDueToBoost = isBoost;
        if (skipCpuDueToBoost) {
            u32 boostFreq = board::GetHz(HocClkModule_CPU);
            if (boostFreq / 1000000 > 1785) {
                board::SetHz(HocClkModule_CPU, boostFreq);
            }
            // Intentionally NOT returning here — GPU and MEM still need to be managed.
        }

        // Governor state first, so CPU / GPU are applied in this same pass when a
        // governor is switched off (they come before the Governor module in the loop).
        governor::HandleGovernor(isBoost);

        bool returnRaw = false; // Return a value scaled to MHz instead of raw value
        for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
            u32 oldHz = board::GetHz((HocClkModule)module); // Get Old hz (used primarily for DVFS Logic)

            if (module > HocClkModule_MEM)
                returnRaw = true;
            else
                returnRaw = false;
            targetHz = gContext.overrideFreqs[module];
            if (!targetHz) {
                targetHz = config::GetAutoClockHz(gContext.applicationId, (HocClkModule)module, gContext.profile, returnRaw);
                if (!targetHz)
                    targetHz = config::GetAutoClockHz(HOCCLK_GLOBAL_PROFILE_TID, (HocClkModule)module, gContext.profile, returnRaw);
            }

            bool noCPU = governor::isCpuGovernorEnabled;
            bool noGPU = governor::isGpuGovernorEnabled;
            bool noDisp = governor::isVRREnabled;
            if (noDisp && module == HocClkModule_Display)
                continue;

            if (module == HocClkModule_Display && config::GetConfigValue(HocClkConfigValue_OverwriteRefreshRate) && !noDisp) {
                if (targetHz) {
                    board::SetHz(HocClkModule_Display, targetHz);
                    gContext.freqs[HocClkModule_Display] = targetHz;
                    gContext.realFreqs[HocClkModule_Display] = targetHz;
                } else {
                    HandleFreqReset(HocClkModule_Display, isBoost);
                }
            }

            // Skip GPU and CPU if governors handle them
            if (module > HocClkModule_MEM) {
                continue;
            }

            // Skip CPU when deferred to boost mode OR when the CPU governor is active.
            // (ow_boost no longer carves out CPU during boost - see skipCpuDueToBoost.)
            bool governorOwnerCpu = noCPU;
            // Boost-exit debounce: skip CPU entirely while s_boostExitDeadlineNs is active.
            // Prevents the non-boost CPU preset from flashing in during the brief inter-pulse
            // non-boost gaps TotK produces on loading screens.  The deadline is cleared (→ 0)
            // the tick it expires, which forces one final SetClocks call with this flag false,
            // allowing the normal non-boost path to run exactly once.
            bool skipCpuForDebounce = (module == HocClkModule_CPU && !isBoost && s_boostExitDeadlineNs != 0);
            if ((skipCpuDueToBoost || governorOwnerCpu || skipCpuForDebounce) && module == HocClkModule_CPU)
                continue;
            // Boost GPU Override (ow_boost) OFF: during boost, skip the GPU module so
            // APM's 76 MHz throttle is not overridden by profile/override clocks or
            // DVFSReset.  Also covers the post-boost debounce window.
            // ow_boost ON: configured clock wins — fall through normally.
            bool owBoost = (bool)config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode);
            bool skipGpuDueToBoost  = !owBoost && isBoost;
            bool skipGpuForDebounce = !owBoost && !isBoost && s_boostExitDeadlineNs != 0;
            if ((skipGpuDueToBoost || skipGpuForDebounce) && module == HocClkModule_GPU)
                continue;
            // Re-apply DVFS table when the GPU vmin offset slider changes.
            // MUST run before the noGPU governor-skip below — the governor manages
            // GPU *frequency* but the voltage table must still be updated whenever
            // the DVFSOffset config value changes, regardless of who owns scheduling.
            // SyncGpuVoltTable applies max(original[i], rawFloor + offset) for every
            // entry — offset shifts the floor down/up; natural voltages above the
            // adjusted floor are never modified by the offset directly.
            // Bounce the GPU clock after so PCV re-reads the newly-written table.
            if (module == HocClkModule_GPU && GpuVoltDvfsSoc()
                && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
                s32 currentOffset = (s32)config::GetConfigValue(HocClkConfigValue_DVFSOffset);
                if (currentOffset != s_lastDvfsOffset) {
                    u32 memHz = board::GetHz(HocClkModule_MEM); // live read, not stale cache
                    u32 rawFloor = board::GetMinimumGpuVmin(memHz / 1000000, board::GetGpuSpeedoBracket());
                    fileUtils::LogLine("[dvfs] offset changed %d -> %d, memHz=%u, rawFloor=%u",
                        s_lastDvfsOffset, currentOffset, memHz, rawFloor);
                    board::SyncGpuVoltTable(currentOffset, rawFloor);
                    s_lastDvfsOffset = currentOffset;
                    // Bounce GPU so PCV traverses the freshly-written table.
                    // MUST use board::GetHz (live hardware read) — gContext.freqs[GPU]
                    // is 0 when no GPU override is active, which would silently skip
                    // the bounce.
                    BounceGpu(board::GetHz(HocClkModule_GPU));
                }
            }

            if (noGPU && module == HocClkModule_GPU)
                continue;

            if (targetHz) {
                maxHz = GetMaxAllowedHz((HocClkModule)module, gContext.profile);
                nearestHz = GetNearestHz((HocClkModule)module, targetHz, maxHz);

                if (nearestHz != gContext.freqs[module]) {
                    fileUtils::LogLine(
                        "[mgr] %s clock set : %u.%u MHz (target = %u.%u MHz)",
                        board::GetModuleName((HocClkModule)module, true),
                        nearestHz / 1000000, nearestHz / 100000 - nearestHz / 1000000 * 10,
                        targetHz / 1000000, targetHz / 100000 - targetHz / 1000000 * 10
                    );

                    if (module == HocClkModule_MEM && GpuVoltDvfsSoc()
                        && targetHz > oldHz
                        && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
                        if (!DVFSBeforeSet(targetHz))
                            continue;   // GPU rail not at the floor yet: RAM keeps its clock, retried next tick
                    }

                    if (module == HocClkModule_MEM) {
                        s_memResetDone = false;   // its next return to stock resets again
                        fileUtils::LogLine("[mgr] SetHz(MEM, %u) calling...", nearestHz);
                    }
                    board::SetHz((HocClkModule)module, nearestHz);
#ifdef ENABLE_LOGGING
                    if (module == HocClkModule_MEM) {
                        fileUtils::LogLine("[mgr] SetHz(MEM, %u) returned", nearestHz);
                    }
#endif
                    gContext.freqs[module] = nearestHz;

                    if (module == HocClkModule_MEM && GpuVoltDvfsSoc()
                        && targetHz < oldHz
                        && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
                        DVFSAfterSet(targetHz);
                    }

                    // GPU going DOWN: lower voltage after lowering the clock.
                    // DVFSVoltUpdate (not DVFSAfterSet) because the SetHz already happened.
                    if (module == HocClkModule_GPU && GpuVoltDvfsSoc()
                        && targetHz < oldHz
                        && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
                        DVFSVoltUpdate();
                    }

                }
            } else {
                HandleFreqReset((HocClkModule)module, isBoost);
            }


        }
    }

    bool RefreshContext(bool &outNeedsDvfsSleep)
    {
        bool hasChanged = false;

        std::uint32_t mode = 0;
        Result rc = apmExtGetCurrentPerformanceConfiguration(&mode);
        if (R_FAILED(rc)) {
            // APM temporarily unavailable (sleep/wake transition).
            // Skip the APM-dependent titleId/profile/reset block.
            // The freq/temp/power loops below still run so telemetry stays live.
            fileUtils::LogLine("[mgr] RefreshContext: apmExt failed (rc=%08X), skipping APM section", rc);
        } else {
        std::uint64_t applicationId = processManagement::GetCurrentApplicationId();
        if (applicationId != gContext.applicationId) {
            fileUtils::LogLine("[mgr] TitleID change: %016lX", applicationId);
            gContext.applicationId = applicationId;
            hasChanged = true;
        }

        HocClkProfile profile = board::GetProfile();
        if (profile != gContext.profile) {
            fileUtils::LogLine("[mgr] Profile change: %s", board::GetProfileName(profile, true));
            gContext.profile = profile;
            hasChanged = true;
        }

        // restore clocks to stock values on app or profile change
        if (hasChanged) {
            s_memResetDone = false;   // RAM is reset below: DVFSReset runs again once it's on stock
            fileUtils::LogLine("[mgr] hasChanged: ResetToStock + DVFSReset starting");
            // CPU is intentionally NOT reset here.  board::ResetToStock() reads the
            // current APM configuration and applies its cpu_hz — if APM happens to
            // be between boost pulses at that exact microsecond, it writes 1020 MHz.
            // On Mariko DVFS-Hijack devices the 300 ms settle sleep that follows
            // makes this flash visible as a sustained 1020 MHz dip on the initial
            // game-launch loading screen (the title-ID change fires while APM boost
            // is already active or about to start).
            //
            // In-game loading screens never trigger this path (title ID doesn't
            // change mid-game), which is why they don't exhibit the same flash.
            //
            // Skipping the CPU reset here is safe: SetClocks() is called immediately
            // after RefreshContext() returns, and it applies the correct CPU target
            // (boost clock, non-boost preset, or HandleFreqReset→stock) based on the
            // freshly re-read isBoost state.  The brief window during the DVFS settle
            // sleep where the previous title's CPU clock is still active is harmless
            // — the 300 ms sleep is for GPU voltage settling, not CPU stability.
            board::ResetToStockGpu();
            board::ResetToStockMem();
            board::ApplyCpuMinVolt(0, false);
            if (GpuVoltDvfsSoc() && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
                fileUtils::LogLine("[mgr] hasChanged: PcvHijackGpuVolts(0) + GPU reset");
                board::PcvHijackGpuVolts(0);
                board::ResetToStockGpu();
                // Signal Tick() to do the PCV settle sleep OUTSIDE gContextMutex.
                // The sleep used to live here while the mutex was held, which blocked
                // the governor's OverwriteBoostMode maintenance for the full 300 ms —
                // APM re-asserted 1785 MHz during that window and nobody could correct
                // it, causing the visible 1785→2601 flicker at game launch.
                // Tick() will unlock the mutex, sleep, then relock so the governor
                // runs freely during the hardware settle window.
                outNeedsDvfsSleep = true;
            }
            fileUtils::LogLine("[mgr] hasChanged: done");
        }

        // Re-apply MEM when the stock EMC clock for the live APM performance
        // configuration changes, even if the coarse dock state (profile) did not.
        // On wake-from-sleep after a dock change, apmExtGetPerformanceMode can
        // report Docked a tick before apmExtGetCurrentPerformanceConfiguration
        // updates the stock mem clock. Because MEM on "do not override" is only
        // re-applied when SetClocks() runs on a detected change, that lag would
        // otherwise leave EMC pinned at the old mode's clock (e.g. 1331 MHz
        // handheld while docked). This runs AFTER the app/profile reset block on
        // purpose: it forces exactly one corrective SetClocks() (which re-reads
        // the now-settled confId) without re-triggering the GPU/DVFS reset path.
        u32 stockMemHz = board::GetApmStockMemHz(mode);
        if (stockMemHz && stockMemHz != s_lastApmStockMemHz) {
            fileUtils::LogLine("[mgr] APM stock mem change: %u -> %u", s_lastApmStockMemHz, stockMemHz);
            s_lastApmStockMemHz = stockMemHz;
            hasChanged = true;
        }
        } // end R_SUCCEEDED(rc) block

        std::uint32_t hz = 0;
        for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
            hz = board::GetHz((HocClkModule)module);
            if (hz != 0 && hz != gContext.freqs[module]) {
                fileUtils::LogLine("[mgr] %s clock change: %u.%u MHz", board::GetModuleName((HocClkModule)module, true), hz / 1000000, hz / 100000 - hz / 1000000 * 10);
                gContext.freqs[module] = hz;
                hasChanged = true;
            }

            hz = config::GetOverrideHz((HocClkModule)module);
            if (hz != gContext.overrideFreqs[module]) {
#ifdef ENABLE_LOGGING
                if (hz) {
                    fileUtils::LogLine("[mgr] %s override change: %u.%u MHz", board::GetModuleName((HocClkModule)module, true), hz / 1000000, hz / 100000 - hz / 1000000 * 10);
                }
#endif
                gContext.overrideFreqs[module] = hz;
                hasChanged = true;
            }
        }

        std::uint64_t ns = armTicksToNs(armGetSystemTick());

        // temperatures do not and should not force a refresh, hasChanged untouched
        std::uint32_t millis = 0;
#ifdef ENABLE_LOGGING
        bool shouldLogTemp = ConfigIntervalTimeout(HocClkConfigValue_TempLogIntervalMs, ns, &gLastTempLogNs);
#endif
        for (unsigned int sensor = 0; sensor < HocClkThermalSensor_EnumMax; sensor++) {
            millis = board::GetTemperatureMilli((HocClkThermalSensor)sensor);
#ifdef ENABLE_LOGGING
            if (shouldLogTemp) {
                fileUtils::LogLine("[mgr] %s temp: %u.%u °C", board::GetThermalSensorName((HocClkThermalSensor)sensor, true), millis / 1000, (millis - millis / 1000 * 1000) / 100);
            }
#endif
            gContext.temps[sensor] = millis;
        }

        // power stats do not and should not force a refresh, hasChanged untouched
        std::int32_t mw = 0;
#ifdef ENABLE_LOGGING
        bool shouldLogPower = ConfigIntervalTimeout(HocClkConfigValue_PowerLogIntervalMs, ns, &gLastPowerLogNs);
#endif
        for (unsigned int sensor = 0; sensor < HocClkPowerSensor_EnumMax; sensor++) {
            mw = board::GetPowerMw((HocClkPowerSensor)sensor);
#ifdef ENABLE_LOGGING
            if (shouldLogPower) {
                fileUtils::LogLine("[mgr] Power %s: %d mW", board::GetPowerSensorName((HocClkPowerSensor)sensor, false), mw);
            }
#endif
            gContext.power[sensor] = mw;
        }

        // real freqs do not and should not force a refresh, hasChanged untouched
        std::uint32_t realHz = 0;
#ifdef ENABLE_LOGGING
        bool shouldLogFreq = ConfigIntervalTimeout(HocClkConfigValue_FreqLogIntervalMs, ns, &gLastFreqLogNs);
#endif
        for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
            realHz = board::GetRealHz((HocClkModule)module);
#ifdef ENABLE_LOGGING
            if (shouldLogFreq) {
                fileUtils::LogLine("[mgr] %s real freq: %u.%u MHz", board::GetModuleName((HocClkModule)module, true), realHz / 1000000, realHz / 100000 - realHz / 1000000 * 10);
            }
#endif
            gContext.realFreqs[module] = realHz;
        }

        // ram load do not and should not force a refresh, hasChanged untouched
        for (unsigned int loadSource = 0; loadSource < HocClkPartLoad_EnumMax; loadSource++) {
            gContext.partLoad[loadSource] = board::GetPartLoad((HocClkPartLoad)loadSource);
        }

        // Voltages: the regulators are on the power I2C bus, which the CPU's DFLL also writes its
        // voltage on, and reads there can make it lose a write. So once a second rather than
        // every tick (they are only shown and logged), and the CPU's own from the DFLL (see
        // board::GetVoltage).
        static std::uint64_t s_lastVoltNs = 0;
        if (!s_lastVoltNs || ns - s_lastVoltNs >= 1'000'000'000ULL) {
            s_lastVoltNs = ns;
            for (unsigned int voltageSource = 0; voltageSource < HocClkVoltage_EnumMax; voltageSource++) {
                gContext.voltages[voltageSource] = board::GetVoltage((HocClkVoltage)voltageSource);
            }
        }

        if (ConfigIntervalTimeout(HocClkConfigValue_CsvWriteIntervalMs, ns, &gLastCsvWriteNs)) {
            fileUtils::WriteContextToCsv(&gContext);
        }

        // this->context->maxDisplayFreq = board::GetHighestDockedDisplayRate();
        u32 targetHz = gContext.overrideFreqs[HocClkModule_Display];
        if (!targetHz) {
            targetHz = config::GetAutoClockHz(gContext.applicationId, HocClkModule_Display, gContext.profile, true);
            if (!targetHz)
                targetHz = config::GetAutoClockHz(HOCCLK_GLOBAL_PROFILE_TID, HocClkModule_Display, gContext.profile, true);
        }

        if (board::GetConsoleType() != HocClkConsoleType_Hoag)
            board::SetDisplayRefreshDockedState(gContext.profile == HocClkProfile_Docked);

        if (gContext.isSaltyNXInstalled)
            gContext.fps = integrations::GetSaltyNXFPS();
        else
            gContext.fps = 254; // N/A

        if (gContext.isSaltyNXInstalled)
            gContext.resolutionHeight = integrations::GetSaltyNXResolutionHeight();
        else
            gContext.resolutionHeight = 0; // N/A

        return hasChanged;
    }

    void Initialize()
    {
        gContext = {};
        gContext.applicationId = 0;
        gContext.profile = HocClkProfile_Handheld;
        for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
            gContext.freqs[module] = 0;
            gContext.realFreqs[module] = 0;
            gContext.overrideFreqs[module] = 0;
            RefreshFreqTableRow((HocClkModule)module);
        }

        gRunning = false;
#ifdef ENABLE_LOGGING
        gLastTempLogNs = 0;
#endif
        gLastCsvWriteNs = 0;

        // Read the externally-managed KIP at sdmc:/atmosphere/kips/hoc.kip
        // and populate KipConfigValue_* into the in-memory config. This is
        // READ-ONLY (kip.cpp never writes the KIP) - the third-party tool
        // owns the KIP file. Without this call, KipConfigValue_marikoGpuUV
        // and several CPU undervolt values stay at zero, which silently
        // caps the GPU at 614.4 MHz and (when LiveCpuUv is on) zeroes the
        // DFLL tunings. Both can destabilise the SoC at high EMC frequencies.
        kip::GetKipData();
        board::InitializeCpuLut();   // CPU RAM-OC DVFS: PCV's CPU LUT, before any floor

        board::FuseData *fuse = board::GetFuseData();

        gContext.speedos[HocClkSpeedo_CPU] = fuse->cpuSpeedo;
        gContext.speedos[HocClkSpeedo_GPU] = fuse->gpuSpeedo;
        gContext.speedos[HocClkSpeedo_SOC] = fuse->socSpeedo;
        gContext.iddq[HocClkSpeedo_CPU] = fuse->cpuIDDQ;
        gContext.iddq[HocClkSpeedo_GPU] = fuse->gpuIDDQ;
        gContext.iddq[HocClkSpeedo_SOC] = fuse->socIDDQ;
        gContext.waferX = fuse->waferX;
        gContext.waferY = fuse->waferY;

        gContext.dramID = board::GetDramID();
        gContext.isDram8GB = board::IsDram8GB();
        board::SetGpuSchedulingMode((GpuSchedulingMode)config::GetConfigValue(HocClkConfigValue_GPUScheduling), (GpuSchedulingOverrideMethod)config::GetConfigValue(HocClkConfigValue_GPUSchedulingMethod));
        gContext.gpuSchedulingMode = (GpuSchedulingMode)config::GetConfigValue(HocClkConfigValue_GPUScheduling);

        gContext.isSysDockInstalled = integrations::GetSysDockState();
        gContext.isSaltyNXInstalled = integrations::GetSaltyNXState();
        if (gContext.isSaltyNXInstalled) {
            integrations::LoadSaltyNX();
        }

        gContext.isUsingRetroSuper = integrations::GetRETROSuperStatus();
        governor::startThreads();

        // Seed IPC snapshot so the first GetCurrentContext() call returns valid data
        // even before the first Tick() completes.
        {
            std::scoped_lock lock{gSnapshotMutex};
            gContextSnapshot = gContext;
        }
    }

    namespace {
        // Tracks whether PrepareForShutdown has already done its work. Using
        // an atomic flag makes the function safe to call from both the IPC
        // dispatcher thread (via ExitHandler) and the main thread (via Exit).
        std::atomic<bool> s_shutdownPrepared{false};
    }

    void PrepareForShutdown()
    {
        // Compare-and-set guard: first caller wins, subsequent calls are
        // no-ops. The IPC path runs first when ovlSysmodules sends cmd 3;
        // Exit() then calls this again as a safety net for natural shutdowns.
        bool expected = false;
        if (!s_shutdownPrepared.compare_exchange_strong(expected, true)) {
            return;
        }

        // IMPORTANT: this function does NOT set gRunning=false. The caller
        // (ExitHandler or Exit) is responsible for the loop-exit signal,
        // and must do so AFTER this function returns. Setting it here
        // would let the main loop start tearing down ipcService while our
        // svc calls below are still in flight — racing the IPC server
        // teardown against in-flight requests, which crashes the process.
        //
        // The cleanup sequence below mirrors the proven hasChanged pattern
        // (clock_manager.cpp ~line 573). This ordering matters CRITICALLY:
        //
        //   1. ResetToStock() FIRST — brings CPU/GPU/MEM all back to stock.
        //      The MEM transition is the key step: dropping RAM from a high
        //      OC (e.g. 2600 MHz) back to stock causes PCV to perform its
        //      normal regulated RAM transition, lowering the GPU voltage
        //      requirement in the process. This puts PCV into a low-RAM
        //      state where the modified and original GPU voltage tables
        //      are equivalent for the regulated voltage.
        //
        //   2. PcvHijackGpuVolts(0) — restores the original GPU voltage
        //      table now that PCV is in a low-RAM state. The voltage delta
        //      between the modified and restored table at this point is
        //      small or zero, so PCV's internal sanity checks pass.
        //
        //   3. ResetToStockGpu() — bounces the GPU clock so PCV picks up
        //      the restored table. NOTE: never SetHz(GPU, ~0u) (no path
        //      uses it now, see BounceGpu): clkrst caps it to the highest
        //      GPU clock in its frequency table, above the profile cap and
        //      any tested clock, which can be unstable.
        //
        // Skipping step 1 (the original v6 bug) caused PCV abort 2162-0002
        // whenever a user toggled the sysmodule off while RAM OC was active:
        // we tried to swing the GPU voltage table down by 80 mV while RAM
        // was still pinned at 2600 MHz, which violates PCV's consistency
        // checks between RAM frequency and GPU voltage requirements.

        if (GpuVoltDvfsSoc()
            && config::GetConfigValue(HocClkConfigValue_DVFSMode) == DVFSMode_Hijack) {
            fileUtils::LogLine("[dvfs] PrepareForShutdown: ResetToStock (drops RAM first)");
            board::ResetToStock();

            fileUtils::LogLine("[dvfs] PrepareForShutdown: restoring GPU voltage table");
            board::PcvHijackGpuVolts(0);

            fileUtils::LogLine("[dvfs] PrepareForShutdown: bouncing GPU to apply restored table");
            board::ResetToStockGpu();
        }
        board::ApplyCpuMinVolt(0, false);   // CPU LUT restored (RAM is on stock now)
    }

    void Exit()
    {
        governor::exitThreads();

        // Idempotent: if the IPC handler already restored PCV (cooperative
        // shutdown via ovlSysmodules cmd 3), this is a no-op. If we got here
        // some other way, this does the cleanup now.
        PrepareForShutdown();
    }

    HocClkContext GetCurrentContext()
    {
        std::scoped_lock lock{gSnapshotMutex};
        return gContextSnapshot;
    }

    void SetRunning(bool running)
    {
        gRunning = running;
        // Wake the tick thread immediately so it sees the new gRunning value
        // without waiting up to pollingIntervalMs.  On SetRunning(false) this
        // avoids a multi-hundred-ms hang at shutdown.  On SetRunning(true)
        // the signal is harmless — the first WaitForNextTick() returns
        // immediately and clears the flag, then normal polling resumes.
        leventSignal(&gTickWakeEvent);
    }

    bool Running()
    {
        return gRunning;
    }

    void GetFreqList(HocClkModule module, std::uint32_t *list, std::uint32_t maxCount, std::uint32_t *outCount)
    {
        ASSERT_ENUM_VALID(HocClkModule, module);

        *outCount = std::min(maxCount, gFreqTable[module].count);
        memcpy(list, &gFreqTable[module].list[0], *outCount * sizeof(gFreqTable[0].list[0]));
    }

    // Boost GPU Override (ow_boost) per-tick maintenance during boost.
    // APM re-asserts its 76.8 MHz boost GPU clock whenever the game calls
    // apmSetPerformanceConfiguration; re-apply only the configured GPU clock.
    // Deliberately GPU-only: running the full SetClocks() here every tick also
    // reset MEM + un-hijacked/re-hijacked the GPU DVFS table (DVFSReset) on every
    // tick, which knocked a governor-owned GPU below its minimum frequency.
    // A governor-owned GPU is maintained by the governor thread itself.
    static void MaintainBoostGpuOverride()
    {
        if (governor::isGpuGovernorEnabled)
            return;

        u32 targetHz = gContext.overrideFreqs[HocClkModule_GPU];
        if (!targetHz)
            targetHz = config::GetAutoClockHz(gContext.applicationId, HocClkModule_GPU, gContext.profile, false);
        if (!targetHz)
            targetHz = config::GetAutoClockHz(HOCCLK_GLOBAL_PROFILE_TID, HocClkModule_GPU, gContext.profile, false);
        if (!targetHz)
            return; // "do not override": keep APM's stock boost GPU clock

        u32 maxHz = GetMaxAllowedHz(HocClkModule_GPU, gContext.profile);
        u32 nearestHz = GetNearestHz(HocClkModule_GPU, targetHz, maxHz);
        if (nearestHz && board::GetHz(HocClkModule_GPU) != nearestHz) {
            board::SetHz(HocClkModule_GPU, nearestHz);
            gContext.freqs[HocClkModule_GPU] = nearestHz;
        }
    }

    void Tick()
    {
        // Hold gContextMutex to guard gContext against concurrent governor-thread writes.
        // Governor threads take this same lock before modifying gContext.freqs[CPU/GPU/Display].
        // GetCurrentContext() (IPC) reads gContextSnapshot under gSnapshotMutex — a completely
        // separate lock — so it is never blocked by holding gContextMutex here.
        // unique_lock instead of scoped_lock so we can temporarily release the
        // mutex during the DVFS settle sleep (see needsDvfsSleep below).
        std::unique_lock<LockableMutex> lock{gContextMutex};

        std::uint32_t mode = 0;
        Result rc = apmExtGetCurrentPerformanceConfiguration(&mode);
        if (R_FAILED(rc)) {
            // APM temporarily unavailable (e.g. sleep/wake transition).
            // Skip this tick entirely — the hardware state is undefined
            // during the transition; attempting clock management here risks
            // crashing via ASSERT or corrupting PCV voltage state.
            fileUtils::LogLine("[mgr] Tick: apmExtGetCurrentPerformanceConfiguration failed (rc=%08X), skipping tick", rc);
            return;
        }

        bool isBoost = apmExtIsBoostMode(mode);

        HandleSafetyFeatures();
        HandleMiscFeatures();

        // ---------------------------------------------------------------
        // BUG FIX: Enable button was not gating clock management.
        //
        // config::Enabled() is set by the overlay's Enable toggle via the
        // IPC SetEnabled command, but Tick() never checked it — SetClocks()
        // was called whenever any context/config change was detected,
        // regardless of the enabled state.  The overlay toggle appeared to
        // flip visually but had no effect on actual clock management.
        //
        // Fix: track the previous enabled state here.  On any transition
        // (enabled→disabled or disabled→enabled) OR on any normal context/
        // config change, take the appropriate action:
        //   • disabled: reset all clocks to stock so we leave the hardware
        //     in a clean state (also prevents stale OC clocks after an app
        //     switch while the module is disabled).
        //   • enabled:  apply configured clocks immediately on re-enable,
        //     not only on the next incidental context change.
        // ---------------------------------------------------------------
        bool enabled = config::Enabled();
        bool enabledChanged = (enabled != gPrevEnabled);
        if (enabledChanged) {
            fileUtils::LogLine("[mgr] Enabled changed: %s", enabled ? "on" : "off");
            gPrevEnabled = enabled;
            s_memResetDone = false;   // DVFSReset runs again once RAM is on stock
        }

        bool needsDvfsSleep = false;
        bool contextOrConfigChanged = RefreshContext(needsDvfsSleep) || config::Refresh() || config::ConsumeConfigDirty()
                                    // PollFileConfigValues() reads file-written keys directly from the INI
                                    // every tick, catching overlay writes that bypass IPC and therefore
                                    // bypass gConfigDirty faster than the FAT mtime path.
                                    || config::PollFileConfigValues();

        // DVFS settle sleep — done OUTSIDE gContextMutex so the governor thread
        // remains free to re-apply the OverwriteBoostMode clock during the 300 ms
        // PCV hardware settle window.  Previously the sleep lived inside
        // RefreshContext() while the mutex was held, blocking the governor from
        // correcting APM's 1785 MHz re-assertion, causing the visible 1785↔2601
        // flicker at every game launch on Mariko DVFS-Hijack devices.
        //
        // Safety: this sleep is a mandatory hardware timing delay (PCV voltage
        // settling after DVFSHijack teardown), not a scheduling wait — svcSleepThread
        // is used deliberately and must not be cut short by an IPC signal.
        if (needsDvfsSleep) {
            lock.unlock();
            svcSleepThread(config::GetConfigValue(HocClkConfigValue_PollingIntervalMs) * 1000000ULL);
            lock.lock();
        }

        // Re-read boost state after RefreshContext() (and the DVFS settle sleep
        // if one occurred).  The sleep window is where boost mode typically
        // starts on a new game launch — re-reading here ensures SetClocks() sees
        // the correct isBoost rather than the stale pre-sleep value.
        rc = apmExtGetCurrentPerformanceConfiguration(&mode);
        if (R_FAILED(rc)) {
            fileUtils::LogLine("[mgr] Tick: post-refresh apmExt failed (rc=%08X), skipping tick", rc);
            return;
        }
        isBoost = apmExtIsBoostMode(mode);

        // Detect boost state transitions so we can force a SetClocks call the
        // instant boost starts or ends, even if RefreshContext hasn't caught up
        // with the hardware clock change yet.
        bool boostChanged = (isBoost != gPrevIsBoost);
        gPrevIsBoost = isBoost;

        // Boost-exit debounce management.
        //
        // Arm: set a 500 ms deadline the moment boost ends.
        if (boostChanged && !isBoost) {
            s_boostExitDeadlineNs = armTicksToNs(armGetSystemTick()) + kBoostExitHoldNs;
        }
        // Reset deadline if boost re-enters (debounce cancelled naturally).
        if (isBoost) {
            s_boostExitDeadlineNs = 0;
        }

        u64 nowNs = armTicksToNs(armGetSystemTick());

        // debounceActive: deadline armed and not yet expired → skip CPU in SetClocks.
        bool debounceActive = (!isBoost && s_boostExitDeadlineNs != 0 &&
                               nowNs < s_boostExitDeadlineNs);

        // debounceJustExpired: deadline was armed and just passed this tick.
        // Clear the deadline so we only fire once, then force SetClocks so the
        // non-boost CPU profile is applied immediately rather than waiting for
        // the next incidental context change.
        bool debounceJustExpired = (!isBoost && s_boostExitDeadlineNs != 0 &&
                                    nowNs >= s_boostExitDeadlineNs);
        if (debounceJustExpired) {
            s_boostExitDeadlineNs = 0; // disarm
        }

        // While boost + Boost GPU Override (ow_boost) is active, re-apply the
        // configured GPU clock every tick (MaintainBoostGpuOverride). APM can
        // re-assert its 76.8 MHz boost GPU clock between our polling intervals.
        // CPU is never overridden during boost (APM / KIP boost clock wins).
        bool overrideBoostActive = isBoost && (bool)config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode);

        if (!enabled) {
            // Disabled: reset to stock on the first disabled tick and again
            // on any context change (app/profile switch, override removed,
            // etc.) so OC clocks don't persist while the module is off.
            if (enabledChanged || contextOrConfigChanged) {
                board::ResetToStock();
                board::ApplyCpuMinVolt(0, false);
            }
        } else {
            // Enabled: apply configured clocks when (re-)enabled, on any
            // context/config change, on boost state transitions, on every
            // tick while an active boost override needs to be maintained,
            // while the debounce window is open, or the instant it expires.
            if (enabledChanged || contextOrConfigChanged || boostChanged ||
                debounceActive || debounceJustExpired) {
                SetClocks(isBoost);
            } else if (overrideBoostActive) {
                // Nothing else changed: only keep the Boost GPU Override clock applied.
                MaintainBoostGpuOverride();
            }
        }

        // CPU stuck far from its set clock (see CheckCpuStuck). Not while disabled: then the
        // clocks are left to the system.
        if (enabled)
            CheckCpuStuck(isBoost, boostChanged || debounceActive || debounceJustExpired);

        // Publish completed context to the IPC-visible snapshot under a brief lock.
        // GetCurrentContext() only touches gContextSnapshot, so it never blocks on heavy work.
        {
            std::scoped_lock lock{gSnapshotMutex};
            gContextSnapshot = gContext;
        }
    }

    void WaitForNextTick()
    {
        // Always use the configured polling interval.
        //
        // The original code slept for 5 seconds when mem ≤ 665 MHz, intending to
        // detect Switch sleep/suspend mode.  In practice the condition fires any time
        // the sysmodule starts before a game clock profile is applied, or when the
        // config targets 665 MHz — causing multi-second stalls in the tick loop that
        // make the overlay stall and clocks stop being managed.
        //
        // 300 ms ticks even during genuine sleep mode are harmless: nothing changes
        // while the screen is off, so the tick just re-reads the same state and sleeps
        // again.  The battery cost of ~200 extra wakeups per minute is negligible.
        //
        // levent early-wake: the IPC thread signals gTickWakeEvent whenever a
        // mutating command arrives (SetEnabled, SetOverride, SetProfiles,
        // SetConfigValues, SetProfileGovernors).  leventWait returns as soon as
        // either the event is signaled OR the polling interval expires — whichever
        // comes first — so overlay actions take effect in <1 ms instead of up to
        // 300 ms.  leventClear resets the flag so the next iteration blocks
        // normally.  If IPC fires while Tick() is executing (not here), the flag
        // stays set and the next leventWait returns immediately, ensuring no
        // signal is ever lost.
        const u64 baseTimeoutNs = config::GetConfigValue(HocClkConfigValue_PollingIntervalMs) * 1000000ULL;
        // Use 50 ms ticks when debounce is active (so we catch expiry quickly) or
        // when overrideBoostActive (so APM can only re-assert for ~50 ms at a time).
        bool overrideBoostActiveNow = gPrevIsBoost && (bool)config::GetConfigValue(HocClkConfigValue_OverwriteBoostMode);
        bool debounceActiveNow      = (!gPrevIsBoost && s_boostExitDeadlineNs != 0 &&
                                       armTicksToNs(armGetSystemTick()) < s_boostExitDeadlineNs);
        const u64 timeoutNs = (overrideBoostActiveNow || debounceActiveNow)
            ? 50'000'000ULL
            : baseTimeoutNs;
        leventWait(&gTickWakeEvent, timeoutNs);
        leventClear(&gTickWakeEvent);
    }
} // namespace clockManager