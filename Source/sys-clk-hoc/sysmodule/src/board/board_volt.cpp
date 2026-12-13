/*
 * Copyright (c) Souldbminer, Lightos_ and Horizon OC Contributors
 * 
 * Copyright (c) B3711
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

#include <switch.h>
#include <hocclk.h>
#include <memmem.h>
#include <registers.h>
#include <cstring>
#include <i2c.h>
#include <battery.h>
#include <rgltr.h>
#include "board.hpp"
#include "board_freq.hpp"
#ifdef ENABLE_LOGGING
#include "../soctherm.hpp"
#endif
#include "board_volt.hpp"
#include "../file_utils.hpp"
#include "../config.hpp"
#include "../kip.hpp"

namespace board {

    GpuVoltData voltData = {};
    u32 cpuVoltTable[32] = {}; // 32LUT
    u64 cldvfs;
    CpuDfllData cachedTune;

    /* ... This really needs some cleanup... */
    namespace {
        struct EristaCpuUvEntry {
            u32 tune0;
            u32 tune1;
        };

        struct MarikoCpuUvEntry {
            u32 tune0_low;
            u32 tune0_high;
            u32 tune1_low;
            u32 tune1_high;
        };

        EristaCpuUvEntry eristaCpuUvTable[6] = {
            {0xFFEAD0FF, 0x0},
            {0xffff, 0x27007ff},
            {0xefff, 0x27407ff},
            {0xdfff, 0x27807ff},
            {0xdfdf, 0x27a07ff},
            {0xcfdf, 0x37007ff},
        };

        MarikoCpuUvEntry marikoCpuUvLow[12] = {
            {0xffa0, 0xffff, 0x21107ff, 0},
            {0x0, 0xffdf, 0x21107ff, 0x27207ff},
            {0xffdf, 0xffdf, 0x21107ff, 0x27307ff},
            {0xffff, 0xffdf, 0x21107ff, 0x27407ff},
            {0x0, 0xffdf, 0x21607ff, 0x27707ff},
            {0x0, 0xffdf, 0x21607ff, 0x27807ff},
            {0x0, 0xdfff, 0x21607ff, 0x27b07ff},
            {0xdfff, 0xdfff, 0x21707ff, 0x27b07ff},
            {0xdfff, 0xdfff, 0x21707ff, 0x27c07ff},
            {0xdfff, 0xdfff, 0x21707ff, 0x27d07ff},
            {0xdfff, 0xdfff, 0x21707ff, 0x27e07ff},
            {0xdfff, 0xdfff, 0x21707ff, 0x27f07ff},
        };

        MarikoCpuUvEntry marikoCpuUvHigh[12] = {
            {0x0, 0xffff, 0, 0},
            {0x0, 0xffdf, 0, 0x27207ff},
            {0x0, 0xffdf, 0, 0x27307ff},
            {0x0, 0xffdf, 0, 0x27407ff},
            {0x0, 0xffdf, 0, 0x27707ff},
            {0x0, 0xffdf, 0, 0x27807ff},
            {0x0, 0xdfff, 0, 0x27b07ff},
            {0x0, 0xdfff, 0, 0x27c07ff},
            {0x0, 0xdfff, 0, 0x27d07ff},
            {0x0, 0xdfff, 0, 0x27e07ff},
            {0x0, 0xdfff, 0, 0x27f07ff},
            {0x0, 0xdfff, 0, 0x27f07ff},
        };
    }

    void CacheDfllData() {
        Result rc = QueryMemoryMapping(&cldvfs, CLDVFS_REGION_BASE, CLDVFS_REGION_SIZE);
        ASSERT_RESULT_OK(rc, "QueryMemoryMapping (cldvfs)");

        if (GetSocType() == HocClkSocType_Erista) {
            cachedTune.tune0Low = *reinterpret_cast<u32 *>(cldvfs + CL_DVFS_TUNE0_0);
            cachedTune.tune1Low = *reinterpret_cast<u32 *>(cldvfs + CL_DVFS_TUNE1_0);
        } else {
            SetHz(HocClkModule_CPU, 1785000000);
            cachedTune.tune0High = *reinterpret_cast<u32 *>(cldvfs + CL_DVFS_TUNE0_0);
            ResetToStockCpu();
        }
    }

    /* TODO: clean up this code. */
    void SetDfllTunings(u32 levelLow, u32 levelHigh, u32 tbreakPoint) {
        // Clamp KIP-provided levels to the table sizes so an unexpected value
        // (e.g. a newer KIP that adds levels) can never index past the tables and
        // write garbage into the CL-DVFS tune registers.
        constexpr u32 kMarikoLowLevels  = sizeof(marikoCpuUvLow)  / sizeof(marikoCpuUvLow[0]);
        constexpr u32 kMarikoHighLevels = sizeof(marikoCpuUvHigh) / sizeof(marikoCpuUvHigh[0]);
        constexpr u32 kEristaLevels     = sizeof(eristaCpuUvTable) / sizeof(eristaCpuUvTable[0]);
        if (GetSocType() == HocClkSocType_Mariko) {
            if (levelLow  > kMarikoLowLevels)  levelLow  = kMarikoLowLevels;
            if (levelHigh > kMarikoHighLevels) levelHigh = kMarikoHighLevels;
        } else if (levelLow >= kEristaLevels) {
            levelLow = kEristaLevels - 1;
        }

        u32* tune0_ptr = reinterpret_cast<u32 *>(cldvfs + CL_DVFS_TUNE0_0);
        u32* tune1_ptr = reinterpret_cast<u32 *>(cldvfs + CL_DVFS_TUNE1_0);
        if (GetSocType() == HocClkSocType_Mariko) {
            if (GetHz(HocClkModule_CPU) < tbreakPoint && (levelLow || levelHigh)) {
                if (levelLow) {
                    *tune0_ptr = marikoCpuUvLow[levelLow-1].tune0_low;
                    *tune1_ptr = marikoCpuUvLow[levelLow-1].tune1_low;
                }
                return;
            } else {
                if (levelLow) {
                    *tune0_ptr = marikoCpuUvLow[levelLow-1].tune0_low;
                    *tune1_ptr = marikoCpuUvLow[levelLow-1].tune1_low;
                }
                if (levelHigh) {
                    *tune0_ptr = marikoCpuUvHigh[levelHigh-1].tune0_high;
                    *tune1_ptr = marikoCpuUvHigh[levelHigh-1].tune1_high;
                }
                return;
            }
            if (GetHz(HocClkModule_CPU) < tbreakPoint || (!levelLow)) { // account for tbreak
                *tune0_ptr = 0xCFFF;
                *tune1_ptr = 0xFF072201;
                return;
            } else if (GetHz(HocClkModule_CPU) >= tbreakPoint || (!levelHigh)) {
                *tune0_ptr = cachedTune.tune0High; // per console?
                *tune1_ptr = 0xFFF7FF3F;
                return;
            }
        } else {
            // if (GetHz(HocClkModule_CPU) < tbreakPoint || (!levelLow)) { // account for tbreak
            //     *tune0_ptr = cachedTune.tune0Low; // I think each erista has a different tune0/tune1?
            //     *tune1_ptr = cachedTune.tune1Low;
            //     return;
            // } else {
            //     if (levelLow) {
                     *tune0_ptr = eristaCpuUvTable[levelLow].tune0;
                     *tune1_ptr = eristaCpuUvTable[levelLow].tune1;
            //     } else {
            // }
        }
    }

    /*
    enum TableConfig: u32 {
        DEFAULT_TABLE = 1,
        TBREAK_1581 = 2,
        TBREAK_1683 = 3,
        EXTREME_TABLE = 4,
    };
    */
    // Extreme table: 2091 MHz (upstream fix, Nov 2026; was 1581 MHz)
    u32 CalculateTbreak(u32 table) {
        if (GetSocType() == HocClkSocType_Erista) {
            return 1581000000;
        } else {
            switch (table) {
                case 1 ... 2:
                    return 1581000000;
                case 3:
                    return 1683000000;
                case 4:
                    return 2091000000;
                default:
                    return 1581000000;
            }
        }
    }

    /*
    * Switch Power domains (max77620):
    * Name  | Usage         | uV step | uV min | uV default | uV max  | Init
    *-------+---------------+---------+--------+------------+---------+------------------
    *  sd0  | SoC           | 12500   | 600000 |  625000    | 1400000 | 1.125V (pkg1.1)
    *  sd1  | SDRAM         | 12500   | 600000 | 1125000    | 1125000 | 1.1V   (pkg1.1)
    *  sd2  | ldo{0-1, 7-8} | 12500   | 600000 | 1325000    | 1350000 | 1.325V (pcv)
    *  sd3  | 1.8V general  | 12500   | 600000 | 1800000    | 1800000 |
    *  ldo0 | Display Panel | 25000   | 800000 | 1200000    | 1200000 | 1.2V   (pkg1.1)
    *  ldo1 | XUSB, PCIE    | 25000   | 800000 | 1050000    | 1050000 | 1.05V  (pcv)
    *  ldo2 | SDMMC1        | 50000   | 800000 | 1800000    | 3300000 |
    *  ldo3 | GC ASIC       | 50000   | 800000 | 3100000    | 3100000 | 3.1V   (pcv)
    *  ldo4 | RTC           | 12500   | 800000 |  850000    |  850000 | 0.85V  (AO, pcv)
    *  ldo5 | GC Card       | 50000   | 800000 | 1800000    | 1800000 | 1.8V   (pcv)
    *  ldo6 | Touch, ALS    | 50000   | 800000 | 2900000    | 2900000 | 2.9V   (pcv)
    *  ldo7 | XUSB          | 50000   | 800000 | 1050000    | 1050000 | 1.05V  (pcv)
    *  ldo8 | XUSB, DP, MCU | 50000   | 800000 | 1050000    | 2800000 | 1.05V/2.8V (pcv)

    typedef enum {
        PcvPowerDomainId_Max77620_Sd0  = 0x3A000080,
        PcvPowerDomainId_Max77620_Sd1  = 0x3A000081, // vdd2
        PcvPowerDomainId_Max77620_Sd2  = 0x3A000082,
        PcvPowerDomainId_Max77620_Sd3  = 0x3A000083,
        PcvPowerDomainId_Max77620_Ldo0 = 0x3A0000A0,
        PcvPowerDomainId_Max77620_Ldo1 = 0x3A0000A1,
        PcvPowerDomainId_Max77620_Ldo2 = 0x3A0000A2,
        PcvPowerDomainId_Max77620_Ldo3 = 0x3A0000A3,
        PcvPowerDomainId_Max77620_Ldo4 = 0x3A0000A4,
        PcvPowerDomainId_Max77620_Ldo5 = 0x3A0000A5,
        PcvPowerDomainId_Max77620_Ldo6 = 0x3A0000A6,
        PcvPowerDomainId_Max77620_Ldo7 = 0x3A0000A7,
        PcvPowerDomainId_Max77620_Ldo8 = 0x3A0000A8,
        PcvPowerDomainId_Max77621_Cpu  = 0x3A000003,
        PcvPowerDomainId_Max77621_Gpu  = 0x3A000004,
        PcvPowerDomainId_Max77812_Cpu  = 0x3A000003,
        PcvPowerDomainId_Max77812_Gpu  = 0x3A000004,
        PcvPowerDomainId_Max77812_Dram = 0x3A000005, // vddq
    } PowerDomainId;
    */
    // Display rail (MAX77620 LDO0) through PCV's regulator service, not a raw I2C write: PCV
    // writes it with its own settle time and keeps its cached voltage right. The session is
    // closed right after, which drops the request: nothing else requests LDO0 after PCV's init,
    // so the rail stays, and no request is held that could conflict with the system's. PCV only
    // takes LDO0's 800-1200 mV range, so above that (or if rgltr fails) it's written over I2C.
    void SetDisplayVoltage(u32 mv) {
        const s32 uv = (s32)I2c_BuckConverter_MultiplierToMvOut(&I2c_Display,
            I2c_BuckConverter_MvOutToMultiplier(&I2c_Display, mv)) * 1000;
        RgltrSession s;
        Result rc = rgltrOpenSession(&s, PcvPowerDomainId_Max77620_Ldo0);
        if (R_SUCCEEDED(rc)) {
            rc = rgltrRequestVoltage(&s, uv, uv);
            rgltrCloseSession(&s);
        }
        if (R_SUCCEEDED(rc)) {
#ifdef ENABLE_LOGGING
            fileUtils::LogLine("[display] LDO0 -> %d uV (rgltr), now %u uV", uv, I2c_BuckConverter_GetUvOut(&I2c_Display));
#endif
            return;
        }
        fileUtils::LogLine("[display] LDO0 rgltr request failed (0x%x) -> I2C write %u mV", rc, mv);
        I2c_BuckConverter_SetMvOut(&I2c_Display, mv);
    }

    static u32 CpuDfllVoltageUv();   // (below, with the CPU LUT)

    u32 GetVoltage(HocClkVoltage voltage) {
        u32 out = 0;
        BatteryChargeInfo info;
        RgltrSession s;

        switch (voltage) {
            case HocClkVoltage_SOC:
                out = I2c_BuckConverter_GetUvOut(&I2c_SOC);
                break;
            case HocClkVoltage_EMCVDD2:
                out = I2c_BuckConverter_GetUvOut(&I2c_VDD2);
                break;
            case HocClkVoltage_CPU:
                // Mariko: from the DFLL, not the regulator. The DFLL writes the regulator over the
                // power I2C bus, and reads of it there were seen to make the DFLL lose writes (the
                // CPU left at ~0.9-1 V on 1020 MHz, running far above its clock). The regulator is
                // read only while the DFLL isn't in charge.
                if (GetSocType() == HocClkSocType_Mariko && (out = CpuDfllVoltageUv())) {
                    // from the DFLL
                } else if (GetSocType() == HocClkSocType_Mariko) {
                    out = I2c_BuckConverter_GetUvOut(&I2c_Mariko_CPU);
#ifdef ENABLE_LOGGING
                    // Logging builds: a read that came back empty (MAX77812 code 0 = 250 mV or
                    // nothing): the power I2C bus the DFLL also writes on. One line a second at most.
                    if (out <= 250000) {
                        static u64 s_lastFailNs = 0;
                        static u32 s_fails = 0;
                        ++s_fails;
                        const u64 nowNs = armTicksToNs(armGetSystemTick());
                        if (nowNs - s_lastFailNs >= 1'000'000'000ULL) {
                            fileUtils::LogLine("[i2c] CPU regulator read gave %u uV (%u failed reads so far)", out, s_fails);
                            s_lastFailNs = nowNs;
                        }
                    }
#endif
                } else {
                    rgltrOpenSession(&s, PcvPowerDomainId_Max77621_Cpu);
                    rgltrGetVoltage(&s, &out);
                    rgltrCloseSession(&s);
                }
                break;
            case HocClkVoltage_GPU:
                if (GetSocType() == HocClkSocType_Mariko) {
                    out = I2c_BuckConverter_GetUvOut(&I2c_Mariko_GPU);
                } else {
                    rgltrOpenSession(&s, PcvPowerDomainId_Max77621_Gpu);
                    rgltrGetVoltage(&s, &out);
                    rgltrCloseSession(&s);
                }
                break;
            case HocClkVoltage_EMCVDDQ:
                if (GetSocType() == HocClkSocType_Mariko) {
                    out = I2c_BuckConverter_GetUvOut(&I2c_Mariko_DRAM_VDDQ);
                } else {
                    out = I2c_BuckConverter_GetUvOut(&I2c_VDD2); // VDD2 and VDDQ are always connected to the same rail on Erista
                }
                break;
            case HocClkVoltage_Display:
                out = I2c_BuckConverter_GetUvOut(&I2c_Display);
                break;
            case HocClkVoltage_Battery:
                batteryInfoGetChargeInfo(&info);
                out = info.VoltageAvg;
                break;
            default:
                ASSERT_ENUM_VALID(HocClkVoltage, voltage);
        }

        return out > 0 ? out : 0;
    }

    Handle GetPcvHandle() {
        constexpr u64 PcvID = 0x10000000000001a;
        u64 processIDList[80]{};
        s32 processCount    = 0;
        Handle handle       = INVALID_HANDLE;

        DebugEventInfo debugEvent{};

        /* PCV's process directly (pm:dmnt is open once processManagement is up): only PCV is
           attached, not every process before it in the list. */
        u64 pcvPid = 0;
        if (R_SUCCEEDED(pmdmntGetProcessId(&pcvPid, PcvID)) && pcvPid &&
            R_SUCCEEDED(svcDebugActiveProcess(&handle, pcvPid)))
            return handle;
        handle = INVALID_HANDLE;

        /* Else (at boot, before pm:dmnt is open): get all running processes. */
        Result resultGetProcessList = svcGetProcessList(&processCount, processIDList, std::size(processIDList));
        if (R_FAILED(resultGetProcessList)) {
            return INVALID_HANDLE;
        }

        /* Try to find pcv. */
        for (int i = 0; i < processCount; ++i) {
            if (handle != INVALID_HANDLE) {
                svcCloseHandle(handle);
                handle = INVALID_HANDLE;
            }

            /* Try to debug process, if it fails, try next process. */
            Result resultSvcDebugProcess = svcDebugActiveProcess(&handle, processIDList[i]);
            if (R_FAILED(resultSvcDebugProcess)) {
                continue;
            }

            /* Try to get a debug event. */
            Result resultDebugEvent = svcGetDebugEvent(&debugEvent, handle);
            if (R_SUCCEEDED(resultDebugEvent)) {
                if (debugEvent.info.create_process.program_id == PcvID) {
                    return handle;
                }
            }
        }

        /* Failed to get handle. */
        return INVALID_HANDLE;
    }

    void CacheGpuVoltTable() {
        fileUtils::LogLine("[dvfs] CacheGpuVoltTable start (build: v6)");
        UnkRegulator reg = {
            .voltageMin  = 600000,
            .voltageStep = 12500,
            .voltageMax  = 1400000,
        };

        Handle handle = GetPcvHandle();
        if (handle == INVALID_HANDLE) {
            fileUtils::LogLine("[dvfs] Invalid handle!");
            return;
        }

        MemoryInfo memoryInfo = {};
        u64 address = 0;
        u32 pageInfo = 0;
        constexpr u32 PageSize = 0x1000;
        u8 buffer[PageSize];

        /* Loop until failure. */
        while (true) {
            /* Find pcv heap. */
            while (true) {
                Result resultProcessMemory = svcQueryDebugProcessMemory(&memoryInfo, &pageInfo, handle, address);
                address = memoryInfo.addr + memoryInfo.size;

                if (R_FAILED(resultProcessMemory) || !address) {
                    svcCloseHandle(handle);
                    fileUtils::LogLine("[dvfs] Failed to get process data. %u", R_DESCRIPTION(resultProcessMemory));
                    handle = INVALID_HANDLE;
                    return;
                }

                if (memoryInfo.size && (memoryInfo.perm & 3) == 3 && static_cast<char>(memoryInfo.type) == 0x4) {
                    /* Found valid memory. */
                    break;
                }
            }

            for (u64 base = 0; base < memoryInfo.size; base += PageSize) {
                u32 memorySize = std::min(memoryInfo.size, static_cast<u64>(PageSize));
                if (R_FAILED(svcReadDebugProcessMemory(buffer, handle, base + memoryInfo.addr, memorySize))) {
                    break;
                }

                u8 *resultFindReg = static_cast<u8 *>(memmem_impl(buffer, sizeof(buffer), &reg, sizeof(reg)));
                u32 index = resultFindReg - buffer;

                if (!resultFindReg) {
                    continue;
                }

                /* Assuming mariko. */
                constexpr u32 GpuVoltageTableOffset = 312;
                u32 first_entry = 0;
                std::memcpy(&first_entry, &buffer[index + GpuVoltageTableOffset], sizeof(first_entry));
                // Accept any valid GPU voltage (400–1500 mV) as the table anchor.
                // Stock tables start at 800 mV; custom UV tables may start at 810 mV
                // or any other KIP-configured vmax. Validation below rejects false
                // positives where the signature matches but offset 312 is not a voltage.
                if (first_entry >= 400 && first_entry <= 1500) {
                    std::memcpy(voltData.voltTable, &buffer[index + GpuVoltageTableOffset], sizeof(voltData.voltTable));

                    // Validate: every nonzero entry must be a plausible GPU voltage (mV).
                    // PCV layout has shifted on some firmwares, so offset 312 may land on
                    // a pointer array whose first u32 *coincidentally* matches vmax. The
                    // bogus entries that follow are heap pointers (>2 billion). Reject
                    // the cache outright in that case — writing it back via PcvHijack
                    // would clobber unrelated PCV data and cause PCV to abort (2162-0002).
                    bool valid = true;
                    for (std::size_t i = 0; valid && i < std::size(voltData.voltTable); ++i) {
                        for (std::size_t j = 0; j < std::size(voltData.voltTable[i]); ++j) {
                            const u32 v = voltData.voltTable[i][j];
                            if (v != 0 && (v < 400 || v > 1500)) {
                                valid = false;
                                break;
                            }
                        }
                    }

                    if (valid) {
                        voltData.voltTableAddress = base + memoryInfo.addr + GpuVoltageTableOffset + index;
                    } else {
                        std::memset(voltData.voltTable, 0, sizeof(voltData.voltTable));
                        voltData.voltTableAddress = 0;
                        fileUtils::LogLine("[dvfs] gpu volt table FAILED validation — PCV layout mismatch, hijack disabled");
                    }
                }

                constexpr u32 CpuVoltageTableOffset = 0xB8;
                std::memcpy(cpuVoltTable, &buffer[index + CpuVoltageTableOffset], sizeof(cpuVoltTable)); // TODO: verify the CPU table

                svcCloseHandle(handle);
                handle = INVALID_HANDLE;

#ifdef ENABLE_LOGGING
                for(int i = 0; i < (int)std::size(cpuVoltTable); ++i) {
                    fileUtils::LogLine("[dvfs] cpu volt %d: %u mV", i, cpuVoltTable[i]);
                }

                fileUtils::LogLine("[dvfs] voltTableAddress: 0x%lx", voltData.voltTableAddress);
                // Fixed loop: voltTable is u32[6][32], must use [i][j] to get actual values
                int gpuVoltIdx = 0;
                for (std::size_t i = 0; i < std::size(voltData.voltTable); ++i) {
                    for (std::size_t j = 0; j < std::size(voltData.voltTable[i]); ++j) {
                        if (voltData.voltTable[i][j] != 0) {
                            fileUtils::LogLine("[dvfs] gpu volt[%d][%d]=%u: %u mV", (int)i, (int)j, gpuVoltIdx, voltData.voltTable[i][j]);
                        }
                        gpuVoltIdx++;
                    }
                }
#endif
                return;
            }
        }

        svcCloseHandle(handle);
        handle = INVALID_HANDLE;
        return;
    }

    void PcvHijackGpuVolts(u32 vmin) {
        // If CacheGpuVoltTable rejected the scan (bad PCV layout for this firmware)
        // or it never ran, do not attempt the hijack. Writing to address 0 in PCV's
        // process memory, or writing garbage to a valid address, will crash PCV.
        if (voltData.voltTableAddress == 0) {
            fileUtils::LogLine("[dvfs] PcvHijackGpuVolts(%u): SKIP — no valid voltTableAddress", vmin);
            return;
        }

        if (voltData.ramVmin == vmin) {
            fileUtils::LogLine("[dvfs] PcvHijackGpuVolts(%u): SKIP — already at this vmin", vmin);
            return;
        }

        fileUtils::LogLine("[dvfs] PcvHijackGpuVolts(%u): writing to 0x%lx", vmin, voltData.voltTableAddress);

        u32 table[192];
        static_assert(sizeof(table) == sizeof(voltData.voltTable), "Invalid gpu voltage table size!");
        std::memcpy(table, voltData.voltTable, sizeof(voltData.voltTable));

        for (u32 i = 0; i < std::size(table); ++i) {
            if (table[i] && table[i] <= vmin) {
                table[i] = vmin;
            }
        }

        Handle handle = GetPcvHandle();
        if (handle == INVALID_HANDLE) {
            fileUtils::LogLine("Invalid handle!");
            return;
        }

        Result rc = svcWriteDebugProcessMemory(handle, table, voltData.voltTableAddress, sizeof(table));

        if (R_SUCCEEDED(rc)) {
            voltData.ramVmin = vmin;
        }

        svcCloseHandle(handle);
        fileUtils::LogLine("[dvfs] voltage set to %u mV", vmin);
    }

    // Applies max(original[i], dvfsFloor + offsetMv) to every valid entry in the
    // GPU voltage table and writes the result to PCV's live memory.
    // - offsetMv shifts the floor (negative = lower floor = less forced raise).
    //   Natural voltages above the adjusted floor are NEVER modified by the offset.
    // - dvfsFloor is the RAM OC stability minimum — only clamps upward, never applied at
    //   stock RAM speeds (pass 0 when MEM is at or below the DVFS threshold)
    // PcvHijackGpuVolts(0) is still used by DVFSReset/hasChanged to restore the original table.
    void SyncGpuVoltTable(s32 offsetMv, u32 dvfsFloor) {
        if (voltData.voltTableAddress == 0) {
            fileUtils::LogLine("[dvfs] SyncGpuVoltTable: SKIP — no valid voltTableAddress");
            return;
        }

        // adjustedFloor = floor + offset; clamp to [0, 1000].
        // If dvfsFloor is 0 (stock RAM, no floor), adjustedFloor stays 0 and the
        // offset has no effect — matching Scenario A in the DVFS table.
        s32 adjustedFloor = 0;
        if (dvfsFloor > 0) {
            adjustedFloor = std::max(0, std::min(1000, (s32)dvfsFloor + offsetMv));
        }

        fileUtils::LogLine("[dvfs] SyncGpuVoltTable: offset=%d, floor=%u, adjFloor=%d, writing to 0x%lx",
            offsetMv, dvfsFloor, adjustedFloor, voltData.voltTableAddress);

        u32 table[192];
        static_assert(sizeof(table) == sizeof(voltData.voltTable), "Invalid gpu voltage table size!");
        std::memcpy(table, voltData.voltTable, sizeof(voltData.voltTable));

        for (u32 i = 0; i < std::size(table); ++i) {
            if (table[i] == 0)
                continue;
            // Natural voltage is never lowered — only raised to the adjusted floor
            // when the floor exceeds it (RAM OC stability requirement).
            s32 v = (s32)table[i];
            if (adjustedFloor > 0 && v < adjustedFloor)
                v = adjustedFloor;
            table[i] = (u32)v;
        }

        Handle handle = GetPcvHandle();
        if (handle == INVALID_HANDLE) {
            fileUtils::LogLine("Invalid handle!");
            return;
        }

        Result rc = svcWriteDebugProcessMemory(handle, table, voltData.voltTableAddress, sizeof(table));

        if (R_SUCCEEDED(rc)) {
            // Use UINT32_MAX as the sentinel so PcvHijackGpuVolts(0) in DVFSReset
            // never falsely early-exits (ramVmin==0 would match vmin=0 and skip restore).
            voltData.ramVmin = UINT32_MAX;
        }

        svcCloseHandle(handle);
        fileUtils::LogLine("[dvfs] SyncGpuVoltTable: done");
    }

    u32 GetMinimumGpuVmin(u32 freqMhz, u32 bracket) {
        if (GetSocType() == HocClkSocType_Erista) {
            // Erista RAM-OC GPU-voltage DVFS table - ported verbatim from
            // hoc-clk's tested reference values. Each entry maps a RAM frequency
            // (MHz) to the GPU vmin floor (mV) required for stability at that RAM
            // clock. bracket 0 = weakest GPU speedo (needs the most voltage),
            // bracket 3 = strongest (needs the least). The floor only ever raises
            // GPU voltage (via SyncGpuVoltTable), never lowers it.
            struct DvfsEntry {
                u32 freq;
                u32 volt;
            };
            static const DvfsEntry eristaRamTable[][19] = {
                { { 1733, 725 }, { 1800, 730 }, { 1866, 735 }, { 1920, 740 }, { 1958, 745 },
                  { 1996, 750 }, { 2035, 755 }, { 2073, 760 }, { 2112, 765 }, { 2131, 770 },
                  { 2150, 775 }, { 2169, 780 }, { 2188, 785 }, { 2227, 790 }, { 2265, 795 },
                  { 2304, 800 }, { 2342, 805 }, { 2380, 810 }, { 2400, 815 } },  // Bracket 0
                { { 1733, 715 }, { 1800, 720 }, { 1866, 725 }, { 1920, 730 }, { 1958, 735 },
                  { 1996, 740 }, { 2035, 745 }, { 2073, 750 }, { 2112, 755 }, { 2131, 760 },
                  { 2150, 765 }, { 2169, 770 }, { 2188, 775 }, { 2227, 780 }, { 2265, 785 },
                  { 2304, 790 }, { 2342, 795 }, { 2380, 800 }, { 2400, 805 } },  // Bracket 1
                { { 1733, 705 }, { 1800, 710 }, { 1866, 715 }, { 1920, 720 }, { 1958, 725 },
                  { 1996, 730 }, { 2035, 735 }, { 2073, 740 }, { 2112, 745 }, { 2131, 750 },
                  { 2150, 755 }, { 2169, 760 }, { 2188, 765 }, { 2227, 770 }, { 2265, 775 },
                  { 2304, 780 }, { 2342, 785 }, { 2380, 790 }, { 2400, 795 } },  // Bracket 2
                { { 1733, 695 }, { 1800, 700 }, { 1866, 705 }, { 1920, 710 }, { 1958, 715 },
                  { 1996, 720 }, { 2035, 725 }, { 2073, 730 }, { 2112, 735 }, { 2131, 740 },
                  { 2150, 745 }, { 2169, 750 }, { 2188, 755 }, { 2227, 760 }, { 2265, 765 },
                  { 2304, 770 }, { 2342, 775 }, { 2380, 780 }, { 2400, 785 } },  // Bracket 3
            };

            if (freqMhz <= 1600) return 0;  // DVFS only engages above stock RAM clock
            if (bracket >= std::size(eristaRamTable)) bracket = 0;

            const auto &entries = eristaRamTable[bracket];
            u32 baseVolt = entries[std::size(entries) - 1].volt;
            for (const auto &entry : entries) {
                if (freqMhz <= entry.freq) {
                    baseVolt = entry.volt;
                    break;
                }
            }
            return baseVolt;
        }

        // Mariko (unchanged)
        static const u32 ramTable[][22] = {
            { 2133, 2200, 2266, 2300, 2366, 2400, 2433, 2466, 2533, 2566, 2600, 2633, 2700, 2733, 2766, 2833, 2866, 2900, 2933, 3033, 3066, 3100, },
            { 2300, 2366, 2433, 2466, 2533, 2566, 2633, 2700, 2733, 2800, 2833, 2900, 2933, 2966, 3033, 3066, 3100, 3133, 3166, 3200, 3233, 3266, },
            { 2433, 2466, 2533, 2566, 2600, 2666, 2766, 2800, 2833, 2866, 2933, 2966, 3033, 3066, 3100, 3133, 3166, 3200, 3233, 3300, 3333, 3366, },
            { 2500, 2533, 2600, 2633, 2666, 2733, 2800, 2866, 2900, 2966, 3033, 3100, 3166, 3200, 3233, 3266, 3300, 3333, 3366, 3400, 3400, 3400, },
        };

        static const u32 gpuVoltArray[] = { 590, 600, 610, 620, 630, 640, 650, 660, 670, 680, 690, 700, 710, 720, 730, 740, 750, 760, 770, 780, 790, 800, };

        if (freqMhz <= 1600) return 0;
        if (bracket >= std::size(ramTable)) bracket = 0;

        u32 bracketStart = ramTable[bracket][0];
        
    
        u32 rampStartVolt = (bracket == 0) ? 535 : 525;
        u32 rampSpan = 590 - rampStartVolt; 


        if (freqMhz >= 1633 && freqMhz < bracketStart) {
            u32 raw = rampStartVolt + ((freqMhz - 1633) * rampSpan) / (bracketStart - 1633);
            u32 volt = ((raw + 2) / 5) * 5;
            if (volt < rampStartVolt) volt = rampStartVolt;
            if (volt > 590) volt = 590;
            return volt;
        }


        u32 baseVolt = gpuVoltArray[std::size(gpuVoltArray) - 1];
        for (u32 i = 0; i < std::size(gpuVoltArray); ++i) {
            if (freqMhz <= ramTable[bracket][i]) {
                baseVolt = gpuVoltArray[i];
                break;
            }
        }

        return baseVolt;
    }

    /* ------------------------------------------------------------------------------------
     * CPU RAM-OC DVFS (Mariko), ported from upstream hoc-clk (board_volt.cpp, Nov 2026).
     * A RAM overclock needs a higher CPU minimum voltage: below it the console can hang
     * under load (e.g. a large GPU clock jump in game with the CPU at a low clock). The
     * CL-DVFS LUT (index -> PMIC code) is floored to GetMinimumCpuVmin: the entries below
     * are raised, the now duplicate low entries stripped and the gaps re-filled by
     * interpolation, so the DFLL keeps its resolution. Restored from the copy taken at init.
     * ----------------------------------------------------------------------------------*/
    namespace {
        constexpr u32 CL_DVFS_LUT_TABLE_0 = 0x200;
        constexpr u32 MaxLutSize = 64;      // 64 with the HOC KIP's LUT patch, else 33
        constexpr u32 PmicVmin   = 250;     // MAX77812: 250 mV + 5 mV per code
        constexpr u32 PmicStep   = 5;
        u32 LutSize = 33;
        constexpr u32 NoMinIdx = 0xFF;

        struct {
            volatile u32 *lut = nullptr;
            u32 table[MaxLutSize] = {};     // LUT as PCV wrote it
            u32 applied[MaxLutSize] = {};   // LUT as last floored (checked after wake)
            u32 lastVmin = 0;
            u32 ourMinIdx = NoMinIdx;       // OUTPUT_CFG.min as we last wrote it (NoMinIdx: PCV's)
            u32 pcvMinCode = 0;             // PCV's minimum (a code of its LUT) when we wrote it
            bool initialized = false;
        } cpuLut;

        void CopyLut(volatile u32 *dst, const volatile u32 *src, u32 count) {
            for (u32 i = 0; i < count; ++i)
                dst[i] = src[i];
            __asm__ volatile("dsb sy" ::: "memory");
        }

        u32 GetLutCode(u32 mv) {
            return mv <= PmicVmin ? 0 : (mv - PmicVmin) / PmicStep;
        }

        u32 GetCpuSpeedoBracket() {
            const u16 speedo = GetFuseData()->cpuSpeedo;
            if (speedo >= 1751 && speedo <= 1800) return 0;
            if (speedo >= 1701 && speedo <= 1750) return 1;
            if (speedo >= 1651 && speedo <= 1700) return 2;
            if (speedo >= 1601 && speedo <= 1650) return 3;
            if (speedo >= 1551 && speedo <= 1600) return 4;
            if (speedo >= 1501 && speedo <= 1550) return 5;
            return 6;   // 1451-1500 and anything else: the most voltage
        }

        // The DFLL only moves the voltage on a frequency request: a high one (capped by PCV)
        // for 5 ms, then back.
        void UnstuckFreqWar() {
            const u32 hz = GetHz(HocClkModule_CPU);
            SetHz(HocClkModule_CPU, 1963000000);
            svcSleepThread(5'000'000);
            SetHz(HocClkModule_CPU, hz);
        }

        u32 CurrentMinIndex() {
            return (*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_OUTPUT_CFG_0) >> 8) & 0x3F;
        }

        // The minimum PCV wants, as a code of its own LUT. PCV applies its low / high CPU vmin
        // as the LUT index in CL_DVFS_OUTPUT_CFG.min (not in the LUT), and always as an index of
        // its own LUT, also while ours is in place (seen: index 10 is 735 mV in PCV's LUT, 770 mV
        // in the floored one). So an index PCV wrote is read in PCV's LUT (cpuLut.table), and
        // an index we wrote stands for the minimum PCV had when we wrote it.
        // Before 2.6.1.3 the minimum kept was read from the LUT in place, so on the way back to
        // stock RAM our own floor was kept as PCV's minimum: e.g. 620 mV (index 2 of PCV's LUT)
        // instead of PCV's 580 mV, the CPU at 1134 MHz on 1020 set (pinned at that minimum, the
        // DVCO runs faster); or 645 mV, with no such entry, so 655 mV. Until PCV's next switch.
        u32 PcvMinCode() {
            const u32 idx = CurrentMinIndex();
            if (cpuLut.ourMinIdx != NoMinIdx && idx == cpuLut.ourMinIdx)
                return cpuLut.pcvMinCode;
            return cpuLut.table[idx < LutSize ? idx : LutSize - 1] & 0xFF;
        }

        // After a LUT rewrite: the LUT min index set to the first entry at or above pcvCode,
        // PCV's minimum (a wake raises it, e.g. 805 mV), so the minimum is the one PCV wants,
        // or the floor where that is higher. Remembered as ours (see PcvMinCode).
        void AdjustMinLutIndex(u32 pcvCode) {
            u32 minIndex = LutSize - 1;
            u32 bestCode = 0xFFFFFFFF;
            for (u32 i = 0; i < LutSize; ++i) {
                const u32 code = cpuLut.lut[i] & 0xFF;
                if (code == pcvCode) {
                    minIndex = i;
                    break;
                }
                if (code > pcvCode && code < bestCode) {
                    bestCode = code;
                    minIndex = i;
                }
            }
            if (minIndex > 31)
                minIndex = 31;

            volatile u32 *reg = reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_OUTPUT_CFG_0);
            *reg = (*reg & ~(0x3Fu << 8)) | (minIndex << 8);   // OUTPUT_CFG.min (bits 8-13)
            static_cast<void>(*reg);
            cpuLut.ourMinIdx = minIndex;
            cpuLut.pcvMinCode = pcvCode;
        }

        void RestoreCpuLut() {
            const u32 pcvCode = PcvMinCode();
            cpuLut.lastVmin = 0;
            CopyLut(cpuLut.lut, cpuLut.table, LutSize);
            AdjustMinLutIndex(pcvCode);      // PCV's own index again (its LUT is back)
            cpuLut.ourMinIdx = NoMinIdx;     // PCV's from here on
            UnstuckFreqWar();
        }

        u32 FloorLutTable(u32 *lut, u32 minCode) {
            u32 floored = 0;
            while (floored < LutSize && lut[floored] < minCode)
                lut[floored++] = minCode;
            return floored;
        }

        u32 StripRedundantLutEntries(u32 *lut, u32 redundant) {
            const u32 count = LutSize - redundant;
            std::memmove(lut, lut + redundant, sizeof(u32) * count);
            return count;
        }

        // Splits the largest steps (midpoint) until the table is full again
        u32 SplitAndInterpolateDeltas(u32 *lut, u32 validCount) {
            while (validCount < LutSize) {
                u32 biggestDelta = 0;
                u32 upperIdx = 0;
                for (u32 i = 0; i + 1 < validCount; ++i) {
                    const u32 delta = lut[i + 1] - lut[i];
                    if (delta > biggestDelta) {
                        biggestDelta = delta;
                        upperIdx = i + 1;
                    }
                }
                if (biggestDelta < 2)
                    break;
                const u32 mid = lut[upperIdx - 1] + (lut[upperIdx] - lut[upperIdx - 1]) / 2;
                std::memmove(lut + upperIdx + 1, lut + upperIdx, (validCount - upperIdx) * sizeof(u32));
                lut[upperIdx] = mid;
                ++validCount;
            }
            return validCount;
        }

        void PadLutTail(u32 *lut, u32 validCount) {
            if (!validCount)
                return;
            for (u32 i = validCount; i < LutSize; ++i)
                lut[i] = lut[validCount - 1];
        }
    }

    // Mariko only. The LUT size follows CL_DVFS_OUTPUT_CFG.max (63 with the HOC KIP's
    // 64-entry LUT, 32 or below with stock PCV's 33).
    void InitializeCpuLut() {
        if (GetSocType() != HocClkSocType_Mariko || !cldvfs)
            return;

        const u32 cfg = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_OUTPUT_CFG_0);
        const u32 maxIndex = (cfg >> 16) & 0x3F;   // OUTPUT_CFG.max (bits 16-21)
        LutSize = maxIndex + 1 > 33 ? maxIndex + 1 : 33;
        if (LutSize > MaxLutSize)
            LutSize = MaxLutSize;

        cpuLut.lut = reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_LUT_TABLE_0);
        CopyLut(cpuLut.table, cpuLut.lut, LutSize);
        cpuLut.initialized = true;

        fileUtils::LogLine("[dvfs] CPU LUT: %u entries, %u-%u mV, OUTPUT_CFG 0x%08x, CPU speedo %u (bracket %u)",
            LutSize, cpuLut.table[0] * PmicStep + PmicVmin, cpuLut.table[LutSize - 1] * PmicStep + PmicVmin, cfg,
            GetFuseData()->cpuSpeedo, GetCpuSpeedoBracket());
    }

    // Minimum CPU voltage for a RAM clock (upstream's table by CPU speedo bracket). 0 at or
    // below 1600 MHz (stock RAM: no floor).
    u32 GetMinimumCpuVmin(u32 freqMhz) {
        struct CpuVminEntry {
            u32 freq;
            u32 volt;
        };
        static const CpuVminEntry cpuVminRamTable[7][12] = {
            { {1866, 550}, {1996, 560}, {2133, 570}, {2400, 580}, {2533, 590}, {2666, 600}, {2800, 610}, {2933, 620}, {3066, 630}, {3200, 640}, {3333, 660}, {3466, 680} },  // Bracket 0 (Speedo 1751-1800)
            { {1866, 555}, {1996, 565}, {2133, 575}, {2400, 585}, {2533, 595}, {2666, 605}, {2800, 615}, {2933, 625}, {3066, 635}, {3200, 645}, {3333, 665}, {3466, 685} },  // Bracket 1 (Speedo 1701-1750)
            { {1866, 560}, {1996, 570}, {2133, 580}, {2400, 590}, {2533, 600}, {2666, 610}, {2800, 620}, {2933, 630}, {3066, 640}, {3200, 650}, {3333, 670}, {3466, 690} },  // Bracket 2 (Speedo 1651-1700)
            { {1866, 565}, {1996, 575}, {2133, 585}, {2400, 595}, {2533, 605}, {2666, 615}, {2800, 625}, {2933, 635}, {3066, 645}, {3200, 655}, {3333, 675}, {3466, 695} },  // Bracket 3 (Speedo 1601-1650)
            { {1866, 570}, {1996, 580}, {2133, 590}, {2400, 600}, {2533, 610}, {2666, 620}, {2800, 630}, {2933, 640}, {3066, 650}, {3200, 660}, {3333, 680}, {3466, 700} },  // Bracket 4 (Speedo 1551-1600)
            { {1866, 575}, {1996, 585}, {2133, 595}, {2400, 605}, {2533, 615}, {2666, 625}, {2800, 635}, {2933, 645}, {3066, 655}, {3200, 665}, {3333, 685}, {3466, 705} },  // Bracket 5 (Speedo 1501-1550)
            { {1866, 580}, {1996, 590}, {2133, 600}, {2400, 610}, {2533, 620}, {2666, 630}, {2800, 640}, {2933, 650}, {3066, 660}, {3200, 670}, {3333, 690}, {3466, 710} },  // Bracket 6 (Speedo 1451-1500)
        };

        if (freqMhz <= 1600)
            return 0;

        const auto &entries = cpuVminRamTable[GetCpuSpeedoBracket()];
        u32 volt = entries[std::size(entries) - 1].volt;
        for (const auto &entry : entries) {
            if (freqMhz <= entry.freq) {
                volt = entry.volt;
                break;
            }
        }
        return volt;
    }

    // Floors the CPU LUT to vmin (mV); 0 restores PCV's LUT. Skipped when vmin is already
    // applied, unless forced.
    void ApplyCpuMinVolt(u32 vmin, bool force) {
        if (!cpuLut.initialized)
            return;
        if (!force && vmin == cpuLut.lastVmin)
            return;

        fileUtils::LogLine("[dvfs] CPU vmin %u mV%s", vmin, force ? " (forced)" : "");

        if (vmin == 0) {
            RestoreCpuLut();
            return;
        }

        u32 tmpLut[MaxLutSize];
        std::memcpy(tmpLut, cpuLut.table, sizeof(tmpLut));

        const u32 minCode = std::min(GetLutCode(vmin), tmpLut[LutSize - 1]);
        const u32 floored = FloorLutTable(tmpLut, minCode);
        if (floored == 0) {   // the whole LUT is already at or above vmin: PCV's LUT as is
            if (cpuLut.lastVmin)
                RestoreCpuLut();
            std::memcpy(cpuLut.applied, cpuLut.table, sizeof(cpuLut.applied));
            cpuLut.ourMinIdx = NoMinIdx;
            cpuLut.lastVmin = vmin;
            return;
        }

        u32 redundant = floored - 1;
        if (floored < LutSize && tmpLut[floored] == minCode)
            redundant = floored;

        u32 valid = StripRedundantLutEntries(tmpLut, redundant);
        valid = SplitAndInterpolateDeltas(tmpLut, valid);
        PadLutTail(tmpLut, valid);

        const u32 pcvCode = PcvMinCode();
        CopyLut(cpuLut.lut, tmpLut, LutSize);
        std::memcpy(cpuLut.applied, tmpLut, sizeof(cpuLut.applied));
        AdjustMinLutIndex(pcvCode);
        UnstuckFreqWar();
        cpuLut.lastVmin = vmin;
    }

    // Mariko: the CPU voltage the DFLL last sent to its regulator (I2C_STS.last, a LUT index),
    // in uV. 0 when the DFLL isn't in charge (not closed loop) or the LUT isn't known.
    static u32 CpuDfllVoltageUv() {
        if (!cldvfs || !cpuLut.initialized)
            return 0;
        if ((*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_CTRL_0) & 0x3) != 2)
            return 0;
        const u32 idx = (*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_I2C_STS_0) >> 1) & 0x7F;
        if (idx >= LutSize)
            return 0;
        return ((cpuLut.lut[idx] & 0xFF) * PmicStep + PmicVmin) * 1000;
    }

    // The DFLL writes its regulator only when its output (LUT index) changes. Pinned at the
    // LUT min, as on a low clock that needs no more than vmin (e.g. 1785 MHz, where PCV's high
    // vmin applies on the Extreme table), it doesn't write again, so a write lost or garbled
    // there is never corrected: the regulator stays at an older, higher voltage, the DVCO runs
    // fast on it, and the DFLL can't go any lower to pull it back. Seen: 760 mV sent, 900 mV on
    // the rail, 1785 MHz set, 2120 MHz measured, for minutes, with the CPU voltage shown (from
    // the DFLL) unchanged. Asking for a higher clock doesn't help either: the DVCO is already
    // above that target too, so the DFLL stays at the min.
    // Here the LUT min index is raised by one for 1 ms and put back, so the DFLL steps up and
    // back down to the min: two new writes, the last one at the min. Only ever above the min.
    // True when done (the DFLL in closed loop and pinned at the min).
    static bool RewriteCpuRegulatorAtMin() {
        if (!cldvfs || !cpuLut.initialized)
            return false;
        if ((*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_CTRL_0) & 0x3) != 2)
            return false;   // not closed loop
        volatile u32 *reg = reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_OUTPUT_CFG_0);
        const u32 cfg     = *reg;
        const u32 minIdx  = (cfg >> 8) & 0x3F;
        const u32 maxIdx  = (cfg >> 16) & 0x3F;
        const u32 lastIdx = (*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_I2C_STS_0) >> 1) & 0x7F;
        if (lastIdx != minIdx || minIdx >= maxIdx || minIdx + 1 >= LutSize)
            return false;   // not pinned at the min: the DFLL still writes on its own

        // Pinned at the min, the CPU also runs above its set clock when the min is above what
        // PCV calibrated the DVCO for (the CPU RAM-OC floor on a LUT that starts lower, e.g.
        // 620 mV floor on 580 mV: 1020 MHz set, ~1135 measured). Then the regulator is right
        // and there is nothing to write: checked with one read of it, only here (a suspected
        // stuck clock, at most every 3 s). A failed read (0) goes on with the write.
        const u32 sentMv = (cpuLut.lut[minIdx] & 0xFF) * PmicStep + PmicVmin;
        const u32 railMv = I2c_BuckConverter_GetUvOut(&I2c_Mariko_CPU) / 1000;
        if (railMv > 250 && railMv <= sentMv + 10)
            return true;    // the regulator has the DFLL's voltage: not a lost write

        constexpr u32 MinMask = 0x3Fu << 8;   // OUTPUT_CFG.min (bits 8-13)
        *reg = (cfg & ~MinMask) | ((minIdx + 1) << 8);
        static_cast<void>(*reg);
        svcSleepThread(1'000'000);

        // The min put back, unless PCV wrote OUTPUT_CFG in the meantime (a clock change): then
        // PCV's value stays
        const u32 now = *reg;
        if ((now & ~MinMask) == (cfg & ~MinMask) && ((now >> 8) & 0x3F) == minIdx + 1) {
            *reg = (now & ~MinMask) | (minIdx << 8);
            static_cast<void>(*reg);
        }
        svcSleepThread(1'000'000);

        fileUtils::LogLine("[dvfs] CPU regulator written again: DFLL at LUT min %u (%u mV)", minIdx,
            (cpuLut.lut[minIdx] & 0xFF) * PmicStep + PmicVmin);
        return true;
    }

    // Mariko: the DFLL in closed loop with its last regulator write at the LUT min index.
    bool CpuDfllAtLutMin() {
        if (!cldvfs || !cpuLut.initialized)
            return false;
        if ((*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_CTRL_0) & 0x3) != 2)
            return false;
        const u32 lastIdx = (*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_I2C_STS_0) >> 1) & 0x7F;
        return lastIdx == CurrentMinIndex();
    }

    // The CPU clock stuck away from its set clock. DFLL pinned at the LUT min: the regulator
    // written again (above). Otherwise the clock is asked for again (a high one for 5 ms, then
    // it): the DFLL takes PCV's request again, as after a LUT rewrite.
    void RequestCpuClockAgain() {
        if (RewriteCpuRegulatorAtMin())
            return;
        UnstuckFreqWar();
    }

    // The DFLL's oscillator (DVCO) against its own target: +1 more than 15% above it, -1 more
    // than 15% below, 0 on target or not known. Only while the CPU runs from it (closed loop,
    // and the measured clock is the DVCO through its scaler): so the CPU being slowed down
    // elsewhere (throttling) is never taken for it.
    // FREQ_REQ: bits 0-6 the DVCO target in 25.5 MHz (51 MHz ref / 2), bit 7 valid, bits 8-15
    // the scaler ((s + 1) / 256). MONITOR_DATA: bits 0-15 the DVCO in 12.75 MHz (ref / 4).
    int CpuDfllOffTarget(u32 realHz) {
        if (!cldvfs || !realHz)
            return 0;
        const u32 ctrl    = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_CTRL_0);
        const u32 freqReq = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_FREQ_REQ_0);
        const u32 monitor = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_MONITOR_DATA_0);
        if ((ctrl & 0x3) != 2 || !(freqReq & 0x80))
            return 0;   // not closed loop, or no request
        const u64 targetHz = static_cast<u64>(freqReq & 0x7F) * 25'500'000ULL;
        const u64 dvcoHz   = static_cast<u64>(monitor & 0xFFFF) * 12'750'000ULL;
        if (!targetHz || dvcoHz < 200'000'000ULL || dvcoHz > 4'000'000'000ULL)
            return 0;   // no plausible reading
        // The CPU on the DFLL: the measured clock within 10% of the DVCO through the scaler
        const u64 outHz = dvcoHz * (((freqReq >> 8) & 0xFF) + 1) / 256;
        if (static_cast<u64>(realHz) * 100 < outHz * 90 || static_cast<u64>(realHz) * 100 > outHz * 110)
            return 0;
        if (dvcoHz * 100 > targetHz * 115) return 1;
        if (dvcoHz * 100 < targetHz * 85)  return -1;
        return 0;
    }

