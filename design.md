# Unreal Game IQ — Design Document

**Status:** Draft v0.1 · June 2026
**Owner:** Buckley Builds LLC
**Related products:** [VibeUE](https://www.vibeue.com/) (acts on a live editor), [Unreal Engine Skills](https://www.unrealengineskills.com/) (engine knowledge for agents)

---

## 1. One-line pitch

**Unreal Game IQ knows your game.** It builds a continuously updated, queryable model of an Unreal Engine project — assets, Blueprints, C++, config, and how they connect and change over time — and exposes that model to you and to AI agents. Ask a real question about your game and get a grounded, cited answer; point an agent at your project and it stops guessing.

## 2. The problem

An Unreal project is the worst-indexed codebase in software:

1. **Half the logic is invisible to text tools.** Blueprints, DataTables, Behavior Trees, materials, and levels are binary `.uasset` files. `grep` returns nothing. An AI agent pointed at the repo literally cannot read half the game. This is the single biggest reason agents underperform on UE projects.
2. **The connective tissue is implicit.** "What breaks if I delete this texture?" "Who calls this event?" "Which levels use this Blueprint?" The answers exist only inside the editor's Asset Registry and reference viewer — slow to open, impossible for an agent to use, and gone the moment the editor closes.
3. **Knowledge lives in heads.** "How does the damage system work?" spans a C++ component, two Blueprints, a DataTable, and a config file. Nobody documented it; the one person who knew left the team or forgot.
4. **Change is opaque.** A `.uasset` diff in source control is a binary blob. "What actually changed in combat since the last milestone?" is unanswerable without replaying history in the editor.

Existing tools each see a slice: the editor sees everything but only interactively; IDEs see C++ only; source control sees files, not meaning. Nothing holds the whole game in one queryable place.

## 3. Product pillars (matches the site)

| Pillar | Meaning |
|---|---|
| **Knows your game** | A persistent index of every asset, Blueprint, class, and the dependency/reference graph between them — kept fresh as the project changes, with history. |
| **Answers, not searches** | Natural-language questions get grounded, cited answers ("Fall damage is applied in `BP_PlayerCharacter` → `OnLanded`, which calls `UHealthComponent::ApplyDamage` defined in `HealthComponent.cpp:142`"), not a list of 200 search hits. |
| **Built for AI workflows** | The index is exposed as an MCP server. Any agent (Claude Code, Copilot, Cursor) gets project context as tools — the missing third leg next to engine knowledge (UE Skills) and editor control (VibeUE). |

## 4. Who it's for

- **Primary: solo devs and small teams using AI agents.** They want the agent to stop guessing about their project. Game IQ is what makes "fix the bug in my reload logic" work when the reload logic is a Blueprint.
- **Secondary: the humans on those teams.** Onboarding ("explain the inventory system"), hygiene ("what's unused?", "why is the build 40 GB?"), and impact analysis before risky changes.
- **Later: mid-size studios** with Perforce, build farms, and stricter IP requirements. Local-first design (see §9) is what keeps this door open.

## 5. How it works — the loop

```
                ┌──────────────────────────────────────────────┐
                │                YOUR PROJECT                  │
                │  .uproject  Source/  Content/  Config/  VCS  │
                └──────┬───────────────────────────┬───────────┘
                       │ extract                   │ watch
                       ▼                           ▼
            ┌─────────────────┐          ┌──────────────────┐
            │   EXTRACTORS    │          │  CHANGE WATCHER  │
            │ asset registry  │◄─────────│ fs events + VCS  │
            │ BP graph dump   │ re-index │ commits          │
            │ C++ reflection  │  deltas  └──────────────────┘
            │ config/ini      │
            └────────┬────────┘
                     ▼
            ┌─────────────────┐
            │  KNOWLEDGE BASE │   entities + edges + text + vectors
            │  (local SQLite) │   snapshots over time
            └────────┬────────┘
                     ▼
            ┌─────────────────┐
            │   QUERY ENGINE  │   graph queries · hybrid search · synthesis
            └────────┬────────┘
                     ▼
        ┌────────────┴────────────┐
        ▼                         ▼
  ┌───────────┐            ┌────────────┐
  │ MCP SERVER│            │  CLI / UI  │
  │ (agents)  │            │  (humans)  │
  └───────────┘            └────────────┘
```

### 5.1 Extraction (the hard, defensible part)

Extraction must cover **every `.uasset` in the project — not just Blueprints**. A question like "which meshes still use the old skeleton?" or "what's driving this material parameter?" is exactly the kind of thing Game IQ exists to answer. To make full coverage tractable, extraction is a small *framework* rather than a fixed list of extractors: every asset gets shallow coverage for free **from UE's own reflection/export machinery** (so "an extractor per asset type" is largely a myth — see below), and high-value asset classes get bespoke deep extractors ("recipes") that are mostly curation on top of that free baseline. Three depth tiers:

- **Tier 0 — Registry (every asset, free).** From the Asset Registry: identity, class, package path, tags/metadata, and the **dependency/referencer graph**. Covers all assets of every type with zero per-type code, and alone answers "what uses X?".
- **Tier 1 — Typed summary (per-class recipes).** Structured extraction of what each asset *is*: its shape, settings, and outgoing semantic links.
- **Tier 2 — Logic rendering (the killer feature).** Graph-bearing assets rendered as **pseudocode/structured text** ("On BeginPlay → if HasWeapon → Spawn BP_Muzzle…") so their logic is greppable, embeddable, and quotable in answers. The engine hands us the raw graph as faithful text via `FEdGraphUtilities::ExportNodesToText` (the BP-node clipboard format) — **no bytecode decompilation** — so the only custom code is the per-graph-family renderer (K2 Blueprint, material expressions, anim state machines, Behavior Trees) that turns that node/pin text into pseudocode.

Initial recipe set, covering the asset classes that dominate real questions:

| Asset class | Tier 1 summary | Tier 2 logic |
|---|---|---|
| Blueprint (Actor/Component/Widget/etc.) | parent class, variables, components, functions, dispatchers, interfaces | event/function graphs as pseudocode |
| Material / Material Function | shading model, blend mode, parameters, texture refs, usage flags | expression graph as pseudocode |
| Material Instance | parent chain + **only the overridden parameters** | — |
| Skeleton | bone hierarchy, sockets, slots, curve names | — |
| Skeletal Mesh | skeleton link, LODs, material slots, morph targets, vert/tri counts, physics asset | — |
| Static Mesh | LODs, material slots, UV channels, collision setup, sockets, tri counts | — |
| Texture | dimensions, pixel format, compression, texture group, sRGB, virtual-texture flag, on-disk size *(shipped as `detail.facts` + `detail.diskBytes`)* | — |
| Anim Sequence / Montage / BlendSpace | skeleton, length, curves, notifies, slots | — |
| Anim Blueprint | target skeleton, anim graph structure | state machines + transition rules as text |
| Behavior Tree / Blackboard | composites, decorators, services, tasks, blackboard keys | tree as indented text |
| Niagara System / Emitter | emitters, modules, exposed parameters | module stack summary |
| Level / World | actor inventory (label, class, transform); per-actor detail — lights: intensity/color/mobility, static-mesh actors: mesh; per-class counts; each actor a searchable chunk | — |
| Input Mapping Context / Input Action | key→action mappings (`IA_Jump ← SpaceBar…`), action value types, `references`(via `maps`) edges | — |
| DataTable / CurveTable | row struct + row count; **every DataTable row as a searchable `datatable-row` child** with `references` edges to the assets its cells name | — |
| Level Sequence | bindings (possessable/spawnable + class), camera cuts, typed `plays-anim` / `plays-audio` / `plays-sequence` edges with per-section binding + start/end seconds | timeline chunk ("who is on screen at 14 s") |
| Sound Cue / MetaSound | *(generic reflection fallback today)* | graph summary *(planned)* |
| Physics Asset, GameplayTags, DataAssets, everything else | typed **property bag via reflection fallback** (`ExportTextItem` over every UPROPERTY) + object-ref edges | — |

**Reflection export is the foundation, not a fallback — no asset is invisible.** UE serializes any loaded UObject's `UPROPERTY`s to structured text with *zero per-type code* — via `FJsonObjectConverter` (UStruct→JSON), the lower-level `FProperty::ExportTextItem`, or the generic `ObjectExporterT3D`; for Levels/Actors, `LevelExporterT3D`/`ActorExporterT3D` (the editor's own copy/paste format) yield the actor inventory and per-asset overrides directly. This property-bag export runs for *every* asset class — plugin types, marketplace systems, new engine features — guaranteeing 100% coverage. A Tier 1 recipe is then a thin **curation** pass over that free baseline (pick the ~10 fields that matter, name the semantic edges), plus a small garnish of **computed** values that aren't stored as properties (tri counts, LOD screen sizes, texture dimensions, on-disk size — small accessor calls). Recipes are versioned and pluggable so users/plugins can register their own for custom asset types. *(All of this needs the UObject loaded — i.e. the commandlet/in-editor path; it does nothing for the editor-less path, which still relies on raw file parsing — see §11.)*

