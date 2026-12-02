/*
 * TimeShift (2007, Saber3D Engine) - Native >4-Core & Hyper-Threading Crash Fix
 * Drop-in 32-bit x86 dinput8.dll proxy (zero modification to TimeShift.Exe; 100% Steam-safe).
 *
 * Root cause (verified from TimeShift.Exe .rdata & PE Import Table):
 *   1. Saber3D embeds Intel's 2005 CPUCnt.cpp (AP-485) topology enumerator:
 *      - Calls GetProcessAffinityMask() and loops SetThreadAffinityMask() + CPUID(1/4)
 *        to compute Initial APIC ID / Physical ID / Core ID / SMT ID.
 *      - On >4-core & HT/SMT CPUs (especially hybrid/x2APIC modern processors),
 *        excess logical threads (>4) and HT siblings break Saber3D's CPUCount /
 *        osCpuBenchmark / Havok 4.6.1 multithreaded worker pools.
 *   2. Calls GetSystemInfo() to read dwNumberOfProcessors (>4 on modern PCs).
 *
 * Fix:
 *   - Enumerates true physical cores via GetLogicalProcessorInformationEx(RelationProcessorCore),
 *     preferring Performance cores (P-cores) on hybrid CPUs and picking STRICTLY 1 logical
 *     thread per physical core (excluding all Hyper-Threading / SMT siblings) up to MaxPhysicalCores (4).
 *   - Pins the TimeShift.Exe process immediately via SetProcessAffinityMask() in DllMain.
 *   - Hooks TimeShift.Exe's IAT (plus GetProcAddress) for GetSystemInfo, GetNativeSystemInfo,
 *     GetProcessAffinityMask, SetThreadAffinityMask, and SetProcessAffinityMask so the engine
 *     cleanly sees <=4 physical cores and Hyper-Threading OFF.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- Configuration & Global State ---------------- */

static int       g_max_cores        = 4;
static int       g_disable_ht       = 1;
static int       g_clamp_sysinfo    = 1;
static int       g_prefer_pcores    = 1;
static int       g_enable_log       = 1;

static DWORD_PTR g_phys_mask        = 0x0F; /* selected physical-core affinity mask (bits 0..31) */
static DWORD     g_core_count       = 4;
static DWORD_PTR g_core_bits[32];
static DWORD     g_core_bit_count   = 0;

static char      g_dll_dir[MAX_PATH];
static char      g_log_path[MAX_PATH];
static HMODULE   g_real_dinput8     = NULL;
static INIT_ONCE g_dinput_once      = INIT_ONCE_STATIC_INIT;
static LONG      g_initialized      = 0;

