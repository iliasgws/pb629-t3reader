# Development notes

This page records the process, the decisions and the traps found while building
the app. Read it before you change the connection code, the UI or the icon.

## Goal

Build a T3 Code client for the PocketBook Verse (PB629). The reader shows the
thread list from a T3 Code server. The agent runs on the computer. The reader
does not run an agent.

## Timeline

1. Read the PB629 project guide and the InkView app template.
2. Chose a native C app with InkView. Qt is not available on the device.
3. Built the LAN pairing flow first. It is the simplest real auth.
4. Added the phone setup page, because typing a pairing link on e-ink is slow.
5. Tried T3 Connect. The device login works. The relay connect does not.
6. Added a public HTTPS route through Nginx Proxy Manager, with a secret header.
7. Built the thread list from `/api/orchestration/shell`.
8. Styled the list with Lucide icons, rounded cards and a dotted scrollbar.
9. Added the Working section, project filter, search, settings and refresh.
10. Split the app into this repository.
11. Added the thread screen, real transcript, reasoning blocks and composer.
12. Added the WebSocket send path and app-wide dark mode.
13. Added the action sheet, press-and-hold, thread commands and swipe fix.
14. Added plans, questions, attachments, retry, run status and Stop.
15. Added mobile-style work groups, the last-five window, inline images and
    image zoom.
16. Added subagent cards, the waiting-command state and a best-effort
    completion notification.
17. Added live thread updates over WebSocket and kept the poll as a fallback.

## Decisions

### Native C, not a web app

The device has no useful browser for Clerk or a web UI. A native app gives
control of the e-ink refresh. It also starts fast.

### LAN pairing before T3 Connect

A pairing link gives a one-time token. The app exchanges it for a 30-day access
token. This needs no browser and no account session. It is the working path.

### A setup page on the reader

The reader serves a small page on port 8099. The user opens it on a phone and
pastes the pairing link. This avoids typing a long URL on the e-ink keyboard.

### Public HTTPS with a gate

The gaming computer is not always on and must not accept inbound connections.
The Proxmox host is always on. Nginx Proxy Manager on the Proxmox host takes the
public HTTPS request, checks the `X-T3-Gate` header, and forwards to the T3 Code
server over the LAN.

The secret is added to the pairing link as `&gate=SECRET`. The app saves it and
sends it on every request. Without the header, the gate answers 403.

### The shell endpoint

Threads come from:

```text
GET /api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1
    x-t3-orchestration-protocol: 2
```

Without the protocol header the server answers 400. With it, the response has
`threads` and `projects`. The app reads the fields with jsmn.

### The transcript endpoint

A thread opens from:

```text
GET /api/orchestration/threads/<threadId>/transcript
    x-t3-orchestration-protocol: 2
```

The body has `title`, `updatedAt` and `items`. Each item has an `item` object
with a `type`. The app reads user and assistant messages, reasoning, command
execution, dynamic tools, file changes, searches, errors and notices. It skips
items with no readable text. A long thread can be 3 MB, so the body buffer is
8 MB and the token array is 400,000 entries.

### Sending a reply

The browser client sends commands over a WebSocket with the Effect RPC JSON
envelope. The command is:

```text
orchestration.dispatchCommand
    type: message.dispatch
    threadId, messageId, commandId
    text, attachments: []
    createdBy: user, creationSource: mobile
    dispatchMode: start_immediately
```

The reply is one JSON frame:

```json
{"_tag":"Exit","requestId":"1","exit":{"_tag":"Success","value":{"sequence":1}}}
```

### Thread commands and hold

Every action is a real `orchestration.dispatchCommand` call:
`thread.pin`, `thread.unpin`, `thread.settle`, `thread.unsettle`,
`thread.snooze`, `thread.unsnooze`, `thread.metadata.update`,
`thread.mark-unread`, `thread.archive`, `thread.unarchive` and `thread.delete`.

The action sheet keeps the thread id, not the list index. The list can reorder
after a command, so a saved index would point at another thread.

A hold starts on pointer down and fills a ring for 1.5 seconds. A move over 20
pixels cancels. The ring uses a partial update, so the e-ink does not flash. A
release after the action does not also count as a tap.

### New thread launch

The **New thread** row and the pen button open a project picker. Active projects
come first. Each row shows the model that a new thread would use.

The app sends `orchestration.launchThread` over the same WebSocket exchange as
the thread commands. The call uses the real project id. It copies the model,
runtime mode and interaction mode from the most recent thread in that project.
If the project has no thread, it uses `defaultModelSelection` from the shell.
The app refuses the launch when no model exists. It does not invent one.

The keyboard asks for a title. The field starts with **New thread**, so the user
can type a new title or accept it. `generateTitle` is true, so the server can
improve the title. The workspace strategy is `{"type":"root"}`. The reader does
not create a git worktree.

The app reads the returned `threadId`. It refreshes the list and opens that
thread. On failure it shows the server message. The launch reply for a new
thread is about 1.5 KB, so the 64 KB reply buffer is enough.

Thread ids on this server can be longer than 64 characters. Keep the id fields
at 192 bytes. A cut id makes the transcript request answer HTTP 404.

