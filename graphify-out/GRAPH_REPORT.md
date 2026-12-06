# Graph Report - pb629-t3reader  (2026-12-06)

## Corpus Check
- 9 files · ~43,469 words
- Verdict: corpus is large enough that graph structure adds value.
- Unclassified: 4 file(s) not represented in the graph (top: (none) 2, .bmp 2)

## Summary
- 328 nodes · 848 edges · 11 communities (10 shown, 1 thin omitted)
- Extraction: 94% EXTRACTED · 6% INFERRED · 0% AMBIGUOUS · INFERRED: 47 edges (avg confidence: 0.93)
- Token cost: 0 input · 0 output

## Graph Freshness
- Built from commit: `ca3f7386`
- Run `git rev-parse HEAD` and compare to check if the graph is stale.
- Run `graphify update .` after code changes (no API cost).

## Community Hubs (Navigation)
- main.c
- copy_text
- jsmntok_t
- draw_icon
- fetch_transcript
- Decisions
- PB629 T3 Code Reader
- Agent guide: pb629-t3reader
- Traps and fixes
- thread_stream_thread

## God Nodes (most connected - your core abstractions)
1. `copy_text()` - 56 edges
2. `handle_touch()` - 32 edges
3. `redraw()` - 26 edges
4. `fetch_transcript()` - 22 edges
5. `jsmntok_t` - 20 edges
6. `Traps and fixes` - 20 edges
7. `Change recipes` - 19 edges
8. `fetch_threads()` - 16 edges
9. `parse_chat_item()` - 16 edges
10. `draw_icon()` - 16 edges

## Surprising Connections (you probably didn't know these)
- `Work groups and the five-message window` --references--> `build_work_groups()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Live updates use WebSocket` --references--> `ws_open()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `The SDK already has `url_decode`` --references--> `decode_percent()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Chat item actions` --references--> `draw_chat_item()`  [INFERRED]
  AGENTS.md → main.c
- `Live updates use WebSocket` --references--> `thread_refresh_tick()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c

## Import Cycles
- None detected.

## Communities (11 total, 1 thin omitted)

### Community 0 - "main.c"
Cohesion: 0.05
Nodes (40): Change the palette, Thread actions and press and hold, The SDK already has `url_decode`, action_done_text(), answer_done(), cancel_hold(), chat_scroll_by(), close_actions() (+32 more)

### Community 1 - "copy_text"
Cohesion: 0.12
Nodes (45): Change auth or the gate, Inline images and zoom, check_session(), config_defaults(), config_load(), connect_now(), copy_text(), device_poll() (+37 more)

### Community 2 - "jsmntok_t"
Cohesion: 0.10
Nodes (42): jsmn_alloc_token(), jsmn_fill_token(), jsmn_init(), jsmn_parse(), jsmn_parse_primitive(), jsmn_parse_string(), jsmn_parser, pos (+34 more)

### Community 3 - "draw_icon"
Cohesion: 0.13
Nodes (39): Add a chat item type, Add a Lucide icon, Add a section, action_row(), add_attachment_zone(), add_chat_zone(), chat_measure_item(), clear_canvas() (+31 more)

### Community 4 - "fetch_transcript"
Cohesion: 0.08
Nodes (30): Add a card action, Add a top bar button, Archived threads, Change recipes, Change the app library icon, Chat item actions, Completion notification, Live updates and fallback refresh (+22 more)

### Community 5 - "Decisions"
Cohesion: 0.09
Nodes (23): A setup page on the reader, API notes, Chat item actions, Decisions, Development notes, Goal, Inline images, LAN pairing before T3 Connect (+15 more)

### Community 6 - "PB629 T3 Code Reader"
Cohesion: 0.09
Nodes (22): App library icon, Build, Credits, Development notes, Emulator notes, How it connects, Install and test in the emulator, Live thread updates (+14 more)

### Community 7 - "Agent guide: pb629-t3reader"
Cohesion: 0.11
Nodes (17): Agent guide: pb629-t3reader, Data model, Documentation, Emulator traps, Fixed paths, Golden commands, Invariants: do not break these, Known limits (+9 more)

### Community 8 - "Traps and fixes"
Cohesion: 0.11
Nodes (19): A full Proxmox disk broke the Proxy Manager, A long thread can exceed the first limits, A reboot can show a PIN lock, A sent reply can be queued, A stale list index can target the wrong thread, Dark mode needs both config files and a reboot, Do not draw a second working row at the end, InkView drawing calls take a colour (+11 more)

### Community 9 - "thread_stream_thread"
Cohesion: 0.28
Nodes (12): Server calls, http_post_api(), random_bytes(), stream_read_exact(), stream_wait_gen(), thread_stream_thread(), url_encode(), ws_open() (+4 more)

## Knowledge Gaps
- **10 isolated node(s):** `JSMN_ERROR_NOMEM`, `JSMN_ERROR_INVAL`, `JSMN_ERROR_PART`, `type`, `start` (+5 more)
  These have ≤1 connection - possible missing edges or undocumented components. (Counts symbols only; 113 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **1 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `Agent guide: pb629-t3reader` connect `Agent guide: pb629-t3reader` to `thread_stream_thread`, `fetch_transcript`?**
  _High betweenness centrality (0.190) - this node is a cross-community bridge._
- **Are the 2 inferred relationships involving `fetch_transcript()` (e.g. with `jsmn_init()` and `jsmn_parse()`) actually correct?**
  _`fetch_transcript()` has 2 INFERRED edges - model-reasoned connections that need verification._
- **What connects `JSMN_ERROR_NOMEM`, `JSMN_ERROR_INVAL`, `JSMN_ERROR_PART` to the rest of the system?**
  _10 weakly-connected nodes found - possible documentation gaps or missing edges._
- **Should `main.c` be split into smaller, more focused modules?**
  _Cohesion score 0.05096153846153846 - nodes in this community are weakly interconnected._
- **Why does `PB629 T3 Code Reader` connect `PB629 T3 Code Reader` to `Agent guide: pb629-t3reader`?**
  _High betweenness centrality (0.124) - this node is a cross-community bridge._
- **Should `copy_text` be split into smaller, more focused modules?**
  _Cohesion score 0.11616161616161616 - nodes in this community are weakly interconnected._
- **Why does `Traps and fixes` connect `Traps and fixes` to `main.c`, `Decisions`?**
  _High betweenness centrality (0.117) - this node is a cross-community bridge._