typedef HRESULT (WINAPI *PFN_DirectInput8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
typedef HRESULT (WINAPI *PFN_DllCanUnloadNow)(void);
typedef HRESULT (WINAPI *PFN_DllGetClassObject)(REFCLSID, REFIID, LPVOID*);
typedef HRESULT (WINAPI *PFN_DllRegisterServer)(void);
typedef HRESULT (WINAPI *PFN_DllUnregisterServer)(void);

typedef VOID    (WINAPI *PFN_GetSystemInfo)(LPSYSTEM_INFO);
typedef VOID    (WINAPI *PFN_GetNativeSystemInfo)(LPSYSTEM_INFO);
typedef BOOL    (WINAPI *PFN_GetProcessAffinityMask)(HANDLE, PDWORD_PTR, PDWORD_PTR);
typedef DWORD_PTR (WINAPI *PFN_SetThreadAffinityMask)(HANDLE, DWORD_PTR);
typedef BOOL    (WINAPI *PFN_SetProcessAffinityMask)(HANDLE, DWORD_PTR);
typedef FARPROC (WINAPI *PFN_GetProcAddress)(HMODULE, LPCSTR);

static PFN_DirectInput8Create     p_DirectInput8Create     = NULL;
static PFN_DllCanUnloadNow        p_DllCanUnloadNow        = NULL;
static PFN_DllGetClassObject      p_DllGetClassObject      = NULL;
static PFN_DllRegisterServer      p_DllRegisterServer      = NULL;
static PFN_DllUnregisterServer    p_DllUnregisterServer    = NULL;

static PFN_GetSystemInfo          orig_GetSystemInfo          = NULL;
static PFN_GetNativeSystemInfo    orig_GetNativeSystemInfo    = NULL;
static PFN_GetProcessAffinityMask orig_GetProcessAffinityMask = NULL;
static PFN_SetThreadAffinityMask  orig_SetThreadAffinityMask  = NULL;
static PFN_SetProcessAffinityMask orig_SetProcessAffinityMask = NULL;
static PFN_GetProcAddress         orig_GetProcAddress         = NULL;

/* ---------------- Logging ---------------- */

static void ts_log(const char *fmt, ...) {
    if (!g_enable_log || !g_log_path[0]) return;
    FILE *f = fopen(g_log_path, "a");
    if (!f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "[%02u:%02u:%02u.%03u] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fprintf(f, "\n");
    fclose(f);
}

/* ---------------- Physical Core Topology Selection ---------------- */

typedef struct {
    DWORD_PTR mask;
    BYTE      eff_class;
    DWORD     first_bit_idx;
} PhysCore;

static DWORD lowest_bit_index(DWORD_PTR m) {
    DWORD idx = 0;
    while (m && !(m & 1)) { m >>= 1; idx++; }
    return idx;
}

static void select_physical_cores(void) {
    DWORD_PTR cur_proc_mask = 0, cur_sys_mask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &cur_proc_mask, &cur_sys_mask) || cur_proc_mask == 0) {
        cur_proc_mask = 0x0F;
        cur_sys_mask  = 0x0F;
    }

    PhysCore cores[64];
    int core_n = 0;

    /* Query exact physical core topology via GetLogicalProcessorInformationEx */
    typedef BOOL (WINAPI *PFN_GLPIEx)(LOGICAL_PROCESSOR_RELATIONSHIP, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX, PDWORD);
    HMODULE hK32 = GetModuleHandleA("kernel32.dll");
    PFN_GLPIEx pGLPIEx = hK32 ? (PFN_GLPIEx)GetProcAddress(hK32, "GetLogicalProcessorInformationEx") : NULL;

    if (pGLPIEx) {
        DWORD needed = 0;
        pGLPIEx(RelationProcessorCore, NULL, &needed);
        if (needed > 0 && GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
            BYTE *buf = (BYTE *)HeapAlloc(GetProcessHeap(), 0, needed);
            if (buf) {
                if (pGLPIEx(RelationProcessorCore, (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)buf, &needed)) {
                    DWORD off = 0;
                    while (off + 8 <= needed && core_n < 64) {
                        PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX info =
                            (PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX)(buf + off);
                        if (info->Size < 8 || off + info->Size > needed) break;
                        if (info->Relationship == RelationProcessorCore && info->Processor.GroupCount > 0) {
                            /* Group 0 is the 32-bit WOW64 affinity group */
                            if (info->Processor.GroupMask[0].Group == 0) {
                                DWORD_PTR cm = (DWORD_PTR)(info->Processor.GroupMask[0].Mask & cur_proc_mask);
                                if (cm != 0) {
                                    cores[core_n].mask = cm;
                                    cores[core_n].eff_class = info->Processor.EfficiencyClass;
                                    cores[core_n].first_bit_idx = lowest_bit_index(cm);
                                    core_n++;
                                }
                            }
                        }
                        off += info->Size;
                    }
                }
                HeapFree(GetProcessHeap(), 0, buf);
            }
        }
    }

    /* Sort cores: highest EfficiencyClass first (P-cores before E-cores), then lowest bit index */
    if (g_prefer_pcores && core_n > 1) {
        for (int i = 0; i < core_n - 1; i++) {
            for (int j = i + 1; j < core_n; j++) {
                BOOL swap = FALSE;
                if (cores[j].eff_class > cores[i].eff_class) swap = TRUE;
                else if (cores[j].eff_class == cores[i].eff_class && cores[j].first_bit_idx < cores[i].first_bit_idx) swap = TRUE;
                if (swap) {
                    PhysCore tmp = cores[i];
                    cores[i] = cores[j];
                    cores[j] = tmp;
                }
            }
        }
    }

    DWORD_PTR out_mask = 0;
    g_core_bit_count = 0;

    if (core_n > 0) {
        for (int i = 0; i < core_n && (int)g_core_bit_count < g_max_cores; i++) {
            if (g_disable_ht) {
                /* Pick STRICTLY ONE logical thread (lowest bit) from this physical core -> 0 HT siblings! */
                DWORD_PTR single_bit = cores[i].mask & (~cores[i].mask + 1);
                out_mask |= single_bit;
                g_core_bits[g_core_bit_count++] = single_bit;
            } else {
                DWORD_PTR m = cores[i].mask;
                while (m && (int)g_core_bit_count < g_max_cores) {
                    DWORD_PTR b = m & (~m + 1);
                    out_mask |= b;
                    g_core_bits[g_core_bit_count++] = b;
                    m &= ~b;
                }
            }
        }
        ts_log("Topology detected: %d physical cores in Group 0 (orig procMask=0x%08X sysMask=0x%08X)",
               core_n, (unsigned)cur_proc_mask, (unsigned)cur_sys_mask);
    } else {
        /* Fallback if GLPIEx unavailable: pick even bits (0, 2, 4, 6) when DisableHT=1 */
        DWORD step = g_disable_ht ? 2 : 1;
        for (DWORD b = 0; b < 32 && (int)g_core_bit_count < g_max_cores; b += step) {
            DWORD_PTR bit = ((DWORD_PTR)1 << b);
            if (cur_proc_mask & bit) {
                out_mask |= bit;
                g_core_bits[g_core_bit_count++] = bit;
            }
        }
        if (g_core_bit_count == 0) {
            for (DWORD b = 0; b < 32 && (int)g_core_bit_count < g_max_cores; b++) {
                DWORD_PTR bit = ((DWORD_PTR)1 << b);
                if (cur_proc_mask & bit) {
                    out_mask |= bit;
                    g_core_bits[g_core_bit_count++] = bit;
                }
            }
        }
        ts_log("Topology fallback used (orig procMask=0x%08X)", (unsigned)cur_proc_mask);
    }

    if (out_mask == 0) {
        out_mask = 1;
        g_core_bits[0] = 1;
        g_core_bit_count = 1;
    }

    g_phys_mask  = out_mask;
    g_core_count = g_core_bit_count;

    BOOL ok = SetProcessAffinityMask(GetCurrentProcess(), g_phys_mask);
    ts_log("Selected %u physical core(s) [DisableHT=%d, PreferPCores=%d] -> mask=0x%08X (SetProcessAffinityMask=%d)",
           (unsigned)g_core_count, g_disable_ht, g_prefer_pcores, (unsigned)g_phys_mask, (int)ok);
}

