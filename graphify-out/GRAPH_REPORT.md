# Graph Report - t3-7127698c-fdfd2665b8cdbeeb  (2026-12-06)

## Corpus Check
- 9 files · ~47,184 words
- Verdict: corpus is large enough that graph structure adds value.
- Unclassified: 5 file(s) not represented in the graph (top: (none) 3, .bmp 2)

## Summary
- 356 nodes · 955 edges · 12 communities (11 shown, 1 thin omitted)
- Extraction: 95% EXTRACTED · 5% INFERRED · 0% AMBIGUOUS · INFERRED: 50 edges (avg confidence: 0.93)
- Token cost: 0 input · 0 output

## Graph Freshness
- Built from commit: `0058c3a4`
- Run `git rev-parse HEAD` and compare to check if the graph is stale.
- Run `graphify update .` after code changes (no API cost).

## Community Hubs (Navigation)
- main.c
- copy_text
- jsmntok_t
- draw_icon
- Change recipes
- Decisions
- PB629 T3 Code Reader
- Agent guide: pb629-t3reader
- Traps and fixes
- json_parse
- draw_chat_content

## God Nodes (most connected - your core abstractions)
1. `copy_text()` - 56 edges
2. `handle_touch()` - 33 edges
3. `redraw()` - 27 edges
4. `fetch_transcript()` - 22 edges
5. `Traps and fixes` - 20 edges
6. `jsmntok_t` - 20 edges
7. `draw_chat_content()` - 19 edges
8. `Change recipes` - 19 edges
9. `parse_chat_item()` - 17 edges
10. `draw_icon()` - 17 edges

## Surprising Connections (you probably didn't know these)
- `Markdown rendering and text size` --references--> `md_render()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Work groups and the five-message window` --references--> `build_work_groups()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Live updates use WebSocket` --references--> `ws_open()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Live updates use WebSocket` --references--> `thread_refresh_tick()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `The SDK already has `url_decode`` --references--> `decode_percent()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c

## Import Cycles
- None detected.

## Communities (12 total, 1 thin omitted)

### Community 0 - "main.c"
Cohesion: 0.05
Nodes (31): Open a thread, Markdown rendering and text size, The SDK already has `url_decode`, cancel_hold(), chat_add(), chat_clear(), chat_scroll_by(), clean_markdown() (+23 more)

### Community 1 - "copy_text"
Cohesion: 0.10
Nodes (54): Inline images and zoom, Live updates and fallback refresh, Thread actions and press and hold, action_done_text(), answer_done(), chat_ensure_queued(), chat_max_scroll(), chat_recalc() (+46 more)

### Community 2 - "jsmntok_t"
Cohesion: 0.11
Nodes (40): jsmn_alloc_token(), jsmn_fill_token(), jsmn_init(), jsmn_parse(), jsmn_parse_primitive(), jsmn_parse_string(), jsmn_parser, pos (+32 more)

### Community 3 - "draw_icon"
Cohesion: 0.15
Nodes (35): Add a section, Add a top bar button, action_row(), clear_canvas(), draw_actions(), draw_all(), draw_attachment(), draw_button() (+27 more)

### Community 4 - "Change recipes"
Cohesion: 0.10
Nodes (18): Add a card action, Add a Lucide icon, Archived threads, Change recipes, Change the app library icon, Change the palette, Completion notification, Subagents (+10 more)

### Community 5 - "Decisions"
Cohesion: 0.08
Nodes (24): A setup page on the reader, API notes, Chat item actions, Decisions, Development notes, Goal, Inline images, LAN pairing before T3 Connect (+16 more)

### Community 6 - "PB629 T3 Code Reader"
Cohesion: 0.09
Nodes (22): App library icon, Build, Credits, Development notes, Emulator notes, How it connects, Install and test in the emulator, Live thread updates (+14 more)

### Community 7 - "Agent guide: pb629-t3reader"
Cohesion: 0.13
Nodes (14): Agent guide: pb629-t3reader, Data model, Documentation, Emulator traps, Fixed paths, Golden commands, Invariants: do not break these, Known limits (+6 more)

### Community 8 - "Traps and fixes"
Cohesion: 0.11
Nodes (19): A full Proxmox disk broke the Proxy Manager, A long thread can exceed the first limits, A reboot can show a PIN lock, A sent reply can be queued, A stale list index can target the wrong thread, Dark mode needs both config files and a reboot, Do not draw a second working row at the end, InkView drawing calls take a colour (+11 more)

### Community 9 - "json_parse"
Cohesion: 0.14
Nodes (32): Change auth or the gate, Server calls, check_session(), config_defaults(), config_load(), connect_now(), device_poll(), ensure_network() (+24 more)

### Community 11 - "draw_chat_content"
Cohesion: 0.16
Nodes (24): Add a chat item type, Chat item actions, add_attachment_zone(), add_chat_zone(), chat_measure_item(), draw_attachment_line(), draw_chat_content(), draw_chat_item() (+16 more)

## Knowledge Gaps
- **10 isolated node(s):** `pos`, `toknext`, `toksuper`, `JSMN_ERROR_INVAL`, `JSMN_ERROR_NOMEM` (+5 more)
  These have ≤1 connection - possible missing edges or undocumented components. (Counts symbols only; 114 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **1 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `Agent guide: pb629-t3reader` connect `Agent guide: pb629-t3reader` to `json_parse`, `Change recipes`?**
  _High betweenness centrality (0.173) - this node is a cross-community bridge._
- **Are the 2 inferred relationships involving `fetch_transcript()` (e.g. with `jsmn_init()` and `jsmn_parse()`) actually correct?**
  _`fetch_transcript()` has 2 INFERRED edges - model-reasoned connections that need verification._
- **What connects `pos`, `toknext`, `toksuper` to the rest of the system?**
  _10 weakly-connected nodes found - possible documentation gaps or missing edges._
- **Should `main.c` be split into smaller, more focused modules?**
  _Cohesion score 0.05084745762711865 - nodes in this community are weakly interconnected._
- **Why does `Decisions` connect `Decisions` to `main.c`, `Change recipes`?**
  _High betweenness centrality (0.114) - this node is a cross-community bridge._
- **Should `copy_text` be split into smaller, more focused modules?**
  _Cohesion score 0.09503843466107617 - nodes in this community are weakly interconnected._
- **Why does `PB629 T3 Code Reader` connect `PB629 T3 Code Reader` to `Agent guide: pb629-t3reader`?**
  _High betweenness centrality (0.114) - this node is a cross-community bridge._