#ifdef ENABLE_LOGGING
    // Logging builds: CPU running well below the requested clock. Dump the CL-DVFS
    // state and the soctherm / CAR throttle registers to tell throttling from DFLL issues.
    void LogCpuClockState(u32 requestedMhz, u32 realMhz) {
        u32 ctrl = 0, freqReq = 0, outCfg = 0, outForce = 0, monitor = 0;
        if (cldvfs) {
            ctrl     = *reinterpret_cast<volatile u32 *>(cldvfs + 0x00);   // CTRL (mode)
            freqReq  = *reinterpret_cast<volatile u32 *>(cldvfs + 0x14);   // FREQ_REQ
            outCfg   = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_OUTPUT_CFG_0);
            outForce = *reinterpret_cast<volatile u32 *>(cldvfs + 0x24);   // OUTPUT_FORCE
            monitor  = *reinterpret_cast<volatile u32 *>(cldvfs + 0x2C);   // MONITOR_DATA
        }
        u32 pskip, throt, ocIntr, burst, superDiv;
        soctherm::ReadCpuThrottleRegs(pskip, throt, ocIntr, burst, superDiv);
        fileUtils::LogLine("[dvfs] CPU %u MHz real vs %u requested: dfll ctrl 0x%x freq_req 0x%08x out_cfg 0x%08x force 0x%08x mon 0x%08x",
            realMhz, requestedMhz, ctrl, freqReq, outCfg, outForce, monitor);
        // The voltage the DFLL last sent to the regulator (I2C_STS.last, a LUT index) against
        // what the regulator reports: a write lost on the power I2C bus shows as the two apart
        if (cldvfs) {
            const u32 i2cSts  = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_I2C_STS_0);
            const u32 intrSts = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_INTR_STS_0);
            const u32 i2cCfg  = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_I2C_CFG_0);
            const u32 lastIdx = (i2cSts >> 1) & 0x7F;
            const u32 lastMv  = cpuLut.initialized && lastIdx < LutSize
                              ? (cpuLut.lut[lastIdx] & 0xFF) * PmicStep + PmicVmin : 0;
            fileUtils::LogLine("[dvfs] CPU volt: dfll last sent index %u (%u mV), regulator %u mV; i2c_sts 0x%08x intr 0x%08x i2c_cfg 0x%08x",
                lastIdx, lastMv,
                GetSocType() == HocClkSocType_Mariko ? I2c_BuckConverter_GetUvOut(&I2c_Mariko_CPU) / 1000 : GetVoltage(HocClkVoltage_CPU) / 1000,
                i2cSts, intrSts, i2cCfg);
            // The rest of the DFLL set-up: tune (CPU UV), monitor mode, LUT floor / ceiling
            const u32 tune0   = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_TUNE0_0);
            const u32 tune1   = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_TUNE1_0);
            const u32 monCtrl = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_MONITOR_CTRL_0);
            const u32 minIdx  = (outCfg >> 8) & 0x3F, maxIdx = (outCfg >> 16) & 0x3F;
            fileUtils::LogLine("[dvfs] CPU dfll: tune 0x%08x 0x%08x mon_ctrl 0x%x lut min %u (%u mV) max %u (%u mV), floor %u mV, dvco %u MHz target %u MHz",
                tune0, tune1, monCtrl,
                minIdx, cpuLut.initialized && minIdx < LutSize ? (cpuLut.lut[minIdx] & 0xFF) * PmicStep + PmicVmin : 0,
                maxIdx, cpuLut.initialized && maxIdx < LutSize ? (cpuLut.lut[maxIdx] & 0xFF) * PmicStep + PmicVmin : 0,
                cpuLut.lastVmin, (monitor & 0xFFFF) * 1275 / 100, (freqReq & 0x7F) * 255 / 10);
        }
        fileUtils::LogLine("[dvfs] throttle: pskip 0x%08x throt 0x%08x oc 0x%08x burst 0x%08x super_div 0x%08x",
            pskip, throt, ocIntr, burst, superDiv);
    }