### Chat item actions

The drawing pass records button rectangles in `chat_zones`. A touch sends the
real command:

- approval: `runtime-request.respond` with `decision`
- question: `runtime-request.respond` with `answers`
- retry: `prepared-run.retry`
- stop: `run.interrupt` with `holdQueue: true`

### Work groups and the five-message window

The mobile app groups reasoning and tools under "Worked for …" and "Used
N tools". The reader does the same. `build_work_groups()` marks the first item
as the head and the rest as skipped. The head height includes the children
only when expanded. The transcript opens on the last five non-work messages.
**Load older messages** moves the window back by ten items.

### Live updates use WebSocket

The app subscribes to `orchestration.subscribeThread` while a thread is open.
The device libcurl has no `ws` protocol, so `ws_open()` performs the upgrade
by hand. A worker thread gets a ticket, opens the socket and sends the
subscription request.

A server frame is a signal. `stream_event` tells the main loop to fetch the
transcript over HTTPS. The app discards the frame payload, so a large snapshot
does not need a large buffer. The request uses `frameParts=1`; the server then
splits a frame into parts of 48 KB. The main loop fetches at most once every
1500 ms.

The worker reconnects after 3 seconds if the socket closes. `stream_gen` stops
the old worker when the user closes the thread or opens another one.

The fallback poll is still there. `thread_refresh_tick()` downloads the
transcript every `refresh_ms` while the thread is working. The setting is in
**Settings → Fallback refresh**. It defaults to 5000 ms and accepts 100 to
600000 ms. It is saved in `config.json` as `refresh_ms`.

The test set the fallback to 60000 ms and opened a thread. New messages and
the command state appeared within 25 seconds. The fallback poll was not due.

A second test turned the reader network off, wrote a message, and turned the
network on. The message appeared within 15 seconds after the network returned.
The fallback poll was still not due.

### Inline images

`assets.createUrl` mints a signed URL for an attachment. The app downloads up
to six image thumbnails at 240 x 160 and shows them in the message. The full
viewer downloads at up to 1400 pixels. `LoadJPEG` needs brightness 64 and
contrast 128. A zero brightness produced a black image.

### Subagents and waiting commands

A `subagent` item becomes a card. A tap opens `childThreadId` directly, even
when the shell hides idle subagents. The back arrow restores the parent view,
including its visible window. A `command_execution` with status `running`
makes the active group header read **Waiting on a command**. A monitor reads
**Background command running**.

The notification watcher polls the shell every 5 seconds while the open thread
is working. When the run ends and `IsTaskActive()` is 0, it calls `Message()`.
libinkview forwards a message from a process without a screen to the task
manager as `REQ_MESSAGEBOX`. There is no notification API. If the firmware
suspends the app, no notification arrives.

### One palette for dark mode

The reader exposes `screen_mode_inverted` and `night_mode` in the InkView
global config. The app reads them at startup and on `EVT_CONFIGCHANGED`. It
does not have its own switch. `COL_BG`, `COL_FG`, `COL_2` and `COL_LINE` hold
the only drawing colours. The four icon PNG sets match the four colours, so a
white icon is never drawn on a white background.

### Lucide icons

The icons are SVG from Lucide. Each one is rasterised to a black PNG and
embedded in the binary as a C array. The app writes the PNGs beside its config
on first run and loads them with `LoadPNGStretch`.

## Traps and fixes

### InkView drawing calls take a colour

`DrawRect` and `DrawLine` take a colour argument. There is no `SetColor`.
`FillArea` takes a rectangle and a colour.

### The SDK already has `url_decode`

A local function with that name fails to compile. The app uses
`decode_percent` instead.

### jsmn needs parent links

The bundled `jsmn.h` does not fill `parent` unless you define
`JSMN_PARENT_LINKS` before including it. The thread parser needs it.

### The emulator powers itself off

The stock firmware powers off after a while and shows a moon standby image.
Fix it by setting these values in **both** `global.cfg` and `global.cfg.back`:

```text
poweroff=0
keylock=0
demo_mode_timer=0
```

Reboot once. Without the `.back` change, the values return on boot.

### The app library icon

The launcher ignores `icon.png` inside the app folder. It reads a BMP pair from
`/mnt/ext1/applications/icons/` and an entry in
`/mnt/ext1/system/config/desktop/view.json`.

- The entry key must be `U_` plus the app name: `U_t3reader`.
- The app must also be listed in a group, such as `@General`. Without a group,
  the app disappears from the list.
- The BMP must be 8-bit. A 4-bit image did not load.
- The tested maximum width is 106 pixels. A 128-pixel square did not load.
- The BMP row stride is `((width * bits + 31) / 32) * 4`. A wrong stride gives
  diagonal stripes.

### The device libcurl has no WebSocket protocol

The SDK header is 8.12 and has `curl_ws_send()`, but the device library is
built without `ws` and `wss`. `curl_easy_perform()` on a `wss://` URL returns
`CURLE_UNSUPPORTED_PROTOCOL`. The app therefore uses `CURLOPT_CONNECT_ONLY=1`
on a normal HTTPS URL and writes the HTTP upgrade and the masked WebSocket
frames itself. It forces HTTP/1.1 and turns ALPN off, so the TLS connection
does not negotiate HTTP/2.

