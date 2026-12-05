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

From `projects`: `id` and `title`.

A thread is working when `status` or `activityRunStatus` is `running`. A thread
with the project title `No project` is a no-project thread.

## Next steps

1. Use the same WebSocket path for Settle, Un-Settle and Snooze.
2. Show attachments, plans, approvals and agent questions in the transcript.
3. Add snooze choices: one hour, tonight, tomorrow, next week.
4. Check swipe scrolling and the scrollbar click on a physical device.
5. Check the manual WebSocket upgrade on a LAN address without TLS.

## Limits of the emulator

- The reader address is `10.0.2.15`. The host cannot reach it directly.
- The guest network can turn off. Turn it on with `netagent net on`.
- The emulated screen is slow. Each full update flashes.
- No physical device was used for the first version.