#endif

    // CPU clock above its set clock while the floor holds the DFLL at a raised minimum.
    // For a clock below what the DVCO (the DFLL's oscillator) does at the minimum voltage,
    // PCV runs the DVCO at its target and skips cycles to bring the output down: FREQ_REQ
    // scale, output = DVCO * (scale + 1) / 256. PCV works the scale out for the DVCO at its
    // own minimum. With the floor the DFLL sits at a higher minimum, the DVCO runs faster
    // there, and so does the CPU (seen: 580 mV LUT, 620 mV floor, 1020 MHz set, ~1135 MHz).
    // Here the scale is lowered so the output is the clock PCV asked for, only while the DFLL
    // is pinned at a minimum the floor raised. Only ever lower than PCV's scale: a lower clock
    // at the same voltage. The DFLL's control loop follows the DVCO target, which is never
    // changed, so the voltage is untouched. PCV's scale is put back when that no longer holds,
    // and PCV writes its own on every clock change, which is taken as the new base.
    // A few MMIO reads a tick; a write only when the scale moves by 5 or more (~2%: the DVCO
    // reading is in 12.75 MHz steps).
    static void TrimCpuDfllScale() {
        static u32 s_written  = 0;      // FREQ_REQ as we last wrote it (0: PCV's in place)
        static u32 s_pcvScale = 0xFF;   // the scale PCV wrote
        if (!cldvfs || !cpuLut.initialized)
            return;
        if (!cpuLut.lastVmin && !s_written)
            return;                     // no floor and nothing of ours in place: not touched
        const u32 ctrl = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_CTRL_0);
        if ((ctrl & 0x3) != 2)
            return;                     // not closed loop: PCV sets FREQ_REQ again on closing it

        volatile u32 *freqReqReg = reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_FREQ_REQ_0);
        const u32 freqReq = *freqReqReg;
        const u32 scale   = (freqReq >> 8) & 0xFF;
        if (freqReq != s_written) {     // PCV wrote it (a clock change) or we never did
            s_written  = 0;
            s_pcvScale = scale;
        }

        u32 want = s_pcvScale;
        const u32 monCtrl = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_MONITOR_CTRL_0);
        if (cpuLut.lastVmin && (freqReq & 0x80) && (monCtrl & 0x7) == 6) {
            const u32 minIdx  = CurrentMinIndex();
            const u32 lastIdx = (*reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_I2C_STS_0) >> 1) & 0x7F;
            if (lastIdx == minIdx && minIdx < LutSize && (cpuLut.lut[minIdx] & 0xFF) > PcvMinCode()) {
                const u32 monitor = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_MONITOR_DATA_0);
                const u64 dvcoHz  = static_cast<u64>(monitor & 0xFFFF) * 12'750'000ULL;
                const u64 reqHz   = static_cast<u64>(freqReq & 0x7F) * 25'500'000ULL * (s_pcvScale + 1) / 256;
                if (reqHz && dvcoHz > reqHz && dvcoHz < 4'000'000'000ULL) {
                    const u64 steps = reqHz * 256 / dvcoHz;   // scale + 1
                    want = std::min<u32>(steps ? static_cast<u32>(steps - 1) : 0, s_pcvScale);
                }
            }
        }

        if (want == scale)
            return;
        const u32 diff = want > scale ? want - scale : scale - want;
        if (want != s_pcvScale && diff < 5)
            return;
        const u32 newReq = (freqReq & ~(0xFFu << 8)) | (want << 8);
        if (*freqReqReg != freqReq)
            return;                     // PCV wrote it meanwhile: its value stays
        *freqReqReg = newReq;
        static_cast<void>(*freqReqReg);
        s_written = want == s_pcvScale ? 0 : newReq;
        fileUtils::LogLine("[dvfs] CPU DFLL scale %u -> %u (PCV's %u), DVCO target %u MHz, floor %u mV",
            scale, want, s_pcvScale, (freqReq & 0x7F) * 255 / 10, cpuLut.lastVmin);
    }

    // A floored LUT is rewritten by PCV when the DFLL is set up again (wake): applied again.
    void CheckCpuMinVolt() {
#ifdef ENABLE_LOGGING
        // Logging builds: every change of the LUT min index (low / high vmin), by PCV or by us
        if (cpuLut.initialized) {
            static u32 s_lastMin = 0xFF;
            const u32 cfg = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_OUTPUT_CFG_0);
            const u32 minIndex = (cfg >> 8) & 0x3F;
            if (minIndex != s_lastMin) {
                s_lastMin = minIndex;
                fileUtils::LogLine("[dvfs] CPU LUT min index %u (%u mV) at CPU %u MHz, floor %u mV",
                    minIndex, (cpuLut.lut[minIndex] & 0xFF) * PmicStep + PmicVmin,
                    GetHz(HocClkModule_CPU) / 1000000, cpuLut.lastVmin);
            }
            // CPU UV tune (TUNE0 / TUNE1), written by PCV or by Live CPU UV
            static u32 s_lastTune0 = 0, s_lastTune1 = 0;
            const u32 tune0 = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_TUNE0_0);
            const u32 tune1 = *reinterpret_cast<volatile u32 *>(cldvfs + CL_DVFS_TUNE1_0);
            if (tune0 != s_lastTune0 || tune1 != s_lastTune1) {
                s_lastTune0 = tune0;
                s_lastTune1 = tune1;
                fileUtils::LogLine("[dvfs] CPU tune 0x%08x 0x%08x at CPU %u MHz", tune0, tune1,
                    GetHz(HocClkModule_CPU) / 1000000);
            }
        }
#endif
        // Every tick: the CPU clock kept at its set clock under the floor (no-op without one)
        TrimCpuDfllScale();

        if (!cpuLut.initialized || !cpuLut.lastVmin)
            return;
        for (u32 i = 0; i < LutSize; ++i) {
            if (cpuLut.lut[i] != cpuLut.applied[i]) {
                fileUtils::LogLine("[dvfs] CPU LUT reset by PCV, CPU vmin %u mV applied again", cpuLut.lastVmin);
                cpuLut.ourMinIdx = NoMinIdx;   // PCV set the DFLL up again: the index is its own
                ApplyCpuMinVolt(cpuLut.lastVmin, true);
                return;
            }
        }
    }

}
