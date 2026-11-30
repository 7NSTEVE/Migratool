#pragma once
#include "migratool/gateway.hpp"
#include <optional>
#include <string>

namespace mt {

void session_telemetry_schema(Database& db);

// Native C++23 streaming forensic analyzer for Codex, Claude Code, and Antigravity JSONL transcripts.
// Works both with an active project (persisting into SQLite `session_telemetry_runs` with SHA-256 cache)
// and projectlessly (for CLI/MCP diagnostics on any transcript path).
// Actions: "analyze" | "discover" | "host_readiness" | "list" | "summary" | "compare" | "audit_instructions"
Json tool_session_audit(const std::optional<Project>& p, Database* db, const Json& args, Cancel* cancel = nullptr);

} // namespace mt
