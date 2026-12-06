# PB629 T3 Code Reader

A native T3 Code client for the PocketBook Verse (PB629) e-reader.

The app is written in C with the PocketBook InkView library. It shows and
filters your T3 Code threads on the e-ink screen. The agent still runs on your
computer. The reader is the client.

Target device: PocketBook Verse, model PB629. Do not expect it to run on other
models.

**For agents:** read [AGENTS.md](AGENTS.md) first. It has the source map,
change recipes, invariants and the validation loop. The documentation index is
[docs/README.md](docs/README.md).

## Screenshots

![Thread list](docs/screenshots/home.png)

![Thread chat](docs/screenshots/chat.png)

| Dark home | Dark chat with a queued reply |
|---|---|
| ![Dark home](docs/screenshots/home-dark.png) | ![Dark chat](docs/screenshots/chat-dark.png) |
| **Expanded reasoning** | **Empty thread** |
| ![Reasoning](docs/screenshots/chat-reasoning.png) | ![Empty](docs/screenshots/chat-empty.png) |
| **Thread actions** | **Hold progress** |
| ![Actions](docs/screenshots/actions.png) | ![Hold](docs/screenshots/hold.png) |
| **Snooze choices** | **Dark actions** |
| ![Snooze](docs/screenshots/snooze-menu.png) | ![Dark actions](docs/screenshots/actions-dark.png) |
| **Plan** | **Question** |
| ![Plan](docs/screenshots/plan.png) | ![Question](docs/screenshots/question.png) |
| **Attachments** | **Error and retry** |
| ![Attachments](docs/screenshots/attachments.png) | ![Error](docs/screenshots/error.png) |
| **Work groups** | **Last five messages** |
| ![Work groups](docs/screenshots/work-groups.png) | ![Last five](docs/screenshots/last-five.png) |
| **Inline image** | **Full image** |
| ![Inline image](docs/screenshots/inline-image.png) | ![Image viewer](docs/screenshots/image-viewer.png) |
| **Zoomed image** | **Fallback refresh setting** |
| ![Image zoom](docs/screenshots/image-zoom.png) | ![Fallback refresh setting](docs/screenshots/refresh-setting.png) |
| **Subagents** | **Subagent thread** |
| ![Subagents](docs/screenshots/subagents.png) | ![Subagent thread](docs/screenshots/subagent-thread.png) |
| **Waiting on a command** | **Custom fallback delay** |
| ![Waiting](docs/screenshots/shell-waiting.png) | ![Custom fallback delay](docs/screenshots/refresh-custom.png) |

| Working section | Project picker |
|---|---|
| ![Working](docs/screenshots/working.png) | ![Projects](docs/screenshots/projects.png) |
| **Settings** | **Filtered list** |
| ![Settings](docs/screenshots/settings.png) | ![Filtered](docs/screenshots/filtered.png) |

The app also has its own icon in the reader's app library:

![App library](docs/screenshots/app-library.png)

## What works

- Pair with a T3 Code server through a one-time pairing link.
- Pair through a public HTTPS address with a secret gate header.
- Save the server, the access token and the gate secret on the reader.
- Reconnect by itself after a restart.
- Show real threads from the server, grouped as Working, Done, Snoozed,
  Settled and Archived.
- Show a running thread with a dashed circle and the elapsed time. The time
  updates every minute.
- Collapse and expand each section. The scroll position stays.
- Scroll with the page buttons, a swipe, or a click on the scrollbar.
- Filter by project from the folder icon or from the project badge on a card.
- Search threads by title, project or machine name.
- Open a thread from a card or a settled row. The list scroll position is kept.
- Show the real transcript: user messages, assistant messages, tool calls,
  file edits, errors and notices. Long text wraps.
- Group reasoning, commands and file edits into one **Worked for …** or
  **Used N tools** row. Tap the row to expand the details.
- Open on the last five messages. Tap **Load older messages** for more.
- Show image attachments as low-resolution thumbnails in the message.
  Tap one to open the full image. Double-tap the full image to zoom or fit.
