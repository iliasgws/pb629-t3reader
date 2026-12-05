# Agent guide: pb629-t3reader

Read this file first. It is the entry point for any agent that works on this
repository.

## What this repository is

A native T3 Code client for the PocketBook Verse (PB629). One C app, built with
the PocketBook InkView library, plus embedded icons and documentation.

This repository holds only the app. The emulator, the SDK, the install scripts
and the stock firmware live in the companion repository `pb629-dev`. Do not add
them here.

Target device: PocketBook Verse, model PB629. Do not add support for other
models.

## Fixed paths

| Item | Path |
|---|---|
| This repo | `~/pocketbook-dev/pb629-t3reader` |
| Companion repo | `~/pocketbook-dev/pb629-dev` |
| Emulator | `~/pocketbook-dev/eink-emulator` |
| SDK 6.10 B288 | `~/pocketbook-dev/SDK-B288-6.10` |
| Built app | `apps/t3reader.app` |
| Install script | `~/pocketbook-dev/pb629-dev/scripts/install.sh` |
| Emulator scripts | `~/pocketbook-dev/pb629-dev/scripts/` |
| T3 Code source | `~/Work/t3code` |
| Public address | `https://t3.oimcloud.myaddr.tools` |
| Gate secret (host) | `~/.config/t3reader/gate.secret` |

## Golden commands

Run these from this repository root.

```sh
make                 # build apps/t3reader.app
make check           # file type, ARM flags, needed libraries
```

Install and test:

```sh
cd ~/pocketbook-dev/pb629-dev
./scripts/emu-start.sh
./scripts/install.sh --serial ../pb629-t3reader/apps/t3reader.app
```

Then open **Apps** on the reader and tap **T3 Code**.

```sh
./scripts/qmp.sh screendump /tmp/screen.png
./scripts/qmp.sh status
./scripts/logs.sh -f
./scripts/emu-stop.sh
```

There is no unit-test suite. Validate with the loop below.

## Validation loop

1. `make`.
2. Start the emulator.
3. Install the app with `--serial`.
4. Open **T3 Code**.
5. Take a screen copy and look at it.
6. Check the sections, project filter, search, settings and refresh.
7. Read the app log for errors.
8. Commit only after the screen looks right.

The screen is 758 x 1024. Always check the top bar, the cards, the bottom of
the list and the scrollbar.

## Source map (main.c, about 2350 lines)

| Lines | Content |
|---|---|
| 1-170 | Includes, constants, structs, globals |
| 174-312 | String helpers, JSON helpers (`jsmn` with parent links) |
| 315-390 | HTTP helpers and the gate header |
| 393-710 | Phone setup page and T3 Connect device login |
| 720-830 | Config load and save |
| 830-910 | Pairing link parser, including `&gate=` |
| 915-1090 | Token exchange, session check, network, relay list |
| 1096-1300 | Shell fetch and thread/project parsing |
| 1303-1505 | Icon cache, text fit, sections, cards, bars |
| 1508-1560 | Search and project matching, content height |
| 1561-1734 | Thread screen, project picker, refresh |
| 1735-1867 | Connect flow, buttons, settings screen |
| 1868-2017 | Dispatch, status screen, thread list entry |
| 2019-2249 | Keyboard, pairing/search callbacks, touch handling |
| 2252-2351 | InkView event handler and `main` |

Read only the range you need. Do not open the whole file for a small change.

## Data model

A thread row keeps:

```text
id, project_id, title, project, updated, started, machine,
settled, snoozed, working
```

A thread is **working** when `status` or `activityRunStatus` is `running`.

Sections are Working, Done, Snoozed and Settled:

- Working: `working`.
- Done: not working, not settled, not snoozed.
- Snoozed: not working, not settled, `snoozedUntil` set.
- Settled: `settledAt` set.

`thread_matches(i)` applies the search text and the project filter. Every
section count, every loop and `measure_content()` must use it.

## Server calls

All calls go to `<base>` and carry the gate header when a secret is saved.

```text
POST /oauth/token
GET  /api/auth/session
GET  /api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1
```

The shell call also needs `x-t3-orchestration-protocol: 2`. Without it the
server answers 400. The gate needs `X-T3-Gate: <secret>`. Without it the public
route answers 403.

## Change recipes

### Add a top bar button

1. Add the Lucide icon (see below).
2. Draw it in `draw_topbar()`.
3. Add its rectangle check in `handle_touch()` before the section checks.
4. Keep the icon positions clear of the search field (ends at 450) and the
   scrollbar (x from 738).