/* ---------------- Hooked Win32 CPU / Affinity APIs ---------------- */

static VOID WINAPI Hook_GetSystemInfo(LPSYSTEM_INFO lpSystemInfo) {
    if (orig_GetSystemInfo) orig_GetSystemInfo(lpSystemInfo);
    else GetSystemInfo(lpSystemInfo);
    if (g_clamp_sysinfo && lpSystemInfo) {
        DWORD orig_n = lpSystemInfo->dwNumberOfProcessors;
        if (lpSystemInfo->dwNumberOfProcessors > g_core_count) {
            lpSystemInfo->dwNumberOfProcessors = g_core_count;
        }
        lpSystemInfo->dwActiveProcessorMask = g_phys_mask;
        static LONG logged = 0;
        if (InterlockedCompareExchange(&logged, 1, 0) == 0) {
            ts_log("Hook_GetSystemInfo: clamped dwNumberOfProcessors %u -> %u, activeMask=0x%08X",
                   (unsigned)orig_n, (unsigned)lpSystemInfo->dwNumberOfProcessors, (unsigned)g_phys_mask);
        }
    }
}

static VOID WINAPI Hook_GetNativeSystemInfo(LPSYSTEM_INFO lpSystemInfo) {
    if (orig_GetNativeSystemInfo) orig_GetNativeSystemInfo(lpSystemInfo);
    else GetNativeSystemInfo(lpSystemInfo);
    if (g_clamp_sysinfo && lpSystemInfo) {
        if (lpSystemInfo->dwNumberOfProcessors > g_core_count) {
            lpSystemInfo->dwNumberOfProcessors = g_core_count;
        }
        lpSystemInfo->dwActiveProcessorMask = g_phys_mask;
    }
}

static BOOL WINAPI Hook_GetProcessAffinityMask(HANDLE hProcess, PDWORD_PTR lpProcMask, PDWORD_PTR lpSysMask) {
    BOOL ok = orig_GetProcessAffinityMask
            ? orig_GetProcessAffinityMask(hProcess, lpProcMask, lpSysMask)
            : GetProcessAffinityMask(hProcess, lpProcMask, lpSysMask);
    if (ok && (hProcess == GetCurrentProcess() || GetProcessId(hProcess) == GetCurrentProcessId())) {
        if (lpProcMask) *lpProcMask = g_phys_mask;
        if (lpSysMask)  *lpSysMask  = g_phys_mask;
        static LONG logged = 0;
        if (InterlockedCompareExchange(&logged, 1, 0) == 0) {
            ts_log("Hook_GetProcessAffinityMask: returning procMask=0x%08X sysMask=0x%08X (%u physical cores, 0 HT siblings)",
                   (unsigned)g_phys_mask, (unsigned)g_phys_mask, (unsigned)g_core_count);
        }
    }
    return ok;
}

