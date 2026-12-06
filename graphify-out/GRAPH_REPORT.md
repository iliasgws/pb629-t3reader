# Graph Report - t3-de9f2d7d-c60bf093f929c464  (2026-12-06)

## Corpus Check
- 9 files · ~45,452 words
- Verdict: corpus is large enough that graph structure adds value.
- Unclassified: 5 file(s) not represented in the graph (top: (none) 3, .bmp 2)

## Summary
- 343 nodes · 908 edges · 10 communities (9 shown, 1 thin omitted)
- Extraction: 95% EXTRACTED · 5% INFERRED · 0% AMBIGUOUS · INFERRED: 47 edges (avg confidence: 0.93)
- Token cost: 0 input · 0 output

## Graph Freshness
- Built from commit: `0058c3a4`
- Run `git rev-parse HEAD` and compare to check if the graph is stale.
- Run `graphify update .` after code changes (no API cost).

## Community Hubs (Navigation)
- main.c
- json_parse
- jsmntok_t
- draw_icon
- copy_text
- Decisions
- PB629 T3 Code Reader
- Change recipes
- Traps and fixes

## God Nodes (most connected - your core abstractions)
1. `copy_text()` - 63 edges
2. `handle_touch()` - 35 edges
3. `redraw()` - 29 edges
4. `fetch_transcript()` - 23 edges
5. `jsmntok_t` - 22 edges
6. `Traps and fixes` - 20 edges
7. `Change recipes` - 19 edges
8. `fetch_threads()` - 18 edges
9. `draw_icon()` - 18 edges
10. `Decisions` - 17 edges

## Surprising Connections (you probably didn't know these)
- `Work groups and the five-message window` --references--> `build_work_groups()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Live updates use WebSocket` --references--> `ws_open()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Live updates use WebSocket` --references--> `thread_refresh_tick()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `The SDK already has `url_decode`` --references--> `decode_percent()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Chat item actions` --references--> `draw_chat_item()`  [INFERRED]
  AGENTS.md → main.c

## Import Cycles
- None detected.

## Communities (10 total, 1 thin omitted)

### Community 0 - "main.c"
Cohesion: 0.05
Nodes (28): Change the palette, Thread actions and press and hold, The SDK already has `url_decode`, cancel_hold(), chat_scroll_by(), decode_percent(), draw_hold_circle(), handle_client() (+20 more)

### Community 1 - "json_parse"
Cohesion: 0.12
Nodes (36): Change auth or the gate, Inline images and zoom, Server calls, check_session(), config_defaults(), config_load(), connect_now(), device_poll() (+28 more)

### Community 2 - "jsmntok_t"
Cohesion: 0.10
Nodes (43): jsmn_alloc_token(), jsmn_fill_token(), jsmn_init(), jsmn_parse(), jsmn_parse_primitive(), jsmn_parse_string(), jsmn_parser, pos (+35 more)

### Community 3 - "draw_icon"
Cohesion: 0.11
Nodes (44): Add a chat item type, Add a Lucide icon, Add a section, action_row(), add_attachment_zone(), add_chat_zone(), chat_measure_item(), clear_canvas() (+36 more)

### Community 4 - "copy_text"
Cohesion: 0.10
Nodes (52): Live updates and fallback refresh, action_done_text(), answer_done(), chat_add(), chat_ensure_queued(), chat_max_scroll(), chat_recalc(), close_actions() (+44 more)

### Community 5 - "Decisions"
Cohesion: 0.09
Nodes (22): Work groups and the visible window, A setup page on the reader, Chat item actions, Decisions, Inline images, LAN pairing before T3 Connect, Live updates use WebSocket, Lucide icons (+14 more)

### Community 6 - "PB629 T3 Code Reader"
Cohesion: 0.08
Nodes (25): Documentation index, Short version, Where the app connects, App library icon, Build, Credits, Development notes, Emulator notes (+17 more)

### Community 7 - "Change recipes"
Cohesion: 0.08
Nodes (26): Add a card action, Add a top bar button, Agent guide: pb629-t3reader, Archived threads, Change recipes, Change the app library icon, Chat item actions, Completion notification (+18 more)

### Community 8 - "Traps and fixes"
Cohesion: 0.07
Nodes (28): A full Proxmox disk broke the Proxy Manager, A long thread can exceed the first limits, A reboot can show a PIN lock, A sent reply can be queued, A stale list index can target the wrong thread, API notes, Dark mode needs both config files and a reboot, Development notes (+20 more)

## Knowledge Gaps
- **10 isolated node(s):** `pos`, `toknext`, `toksuper`, `JSMN_ERROR_INVAL`, `JSMN_ERROR_NOMEM` (+5 more)
  These have ≤1 connection - possible missing edges or undocumented components. (Counts symbols only; 114 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **1 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `Agent guide: pb629-t3reader` connect `Change recipes` to `json_parse`, `PB629 T3 Code Reader`?**
  _High betweenness centrality (0.183) - this node is a cross-community bridge._
- **Are the 2 inferred relationships involving `fetch_transcript()` (e.g. with `jsmn_init()` and `jsmn_parse()`) actually correct?**
  _`fetch_transcript()` has 2 INFERRED edges - model-reasoned connections that need verification._
- **What connects `pos`, `toknext`, `toksuper` to the rest of the system?**
  _10 weakly-connected nodes found - possible documentation gaps or missing edges._
- **Should `main.c` be split into smaller, more focused modules?**
  _Cohesion score 0.05224963715529753 - nodes in this community are weakly interconnected._
- **Why does `Decisions` connect `Decisions` to `Traps and fixes`?**
  _High betweenness centrality (0.115) - this node is a cross-community bridge._
- **Should `json_parse` be split into smaller, more focused modules?**
  _Cohesion score 0.12012012012012012 - nodes in this community are weakly interconnected._
- **Should `jsmntok_t` be split into smaller, more focused modules?**
  _Cohesion score 0.1 - nodes in this community are weakly interconnected._