# TimeShift CPU & Hyper-Threading Crash Fix v1.0.0

Permanent drop-in fix for **TimeShift (2007)** crashes on modern CPUs with **Hyper-Threading / SMT** and **more than 4 cores** — works on **Steam**, **Retail 1.0–1.2**, and all PC versions without modifying `TimeShift.Exe` or changing BIOS settings.

## What This Fixes (Root Causes)
1. **6-Slot Worker Thread Buffer Overflow (`FUN_00649300` → `FUN_00649280`):** Saber3D's worker-thread array only holds 6 slots (`0..5`), but initializes `GetSystemInfo().dwNumberOfProcessors` entries with no bounds check, corrupting `.data` globals on any 4-core+HT (8-thread) or >4-core CPU.
2. **Broken Xbox 360 6-Thread Frame Path (`FUN_00649930`):** When `dwNumberOfProcessors >= 6`, the engine switches out of the stable PC multi-core loop (`2..5`) into a 6-hardware-thread Xbox 360 path that crashes/deadlocks on PC.
3. **Intel 2005 `CPUCnt.cpp` APIC Enumerator (`FUN_007F5D90`):** Overflows its fixed log buffer on high-thread-count CPUs and breaks when Task Manager affinity leaves `procMask != sysMask`.

## Install
1. Download `TimeShiftCPUFix_v1.0.0.zip`.
2. Extract **`dinput8.dll`** and **`TimeShiftCPUFix.ini`** into your TimeShift `bin` folder (next to `TimeShift.Exe`):
   - **Steam:** `C:\Program Files (x86)\Steam\steamapps\common\TimeShift\bin\`
   - **Retail / 1.2:** `<TimeShift Install Dir>\bin\`
3. Launch TimeShift normally. *(Optional: set `EnableLog=1` in `TimeShiftCPUFix.ini` to write `TimeShiftCPUFix.log` for diagnostics.)*

## SHA-256 Checksums
```
DCD6922056CACEC9A363D0C25C807A445BBB1FC3FA357B58822CBF7FEB8BE642  dinput8.dll
EF1E052AD98B0AB8610E315A83A8C65C1E35E22C34E27433C634307AC19D28E7  TimeShiftCPUFix_v1.0.0.zip
```