static DWORD_PTR WINAPI Hook_SetThreadAffinityMask(HANDLE hThread, DWORD_PTR dwThreadAffinityMask) {
    DWORD_PTR safe_mask = dwThreadAffinityMask & g_phys_mask;
    if (safe_mask == 0 && g_core_bit_count > 0) {
        /* Remap out-of-range bit requests cleanly onto our pinned physical cores */
        DWORD bit_idx = lowest_bit_index(dwThreadAffinityMask);
        safe_mask = g_core_bits[bit_idx % g_core_bit_count];
    }
    return orig_SetThreadAffinityMask
         ? orig_SetThreadAffinityMask(hThread, safe_mask)
         : SetThreadAffinityMask(hThread, safe_mask);
}

static BOOL WINAPI Hook_SetProcessAffinityMask(HANDLE hProcess, DWORD_PTR dwProcessAffinityMask) {
    DWORD_PTR safe_mask = dwProcessAffinityMask & g_phys_mask;
    if (safe_mask == 0) safe_mask = g_phys_mask;
    return orig_SetProcessAffinityMask
         ? orig_SetProcessAffinityMask(hProcess, safe_mask)
         : SetProcessAffinityMask(hProcess, safe_mask);
}

static FARPROC WINAPI Hook_GetProcAddress(HMODULE hModule, LPCSTR lpProcName) {
    FARPROC res = orig_GetProcAddress
                ? orig_GetProcAddress(hModule, lpProcName)
                : GetProcAddress(hModule, lpProcName);
    if (res && lpProcName && ((ULONG_PTR)lpProcName > 0xFFFF)) {
        HMODULE hK32   = GetModuleHandleA("kernel32.dll");
        HMODULE hKBase = GetModuleHandleA("kernelbase.dll");
        if (hModule == hK32 || (hKBase && hModule == hKBase)) {
            if (_stricmp(lpProcName, "GetSystemInfo") == 0) {
                if (!orig_GetSystemInfo) orig_GetSystemInfo = (PFN_GetSystemInfo)res;
                return (FARPROC)Hook_GetSystemInfo;
            }
            if (_stricmp(lpProcName, "GetNativeSystemInfo") == 0) {
                if (!orig_GetNativeSystemInfo) orig_GetNativeSystemInfo = (PFN_GetNativeSystemInfo)res;
                return (FARPROC)Hook_GetNativeSystemInfo;
            }
            if (_stricmp(lpProcName, "GetProcessAffinityMask") == 0) {
                if (!orig_GetProcessAffinityMask) orig_GetProcessAffinityMask = (PFN_GetProcessAffinityMask)res;
                return (FARPROC)Hook_GetProcessAffinityMask;
            }
            if (_stricmp(lpProcName, "SetThreadAffinityMask") == 0) {
                if (!orig_SetThreadAffinityMask) orig_SetThreadAffinityMask = (PFN_SetThreadAffinityMask)res;
                return (FARPROC)Hook_SetThreadAffinityMask;
            }
            if (_stricmp(lpProcName, "SetProcessAffinityMask") == 0) {
                if (!orig_SetProcessAffinityMask) orig_SetProcessAffinityMask = (PFN_SetProcessAffinityMask)res;
                return (FARPROC)Hook_SetProcessAffinityMask;
            }
        }
    }
    return res;
}

/* ---------------- PE Import Address Table (IAT) Patcher ---------------- */

