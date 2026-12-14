# Kate AI 1.1.2

2026-12-14

## ACP agent widgets

- Subagent cards now show live activity, state, and results, bringing ACP
  subagents in line with API-provider subagents.
- Question and suggestion cards behave consistently across providers.
- Workspace workflows in ACP flows are hardened.

## Packaging and CI

- Fix Linux container packaging jobs: install Git before checkout so
  `git ls-files` can stage the source tarball, and pass
  `-c safe.directory` for the read-only tarball listing so root-run
  container jobs no longer fail with "dubious ownership".
- Fix the Windows build after KDE dropped the MSVC 2022 Craft cache
  (26.12 publishes Windows binaries for msvc2026 only): the Windows jobs
  now run on windows-2025 with VS 2026, `windows-build.ps1` selects the
  Craft ABI from the installed Visual Studio, and Craft is configured
  with a subst short-path drive so Qt packages can unpack on a
  binary-cache miss instead of aborting the build.
