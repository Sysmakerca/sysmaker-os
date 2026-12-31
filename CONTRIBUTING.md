# Contributing to SysMaker OS

Thanks for helping. SysMaker OS is the firmware every SysMaker device runs,
so a change reaches boards in people's homes: it has to keep working with
the boards and the platform already out there.

## Before you start

- Open an issue for anything bigger than a small fix, so we can agree on the
  approach before you write it.
- The architecture is in [docs/architecture.md](docs/architecture.md), the
  public API in [docs/api.md](docs/api.md), and how a new chip or framework
  fits in [docs/porting.md](docs/porting.md).

## The rules

1. **The wire doesn't change by accident.** Topics, message shapes, the last
   will, QoS and retain flags, the Bluetooth UUIDs, the setup network's
   address and API, the claim signature and the factory data's keys are all
   things the platform and the app rely on. A change to one of them is a
   change to the protocol: say so in the pull request and in
   [docs/changelog.md](docs/changelog.md), and keep the old form working.
2. **The public API stays compatible within a major version.** Add, don't
   rename or remove. The 1.x hooks (`sysmaker/app.h`, `events.h`,
   `debug_log.h`) stay until 3.0.
3. **The core stays portable.** `src/core` is plain C++17: no ESP-IDF,
   FreeRTOS, Arduino or POSIX headers. Everything a chip does goes through
   `src/sysmaker/port.h`, and each port lives under `src/port_*` or
   `ports/`.
4. **No new dependency without asking.** A library, a managed component or a
   tool needs agreement in the issue first.
5. **Nothing secret in the repository**: no keys, certificates, Wi-Fi
   passwords or device IDs of real boards.

## Check your change

The commands are in [docs/cheatsheet.md](docs/cheatsheet.md). Before you open
a pull request:

- The host tests pass, with and without the sanitizers:
  `ports/host/run_tests.sh` and `SANITIZE=1 ports/host/run_tests.sh`.
- `examples/blank` builds with no warnings for the ESP32-S3, ESP32, ESP32-C3
  and ESP32-C6 (ESP-IDF 6.1).
- The Lamp sketch compiles with arduino-cli for the ESP32-S3, if you touched
  `src/` (the Arduino library is the same sources).
- A new behaviour has a test in `ports/host/tests`; a bug fix has a test that
  failed before it.
- If you changed what a maker or user sees, the README or the docs say so,
  and the changelog has a line under the next version.

The CI file (`.github/workflows/ci.yml`) runs the host tests and the four
chip builds on every pull request.

## Style

- C++17, 4-space indent, braces on the same line, `snake_case` for functions
  and variables, `PascalCase` for types, `kName` for constants. Match the
  file you're in.
- No exceptions or RTTI in the core (ESP-IDF builds have them off).
- Allocate at start-up where you can; the boards have little memory and run
  for months.
- Log lines and messages users see are plain English, short and specific.
- Comments say why, not what.

## Licence

SysMaker OS is Apache-2.0 (see [LICENSE](LICENSE) and [NOTICE](NOTICE)). By
sending a pull request you agree that your contribution is licensed the same
way (the licence's section 5).
