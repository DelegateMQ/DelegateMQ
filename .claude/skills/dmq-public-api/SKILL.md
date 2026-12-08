---
name: dmq-public-api
description: "Checklist for a DelegateMQ change users can see. Use when adding or changing a public type or function, a default behavior, a DMQ_* config macro, an error code, a transport or port, or the interop C API (interop/native), and before calling such a change done: lists the docs, samples, wrappers and changelog to update with it."
---

# Changing what users see

A change isn't done until everything below that it touches is updated in the same change. Skip the items it doesn't touch.

## At the API

- Doxygen comment on the public declaration. A default that can stall a thread or drop a message says so in an `@note` (`dmq-library`, "Error Reporting": make the misuse impossible, then loud, then documented).
- New `DMQ_*` macro: `DelegateMQConfig_Default.h`, `DelegateMQConfig_Template.h` (with its doc comment) and the `dmq::` constant in `DelegateOpt.h` (`dmq-library`, "Configuration Constants").
- New public name: not a macro that `Arduino.h` defines (`HIGH`, `LOW`, `min`, `max`, ...).

## Docs

| Changed | Update |
|---|---|
| Anything an application must get right | `docs/APP-GUIDE.md` (its sections, "Pitfalls", "Checklist") |
| A type, its header or when it's available | `docs/REFERENCE.md` |
| Signals, DataBus, interop | `docs/SIGNALS.md`, `docs/DATABUS.md`, `docs/INTEROP.md` |
| A port, transport or serializer | `docs/PORTING.md`, `docs/CHOOSING.md`, the port's README |
| A build option or config macro | `docs/BUILD.md` |
| A pitfall or gotcha | "Known Constraints and Gotchas" in `llms.txt`, plus APP-GUIDE "Pitfalls" |
| API patterns agents generate | `llms.txt` and the user-facing plugin skill `plugins/delegatemq/skills/delegatemq/SKILL.md` |
| A headline feature | `README.md` |

Links in Markdown are relative (`scripts/check_md_links.py` reports GitHub URLs to this repo and missing files). `mkdocs build --strict` must pass (CI `docs.yml`; `mkdocs.yml` holds the nav, so a new doc goes there).

## Samples and interop

- Samples that use the changed API: `example/sample-code/`, `example/sample-projects/`, and their READMEs. They are application code and follow `docs/APP-GUIDE.md`.
- The C API in `interop/native` (`DmqInterop`), `interop/python`, `interop/csharp` and the interop samples (`example/sample-interop`, `example/sample-projects/databus/interop`) change together. Cross-language messages use MessagePack (`MSGPACK_DEFINE`).
- The diagnostic packets (`extras/databus/SpyPacket.h`, `NodePackets.h`, `extras/util/ThreadMonitorSer.h`) are read by more than the C++ consoles: a field added, removed or reordered also changes `tools/mcp/dmq_wire.py` (with a case in `tools/mcp/test_dmq_wire.py`). Add a field at the end and keep the reader accepting packets without it, as `NodeHealthPacket` does with its pool fields, so an older node still decodes. The DmqHeader layout is also decoded by `tools/wireshark/dmq.lua`.

## Changelog

`CHANGELOG.md` (Keep a Changelog), from the user's point of view, in the section for the next release: a bold lead naming the feature, what it does and its defaults, then how it was verified (unit tests, samples, which boards or QEMU targets). A behavior change says what an existing application sees differently.

## Then verify

Skill `dmq-testing`: unit tests, `check_rules.py`, and the samples the change touches.
