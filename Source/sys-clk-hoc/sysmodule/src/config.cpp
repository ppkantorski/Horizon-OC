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

#include "config.hpp"
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <sstream>
#include <algorithm>
#include <cstring>
#include <climits>
#include <iterator>
#include <cstdio>
#include <strings.h>
#include <ctime>
#include <map>
#include <string>
#include <atomic>
#include <initializer_list>
#include <minIni.h>
#include <nxExt.h>
#include "board/board.hpp"
#include "errors.hpp"
#include "file_utils.hpp"
#include <climits>
#include <iterator>

namespace config {

    uint64_t configValues[HocClkConfigValue_EnumMax];

    namespace {

        bool gLoaded = false;
        std::string gPath;
        time_t gMtime = 0;
        std::atomic_bool gEnabled{false};
        // Set when any config value is written in-memory via IPC (SetConfigValues /
        // SetConfigValue with immediate=true).  Consumed by Tick() to call SetClocks()
        // right away, bypassing the FAT mtime detection which has 2-second resolution.
        std::atomic_bool gConfigDirty{false};
        std::uint32_t gOverrideFreqs[HocClkModule_EnumMax];
        std::map<std::tuple<std::uint64_t, HocClkProfile, HocClkModule>, std::uint32_t> gProfileMHzMap;
        std::map<std::uint64_t, std::uint8_t> gProfileCountMap;
        LockableMutex gConfigMutex;
        LockableMutex gOverrideMutex;

        time_t CheckModificationTime() {
            time_t mtime = 0;
            struct stat st;
            if (stat(gPath.c_str(), &st) == 0) {
                mtime = st.st_mtime;
            }
            return mtime;
        }

        std::uint32_t FindClockMHz(std::uint64_t tid, HocClkModule module, HocClkProfile profile) {
            if (gLoaded) {
                auto it = gProfileMHzMap.find(std::make_tuple(tid, profile, module));
                if (it != gProfileMHzMap.end()) {
                    return it->second;
                }
            }
            return 0;
        }

        std::uint32_t FindClockHzFromProfiles(std::uint64_t tid, HocClkModule module, std::initializer_list<HocClkProfile> profiles, u32 mhzMultiplier = 1000000) {
            std::uint32_t mhz = 0;

            if (gLoaded) {
                for (auto profile: profiles) {
                    mhz = FindClockMHz(tid, module, profile);
                    if (mhz) {
                        break;
                    }
                }
            }

            return std::max((std::uint32_t)0, mhz * mhzMultiplier);
        }

        int BrowseIniFunc(const char* section, const char* key, const char* value, void* userdata) {
            (void)userdata;
            std::uint64_t input;
            unsigned int kval_start = 0, kval_end = 0;
            if (!strcmp(section, CONFIG_VAL_SECTION)) {
                kval_start = 0;
                kval_end = KipConfigValue_FIRST;
            }
            // KIP-derived values (>= KipConfigValue_FIRST) are memory-only: read
            // straight from hoc.kip at boot, never persisted to config.ini, so
            // there is no [system] section to parse here.
            if (kval_end > kval_start) {
                for (unsigned int kval = kval_start; kval < kval_end; kval++) {
                    if (!strcmp(key, hocclkFormatConfigValue((HocClkConfigValue)kval, false))) {
                        // Use strtoll so negative values (e.g. dvfs_offset=-80) are
                        // parsed correctly and survive the implicit cast to s32 at read-time.
                        input = (std::uint64_t)(std::int64_t)strtoll(value, NULL, 0);
                        if (!hocclkValidConfigValue((HocClkConfigValue)kval, input)) {
                            input = hocclkDefaultConfigValue((HocClkConfigValue)kval);
                            fileUtils::LogLine("[cfg] Invalid value for key '%s' in section '%s': using default %d", key, section, input);
                        }
                        configValues[kval] = input;
                        return 1;
                    }
                }
                fileUtils::LogLine("[cfg] Skipping key '%s' in section '%s': Unrecognized config value", key, section);
                return 1;
            }

            std::uint64_t tid = strtoul(section, NULL, 16);

            if (!tid || strlen(section) != 16) {
                fileUtils::LogLine("[cfg] Skipping key '%s' in section '%s': Invalid TitleID", key, section);
                return 1;
            }

            HocClkProfile parsedProfile = HocClkProfile_EnumMax;
            HocClkModule parsedModule = HocClkModule_EnumMax;

            for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
                const char* profileCode = board::GetProfileName((HocClkProfile)profile, false);
                size_t profileCodeLen = strlen(profileCode);

                if (!strncmp(key, profileCode, profileCodeLen) && key[profileCodeLen] == '_') {
                    const char* subkey = key + profileCodeLen + 1;

                    for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
                        const char* moduleCode = board::GetModuleName((HocClkModule)module, false);
                        size_t moduleCodeLen = strlen(moduleCode);
                        if (!strncmp(subkey, moduleCode, moduleCodeLen) && subkey[moduleCodeLen] == '\0') {
                            parsedProfile = (HocClkProfile)profile;
                            parsedModule = (HocClkModule)module;
                        }
                    }
                }
            }

