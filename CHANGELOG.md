# Changelog

## [3.3.0] - 2026-11-30 — Multi-Agent Workspace Auto-Resolution, Compaction-Safe Rehydration, Causal Session Telemetry, Build Receipts & Deterministic Search

### Frictionless Multi-Agent Workspace Auto-Resolution & Schema Unification (`include/migratool/workspace_registry.hpp`, `src/workspace_registry.cpp`, `include/migratool/gateway.hpp`, `src/mcp.cpp`, `src/main.cpp`, `src/gateway.cpp`)
- **Zero-`--project` MCP Auto-Binding (`initialize.rootUri` / `workspaceFolders` / `--auto-cwd`)**:
  - Added `resolve_project_selector_or_dir()` and `infer_project_from_target_path()` with RFC-compliant `file://` / `file:///` percent-decoding, registered-workspace lookup, automatic external `%LOCALAPPDATA%\Migratool\workspaces\<slug>-<hash>\workspace.json` registration (zero target-tree pollution), and hard `WORKSPACE_ROOT_UNSAFE` rejection for filesystem volume roots (`C:\`, `D:\`) and OS system/temp directories.
  - Upgraded `mcp_server()` in `src/mcp.cpp` to bind the active workspace automatically from `initialize.params.rootUri` or `initialize.params.workspaceFolders[0].uri`, `--auto-cwd` / `MIGRATOOL_MCP_AUTO_CWD=1`, per-call `arguments["project"]` (accepting `.json` path, directory path, `file://` URI, or workspace slug), or enclosing-workspace inference from absolute target file paths on `read_bundle`, `batch_edit`, `read_file`, `edit_file`, `create_file`, and `search_pattern` (while preserving fail-closed `NO_ACTIVE_WORKSPACE` on bare empty `{}` calls when unconfigured).
- **MCP Schema & Profile Alignment (`BM1` Verified)**:
  - Registered `visual_audit` directly in `gateway.cpp` `definitions` and `agent_os_set`, removing the legacy `mcp.cpp` fallback shim (`core`: `12` tools / `3,972 B` <= `4,000 B`; `agent-os`: `27` tools / `8,669 B` <= `9,000 B`; `full`: `72` tools / `21,974 B` <= `22,000 B`).
  - Fixed `run_verified` `command` JSON Schema (`Json::object()` instead of `type: "array"`) so strict JSON-Schema validators in Codex, Claude Code, and Antigravity accept both shell command strings and `argv` arrays.
  - Synchronized MCP `initialize.result.serverInfo.version`, CLI `--version`, Win32 PE `FileVersion`/`ProductVersion`, and release manifests dynamically from `CMakeLists.txt` (`3.3.0`).

### 3-State Compaction-Safe Session Read Cache, `context_epoch` & Cross-Agent Parameter Aliases (`src/agent_supertools.cpp`)
- **Compaction-Safe Rehydration & `context_epoch` Isolation (`session_read_cache` Schema v3)**:
  - Upgraded `runs_telemetry_schema` to version `3` with idempotent `ALTER TABLE` migrations adding `compaction_epoch`, `in_context`, `cumulative_bytes_at_read`, and `context_epoch` to `session_read_cache`.
  - Replaced binary session skip logic with a 3-state cache (`ACTIVE_IN_CONTEXT` -> `UNCHANGED_IN_SESSION` + `structural_anchor`; `EVICTED_BY_COMPACTION` or `context_epoch` transition -> `REHYDRATED_AFTER_COMPACTION` full text; `EVICTED_BY_CONTEXT_WINDOW` via `context_window_retention_bytes` -> `REHYDRATED_CONTEXT_WINDOW` full text) so compacted agents are never starved of source text.
  - Attached `structural_anchor` (`start_line`, `end_line`, `total_lines`, comment-skipping `signature_preview`) to `UNCHANGED_IN_SESSION` responses, and added `agent_wake(after_compaction: true | compaction_epoch | context_epoch)` (`compaction_rehydration_armed`, `compaction_marked_evicted`).
- **Universal Multi-Agent Parameter & URI Normalization**:
  - `read_bundle` now accepts native parameter conventions across Codex, Claude Code, and Antigravity (`path` | `file_path` | `Path` | `TargetFile` | `file`, `start_line` | `StartLine` | `offset`, `end_line` | `EndLine` | `limit`, top-level single-file fallback, and `file://` URIs) and normalizes single-root workspace paths to identical canonical cache keys.
  - `batch_edit` now accepts `path` | `file_path` | `Path` | `TargetFile` | `file`, `needle` | `old_string` | `old_text` | `Target` | `target`, `replacement` | `new_string` | `new_text` | `Replacement`, and `allow_multiple` | `replace_all` while preserving 7-stage atomic rollback.

### Causal Multi-Agent Session Telemetry, Content-Addressed Cache & Absent-Quota Separation (`src/session_telemetry.cpp`, `src/scale_view.cpp`)
- **Content-Addressed Telemetry Cache & `QuotaObservation` Integrity**:
  - Reconciled `session_telemetry_runs` caching (`analyze_file_cached`) to key on content SHA-256 rather than path/mtime alone, preventing stale-cache collisions when files are copied or overwritten in place.
  - Separated measured zero 5h quota delta (`status: "observed"`, `observed_pct_points: 0.0`, rendered as `"0.0 pp"` in Win32 GUI View 34) from absent/unmetered quota (`status: "unavailable"`, `observed_pct_points: null`, rendered as `"Sin datos"` in CLI and GUI View 34) so missing meters are never reported as zero consumption.
- **Codex Causal Attribution & Concurrency Detection**:
  - Preserved `last_cat` across zero-delta `token_count` events so delayed `rate_limits.primary` updates attribute 5-hour quota deltas to the actual preceding tool turn rather than text/empty buckets; added fallback turn accounting for `token_count`-only rollouts and `token_accounting_crosscheck_ratio`.
  - Eliminated false 5h window resets caused by ±1–2 s `resets_at` jitter (`(rat - prev_resets_at) > 600 || (pp + 1.0 < prev_prim)`) and prevented double-counting when explicit `compacted` / `compaction` events precede a context token drop.
  - Split `wait`/`poll` turns into `wait_pure_still_running_turns` vs `wait_after_large_output_turns` (`>10 KB` or `Warning: truncated output`), and added `.codex/sessions` sibling + batch timestamp overlap detection (`ISOLATED_SESSION_OBSERVED` vs `CONFOUNDED_CONCURRENT_SESSIONS` with `overlapping_sessions_count`).
- **Claude Intra-File Tool Deduplication & Fork-Deduplicated Fleet Totals**:
  - Added `seen_tool_use_ids` in `analyze_claude_file` (`duplicate_tool_use_blocks_skipped`) so repeated streaming `tool_use` blocks sharing an `id` are counted once, preserved `edited_since_read` across `compact_boundary`, and added range-aware `post_compaction_reread` vs `post_compaction_new_range_read`.
  - Added per-message `ClaudeMsgMetric` union aggregation across forked Claude transcripts, exposing `deduplicated_claude_totals` and `fleet_summary.deduplicated_totals` (eliminating `53.44%` fork token inflation observed across multi-fork transcripts).
- **Antigravity Range-Aware Post-Compaction Taxonomy & GUI View 34**:
  - Preserved `edited_since_read` across `CHECKPOINT`, added `ranges_since_cp` + `>=50%` line-overlap classification (`post_compaction_amnesia_reread` vs `post_compaction_new_range_read` vs `post_edit_reread`), added `verified_compactions` and `true_redundant_reread_pct`, supported both flat and nested `metadata.token_usage` / `planner_response.tool_calls` schemas, and surfaced `quota_confidence`, `Cuota 5h (pp)` (`"0.0 pp"` vs `"Sin datos"`), and post-compaction range breakdowns in `session_audit(list|summary)` and Win32 GUI View 34 (`src/scale_view.cpp`).
- **Stratified Corpus Discovery (`sampling: "stratified"`) & Session Distributions**:
  - Added `strata_inventory` (`small_lt_1mb`, `medium_1_to_15mb`, `large_ge_15mb`) and round-robin `sampling: "stratified"` in `session_audit(discover)` to eliminate heavy-tail top-N bias, plus `session_distributions` (`p50`/`p90`/`p99`/`max`) in `fleet_summary`.

### Deterministic Multi-Threaded Search & Verified Release Provenance (`src/file_toolkit.cpp`, `CMakeLists.txt`, `cmake/write_build_receipt.cmake`, `resources/version.rc.in`, `resources/app.manifest`, `scripts/publish-stable.ps1`, `scripts/package-release.ps1`, `tests/gui_lifecycle.cpp`)
- **Lock-Free Deterministic `search_pattern`**: Replaced mutex-contended worker appends with per-thread `FileHitRecord` buffers sorted deterministically by `(cand_idx)` after `join()`, guaranteeing reproducible truncated match ordering across runs, and raised candidate paging to configurable `max_candidate_files` (default `100,000`, max `500,000`) with explicit `candidates_capped` reporting.
- **Cryptographic Build Provenance Receipt & Win32 PE Version Resources**:
  - Unified `CMakeLists.txt` (`VERSION 3.3.0`), `resources/version.rc.in` (`FILEVERSION 3,3,0,0` / `ProductVersion "3.3.0"`), `resources/app.manifest` (`3.3.0.0`), canonical `migratool-cli.exe` / `Migratool.exe` outputs with byte-identical `-0.3.exe` compatibility copies, and `cmake/write_build_receipt.cmake` (`build-receipt.json` binding `version`, `build_id`, `source_sha256`, `git_commit_sha`, `working_tree_clean`, and SHA-256 of all 4 executables).
  - Hardened `scripts/publish-stable.ps1` and `scripts/package-release.ps1` (`schema: migratool.release-package/3`) to reject mismatched version (`PACKAGE_BLOCKED_VERSION_MISMATCH`), mismatched build commit (`PACKAGE_BLOCKED_BUILD_COMMIT`), or tampered binary hashes (`PACKAGE_BLOCKED_BINARY_HASH`) prior to publication; updated `tests/gui_lifecycle.cpp` to accept both `Migratool.exe` and `Migratool-0.3.exe`.

### Verification (Candidate Commit `7164623a`)
- Clean Windows x64 Release build (MSVC `19.44.35228.0` C++23 `/W4` + Ninja, separate build directory, `103/103` targets, `working_tree_clean: true`, `build_id: 3.3.0-bf0c64f2d6dd78d5`).
- **24/24 CTest suites in a single Release run (`521.82 s`, `0` failed)**, covering `context_epoch`, content-addressed telemetry caching, absent vs zero quota separation, `#14 gui_acceptance`, and `#24 session_telemetry_and_acceleration`.
- **CLI / PE / MCP / GUI / Packaging Receipts**:
  - Byte-identical aliases verified: `migratool-cli.exe` == `migratool-cli-0.3.exe` (`FileVersion=3.3.0`, SHA-256 `1c290a7b81c7b0be4c6658c27b8d3eec85522776f7df362038f023e4985474b0`), `Migratool.exe` == `Migratool-0.3.exe` (`FileVersion=3.3.0`, SHA-256 `beb2af5d6c76c5e2bbcf7165595b43d1e9c36c1d87d4e61569127de2e2518866`).
  - Live MCP `--profile core --compact-wire`: `serverInfo.version == "3.3.0"`, **`12` tools in `3,972` UTF-8 bytes** (`<= 4,000 B`).
  - Live Win32 GUI View 34 ListView verification: `Cuota 5h (pp)` renders `"0.0 pp"` for measured zero and `"Sin datos"` for absent quota.
  - Release packaging (`migratool.release-package/3`) + **`3/3` negative rejection guards** verified (`exit 1` on version mismatch, commit mismatch, and tampered binary hash).

### Empirical 3-Client Blinded A/B Pilot & Observed Limits (`24/36` Sessions Executed, `12/36` Auth-Blocked)
- **Antigravity (`12/12` blinded sessions, isolated profiles, `gemini-4-neon-medium`)**: Entry gate confirmed (`0` MCP servers in Arm A, candidate `3.3.0` only in Arm B). Blind functional/build/visual parity `6/6` pairs (`12/12` runs), but spontaneous effective MCP usage in Arm B occurred in only **`1/6` sessions** (`7` calls in `large-p2-B`, which increased recorded tokens by `+45.06%` / `-45.06%` reduction due to lazy-MCP schema/discovery roundtrips). Overall raw parity-pair median token delta `+9.26%` (driven by variance on the 5 `mig=0` pairs; aggregate `session_audit compare` `+0.44%` = `MARGINAL_LT_5PCT`). Client gate verdict: **FAILED** (insufficient effective MCP usage).
- **Codex Desktop (`12/12` blinded sessions, isolated local project, `gpt-6.2-sol` `medium`)**: Entry gate confirmed (`agent_wake` executed in `807 ms` returning `BM1_schema_bytes_core = 3972`). All 12 rollouts confirmed clean A/B MCP exposure (`0/6` Arm A, `6/6` Arm B), with `11/12` blind verifications passing (`6/6` Arm B, `5/6` Arm A; `large-p2-A` emitted a full-frame `bbox` instead of `null` on a blank frame). Spontaneous effective MCP usage in Arm B was **`0/6` sessions** (`0` calls), yielding `-1.63%` median verified token delta (`-30.52%` aggregate; `medium-p2-B` incurred `5` native build `wait` polls without invoking `run_verified`) and `0.0%` median 5h quota delta (`11 -> 12 pp`, within `±1 pp` integer quantization noise). Client gate verdict: **FAILED**.
- **Claude Code (`0/12` sessions)**: `.mcp.json` project entry detected, but `claude auth status` reported `loggedIn: false` (`Not logged in · Please run /login`); client gate remains **BLOCKED** pending interactive user authentication.
- **Observed Technical Limits**:
  1. Both Antigravity (`call_mcp_tool` lazy schema reads) and Codex Desktop (`tool_search` deferred catalog with truncated server `instructions`) default to built-in shell/file tools under byte-identical neutral prompts without a project skill or instruction directive prioritizing Migratool.
  2. Codex Desktop JS code-mode invokes MCP calls inside `exec` blocks (`tools.mcp__migratool__*` / `read_thread` `mcpToolCall`) rather than top-level `function_call` events; `analyze_codex_file` in `3.3.0` records these under `codex_execution.internal_js_tools` rather than `migratool_mcp_calls` (flagged for follow-up alignment).
  3. Codex Desktop 5h quota uses `1 pp` integer granularity (`33%–100%` of `1–3 pp` jobs), coarser than a `5%` evaluation threshold; recorded tokens remain the high-resolution metric for short/medium jobs, and no quota savings are claimed.
  4. Because `0/3` clients satisfied all three rollout criteria simultaneously, user-level MCP configurations were not modified.

---

## [3.2.0] - 2026-11-30 — Agent Acceleration, Native Telemetry Engine, WIC Visual Audit, Compact MCP & Watcher Hardening

### Universal Streaming Agent Session Telemetry & Host Readiness (`include/migratool/session_telemetry.hpp`, `src/session_telemetry.cpp`, `tests/session_telemetry_tests.cpp`)
- **Native C++23 Multi-Threaded JSONL Forensic Analyzer (`session_audit`)**: Streaming parser supporting **Codex**, **Claude Code**, and **Antigravity** session transcripts both with an active project (persisted in SQLite `session_telemetry_runs` with SHA-256 key caching) and projectlessly (`migratool-cli-0.3.exe agent session-audit` / MCP `session_audit`).
- **Parallel Batch Engine & Consolidated Fleet Summary**: Multi-threaded batch `analyze` (up to 4 worker threads, largest-file-first scheduling, single SQLite commit transaction) sustaining **`135–164 MB/s`** (`3.71×` speedup over single-threaded parsing with exact numeric parity), returning consolidated `fleet_summary` rollups and cross-fork **Claude assistant message ID deduplication** (`fork_overlap_detected`).
- **Codex Deep Execution & Quota Attribution**: Attributes real 5-hour quota percentage deltas across turn categories (`wait_or_sleep_only`, `exec_poll_only`, `code_edit_patch`, `exec_read_run_cmd`), parses both string and `input_text` array `custom_tool_call_output`/`function_call_output` payloads for non-zero `"exit_code"`, `"status":"rejected"`, `Warning: truncated output`, and `Script running with cell ID` yields, and tracks Codex `Get-Content`/`view_image`/`apply_patch` read taxonomy and reread rates.
- **Automated Corpus Discovery & Sanitized Host Readiness (`action: "discover" | "host_readiness" | "compare" | "audit_instructions"`)**:
  - `discover`: Auto-discovers Codex, Claude (separating `subagents/` logs by default), and Antigravity transcripts (automatically deduplicating sibling `transcript.jsonl` when `transcript_full.jsonl` exists) with optional parallel `analyze: true`.
  - `host_readiness`: Strictly read-only, sanitized configuration audit across Codex TOML, Claude JSON/settings, Antigravity MCP config, and global instruction files (`AGENTS.md`, `CLAUDE.md`, `GEMINI.md`) — flags missing Migratool registrations, stale binary paths, non-core profiles, missing `--compact-wire`, duplicate MCP server names (`_` vs `-`), and oversized/duplicated instruction headings while never reading or emitting `env` secrets or tokens.
  - `compare`: Empirical A/B evaluator with engineering verdict tiers (`REGRESSION`, `MARGINAL_LT_5PCT`, `MODEST_5_TO_15PCT`, `CONSIDERABLE_15_TO_30PCT`, `EXCELLENT_30_TO_50PCT`, `EXTRAORDINARY_GT_50PCT_VERIFY_PARITY`).
  - `audit_instructions`: Detects duplicated Markdown headings, `>200`-line prompt bloat, and rules offloadable to deterministic Migratool tools.

### Zero-Dependency Native Windows WIC Visual Audit (`include/migratool/visual_audit.hpp`, `src/visual_audit.cpp`)
- **`visual_audit` & `read_bundle(images:[...])`**: Native Windows Imaging Component (`windowscodecs`) visual inspector with SHA-256 baseline fast-skip (`IDENTICAL_TO_BASELINE`), pixel-accurate diff counts and changed-region bounding boxes (`diff_bbox`), blank/uniform frame detection, and lossless Porcelain-styled N-up PNG contact-sheet generation (originals verified untouched by SHA-256).

### Ultra-Compact MCP Profile, Wire Compression & Concurrent Read Expansion (`include/migratool/gateway.hpp`, `src/gateway.cpp`, `src/mcp.cpp`, `src/main.cpp`)
- **`--profile core` (`12` Super-Tools, `3,844 B` / `~961 tok/turn`)**: Reduces `tools/list` schema overhead by **`-81.96%`** vs `--profile full` (`71` tools, `21,511 B`) and **`-52.87%`** vs `--profile agent-os` (`26` tools, `8,206 B`), while keeping `session_audit`, `visual_audit`, and `env_tools` available projectlessly.
- **`--compact-wire` / `MIGRATOOL_MCP_COMPACT_WIRE=1`**: Omits duplicate `structuredContent` envelopes on JSON-RPC tool responses, cutting wire payload bytes by **`-47.65%`**.
- **Progressive `bound()` Trimming & WAL Read Concurrency**: Expanded `is_read_only_mcp_tool()` to cover read-only coordinator, telemetry (`list`, `summary`, `compare`, `audit_instructions`, `host_readiness`, `discover` without `analyze`), and visual audit queries on the 4-wide WAL read pool; upgraded `bound()` to progressively trim `content` and `results_by_pattern` instead of dropping entire objects.

### Surgical Super-Tool Acceleration & Win32 IOCP Supervision (`src/agent_supertools.cpp`, `src/file_toolkit.cpp`, `src/platform.cpp`, `src/watcher.cpp`, `CMakeLists.txt`)
- **Single-Pass Multi-Pattern `search_pattern`**: Accepts `patterns[]` (up to 25 literal/regex queries evaluated in a single multi-threaded pass reading each file once), `count_only`, `files_only`, and lossless `preserve_raw_evidence` -> `raw_evidence_path` (`-90%` calls & disk reads, `-90.80%` wall-clock latency with identical hit parity).
- **Session-Aware `read_bundle` & Post-Compaction `agent_wake`**:
  - Added `session_read_cache` SQLite table (schema v2) with automatic LRU cap pruning (`session_cache_max_rows`, default 500), server-side `UNCHANGED_IN_SESSION` deduplication, compact unified `CHANGED_DIFF` deltas, `bundle_token_budget` with explicit `deferred_items`, brace/indent-aware symbol extraction supporting column-0 constructors & `Class::method`, multi-symbol single-read `items[].symbols[]`, and `SYMBOL_NOT_FOUND` guards (preventing accidental full-file dumps).
  - Upgraded `agent_wake` with live dynamic `BM1` schema metrics (`core`/`agent-os`/`full`) and a post-compaction `working_set` recovery pack reporting live disk SHA-256 state (`UNCHANGED` / `MODIFIED_SINCE_LAST_READ`) and top symbols.
- **Win32 IOCP Process Supervision & Parallel DAG `run_verified`**:
  - Upgraded `run_process()` in `src/platform.cpp` from `Sleep(15)` busy-polling to Win32 `JOBOBJECT_ASSOCIATE_COMPLETION_PORT` (`JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO`) with explicit `WaitForSingleObject` before `GetExitCodeProcess`.
  - Added multi-command parallel DAG execution (`commands[]` with `depends_on`, DFS cycle rejection `BATCH_RUN_DAG_CYCLE`, `stop_on_error`, top-level `failed_step_ids` and consolidated `errors[]`), MSVC linker (`LNK\d+`) + Ninja `FAILED:` error distillation, lossless `action: "get_raw_evidence"` log slicing, and explicit opt-in clean-tree `reuse_if_unchanged`.
- **`IndexWatcher` Race Condition Fix (`src/watcher.cpp`)**: Suppressed stale kernel `ReadDirectoryChangesExW` events already captured by an in-flight `index_sync` when live disk `bytes` and `mtime` match `files`, eliminating spurious `dirty = 1` / `migration_percent = null` UI flickers and redundant re-syncs.
- **Serialized Runtime DLL Staging (`CMakeLists.txt`)**: Consolidated runtime DLL copies into a single `mt_runtime_dlls` target to eliminate parallel Ninja file-lock collisions and linked `windowscodecs` into `migratool_core`.

### Apple HIG Win32 GUI View 34 (`include/migratool/navigation.hpp`, `src/gui.cpp`, `src/scale_view.cpp`)
- Added View 34 (**`Telemetría de agentes`**) under `Revisión` with diagnostic-first column ordering (`Agente`, `Sesión`, `Turnos`, `Llamadas`, `Compact.`, `Cuota 5h`, `Relectura`, `Sin edit.`, `Tok. in`, `Caché`, `Tok. out`, `Migratool`), compact human-readable token formatting (`K`/`M`/`B`) in table cells, calibrated column widths, and an exact-integer detail inspector.

### Verification
- Clean MSVC 14.44 C++23 + Ninja + `.NET 10` Release build (`0` errors, `0` warnings).
- **24/24 CTest suites passing (100%, `465.64 s`)**, including new suite `#24 session_telemetry_and_acceleration` (`182` checks covering positive, negative, privacy/sanitization, WIC visual diff, live MCP stdio `--profile core --compact-wire`, parallel vs serial parity, and LRU cache pruning) and `3/3` consecutive `live_sync` determinism runs.
- Empirical A/B benchmarks verified with exact output parity: `-81.96%` MCP schema bytes (`core` vs `full`), `-47.65%` MCP wire bytes (`--compact-wire`), `-90.0%` calls / `-90.80%` latency on 10-pattern search, `-95.51%` payload bytes on 2-round `read_bundle` symbol+cache, `-75.80%` image bytes on 10-image WIC contact sheet, and `3.71×` parallel speedup (`163.97 MB/s`) on 1.20 GB of real transcripts.

---

## [3.1.0] - 2026-11-22 — Multi-Agent Coordinator, Continuous Incremental Technical Audit Engine & P0/P1 Security Hardening

### Modular Continuous Incremental Technical Audit & Anti-Hallucination Engine (`REQ-AUDIT-001`..`REQ-AUDIT-004`, `code_audit`)
- **Incremental Code Audit Engine (`include/migratool/code_audit.hpp`, `src/code_audit.cpp`, `tests/code_audit_tests.cpp`)**: Persists 6 SQLite tables (`code_audit_files`, `code_audit_header_deps`, `code_audit_functions`, `code_audit_findings`, `code_audit_snapshots`, `agent_claim_verifications`) with `compile_commands.json` discovery, local `#include` transitive header invalidation, and cache reuse keyed by `(file_sha256, compile_flags_sha256, headers_deps_sha256, analyzer_version)`.
- **Strict Language Separation & AST Cyclomatic Complexity**: Separates C (`.c`, `/TC`, `-x c`, where `NULL` is valid) from C++23 (`CPP23-MODERNIZE-NULLPTR`, `CPP23-MODERNIZE-AUTOPTR`), computes token-based AST cyclomatic complexity immune to comments/string literals, disambiguates duplicate `TEST_CASE("...")` blocks via `file_path:qualified_name:start_line`, and triages security matches inside `TEST_SOURCE` files as `PENDING_VALIDATION` (`P3`) instead of confirmed production vulnerabilities.
- **Anti-Hallucination Agent Claim Verifier (`code_audit(action="verify_claim")`)**: Independently verifies agent claims across `functions_evidence`, `compilation_evidence`, `tests_evidence`, `quality_evidence`, and `functional_equivalence_evidence` (reporting `NOT_PROVEN` unless differential cases pass).

### Multi-Agent Coordination, Integration Manager, Build Provenance & Storage Governance (`REQ-WORKTREE-001`..`REQ-GUI-001`)
- **Persistent Worktree & Agent Handover Catalog (`REQ-WORKTREE-001`, `agent_worktrees_catalog`, `project_resume` / `worktree_inventory`)**: Tracks project ownership, agent identity (`Codex`, `Antigravity`, `Claude Code`), task context, branch/HEAD commit, unintegrated commits, uncommitted modifications (`git worktree list --porcelain` + `git status --porcelain=v2`), active build PIDs, disk usage, pinned `P4` handover snapshots, safe guarded `remove_worktree`, and administrative `prune_stale_admin`.
- **Strict 4-State Work Lifecycle & Integration Manager (`REQ-INTEGRATE-001`, `integration_queue`, `integrate_ready`)**: Enforces strict separation between `IMPLEMENTED`, `CONFIRMED`, `INTEGRATED`, and `DELIVERED`. Performs non-destructive merge conflict pre-evaluation via `git merge-tree --write-tree`, guarded `merge_execute` (`git merge --no-ff --no-edit` with optional `code_audit` gate check), and blocks canonical builds while mandatory worktrees remain unintegrated.
- **Build Manifests & Reverse Binary Traceability (`REQ-BUILD-001`, `build_manifests`, `build_canonical`, `trace_binary`)**: Supports both `record` and live `build_and_record` (with automatic dirty-tree content snapshot capture and RAII `active_build_pid` tracking), writing immutable manifests under `.migratool/builds/<build_id>/manifest.json` with artifact SHA-256 hashes for $O(1)$ reverse lookup.
- **Configurable Directory Policies, Quotas & 4-Tier Storage Audit (`REQ-STORAGE-001`, `storage_audit`)**: Classifies paths into 9 verifiable categories and 4 conservation tiers (`PROTECTED`, `TEMP_RETAINED`, `VERIFIED_SAFE_CLEAN`, `NEEDS_REVIEW`), enforces configurable `storage_quota_policies` (`set_quota`/`get_quota`), detects duplicate binary artifacts by SHA-256, and recycles only verified reproducible artifacts via the Windows Recycle Bin.
- **Project Discovery & Recovery (`REQ-DISCOVERY-001`, `discover_replicas`)**: Identifies dispersed instances as `MAIN_PROJECT`, `RELATED_WORKTREE`, `POSSIBLE_CLONE`, `ORPHAN_WORK`, or `OFFLINE_DRIVE`, persisting `discovery_search_roots` and computing `merge_base_commit` / `is_ancestor_of_main`.
- **Master Requirements Specification & 6-Question Traceability (`REQ-TRACE-001`, `docs/PRODUCT_REQUIREMENTS_MASTER.md`, `docs/PRODUCT_REQUIREMENTS_MASTER.json`, `project_health`)**: Indexes 22 master requirements (`Requirement -> Implementation -> Commit -> Build -> Test -> Post-Change Freshness`), maintains isolated `session_pendings` (`pendings_upsert`/`pendings_list`/`pendings_close`), and adds 4-dimensional `cost_dimensions` telemetry in `agent_wake`.
- **Apple HIG Win32 Supervision Views `30..33` & 200% Zoom Reflow (`REQ-GUI-001`, `src/gui.cpp`, `src/scale_view.cpp`, `include/migratool/navigation.hpp`, `include/migratool/ui.hpp`)**: Added native Spanish views for `Coordinación y worktrees` (`30`), `Compilaciones y almacenamiento` (`31`), `Requisitos maestros` (`32`), and `Auditoría técnica continua` (`33`), plus 200% zoom polish (`Solo vinculados`) and `BeginDeferWindowPos` / `WM_SETREDRAW` latency optimizations (`<= 200 ms`).

### Security & Confinement Hardening (`REQ-SEC-001`..`REQ-SEC-005`)
- **Canonical Physical Confinement (`REQ-SEC-001`)**: `Project::resolve_confined` with `GetFinalPathNameByHandleW`, NTFS reparse-point/junction escape blocking, `..` traversal blocking, and external UNC path rejection across `workstream`, `read_bundle`, `fs_organize`, `scale_export`, `backup_catalog`, `git_intel`, and `lsp_client`.
- **Production Failpoint Lockdown (`REQ-SEC-002`)**: Disabled fault-injection failpoints by default in production binaries (`failpoints_enabled() == false`), restricting activation strictly to test binaries.
- **Subprocess Isolation & Non-Blocking Async I/O (`REQ-SEC-003`)**: Redirected child `hStdInput -> NUL`, enforced Win32 `JobObject` (`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`), and added real asynchronous read timeouts so hung Git/LSP subprocesses never consume MCP `stdin` or hang the server.
- **Bounded MCP JSON-RPC Transport (`REQ-SEC-004`)**: Added a 16 MiB line limit on `stdin`, structural JSON type validation before typed access, UTF-8 tolerant serialization (`error_handler_t::replace`), and full exception guards across worker threads.
- **Safe Optional DLL Loading & Git-Scoped Source Packaging (`REQ-SEC-005`)**: Prioritized `executable_dir()` when loading `libzip.dll` and `libclang.dll`, and restricted source code packaging strictly to `git ls-files`.

### Data Integrity, Workstreams & NTFS Ultra-Scale Fixes (`REQ-DATA-001`..`REQ-DATA-006`)
- **Lossless `fs_organize` Resume & Undo (`REQ-DATA-001`)**: `organize_apply(resume=true)` never deletes `src` when `src` and `dst` coexist (`SAFETY_CONFLICT`), preserves immutable `plan_id`, and verifies SHA-256 before `organize_undo`.
- **Cryptographic Snapshot & Blob Integrity (`REQ-DATA-002`)**: Verifies SHA-256 when writing existing content-addressed blobs, pre-validates 100% of required blobs before starting `restore_snapshot`, detects external out-of-band edits (`EXTERNAL_MODIFICATION_WITHOUT_INTENT`), and tracks `existed=false` for clean new-file rollback in `batch_edit`.
- **Honest Workstream & Test Verification (`REQ-DATA-003`)**: Verifies `expected_post_sha256` on disk before promoting WAL operations to `COMMITTED`, blocks concurrent duplicate `idempotency_key` calls while `IN_PROGRESS`, implements transactional SQLite partitioning in `split_workstream`, and prohibits fabricating `passed_cnt = 1` in `run_verified` when no test runner output is detected.
- **NTFS Ultra-Scale Index Fidelity (`REQ-DATA-004`, `REQ-DATA-005`, `REQ-DATA-006`)**: Fixed producer-consumer backpressure and `complete=0` rebuild state in `crawl_root_streaming`; populated real file size and `mtime_ns` in `crawl_root_mft`; supported volume roots (`E:\`) in `usn_delta_replay`; restricted `fs_reconcile_incremental` purging strictly to `ERROR_FILE_NOT_FOUND` / `ERROR_PATH_NOT_FOUND`; fixed Unicode character length prefix replacement (`length(?)`) in `fs_apply_rename_or_move`; purged stale trees on root path/FRN change in `fs_ensure_root`; enabled full Win32 long-path (`>260` chars) support via `native_path()` (`\\?\`) and `<longPathAware>true</longPathAware>`; added kernel named-mutex synchronization in `SharedBudgetLedger`; and fixed SQL column projections in `knowledge_search` (`r.abs_path`) and `scale_query(relations)` (`source_path`, `target_path`, `reason`).

---

## [3.0.0] - 2026-11-05 — AI Agent Project OS (13 Super-Tools, Durable Workstreams, Epistemic Knowledge & Env Registry)

### AI Agent Project OS Core (`src/workstream.cpp`, `src/agent_supertools.cpp`, `src/knowledge.cpp`, `src/docs_hub.cpp`, `src/path_lineage.cpp`, `src/git_intel.cpp`, `src/env_registry.cpp`)
- **Single-Call Orientation (`agent_wake` & `delta_since`)**: Reconciles active workstreams after crashes, power cuts, or quota resets in `< 25 ms`, verifies live disk SHA-256 and Git HEAD (`CONFIRMED` / `STALE` / `MODIFIED_EXTERNALLY`), surfaces proactive knowledge warnings, Task DAG `ready_tasks`, and `BM1..BM7` efficiency telemetry.
- **Durable 7-Stage Workstreams (`workstream`)**: Macro session state machine + per-operation WAL (`PREPARED -> BACKED_UP -> APPLYING -> APPLIED -> INDEXED -> COMMITTED -> RECOVERY`), multi-agent file lock detection (`WORKSTREAM_FILE_CONFLICT`), `idempotency_ledger`, and P4 pinned content-addressed snapshots with `ref_count == 0` Recycle Bin GC.
- **Epistemic Knowledge Ledger & Docs Hub (`knowledge`, `docs_hub`)**: Structured findings, decisions, pitfalls, and tried methods with epistemic provenance (`verified_fact`, `test_result`, `agent_hypothesis`, `stale`), automatic FRN/SHA-256 staleness invalidation, proactive warning injection into `read_bundle`, H1–H4 Markdown TOC indexing, surgical `read_section`, and `drift_report`.
- **FRN Path Lineage, Cached Git Intel & Host Toolchain Registry (`path_history`, `git_intel`, `env_tools`)**: Immutable FRN rename/move lineage (`FILE_MOVED_HINT`), cached Git status/diff/blame intelligence, and projectless host toolchain discovery (`%LOCALAPPDATA%\Migratool\env_registry.sqlite`, `D:\DevTools` + PATH shadow diagnosis `PATH_SHADOWED` / `DUPLICATE_VERSION`).
- **Surgical Engineering Super-Tools & MCP Profiles (`repo_map`, `read_bundle`, `batch_edit`, `run_verified`)**: Personalized PageRank repository maps, 25-file batch reader with `known_sha256` deduplication, atomic multi-file editor, affected-test selector + multi-language error distiller, `--profile full` (62 tools, `-73%` schema bytes) and `--profile agent-os` (22 super-tools, `-89%` schema bytes), plus 5 new Win32 GUI views (`25..29`).

---

## [2.1.0] — Universal Deduplication & Reversible Organization Suite (`fs_organize`), MFT/USN Tier A & Projectless MCP

### Transactional Organization & Deduplication (`src/fs_organize.cpp`, `src/usn.cpp`, `src/mcp.cpp`)
- **3-Stage Content Deduplicator (`find_duplicates`)**: `size -> 64 KiB -> full SHA-256` pipeline backed by `fs_hashes` with OneDrive cloud-placeholder awareness (`skip_cloud_only: true`) and cross-directory `tree_overlap` matrix.
- **Archive vs. Directory Verification & Topology Safety Map (`verify_archive_vs_dir`, `inspect_workspace_topology`)**: Streaming `libzip` CRC32/size verifier and pre-organization topology inspector for Git repositories, dirty worktrees, NTFS junctions/symlinks, OneDrive placeholders, and build folders.
- **2-Phase Transactional Reorganization (`organize_plan`, `organize_apply`, `organize_undo`, `organize_verify`)**: Resumable `journal.jsonl` WAL (`intent`/`committed`), SHA-256 quarantine manifest, cross-volume verified moves, idempotent undo, and 3-gate conservation verification.
- **Tier A Elevated MFT/USN Replay & Projectless MCP Startup**: Added `FSCTL_ENUM_USN_DATA` / `FSCTL_READ_USN_JOURNAL` 4-phase topological delta replay, Win32 `\\?\` extended-length path handling for trailing spaces/dots, and projectless MCP server startup (`migratool-cli-0.3.exe mcp` without `--project`).

---

## 2.0.0 — Ultra-Scale 6M+ Engine, Super-Serena Workspace/LSP & Auto-Housekeeping

### Ultra-Scale Filesystem & Archive Engine (`src/fs_index.cpp`, `src/fs_crawler.cpp`, `src/watcher.cpp`)
- Normalized NTFS FRN schema (`fs_roots`, `fs_extensions`, `fs_nodes`, `fs_dirs` `WITHOUT ROWID`, external-content `fs_name_fts` + `fs_dir_fts` with `tokenize='trigram'`, bounded 100K-row `fs_change_log`, `fs_errors`).
- Streaming 8-thread `FileIdBothDirectoryInfo` crawler (50,000-row batches, deferred index/FTS5 build, `< 200 MB` peak RAM at 6M entries) + Tier A MFT/USN delta replay + Tier B hierarchical `dir_mtime_ns` + FRN offline reconciler.
- $O(1)$ directory rename/move updates (`fs_apply_rename_or_move`) and atomic overwritten-FRN eviction.
- Upgraded `IndexWatcher` to 8 MB overlapped `ReadDirectoryChangesExW(ReadDirectoryNotifyExtendedInformation)` with `FileId` + `ParentFileId`, hard anti-self-trigger filter (`.migratool`, `state_dir`, `*-wal`, `*-shm`, `*-journal`, `.avhdx`, `.vhdx`, `.tmp-*`, `.new-*`), and removal of forced 15-minute full rescans in `archive`/`workspace` modes.
- Added `mode: "workspace" | "archive" | "migration"` and external `state_dir` support (`%LOCALAPPDATA%\Migratool\workspaces\`) so indexed roots stay untouched.
- New ultra-scale tools: `explore_tree`, `find_files`, `changes_feed`.

### Super-Serena Workspace, Memories, Surgical Toolkit & Hybrid LSP
- Global workspace registry & multi-workspace federation (`src/workspace_registry.cpp`): `activate_workspace`, `list_workspaces`, `query_workspace`, `onboard_workspace`.
- Persistent project memories (`src/memories.cpp`): SQLite FTS5 + Markdown mirror + NTFS FRN staleness detection on `linked_paths` (`memory`).
- Surgical file toolkit (`src/file_toolkit.cpp`): `read_file`, `create_file`, `edit_file` (with atomic multi-file rollback, `dry_run`, and `expected_sha256`), and multi-threaded native C++23 `search_pattern`.
- Structural AST disambiguation (`include/migratool/ast_engine.hpp`, `src/gateway.cpp`): separates declaration headers and `VarDecl`/`FieldDecl`/`ParmDecl` spans from call sites (`0` false positives, `5/5` on competitor benchmark).
- Hybrid lazy LSP bridge (`src/lsp_client.cpp`): native C++23 JSON-RPC 2.0 stdio supervisor with Win32 Job Object process isolation, idle auto-reaping, standard `PATH`/env auto-discovery, and native index fallback (`get_diagnostics`, `find_declaration`, `find_implementations`, `lsp_rename_symbol`, `restart_language_server`).
- Concurrent MCP read pool (`src/mcp.cpp`): up to 4 parallel WAL read-only queries with serialized write lane.

### Automatic & On-Demand Self-Housekeeping (`src/housekeep.cpp`, `src/live.cpp`, `src/database.cpp`)
- Enabled `PRAGMA auto_vacuum=INCREMENTAL`, `page_size=16384`, and `journal_size_limit=64 MiB` on catalog databases.
- Added `housekeep` tool (`action: "status" | "run" | "vacuum"`, `dry_run`, `deep`, `compact_full`, `prune_missing_projects`).
- Added non-blocking background auto-housekeeping every 30 minutes inside `IndexWatcher` and automatic global registry trimming inside `LiveSession::finish`.
- Safely recycles stale internal temp staging files and expired edit rollback backups via the Windows Recycle Bin.

### Verification
- 17/17 CTest suites passing, including `fs_index_ultra_scale` (1M-entry stress test + live watcher O(1) rename test) and `serena_workspace_lsp` (AST, multi-workspace federation, memories, atomic rollback, mock stdio LSP, and self-housekeeping tests).

---

## 1.2.0 — Development Control, One-Shot Workflow & Compact Output
- Added `session_bootstrap`, `complete_task` one-shot atomic workflow, `project_phases`, `project_tasks`, `doc_audits`, `module_matrix`, `format: "columnar"`, and `preset: "minimal" | "agent"`.
- Added XmlLite XAML structural analyzer (`src/analyzers.cpp`) and MSVC CMake `compile_commands.json` context resolution.
- Added selective test execution (`test --case <id>` / MCP `verify(case_ids=[...])`) and multi-root proof freshness checks (`src/scale_evidence.cpp`).
- Improved bounded pagination cursor handling for large object and columnar query results.

---

## 1.0.0 — Code Engineering Engine for AI Agents
- Surgical symbol navigation (`find_symbol`, `get_symbol_body`, `get_symbols_overview`, `find_definition`, `get_diagnostics`, `range`) with exact UTF-8 byte offsets and per-symbol SHA-256 hashes.
- Semantic call/reference graph via Roslyn `CSharpCompilation` + `SemanticModel` and `libclang` USR resolution (`find_references`, `find_callers`, `find_callees`, `find_implementations`, `type_hierarchy`, `impact_analysis`).
- Transactional symbolic editing (`edit_symbol`, `batch_update`) with `dry_run`, unified diff, pre-image backup, and full disk+SQLite rollback.
- Hybrid search (`query(kind="hybrid_search")`), structural AST matching/rewriting, multi-agent claims (`claim_task`, `renew_claim`, `release_task`), bundle reconciliation (`export_bundle`, `reconcile_bundle`), and `get_task_context`.

---

## 0.3.0 — Durable Scale, Live Discovery & Exact Duplicates
- Shared project registry (`projects.sqlite`) for live discovery and session activity between CLI, MCP, and GUI.
- Durable resumable inventory engine (`scale.cpp`), exact byte-level duplicate detection including streaming ZIP inspection via `libzip`, and linked Origin/Target GUI view.
- Initial native C++23 Win32 GUI/CLI/MCP architecture with SQLite WAL, FTS5 search, immutable audit history triggers, differential test runner, and coverage import.