static int patch_module_iat(HMODULE hMod) {
    if (!hMod) return 0;
    BYTE *base = (BYTE *)hMod;
    PIMAGE_DOS_HEADER dos = (PIMAGE_DOS_HEADER)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    PIMAGE_NT_HEADERS nt = (PIMAGE_NT_HEADERS)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    IMAGE_DATA_DIRECTORY impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0 || impDir.Size == 0) return 0;

    int patched = 0;
    PIMAGE_IMPORT_DESCRIPTOR desc = (PIMAGE_IMPORT_DESCRIPTOR)(base + impDir.VirtualAddress);
    for (; desc->Name != 0; desc++) {
        const char *dllName = (const char *)(base + desc->Name);
        if (_stricmp(dllName, "kernel32.dll") != 0 && _stricmp(dllName, "kernelbase.dll") != 0) continue;

        PIMAGE_THUNK_DATA origThunk = desc->OriginalFirstThunk
                                    ? (PIMAGE_THUNK_DATA)(base + desc->OriginalFirstThunk)
                                    : (PIMAGE_THUNK_DATA)(base + desc->FirstThunk);
        PIMAGE_THUNK_DATA iatThunk  = (PIMAGE_THUNK_DATA)(base + desc->FirstThunk);

        for (; origThunk->u1.AddressOfData != 0; origThunk++, iatThunk++) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            PIMAGE_IMPORT_BY_NAME ibn = (PIMAGE_IMPORT_BY_NAME)(base + origThunk->u1.AddressOfData);
            const char *fn = (const char *)ibn->Name;
            void *hook_fn = NULL;

            if (_stricmp(fn, "GetSystemInfo") == 0) {
                if (!orig_GetSystemInfo) orig_GetSystemInfo = (PFN_GetSystemInfo)(ULONG_PTR)iatThunk->u1.Function;
                hook_fn = (void *)Hook_GetSystemInfo;
            } else if (_stricmp(fn, "GetNativeSystemInfo") == 0) {
                if (!orig_GetNativeSystemInfo) orig_GetNativeSystemInfo = (PFN_GetNativeSystemInfo)(ULONG_PTR)iatThunk->u1.Function;
                hook_fn = (void *)Hook_GetNativeSystemInfo;
            } else if (_stricmp(fn, "GetProcessAffinityMask") == 0) {
                if (!orig_GetProcessAffinityMask) orig_GetProcessAffinityMask = (PFN_GetProcessAffinityMask)(ULONG_PTR)iatThunk->u1.Function;
                hook_fn = (void *)Hook_GetProcessAffinityMask;
            } else if (_stricmp(fn, "SetThreadAffinityMask") == 0) {
                if (!orig_SetThreadAffinityMask) orig_SetThreadAffinityMask = (PFN_SetThreadAffinityMask)(ULONG_PTR)iatThunk->u1.Function;
                hook_fn = (void *)Hook_SetThreadAffinityMask;
            } else if (_stricmp(fn, "SetProcessAffinityMask") == 0) {
                if (!orig_SetProcessAffinityMask) orig_SetProcessAffinityMask = (PFN_SetProcessAffinityMask)(ULONG_PTR)iatThunk->u1.Function;
                hook_fn = (void *)Hook_SetProcessAffinityMask;
            } else if (_stricmp(fn, "GetProcAddress") == 0) {
                if (!orig_GetProcAddress) orig_GetProcAddress = (PFN_GetProcAddress)(ULONG_PTR)iatThunk->u1.Function;
                hook_fn = (void *)Hook_GetProcAddress;
            }

            if (hook_fn && iatThunk->u1.Function != (ULONG_PTR)hook_fn) {
                DWORD oldProt = 0;
                if (VirtualProtect(&iatThunk->u1.Function, sizeof(iatThunk->u1.Function), PAGE_READWRITE, &oldProt)) {
                    iatThunk->u1.Function = (ULONG_PTR)hook_fn;
                    VirtualProtect(&iatThunk->u1.Function, sizeof(iatThunk->u1.Function), oldProt, &oldProt);
                    patched++;
                    ts_log("IAT hooked: %s!%s", dllName, fn);
                }
            }
        }
    }
    return patched;
}

/* ---------------- Config & Initialization ---------------- */