### A sent reply can be queued

If the thread is running, the server accepts `message.dispatch` and puts the
message in the turn queue. The transcript endpoint shows it only after the
queue promotes it. The app shows the server-acknowledged text as **Queued**,
then reloads two seconds after the `Success` reply. Do not show a normal sent
message until the transcript contains its message id.

### Dark mode needs both config files and a reboot

The firmware restores `global.cfg` from `global.cfg.back` at boot. Set
`screen_mode_inverted=1` in **both** files, then reboot. The system inverts its
own screens. The app must invert its own palette to match. Without the reboot,
the InkView in-memory config stays at the old value.

### Keep the parent view when leaving a subagent

Opening a subagent replaces the parent transcript. The back path saves the
parent visible window and scroll, fetches the parent silently, and restores
both. Do not reset the parent to the last five messages on return.

### Do not draw a second working row at the end

The old thread view drew a trailing "Working for …" row after the transcript.
The work group already has a "Working for …" header. Remove the trailing row
or the user sees two active work rows.

### A stale list index can target the wrong thread

After a command the list refreshes and can reorder. The action sheet originally
kept an index, so a later delete confirmation showed the wrong thread. It now
keeps `sheet_id` and resolves it again on every draw and action.

### The keyboard buffer can be the callback argument

`OpenKeyboard` passes its own buffer to the callback. A rename callback copied
that buffer onto itself. `snprintf` with overlapping source and destination
produced an empty title, and the server refused the command. Copy through a
temporary buffer first.

### A long thread can exceed the first limits

The first transcript buffer was 8 MB and 400,000 JSON tokens. The live test
thread outgrew it. The limits are now 16 MB, 800,000 tokens and 2,500 chat
rows. Keep the most recent rows and scroll to the bottom.

### Mark unread needs a completed run

The server refuses `thread.mark-unread` for a thread with no completed run. The
action only appears when `latestRunCompletedAt` is set.

### The archived-thread RPC did not answer

`orchestration.getArchivedShellSnapshot` returned no frame for the paired
token. The app remembers the threads it archives in `local_archived[]` so
Unarchive still works in that session. Do not treat the RPC as required.

### Swipe needs the last move position

`EVT_POINTERUP` can report the start position. The app records
`EVT_POINTERMOVE` and `EVT_POINTERDRAG` and uses the last position at release.
Without this, a swipe did nothing on the emulator.

### A reboot can show a PIN lock

The emulator can ask for a four-digit PIN after a reboot. Its state is in
`/mnt/secure/pin_config.cfg`. For testing, set `pin_enabled=0` and
`pin_ask_*=0` in both that file and its `.back`, then reboot. Do not put PIN
data or recovery details in the repository.

### A full Proxmox disk broke the Proxy Manager

The Proxmox host and the Proxy Manager container were 100% full. The Proxy
Manager API returned 502. Space was freed by deleting unused containers,
clearing NPM access logs, vacuuming the journal and cleaning apt.

Lesson: check free space before a certificate request or a container change.

### T3 Connect relay

The device-code token is a Clerk OAuth token. The relay token exchange requires
a Clerk session token with the `t3-relay` audience. The relay answers
`invalid_bearer` for the OAuth token.

The machine list endpoint accepts the OAuth token. The connect endpoint does
not. A fix needs a change in T3 Code or a signed-in bridge. The public HTTPS
route avoids the relay completely.

## API notes

### Token exchange

```text
POST <base>/oauth/token
    grant_type=urn:ietf:params:oauth:grant-type:token-exchange
    subject_token=<pairing token>
    subject_token_type=urn:t3:params:oauth:token-type:environment-bootstrap
    requested_token_type=urn:ietf:params:oauth:token-type:access_token
    client_label=PocketBook Verse
    client_device_type=tablet
    client_os=Linux
```

The reply has `access_token` and `expires_in`. The token lasts 30 days.

### Session check

```text
GET <base>/api/auth/session
    Authorization: Bearer <access token>
```

A 200 with `"authenticated": true` means the token works.

### Thread fields used

From `threads`:

- `id`
- `title`
- `projectId`
- `status`
- `activityRunStatus`
- `activityRunStartedAt`
- `latestRunStartedAt`
- `settledAt`
- `snoozedUntil`
- `updatedAt`
- `modelSelection`
- `runtimeMode`
- `interactionMode`

From `projects`: `id`, `title` and `defaultModelSelection`.

A thread is working when `status` or `activityRunStatus` is `running`. A thread
with the project title `No project` is a no-project thread.

## Next steps

1. Test the background notification on a real reader with multitasking.
2. Test the WebSocket reconnect on a real reader after a network drop.
3. Test a live approval and a pending question.
4. Check swipe, hold and the scrollbar on a physical device.

## Limits of the emulator

- The reader address is `10.0.2.15`. The host cannot reach it directly.
- The guest network can turn off. Turn it on with `netagent net on`.
- The emulated screen is slow. Each full update flashes.
- No physical device was used for the first version.