- Receive list changes live over `orchestration.subscribeShell` while the
  thread list is open. New threads, status changes and archived threads appear
  without a refresh.
- Receive thread updates live over `orchestration.subscribeThread` while the
  thread is open. The snapshot and each event update the rows in place.
- Keep a fallback refresh. The delay is set in Settings → Fallback refresh,
  from 100 ms to 10 minutes. The default is 5 seconds.
- Show the thread title, project, machine, status and relative time.
- Send a follow-up from the composer. The app gets a WebSocket ticket, opens
  the socket, and sends `message.dispatch`.
- Show a reply that the server queues behind the current run as **Queued**.
  When the transcript catches up, the real message replaces it.
- Long-press a thread to open the action sheet. Hold the ring for 1.5 seconds
  to run an action.
- Pin and unpin, settle and un-settle, snooze (1 hour, tonight, tomorrow, next
  week) and wake, rename, mark unread, archive and unarchive, and delete with
  confirmation. Every action sends a real server command and refreshes the
  list.
- A hold anywhere on a card opens the full sheet, including the Snooze,
  Settle and project badge areas.
- Show plans (including todo lists), questions and answers, attachment names
  and sizes, errors with Retry, and queued messages.
- Show subagents as cards. Tap one to open its own thread. The child thread
  uses the same view, including its Plan and todo-list blocks.
- Show **Waiting on a command** or **Background command running** in the active
  work group.
- Send a best-effort completion notification when the app is open in the
  background.
- Show the run status and a Stop button near the composer.
- Follow the reader's dark mode. One palette covers the whole app.
- Show connection and machine details in Settings.
- Set the fallback refresh delay in **Settings → Fallback refresh**.
- Refresh the thread list.
- Appear as **T3 Code** with the T3 icon in the app library.

## What does not work yet

- The composer sends text only. It does not send files or pictures.
- An event that this build does not know, or a broken frame, makes the app read
  the transcript over HTTPS once. The live path is the normal path.
- This account had no pending approval or proposed plan during the test. The
  renderers and commands exist, but they were not exercised with real data.
- Approve and Deny buttons are built from the server's approval options. No
  live approval was available to press.
- Mark unread needs a completed run. The server refuses it for an empty thread.
- Unarchive works for threads archived during the same app session. The
  archived-thread RPC did not answer for this paired token.
- Stop was not pressed during the test because it would stop the test run.
- The floating completion notification is best effort. The emulator has no
  multitasking, so it cannot be tested there. The reader may suspend a
  background app.
- The stream and its reconnect after a network drop were tested on the
  emulator with a 60 second fallback. A server restart during an open thread
  was not tested.
