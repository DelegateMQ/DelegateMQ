---
name: dmq-testing
description: Testing and verifying DelegateMQ changes. Use when writing or changing tests (test/unit-tests, test/portable, test/stress-tests), running the unit tests or the full suite (build_all.py --full, docker/run.sh, --linux-host), running scripts/check_rules.py or check_objects.sh, or fixing a CI failure.
---

# Testing and verifying DelegateMQ changes

## Where tests live

- `test/unit-tests/`: the unit-test app `delegate_app` (`test/main.cpp`). CMake globs the `.cpp` files there and in `databus/`, `serialize/`, `allocator/`, `dispatcher/` (`CONFIGURE_DEPENDS`), so a new file needs no CMake edit. A new suite is a `void FooTests()` declared `extern` and called in `DelegateUnitTests.cpp`. Fakes go in `mocks/`.
- `test/portable/`: tests built into the OS samples' own test suites (`PortableTests.cmake`, used by `os/freertos`, `threadx`, `cmsis-rtos2`, `posix`, `qt`), so they run on each port.
- `test/stress-tests/`: hardware stress tests (`stm32f4`, `h755`, `esp32s3`); the desktop `STRESS_TESTS` build is a `full_suite.py` variant.

## Conventions

- Call `DataBus::ResetForTesting()` at the top of each test block.
- No `exit(1)` in tests; `return 1` so later suites still run.
- Document synchronous-dispatch assumptions when a test checks results right after `Publish`.
- Document cross-layer exception contracts (e.g. "assumes `RemoteChannel` converts serializer exceptions to `ERR_SERIALIZE`").
- A bug found on real hardware or QEMU gets a test that reproduces it with a fake where one can (mocks for sockets, CAN, UART).
- A call that must fault (`DMQ_ASSERT_TRUE` ends the process) is a death test: a case in `test/unit-tests/databus/DataBusDeathTests.cpp`, which re-runs `delegate_app` with `DMQ_DEATH_TEST=<case>` and checks the child faulted in the expected file (Windows and Linux).
- A change to an error path gets a test that injects the failure: the error is reported once, the object is usable afterwards, and nothing spins. The mocks have switches for this: `MockCanNetwork::failSend` (`CanTransportTests.cpp`), `dmq_netx_mock::RelistenFailure()` (`mocks/netx/nx_api.h`), the TCP simulator's `RcvTimeoFails()`. Add a switch to a mock rather than skipping the test. A native OS call that only fails on a real kernel goes in the portable suite (`test/portable/PriorityPortableTest.h`'s `NativeRejected()`), which runs on each RTOS port.

## Quick loop

```
cmake -B build                  # once, at the repo root
cmake --build build --config Debug --target delegate_app
```

Then run `build/delegate_app/delegate_app` (Windows, multi-config: `build\delegate_app\Debug\delegate_app.exe`). `docs/BUILD.md` has the options (`DMQ_ALLOCATOR`, `DMQ_ASSERTS`, the heap check). `DMQ_TEST=<suite>[,...]` runs only those suites and `DMQ_TEST_REPEAT=N` repeats them (`test/main.cpp`); a crash prints the stacks. Investigating a failure: skill `dmq-debugging`.

## Rule checks (run before committing library changes)

- `python scripts/check_rules.py` (CI `rules.yml`): iostreams, std heap containers, atomic RMW, `throw std::bad_alloc`, raw `ESP_LOGx`/spdlog, direct FreeRTOS includes, includes without the `delegate-mq/` prefix, self-guarding `.cpp` layout, a `/// @file` comment in every header. An exception is a `// dmq-allow: <rule> (reason)` comment on the line or alone above it. `scripts/check_rules_baseline.txt` grandfathers old findings: lower a count when you fix one, never raise it. With file arguments (`check_rules.py src/delegate-mq/<file>...`) it checks only those; the after-edit hook (`scripts/agent_check.py`, in `.claude/settings.json` and `.agents/hooks.json`) runs it that way on each library file an agent edits.
- `python scripts/test_agent_scripts.py` (also in `rules.yml`): the review agents' read-only guard, the critical-change list, the model table and the quota check, and the after-edit hook. Run it after changing any `scripts/review_*.py`, `scripts/review_models.json`, `scripts/agent_check.py`, an agent's `model:` header, or text that might name a model.
- `python scripts/test_agent_guard.py` (also in `rules.yml`): the git guard every agent's shell commands pass through (`scripts/agent_guard.py`). Run it after changing the guard or its hooks.
- `scripts/check_objects.sh [--lock-policy] <file.o>...` (in `embedded_ports_compile.yml`): no `__atomic_*`, `__cxa_guard_*`, iostream or `__cxa_throw` symbols in embedded objects. Add any new embedded compile there.
- Rules the scripts can't see (logging under a lock, capturing lambdas, never dropping without a report) rest on review: skill `dmq-library`.

## Full suite

`python build_all.py --full` builds and runs every sample plus the `test/` variants in `scripts/full_suite.py` (`TEST_VARIANTS`: allocator/asserts, no-RTTI, C++20, stress, sanitizers, QEMU user-mode cross builds) and the QEMU Cortex-M/RISC-V targets. Under `--full` a missing tool or an unbuilt sample is a failure; `full_suite.PENDING` lists what is skipped on purpose. Results: `full-suite-results/<platform>.json`. Builds go in `out/<platform>/...`.

- Resume with `--from N` (steps `scripts/01_*` to `05_*`).
- Linux half: `docker/run.sh --full` on a Linux machine, or from Windows `python build_all.py --linux-host <user@host>` to run both at once (`scripts/remote.py` copies the working tree, uncommitted changes included).
- Board samples (`boards/stm32h755-nucleo`, `boards/stm32-freertos`, `boards/esp32s3-devkitc`) run through their own `run.py` when the board is connected, and are skipped otherwise.
- Machine-specific hosts, ports and build directories: `LOCAL-ENV.md` (gitignored; read it if present).

Details: "Full Test Suite" in `docs/BUILD.md`.

## CI

Workflows in `.github/workflows/`: `cmake_windows`, `cmake_ubuntu`, `cmake_clang`, `cmake_sanitizers`, `cmake_stress`, `cmake_embedded`, `embedded_ports_compile` (cross-compiles with `check_objects.sh`), `platformio`, `qt`, `rules` (`check_rules.py`), `docs` (`mkdocs build --strict`), `dmq_mcp` (the MCP server package, `tools/mcp/`: tests, and on a `dmq-mcp-v*` tag the PyPI and MCP Registry publish; it runs only when `tools/mcp/` or the workflow changes, so it must not be a required check). The build workflows run on pushes and pull requests to `develop` and `master` (`docs` deploys from `master` only): an issue branch isn't CI-tested until its PR into `develop`, so run the rule checks and the relevant local builds first. Rulesets on both branches require those checks to pass before a PR merges.