Alongside the asset framework, two non-asset extractors:

- **C++ extractor.** Parses `Source/` for the reflection surface (UCLASS / USTRUCT / UFUNCTION / UPROPERTY / delegates) plus class hierarchy and file locations. MVP uses a lightweight header parse (the reflection macros make UE headers unusually regular); a clangd-index backend can come later for call graphs. Cross-links everywhere: a BP node calling a `UFUNCTION`, a mesh referencing a C++ component class, a DataTable using a USTRUCT row type — all become edges.
- **Config/project extractor.** `.ini` files, `.uproject`/`.uplugin`, enabled plugins, maps list, input actions, GameplayTags. Small, but answers a disproportionate number of real questions.

**Everything now runs inside Unreal.** *(This reverses the original "editor-optional" principle — once the Node core was removed (§6.5), all extraction and querying became UE-native.)* The **config/`.ini`/`.uproject` parse** (`GameIQConfig`) and **C++ header parse** (`GameIQCode`) don't load assets, but they run as commandlets in the UE process like the rest. As shipped there are **five extract commandlets** — `GameIQExport` (Tier 0 registry graph), `GameIQAssets` (Tier 1 typed recipes + level actor inventory), `GameIQBlueprints` (Tier 2 pseudocode + variables/components/interfaces), `GameIQConfig`, `GameIQCode` — plus `GameIQIndex` (ingest) and `GameIQBuild` (all-in-one). The design's *editor-less* Tier 0 (parsing the on-disk Asset Registry / `.uasset` files without UE, UAssetAPI-style, §11) is a deferred fallback tier. The live in-editor bridge (instant freshness on save) is shipped (§8); unsaved-state capture remains planned.

### 5.2 Knowledge base

Local-first **SQLite** in `<project>/.gameiq/` (gitignored by default; optionally committed as a team-shared cache).

Data model — deliberately boring:

- **`entities`** — one row per thing: any asset (mesh, material, texture, skeleton, level…), Blueprint, BP function/variable, material parameter, socket, level actor, C++ class/function/property, config section, plugin, **design-doc section**. Columns: id, kind, name, path, parent, **`source` (code / asset / config / doc — fact vs. intent)**, summary, raw JSON detail (the recipe output).
- **`edges`** — typed relations: generic `references`/`depends-on` from the registry, plus semantic types from recipes: `inherits`, `calls`, `implements`, `uses-material`, `uses-texture`, `uses-skeleton`, `overrides-parameter`, `placed-in-level`, `plays-on`, `casts-to`, `plays-anim`/`plays-audio`/`plays-sequence` (Level Sequences), and `loads-by-path` (a C++ `/Game/...` string literal; `%s` format strings and folder literals become `asset-pattern:` wildcard targets). Typed edges are what turn "what references X" into "which *meshes* use this *skeleton*." A placed actor's own material choices (slot overrides and overlay materials on its mesh components) are `uses-material` edges from the `level-actor`, `attrs.via` = `material-override` / `overlay-material`: they live in the actor (in World Partition levels, in its One-File-Per-Actor package, which the registry pass skips), so without them "what uses this material" cannot name the actor. Actors past the per-level actor cap get no entity; the level carries their materials instead (`uses-material`, `via` = `unlisted-actor`), so after a full extraction such a material keeps a user. Self-edges are never stored (an asset's own `ThumbnailInfo` subobject once made 418 assets look used).
- **`chunks`** — text units for retrieval (BP pseudocode per function, recipe summaries per asset, C++ signatures + doc comments, config blocks, ingested design-doc sections) with an **external-content FTS5 index** (`content='chunks'`, trigger-synced — no second copy of the text) using **porter stemming** ("reload" matches "Reloading"), a **prefix index** (`prefix='2 3'`), and an **`aux` column** of camelCase/underscore-split identifier tokens ("player" matches `BP_PlayerCharacter`) weighted below body text in bm25. Search runs AND-first, then OR, then prefix-OR — first tier with hits wins. Embedding vectors (small local model; pluggable) remain a future tier.
- **`snapshots`** — named, consistent SQLite index states with timestamps and caller metadata. `changes` compares entities, relationships, and indexed chunks, reporting Blueprint structure/logic changes and rename/move detection. Node-level graph diffs remain a future refinement.

