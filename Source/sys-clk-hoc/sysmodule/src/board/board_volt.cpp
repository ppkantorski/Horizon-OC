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
#include "board_volt.hpp"
#include "../file_utils.hpp"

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
    u32 CalculateTbreak(u32 table) {
        if (GetSocType() == HocClkSocType_Erista) {
            return 1581000000;
        } else {
            switch (table) {
                case 1 ... 2:
                case 4:
                    return 1581000000;
                case 3:
                    return 1683000000;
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
                if (GetSocType() == HocClkSocType_Mariko) {
                    out = I2c_BuckConverter_GetUvOut(&I2c_Mariko_CPU);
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

}