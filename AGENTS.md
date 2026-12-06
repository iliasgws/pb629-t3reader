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

## Source map (main.c, about 6620 lines)

| Lines | Content |
|---|---|
| 1-315 | Includes, structs, palette macros, globals |
| 316-940 | String, JSON, HTTP helpers and setup page |
| 941-1345 | Config, pairing, auth, T3 Connect |
| 1346-1690 | Shell fetch and thread/project parsing |
| 1691-3998 | Transcript, work groups, attachments, subagents, assets, watch, live stream |
| 3999-4640 | Thread opening, actions, hold, composer |
| 4642-6075 | Drawing: top bar, threads, settings, work groups, chat items, image |
| 6076-6466 | Keyboard, pairing/search callbacks, touch handling |
| 6467-6620 | InkView event handler and `main` |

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

A chat row keeps its kind, text, secondary detail, time, message id, expanded
state and measured height. Kinds are user, assistant, tool, file, error, notice
and reasoning.

## Server calls

All calls go to `<base>` and carry the gate header when a secret is saved.

```text
POST /oauth/token
GET  /api/auth/session
GET  /api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1
GET  /api/orchestration/threads/<id>/transcript
POST /api/auth/websocket-ticket/rpc
GET  <base>/ws?orchestrationProtocol=2&frameParts=1&wsTicket=<ticket>  (upgrade)
orchestration.subscribeThread                                (over the upgrade)
```

The shell and transcript calls need `x-t3-orchestration-protocol: 2`. Without
it the server answers 400. The gate needs `X-T3-Gate: <secret>`. Without it the
public route answers 403. The app keeps the upgraded socket open for the
thread it shows.

The platform libcurl has no `ws` or `wss` protocol. `ws_open()` performs the
HTTP upgrade and `ws_send_frame()` writes masked frames over a TLS connection
opened with `CURLOPT_CONNECT_ONLY=1`. Do not replace this with `curl_ws_send`:
the device build answers `CURLE_UNSUPPORTED_PROTOCOL`.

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

### Open a thread

A tap on a thread card or a compact settled row calls `open_thread(i)`. It
saves `scroll_y` in `list_scroll_saved`, sets `ST_THREAD`, and loads the
transcript. The small project badge on a full card still sets the project
filter. Keep both actions.

`close_thread()` frees the transcript, restores the saved list scroll and
returns to `ST_CONNECTED`.

### Add a chat item type

1. Add a kind to `chat_kind` if needed.
2. Read it in `parse_chat_item()`.
3. Measure it in `chat_measure_item()`.
4. Draw it in `draw_chat_item()`.
5. Use `COL_FG` for body text and `COL_2` for labels and tool calls.

Never invent a message. If the server accepted a message but the transcript
does not show it yet, show the acknowledged text with the "Queued" label.

### Thread actions and press and hold

The action sheet stores the thread **id** in `sheet_id`, never a list index.
The list can reorder after a command, so every draw and every action resolves
the id again. Do not store an index across a refresh.

`thread_do_action()` builds the real command payload and calls
`ws_run_payload()`. The actions are:

```text
thread.pin / thread.unpin
thread.settle / thread.unsettle (reason: user)
thread.snooze (snoozedUntil) / thread.unsnooze (reason: user)
thread.metadata.update (title)
thread.mark-unread
thread.archive / thread.unarchive
thread.delete
```

A hold anywhere on a thread card or compact row opens the action sheet. The
Snooze, Settle and project badge areas are not exceptions. Hold zones start in
`touch_hold_start()` on `EVT_POINTERDOWN`. The timer
`hold_tick()` draws a ring that fills from the bottom and runs the action at
1.5 seconds. A move over 20 pixels or an early release cancels. The ring is
small, so only that area uses `PartialUpdate()`. `hold_fired` stops the release
from also acting as a tap.

Mark unread only appears when `latestRunCompletedAt` is set. The server refuses
it for a thread with no completed run.

### Chat item actions

`draw_chat_item()` records tappable rectangles in `chat_zones`. Touch handling
reads them before the reasoning rows and the composer.

- Approval option: `runtime-request.respond` with `decision`.
- Question option: `runtime-request.respond` with `answers {questionId: value}`.
- Free answer: `OpenKeyboard()` and the same command with the typed text.
- Retry: `prepared-run.retry` with the item's `runId`.
- Stop: `run.interrupt` with `holdQueue: true` and the last item's `runId`.

Rebuild the transcript after every action and show the result in
`chat_status`. Never report success without the server answer.

### Archived threads

The normal shell omits archived threads. The app remembers the threads it
archives in `local_archived[]` and shows them in the Archived section. The
`orchestration.getArchivedShellSnapshot` RPC is attempted too, but this paired
token did not receive an answer. Do not treat that RPC as required for the
section to work.

### Work groups and the visible window

Consecutive reasoning, command and file items become one collapsible work
group. `build_work_groups()` sets `group_head`, `group_count`, the summary
("Worked for 5m 38s", "Used N tools", "Working for …") and marks the children
`skip`. The drawing pass skips children and expands them below the head.

The transcript opens on the last five non-work messages. `chat_visible_start`
is the first visible item. The first row is **Load older messages**; a tap
moves the start back by ten items and recalculates. Keep the window when the
user is scrolled up, and pin it to the newest five when the user is at the
bottom.

### Live updates and fallback refresh

The open thread keeps a WebSocket subscription to
`orchestration.subscribeThread`. `start_thread_stream()` gets a one-time
ticket and opens the manual TLS upgrade. The worker joins the parts of each
frame and queues the whole frame. The UI thread applies it. A snapshot merges
its rows by item id, so the older rows stay. Each event replaces one row. The
request sets `frameParts=1`, so the server splits a large frame into parts of
48 KB. A frame is a data source now, not only a signal.

