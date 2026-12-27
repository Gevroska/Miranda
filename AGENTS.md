# Miranda

Write responses, documentation, notes and code comments in English.

When referring to the project owner, use only `Gevroska`.

## Start here

Work from the active checkout. Check its branch, local changes and nested instructions. Preserve unrelated work and upstream notices.

Use the checkout’s [planning index](docs/planning/README.md) and [development guide](docs/development/README.md). The [decision log](docs/planning/06-decisions-and-questions.md) defines scope. [Status](docs/development/STATUS.md) records verified progress. Follow the relevant [workflow](docs/development/WORKFLOW.md), [validation](docs/development/VALIDATION.md) and [release](docs/development/RELEASING.md) guidance.

## Coordination

- Use GPT-6.3 Astra (`gpt-6.3-astra`) at `high` by default, including for the coordinator. Use `xhigh` to scope complex or ambiguous work and for focused architecture decisions, critical reviews or difficult blockers. State why and what result you need.
- Delegate distinct tasks when useful. The coordinator verifies the integrated result. Have an independent reviewer check the actual diff and tests for significant or critical changes, including shared state.
- Assign one operator per shared VM, driver, capture, CI run or release. Ask Gevroska about unresolved product choices.

## Product rules

- Finish the agreed v1 scope first. Keep every feature free and preserve Sunshine platform support.
- Enforce permissions on the host. Every paired device, including the first, needs an explicit administrator grant before use.
- Manage client, application and display lifetimes separately. Joining or disconnecting must preserve the application, display and mode for other viewers.
- Keep the captured physical display on. For virtual displays, honor the chosen layout and restore the previous layout on cleanup.
- Start with SudoVDA, then compare VDD. Use Nonary/libvirtualgamepad for controllers.
- Preserve applications and settings during migration. Report unsupported fields.

## Implementation and verification

- Reuse current Sunshine interfaces. Check version-sensitive behavior against pinned dependencies and primary documentation.
- Build Windows targets with MSYS2 UCRT64 in `cmake-build-*`. Run `tests/test_sunshine` from the build directory. Use `tests/tests_common.h`, the shared fixture and platform guards.
- Use `uv sync --locked`. Update the lockfile only when dependencies change. After native edits run `uv run --locked lb-update-clang-format` and check the diff. Follow Doxygen conventions and localize in `en` only unless requested.
- Add regressions for changed behavior. Distinguish VM results from physical streaming and human acceptance. Report untested cases explicitly.
- Check outgoing diffs and artifacts for secrets, private data and local diagnostics before publication.