**Producer-scoped ingest.** Every entity/edge/chunk is tagged with the `producer` that emitted it (`gameiq-cpp`, `gameiq-ue-registry`, `gameiq-ue-assets`, `gameiq-ue-bp`, `gameiq-config`, …). Re-ingesting a producer replaces only *its own* rows, so producers compose without ordering assumptions or cross-clobbering — e.g. the registry owns a Blueprint's entity while the blueprints producer adds a structure chunk to it, and either can re-run independently. This is what makes the multi-producer, incrementally-refreshed model safe.

### 5.3 Query engine

Three tiers, cheapest first:

1. **Graph queries** — exact, instant: lookups, reference traversal, impact analysis (transitive closure over `edges`), stats. No LLM involved.
2. **Hybrid retrieval** — FTS5 + vector search over `chunks`, fused and reranked. Powers "find anything about reloading."
3. **Synthesis (`ask`)** — retrieval feeds an LLM that composes an answer **with citations** (entity ids → asset paths / `file:line`). Every claim must trace to an entity; uncited claims are dropped. When invoked via MCP, the *calling agent* is the synthesizer — Game IQ returns assembled, cited context. Game IQ only needs its own LLM (bring-your-own-key Claude) for the human-facing CLI/UI `ask`.

### 5.4 Design-intent ingestion (read-only) — **built**

Beyond the project's own files, Game IQ ingests **documentation** — GDDs, level design, brand/style guidelines, art bibles, narrative, UX, audio, production, QA, legal, marketing, and more — as a first-class knowledge source. **Scope is ingestion, not management: Game IQ reads and indexes these docs; it is never a place to author, edit, or store them.** They stay in whatever the team already uses; Game IQ pulls, classifies, chunks, and indexes them into the same store.

