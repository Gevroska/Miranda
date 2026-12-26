# Working on Miranda

Write documentation, code comments and review notes in English. Check the current branch, local changes and any instructions in the directories you edit. Preserve unrelated work, upstream licenses and notices.

## Find the relevant guidance

- Start with the [planning index](docs/planning/README.md) and [development guide](docs/development/README.md).
- Use the [decision log](docs/planning/06-decisions-and-questions.md) for product scope and [implementation status](docs/development/STATUS.md) for delivery evidence.
- Follow the [development workflow](docs/development/WORKFLOW.md). Record significant [architecture decisions](docs/development/DECISIONS.md) with their tradeoffs and validation plan.

## Preserve product behavior

- Keep every feature free and preserve Sunshine's supported platforms. Complete the agreed v1 scope before taking on later milestones.
- Enforce permissions on the host. Every paired device, including the first, starts with no access until an administrator grants it in the Web UI.
- Manage client, application and display lifetimes separately. Joining or disconnecting must preserve the application, display and mode for other viewers.
- Keep the captured physical display on. For virtual displays, honor the selected layout and restore the previous layout on cleanup.
- Start with SudoVDA, then compare VDD. Use Nonary/libvirtualgamepad for Windows controller emulation.
- Preserve applications and settings during migration. Report unsupported fields.

## Build and test

- Reuse current Sunshine interfaces. Check version-sensitive behavior against the pinned dependencies and primary documentation.
- Build Windows targets with MSYS2 UCRT64 in a `cmake-build-*` directory. Run `tests/test_sunshine` from that directory. Use `tests/tests_common.h`, the shared fixture and platform guards.
- Use `uv sync --locked`. Update the lockfile only when dependency changes require it. After native edits, run `uv run --locked lb-update-clang-format` and inspect the diff.
- Follow Doxygen conventions. Add localization only to `en` unless the task calls for another locale.
- Add regression tests for changed behavior. Follow the [validation guide](docs/development/VALIDATION.md) and report VM checks, physical streaming and human acceptance separately.

## Review and delivery

- Assign one operator per shared VM, driver installation, capture session, CI run or release.
- Have an independent reviewer check the actual diff and tests for significant changes, especially permissions, pairing, sessions, shared state, drivers, installers, migration and CI.
- Use the repository templates. Report the revision, checks and remaining gaps. Keep credentials, private data and local diagnostics out of commits and artifacts.
- Respect branch protections and required checks. Follow the [release process](docs/development/RELEASING.md) before publishing.
