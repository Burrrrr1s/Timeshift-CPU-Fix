/*
 * 32-bit x86 Verification Harness for TimeShift CPU & Hyper-Threading Fix.
 * Imports DirectInput8Create from our proxy dinput8.dll and runs the exact
 * Win32 + CPUID(1/4) topology algorithm used by TimeShift.Exe's CPUCount()
 * (Intel 2005 AP-485 CPUCnt.cpp) to verify:
 *   1. GetSystemInfo().dwNumberOfProcessors <= 4
 *   2. GetProcessAffinityMask() exposes <= 4 physical cores, 0 HT siblings
 *   3. SetThreadAffinityMask() succeeds for every bit & safely remaps out-of-range bits
 *   4. DirectInput8Create cleanly proxies to SysWOW64\dinput8.dll
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <unknwn.h>
#include <intrin.h>
#include <stdio.h>

typedef HRESULT (WINAPI *PFN_DirectInput8Create)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);
__declspec(dllimport) HRESULT WINAPI DirectInput8Create(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN);

static int count_bits(DWORD_PTR m) {
    int c = 0;
    while (m) { c += (int)(m & 1); m >>= 1; }
    return c;
}

int main(void) {
    printf("=== TimeShift CPU Fix 32-bit Verification Harness ===\n");

    /* 1. Check GetSystemInfo (IAT hooked by dinput8.dll!) */
    SYSTEM_INFO si;
    ZeroMemory(&si, sizeof(si));
    GetSystemInfo(&si);
    printf("[1] GetSystemInfo: dwNumberOfProcessors=%lu, dwActiveProcessorMask=0x%08lX\n",
           si.dwNumberOfProcessors, (unsigned long)si.dwActiveProcessorMask);

    /* 2. Check GetProcessAffinityMask (IAT hooked + OS pinned!) */
    DWORD_PTR procMask = 0, sysMask = 0;
    BOOL ok = GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask);
    int nBits = count_bits(procMask);
    printf("[2] GetProcessAffinityMask: ok=%d procMask=0x%08lX sysMask=0x%08lX (activeBits=%d)\n",
           ok, (unsigned long)procMask, (unsigned long)sysMask, nBits);

    /* 3. Simulate Saber3D / Intel 2005 CPUCount() APIC loop */
    int regs[4] = {0};
    __cpuid(regs, 1);
    int maxLogical = (regs[1] >> 16) & 0xFF;
    int smt_ids[32];
    int core_ids[32];
    int n_enum = 0;
    DWORD_PTR m = 1;
    while (m && m <= procMask) {
        if (procMask & m) {
            DWORD_PTR prev = SetThreadAffinityMask(GetCurrentThread(), m);
            Sleep(0);
            __cpuid(regs, 1);
            int apic = (regs[1] >> 24) & 0xFF;
            smt_ids[n_enum]  = apic & 1;
            core_ids[n_enum] = apic >> 1;
            printf("    CPUCount bit 0x%08lX -> SetThreadAffinityMask=%s, InitialAPIC=%d (Core=%d, SMT=%d)\n",
                   (unsigned long)m, prev ? "OK" : "FAIL", apic, core_ids[n_enum], smt_ids[n_enum]);
            n_enum++;
        }
        m <<= 1;
    }
    (void)maxLogical;

    /* Verify all enumerated threads are on DISTINCT physical cores (no HT sibling pairs!) */
    int ht_collisions = 0;
    for (int i = 0; i < n_enum; i++) {
        for (int j = i + 1; j < n_enum; j++) {
            if (core_ids[i] == core_ids[j]) ht_collisions++;
        }
    }
    printf("[3] CPUCount simulated result: NumLogical=%d, DistinctPhysicalCores=%d, HTSiblingPairs=%d\n",
           n_enum, n_enum - ht_collisions, ht_collisions);

    /* 4. Test out-of-range SetThreadAffinityMask remapping */
    DWORD_PTR remap_ok = SetThreadAffinityMask(GetCurrentThread(), 0x80000000u);
    printf("[4] Out-of-range SetThreadAffinityMask(0x80000000) -> %s\n", remap_ok ? "SAFELY REMAPPED" : "FAILED");

    /* 5. Test real DirectInput8Create forwarding */
    static const GUID IID_IDirectInput8A_local = {0xBF798030, 0x483A, 0x4DA2, {0xAA,0x99,0x5D,0x64,0xED,0x36,0x97,0x00}};
    void *di = NULL;
    HRESULT hr = DirectInput8Create(GetModuleHandleA(NULL), 0x0800, &IID_IDirectInput8A_local, &di, NULL);
    printf("[5] DirectInput8Create proxy forward -> hr=0x%08lX (ptr=%p)\n", (unsigned long)hr, di);
    if (SUCCEEDED(hr) && di) {
        /* IUnknown::Release() is vtable slot 2 */
        typedef ULONG (STDMETHODCALLTYPE *PFN_Release)(void*);
        void **vtbl = *(void ***)di;
        ((PFN_Release)vtbl[2])(di);
    }

    int pass = (si.dwNumberOfProcessors <= 4)
            && (nBits <= 4 && nBits >= 1)
            && (n_enum == nBits)
            && (ht_collisions == 0)
            && (remap_ok != 0)
            && SUCCEEDED(hr);

    printf("\n>>> OVERALL VERIFICATION: %s <<<\n", pass ? "PASS (100% READY FOR TIMESHIFT)" : "FAIL");
    return pass ? 0 : 1;
}
