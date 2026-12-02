# Launch apps from the Web UI

P4c covers authenticated app launches without a video client under T21. The **Launch on host** action on the Apps page targets the selected application's UUID. Starting the same active application reports its existing run. A conflicting application, reservation or display source prevents replacement.

The first slice starts apps that can use the existing desktop. On Windows, Miranda checks that a native desktop path is active. It supplies a 1920 × 1080, 60 Hz SDR fallback to the app and its commands when there is no client mode. If the configuration requires display preparation, Miranda reports that the setup is unavailable for host launch. An eligible paired viewer uses the usual admission path and may take custody of the same running application.

An authenticated Stop remains reachable while the host is preparing an app. Cancellation drains the tracked preparation child and applies completed undo steps in reverse order. The main application uses its owned process group. Independently launched commands and descendants outside that ownership retain their own lifecycle.

## Validation

Independent reviews accepted the process, session ownership and Web changes. The Windows UCRT64 host and test executable built at `fc2aae04`. All 25 launch tests and 35 ordering tests passed, including authenticated launch, CSRF enforcement, repeated and conflicting launches, concurrent Stop and cancellation cleanup. All 355 Web tests and the production Web build passed on the reviewed Web candidate. The published production files reproduce those inputs.

The hosted ARM64 follow-up explicitly discards the return value in one exception assertion. The POSIX rollback test now checks for end of file after reading the descendant's startup marker and uses a test-owned process group visible inside a PID namespace. It checks that rollback reaps the primary, stops the original group's descendant before either process times out, and leaves the alternate group's keeper running.

Hosted platform checks, installed-host use and joining from a real paired client remain pending. Display configurations that require preparation remain outside this slice.
