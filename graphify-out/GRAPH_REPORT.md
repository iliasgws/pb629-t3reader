# Graph Report - t3-3a02ec3f-771b03e3a24b0746  (2026-12-06)

## Corpus Check
- 9 files · ~47,943 words
- Verdict: corpus is large enough that graph structure adds value.
- Unclassified: 5 file(s) not represented in the graph (top: (none) 3, .bmp 2)

## Summary
- 359 nodes · 978 edges · 13 communities (11 shown, 2 thin omitted)
- Extraction: 95% EXTRACTED · 5% INFERRED · 0% AMBIGUOUS · INFERRED: 49 edges (avg confidence: 0.93)
- Token cost: 0 input · 0 output

## Graph Freshness
- Built from commit: `0058c3a4`
- Run `git rev-parse HEAD` and compare to check if the graph is stale.
- Run `graphify update .` after code changes (no API cost).

## Community Hubs (Navigation)
- main.c
- copy_text
- jsmntok_t
- Change recipes
- jsmn.h
- Decisions
- Agent guide: pb629-t3reader
- hold_tick
- Traps and fixes
- json_parse
- handle_client
- load_icons

## God Nodes (most connected - your core abstractions)
1. `copy_text()` - 62 edges
2. `handle_touch()` - 32 edges
3. `jsmntok_t` - 31 edges
4. `redraw()` - 28 edges
5. `fetch_transcript()` - 22 edges
6. `obj_get()` - 20 edges
7. `Traps and fixes` - 20 edges
8. `Change recipes` - 19 edges
9. `tok_str()` - 18 edges
10. `parse_chat_item()` - 18 edges

## Surprising Connections (you probably didn't know these)
- `Work groups and the five-message window` --references--> `build_work_groups()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Live updates use WebSocket` --references--> `ws_open()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `The SDK already has `url_decode`` --references--> `decode_percent()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c
- `Data model` --references--> `measure_content()`  [INFERRED]
  AGENTS.md → main.c
- `Live updates use WebSocket` --references--> `thread_refresh_tick()`  [INFERRED]
  docs/DEVELOPMENT.md → main.c

## Import Cycles
- None detected.

## Communities (13 total, 2 thin omitted)

### Community 0 - "main.c"
Cohesion: 0.06
Nodes (9): cancel_hold(), http_get_thread(), load_icon(), notify_watch_thread(), open_refresh_keyboard(), shell_find_thread(), shell_remove_project(), shell_remove_thread() (+1 more)

### Community 1 - "copy_text"
Cohesion: 0.08
Nodes (62): Inline images and zoom, Live updates and fallback refresh, Open a thread, Live updates use WebSocket, action_done_text(), answer_done(), chat_clear(), chat_ensure_queued() (+54 more)

### Community 2 - "jsmntok_t"
Cohesion: 0.13
Nodes (40): jsmn_init(), jsmntok_t, attachment_summary(), big_json_parse(), chat_add(), chat_item_attachment(), clean_markdown(), fetch_archived() (+32 more)

### Community 3 - "Change recipes"
Cohesion: 0.08
Nodes (55): Add a card action, Add a chat item type, Add a Lucide icon, Add a section, Add a top bar button, Archived threads, Change recipes, Change the app library icon (+47 more)

### Community 4 - "jsmn.h"
Cohesion: 0.16
Nodes (19): jsmn_alloc_token(), jsmn_fill_token(), jsmn_parse(), jsmn_parse_primitive(), jsmn_parse_string(), jsmn_parser, pos, toknext (+11 more)

### Community 5 - "Decisions"
Cohesion: 0.10
Nodes (20): Work groups and the visible window, A setup page on the reader, Chat item actions, Decisions, Inline images, LAN pairing before T3 Connect, Lucide icons, Native C, not a web app (+12 more)

### Community 6 - "Agent guide: pb629-t3reader"
Cohesion: 0.05
Nodes (36): Agent guide: pb629-t3reader, Data model, Documentation, Emulator traps, Fixed paths, Golden commands, Invariants: do not break these, Known limits (+28 more)

### Community 7 - "hold_tick"
Cohesion: 0.29
Nodes (8): Thread actions and press and hold, draw_hold_circle(), hold_tick(), inside(), isqrt_int(), open_actions(), start_hold(), touch_hold_start()

### Community 8 - "Traps and fixes"
Cohesion: 0.07
Nodes (28): A full Proxmox disk broke the Proxy Manager, A long thread can exceed the first limits, A reboot can show a PIN lock, A sent reply can be queued, A stale list index can target the wrong thread, API notes, Dark mode needs both config files and a reboot, Development notes (+20 more)

### Community 9 - "json_parse"
Cohesion: 0.14
Nodes (32): Change auth or the gate, Server calls, check_session(), connect_now(), device_poll(), ensure_network(), exchange_token(), fetch_descriptor() (+24 more)

### Community 11 - "handle_client"
Cohesion: 0.29
Nodes (7): The SDK already has `url_decode`, decode_percent(), handle_client(), parse_pairing(), respond(), send_all(), setup_server()

## Knowledge Gaps
- **10 isolated node(s):** `pos`, `toknext`, `toksuper`, `JSMN_ERROR_INVAL`, `JSMN_ERROR_NOMEM` (+5 more)
  These have ≤1 connection - possible missing edges or undocumented components. (Counts symbols only; 113 node(s) total have ≤1 connection when file, concept and rationale nodes are included.)
- **2 thin communities (<3 nodes) omitted from report** — run `graphify query` to explore isolated nodes.

## Suggested Questions
_Questions this graph is uniquely positioned to answer:_

- **Why does `Agent guide: pb629-t3reader` connect `Agent guide: pb629-t3reader` to `json_parse`, `Change recipes`?**
  _High betweenness centrality (0.176) - this node is a cross-community bridge._
- **Are the 2 inferred relationships involving `fetch_transcript()` (e.g. with `jsmn_init()` and `jsmn_parse()`) actually correct?**
  _`fetch_transcript()` has 2 INFERRED edges - model-reasoned connections that need verification._
- **What connects `pos`, `toknext`, `toksuper` to the rest of the system?**
  _10 weakly-connected nodes found - possible documentation gaps or missing edges._
- **Should `main.c` be split into smaller, more focused modules?**
  _Cohesion score 0.06060606060606061 - nodes in this community are weakly interconnected._
- **Why does `Traps and fixes` connect `Traps and fixes` to `handle_client`?**
  _High betweenness centrality (0.107) - this node is a cross-community bridge._
- **Should `copy_text` be split into smaller, more focused modules?**
  _Cohesion score 0.08143839238498149 - nodes in this community are weakly interconnected._
- **Should `jsmntok_t` be split into smaller, more focused modules?**
  _Cohesion score 0.1254355400696864 - nodes in this community are weakly interconnected._