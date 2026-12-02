# Kate AI 1.1.0

2026-12-02

## Models and agent recovery

- API providers use model metadata to discover context windows, output limits,
  and supported reasoning efforts where available. The model picker and
  composer reflect the active provider and model.
- Requests use the selected model's provider protocol, including native Gemini
  thinking controls and reasoning-effort settings for compatible APIs.
- Model discovery respects configured endpoints, including local
  OpenAI-compatible servers bound to a loopback address.
- After repeated calls or tool failures, the agent can try a different
  approach and check progress against the outstanding goal.

## ACP and the chat panel

- Questions and suggestions render as dedicated cards. ACP question answers
  return to the waiting session, and suggestion actions update the editor.
- The Agent Team can delegate through ACP. Subagent cards show live tool
  activity, progress, and results.
- ACP startup prefers installed agent CLIs and keeps the registry's pinned
  fallback. Kate probes for models and reasoning efforts before authentication
  where the agent supports it.
- Long sessions retain a bounded set of live transcript widgets when chat
  history is restored.

## Reliability and packaging

- Project graph indexing and SQLite cache loading do less work, and shared
  workspace services reduce duplicate allocations and network managers.
- ACP host calls have bounded lifetimes. Policy and sandbox enforcement,
  credential handling, and cleanup of canceled requests are more reliable.
- The macOS `.dmg` ships Kate with the plugin already present. The release
  workflow mounts the image to verify that the plugin is installed in a
  KTextEditor plugin directory and has no Craft build-tree dependencies.
