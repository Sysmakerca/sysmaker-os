#pragma once

#include <string>

// Crash reports. On a crash (panic, watchdog) the system writes a core dump to
// the coredump partition (partitions.csv). On the next boot its summary is
// read, and mqtt_link sends it on .../crash once connected:
//   {"firmware":"0.6.0","elf_sha256":"…","task":"mqtt_task","pc":"0x…",
//    "cause":28,"cause_text":"LoadProhibited","vaddr":"0x…",
//    "backtrace":["0x…",…],"corrupted":false,"panic_reason":"…","ts":…,"uptime":…}
// "firmware" is null when the dump is from another build than the running one
// (elf_sha256 says which); "ts" and "uptime" are when it crashed, when known.
// The dump is erased only once the broker has acknowledged the report. A board
// without the partition just has no crash reports.

// Reads the core dump, if there is one. Call once at boot.
void crash_report_load();

// The report to send, or "" when there is none.
std::string crash_report_json();

// Forgets the report and erases the dump, once the broker has it.
void crash_report_erase();

// Notes the board's clock, so a crash report can say when it crashed. Call
// now and then (every minute).
void crash_report_note_time();

// A deliberate crash (cmd/crash), for testing the reports.
[[noreturn]] void crash_report_test_fault();
