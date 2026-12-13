# DelegateMQ — Contributor Rules for Claude Code

Rules for modifying the `delegate-mq` library itself: code under `src/delegate-mq/`.

**Scope: these rules are for the library, not for application code that uses it.** Code in `example/`, `test/`, `interop/` samples, `tools/` or a user's own project is application code. It may use `std::vector`, `std::string`, `std::mutex`, lambdas, exceptions and the heap as its own platform allows, and follows [docs/APP-GUIDE.md](docs/APP-GUIDE.md) instead. Before calling new application code done, go through that guide's Checklist item by item: the misses it lists (no `Timer::ProcessTimers()` driver, a discarded connection) fail silently, with no error or log. If this repository is a submodule or dependency of another project, these rules apply only to edits inside `src/delegate-mq/`.

## Skills

The detailed rules are in skills (`.claude/skills/`). Load the matching one before working in its area. After editing a skill, run `python scripts/sync_agent_skills.py` to update the copy in `.agents/skills/` (in Claude Code and agy the after-edit hook does it for you; stage `.agents/skills/` with the skill).

- `dmq-library`: any change to or review of code under `src/delegate-mq/`. The full rules behind the list below, with their recipes (a new `DMQ_*` constant, a new self-guarding `.cpp`, a new allocator type) and reference implementations.
- `dmq-rtos-port`: anything under `port/os/`, `dmq::CriticalSection`, ISR-callable code, `Timer::ProcessTimers()`, Thread exit and stack ownership, FreeRTOS config guards, atomics in embedded code. Holds the per-port ISR verification table.
- `dmq-testing`: writing tests, running the unit tests or the full suite, the rule-check scripts, a CI failure.
- `dmq-debugging`: finding the cause of a crash, hang or intermittent failure, or of a running system's misbehavior: looping one suite, crash stacks, sanitizers, the spy/monitor/thread consoles, the MCP server and its MQTT commands, QEMU and boards.
- `dmq-public-api`: a change users can see (public API, a default, a config macro, an error code, a transport, the interop C API): the docs, samples, wrappers and changelog to update with it.
- `dmq-tools-bridge`: `tools/bridge/`.
- `dmq-release`: releasing a version: the version bump, changelog, release PR, tag, GitHub release and PlatformIO publish.
- `dmq-review`: reviewing a change or a plan: the `dmq-reviewer` agent, a second opinion from the other agent (`agy-review` from Claude Code, `claude-review` from agy), the snapshot and scope, the model, triage and the report format. A review reads and reports: it fixes, builds and runs nothing unless asked.

## Hooks

The hooks and the agents in `.claude/agents/` load only when this repository is the session's root. If your working directory is another project (this file was loaded because you opened a file under a DelegateMQ submodule or dependency), they are not active: tell the developer once, run `python <this repository>/scripts/check_rules.py <file>` yourself after each library edit, and for a review suggest opening a session in this folder ([docs/QUALITY.md](docs/QUALITY.md#5-extending-it-yourself)).

`.claude/settings.json` and `.agents/hooks.json` run `scripts/agent_check.py` after every file edit: an edited library file gets `scripts/check_rules.py`, and its new findings come back in place of the edit's result. Fix them (or add a `// dmq-allow: <rule> (reason)` comment when the exception is real). A Claude Code hook (`scripts/review_model.py --hook`) also makes `dmq-reviewer` start on the critical model (`scripts/review_models.json`) when the change touches RTOS-critical code or the review tooling. New agent types in `.claude/agents/` load only when a session starts.

## Library rules, one line each

Breaking these fails an MCU build or faults on hardware. Details and exceptions are in `dmq-library` and `dmq-rtos-port`.

- No heap in library internals: no `std::vector`, `std::deque`, `std::unordered_*`, `new`/`delete`. Use `std::array`, `xmap`, `xlist`, `xstring`, `xmake_shared`, and `dmq::Mutex`/`LockGuard`/`Clock`/`IThread` instead of `std::mutex`/`lock_guard`/`chrono` clocks/`thread`. Desktop-only transports and OS ports are exempt.
- Include library headers as `"delegate-mq/<path>"` (include root `src/`); a bare name only for the same folder, never `../`.
- Types that `DelegateOpt.h` provides (allocator containers, `dmq::Mutex`/`Clock`, `ByteWriter`/`ByteReader`) are included only through `DelegateOpt.h`, never through their own headers. `dmq::Semaphore` comes from `delegate/Semaphore.h`.
- Every library `.cpp` self-guards (`DelegateSelect.h`, then `#if` on the `Port.cmake` condition) and is listed in `src/DelegateMQ.cpp` and `Port.cmake`.
- A capacity, count or timeout an application might tune is a `DMQ_*` macro, never a bare literal.
- No iostreams in code that can run on an MCU. Log through `DMQ_LOG_*`, never inside a `CriticalSection` or under a lock the log handler could take.
- Allocation failure: `BAD_ALLOC()`. Invariant or capacity violation: `DMQ_ASSERT`/`DMQ_ASSERT_TRUE`. Soft error: `dmq::DelegateError`. No `try`/`catch` outside the OS dispatch loops, except in the exceptions-enabled branch (`__cpp_exceptions` and no `DMQ_ASSERTS`).
- Every failure the library detects reaches the application: a return value, `dmq::ReportError`/`DelegateError`, a `Signal` or counter, or a fault. Never drop a message, skip a call, truncate data or ignore a failed OS/driver/stack call without a report. A full fixed-size container faults by default.
- No capturing lambdas in library internals: bind with `dmq::MakeDelegate(this, &Class::Method)`.
- No 64-bit `std::atomic` in embedded ports, and no atomic read-modify-write in code built for every port. `dmq::CriticalSection` is only for tiny, bounded ISR-safe sites, never a general-purpose lock. No function-local guarded statics on an ISR path (use `detail::ImmortalLock`).
- A `Thread` never frees its own stack or control block while running on it.
- Store every `dmq::ScopedConnection` (`Connect()`/`Subscribe*()` are `[[nodiscard]]`).
- No public name that `Arduino.h` defines as a macro (`HIGH`, `LOW`, `min`, `max`, ...).
- A change to the interop C API (`interop/native`) updates the Python and C# wrappers and the interop samples in the same change.

## Before committing library changes

Run `python scripts/check_rules.py`. For the object-file checks, the test suite and CI, see skill `dmq-testing`.