This shipped as a set of C++ commandlets wired into `GameIQBuild` (issues #2–#8):

- **Phase 1 — in-repo document extractor (`GameIQDocs`).** Walks markdown / plain-text / HTML / RTF / **DOCX / PDF** docs, splits each on headings into `doc-section` child entities (one FTS chunk each), and classifies every doc by `docType` via path/filename heuristics with a `gameiq.config.json` `docTypes` override. UTF-8 is decoded even without a BOM. **DOCX** is read dependency-free via `FZipArchiveReader` (bundled libzip) → `word/document.xml`, with `w:pStyle` headings preserved; **PDF** text is pulled from FlateDecode content streams via zlib (`BT…ET` / `Tj`/`TJ`) — scanned/image-only PDFs (no text layer) degrade honestly to a skip rather than emit garbage (issue #5).
- **Provenance (issue #3).** A first-class `authority` column: doc content is `stated-intent`, everything extracted from the build (code/BP/asset/config) is `extracted-fact`. Every query result carries it, and the toolset descriptions tell agents design text is intent to verify — a stale GDD can never read as ground truth. `ProjectStats("authority")` and `ProjectStats("doc-types")` report the split.
- **Phase 2 — intent→implementation links (`GameIQLink`) + `Coverage`/`Drift`.** Runs after ingest; matches each doc section to the implementation it names (verbatim entity id = *explicit*, distinctive name/asset token = *inferred*, ambiguity-capped) and writes `describes` edges. Powers two toolset actions: `Coverage` ("which design has an implementation and which doesn't" — e.g. a *Planned Features* doc shows as unimplemented) and `Drift` ("the doc says `intensity = 10` but the DirectionalLight is `6`").
- **Phase 3 — images (`GameIQImages`).** Concept art / level maps / brand assets become `image` entities with path + dimensions + filename/path tags + an optional `<image>.caption.txt` sidecar (the vision-caption hook) — **no pixels in the DB**; the MCP response hands back the file path for a vision agent to open. `GameIQLink` links them (`illustrates`): `BP_Rifle.png`→`BP_Rifle`, `NewMap.png`→the level, brand/logo images→the brand-guidelines doc.
- **Phase 4 — external connectors (`GameIQConnectors`).** v0 ingests a **local export** of an external system (Confluence/Notion/Drive all export to markdown/HTML) via `gameiq.config.json` `externalDocs: [{source, path}]`, with namespaced ids and `source`-tagged provenance so external docs join search/coverage/drift. Live API sync (auth + incremental pull) remains future work in issue #8.

Two rules hold throughout:

- **Local-first holds (§9).** Docs are pulled and indexed *locally*; game content is never pushed to a doc service. Connector credentials are never written to the index.
- **Provenance is tagged.** Code is fact; a doc is *intent*. An answer never presents "the GDD says…" as ground truth — the `authority` tag keeps the two sides distinct even when they surface in one result set.

### 5.5 Scoping the index (config)

"Knows *your* game" means the index shouldn't be dominated by third-party plugin internals. By default the editor-less walk sweeps the whole tree, so a project-root **`gameiq.config.json`** (committed) lists directories to exclude — matched by name (`VibeUE`) or project-relative path (`Plugins/VibeUE`); Game IQ's own plugin is always excluded. Same list is editable in the editor under **Project Settings → Plugins → Game IQ** (`UGameIQSettings`), which writes the JSON; `gameiq index --exclude <dir…>` overrides ad hoc. (On ThirdPerson58, excluding `Plugins/VibeUE` dropped ~2,400 vendored-plugin C++ entities from the index.)

**`shallowPaths`** (2026-07) handles the other axis: marketplace/vendor content living *inside* `/Game` (Megascans, tree packs, character packs…). Assets under a shallow package-path prefix keep full Tier 0 registry coverage (identity + dependency graph) but skip deep extraction — no UObject load in the Assets stage (loading a cold Megascans mesh costs seconds of distance-field/mesh-card DDC builds apiece), no Tier 2 pseudocode in the Blueprints stage. Faster full rebuilds *and* better retrieval: vendor internals stop drowning search results.

## 6. Surfaces

### 6.1 Native editor toolset (the product's center of gravity)

Game IQ ships `UGameIQService`, an in-process UE 5.9 `UToolsetDefinition` exposed through Epic's native MCP endpoint and Python (inside a 5.9 `execute_python` script: `await call_tool("GameIQ.GameIQService.<Tool>", ...)`). There is no Node runtime or standalone stdio server; with the editor closed, `scripts/gameiq_query.py` answers the same queries read-only (§6.2). The plugin also ships `Skills/gameiq/SKILL.md`, which UE 5.9 discovers natively (`/Skills/GameIQ/gameiq`). The current callable surface is:

| Action | What it does |
|---|---|
| `search(query, kind?)` | Hybrid search (FTS5 today) across all chunks; ranked entities with a snippet. |
| `get_entity(id)` | Full detail: summary, chunks (BP pseudocode / recipe), edges, and child entities. **Bounded** — arrays capped with full `counts` + a `truncated` flag so a level with hundreds of actors stays usable. |
| `references(id, direction, depth?, edgeType?, kind?)` | Who uses this / what it uses. `edgeType` filters the relation (`uses-skeleton`, `placed-in-level`, …); `kind` filters the result entity kind. |
| `impact(id, limit?)` | Transitive "what could break if I change or delete this," severity-ranked by edge type — top-N rows plus full per-kind counts and a `truncated` flag (a hub asset no longer dumps thousands of entities). |
| `explain(topic, detailLevel, maxChars, kinds, depth, format)` | Strictly character-budgeted JSON/Markdown context pack. |
| `get_blueprint_context(idOrPath, detailLevel, maxChars, format)` | Compact, prioritized Blueprint pseudocode/recipe export. |
| `export_graph(topicOrId, format, direction, depth, edgeTypes, kinds, maxNodes)` | Deterministic Mermaid, DOT, or JSON graph. |
| `create/list/delete_snapshot` | Named, consistent local SQLite snapshots with metadata. |
| `changes(since, until, kind, pathPrefix, limit, offset)` | Semantic entity, Blueprint logic, and relationship changes. `since`/`until` take a snapshot id, `current`, a git ref or an ISO time; the editor snapshots the index each time git HEAD moves. |
| `project_stats(facet)` | Counts, unused assets (ignoring self, doc and own-child edges; assets named only by C++ literals listed apart as possibly loaded by path), `largest` assets by on-disk size by class and folder, largest dependencies — the hygiene queries. |
| `doctor()` | Index health: schema/tables check, row counts, per-producer breakdown, FTS consistency, freshness per source, assets on disk missing from the index (by folder), docs changed since extraction, and warnings for a missing agent-guide block or an un-gitignored `.gameiq/` — distinguishes "empty project" from "broken index" before trusting empty results. |

`search` and `references` take an `offset` for paging. Graph traversal (`references`/`impact`) runs as a single recursive CTE with the kind/edge-type filters pushed into SQL — the old C++ BFS prepared one edge query per visited node plus one entity load per neighbor.

Every query response carries an index-age stamp (design §8) with a per-source breakdown (`index.bySource`: cpp, assets, blueprints, registry, docs, config, …). Tool calls are served inside the running editor or by the read-only CLI; headless extraction remains available through commandlets.

### 6.2 Commandlets and editor commands

`GameIQBuild`, `GameIQIndex`, and the extractor commandlets provide the headless build surface. In-editor refreshes use `GameIQ.Rebuild`, `GameIQ.ReindexDocs`, and `GameIQ.ReindexCode`.

**Read-only query CLI (2026-11).** `scripts/gameiq_query.py` (stdlib Python: `sqlite3` ships FTS5 and JSON1) opens `.gameiq/index.db` with `mode=ro` (the `sql` command also runs under an authorizer that allows only reads, so `ATTACH`, `VACUUM INTO` and setting pragmas are refused) and serves `search`, `entity`, `children`, `references`, `impact`, `stats <facet>`, `changes <since> [until]`, `doctor` and a read-only `sql`, printing the toolset's JSON envelope. It exists because in a multi-agent project one agent holds the editor and everyone else — subagents, Codex, Cursor — had no way in (one fell back to `grep -a` on the database file). Ranking, unused/largest facets, the disk-gap check and the docs fingerprint mirror the C++ logic.

### 6.3 The ecosystem story

This is the moat — three products, one loop, all under Buckley Builds:

- **Unreal Engine Skills** = how the *engine* works (universal knowledge).
- **Unreal Game IQ** = how *your game* works (project knowledge). ← this product
- **VibeUE** = hands on the *live editor* (action).

An agent task like "add fall damage" becomes: Game IQ `explain("damage")` → grounded plan → UE Skills for correct engine APIs → edit C++ / drive VibeUE for Blueprint changes → Game IQ re-indexes and verifies the new edges exist. Each product is useful alone; together they're a complete agent stack for UE. Cross-promote accordingly.

### 6.4 Why not just VibeUE? (probe vs. index)

VibeUE can already read a Blueprint, its references, and live diffs — so the fair challenge is "why is Game IQ not redundant?" Those are **point inspections against a live editor**: VibeUE is a *probe* (you point it at one thing you already know). Game IQ is *persistent memory* — a precomputed whole-project graph, searchable corpus, and local snapshot history. Queries are currently served by the open editor, while headless commandlets can build/refresh the index.

Game IQ earns its existence **only** on the four axes a live probe is structurally bad at — and at least one must be in the MVP demo or the product has no reason to exist next to VibeUE:

- **Scale** — "which of my 4,000 meshes use the deprecated skeleton?" is one indexed graph query, not thousands of sequential live reads.
- **Availability after indexing** — the persisted index survives editor sessions and can be refreshed by CI/headless commandlets; the shipped query adapter still requires an open editor.
- **Discovery** — "where is reload handled?" when you *don't* know the asset name (hybrid search over a corpus VibeUE doesn't have).
- **History** — "what changed in combat since the milestone?" diffed against any VCS revision, offline.

Relationship, not rivalry: Game IQ does **not** reimplement VibeUE's live reading. VibeUE is the best in-editor extraction surface; Game IQ writes those reads into the persistent index so the same knowledge is queryable whole-project, offline, by any agent, across time. (Game IQ ships its own UE plugin rather than bundling into VibeUE — see §10.1 — but the bridge patterns are shared.)

### 6.5 Epic Developer Assistant / Toolset Registry (UE 5.8)

UE 5.8 ships (Experimental, `EditorOnly`, off by default) a **`ToolsetRegistry`** framework: you register a `UToolsetDefinition` subclass with static `UFUNCTION`s marked `meta=(AICallable)`, and it is surfaced on Epic's **native MCP endpoint** — reaching any agent already connected to the built-in UE MCP *or* VibeUE (which registers its own services into the same registry). This is the "AI Editor Toolset" path.

**Historical architecture decision (2026-07): the Node core was removed.** The original design used a standalone Node/TypeScript core (CLI + stdio MCP + SQLite) with the plugin as one extraction backend. Once every capability was ported to C++ and verified at parity, the Node side was deleted. The current pipeline lives inside Unreal:

- **Serve — native toolset `UGameIQService : UToolsetDefinition`** (the root-level GameIQ plugin, registered via `UToolsetRegistry::RegisterToolsetClass` on `PostEngineInit`) — zero-setup for anyone on the native UE MCP / VibeUE. Its `AICallable` functions cover search/detail, bounded context packs, Blueprint context, deterministic graph export, snapshots/changes, impact, statistics, coverage, drift, and health. They are answered **in-process** by the C++ query engine (`GameIQQuery`) reading `.gameiq/index.db` via UE's **SQLiteCore** (FTS5). No Node spawn or per-call editor-API round-trips.
- **Build & update — `FGameIQStore`** (C++ store+ingest). The **save hook** patches the index directly on save/delete/rename (`FGameIQStore::Patch` — verified: a Blueprint variable value change reflects in the toolset immediately). The **`GameIQIndex` commandlet** ingests the extract JSONs (producer-scoped merge), and **`GameIQBuild`** runs every extractor + ingest in one editor boot. The full C++ build reproduces the old Node build exactly (2245 entities on ThirdPerson58).
- **Editor-less extractors ported** — `GameIQConfig` (`.ini`/`.uproject`/`.uplugin`) and `GameIQCode` (C++ header reflection: UCLASS/USTRUCT/UINTERFACE + UFUNCTION/UPROPERTY, regex + brace-matching) are now commandlets. Entity ids and coverage match the former TS extractors byte-for-byte (config = 26 entities, same `config:<rel>#<section>` ids; `gameiq.config.json` excludes honored).
- **DB journal:** rollback journal (`journal_mode=DELETE`) — and it turns out this is **forced, not chosen**: UE's SQLiteCore registers a custom VFS at **iVersion 1 with no shared-memory (xShm*) methods** (`SQLiteEmbeddedPlatform.cpp` — "we do not provide an implementation for shared memory"), so **`PRAGMA journal_mode=WAL` silently no-ops** under UE. (A 2026-07 attempt to switch to WAL discovered this: the pragma "succeeds" and the DB stays in legacy mode.) Cross-process contention (save hook vs. rebuild ingest vs. queries) is handled by `busy_timeout=3000` plus a bounded `BEGIN IMMEDIATE` retry loop in the store; writes are short transactions. `FSQLiteDatabase` asserts if destroyed while open, so every handle closes on all paths (`ON_SCOPE_EXIT`).
- **⚠ `FSQLiteDatabase::Execute` runs ONE statement.** sqlite3 prepare semantics: everything after the first `;` in the string is silently discarded. A multi-statement migration string "succeeds" while creating only its first table — this shipped empty indexes on every fresh project until 2026-07 (the store stamped `user_version` as migrated while `entities`/`edges`/`chunks` never existed, and nothing checked the returns). Migrations are now arrays of single statements executed individually with checked results; `Open()` verifies the tables actually exist and **self-heals** (rebuild the DB file + invalidate the extract signature caches via a fresh `dbGeneration` meta stamp) when the schema is inconsistent; the Index stage fails loudly if the DB holds zero entities after ingest.
- **Trade-off, revisited (2026-11):** dropping the Node stdio server meant querying required the editor open. A 48-hour multi-agent jam showed the cost (2 index queries against ~1,200 greps), so a read-only Python CLI (§6.2) now covers the editor-closed path. Writes stay editor/commandlet-only.
- Read it competitively too: Epic's assistant + `AgentSkill` concept encroaches on all three Buckley Builds products at once (engine knowledge, project context, in-editor action) — a reason to *own* the project-intelligence layer, delivered where UE devs already are (the editor + its MCP).

## 7. MVP record (v0.1)

This section records the original cut; §14 is the authoritative current status.

**In:**
- Tier 0 for **all** assets (Asset Registry, editor-less) + C++ header reflection parse + config parse.
- The extraction commandlet with the **generic property-bag fallback** (so every asset type has *some* depth from day one) and Tier 1 recipes for the highest-traffic classes: Blueprint, Material/Material Instance, Skeleton, Skeletal/Static Mesh, Texture, Anim assets, DataTable, Level.
- SQLite store, FTS5 search (embeddings behind a flag), graph queries with typed edges.
- Native editor toolset with search, entity, relationship, impact, and project-stat queries.
- Headless build commandlets and PowerShell helpers. Windows first.

**The one hard MVP feature:** Tier 2 pseudocode for Blueprints (headless commandlet) — the demo that makes people gasp ("my agent just read my Blueprint"). Other Tier 2 renderings (materials, Anim BP state machines, Behavior Trees) follow in v0.2 on the same machinery.

Items originally deferred from v0.1 have since landed selectively: live save updates, `explain`, design-doc ingestion/conformance, and local snapshots/semantic `changes`. Remaining roadmap items are listed in §14.

**Success criterion:** on a real project, an agent with Game IQ correctly answers "where is X handled and what references it?" for Blueprint-implemented logic that the same agent without Game IQ cannot answer at all.

## 8. Freshness model

Freshness has two separable jobs, and conflating them is the common mistake: **detection** (what changed) is cheap and editor-free; **extraction** (reading the changed thing) is not, because a binary `.uasset` must be loaded into a UE process to render Tier 1/2 — detecting the change doesn't read it.

- **Detection** — the in-editor asset save/delete/rename hook covers saved UObject changes. A source-tree fingerprint check refreshes changed C++ on editor startup and after Live Coding. A docs fingerprint (stamped by the docs stage) plus a directory watcher on the docs folder reindexes design docs when they change (debounced 10 s and at most one per Auto Reindex Docs Min Interval, 5 minutes by default, because each run is a headless `UnrealEditor-Cmd -run=GameIQDocsBuild` process beside the editor). On editor start, once the Asset Registry has scanned, a **catch-up scan** diffs `/Game` against the index: assets that arrived without a save (marketplace packs, a VCS sync — 1,418 of 3,356 in one jam project) get registry-level rows (identity, size facts, dependencies, tag summary) and assets gone from disk are dropped. Background reindexes queue on the single build runner instead of being dropped when it is busy. Large out-of-editor syncs still benefit from a full `GameIQBuild` for deep recipes.
- **Extraction of changed binary assets** — needs a live UE process. Two modes:
  1. **Incremental rebuild** (`GameIQ.Rebuild` / `GameIQBuild`) — the Assets/Blueprints extractors keep a **signature-only cache** (`asset-hashes.json` / `blueprint-hashes.json`: id → AssetRegistry content hash, keyed to the DB's `dbGeneration`) and emit a **producer-scoped delta** (`mode:"delta"`, `replaces:[changed+removed ids]`, rows only for changed assets). Ingest applies it with `PatchProducerScoped` — replacing only that producer's rows for the listed subtrees, so the registry's rows on the same entities are untouched and order doesn't matter. Unchanged assets are neither re-extracted nor re-serialized. *(v1 of the cache carried every asset's full extracted rows through the JSON side-car — 60 MB of pure duplication per run on Slash; sig-only killed that.)* `-full` forces a from-scratch snapshot (full producer replace).
  2. **In-editor save hook** *(shipped, reworked 2026-07)* — while the editor is open, `UGameIQSaveHookSubsystem` keeps the index in step with edits. A **save** enqueues the package; a low-frequency ticker extracts it (still loaded — instant) and patches SQLite directly, one package per tick, entirely **off the save critical path** (saving never stalls on Game IQ; a WP level save no longer pulls hundreds of external-actor packages — the hook skips them and leaves that to the build). **Delete/rename** patch immediately (cheap subtree drop). Hook rows use the **same producer ids as the commandlets**, so rebuild deltas supersede hook patches cleanly (the old distinct "bridge" producer left orphaned rows rebuilds never replaced).
- **No drain step.** The save hook writes straight into SQLite using short transactions plus `busy_timeout`; UE's SQLite VFS does not support WAL shared memory, so the store uses rollback-journal mode. There is no pending-delta directory or always-on sidecar process.
- Every query response carries an index-age stamp so agents (and humans) know how stale the answer might be — globally and per producer (`meta` key `producerIngestAtIso:<producer>`), because the global stamp moves on any write and once hid a docs extract three days older than everything else.
- **Snapshots follow git.** Every snapshot manifest records `gitHead`/`gitBranch`; the editor polls HEAD (a file read) every 30 s and takes an automatic snapshot when it moves (newest N kept). `Changes` resolves a git ref to that commit's snapshot, or the newest one before its commit time.

**Verified end-to-end** on ThirdPerson58: (1) change a Blueprint variable's value → save → next `game_iq` query shows the new default (read from the CDO, not the authored string); (2) create/save a non-Blueprint asset (Material) → its Tier 1 recipe appears; (3) delete an asset → it's gone from the index; (4) rename an asset → old id gone, new id present — all auto-drained on the next query with no full rebuild. **Gap:** *unsaved* in-editor edits aren't captured (save is the trigger).

## 9. Privacy & IP

Non-negotiable for adoption: **the index never leaves the developer's machine by default.** No cloud ingestion of game content. Embeddings computed locally. Telemetry limited to anonymous usage counts (opt-out), same convention as the skills MCP usage tracking. Team-sync of the index (later) goes through infrastructure the team controls or an explicit opt-in cloud tier. This is both the right thing and a sales weapon against any cloud-first competitor.

## 10. Tech stack (current)

Game IQ is **an all-C++ Unreal Engine 5.8 editor plugin** — one artifact, no external runtime. *(History: it began as a standalone Node/TypeScript core with the plugin as one extraction backend. Every piece — store, ingest, the six query actions, and the editor-less config/C++ extractors — was ported to C++ and verified at parity, then the Node core was removed 2026-07. See §6.5.)* Everything runs in-process against each project's `.gameiq/` index.

- **Serve / query:** C++ (`GameIQQuery`) over UE's `SQLiteCore` (FTS5), exposed as the `UGameIQService` toolset on UE 5.8's native `ToolsetRegistry` (§6.5). No standalone server, no MCP client config.
- **Extract:** commandlets — `GameIQExport` (Tier 0 registry graph), `GameIQAssets` (Tier 1 recipes + level actors), `GameIQBlueprints` (Tier 2 pseudocode), `GameIQConfig` (`.ini`/`.uproject`), `GameIQCode` (C++ headers) — and `GameIQBuild` runs them all + ingest in one boot. Module deps: `AssetRegistry`, `Json`, `SQLiteCore`, `ToolsetRegistry`, `EnhancedInput`, `DeveloperSettings`, plus editor modules for Tier 2.
- **Store & update:** SQLite via `SQLiteCore` + FTS5, rollback journal; `FGameIQStore` owns writes (full build + live save-hook patches). Vectors (sqlite-vec) remain a future tier.
- **Licensing/business (placeholder):** free core for indie/solo, paid team tier (sync, CI, dashboard). Decide before public beta.

### 10.1 Repository & distribution layout

**One repo, one artifact — the plugin.** The former monorepo (Node core + shared schema + plugin) collapsed to just the plugin once Node was removed; the schema is now C++ constants (`GameIQ::SchemaVersion` in `GameIQJson.h`, in lockstep with the SQLite migrations in `GameIQStore.cpp`).

```
unreal-game-iq/
  GameIQ.uplugin
  Source/GameIQ/ # all C++ plugin source
  Content/       # agent-guide sample
  scripts/       # deploy.ps1 + build-index.ps1 (GameIQBuild)
  design.md / README.md
```

- **The repository root is the plugin root** and maps directly to `<Game>/Plugins/GameIQ/`. The module is editor-only, so nothing cooks into a packaged game.
- **Delivery:** clone the repository directly as `<Game>/Plugins/GameIQ`, or use `deploy.ps1` to copy only the plugin payload and enable it. `build-index.ps1` runs `GameIQBuild`. Marketplace packaging remains a future option.

## 11. Prior art & building blocks

Techniques and libraries worth studying or reusing:

- **[UAssetAPI](https://github.com/atenfyr/UAssetAPI)/UAssetGUI** (MIT, .NET) — reads/writes uncooked `.uasset` incl. raw Kismet (Blueprint) bytecode, JSON serialization. **Proves editor-less Blueprint reading is feasible.** Caveat: it sees compiled bytecode, not the node graph — pseudocode from bytecode is decompilation (harder, lossier). Likely conclusion: the editor/commandlet path renders full-fidelity graphs from `FEdGraphUtilities::ExportNodesToText` (the actual node graph as text, not bytecode — §5.1), relegating UAssetAPI-style bytecode parsing to the no-editor fallback tier only.
- **[CUE4Parse](https://github.com/FabianFG/CUE4Parse)** (Apache-2.0, FModel team) — battle-tested C# parser for *cooked* packages; relevant later for packaged-build size/stats analysis, plus `kismet-analyzer` for bytecode analysis.
- **[BPMerge](https://forums.unrealengine.com/t/open-source-bpmerge-deterministic-3-way-merge-for-unreal-engine-blueprints/2722265)** (open source) — extracts a **semantic IR from `.uasset`** for 3-way Blueprint merge, writes back via editor Python. Direct validation of our snapshot/semantic-diff design (§5.2); study its IR before inventing ours.
- **Asset diff ecosystem** — Epic's own [asset text-export diffing](https://www.unrealengine.com/en-US/blog/diffing-unreal-assets) and the in-editor Blueprint diff tool, plus community tools ([uasset-diff-tool](https://github.com/theqoqqi/uasset-diff-tool), BPDiffer). Confirms the pain around binary diffs is real and unsolved outside the editor.
- **tree-sitter (C++ grammar)** — proven approach for fast, robust parsing of UE's reflection macros without a full compiler; the right base for our C++ extractor.
- **Generic code-AI indexers** (Cursor, Sourcegraph, Greptile) — index text only; Blueprints are invisible to all of them. They set UX expectations ("my agent knows my codebase") that UE projects can't meet today — that expectation gap is our market.

**Historical market read (pre-native pivot):** the original opportunity was a persistent,
editor-optional, agent-agnostic intelligence layer. The shipped product kept the local-first index and
history but chose a native editor toolset for querying; a standalone query path is no longer claimed.

## 12. Open questions

1. **Pseudocode fidelity:** how lossy can the Blueprint rendering be before agents draw wrong conclusions? Needs an eval set (reuse the skill-eval harness approach from the UES repo).
2. **Index time/size budget:** target = full index of a 50 GB project in minutes, incremental updates in seconds. Validate on a real mid-size project early.
3. **One multi-action MCP tool vs. several:** follow the UES v2 consolidation? (Leaning yes.)
4. **Commit the index?** Shared `.gameiq/` cache in VCS vs. everyone indexing locally. Probably: local by default, exportable bundle for teams.
5. **Trademark check:** clear "Game IQ" before launch.
6. **UEFN/Verse:** out of scope for now, but the entity/edge model shouldn't preclude it.
7. **Level extraction at scale:** a 10k-actor open-world map could explode index size if every actor becomes an entity with full overrides. Need an aggregation strategy (per-class counts + only actors with meaningful overrides?) and a real-world benchmark.
8. **Recipe priority order beyond MVP:** which Tier 1/2 recipes matter most after the initial set — Niagara? MetaSounds? PCG graphs? Decide from beta-user query logs rather than guessing.
9. **Design-doc ingestion (§5.4):** Phase 1 just makes doc sections retrievable and lets the agent connect intent to implementation — the open question is whether agent-side connecting is *good enough* in practice, or whether the explicit doc→code edges of Phase 2 are needed sooner than expected. The hard Phase 2 problem is *how* to link a prose section to the right entities (heading/naming heuristics vs. LLM-assisted matching). Which connectors first (local markdown + Drive likely)?
10. **Plugin delivery — source vs. precompiled (§10.1):** a source plugin needs the game to be a C++ project and compiles per engine version (5.7 vs 5.8…); precompiled binaries avoid that but mean maintaining a per-version build matrix (and a Fab/marketplace listing). Decide before beta — it gates BP-only projects.
11. **EDA / Toolset Registry investment (§6.5):** how much to build against an Experimental, `NoRedist` 5.8 API while it churns — ship the thin adapter early for the dock-context win, or wait until it stabilizes?
12. **World Partition level actors — FIXED.** The Level recipe reads `PersistentLevel->Actors` (correct for non-WP maps), *and* now resolves World Partition maps: it queries the Asset Registry for the level's `__ExternalActors__/` One-File-Per-Actor packages, loads each, and extracts it as a typed, level-linked `level-actor` entity with full light/mesh detail — no WP grid initialization needed. Derived infrastructure (WorldPartitionHLOD, MiniMap) is counted but not emitted as entities so real actors aren't buried; `__ExternalActors__` is skipped by the generic sweep so those actors aren't also orphaned generic assets. Actor chunks carry the camelCase-split class ("Directional Light") so `search "light"` matches compound class tokens. *Verified on ThirdPerson58: NewMap went from 3 → 75 actors; "what lights are in NewMap" is now one `search` call returning the DirectionalLight/SkyLight with intensity/color/mobility/shadows/visible — vs. the earlier 12-call failure that only found a misleading `bEnabled=False`.*

## 13. Trademark note

All public materials follow the existing convention: Unreal® is a trademark of Epic Games, Inc.; Unreal Game IQ is an independent Buckley Builds LLC product, not affiliated with or endorsed by Epic Games. Keep marketing version-agnostic ("Unreal Engine", not "UE5.x").

## 14. Implementation status (v0.1, as of 2026-08-25)

Snapshot of shipped vs. planned so the vision above doesn't read as done. Verified end-to-end on **ThirdPerson58 (UE 5.8)**: extract → index → MCP → agent.

**Shipped**
- Single root-level all-C++ UE plugin: extractor commandlets, `FGameIQStore` (SQLite+FTS5 store + producer-scoped ingest), `GameIQQuery` (query engine), `UGameIQService` (native toolset); `scripts/deploy.ps1` + `build-index.ps1`. No Node — the former TS core was ported to C++ and removed (§6.5).
- **Editor-less:** C++ header reflection parse, config/`.ini`/`.uproject` parse, directory-exclude config (§5.5).
- **Commandlets:** `GameIQExport` (Tier 0 registry graph), `GameIQAssets` (Tier 1: static/skeletal mesh, texture, skeleton, data table, material, **Input Mapping Context/Action**, **level actor inventory with light/mesh detail**, generic reflection fallback for the rest), `GameIQBlueprints` (Tier 2 pseudocode + variables/components/interfaces).
- **Edges:** `depends-on`, `references`, `inherits`, `implements`, `calls`, `uses-material`, `uses-texture`, `uses-skeleton`, `placed-in-level`.
- **MCP — native toolset (§6.5):** `UGameIQService` on UE 5.8's `ToolsetRegistry` / Epic's MCP endpoint, in-process C++ via SQLiteCore, zero-setup for UE-MCP/VibeUE agents. Includes bounded context/Blueprint packs, graph export, and snapshot/semantic-change tools. (The Node stdio server was removed; querying now requires the editor open.)
- **Editor UI — Tools ▸ Game IQ:** a dockable Slate panel (`SGameIQPanel`) showing index stats (project, DB size, last-built time, entity counts by kind, edge count) with **Rebuild Index** (full) and **Reindex Documents** (docs/images/external sources only) buttons. Registered as a nomad tab + Tools-menu entry from the module.
- **Build orchestration — `FGameIQBuildRunner`:** both panel buttons and the `GameIQ.Rebuild` / `GameIQ.ReindexDocs` console commands go through this shared runner, which spawns the commandlet as a background `UnrealEditor-Cmd` process (never in-process — a live editor trips engine ensures that a clean commandlet process doesn't), captures its stdout over a pipe, and surfaces live per-stage progress via a persistent Slate notification and the Output Log (`LogGameIQRunner`). The verdict comes from a **result marker** (`.gameiq/last-build.json`: success flag + duration + post-build row counts) the build commandlets write as their last act — never from the process exit code, which is the engine's logged-error count and is routinely nonzero on clean runs (the panel used to report "rebuild failed (exit code 1)" on verified-successful builds). The success notification shows the entity/edge/chunk counts.
- **Build timing:** `GameIQBuild`/`GameIQDocsBuild` time each stage (logged as it completes) and append a record (per-stage seconds + total) to `.gameiq/build-timings.json` (last 20 runs) via `GameIQBuildTiming.h`, so rebuild performance is comparable across runs as the project grows. The Assets and Blueprints extractors (the ones doing full synchronous asset loads — the slowest stages on a large project) additionally log a ~2s heartbeat (with loaded/tag-only/cache-hit counts) while they run, so a long stage reads as "still working" rather than "stuck".
- **Build shape (2026-07):** only **Assets + Blueprints** get their own `UnrealEditor-Cmd` subprocess (they load assets); the five cheap stages (registry export, C++ parse, config, docs, images, connectors — pure file work) run **in-process in `GameIQBuild` while those two grind**, instead of paying a ~25-30s engine boot each for seconds of real work. Stage success is judged by **output-file freshness**, not the subprocess exit code (UnrealEditor-Cmd's exit code counts benign logged engine errors and is routinely nonzero on clean runs); a stage that exits without refreshing its extract file is reported as a real failure and its stale output is **skipped by the ingest** (`-skipfiles=`) so an old delta can't roll the index backwards. The Assets stage loads only the classes whose recipes need a UObject (meshes, materials, skeletons, data tables, input assets, levels); **everything else is summarized from AssetRegistry tags with no load** (object-path tag values still become typed edges, e.g. an AnimSequence's `Skeleton` tag → `uses-skeleton`), which removed the single biggest cost of a full rebuild. GC runs on memory pressure (checked every 64 loads) with a hard backstop, not on a fixed small interval. After ingest the Index stage **verifies row counts in the DB** and fails the build if the index is empty.
- **Editor-native pipeline (§6.5):** `FGameIQStore` (C++ store+ingest) owns building *and* updating the index. The save hook patches SQLite directly on save/delete/rename; `GameIQIndex` ingests, `GameIQBuild` runs all extractors + ingest in one boot. The editor-less extractors are C++ too (`GameIQConfig`, `GameIQCode`). Verified live: a Blueprint variable value change is visible immediately; the full C++ build reproduces the old 2245-entity index exactly.
- **Incremental updates (§8):** in-editor save hook (`UGameIQSaveHookSubsystem`) writes directly into the index on any asset save (Blueprints and non-Blueprints via the shared recipes) and on delete/rename (Asset Registry delegates). Verified live: variable-value change, non-BP save, delete, and rename all reflect immediately, no full rebuild and no Node.
- Cross-language robustness: BOM-tolerant JSON reader, UTF-8 output, bounded `get_entity`.
- **Automation tests** (`GameIQTests.cpp`, `Automation RunTests GameIQ`): store/schema/FTS and patch semantics, ranking/id resolution, bounded JSON/Markdown context packs, Blueprint context export, deterministic cyclic mixed-kind graph export, and named snapshot semantic changes.

**Post-jam upgrades (2026-11, from a 48-hour multi-agent UE 5.9 project)** — `Skills/gameiq/SKILL.md` and agent-guide warnings (Doctor, panel, editor log); read-only query CLI; UE 5.9 helper-script defaults (engine from `EngineAssociation`, `.uproject` by glob); docs auto-reindex and per-source freshness; file walk skips dot-directories, linked worktrees and config globs; no self-edges and an `unused` facet that ignores doc/own-child edges and separates `loads-by-path`; DataTable rows and C++ `/Game/...` literals indexed; size/cook facts and a `largest` facet; Level Sequence typed edges and timeline; Doctor disk-versus-index gap and an editor catch-up scan; git-tied snapshots; 5.9 `call_tool` guide and `.gameiq/` gitignored by `GameIQ.GenerateAgentConfig`.

**Not yet built** — editor-less Tier 0 (registry-file parsing, still commandlet-only); save hook for *unsaved* edits (§8; save/delete/rename now covered); node-level `.uasset` graph diffs beyond indexed semantic changes; embeddings (FTS5 only); `ask` synthesis; Tier 2 for materials/AnimBP/Behavior Trees; bespoke recipes for Niagara/Sound/Physics (generic fallback today); Mac/Linux; team sync.

**Recently fixed** — Enhanced Input events in Blueprint graphs. The Tier-2 pseudocode extractor only treated `UK2Node_Event`/`FunctionEntry` as graph roots, so `UK2Node_EnhancedInputAction` nodes (and legacy Input* nodes) rendered as nothing — the input-system logs wrongly concluded the bindings were in native C++. Now any node implementing `IK2Node_EventNodeInterface` is an event root, so a character's `IA_Move`/`IA_Jump`/`IA_Sprint` → handler bindings render with their trigger phases. *Verified: BP_ThirdPersonCharacter now shows IA_Sprint → Set MaxWalkSpeed 600→2000, etc., in one chunk — the logs' "must be C++" was a rendering gap, not a real one.*

**Known gaps** — base-material texture refs only via Tier 0 `depends-on` (headless `GetUsedTextures` returns empty; MI overrides are typed); level per-actor entities capped at 500, `get_entity` children capped at 50 (use `search`/`references` for the full set; full class counts always reported, §12.7).
