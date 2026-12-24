# Changelog

Release notes are published with each GitHub release
(<https://github.com/DataZooDE/anofox-scenario/releases>). This file collects the entries for
the next release while they are being developed; they move into the release notes when the
release is cut.

## Unreleased

- Telemetry obeys `enable_external_access = false`, and a telemetry server that hangs up no longer ends the process
  (SIGPIPE on Linux and macOS). Nothing is sent from CI.