### Add a section

The screen has four sections. `sec_open[4]` and `sec_y[4]` hold state and
screen positions.

1. Add a count in `draw_threads()`.
2. Add the header call with `draw_section()`.
3. Add the item loop, with `thread_matches(i)` and the section rule.
4. Add the same count and height in `measure_content()`.
5. The touch handler already loops over four sections. Extend it if you add
   more.

### Add a Lucide icon

1. Download the SVG from `https://lucide.dev/icons/<name>` into `icons/`.
2. Rasterise it to a black 48 x 48 grayscale PNG.
3. Regenerate `icons_png.h`. The table order is the enum order.
4. Add the enum value at the end, before `IC_COUNT`.
5. Draw with `draw_icon(idx, x, y, size)`.
6. `load_icons()` writes the PNGs beside the config on first run.

Do not reorder the table. Existing enum values would point at the wrong icon.

### Change the app library icon

The launcher ignores `icon.png` in the app folder. It reads:

- `/mnt/ext1/applications/icons/t3reader.bmp` and `t3reader_f.bmp`
- `/mnt/ext1/system/config/desktop/view.json`, key `U_t3reader`
- a group entry, for example in `@General`

BMP rules: 8-bit, at most 106 pixels wide and 128 tall. The row stride is
`((width + 3) / 4) * 4`. A 4-bit image and a 128-pixel square did not load.
Without the group entry the app disappears from the list.

### Change auth or the gate

- `exchange_token()` posts the one-time token and reads `access_token`.
- `check_session()` checks the bearer token.
- `http_get()`, `http_post_form()` and `http_get_shell()` add the gate header.
- The link parser reads `token=` and optional `gate=` from the pairing link.

Never send a request without the gate header when a secret is saved.

### Add a card action

The buttons are drawn but not yet sent. The server commands are
`thread.settle`, `thread.unsettle`, `thread.snooze` and `thread.unsnooze`.
They go over the WebSocket RPC method `orchestration.dispatchCommand`, not over
HTTP. Do not fake success.

The requested interaction is press and hold for 1.5 seconds with a filling
circle, and cancel when the finger moves. Read
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md) before you start.

## Invariants: do not break these

- Keep the target as PB629 only.
- Keep `-mfloat-abi=softfp` in the `Makefile`.
- Keep `SetPanelType(PANEL_DISABLED)` in `EVT_INIT`.
- Keep the CA bundle at `/etc/ssl/certs/ca-certificates.crt`.
- Keep device paths under `/mnt/ext1`.
- Keep the app one binary. Embed assets as C arrays.
- Keep `JSMN_PARENT_LINKS` defined before `jsmn.h`.
- Send the gate header on every request when a secret is saved.
- Show real server data. Do not add sample or fake threads.
- Do not commit `build/` or `apps/`.
- Do not print secrets or tokens in logs or docs.

## Emulator traps

- The stock firmware powers off and locks after a while. Set `poweroff=0`,
  `keylock=0` and `demo_mode_timer=0` in **both**
  `/mnt/ext1/system/config/global.cfg` and `global.cfg.back`. Reboot once.
- The guest network can turn off. Run `/ebrmain/bin/netagent net on`, and
  `ip link set lo up` before testing the setup page.
- The guest address is `10.0.2.15`. The host cannot reach it directly. Test the
  setup page from inside the guest with `curl`.
- The reader can show a standby image. A cold restart clears it.
- Full screen updates flash. Keep partial updates for small changes.

## Known limits

- Settle, Un-Settle and Snooze are not sent to the server yet.
- There is no thread detail or chat screen. It is planned as separate work.
- Swipe scrolling is implemented but not checked on the emulator.
- T3 Connect can list machines but cannot open them. The relay needs a Clerk
  session token with the `t3-relay` audience. Device OAuth tokens are rejected.
  The public HTTPS route avoids the relay.

## Documentation

- `README.md`: what the app does, how to build and install.
- `docs/DEVELOPMENT.md`: the process, decisions, API notes and traps.
- `docs/README.md`: the documentation index.
- `~/Work/t3code`: the T3 Code source. Read
  `packages/contracts/src/environmentHttp.ts` and `orchestrationV2.ts` for the
  server API, and `packages/client-runtime/src` for the client behavior.

Write documents for a smart reader outside programming. Use short sentences.
Put the result first. Define a technical word the first time you use it.
