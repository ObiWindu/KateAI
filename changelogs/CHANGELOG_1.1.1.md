# Kate AI 1.1.1

2026-12-09

## Responsiveness

- Sending a prompt no longer blocks the editor on workspace inspection. Git
  status is collected in the background and cached, and the project graph
  stale check runs at most once every 30 seconds.
- The project graph is loaded and refreshed on a worker thread, then adopted
  in place, so large workspaces no longer stall the chat panel on startup or
  after edits.
- `SessionStart` and `UserPromptSubmit` hooks run off the GUI thread. A turn
  continues as soon as the hooks finish, and the GUI-thread wait for them is
  capped at 3 seconds when a hook is slow.

## Packaging

- Windows release packaging builds the plugin and the Kate bundle from an
  explicit source directory, so jobs can package an existing release tag.
  Non-zero Craft exits are treated as failures, and the plugin ZIP is always
  produced with PowerShell's `Compress-Archive`.
- The release workflow can rebuild and re-upload Windows assets for an
  existing tag through the `windows_release_tag` manual dispatch input.
- README documents the Windows release assets and how to install the
  standalone `kateai.dll` into a matching Craft/MSVC Kate installation.
