---
name: PB629 Preview
description: Show the PocketBook Verse (PB629) emulator screen to the user. Starts the emulator and its web view if needed, takes a fresh screenshot, and writes a house-style HTML preview with the live address. Use when the user asks to see the reader, preview the emulator, take a screen copy, or open the web screen. Triggers: show the reader, emulator screen, PocketBook preview, screenshot the reader, live screen, web view.
---

# PB629 preview

Use this skill when the user wants to see the PocketBook Verse screen.

## One command

```sh
./.agents/skills/pb629-preview/scripts/preview.sh
```

The script prints three things:

- The HTML preview path.
- The screenshot path.
- The live web address.

## What the script does

1. Checks the emulator. Starts it with `pb629-dev/scripts/emu-start.sh` if needed.
2. Checks the web screen on port 8090. Starts `emu-web-start.sh` if needed.
3. Takes a fresh screen copy with `qmp.sh screendump`.
4. Writes `~/pocketbook-dev/visuals/pb629-preview-<date>.html`.
5. Prints the live address for the current machine.

## Show it to the user

- In T3 Code, pass the HTML path to `html_render`.
- Otherwise, give the HTML path and the live address.
- The live address works on the same network or over Tailscale. The screenshot
  always works.

## Limits

- The emulated reader address is `10.0.2.15`. The host cannot reach it. The
  live page is served by the host, not the guest.
- If the reader shows a standby image, cold start the emulator.
- The guest network can be off. Turn it on with
  `/ebrmain/bin/netagent net on` before testing the app.
- The screenshot is one moment. The live page keeps updating.

## Files

- `scripts/preview.sh`: the launcher.
- `assets/preview.html`: the house-style page template.

## Fixed paths

```text
~/pocketbook-dev/pb629-dev
~/pocketbook-dev/eink-emulator
~/pocketbook-dev/visuals
```