The list keeps a second subscription to `orchestration.subscribeShell` while
it is visible. The worker applies the snapshot and later `thread.updated`,
`thread.removed`, `project.updated` and `project.removed` items to a private
copy. `shell_shadow_take()` copies that copy to the screen list.

The stream reconnects after 3 seconds when the connection closes. Closing the
thread or opening another thread increments `stream_gen`; the old worker
stops. `shell_gen` does the same for the list.

`app.refresh_ms` is the fallback poll. It comes from Settings and from
`refresh_ms` in `config.json`. The default is 5000 ms. The range is 100 to
600000 ms. `thread_refresh_tick()` re-arms itself with the current value and
fetches the transcript only while the thread is working. A silent fetch keeps
the old screen until the new one is parsed. It pins to the bottom only when
the user was already there. **Load older messages** clears
`chat_latest_window`; the fallback refresh must not reset an older window back
to the newest five.

### Inline images and zoom

`assets.createUrl` with an `attachment` resource returns a signed relative
URL. `load_thumbnails()` downloads up to six images at 240 x 160 for the
message bubble. `open_attachment()` downloads the full image at up to 1400
pixels. A double tap on the viewer toggles between fit and natural size.
`LoadJPEG` needs brightness 64 and contrast 128. Zero made the image black.

### Subagents

A transcript `subagent` item becomes a card with the subagent title, its prompt
or progress, and a result summary. The card stores `childThreadId`. A tap
opens the child transcript by id, even when the normal shell hides idle
subagents. The back arrow restores the parent thread and its visible window.
The child transcript is parsed with the same code, so its `todo_list` items
show as Plan blocks.

### Waiting on a command

A `command_execution` item with `status: running` sets `running`. The active
work group summary becomes **Waiting on a command**, or **Background command
running** for a monitor. The expanded command row shows `Running:` or
`Background:` in full foreground text.

### Completion notification

There is no notification API in libinkview. A background watcher thread polls
the shell every 5 seconds while the opened thread is working. When the run
ends, it calls `Message()` only if `IsTaskActive()` is 0. A process without a
screen makes `Message()` forward `REQ_MESSAGEBOX` to the task manager. If the
firmware suspends the app, no notification arrives. Do not promise more.

### Add a Lucide icon

1. Download the SVG from `https://lucide.dev/icons/<name>` into `icons/`.
2. Rasterise it to a 48 x 48 grayscale PNG with alpha.
3. Make three more copies: white on black, dark gray on white, light gray on
   black, in `icons/w/`, `icons/g/` and `icons/lg/`.
4. Regenerate `icons_png.h`. It holds four tables in enum order.
5. Add the enum value at the end, before `IC_COUNT`.
6. Draw with `draw_icon()` for primary icons or `draw_icon_soft()` for
   secondary ones.
7. `load_icons()` writes every colour set beside the config on first run.

Do not reorder the tables. Existing enum values would point at the wrong icon.

### Change the palette

`palette_update()` reads `screen_mode_inverted` and `night_mode` from the
InkView global config. `COL_BG`, `COL_FG`, `COL_2` and `COL_LINE` are the only
drawing colours. A background fill must use `clear_canvas()`, not
`ClearScreen()`. Do not hard-code black, white or a gray in a draw call.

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
- Show real server data. Do not add sample or fake threads or messages.
- Keep the whole screen on one palette. Icons must come from the matching
  colour set.
- Keep the manual WebSocket upgrade. The device libcurl has no `ws`/`wss`.
- Store a thread id in the action sheet, never a list index.
- Use the last pointer-move position for a swipe. `EVT_POINTERUP` alone can
  report the start position.
- Keep the 1.5 second hold and its partial update.
- Keep the WebSocket subscription as the primary update path.
- Keep the fallback poll. Do not remove it or describe it as the only update
  path.
- Keep the last-five window and the Load older row.
- Keep subagent cards tied to `childThreadId`. Do not add fake child threads.
- The notification is best-effort. Do not claim it works when the OS suspends
  the app.
- Refresh the list after every thread command. Report the server error.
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
- Dark mode is `screen_mode_inverted=1` in **both** `global.cfg` and
  `global.cfg.back`, then a reboot. The system inverts its own screens, so the
  app must invert its palette too.
- A reboot can show a PIN screen. The emulator stores its PIN settings in
  `/mnt/secure/pin_config.cfg`. Disable it only for testing.
- The guest network can turn off after reboot or idle. Turn it on again before
  a transcript or send test.

## Known limits

- Swipe scrolling is checked on the emulator, not on a physical device.
- A follow-up sent during a run is queued. The app marks it "Queued" and the
  message joins the transcript after the current turn.
- The live path applies the snapshot and the events. The app reads the full
  transcript over HTTP only for an unknown event, a bad frame, or a failed
  parse. The fallback poll is a second path to the same data.
- The stream and its reconnect after a network drop were tested on the
  emulator with a 60 second fallback. A server restart was not tested.
- The emulator has no multitasking, so `IsTaskActive()` is always 1 and the
  floating notification cannot be tested there. The in-app "Run finished."
  line is the foreground path.
- A background notification depends on the firmware keeping the app alive.
  PocketBook can suspend a background app.
- This account has no pending approval or `proposed_plan` item. The renderer
  and commands exist, but they were not exercised against real data.
- No pending question existed during the test. Answered questions render; the
  option and free-answer zones are implemented but untested live.
- Stop is drawn for a working thread. It was not pressed because it would stop
  the agent run that was doing the test.
- `orchestration.getArchivedShellSnapshot` returned no frame for this paired
  token. Unarchive works for threads archived in the same app session through
  `local_archived[]`.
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
