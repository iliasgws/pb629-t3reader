# t3reader

A T3 Code client for the PocketBook Verse (PB629). This first version pairs
the reader with a T3 Code server and proves the session works.

## Main screen

When the reader is connected, the main screen shows the thread list:

- A top bar with the T3 icon, a search field, and folder, compose, refresh and
  settings icons from Lucide.
- A Working section at the top with a dashed-circle icon, for threads that are
  running now. Each working card shows the elapsed time, and the time updates
  every minute on its own.
- Three more sections: Done, Snoozed and Settled, each with a count.
- Thread cards with the project badge, project name, time, title, machine name,
  and Snooze and Settle actions.
- Settled threads appear as compact rows with Un-Settle.
- Page Down and Page Up scroll the list; a swipe also scrolls. Click the
  scrollbar track to jump to that place.
- Tap a section header to collapse or expand it. The chevron shows the state.
  The scroll position stays when a section opens or closes.
- Tap the folder to choose a project. Tap a project name on a card to filter by
  that project. All projects and No project are both choices.
- Tap the refresh icon to load the thread list again.
- Cards, badges and the search field have rounded corners.

The icons are embedded in the binary as black PNGs rendered from Lucide
(`icons/`). The SVG source and the PNG are both kept.

## Settings

Tap the gear icon on the thread screen. The panel has two parts:

- **Connection**: server, gate secret state, T3 Connect state, and connection
  status. Buttons: Test connection, Pair with link, T3 Connect machines.
- **Machine**: machine name, environment id and server version.

Refresh threads reloads the list. The arrow on the left returns to the list.

## App library icon

The reader launcher does not read `icon.png` inside the app folder. It reads a
BMP pair and an entry in `view.json`:

- `applications/icons/t3reader.bmp` and `t3reader_f.bmp`, 8-bit BMP, at most
  106 px wide and 128 px tall.
- `/mnt/ext1/system/config/desktop/view.json`, with key `U_t3reader` and the
  app added to a group:

```json
"U_t3reader": {
  "path": "/mnt/ext1/applications/t3reader.app",
  "title": "T3 Code",
  "icon": "/mnt/ext1/applications/icons/t3reader.bmp",
  "focused_icon": "/mnt/ext1/applications/icons/t3reader_f.bmp"
}
```

The app is listed in `@General`, so it appears on the first Apps page.

## What it does now

- Shows a setup page address on the e-reader screen.
- Accepts a T3 Code pairing link from a phone or computer over the local
  network, so you do not type on the e-ink keyboard.
- Exchanges the one-time token for a 30-day access token.
- Checks `/api/auth/session` and shows **Connected** on success.
- Saves the server and token in `config.json` on the reader.
- Signs in to **T3 Connect** with a device code. The screen shows a code and
  `https://accounts.t3.codes/device`. You approve it on a phone or computer.
  The app then keeps a Clerk session token.
- Lists the machines linked to your T3 Connect account, with their relay
  addresses.
- Turns the reader's Wi-Fi on when it needs the network.

## What it does not do yet

- A thread cannot be opened yet. The list is read-only.
- It does not start agents or send prompts.
- Snooze, Settle and Un-Settle are shown but do nothing yet.
- The relay machine list is read-only. Connecting to a machine through the
  relay needs a DPoP key and the `/v1/environments/:id/connect` call, which is
  not built yet.

## Build

```sh
make
make check
```

## Install in the emulator

From `pb629-dev`:

```sh
./scripts/install.sh --serial t3reader/apps/t3reader.app
```

Then open **Apps** on the reader and tap **T3 Code**.

## Pair

1. On the computer that runs T3 Code, run `t3 pair`.
2. Look at the reader screen for the setup address, such as
   `http://192.168.1.55:8099`.
3. Open that address on your phone or computer.
4. Paste the pairing link and send it.
5. The reader connects and shows **Connected**.

### Through a public Nginx route

The reader also works through a public HTTPS address. At home, Nginx Proxy
Manager forwards `t3.oimcloud.myaddr.tools` to the T3 Code server on port 3773.

The route asks for the header `X-T3-Gate`. Put the secret in the link itself:

```text
https://t3.oimcloud.myaddr.tools/pair#token=TOKEN&gate=SECRET
```

The app reads the secret, saves it, and sends the header on every request.
Without the header, Nginx answers 403.

## Emulator note

The emulated reader uses `10.0.2.15`, which the host cannot reach directly.
To test the setup page inside the emulator, run the request from the guest:

```sh
./scripts/guest.py "curl -s -X POST --data-urlencode 'url=http://10.0.2.2:3773/pair#token=TOKEN' http://127.0.0.1:8099/pair"
```

Also make sure the guest network is on:

```sh
./scripts/guest.py "ip link set lo up; /ebrmain/bin/netagent net on"
```

The emulator turns the radio off after a short time. Turn it back on with
`netagent net on`.
