# TimeShift (2007) — Native >4-Core & Hyper-Threading Crash Fix

Drop-in 32-bit `dinput8.dll` proxy for **TimeShift** (**Steam**, **Retail 1.0–1.2**, and **all PC builds**) that permanently fixes crashes on modern CPUs with **Hyper-Threading / SMT** and **more than 4 cores** — with zero modifications to `TimeShift.Exe`.

## Exact Root Causes (Decompiled from `TimeShift.exe` 1.2)

Decompiling `TimeShift.exe` 1.2 revealed **three distinct bugs** that trigger whenever a PC has **more than 5 logical processors** (which includes every 4-core CPU with Hyper-Threading = 8 threads, and every modern 6+/8+/12+/16+-core CPU):

1. **Global Buffer Overflow in Worker Thread Pool Init (`FUN_00649300` -> `FUN_00649280`)**
   - Saber3D's worker-thread table at `0x00EC82AC` (`0x24` bytes per entry, bounded at `0x00EC838B` in `FUN_006491A0`/`FUN_00649210`) only has room for **6 slots (`0..5`)**.
   - `FUN_00649300` calls `GetSystemInfo(&si)` and loops `i = 0 .. si.dwNumberOfProcessors - 1` calling `FUN_00649280(i)` **with no bounds check**. On any 8/12/16/24/32-thread CPU, it overflows the 6-slot global table and overwrites adjacent `.data` globals with `CreateEventA`/`CreateThread` handles.
2. **Broken Xbox 360 6-Thread Frame Path (`FUN_00649930`)**
   - The main frame loop branches on `dwNumberOfProcessors`:
     - `< 2`: Single-core path
     - `2..5`: **PC multi-core path** (stable)
     - `>= 6`: **Xbox 360 6-hardware-thread dispatch path** (fires 4 parallel worker events designed for Xenon, causing crashes/deadlocks on PC).
3. **Intel 2005 `CPUCnt.cpp` APIC Enumerator & Fixed Log Buffer (`FUN_007F5D90`)**
   - Walks every bit in `GetProcessAffinityMask()` via `SetThreadAffinityMask()` + `CPUID(1/4)` and `strcat`s an ~85-byte line per logical CPU into a fixed global buffer (`0x010952B8`).
   - Also checks `if (procMask == sysMask)`, which is why simply setting CPU affinity in Task Manager fails: `GetSystemInfo()` still returns `> 5` (still overflowing `FUN_00649300` and entering the broken `>= 6` path in `FUN_00649930`!).

## How This Fix Solves All Three Bugs

- **True Physical-Core Selection:** Uses `GetLogicalProcessorInformationEx(RelationProcessorCore)` to pick up to **`MaxPhysicalCores=4`** physical cores (preferring **P-cores** on hybrid Intel CPUs), taking **strictly 1 hardware thread per physical core** (`0` HT/SMT siblings).
- **OS-Level Process Pinning:** Calls `SetProcessAffinityMask()` in `DllMain` before `WinMain` runs.
- **Dynamic IAT + `GetProcAddress` Hooks (Version-Agnostic):** Hooks `GetSystemInfo`, `GetNativeSystemInfo`, `GetProcessAffinityMask`, `SetThreadAffinityMask`, and `SetProcessAffinityMask` in `TimeShift.Exe` so:
  - `dwNumberOfProcessors` is clamped to `4` (staying safely inside the 6-slot table and always taking the stable `2..5` PC multi-core path).
  - `procMask == sysMask` equals the 4-physical-core mask (`0` HT siblings, only 4 iterations in `FUN_007F5D90`).
  - Out-of-range `SetThreadAffinityMask` calls are safely remapped.
- **Clean DirectInput8 Forwarding:** Proxies `DirectInput8Create` directly to `%SystemRoot%\SysWOW64\dinput8.dll`.

## Installation

1. Download the release ZIP (`dinput8.dll` + `TimeShiftCPUFix.ini`).
2. Copy **both files** into your TimeShift `bin` folder (next to `TimeShift.Exe`):
   - **Steam:** `C:\Program Files (x86)\Steam\steamapps\common\TimeShift\bin\`
   - **Retail / 1.2:** `<TimeShift Install Dir>\bin\`
3. Launch TimeShift normally.
4. *(Optional)* Open `TimeShiftCPUFix.log` in the `bin` folder to verify your detected physical cores and active hooks.

## Building from Source

Requires Visual Studio (x86 C/C++ build tools). Run:
```bat
build.bat
```
Outputs `build\dinput8.dll`, `build\TimeShiftCPUFix.ini`, and `build\test_cpu_fix.exe`.

## License

MIT License — free to share, fork, and bundle with TimeShift community patches.