- The T3 Connect relay can list machines but cannot open them. See
  [T3 Connect](#t3-connect).
- Touch swipe scrolling is checked on the emulator, not on a physical device.

## How it connects

```text
PocketBook reader
    |  HTTPS + X-T3-Gate
    v
Nginx Proxy Manager on the always-on Proxmox host
    |  LAN
    v
T3 Code server on the gaming computer (port 3773)
```

The gaming computer accepts no inbound connection. Only the Proxmox host is
public, on port 443. The gate rejects a request that does not carry the secret
header.

For the LAN-only case, the reader can talk to the server directly. No gate is
needed then.

### Pairing

1. On the T3 Code host, run `t3 pair`.
2. Copy the link. It looks like
   `http://192.168.1.30:3773/pair#token=ABCD1234`.
3. Open the reader's setup page, or type the link into the reader.
4. The app exchanges the one-time token at `/oauth/token` for a 30-day access
   token.
5. It checks `/api/auth/session` and shows **Connected**.

For the public address, add the gate secret to the link:

```text
https://t3.example.com/pair#token=ABCD1234&gate=SECRET
```

The app reads both parts. It saves the secret and sends `X-T3-Gate: SECRET` on
every request.

### Thread data

```text
GET /api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1
    Authorization: Bearer <access token>
    X-T3-Gate: <secret>
    x-t3-orchestration-protocol: 2
```

The app reads `threads` and `projects` from the JSON. It draws the real data.
If the server is off or the request fails, the list does not appear.

### Thread transcript

```text
GET /api/orchestration/threads/<threadId>/transcript
    Authorization: Bearer <access token>
    X-T3-Gate: <secret>
    x-t3-orchestration-protocol: 2
```

The app reads `items` and draws the real message types. It does not make up
messages. If the server accepts a reply but the transcript has not caught up
yet, the app marks that reply as **Queued**.

### Send a reply

The device build of libcurl has no `ws` or `wss` protocol. The app gets a
short-lived ticket, opens a TLS connection, performs the WebSocket upgrade
itself, and writes masked frames.

```text
POST /api/auth/websocket-ticket/rpc
    Authorization: Bearer <access token>
    X-T3-Gate: <secret>

GET /ws?orchestrationProtocol=2&wsTicket=<ticket>
```

The command is `orchestration.dispatchCommand` with a `message.dispatch`
payload. The server answers `Success` with a sequence number.

### Live thread updates

While the thread list is open, the app keeps a second socket open and
subscribes:

```text
orchestration.subscribeShell {"omitIdleSubagents": true, "omitOlderSettled": true}
```

The first frame is the shell snapshot. Later frames are `thread.updated`,
`thread.removed`, `project.updated` and `project.removed` items. The app
applies each item to a private copy of the list, then the screen copies it.
Working, Done, Snoozed, Settled and Archived all follow the same rules as the
HTTP shell fetch.

While a thread is open, the app keeps the socket open and subscribes:

```text
orchestration.subscribeThread {"threadId": "<threadId>"}
```

The first frame is a bounded snapshot. The app merges its rows by item id, so
the older rows from the first load stay. Later `turn-item.updated` and
`message.updated` events replace one row. A new item is placed by its ordinal.
The last-five window, the scroll position and the Load older row are kept.

Both subscriptions use `frameParts=1`, so the server splits a large frame into
parts of 48 KB. The app joins the parts before it parses them.

If a socket closes, the app reconnects after 3 seconds. It asks for a fresh
snapshot, because it does not keep a resume cursor. The HTTP fetch still runs
for an unknown event, a bad frame, or a failed parse. The fallback refresh
still runs while the agent works.

### Thread actions

The action sheet uses the same RPC. It sends real commands for pin, settle,
snooze, rename, mark unread, archive and delete. The pause before an action is
1.5 seconds. The ring shows the time and cancels when the finger moves.

```text
thread.pin / thread.unpin
thread.settle / thread.unsettle
thread.snooze (snoozedUntil) / thread.unsnooze
thread.metadata.update (title)
thread.mark-unread
thread.archive / thread.unarchive
thread.delete
```

## Build

The build uses the PocketBook SDK 6.10 for B288. The default path is
`~/pocketbook-dev/SDK-B288-6.10`. Override it with `SDK=`.

```sh
make
make check
```

The output is `apps/t3reader.app`, an ARM 32-bit soft-float binary.

## Install and test in the emulator

The emulator and its scripts live in the `pb629-dev` repository.

```sh
cd ~/pocketbook-dev/pb629-dev
./scripts/emu-start.sh
./scripts/install.sh --serial ../pb629-t3reader/apps/t3reader.app
```

Then open **Apps** on the reader and tap **T3 Code**.

Useful commands:

```sh
./scripts/qmp.sh screendump /tmp/screen.png
./scripts/logs.sh -f
./scripts/emu-stop.sh
```

### Emulator notes

- The emulated reader uses `10.0.2.15`. The host cannot reach it directly.
  Test the setup page from inside the guest.
- The guest network can be off. Turn it on with
  `/ebrmain/bin/netagent net on`, and bring up loopback with
  `ip link set lo up`.
- The stock firmware powers the guest off after a while. To stop that, set
  `poweroff=0`, `keylock=0` and `demo_mode_timer=0` in both
  `/mnt/ext1/system/config/global.cfg` and `global.cfg.back`. Reboot once.
- The setup page listens on port 8099 on the reader.

### Setup page

The app serves a small page on the reader's local address:

```text
http://<reader-ip>:8099/
```

Open it on a phone. Paste the pairing link. No typing on the e-ink keyboard.

Inside the emulator, test it with:

```sh
./scripts/guest.py "curl -s -X POST --data-urlencode 'url=https://host/pair#token=TOKEN&gate=SECRET' http://127.0.0.1:8099/pair"
```

## App library icon

The reader launcher does not use `icon.png` inside the app folder. It uses a
BMP pair and an entry in `view.json`.

1. Copy `t3reader.bmp` and `t3reader_f.bmp` to
   `/mnt/ext1/applications/icons/`.
2. Add an entry to `/mnt/ext1/system/config/desktop/view.json`:

```json
"U_t3reader": {
  "path": "/mnt/ext1/applications/t3reader.app",
  "title": "T3 Code",
  "icon": "/mnt/ext1/applications/icons/t3reader.bmp",
  "focused_icon": "/mnt/ext1/applications/icons/t3reader_f.bmp"
}
```

3. Add `"U_t3reader"` to a group, for example `@General`. Without a group, the
   app disappears from the list.

BMP rules: 8-bit, at most 106 pixels wide and 128 tall. A 256-entry grayscale
palette works. A 4-bit image and a 128-pixel width did not work.

## The screen

The reader screen is 758 x 1024 pixels, black and white. The app uses:

- The T3 icon and a search field in the top bar.
- Lucide icons, embedded in the binary in four colour sets.
- Rounded cards, badges and fields.
- A dotted scrollbar with a solid thumb.
- Page buttons, swipe and scrollbar click to move.

### Palette and dark mode

The app has no theme switch. It reads the reader's own setting with the
InkView global config: `screen_mode_inverted` and `night_mode`. When the reader
is inverted, the app draws white text on black and swaps its two grays.

One palette covers the whole app: top bar, search field, cards, badges,
section titles, counts, icons, scrollbar, settings and chat. Body text uses the
full foreground colour. Labels, timestamps, underlines, separators and tool
calls use the lighter gray of the active mode. The app reloads the palette on
`EVT_CONFIGCHANGED`.

Icons: search, folder, folder-open, square-pen, funnel (unused), settings,
monitor, alarm-clock, check, chevron-down, chevron-right, undo-2, arrow-left,
refresh-cw, circle-dashed, square-terminal, circle-alert, send and brain.

## T3 Connect

T3 Connect was tested. The result:

- Device-code sign-in works. The reader asks Clerk for a code. The user
  approves it on a phone. The app keeps the Clerk token.
- The machine list works. `GET https://relay.t3.codes/v1/environments` with the
  Clerk token as a Bearer token returns the linked machines.
- Opening a machine through the relay does not work. `/v1/client/dpop-token`
  requires a Clerk **session** token with the `t3-relay` audience. A device-code
  OAuth token has no audience, so the relay answers `invalid_bearer`.
- This is a limit of the relay design, not a bug in this app. A fix needs a
  change in T3 Code, or a bridge from a signed-in client, or the public HTTPS
  route used here.

## Repository layout

```text
main.c            the app
Makefile          ARM build
jsmn.h            JSON parser
icon.png          header icon
icon_png.h        header icon bytes
icons/            Lucide SVG and four PNG colour sets
icons_png.h       embedded icon bytes
t3reader.bmp      app library icon
t3reader_f.bmp    app library focused icon
docs/             process notes and screenshots
```

## Development notes

The full process, decisions and traps are in
[docs/DEVELOPMENT.md](docs/DEVELOPMENT.md). Read it before you change the UI or
the icon.

## Credits

- T3 Code: https://github.com/pingdotgg/t3code
- Lucide icons: https://lucide.dev
- PocketBook SDK 6.10 and InkView documentation.
