# t3reader

A T3 Code client for the PocketBook Verse (PB629). This first version pairs
the reader with a T3 Code server and proves the session works.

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

- It does not list threads or messages.
- It does not start agents or send prompts.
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

Then open **Apps** on the reader and tap `@t3reader`.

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
