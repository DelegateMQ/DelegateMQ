# Quality and Verification

How DelegateMQ is kept correct across ten OS ports, about thirty transports, and targets from desktops down to a Cortex-M0, and how the same checks apply to a port or transport you add yourself.

Most bugs that matter here compile cleanly on a desktop and only fail on a microcontroller: a heap allocation in an interrupt path, a guarded static that hangs an ISR, a 64-bit atomic that won't link, a dropped message nobody reports. So the library relies on several layers, each catching what the others miss: written rules, automatic checks, tests on real targets, and review.

---

## 1. Written Rules

The library rules are written down, one line each, in [CLAUDE.md](../CLAUDE.md), with the full rules and their reasons in the [`dmq-library`](../.claude/skills/dmq-library/SKILL.md) and [`dmq-rtos-port`](../.claude/skills/dmq-rtos-port/SKILL.md) skills. Among them:

- No heap in library internals: fixed-size containers and the library's own allocators.
- Every failure the library detects reaches the application (a return value, an error callback, a counter or a fault). Nothing is dropped silently.
- ISR-safe code stays ISR-safe: no blocking, no guarded statics, no 64-bit atomics on embedded ports, critical sections only for tiny bounded sites.
- Anything an application might tune is a `DMQ_*` macro, not a buried literal.

The rules are the same for people and coding agents: agents load them automatically in a clone.

## 2. Automatic Checks

| Check | What it catches | Runs |
| :--- | :--- | :--- |
| `scripts/check_rules.py` | iostreams or heap containers in MCU code, atomic read-modify-write, `throw` instead of `BAD_ALLOC()`, raw platform logging, include paths, the self-guarding `.cpp` layout | CI on every push and pull request to `develop` or `master`; after each file edit by a coding agent |
| `scripts/check_objects.sh` | The same bans in compiled embedded objects, where a template or indirect include can't hide them: `__atomic_*`, `__cxa_guard_*`, iostream symbols, `__cxa_throw`, a non-atomic `std::shared_ptr` | CI, on the FreeRTOS, ThreadX and CMSIS-RTOS2 cross-compiles |
| Compile-time guards | Toolchain setups that would silently corrupt memory, such as a single-threaded `libstdc++` under an RTOS | Every build (`#error` in `DelegateOpt.h`) |

An exception to a rule is a `// dmq-allow: <rule> (reason)` comment on the line, so every one is visible and justified.

## 3. Tests

- **CI on every push and pull request to `develop` or `master`** (a pull request merges only when it passes): unit tests on Windows (MSVC), Linux (GCC, Clang) and with sanitizers (ASan, TSan, UBSan), stress tests, embedded cross-compiles, PlatformIO and Qt builds.
- **Full suite** (`build_all.py --full`, run before a release with library changes): every sample, no-RTTI, C++20 and allocator builds, unit tests on big-endian s390x and 32-bit Arm under QEMU, and Cortex-M0, M3, M4, M33 and RISC-V targets under QEMU with hardware timer interrupts.
- **Portable tests** ([`test/portable`](../test/portable/PortableTests.h)): one set of tests written only against the library's portable APIs, run by every OS port sample: cross-thread dispatch, queue full policies, timers, start gates, priorities, stacks, clocks and semaphores.
- **Hardware:** STM32F4 Discovery, a dual-core NUCLEO-H755ZI-Q and a dual-core ESP32-S3, including stress tests with interrupts on both cores.

How each platform is verified is in [Platform Support](../README.md#platform-support); how far each transport has been exercised is in [Transport Verification](../src/delegate-mq/port/transport/README.md#transport-verification). Those tables say what has *not* run yet too.

## 4. Review by Two AI Agents

Changes are also reviewed by two coding agents from different vendors, Claude (Anthropic) and Gemini (Google), each checking the other's work. They don't share the same blind spots.

- **One checklist.** Both review against the same [reviewer checklist](../.claude/agents/dmq-reviewer.md): the library rules first, then ordinary bugs such as races, object lifetime, lock order and byte-level serialization.
- **Read-only, enforced.** The reviewer reads a frozen snapshot of the change and can run only read-only commands. Hooks and settings enforce this, not instructions, and CI tests the guard.
- **Harder review for riskier code.** A change to an OS port, the allocators, timers, ISR helpers or the configuration headers gets the stronger model, and the cross-check by the other vendor's agent before it merges.
- **One report.** When both agents review the same change, their findings come back as one table: duplicates merged, each finding marked with who raised it.
- **Findings are checked, not applied.** Each finding is checked against the code, marked valid, invalid or a decision, and API or design decisions go to the maintainer.
- **No silent gaps when a quota runs out.** Before asking Gemini, the review checks its remaining quota (`agy usage --json`, through `scripts/review_quota.py`). When it's low, or either agent fails on a usage limit, the calling agent's own reviewer does the review instead, and the report's first line says so and when the quota resets, so the cross-check can be asked for again. To check by hand: `agy usage` in a terminal, `/usage` in an interactive Claude Code session.

A coding agent working in this repository also can't destroy work by accident: a hook checks each shell command it runs and blocks force pushes, `reset --hard`, skipping git hooks (`--no-verify`), commits on `develop` or `master`, and destructive GitHub commands (making the repository public, deleting things, merging past the branch rules). CI tests that hook too.

This review adds to the tests; it replaces none of them. The process is in the [`dmq-review`](../.claude/skills/dmq-review/SKILL.md) skill.

The two reviewers find different things. The first review of the review tooling itself, run by both, merged into 17 findings: both caught that a permission pattern for `git diff` also matched `git difftool -x <command>`, which runs any program; only Gemini caught that `git diff` reads a file outside the repository when given its path; only Claude caught that the rule check passed after checking zero files. Each finding was then checked and fixed, with a test. Part of the triage it produced:

<img src="images/review-triage.png" width="640" alt="Review triage: findings from Claude and Gemini, each checked and marked valid, other fix, invalid or decision">

## 5. Extending It Yourself

A new OS port or transport gets the same checks as the built-in ones:

1. Follow the [Porting Guide](PORTING.md) checklist.
2. Run `python scripts/check_rules.py`. Code that only ever runs on a desktop has the exceptions listed under "Port Exception" in `dmq-library`.
3. For an OS port, build an `os/` sample with the [portable tests](../test/portable/PortableTests.h) and run it on the target or under QEMU. For an embedded port, cross-compile it and run `scripts/check_objects.sh` on the object files.
4. With Claude Code, work in a clone or fork of this repository, opened at its root. The rules and skills load on their own, each library file you edit is checked by `check_rules.py` as you write it, and the `dmq-reviewer` agent reviews your port against the checklist. A second review by Gemini needs the Antigravity CLI (`agy`) and is optional. Other agents read [AGENTS.md](../AGENTS.md).

When DelegateMQ is a submodule or package inside your own project, an agent session opened at your project's root doesn't load the library's hooks and agents. Open a session in the DelegateMQ folder for library changes and reviews.

---

DelegateMQ is not certified to any safety standard; see [Safety & Standards Notes](SAFETY.md) for how its design lines up against MISRA C++ concerns and what an integrator would take on.
