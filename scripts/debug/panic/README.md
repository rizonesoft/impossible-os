# Panic / BSOD Test Runners

Test runners for triggering and verifying kernel panics and crash recovery.

## Test Scenarios

| Script | Exception | What it tests |
|--------|-----------|---------------|
| `run-bsod-test.bat` | Deliberate panic | BSOD rendering, crash dump, crash log persist |
| `run-null-deref-test.bat` | #PF (Page Fault) | NULL pointer dereference handling |
| `run-stack-overflow-test.bat` | #DF (Double Fault) | IST-based DF handler, alternate stack BSOD |
| `run-divide-by-zero-test.bat` | #DE (Divide Error) | Arithmetic exception routing |
| `run-crash-recovery-test.bat` | Normal boot | Verify [CRASH-PREV] entries after a crash |

## How to Use

### 1. Build with test flag

Each test needs a compile-time flag (added to the Makefile CFLAGS) or a `boot.conf` setting:

```
-DBSOD_TEST           # Deliberate panic in boot_desktop.c
-DNULL_DEREF_TEST     # NULL pointer read (not yet implemented)
-DDIV_ZERO_TEST       # Division by zero (not yet implemented)
crash_test=9 in boot.conf # A stack run into its guard (double fault)
```

`BSOD_TEST` and `crash_test=9` are implemented. The other flags are placeholders for future crash test instrumentation.

### 2. Run the crash test

Double-click the corresponding `.bat` file. The OS will boot and crash.

### 3. Verify crash recovery

After the crash, run `run-crash-recovery-test.bat` or any normal boot. Check serial output for `[CRASH-PREV]` entries. The log is in RAM: a warm reset keeps it (QEMU `system_reset`, VBox reset, a bare metal reboot), a QEMU that was closed and started again does not.

## Crash Recovery Architecture

```
Crash Boot:  panic_screen() -> klog_crash_persist() -> 128 KiB PMM region + NVRAM address
Next loader: read NVRAM -> check magic + CRC32 -> copy -> boot_info.crash_log_base
Next kernel: klog_crash_recover() -> check the copy -> [CRASH-PREV] on serial
Phase 2:     klog_crash_write_to_disk() -> crash_recovery.log on C:\
```