            if (parsedModule == HocClkModule_EnumMax || parsedProfile == HocClkProfile_EnumMax) {
                fileUtils::LogLine("[cfg] Skipping key '%s' in section '%s': Unrecognized key", key, section);
                return 1;
            }

            std::uint32_t mhz = strtoul(value, NULL, 10);
            if (!mhz) {
                fileUtils::LogLine("[cfg] Skipping key '%s' in section '%s': Invalid value", key, section);
                return 1;
            }

            gProfileMHzMap[std::make_tuple(tid, parsedProfile, parsedModule)] = mhz;
            auto it = gProfileCountMap.find(tid);
            if (it == gProfileCountMap.end()) {
                gProfileCountMap[tid] = 1;
            } else {
                it->second++;
            }

            return 1;
        }

        void Close() {
            gLoaded = false;
            gProfileMHzMap.clear();
            gProfileCountMap.clear();
            // Only reset the overlay-managed range. KIP-derived values
            // (>= KipConfigValue_FIRST) are memory-only, populated once from
            // hoc.kip by kip::GetKipData(); preserve them across reloads so a
            // config.ini refresh doesn't zero them (which would mis-cap the GPU
            // and zero the DFLL tunings).
            for (unsigned int i = 0; i < KipConfigValue_FIRST; i++) {
                configValues[i] = hocclkDefaultConfigValue((HocClkConfigValue)i);
            }
        }

        void Load() {
            fileUtils::LogLine("[cfg] Reading %s", gPath.c_str());

            // config.ini is rewritten (overlay, minIni) by removing it and renaming a temp
            // file into place. Missing for that moment: keep what's loaded and retry.
            const time_t mtime = CheckModificationTime();
            if (!mtime && gLoaded) {
                fileUtils::LogLine("[cfg] File missing, keeping loaded config");
                return;
            }

            Close();
            gMtime = mtime;
            if (!gMtime) {
                fileUtils::LogLine("[cfg] Error finding file");
            } else if (!ini_browse(&BrowseIniFunc, nullptr, gPath.c_str())) {
                fileUtils::LogLine("[cfg] Error loading file");
                gMtime = 0;   // read again next tick
            }

            gLoaded = true;
        }

        // What a reload produces that sys-clk uses: profile clocks and the overlay-managed
        // values. Lets Refresh() tell a save that changed nothing (overlay-only keys).
        std::uint64_t LoadedChecksum() {
            std::uint64_t h = 1469598103934665603ULL;
            auto mix = [&h](std::uint64_t v) {
                h ^= v;
                h *= 1099511628211ULL;
            };
            for (const auto& [key, mhz] : gProfileMHzMap) {
                mix(std::get<0>(key));
                mix(std::get<1>(key));
                mix(std::get<2>(key));
                mix(mhz);
            }
            for (unsigned int i = 0; i < KipConfigValue_FIRST; i++)
                mix(configValues[i]);
            return h;
        }

        // [values] keys in one pass with a single open of config.ini. out[i] is LONG_MIN
        // for a missing or empty key (as ini_getl's default). False if the file can't be
        // opened or has no [values] section, so the caller keeps its cached values.
        bool ReadFileValues(const char* const keys[], long out[], size_t count) {
            for (size_t i = 0; i < count; i++)
                out[i] = LONG_MIN;

            FILE* f = fopen(gPath.c_str(), "rb");
            if (!f)
                return false;

            char line[INI_BUFFERSIZE];
            bool inValues = false, sawValues = false, partial = false;
            while (fgets(line, sizeof(line), f)) {
                const bool tail = partial;   // rest of an over-long line
                partial = !strchr(line, '\n') && !feof(f);
                if (tail)
                    continue;

                char* p = line;
                while (*p == ' ' || *p == '\t')
                    p++;
                if (*p == '[') {
                    char* end = strchr(p, ']');
                    if (end) {
                        *end = '\0';
                        inValues = !strcasecmp(p + 1, CONFIG_VAL_SECTION);
                        sawValues |= inValues;
                    }
                    continue;
                }
                if (!inValues || *p == ';' || *p == '#')
                    continue;

                char* sep = strpbrk(p, "=:");
                if (!sep)
                    continue;
                char* keyEnd = sep;
                while (keyEnd > p && (keyEnd[-1] == ' ' || keyEnd[-1] == '\t'))
                    keyEnd--;
                *keyEnd = '\0';

                char* v = sep + 1;
                while (*v == ' ' || *v == '\t')
                    v++;
                if (*v == '\0' || *v == '\r' || *v == '\n' || *v == ';' || *v == '#')
                    continue;   // empty value: default

                for (size_t i = 0; i < count; i++) {
                    if (out[i] == LONG_MIN && !strcasecmp(p, keys[i])) {
                        out[i] = (v[0] && (v[1] == 'x' || v[1] == 'X')) ? strtol(v, NULL, 16) : strtol(v, NULL, 10);
                        break;
                    }
                }
            }
            fclose(f);
            return sawValues;
        }

    }

    void Initialize() {
        gPath = FILE_CONFIG_DIR "/config.ini";
        gLoaded = false;
        gProfileMHzMap.clear();
        gProfileCountMap.clear();
        gMtime = 0;
        gEnabled = false;
        for (unsigned int i = 0; i < HocClkModule_EnumMax; i++) {
            gOverrideFreqs[i] = 0;
        }
        for (unsigned int i = 0; i < HocClkConfigValue_EnumMax; i++) {
            configValues[i] = hocclkDefaultConfigValue((HocClkConfigValue)i);
        }
    }

    void Exit() {
        std::scoped_lock lock{gConfigMutex};
        Close();
    }

    bool Refresh() {
        std::scoped_lock lock{gConfigMutex};
        if (!gLoaded || gMtime != CheckModificationTime()) {
            const bool wasLoaded = gLoaded;
            const std::uint64_t before = wasLoaded ? LoadedChecksum() : 0;
            Load();
            // A save that changed nothing sys-clk uses (e.g. an overlay display setting)
            // doesn't need the clocks applied again
            return !wasLoaded || LoadedChecksum() != before;
        }
        return false;
    }

    void ForceRefresh() {
        // Reload from disk unconditionally, ignoring FAT mtime.
        // Called by the IPC SetProfiles handler so that governor values written
        // directly to config.ini by the overlay are picked up before we build
        // the merged HocClkTitleProfileList — otherwise the stale in-memory
        // cache would zero-out the governor and ini_putsection would erase it.
        std::scoped_lock lock{gConfigMutex};
        Load();
    }

    bool PollFileConfigValues() {
        // Read file-written config values directly from the INI on every tick.
        //
        // The overlay writes these keys straight to the file without calling
        // IPC, so gConfigDirty is never set and Refresh() misses rapid
        // successive writes because FAT mtime has 2-second resolution.
        // ini_getl() is a cheap targeted key lookup (no full file scan) that
        // lets us react within one tick (≈300 ms default) regardless of mtime.
        //
        // Both keys are read under a single mutex acquisition to avoid
        // redundant lock/unlock pairs per tick.
        //
        // LONG_MIN is the sentinel for "key absent".
        std::scoped_lock lock{gConfigMutex};
        bool changed = false;

        // One read of the file for all keys. File being replaced by another writer
        // (missing or without [values]): keep the cached values, check again next tick.
        const char* const keys[] = {
            hocclkFormatConfigValue(HocClkConfigValue_DVFSOffset, false),
            hocclkFormatConfigValue(HocClkConfigValue_CpuGovernorMinimumFreq, false),
            hocclkFormatConfigValue(HocClkConfigValue_GpuGovernorMinimumFreq, false),
            hocclkFormatConfigValue(HocClkConfigValue_AllowGoverning, false),
        };
        long raw[std::size(keys)];
        if (!ReadFileValues(keys, raw, std::size(keys)))
            return false;

        // dvfs_offset — absent → treat as 0 mV (default)
        long rawDvfs = raw[0];
        int32_t fileMV   = (rawDvfs == LONG_MIN) ? 0 : static_cast<int32_t>(rawDvfs);
        int32_t cachedMV = static_cast<int32_t>(static_cast<int64_t>(
                               configValues[HocClkConfigValue_DVFSOffset]));
        if (fileMV != cachedMV) {
            configValues[HocClkConfigValue_DVFSOffset] =
                static_cast<uint64_t>(static_cast<int64_t>(fileMV));
            changed = true;
        }

        // cpu_gov_min_freq — absent → fall back to sysmodule default 612 MHz
        long rawHz = raw[1];
        uint64_t fileHz   = (rawHz == LONG_MIN) ? 612000000ULL : static_cast<uint64_t>(rawHz);
        uint64_t cachedHz = configValues[HocClkConfigValue_CpuGovernorMinimumFreq];
        if (fileHz != cachedHz) {
            configValues[HocClkConfigValue_CpuGovernorMinimumFreq] = fileHz;
            changed = true;
        }

        // gpu_gov_min_freq — absent → fall back to sysmodule default 153.6 MHz
        long rawGpuHz = raw[2];
        uint64_t fileGpuHz   = (rawGpuHz == LONG_MIN) ? 76800000ULL : static_cast<uint64_t>(rawGpuHz);
        uint64_t cachedGpuHz = configValues[HocClkConfigValue_GpuGovernorMinimumFreq];
        if (fileGpuHz != cachedGpuHz) {
            configValues[HocClkConfigValue_GpuGovernorMinimumFreq] = fileGpuHz;
            changed = true;
        }

        // allow_governing — absent → default (1 = enabled).
        //
        // Critical for the "change cpu_gov_min_freq then toggle governing off"
        // bug: the governor keeps clamping CPU to the new floor until Refresh()
        // picks up the mtime change (up to 2 seconds on FAT).  Polling here
        // means HandleGovernor() disables the governor within one tick instead.
        long defaultAllowGov = static_cast<long>(hocclkDefaultConfigValue(HocClkConfigValue_AllowGoverning));
        long rawAllow = (raw[3] == LONG_MIN) ? defaultAllowGov : raw[3];
        uint64_t fileAllow   = hocclkValidConfigValue(HocClkConfigValue_AllowGoverning,
                                   static_cast<uint64_t>(rawAllow))
                               ? static_cast<uint64_t>(rawAllow)
                               : static_cast<uint64_t>(defaultAllowGov);
        uint64_t cachedAllow = configValues[HocClkConfigValue_AllowGoverning];
        if (fileAllow != cachedAllow) {
            configValues[HocClkConfigValue_AllowGoverning] = fileAllow;
            changed = true;
        }

        return changed;
    }

    bool ConsumeConfigDirty() {
        return gConfigDirty.exchange(false);
    }

    void MarkConfigDirty() {
        gConfigDirty.store(true);
    }

    bool HasProfilesLoaded() {
        std::scoped_lock lock{gConfigMutex};
        return gLoaded;
    }

    void SyncAllowGoverningFromFile() {
        // Targeted ini_getl for allow_governing — picks up values written directly
        // by the overlay without triggering a full Load()/Close() cycle.
        // Called from SetConfigValuesHandler before building the write payload so
        // the freshly-written overlay value is preserved when we rewrite [values].
        std::scoped_lock lock{gConfigMutex};
        const char* key = hocclkFormatConfigValue(HocClkConfigValue_AllowGoverning, false);
        long defaultVal = static_cast<long>(hocclkDefaultConfigValue(HocClkConfigValue_AllowGoverning));
        long val = ini_getl(CONFIG_VAL_SECTION, key, defaultVal, gPath.c_str());
        if (hocclkValidConfigValue(HocClkConfigValue_AllowGoverning, static_cast<uint64_t>(val))) {
            configValues[HocClkConfigValue_AllowGoverning] = static_cast<uint64_t>(val);
        }
    }

    std::uint32_t GetAutoClockHz(std::uint64_t tid, HocClkModule module, HocClkProfile profile, bool returnRaw) {
        std::scoped_lock lock{gConfigMutex};
        // Each profile is fully isolated.  "Do not override" (no entry in
        // gProfileMHzMap) means stock clocks for THAT profile — it must NOT
        // silently fall back to another profile's settings.  The intended way to
        // share settings across profiles is to configure them explicitly, or to
        // use the global TID (HOCCLK_GLOBAL_PROFILE_TID) as a fallback in
        // SetClocks() — which already does the per-app → global two-level lookup.
        //
        // The old switch had fallback chains:
        //   HandheldChargingOfficial → HandheldCharging → Handheld
        //   HandheldCharging/USB     → Handheld
        // This caused Handheld clocks to "bleed" into Official Charger (and USB
        // Charger) whenever those profiles had "Do not override" set — exactly
        // the opposite of what the user configured.
        return FindClockHzFromProfiles(tid, module, {profile}, returnRaw ? 1 : 1000000);
    }

    void GetProfiles(std::uint64_t tid, HocClkTitleProfileList* out_profiles) {
        std::scoped_lock lock{gConfigMutex};
        for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
            for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
                out_profiles->mhzMap[profile][module] = FindClockMHz(tid, (HocClkModule)module, (HocClkProfile)profile);
            }
        }
    }

    bool SetProfiles(std::uint64_t tid, HocClkTitleProfileList* profiles, bool immediate) {
        std::scoped_lock lock{gConfigMutex};
        uint8_t numProfiles = 0;

        char section[17] = {0};
        snprintf(section, sizeof(section), "%016lX", tid);

        // Before building the write list, preserve any existing values
        // for modules that are NOT sent over IPC (Governor=3, Display=4).
        // The overlay writes governor keys directly to config.ini without using IPC,
        // so gProfileMHzMap may not have the value yet if Refresh() hasn't run.
        // Two-level lookup: in-memory map first (fast), then ini_getl from disk
        // (fallback for writes that arrived within the 2-second FAT mtime window).
        // Both are safe here — we already hold gConfigMutex.
        {
            char sec[17] = {0};
            snprintf(sec, sizeof(sec), "%016lX", tid);

            std::uint32_t* mhz = &profiles->mhz[0];
            for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
                for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
                    if (*mhz == 0 && module >= HocClkModule_Governor) {
                        std::uint32_t existing = FindClockMHz(tid, (HocClkModule)module, (HocClkProfile)profile);
                        if (!existing) {
                            // Not in memory yet — fall back to a targeted ini_getl so
                            // we don't erase a governor the overlay just wrote to disk.
                            char govkey[64] = {0};
                            snprintf(govkey, sizeof(govkey), "%s_%s",
                                board::GetProfileName((HocClkProfile)profile, false),
                                board::GetModuleName((HocClkModule)module, false));
                            long val = ini_getl(sec, govkey, 0, gPath.c_str());
                            existing = (val > 0) ? static_cast<std::uint32_t>(val) : 0u;
                        }
                        if (existing) {
                            *mhz = existing;  // patch in-place; loops below see it
                        }
                    }
                    mhz++;
                }
            }
        }

        std::vector<std::string> keys;
        std::vector<std::string> values;
        keys.reserve(+HocClkProfile_EnumMax * +HocClkModule_EnumMax);
        values.reserve(+HocClkProfile_EnumMax * +HocClkModule_EnumMax);

        std::uint32_t* mhz = &profiles->mhz[0];

        for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
            for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
                if (*mhz) {
                    numProfiles++;

                    std::string key = std::string(board::GetProfileName((HocClkProfile)profile, false)) +
                                      "_" +
                                      board::GetModuleName((HocClkModule)module, false);
                    std::string value = std::to_string(*mhz);

                    keys.push_back(key);
                    values.push_back(value);
                }
                mhz++;
            }
        }

        std::vector<const char*> keyPointers;
        std::vector<const char*> valuePointers;
        keyPointers.reserve(keys.size() + 1);
        valuePointers.reserve(values.size() + 1);

        for (size_t i = 0; i < keys.size(); i++) {
            keyPointers.push_back(keys[i].c_str());
            valuePointers.push_back(values[i].c_str());
        }
        keyPointers.push_back(NULL);
        valuePointers.push_back(NULL);

        if (!ini_putsection(section, keyPointers.data(), valuePointers.data(), gPath.c_str())) {
            return false;
        }

        if (immediate) {
            mhz = &profiles->mhz[0];
            gProfileCountMap[tid] = numProfiles;
            for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
                for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
                    if (*mhz) {
                        gProfileMHzMap[std::make_tuple(tid, (HocClkProfile)profile, (HocClkModule)module)] = *mhz;
                    } else {
                        gProfileMHzMap.erase(std::make_tuple(tid, (HocClkProfile)profile, (HocClkModule)module));
                    }
                    mhz++;
                }
            }
        }

        return true;
    }

    void SetProfileGovernors(std::uint64_t tid, const std::uint32_t* packed5) {
        std::scoped_lock lock{gConfigMutex};

        // 1. Update the Governor slot in gProfileMHzMap for all profiles.
        for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
            auto key = std::make_tuple(tid, (HocClkProfile)profile, HocClkModule_Governor);
            if (packed5[profile]) {
                gProfileMHzMap[key] = packed5[profile];
            } else {
                gProfileMHzMap.erase(key);
            }
        }

        // 2. Rebuild the entire TID section from the now-updated in-memory map so
        //    CPU/GPU/MEM entries are preserved alongside the new governor values.
        char section[17] = {0};
        snprintf(section, sizeof(section), "%016lX", tid);

        std::vector<std::string> keys, values;
        keys.reserve((int)HocClkProfile_EnumMax * (int)HocClkModule_EnumMax);
        values.reserve((int)HocClkProfile_EnumMax * (int)HocClkModule_EnumMax);

        for (unsigned int profile = 0; profile < HocClkProfile_EnumMax; profile++) {
            for (unsigned int module = 0; module < HocClkModule_EnumMax; module++) {
                std::uint32_t mhz = FindClockMHz(tid, (HocClkModule)module, (HocClkProfile)profile);
                if (mhz) {
                    keys.push_back(std::string(board::GetProfileName((HocClkProfile)profile, false)) +
                                   "_" + board::GetModuleName((HocClkModule)module, false));
                    values.push_back(std::to_string(mhz));
                }
            }
        }

        std::vector<const char*> keyPtrs, valPtrs;
        keyPtrs.reserve(keys.size() + 1);
        valPtrs.reserve(values.size() + 1);
        for (size_t i = 0; i < keys.size(); i++) {
            keyPtrs.push_back(keys[i].c_str());
            valPtrs.push_back(values[i].c_str());
        }
        keyPtrs.push_back(nullptr);
        valPtrs.push_back(nullptr);

        ini_putsection(section, keyPtrs.data(), valPtrs.data(), gPath.c_str());
    }

    std::uint8_t GetProfileCount(std::uint64_t tid) {
        auto it = gProfileCountMap.find(tid);
        if (it == gProfileCountMap.end()) {
            return 0;
        }
        return it->second;
    }

    void SetEnabled(bool enabled) {
        gEnabled = enabled;
    }

    bool Enabled() {
        return gEnabled;
    }

    void SetOverrideHz(HocClkModule module, std::uint32_t hz) {
        ASSERT_ENUM_VALID(HocClkModule, module);
        std::scoped_lock lock{gOverrideMutex};
        gOverrideFreqs[module] = hz;
    }

    std::uint32_t GetOverrideHz(HocClkModule module) {
        ASSERT_ENUM_VALID(HocClkModule, module);
        std::scoped_lock lock{gOverrideMutex};
        return gOverrideFreqs[module];
    }

    std::uint64_t GetConfigValue(HocClkConfigValue kval) {
        ASSERT_ENUM_VALID(HocClkConfigValue, kval);
        std::scoped_lock lock{gConfigMutex};
        return configValues[kval];
    }

    const char* GetConfigValueName(HocClkConfigValue kval, bool pretty) {
        ASSERT_ENUM_VALID(HocClkConfigValue, kval);
        return hocclkFormatConfigValue(kval, pretty);
    }

    void GetConfigValues(HocClkConfigValueList* out_configValues) {
        std::scoped_lock lock{gConfigMutex};
        for (unsigned int kval = 0; kval < HocClkConfigValue_EnumMax; kval++) {
            out_configValues->values[kval] = configValues[kval];
        }
    }

    bool SetConfigValues(HocClkConfigValueList* configValues, bool immediate) {
        std::scoped_lock lock{gConfigMutex};

        // Write overlay-managed values to [values], kip hardware values to [system]
        auto writeSection = [&](const char* section, unsigned int kvStart, unsigned int kvEnd) -> bool {
            std::vector<const char*> iniKeys;
            std::vector<std::string> iniValues;
            iniKeys.reserve(kvEnd - kvStart + 1);
            iniValues.reserve(kvEnd - kvStart);
            for (unsigned int kval = kvStart; kval < kvEnd; kval++) {
                if (!hocclkValidConfigValue((HocClkConfigValue)kval, configValues->values[kval])) {
                    continue;
                }
                // Always persist DVFSMode and AllowGoverning so they survive any
                // SetConfigValues call regardless of whether the in-memory cache
                // happened to be stale when the call arrived.  Without this,
                // a 2-second FAT mtime window could cause the overlay's direct
                // allow_governing=1 write to be silently erased on the next
                // IPC SetConfigValues (e.g. changing polling interval).
                bool isDefault = configValues->values[kval] == hocclkDefaultConfigValue((HocClkConfigValue)kval);
                bool forceWrite = (kval == HocClkConfigValue_DVFSMode) ||
                                  (kval == HocClkConfigValue_AllowGoverning);
                if (isDefault && !forceWrite) {
                    continue;
                }
                // Cast to int64_t so signed values (e.g. dvfs_offset = -20) are
                // written as "-20" rather than "18446744073709551596".
                // BrowseIniFunc reads back with strtoll, so both sides agree on sign.
                iniValues.push_back(std::to_string((std::int64_t)configValues->values[kval]));
                iniKeys.push_back(hocclkFormatConfigValue((HocClkConfigValue)kval, false));
            }
            iniKeys.push_back(NULL);
            std::vector<const char*> valuePointers;
            valuePointers.reserve(iniValues.size() + 1);
            for (const auto& val : iniValues) {
                valuePointers.push_back(val.c_str());
            }
            valuePointers.push_back(NULL);
            return ini_putsection(section, iniKeys.data(), valuePointers.data(), gPath.c_str()) != 0;
        };

        // Only the overlay-managed range is persisted; KIP-derived values
        // (>= KipConfigValue_FIRST) are memory-only and never written to disk.
        if (!writeSection(CONFIG_VAL_SECTION, 0, KipConfigValue_FIRST)) {
            return false;
        }

        if (immediate) {
            for (unsigned int kval = 0; kval < HocClkConfigValue_EnumMax; kval++) {
                if (hocclkValidConfigValue((HocClkConfigValue)kval, configValues->values[kval])) {
                    config::configValues[kval] = configValues->values[kval];
                } else {
                    config::configValues[kval] = hocclkDefaultConfigValue((HocClkConfigValue)kval);
                }
            }
            // Signal Tick() to call SetClocks() on the next tick without waiting
            // for the FAT mtime to advance (2-second resolution on SD cards).
            gConfigDirty.store(true);
        }

        return true;
    }

    bool ResetConfigValue(HocClkConfigValue kval) {
        if (!HOCCLK_ENUM_VALID(HocClkConfigValue, kval)) {
            fileUtils::LogLine("[cfg] Invalid HocClkConfigValue: %u", kval);
            return false;
        }

        std::scoped_lock lock{gConfigMutex};

        std::uint64_t defaultValue = hocclkDefaultConfigValue(kval);

        std::vector<const char*> iniKeys;
        std::vector<std::string> iniValues;
        iniKeys.reserve(2);
        iniValues.reserve(1);

        iniKeys.push_back(hocclkFormatConfigValue(kval, false));
        iniValues.push_back("");
        iniKeys.push_back(NULL);

        std::vector<const char*> valuePointers;
        valuePointers.reserve(iniValues.size() + 1);
        for (const auto& val : iniValues) {
            valuePointers.push_back(val.c_str());
        }
        valuePointers.push_back(NULL);

        // KIP-derived values are memory-only; only overlay-managed values touch disk.
        if (kval < KipConfigValue_FIRST) {
            if (!ini_putsection(CONFIG_VAL_SECTION, iniKeys.data(), valuePointers.data(), gPath.c_str())) {
                fileUtils::LogLine("[cfg] Failed to reset config value %u in INI", kval);
                return false;
            }
        }

        configValues[kval] = defaultValue;
        fileUtils::LogLine("[cfg] Reset config value %u to default: %llu", kval, defaultValue);

        return true;
    }

    bool SetConfigValue(HocClkConfigValue kval, std::uint64_t value, bool immediate) {
        if (!HOCCLK_ENUM_VALID(HocClkConfigValue, kval)) {
            return false;
        }
        if (!hocclkValidConfigValue(kval, value)) {
            return false;
        }

        std::scoped_lock lock{gConfigMutex};

        std::vector<const char*> iniKeys;
        std::vector<std::string> iniValues;
        iniKeys.reserve(2);
        iniValues.reserve(1);

        iniKeys.push_back(hocclkFormatConfigValue(kval, false));
        iniValues.push_back(std::to_string((std::int64_t)value));
        iniKeys.push_back(NULL);

        std::vector<const char*> valuePointers;
        valuePointers.reserve(2);
        valuePointers.push_back(iniValues[0].c_str());
        valuePointers.push_back(NULL);

        // KIP-derived values are memory-only: update the in-memory cache and skip
        // config.ini. Only overlay-managed values are persisted to disk.
        if (kval < KipConfigValue_FIRST) {
            if (!ini_putsection(CONFIG_VAL_SECTION, iniKeys.data(), valuePointers.data(), gPath.c_str())) {
                return false;
            }
        }

        if (immediate || kval >= KipConfigValue_FIRST) {
            configValues[kval] = value;
        }

        return true;
    }

}