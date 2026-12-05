# Documentation index

| Page | What it covers |
|---|---|
| [../README.md](../README.md) | What the app does, build, install, pairing, gate, icon |
| [DEVELOPMENT.md](DEVELOPMENT.md) | The process we followed, decisions, API notes, traps |
| [../AGENTS.md](../AGENTS.md) | The agent entry point, source map, recipes, invariants |

Screenshots are in [screenshots/](screenshots/).

## Short version

- Target: PocketBook Verse, PB629 only.
- Language: C with InkView.
- Read threads from `/api/orchestration/shell`.
- Read a thread from `/api/orchestration/threads/<id>/transcript`.
- Send a reply and thread actions over the WebSocket RPC
  `orchestration.dispatchCommand`.
- Pair with a one-time token. The public route adds a gate header.
- Follow the reader's inverted-screen setting with one app-wide palette.
- Build with `make`. Install with the `pb629-dev` scripts.
- Validate on the emulator and look at the screen.

## Where the app connects

```text
reader -> HTTPS + X-T3-Gate -> Nginx Proxy Manager -> T3 Code server
```

The LAN case skips the gate.