static void load_config(HMODULE hSelf) {
    char selfPath[MAX_PATH] = {0};
    GetModuleFileNameA(hSelf, selfPath, MAX_PATH);
    char *slash = strrchr(selfPath, '\\');
    if (slash) *(slash + 1) = '\0';
    else selfPath[0] = '\0';

    snprintf(g_dll_dir, sizeof(g_dll_dir), "%s", selfPath);
    char iniPath[MAX_PATH];
    snprintf(iniPath, sizeof(iniPath), "%sTimeShiftCPUFix.ini", g_dll_dir);
    snprintf(g_log_path, sizeof(g_log_path), "%sTimeShiftCPUFix.log", g_dll_dir);

    g_max_cores     = GetPrivateProfileIntA("TimeShiftCPUFix", "MaxPhysicalCores", 4, iniPath);
    g_disable_ht    = GetPrivateProfileIntA("TimeShiftCPUFix", "DisableHyperThreading", 1, iniPath);
    g_clamp_sysinfo = GetPrivateProfileIntA("TimeShiftCPUFix", "ClampSystemInfo", 1, iniPath);
    g_prefer_pcores = GetPrivateProfileIntA("TimeShiftCPUFix", "PreferPerformanceCores", 1, iniPath);
    g_enable_log    = GetPrivateProfileIntA("TimeShiftCPUFix", "EnableLog", 1, iniPath);

    if (g_max_cores < 1) g_max_cores = 1;
    if (g_max_cores > 4) g_max_cores = 4;

    if (g_enable_log) {
        FILE *f = fopen(g_log_path, "w");
        if (f) {
            fprintf(f, "=== TimeShift CPU & Hyper-Threading Crash Fix (dinput8.dll proxy) ===\n");
            fclose(f);
        }
    }
    ts_log("Config loaded from %s: MaxPhysicalCores=%d DisableHT=%d ClampSysInfo=%d PreferPCores=%d",
           iniPath, g_max_cores, g_disable_ht, g_clamp_sysinfo, g_prefer_pcores);
}

static void init_fix(HMODULE hSelf) {
    if (InterlockedCompareExchange(&g_initialized, 1, 0) != 0) return;

    load_config(hSelf);
    select_physical_cores();

    HMODULE hMain = GetModuleHandleA(NULL);
    int n = patch_module_iat(hMain);
    ts_log("Main executable IAT hooks installed: %d", n);
}

/* ---------------- Real System dinput8.dll Loader ---------------- */

static BOOL CALLBACK load_real_dinput8_cb(PINIT_ONCE InitOnce, PVOID Parameter, PVOID *Context) {
    (void)InitOnce; (void)Parameter; (void)Context;
    char sysDir[MAX_PATH] = {0};
    GetSystemDirectoryA(sysDir, MAX_PATH);
    char fullPath[MAX_PATH];
    snprintf(fullPath, sizeof(fullPath), "%s\\dinput8.dll", sysDir);

    g_real_dinput8 = LoadLibraryA(fullPath);
    if (g_real_dinput8) {
        p_DirectInput8Create  = (PFN_DirectInput8Create) GetProcAddress(g_real_dinput8, "DirectInput8Create");
        p_DllCanUnloadNow     = (PFN_DllCanUnloadNow)    GetProcAddress(g_real_dinput8, "DllCanUnloadNow");
        p_DllGetClassObject   = (PFN_DllGetClassObject)  GetProcAddress(g_real_dinput8, "DllGetClassObject");
        p_DllRegisterServer   = (PFN_DllRegisterServer)  GetProcAddress(g_real_dinput8, "DllRegisterServer");
        p_DllUnregisterServer = (PFN_DllUnregisterServer)GetProcAddress(g_real_dinput8, "DllUnregisterServer");
        ts_log("Loaded system DirectInput8 proxy target: %s", fullPath);
    } else {
        ts_log("ERROR: Failed to load system dinput8.dll from %s (err=%lu)", fullPath, GetLastError());
    }
    return TRUE;
}

static void ensure_real_dinput8(void) {
    InitOnceExecuteOnce(&g_dinput_once, load_real_dinput8_cb, NULL, NULL);
}

/* ---------------- Exported DirectInput8 Proxy Entry Points ---------------- */

HRESULT WINAPI DirectInput8Create(HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID *ppvOut, LPUNKNOWN punkOuter) {
    ensure_real_dinput8();
    /* Re-verify process affinity + main IAT in case a launcher/stub touched IAT after DllMain */
    SetProcessAffinityMask(GetCurrentProcess(), g_phys_mask);
    patch_module_iat(GetModuleHandleA(NULL));
    if (!p_DirectInput8Create) return E_FAIL;
    return p_DirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

HRESULT WINAPI DllCanUnloadNow(void) {
    ensure_real_dinput8();
    return p_DllCanUnloadNow ? p_DllCanUnloadNow() : S_FALSE;
}

HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID *ppv) {
    ensure_real_dinput8();
    return p_DllGetClassObject ? p_DllGetClassObject(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllRegisterServer(void) {
    ensure_real_dinput8();
    return p_DllRegisterServer ? p_DllRegisterServer() : E_FAIL;
}

HRESULT WINAPI DllUnregisterServer(void) {
    ensure_real_dinput8();
    return p_DllUnregisterServer ? p_DllUnregisterServer() : E_FAIL;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        init_fix(hinstDLL);
    }
    return TRUE;
}
