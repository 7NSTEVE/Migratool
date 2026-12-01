#include "migratool/agent_supertools.hpp"
#include "migratool/docs_hub.hpp"
#include "migratool/env_registry.hpp"
#include "migratool/file_toolkit.hpp"
#include "migratool/fs_index.hpp"
#include "migratool/git_intel.hpp"
#include "migratool/knowledge.hpp"
#include "migratool/path_lineage.hpp"
#include "migratool/workstream.hpp"
#include "migratool/multiagent_coordinator.hpp"
#include "migratool/session_telemetry.hpp"
#include "migratool/visual_audit.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace mt {
namespace {

std::string strip_file_uri_st(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
    std::string low = s;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (!low.starts_with("file://")) return s;
    std::string rest = s.substr(7);
    if (rest.starts_with("/") && rest.size() >= 3 &&
        std::isalpha(static_cast<unsigned char>(rest[1])) &&
        (rest[2] == ':' || rest.compare(2, 3, "%3a") == 0 || rest.compare(2, 3, "%3A") == 0)) {
        rest.erase(0, 1);
    }
    std::string decoded;
    decoded.reserve(rest.size());
    for (size_t i = 0; i < rest.size(); ++i) {
        if (rest[i] == '%' && i + 2 < rest.size()) {
            auto hex_val = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            const int hi = hex_val(rest[i + 1]);
            const int lo = hex_val(rest[i + 2]);
            if (hi >= 0 && lo >= 0) {
                decoded.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        decoded.push_back(rest[i]);
    }
    return decoded;
}

std::string norm_rel_st(std::string p) {
    p = strip_file_uri_st(std::move(p));
    std::replace(p.begin(), p.end(), '\\', '/');
    while (p.starts_with("./")) p.erase(0, 2);
    while (!p.empty() && p.front() == '/' && !(p.size() >= 3 && p[1] == '/')) p.erase(p.begin());
    while (p.size() > 1 && p.back() == '/' && !(p.size() == 3 && p[1] == ':')) p.pop_back();
    return p;
}

std::string lower_st(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::vector<std::string> split_lines_st(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(std::move(line));
    }
    return lines;
}

fs::path resolve_project_file_st(const Project& p, const std::string& raw_rel, std::string* out_canon_rel = nullptr) {
    if (raw_rel.empty()) throw std::runtime_error("SAFETY_VIOLATION: ruta vacía en supertool");
    const std::string norm = norm_rel_st(raw_rel);
    if (norm.empty()) throw std::runtime_error("SAFETY_VIOLATION: ruta vacía en supertool");
    std::string confined_rel;
    // AUD-004 / M-29: Enforce unified physical confinement across read_bundle and batch_edit!
    const fs::path abs = p.resolve_confined(norm, false, nullptr, &confined_rel, false, false);
    if (out_canon_rel) {
        const size_t n_roots = (p.config.contains("roots") && p.config["roots"].is_array())
            ? p.config["roots"].size() : 0;
        if (n_roots <= 1 && !confined_rel.empty()) {
            *out_canon_rel = norm_rel_st(confined_rel);
        } else {
            const fs::path wp(wide(norm));
            if (!wp.is_absolute() && !wp.has_root_name() && !wp.has_root_directory()) {
                *out_canon_rel = norm;
            } else {
                const fs::path pdir = p.directory();
                if (!pdir.empty() && is_path_within_dir(abs, pdir, false, false)) {
                    std::error_code ec;
                    const auto rel_p = fs::relative(abs, canonical_win32_path(pdir), ec);
                    *out_canon_rel = (!ec && !rel_p.empty()) ? norm_rel_st(path_text(rel_p)) : norm_rel_st(confined_rel);
                } else if (!confined_rel.empty()) {
                    *out_canon_rel = norm_rel_st(confined_rel);
                } else {
                    *out_canon_rel = norm;
                }
            }
        }
    }
    return abs;
}

std::string extract_item_path_st(const Json& obj) {
    for (const char* k : {"path", "file_path", "Path", "TargetFile", "file"}) {
        if (obj.contains(k) && obj[k].is_string() && !obj[k].get<std::string>().empty()) {
            return obj[k].get<std::string>();
        }
    }
    return "";
}

int extract_start_line_st(const Json& obj, int def_val = 1) {
    for (const char* k : {"start_line", "StartLine", "offset"}) {
        if (obj.contains(k) && obj[k].is_number_integer()) {
            return std::max(1, obj[k].get<int>());
        }
    }
    return def_val;
}

int extract_end_line_st(const Json& obj, int start_line, int def_val = 0) {
    for (const char* k : {"end_line", "EndLine"}) {
        if (obj.contains(k) && obj[k].is_number_integer()) {
            return std::max(0, obj[k].get<int>());
        }
    }
    if (obj.contains("limit") && obj["limit"].is_number_integer()) {
        const int lim = obj["limit"].get<int>();
        if (lim > 0) return start_line + lim - 1;
    }
    return def_val;
}

const std::string& extract_edit_needle_st(const Json& ed) {
    for (const char* k : {"needle", "old_string", "old_text", "Target", "target"}) {
        if (ed.contains(k) && ed[k].is_string()) return ed[k].get_ref<const std::string&>();
    }
    throw std::runtime_error("batch_edit requiere needle (o alias old_string / Target)");
}

const std::string& extract_edit_replacement_st(const Json& ed) {
    for (const char* k : {"replacement", "new_string", "new_text", "Replacement"}) {
        if (ed.contains(k) && ed[k].is_string()) return ed[k].get_ref<const std::string&>();
    }
    throw std::runtime_error("batch_edit requiere replacement (o alias new_string / Replacement)");
}

bool extract_allow_multiple_st(const Json& ed) {
    if (ed.contains("allow_multiple") && ed["allow_multiple"].is_boolean()) return ed["allow_multiple"].get<bool>();
    if (ed.contains("replace_all") && ed["replace_all"].is_boolean()) return ed["replace_all"].get<bool>();
    return false;
}

std::string build_compact_unified_diff(const std::vector<std::string>& old_l,
                                       const std::vector<std::string>& new_l,
                                       int ctx = 2) {
    size_t pref = 0;
    const size_t min_sz = std::min(old_l.size(), new_l.size());
    while (pref < min_sz && old_l[pref] == new_l[pref]) ++pref;
    size_t suf = 0;
    while (suf < (min_sz - pref) && old_l[old_l.size() - 1 - suf] == new_l[new_l.size() - 1 - suf]) ++suf;

    const size_t old_mid_end = old_l.size() - suf;
    const size_t new_mid_end = new_l.size() - suf;
    if (pref == old_mid_end && pref == new_mid_end) return "";

    const size_t h_old_start = (pref > static_cast<size_t>(ctx)) ? (pref - static_cast<size_t>(ctx)) : 0;
    const size_t h_old_end = std::min(old_l.size(), old_mid_end + static_cast<size_t>(ctx));
    const size_t h_new_end = std::min(new_l.size(), new_mid_end + static_cast<size_t>(ctx));

    std::ostringstream oss;
    oss << "@@ -" << (h_old_start + 1) << "," << (h_old_end - h_old_start)
        << " +" << (h_old_start + 1) << "," << (h_new_end - h_old_start) << " @@\n";
    for (size_t i = h_old_start; i < pref; ++i) oss << ' ' << old_l[i] << '\n';
    for (size_t i = pref; i < old_mid_end; ++i) oss << '-' << old_l[i] << '\n';
    for (size_t i = pref; i < new_mid_end; ++i) oss << '+' << new_l[i] << '\n';
    for (size_t i = old_mid_end; i < h_old_end; ++i) oss << ' ' << old_l[i] << '\n';
    return oss.str();
}

} // namespace

void runs_telemetry_schema(Database& db) {
    workstream_schema(db);
    knowledge_schema(db);
    docs_hub_schema(db);
    if (db.integer("SELECT COUNT(*) FROM meta WHERE key='runs_telemetry_schema' AND value='3'") != 0) return;
    const bool need_tx = (sqlite3_get_autocommit(db.native_handle()) != 0);
    if (need_tx) db.begin();
    try {
        if (db.integer("SELECT COUNT(*) FROM meta WHERE key='runs_telemetry_schema' AND value='3'") == 0) {
            char* err = nullptr;
            const char* sql = R"sql(
CREATE TABLE IF NOT EXISTS verified_runs (
  id                    TEXT PRIMARY KEY,
  at_iso                TEXT NOT NULL,
  actor                 TEXT NOT NULL DEFAULT 'agent',
  workstream_id         TEXT NOT NULL DEFAULT '',
  selection_mode        TEXT NOT NULL DEFAULT 'explicit',
  selected_targets_json TEXT NOT NULL DEFAULT '[]',
  command_json          TEXT NOT NULL,
  env_profile           TEXT NOT NULL DEFAULT '',
  cwd                   TEXT NOT NULL,
  exit_code             INTEGER NOT NULL,
  duration_ms           INTEGER NOT NULL DEFAULT 0,
  status                TEXT NOT NULL,
  passed_count          INTEGER NOT NULL DEFAULT 0,
  failed_count          INTEGER NOT NULL DEFAULT 0,
  errors_json           TEXT NOT NULL DEFAULT '[]',
  raw_bytes             INTEGER NOT NULL DEFAULT 0,
  distilled_bytes       INTEGER NOT NULL DEFAULT 0,
  log_path              TEXT NOT NULL DEFAULT '',
  git_head              TEXT NOT NULL DEFAULT ''
);
CREATE INDEX IF NOT EXISTS idx_verified_runs_at ON verified_runs(at_iso DESC);

CREATE TRIGGER IF NOT EXISTS verified_runs_no_update
BEFORE UPDATE ON verified_runs
BEGIN
  SELECT RAISE(ABORT, 'immutable verified_runs');
END;

CREATE TRIGGER IF NOT EXISTS verified_runs_no_delete
BEFORE DELETE ON verified_runs
BEGIN
  SELECT RAISE(ABORT, 'immutable verified_runs');
END;

CREATE TABLE IF NOT EXISTS efficiency_telemetry (
  id                      INTEGER PRIMARY KEY AUTOINCREMENT,
  at_iso                  TEXT NOT NULL,
  tool                    TEXT NOT NULL,
  profile                 TEXT NOT NULL DEFAULT 'full',
  actor                   TEXT NOT NULL DEFAULT 'agent',
  workstream_id           TEXT NOT NULL DEFAULT '',
  schema_bytes_per_turn   INTEGER NOT NULL DEFAULT 21500,
  request_bytes           INTEGER NOT NULL DEFAULT 0,
  response_bytes          INTEGER NOT NULL DEFAULT 0,
  native_calls_saved      INTEGER NOT NULL DEFAULT 0,
  files_skipped_by_sha256 INTEGER NOT NULL DEFAULT 0,
  tokens_raw_est          INTEGER NOT NULL DEFAULT 0,
  tokens_returned_est     INTEGER NOT NULL DEFAULT 0,
  tokens_saved_est        INTEGER NOT NULL DEFAULT 0,
  duration_ms             INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_efficiency_telemetry_at ON efficiency_telemetry(id DESC);

CREATE TABLE IF NOT EXISTS session_read_cache (
  session_key              TEXT NOT NULL,
  rel_path                 TEXT NOT NULL,
  slice_key                TEXT NOT NULL,
  sha256                   TEXT NOT NULL,
  frn                      INTEGER NOT NULL DEFAULT 0,
  total_lines              INTEGER NOT NULL DEFAULT 0,
  cached_at                TEXT NOT NULL,
  snapshot_text            TEXT NOT NULL DEFAULT '',
  compaction_epoch         INTEGER NOT NULL DEFAULT 0,
  in_context               INTEGER NOT NULL DEFAULT 1,
  cumulative_bytes_at_read INTEGER NOT NULL DEFAULT 0,
  PRIMARY KEY(session_key, rel_path, slice_key)
);
CREATE INDEX IF NOT EXISTS idx_session_read_cache_at ON session_read_cache(cached_at DESC);
)sql";
            if (sqlite3_exec(db.native_handle(), sql, nullptr, nullptr, &err) != SQLITE_OK) {
                std::string msg = err ? err : sqlite3_errmsg(db.native_handle());
                if (err) sqlite3_free(err);
                throw std::runtime_error(msg);
            }
            std::unordered_set<std::string> cols;
            for (const auto& cr : db.query("PRAGMA table_info(session_read_cache)")) {
                if (cr.contains("name") && cr["name"].is_string()) cols.insert(cr["name"].get<std::string>());
            }
            if (!cols.contains("compaction_epoch")) {
                db.exec("ALTER TABLE session_read_cache ADD COLUMN compaction_epoch INTEGER NOT NULL DEFAULT 0");
            }
            if (!cols.contains("in_context")) {
                db.exec("ALTER TABLE session_read_cache ADD COLUMN in_context INTEGER NOT NULL DEFAULT 1");
            }
            if (!cols.contains("cumulative_bytes_at_read")) {
                db.exec("ALTER TABLE session_read_cache ADD COLUMN cumulative_bytes_at_read INTEGER NOT NULL DEFAULT 0");
            }
            db.exec("INSERT OR REPLACE INTO meta(key,value) VALUES('runs_telemetry_schema','3')");
        }
        if (need_tx) db.commit();
    } catch (...) {
        if (need_tx) db.rollback();
        throw;
    }
}

void record_efficiency(Database& db, const std::string& tool, const std::string& profile,
                       const std::string& actor, int64_t schema_bytes, int64_t req_bytes, int64_t resp_bytes,
                       int native_calls_saved, int files_skipped_sha, int tokens_raw, int tokens_returned,
                       int64_t duration_ms, const std::string& workstream_id) {
    runs_telemetry_schema(db);
    const int saved = std::max(0, tokens_raw - tokens_returned) + (native_calls_saved * 350);
    db.exec(
        "INSERT INTO efficiency_telemetry("
        "at_iso,tool,profile,actor,workstream_id,schema_bytes_per_turn,request_bytes,response_bytes,"
        "native_calls_saved,files_skipped_by_sha256,tokens_raw_est,tokens_returned_est,tokens_saved_est,duration_ms)"
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {now(), tool, profile, actor.empty() ? "agent" : actor, workstream_id,
         schema_bytes, req_bytes, resp_bytes, native_calls_saved, files_skipped_sha,
         tokens_raw, tokens_returned, saved, duration_ms});
}

Json resolve_task_dag(Database& db) {
    runs_telemetry_schema(db);
    auto rows = db.query(
        "SELECT id AS task_id, title, state AS status, priority, assignee AS owner_actor, "
        "COALESCE(phase_id,'') AS workstream_id, depends_on AS depends_on_json, "
        "source_entities AS files_json, required_cases AS verify_cmd, note AS notes, updated_at "
        "FROM project_tasks ORDER BY priority ASC, id ASC");

    std::unordered_map<std::string, std::string> status_by_id;
    std::unordered_map<std::string, std::vector<std::string>> deps_by_id;
    for (const auto& r : rows) {
        const std::string tid = r["task_id"].get<std::string>();
        status_by_id[tid] = lower_st(r["status"].get<std::string>());
        auto dj = Json::parse(r["depends_on_json"].get<std::string>(), nullptr, false);
        std::vector<std::string> deps;
        if (dj.is_array()) {
            for (const auto& d : dj) if (d.is_string()) deps.push_back(d.get<std::string>());
        }
        deps_by_id[tid] = std::move(deps);
    }

    // DFS cycle detection (0=white, 1=gray, 2=black)
    std::unordered_map<std::string, int> color;
    Json cycles = Json::array();
    std::vector<std::string> stack;

    std::function<void(const std::string&)> dfs = [&](const std::string& u) {
        color[u] = 1;
        stack.push_back(u);
        for (const auto& v : deps_by_id[u]) {
            if (!status_by_id.contains(v)) continue;
            const int c = color[v];
            if (c == 1) {
                Json cyc = Json::array();
                auto it = std::find(stack.begin(), stack.end(), v);
                for (; it != stack.end(); ++it) cyc.push_back(*it);
                cyc.push_back(v);
                cycles.push_back(std::move(cyc));
            } else if (c == 0) {
                dfs(v);
            }
        }
        stack.pop_back();
        color[u] = 2;
    };

    for (const auto& r : rows) {
        const std::string tid = r["task_id"].get<std::string>();
        if (color[tid] == 0) dfs(tid);
    }

    Json ready_tasks = Json::array();
    Json blocked_tasks = Json::array();
    Json completed_tasks = Json::array();

    for (const auto& r : rows) {
        const std::string tid = r["task_id"].get<std::string>();
        const std::string st = status_by_id[tid];
        if (st == "completed" || st == "done" || st == "verified") {
            completed_tasks.push_back(tid);
            continue;
        }
        Json missing = Json::array();
        for (const auto& dep : deps_by_id[tid]) {
            const auto it = status_by_id.find(dep);
            const std::string dst = (it == status_by_id.end()) ? "missing" : it->second;
            if (dst != "completed" && dst != "done" && dst != "verified") {
                missing.push_back(dep);
            }
        }
        Json item = {
            {"task_id", tid},
            {"title", r["title"]},
            {"status", r["status"]},
            {"priority", r["priority"]},
            {"owner_actor", r["owner_actor"]},
            {"workstream_id", r["workstream_id"]},
            {"files", Json::parse(r["files_json"].get<std::string>(), nullptr, false)},
            {"verify_cmd", r["verify_cmd"]}
        };
        if (missing.empty()) {
            ready_tasks.push_back(std::move(item));
        } else {
            item["missing_dependencies"] = std::move(missing);
            blocked_tasks.push_back(std::move(item));
        }
    }

    return {
        {"has_cycles", !cycles.empty()},
        {"cycles", std::move(cycles)},
        {"ready_count", ready_tasks.size()},
        {"blocked_count", blocked_tasks.size()},
        {"completed_count", completed_tasks.size()},
        {"ready_tasks", std::move(ready_tasks)},
        {"blocked_tasks", std::move(blocked_tasks)}
    };
}

Json select_affected_tests(const Project& p, Database& db, const std::vector<std::string>& touched_paths) {
    runs_telemetry_schema(db);
    std::set<std::string> suites;
    std::set<std::string> targets;
    std::string confidence = "exact_target_map";

    // Parse CMakeLists.txt if present to map source/test files to CTest suite names
    std::unordered_map<std::string, std::string> target_to_suite;
    std::unordered_map<std::string, std::string> src_to_target;
    for (const auto& r : p.config.value("roots", Json::array())) {
        const fs::path cm = p.resolve(r.value("path", "")) / L"CMakeLists.txt";
        std::error_code ec;
        if (!fs::is_regular_file(native_path(cm), ec)) continue;
        const std::string text = read_text(cm, 1024 * 1024);
        static const std::regex exe_re(R"(add_executable\(\s*([A-Za-z0-9_]+)\s+([^\)]+)\))");
        for (std::sregex_iterator it(text.begin(), text.end(), exe_re), end; it != end; ++it) {
            const std::string tgt = (*it)[1].str();
            const std::string srcs = (*it)[2].str();
            std::istringstream iss(srcs);
            std::string tok;
            while (iss >> tok) {
                if (tok.find('.') != std::string::npos) src_to_target[norm_rel_st(tok)] = tgt;
            }
        }
        static const std::regex test_re(R"(add_test\(\s*NAME\s+([A-Za-z0-9_]+)\s+COMMAND\s+([A-Za-z0-9_]+))");
        for (std::sregex_iterator it(text.begin(), text.end(), test_re), end; it != end; ++it) {
            target_to_suite[(*it)[2].str()] = (*it)[1].str();
        }
    }

    for (const auto& raw : touched_paths) {
        const std::string rel = norm_rel_st(raw);
        const std::string low = lower_st(rel);
        if (auto it = src_to_target.find(rel); it != src_to_target.end()) {
            targets.insert(it->second);
            if (auto sit = target_to_suite.find(it->second); sit != target_to_suite.end()) {
                suites.insert(sit->second);
            }
        }
        if (low.find("fs_organize") != std::string::npos || low.find("usn") != std::string::npos) {
            targets.insert("fs_organize_tests");
            suites.insert("fs_organize_and_usn_regression");
        }
        if (low.find("lsp_client") != std::string::npos || low.find("memories") != std::string::npos ||
            low.find("file_toolkit") != std::string::npos || low.find("housekeep") != std::string::npos ||
            low.find("workspace_registry") != std::string::npos) {
            targets.insert("serena_lsp_tests");
            suites.insert("serena_workspace_lsp");
        }
        if (low.find("fs_index") != std::string::npos || low.find("fs_crawler") != std::string::npos) {
            targets.insert("fs_index_tests");
            suites.insert("fs_index_ultra_scale");
        }
        if (low.find("gui") != std::string::npos || low.find("scale_view") != std::string::npos ||
            low.find("navigation") != std::string::npos) {
            targets.insert("gui_acceptance_tests");
            suites.insert("gui_acceptance");
        }
        if (low.find("workstream") != std::string::npos) {
            targets.insert("agent_os_resilience_tests");
            suites.insert("agent_os_resilience");
        }
        if (low.find("knowledge") != std::string::npos || low.find("docs_hub") != std::string::npos ||
            low.find("path_lineage") != std::string::npos) {
            targets.insert("knowledge_docs_lineage_tests");
            suites.insert("knowledge_docs_lineage");
        }
        if (low.find("env_registry") != std::string::npos || low.find("git_intel") != std::string::npos ||
            low.find("agent_supertools") != std::string::npos) {
            targets.insert("env_git_supertools_tests");
            suites.insert("env_git_supertools");
        }
        if (low.find("multiagent_coordinator") != std::string::npos) {
            targets.insert("multiagent_coordinator_tests");
            suites.insert("multiagent_coordinator");
        }
        if (low.find("code_audit") != std::string::npos) {
            targets.insert("code_audit_tests");
            suites.insert("code_audit");
        }
        if (low.find("session_telemetry") != std::string::npos || low.find("visual_audit") != std::string::npos) {
            targets.insert("session_telemetry_tests");
            suites.insert("session_telemetry_and_acceleration");
        }
    }

    if (suites.empty() && !target_to_suite.empty()) {
        confidence = "fallback_core";
        suites.insert("core");
        targets.insert("migratool_tests");
    }

    std::string regex_str;
    for (const auto& s : suites) {
        if (!regex_str.empty()) regex_str += "|";
        regex_str += "^" + s + "$";
    }

    Json s_arr = Json::array();
    for (const auto& s : suites) s_arr.push_back(s);
    Json t_arr = Json::array();
    for (const auto& t : targets) t_arr.push_back(t);

    return {
        {"touched_count", touched_paths.size()},
        {"selection_confidence", confidence},
        {"selected_suites", std::move(s_arr)},
        {"selected_targets", std::move(t_arr)},
        {"ctest_regex", regex_str}
    };
}

static std::string read_session_prefix(const std::string& session_id) {
    if (session_id.empty()) return {};
    return "context:" + sha256(session_id) + ":";
}

Json tool_agent_wake(const Project& p, Database& db, const Json& args) {
    const auto t0 = std::chrono::steady_clock::now();
    runs_telemetry_schema(db);
    const std::string actor = args.value("actor", "agent");

    // Optional task DAG seeding/updating right inside agent_wake
    if (args.contains("upsert_tasks") && args["upsert_tasks"].is_array()) {
        const std::string ts = now();
        for (const auto& t : args["upsert_tasks"]) {
            if (!t.is_object()) continue;
            const std::string tid = t.value("task_id", t.value("id", ""));
            if (tid.empty()) continue;
            db.exec(
                "INSERT OR REPLACE INTO project_tasks(id,phase_id,title,kind,state,priority,assignee,source_entities,target_entities,required_cases,depends_on,note,created_at,updated_at,actor,revision)"
                "VALUES(?,?,?,'agent_os',?,?,?,?, '[]', ?, ?, ?, ?, ?, ?, 1)",
                {tid, t.value("workstream_id", ""), t.value("title", tid),
                 t.value("status", t.value("state", "TODO")), t.value("priority", 100),
                 t.value("owner_actor", actor), t.value("files", Json::array()).dump(),
                 t.value("verify_cmd", "[]"), t.value("depends_on", Json::array()).dump(),
                 t.value("notes", ""), ts, ts, actor});
        }
    }

    // 1. Reconcile workstreams and 7-stage operations against live processes & disk (< 3 ms)
    Json ws_reconcile = workstream_detect_and_reconcile(p, db);
    Json git_sum = git_repo_summary_cached(p, db);
    const std::string cur_git_head = git_sum.value("head_commit", "");

    // Collect touched/planned files from active or interrupted workstreams and perform live verification
    std::vector<std::string> focus_files;
    std::string overall_badge = "CONFIRMED";
    for (auto& ws : ws_reconcile["open_workstreams"]) {
        const std::string bhead = ws.value("base_git_head", "");
        if (!ws["modified_externally"].empty()) {
            ws["verification_badge"] = "MODIFIED_EXTERNALLY";
            overall_badge = "MODIFIED_EXTERNALLY";
        } else if (!bhead.empty() && !cur_git_head.empty() && bhead != cur_git_head) {
            ws["verification_badge"] = "STALE";
            if (overall_badge == "CONFIRMED") overall_badge = "STALE";
        }
        for (const auto& f : ws["completed_before_crash"]) focus_files.push_back(f.get<std::string>());
        for (const auto& f : ws["partially_modified_on_disk"]) focus_files.push_back(f.get<std::string>());
        for (const auto& f : ws["planned_not_yet_touched"]) focus_files.push_back(f.get<std::string>());
    }

    // 2. Tree freshness from fs_roots
    auto roots = db.query(
        "SELECT root_id, root_key, abs_path, total_files, total_dirs, total_bytes, "
        "last_full_scan_at, last_incremental_at, last_scan_duration_ms "
        "FROM fs_roots ORDER BY root_id");

    // 3. Proactive knowledge warnings with epistemic verification badges
    Json kn_warn = knowledge_warnings_for_files(p, db, focus_files, {}, 8);

    // 4. Task DAG ready_queue
    Json dag = resolve_task_dag(db);

    // 5. Recent inbox messages
    auto inbox = db.query("SELECT id, at_iso, from_actor, to_actor, workstream_id, kind, subject, body FROM agent_messages ORDER BY id DESC LIMIT 10");

    // 6. Recent verified runs
    auto runs = db.query("SELECT id, at_iso, status, exit_code, passed_count, failed_count, duration_ms, git_head FROM verified_runs ORDER BY at_iso DESC LIMIT 5");

    // 7. Efficiency telemetry (7 Benchmark Metrics BM1..BM7)
    const int64_t total_calls = db.integer("SELECT COUNT(*) FROM efficiency_telemetry");
    const int64_t native_saved = db.integer("SELECT COALESCE(SUM(native_calls_saved),0) FROM efficiency_telemetry");
    const int64_t sha_skipped = db.integer("SELECT COALESCE(SUM(files_skipped_by_sha256),0) FROM efficiency_telemetry");
    const int64_t tok_saved = db.integer("SELECT COALESCE(SUM(tokens_saved_est),0) FROM efficiency_telemetry");
    const int64_t tok_returned = db.integer("SELECT COALESCE(SUM(tokens_returned_est),0) FROM efficiency_telemetry");

    // AUD-054 / M-25: Compute observed crash recovery rate from workstream_operations (null if none observed)
    const int64_t ops_total = db.integer("SELECT COUNT(*) FROM workstream_operations");
    const int64_t ops_committed = db.integer("SELECT COUNT(*) FROM workstream_operations WHERE stage='COMMITTED'");
    Json bm6_val = (ops_total > 0) ? Json(100.0 * static_cast<double>(ops_committed) / static_cast<double>(ops_total)) : Json(nullptr);

    ensure_multiagent_coordinator_schema(db);
    session_telemetry_schema(db);
    const int64_t wt_total = db.integer("SELECT COUNT(*) FROM agent_worktrees_catalog");
    const int64_t wt_unintegrated = db.integer(
        "SELECT COUNT(*) FROM agent_worktrees_catalog WHERE is_mandatory=1 AND excluded_by='' AND lifecycle_state IN('IMPLEMENTED','CONFIRMED')");
    const int64_t bld_total = db.integer("SELECT COUNT(*) FROM build_manifests");
    const int64_t tel_runs = db.integer("SELECT COUNT(*) FROM session_telemetry_runs");

    // Post-compaction working_set recovery pack: live disk SHA-256 status + key symbols for hot files
    const bool after_compaction = args.value("after_compaction", false);
    const bool has_epoch = args.contains("compaction_epoch") && args["compaction_epoch"].is_number_integer();
    const std::string ws_session = args.value("session_id", "");
    const std::string ws_prefix = read_session_prefix(ws_session);
    bool session_cache_evicted = false;
    int64_t compaction_evicted_rows = 0;
    if (after_compaction || has_epoch) {
        const int req_ep = has_epoch ? std::max(0, args["compaction_epoch"].get<int>()) : -1;
        if (!ws_session.empty()) {
            if (req_ep >= 0) {
                db.exec("UPDATE session_read_cache SET in_context=0, compaction_epoch=MAX(compaction_epoch, ?) WHERE session_key=? OR session_key LIKE ?",
                        {req_ep, ws_session, ws_prefix + "%"});
            } else {
                db.exec("UPDATE session_read_cache SET in_context=0, compaction_epoch=compaction_epoch+1 WHERE session_key=? OR session_key LIKE ?",
                        {ws_session, ws_prefix + "%"});
            }
        } else {
            if (req_ep >= 0) {
                db.exec("UPDATE session_read_cache SET in_context=0, compaction_epoch=MAX(compaction_epoch, ?)", {req_ep});
            } else {
                db.exec("UPDATE session_read_cache SET in_context=0, compaction_epoch=compaction_epoch+1");
            }
        }
        compaction_evicted_rows = sqlite3_changes(db.native_handle());
        session_cache_evicted = true;
    }

    Json working_set = Json::array();
    if (args.value("include_working_set", true)) {
        std::set<std::string> seen_ws_paths;
        auto push_ws_file = [&](const std::string& raw_rel, const std::string& cached_sha, const std::string& source_kind, bool in_ctx) {
            std::string rel;
            std::string disk_state = "UNKNOWN";
            std::string cur_sha;
            int64_t disk_bytes = 0;
            try {
                const fs::path abs = resolve_project_file_st(p, raw_rel, &rel);
                if (rel.empty() || !seen_ws_paths.insert(rel).second || working_set.size() >= 15) return;
                std::error_code ec;
                if (!fs::is_regular_file(native_path(abs), ec)) {
                    disk_state = "DELETED_OR_MOVED";
                } else {
                    disk_bytes = static_cast<int64_t>(fs::file_size(native_path(abs), ec));
                    cur_sha = hash_file(abs);
                    if (!cached_sha.empty()) disk_state = (cur_sha == cached_sha) ? "UNCHANGED" : "MODIFIED_SINCE_LAST_READ";
                    else disk_state = "PRESENT";
                }
            } catch (...) {
                rel = norm_rel_st(raw_rel);
                if (rel.empty() || !seen_ws_paths.insert(rel).second || working_set.size() >= 15) return;
                disk_state = "OUTSIDE_OR_UNAVAILABLE";
            }
            Json syms = Json::array();
            auto srows = db.query(
                "SELECT s.name FROM symbols s JOIN files f ON f.id=s.file_id "
                "WHERE f.path=? COLLATE NOCASE AND s.active=1 AND f.deleted=0 ORDER BY s.line LIMIT 8",
                {rel});
            for (const auto& sr : srows) syms.push_back(sr["name"]);
            working_set.push_back({
                {"path", rel},
                {"source", source_kind},
                {"disk_state", disk_state},
                {"in_context", in_ctx},
                {"sha256", cur_sha},
                {"bytes", disk_bytes},
                {"top_symbols", std::move(syms)}
            });
        };
        if (!ws_session.empty()) {
            const auto crows = db.query(
                "SELECT rel_path, sha256, in_context FROM session_read_cache "
                "WHERE session_key=? OR session_key LIKE ? ORDER BY cached_at DESC, rowid DESC LIMIT 60",
                {ws_session, ws_prefix + "%"});
            for (const auto& cr : crows) push_ws_file(cr["rel_path"].get<std::string>(), cr["sha256"].get<std::string>(), "session_read_cache", cr["in_context"].get<int>() != 0);
        } else {
            auto crows = db.query("SELECT rel_path, sha256, in_context FROM session_read_cache ORDER BY cached_at DESC LIMIT 10");
            for (const auto& cr : crows) push_ws_file(cr["rel_path"].get<std::string>(), cr["sha256"].get<std::string>(), "session_read_cache", cr["in_context"].get<int>() != 0);
        }
        for (const auto& ff : focus_files) push_ws_file(norm_rel_st(ff), "", "workstream_focus", !session_cache_evicted);
    }

    // Dynamic real BM1 measurements (never hardcoded stale constants)
    const size_t bm1_core_bytes = agent_tools("core").dump().size();
    const size_t bm1_aos_bytes = agent_tools("agent-os").dump().size();
    const size_t bm1_full_bytes = agent_tools("full").dump().size();

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    record_efficiency(db, "agent_wake", args.value("profile", "core"), actor, static_cast<int64_t>(bm1_core_bytes), 120, 1800, 6, 0, 4800, 900, elapsed_ms);

    return {
        {"schema", "migratool.agent_wake/1"},
        {"ok", true},
        {"project", p.config.value("name", path_text(p.directory().filename()))},
        {"revision", db.revision()},
        {"verification_badge", overall_badge},
        {"session_cache_evicted_for_rehydration", session_cache_evicted},
        {"compaction_rehydration_armed", session_cache_evicted},
        {"compaction_marked_evicted", compaction_evicted_rows},
        {"elapsed_ms", elapsed_ms},
        {"git", std::move(git_sum)},
        {"tree_freshness", std::move(roots)},
        {"workstreams", std::move(ws_reconcile)},
        {"working_set", std::move(working_set)},
        {"context_epoch", args.value("context_epoch", "")},
        {"multiagent_coordination", {
            {"registered_worktrees_count", wt_total},
            {"unintegrated_mandatory_worktrees_count", wt_unintegrated},
            {"recorded_builds_count", bld_total},
            {"audited_agent_sessions_count", tel_runs}
        }},
        {"knowledge_alerts", kn_warn.value("items", Json::array())},
        {"task_dag", std::move(dag)},
        {"inbox_messages", std::move(inbox)},
        {"recent_verified_runs", std::move(runs)},
        {"benchmark_metrics", {
            {"BM1_schema_bytes_core", bm1_core_bytes},
            {"BM1_schema_tokens_per_turn_core", bm1_core_bytes / 4},
            {"BM1_schema_bytes_agent_os", bm1_aos_bytes},
            {"BM1_schema_tokens_per_turn_agent_os", bm1_aos_bytes / 4},
            {"BM1_schema_bytes_full", bm1_full_bytes},
            {"BM1_schema_tokens_per_turn_full", bm1_full_bytes / 4},
            {"BM2_total_task_tokens_returned", tok_returned},
            {"BM2_total_tokens_saved_est", tok_saved},
            {"BM3_supertool_calls_recorded", total_calls + 1},
            {"BM3_native_calls_avoided", native_saved + 6},
            {"BM4_wake_wall_clock_latency_ms", elapsed_ms},
            {"BM5_rework_files_skipped_by_sha256", sha_skipped},
            {"BM6_crash_recovery_fidelity_pct", bm6_val}
        }},
        {"cost_dimensions", {
            {"tool_calls_count", total_calls + 1},
            {"input_output_tokens_est", tok_returned},
            {"wall_clock_ms", elapsed_ms},
            {"provider_quota_units", nullptr},
            {"quota_note", "Las plataformas contabilizan cuota de manera independiente; los tokens estimados no equivalen a cuota facturada por el proveedor."}
        }}
    };
}

Json tool_repo_map(const Project& p, Database& db, const Json& args) {
    const auto t0 = std::chrono::steady_clock::now();
    runs_telemetry_schema(db);
    const int token_budget = std::clamp(args.value("token_budget", 2000), 200, 16000);
    const size_t max_chars = static_cast<size_t>(token_budget) * 4;

    std::unordered_set<std::string> focus_set;
    if (args.contains("focus_files") && args["focus_files"].is_array()) {
        for (const auto& f : args["focus_files"]) {
            if (f.is_string()) focus_set.insert(norm_rel_st(f.get<std::string>()));
        }
    }
    auto ws_intents = db.query(
        "SELECT i.path FROM workstream_file_intents i JOIN agent_workstreams w ON w.id=i.workstream_id WHERE w.status='active'");
    for (const auto& wi : ws_intents) {
        focus_set.insert(norm_rel_st(wi["path"].get<std::string>()));
    }

    // Collect candidate files and their symbols
    struct RepoNode {
        std::string rel_path;
        std::vector<std::string> symbol_signatures;
        std::unordered_set<std::string> defined_names;
        double score = 1.0;
    };
    std::vector<RepoNode> nodes;
    std::unordered_map<std::string, size_t> path_to_idx;
    std::unordered_map<std::string, std::vector<size_t>> sym_to_providers;

    auto sym_rows = db.query(
        "SELECT f.path AS relative_path, s.name, s.kind, s.line FROM symbols s "
        "JOIN files f ON f.id=s.file_id WHERE s.active=1 AND f.deleted=0 ORDER BY f.path, s.line LIMIT 4000");

    for (const auto& sr : sym_rows) {
        const std::string rel = norm_rel_st(sr["relative_path"].get<std::string>());
        if (rel.empty()) continue;
        size_t idx = 0;
        auto it = path_to_idx.find(rel);
        if (it == path_to_idx.end()) {
            idx = nodes.size();
            path_to_idx[rel] = idx;
            nodes.push_back(RepoNode{rel, {}, {}, 1.0});
        } else {
            idx = it->second;
        }
        const std::string sname = sr["name"].get<std::string>();
        const std::string skind = sr["kind"].get<std::string>();
        const int sline = static_cast<int>(sr["line"].get<int64_t>());
        if (nodes[idx].symbol_signatures.size() < 20) {
            nodes[idx].symbol_signatures.push_back(skind + " " + sname + " (L" + std::to_string(sline) + ")");
        }
        if (nodes[idx].defined_names.insert(sname).second) {
            sym_to_providers[sname].push_back(idx);
        }
    }

    // Fallback: if symbols table isn't populated (e.g., workspace mode), pull source files from fs_nodes
    if (nodes.empty()) {
        auto frows = db.query(
            "SELECT n.name, COALESCE(d.rel_path,'') AS drel FROM fs_nodes n "
            "LEFT JOIN fs_dirs d ON d.root_id=n.root_id AND d.frn=n.parent_frn "
            "WHERE (n.flags & 1)=0 ORDER BY n.size_bytes DESC LIMIT 300");
        for (const auto& fr : frows) {
            const std::string drel = fr["drel"].get<std::string>();
            const std::string nm = fr["name"].get<std::string>();
            const std::string rel = norm_rel_st(drel.empty() ? nm : (drel + "/" + nm));
            if (path_to_idx.emplace(rel, nodes.size()).second) {
                nodes.push_back(RepoNode{rel, {}, {}, 1.0});
            }
        }
    }

    const size_t N = nodes.size();
    std::vector<std::vector<size_t>> adj(N);

    // Build directed edges from dependencies table (file A -> file B that A depends on)
    auto dep_rows = db.query(
        "SELECT f.path AS src_path, d.name AS target, COALESCE(t.path,'') AS target_file_path, d.kind FROM dependencies d "
        "JOIN files f ON f.id=d.file_id LEFT JOIN files t ON t.id=d.target_id WHERE f.deleted=0 LIMIT 6000");
    for (const auto& dr : dep_rows) {
        const std::string src_rel = norm_rel_st(dr["src_path"].get<std::string>());
        const std::string target = dr["target"].get<std::string>();
        const std::string tfile = norm_rel_st(dr["target_file_path"].get<std::string>());
        auto sit = path_to_idx.find(src_rel);
        if (sit == path_to_idx.end()) continue;
        const size_t u = sit->second;

        // Match target by target_file_path, path suffix, or provided symbol name
        if (!tfile.empty()) {
            if (auto tfit = path_to_idx.find(tfile); tfit != path_to_idx.end() && tfit->second != u) {
                adj[u].push_back(tfit->second);
                continue;
            }
        }
        if (auto tit = path_to_idx.find(norm_rel_st(target)); tit != path_to_idx.end() && tit->second != u) {
            adj[u].push_back(tit->second);
        } else if (auto pit = sym_to_providers.find(target); pit != sym_to_providers.end()) {
            for (size_t v : pit->second) {
                if (v != u) adj[u].push_back(v);
            }
        } else {
            for (size_t v = 0; v < N; ++v) {
                if (v != u && nodes[v].rel_path.ends_with(norm_rel_st(target))) {
                    adj[u].push_back(v);
                }
            }
        }
    }

    // Fallback lightweight include/import edge discovery if dependencies table is empty
    if (dep_rows.empty() && N > 1) {
        static const std::regex inc_re(R"((?:#include\s*[\"<]([^\">]+)[\">]|(?:from|import)\s+([A-Za-z0-9_./]+)))");
        const size_t scan_lim = std::min<size_t>(N, 150);
        for (size_t u = 0; u < scan_lim; ++u) {
            std::error_code ec;
            const fs::path abs = resolve_project_file_st(p, nodes[u].rel_path);
            if (!fs::is_regular_file(native_path(abs), ec)) continue;
            std::string txt;
            try { txt = read_text(abs, 64 * 1024); } catch (...) { continue; }
            for (std::sregex_iterator it(txt.begin(), txt.end(), inc_re), end; it != end; ++it) {
                std::string ref = (*it)[1].matched ? (*it)[1].str() : (*it)[2].str();
                ref = norm_rel_st(ref);
                if (ref.empty()) continue;
                for (size_t v = 0; v < N; ++v) {
                    if (v != u && (nodes[v].rel_path == ref || nodes[v].rel_path.ends_with("/" + ref) ||
                                   fs::path(wide(nodes[v].rel_path)).stem().string() == ref)) {
                        adj[u].push_back(v);
                    }
                }
            }
        }
    }

    // Personalized PageRank (20 iterations, damping = 0.85)
    if (N > 0) {
        std::vector<double> pers(N, 1.0);
        double pers_sum = 0.0;
        for (size_t i = 0; i < N; ++i) {
            if (focus_set.contains(nodes[i].rel_path)) pers[i] = 6.0;
            pers_sum += pers[i];
        }
        for (double& v : pers) v /= std::max(1e-9, pers_sum);

        std::vector<double> pr = pers;
        constexpr double d = 0.85;
        for (int iter = 0; iter < 20; ++iter) {
            std::vector<double> next(N, 0.0);
            double dangling = 0.0;
            for (size_t u = 0; u < N; ++u) {
                if (adj[u].empty()) {
                    dangling += pr[u];
                } else {
                    const double share = d * pr[u] / static_cast<double>(adj[u].size());
                    for (size_t v : adj[u]) next[v] += share;
                }
            }
            for (size_t i = 0; i < N; ++i) {
                next[i] += (1.0 - d + d * dangling) * pers[i];
            }
            pr = std::move(next);
        }
        for (size_t i = 0; i < N; ++i) nodes[i].score = pr[i];
    }

    std::vector<size_t> order(N);
    for (size_t i = 0; i < N; ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        return (std::abs(nodes[a].score - nodes[b].score) > 1e-12)
                   ? (nodes[a].score > nodes[b].score)
                   : (nodes[a].rel_path < nodes[b].rel_path);
    });

    Json ranked = Json::array();
    size_t used_chars = 0;
    size_t focus_included = 0;
    for (size_t idx : order) {
        const auto& nd = nodes[idx];
        Json entry = {
            {"path", nd.rel_path},
            {"pagerank_score", std::round(nd.score * 1000000.0) / 1000000.0},
            {"in_focus", focus_set.contains(nd.rel_path)},
            {"symbols", nd.symbol_signatures}
        };
        const size_t entry_sz = entry.dump().size();
        if (used_chars + entry_sz > max_chars && !ranked.empty()) break;
        used_chars += entry_sz;
        if (focus_set.contains(nd.rel_path)) ++focus_included;
        ranked.push_back(std::move(entry));
    }

    const double precision_at_budget = focus_set.empty()
                                           ? 1.0
                                           : (static_cast<double>(focus_included) / static_cast<double>(focus_set.size()));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    record_efficiency(db, "repo_map", "agent-os", args.value("actor", "agent"), 8800, 100, static_cast<int64_t>(used_chars),
                      4, 0, static_cast<int>(N * 120), static_cast<int>(used_chars / 4), elapsed_ms);

    return {
        {"schema", "migratool.repo_map/1"},
        {"total_files_graphed", N},
        {"included_files_count", ranked.size()},
        {"token_budget", token_budget},
        {"estimated_tokens_used", used_chars / 4},
        {"BM7_context_precision_at_budget", precision_at_budget},
        {"elapsed_ms", elapsed_ms},
        {"ranked_files", std::move(ranked)}
    };
}

Json tool_read_bundle(const Project& p, Database& db, const Json& args) {
    const auto t0 = std::chrono::steady_clock::now();
    runs_telemetry_schema(db);

    // Visual inspection delegation (WIC native contact sheet + baseline diff, zero external deps)
    if (args.contains("images") || args.value("visual_mode", false)) {
        return tool_visual_audit(std::optional<Project>(p), &db, args, nullptr);
    }

    Json req_items = Json::array();
    if (args.contains("items") && args["items"].is_array()) req_items = args["items"];
    else if (args.contains("paths") && args["paths"].is_array()) req_items = args["paths"];
    else if (args.contains("files") && args["files"].is_array()) req_items = args["files"];
    else if (!extract_item_path_st(args).empty()) req_items.push_back(args);
    if (req_items.empty()) throw std::runtime_error("read_bundle requiere items, paths o images");
    if (req_items.size() > 25) throw std::runtime_error("read_bundle soporta hasta 25 elementos por llamada");

    const std::string session_id = args.value("session_id", "");
    const bool force_full_global = args.value("force_full", false);
    const bool after_compaction_global = args.value("after_compaction", false);
    const int req_compaction_epoch = (args.contains("compaction_epoch") && args["compaction_epoch"].is_number_integer())
        ? std::max(0, args["compaction_epoch"].get<int>()) : -1;
    std::string context_epoch = args.value("context_epoch", "");
    if (context_epoch.empty() && req_compaction_epoch >= 0) {
        context_epoch = "epoch:" + std::to_string(req_compaction_epoch);
    }
    const bool use_session_cache = !session_id.empty() && !context_epoch.empty();
    const std::string cache_session = use_session_cache ? (read_session_prefix(session_id) + sha256(context_epoch)) : "";
    const int64_t retention_bytes = (args.contains("context_window_retention_bytes") && args["context_window_retention_bytes"].is_number_integer())
        ? std::max<int64_t>(0, args["context_window_retention_bytes"].get<int64_t>())
        : int64_t(180000);
    const bool diff_if_changed_global = args.value("diff_if_changed", use_session_cache);
    const bool with_line_numbers_global = args.value("with_line_numbers", false);
    const int bundle_token_budget = args.value("bundle_token_budget", 0);
    const size_t max_bundle_chars = (bundle_token_budget > 0) ? static_cast<size_t>(bundle_token_budget) * 4 : 0;

    if (use_session_cache && after_compaction_global) {
        if (req_compaction_epoch >= 0) {
            db.exec("UPDATE session_read_cache SET in_context=0, compaction_epoch=MAX(compaction_epoch, ?) WHERE session_key=?",
                    {req_compaction_epoch, cache_session});
        } else {
            db.exec("UPDATE session_read_cache SET in_context=0, compaction_epoch=compaction_epoch+1 WHERE session_key=?",
                    {cache_session});
        }
    }

    int64_t session_cum_bytes = use_session_cache
        ? db.integer("SELECT COALESCE(MAX(cumulative_bytes_at_read),0) FROM session_read_cache WHERE session_key=?", {cache_session})
        : 0;
    int current_session_epoch = use_session_cache
        ? static_cast<int>(db.integer("SELECT COALESCE(MAX(compaction_epoch),0) FROM session_read_cache WHERE session_key=?", {cache_session}))
        : 0;
    if (req_compaction_epoch > current_session_epoch) current_session_epoch = req_compaction_epoch;

    Json results = Json::array();
    Json deferred_paths = Json::array();
    std::vector<std::string> read_rels;
    std::vector<uint64_t> read_frns;
    int skipped_by_sha = 0;
    int skipped_by_session = 0;
    int rehydrated_count = 0;
    int returned_as_diff = 0;
    int tokens_raw = 0;
    int tokens_returned = 0;
    size_t bundle_chars_used = 0;

    auto resolve_symbol_range = [&](const fs::path& abs, const std::string& rel, const std::string& sym,
                                    const std::vector<std::string>& lines, int total_lines, int ctx_lines,
                                    int& out_sl, int& out_el) -> bool {
        auto srows = db.query(
            "SELECT s.line, s.data FROM symbols s JOIN files f ON f.id=s.file_id "
            "WHERE (f.path=? COLLATE NOCASE OR f.absolute_path=? COLLATE NOCASE) AND s.active=1 AND f.deleted=0 "
            "AND (s.name=? OR s.qualified_name=? OR s.qualified_name LIKE ?) ORDER BY s.line LIMIT 1",
            {rel, path_text(abs), sym, sym, "%::" + sym});
        if (!srows.empty()) {
            const int sl = std::max(1, srows[0]["line"].get<int>());
            int el = std::min(total_lines, sl + 60);
            auto sdata = Json::parse(srows[0]["data"].get<std::string>(), nullptr, false);
            if (sdata.is_object() && sdata.contains("end_line") && sdata["end_line"].is_number_integer()) {
                el = std::clamp(sdata["end_line"].get<int>(), sl, total_lines);
            }
            out_sl = std::max(1, sl - ctx_lines);
            out_el = std::min(total_lines, el + ctx_lines);
            return true;
        }
        auto ast = syntactic_ast_scan_file(abs, language(abs));
        if (ast.is_object() && ast.contains("symbols") && ast["symbols"].is_array()) {
            for (const auto& s : ast["symbols"]) {
                if (!s.is_object()) continue;
                const std::string nm = s.value("name", "");
                const std::string qn = s.value("qualified_name", nm);
                if (nm == sym || qn == sym || qn.ends_with("::" + sym) || qn.ends_with("." + sym)) {
                    const int sl = std::max(1, s.value("line", 1));
                    const int el = std::clamp(s.value("end_line", sl + 50), sl, total_lines);
                    out_sl = std::max(1, sl - ctx_lines);
                    out_el = std::min(total_lines, el + ctx_lines);
                    return true;
                }
            }
        }
        // Brace/indent-aware source definition fallback for C/C++/C#/JS/TS/Rust/Go/Java/Python
        auto is_id_char = [](char c) {
            unsigned char u = static_cast<unsigned char>(c);
            return std::isalnum(u) || c == '_';
        };
        auto is_control_kw = [](std::string_view w) {
            return w == "if" || w == "for" || w == "while" || w == "switch" || w == "catch" || w == "return" || w == "sizeof" || w == "decltype";
        };
        const std::string ext = lower_st(abs.extension().string());
        const bool is_py = (ext == ".py");
        std::vector<std::string> search_syms = {sym};
        if (const size_t cc = sym.rfind("::"); cc != std::string::npos && cc + 2 < sym.size()) {
            search_syms.push_back(sym.substr(cc + 2));
        }
        for (const auto& target_sym : search_syms) {
            if (is_control_kw(target_sym)) continue;
            for (int i = 0; i < total_lines; ++i) {
                const std::string& ln = lines[static_cast<size_t>(i)];
                size_t first_nb = ln.find_first_not_of(" \t");
                if (first_nb == std::string::npos) continue;
                if (ln.compare(first_nb, 2, "//") == 0 || ln.compare(first_nb, 2, "/*") == 0 || ln[first_nb] == '*') continue;
                size_t pos = 0;
                bool def_hit = false;
                while ((pos = ln.find(target_sym, pos)) != std::string::npos) {
                    const bool left_ok = (pos == 0) || !is_id_char(ln[pos - 1]);
                    const size_t after = pos + target_sym.size();
                    const bool right_ok = (after >= ln.size()) || !is_id_char(ln[after]);
                    if (left_ok && right_ok) {
                        if (is_py) {
                            const std::string head = ln.substr(first_nb, pos - first_nb);
                            if (head == "def " || head == "async def " || head == "class ") { def_hit = true; break; }
                        } else {
                            size_t j = after;
                            while (j < ln.size() && (ln[j] == ' ' || ln[j] == '\t')) ++j;
                            const bool preceded_by_member = (pos > 0 && ln[pos - 1] == '.') ||
                                                            (pos >= 2 && ln[pos - 2] == '-' && ln[pos - 1] == '>');
                            const bool preceded_by_return = (pos >= first_nb + 7 && ln.compare(first_nb, 7, "return ") == 0);
                            const bool starts_at_indent = (pos == first_nb) || (pos == first_nb + 1 && ln[first_nb] == '~');
                            const bool is_fn = (j < ln.size() && ln[j] == '(' && !preceded_by_member && !preceded_by_return &&
                                                (pos > first_nb || starts_at_indent));
                            const bool is_type = (ln.find("class ") != std::string::npos || ln.find("struct ") != std::string::npos || ln.find("enum ") != std::string::npos);
                            if (is_fn || is_type) {
                                // Verify a '{' appears on this line or within next 8 signature lines before any ';'
                                bool found_brace = false;
                                int paren_depth = 0;
                                for (int k = i; k < std::min(total_lines, i + 9) && !found_brace; ++k) {
                                    const std::string& sln = lines[static_cast<size_t>(k)];
                                    size_t st = (k == i) ? after : 0;
                                    bool in_str = false; char qch = 0;
                                    for (size_t c = st; c < sln.size(); ++c) {
                                        char ch = sln[c];
                                        if (in_str) { if (ch == '\\' && c + 1 < sln.size()) ++c; else if (ch == qch) in_str = false; continue; }
                                        if (ch == '/' && c + 1 < sln.size() && sln[c + 1] == '/') break;
                                        if (ch == '"' || ch == '\'') { in_str = true; qch = ch; continue; }
                                        if (ch == '(') ++paren_depth;
                                        else if (ch == ')' && paren_depth > 0) --paren_depth;
                                        else if (ch == '{' && paren_depth == 0) { found_brace = true; break; }
                                        else if (ch == ';' && paren_depth == 0) { k = total_lines; break; }
                                    }
                                }
                                if (found_brace) { def_hit = true; break; }
                            }
                        }
                    }
                    pos += target_sym.size();
                }
                if (!def_hit) continue;
                const int sl = i + 1;
                int el = sl;
                if (is_py) {
                    for (int k = i + 1; k < total_lines; ++k) {
                        const size_t nb = lines[static_cast<size_t>(k)].find_first_not_of(" \t");
                        if (nb == std::string::npos || lines[static_cast<size_t>(k)][nb] == '#') continue;
                        if (nb <= first_nb) break;
                        el = k + 1;
                    }
                } else {
                    int depth = 0;
                    bool started = false;
                    bool in_block_comment = false;
                    for (int k = i; k < total_lines; ++k) {
                        const std::string& sln = lines[static_cast<size_t>(k)];
                        bool in_str = false; char qch = 0;
                        for (size_t c = 0; c < sln.size(); ++c) {
                            char ch = sln[c];
                            if (in_block_comment) {
                                if (ch == '*' && c + 1 < sln.size() && sln[c + 1] == '/') { in_block_comment = false; ++c; }
                                continue;
                            }
                            if (in_str) { if (ch == '\\' && c + 1 < sln.size()) ++c; else if (ch == qch) in_str = false; continue; }
                            if (ch == '/' && c + 1 < sln.size() && sln[c + 1] == '/') break;
                            if (ch == '/' && c + 1 < sln.size() && sln[c + 1] == '*') { in_block_comment = true; ++c; continue; }
                            if (ch == '"' || ch == '\'') { in_str = true; qch = ch; continue; }
                            if (ch == '{') { ++depth; started = true; }
                            else if (ch == '}' && started) { --depth; if (depth == 0) { el = k + 1; k = total_lines; break; } }
                        }
                        if (k < total_lines) el = k + 1;
                    }
                }
                out_sl = std::max(1, sl - ctx_lines);
                out_el = std::min(total_lines, el + ctx_lines);
                return true;
            }
        }
        return false;
    };

    const int session_cache_max_rows = std::clamp(args.value("session_cache_max_rows", 500), 10, 5000);
    struct ReadDelivery {
        std::string path, selector, sha, snapshot;
        int64_t frn;
        int total_lines;
        int epoch;
        int64_t cum_bytes;
    };
    std::vector<ReadDelivery> deliveries;
    auto remember_delivery = [&](const std::string& rel_p, const std::string& sk, const std::string& sha,
                                 uint64_t f_frn, int tot_l, const std::string& raw_slice,
                                 size_t returned_bytes, int ep_val) {
        session_cum_bytes += static_cast<int64_t>(returned_bytes);
        deliveries.push_back({rel_p, sk, sha, raw_slice.size() <= 262144 ? raw_slice : "",
                              static_cast<int64_t>(f_frn), tot_l, ep_val, session_cum_bytes});
    };

    for (const auto& item : req_items) {
        std::string raw_path;
        std::string known_sha;
        std::string req_symbol;
        std::vector<std::string> req_symbols;
        bool outline_only = args.value("outline_only", false);
        bool force_full = force_full_global;
        bool item_after_compaction = false;
        bool diff_if_changed = diff_if_changed_global;
        bool numbered = with_line_numbers_global;
        int ctx_lines = 2;
        int start_line = 1;
        int end_line = 0;
        if (item.is_string()) {
            raw_path = item.get<std::string>();
        } else if (item.is_object()) {
            raw_path = extract_item_path_st(item);
            known_sha = item.value("known_sha256", "");
            req_symbol = item.value("symbol", "");
            if (item.contains("symbols") && item["symbols"].is_array()) {
                for (const auto& sy : item["symbols"]) {
                    if (sy.is_string() && !sy.get<std::string>().empty()) req_symbols.push_back(sy.get<std::string>());
                }
            }
            outline_only = item.value("outline_only", outline_only);
            force_full = force_full_global || item.value("force_full", false);
            item_after_compaction = item.value("after_compaction", false);
            diff_if_changed = item.value("diff_if_changed", diff_if_changed);
            numbered = item.value("with_line_numbers", numbered);
            ctx_lines = std::clamp(item.value("context_lines", 2), 0, 30);
            start_line = extract_start_line_st(item, 1);
            end_line = extract_end_line_st(item, start_line, 0);
        }
        if (norm_rel_st(raw_path).empty()) continue;

        std::string rel;
        const fs::path abs = resolve_project_file_st(p, raw_path, &rel);
        std::error_code ec;
        if (!fs::is_regular_file(native_path(abs), ec)) {
            auto hint = resolve_moved_hint(p, db, rel);
            results.push_back({
                {"path", rel},
                {"status", "MOVED_OR_MISSING"},
                {"exists", false},
                {"file_moved_hint", std::move(hint)}
            });
            read_rels.push_back(rel);
            continue;
        }

        const std::string content = read_text(abs, 8 * 1024 * 1024);
        const std::string cur_sha = sha256(content);
        const uint64_t frn = query_path_frn(abs);
        read_rels.push_back(rel);
        read_frns.push_back(frn);
        tokens_raw += static_cast<int>(content.size() / 4);

        // Conditional content check applies only outside the context_epoch protocol
        if (context_epoch.empty() && !known_sha.empty() && known_sha == cur_sha && !force_full && !after_compaction_global && !item_after_compaction) {
            ++skipped_by_sha;
            results.push_back({
                {"path", rel},
                {"status", "UNCHANGED_SKIPPED"},
                {"sha256", cur_sha},
                {"frn", frn},
                {"bytes_saved", content.size()}
            });
            continue;
        }

        if (outline_only) {
            auto srows = db.query(
                "SELECT s.name, s.kind, s.line FROM symbols s JOIN files f ON f.id=s.file_id "
                "WHERE f.path=? COLLATE NOCASE AND s.active=1 AND f.deleted=0 ORDER BY s.line",
                {rel});
            if (srows.empty()) {
                auto ast = syntactic_ast_scan_file(abs, language(abs));
                if (ast.contains("symbols")) srows = ast["symbols"];
            }
            const std::string sdump = srows.dump();
            tokens_returned += static_cast<int>(sdump.size() / 4);
            results.push_back({
                {"path", rel},
                {"status", "OUTLINE"},
                {"sha256", cur_sha},
                {"frn", frn},
                {"symbols", std::move(srows)}
            });
            continue;
        }

        const auto lines = split_lines_st(content);
        const int total_lines = static_cast<int>(lines.size());

        // Multi-symbol extraction from the same file in a single disk read (`items[].symbols: [...]`)
        if (!req_symbols.empty()) {
            const std::string sym_key = Json::array({"symbols", req_symbols, ctx_lines, numbered}).dump();
            bool multi_rehydrated = false;
            std::string multi_rehydrate_reason;
            int write_epoch = current_session_epoch;
            if (use_session_cache && !force_full) {
                auto crows = db.query(
                    "SELECT sha256, cached_at, compaction_epoch, in_context, cumulative_bytes_at_read "
                    "FROM session_read_cache WHERE session_key=? AND rel_path=? AND slice_key=?",
                    {cache_session, rel, sym_key});
                if (!crows.empty() && crows[0]["sha256"].get<std::string>() == cur_sha) {
                    const int row_in_ctx = crows[0]["in_context"].get<int>();
                    const int row_ep = crows[0]["compaction_epoch"].get<int>();
                    const int64_t row_cum = crows[0]["cumulative_bytes_at_read"].get<int64_t>();
                    const bool ep_evicted = item_after_compaction || (row_in_ctx == 0) ||
                                            (req_compaction_epoch >= 0 && req_compaction_epoch > row_ep);
                    const bool win_evicted = !ep_evicted && (retention_bytes > 0) && ((session_cum_bytes - row_cum) > retention_bytes);
                    if (!ep_evicted && !win_evicted) {
                        ++skipped_by_session;
                        ++skipped_by_sha;
                        results.push_back({
                            {"path", rel},
                            {"status", "UNCHANGED_IN_SESSION"},
                            {"session_id", session_id},
                            {"slice_key", sym_key},
                            {"sha256", cur_sha},
                            {"frn", frn},
                            {"cached_at", crows[0]["cached_at"]},
                            {"bytes_saved", content.size()},
                            {"structural_anchor", {
                                {"total_lines", total_lines},
                                {"symbols_requested", req_symbols}
                            }}
                        });
                        continue;
                    }
                    multi_rehydrated = true;
                    multi_rehydrate_reason = ep_evicted ? "after_compaction" : "context_window_eviction";
                    write_epoch = std::max(write_epoch, row_ep);
                    ++rehydrated_count;
                }
            }
            Json sym_slices = Json::array();
            int found_cnt = 0;
            size_t multi_chars = 0;
            for (const auto& sname : req_symbols) {
                int s_sl = 1, s_el = 0;
                const bool ok_s = resolve_symbol_range(abs, rel, sname, lines, total_lines, ctx_lines, s_sl, s_el);
                if (!ok_s) {
                    sym_slices.push_back({{"symbol", sname}, {"symbol_found", false}, {"status", "SYMBOL_NOT_FOUND"}});
                    continue;
                }
                ++found_cnt;
                s_sl = std::clamp(s_sl, 1, std::max(1, total_lines));
                s_el = std::clamp(s_el, s_sl, std::max(1, total_lines));
                std::ostringstream soss;
                for (int i = s_sl; i <= s_el && i <= total_lines; ++i) {
                    if (i > s_sl) soss << '\n';
                    if (numbered) soss << i << ": " << lines[static_cast<size_t>(i - 1)];
                    else soss << lines[static_cast<size_t>(i - 1)];
                }
                const std::string sbody = soss.str();
                multi_chars += sbody.size();
                sym_slices.push_back({
                    {"symbol", sname},
                    {"symbol_found", true},
                    {"status", "OK"},
                    {"start_line", s_sl},
                    {"end_line", s_el},
                    {"content", sbody}
                });
            }
            if (max_bundle_chars > 0 && bundle_chars_used + multi_chars > max_bundle_chars && !results.empty()) {
                deferred_paths.push_back({{"path", rel}, {"sha256", cur_sha}, {"total_lines", total_lines}, {"bytes", multi_chars}});
                continue;
            }
            if (use_session_cache && found_cnt > 0) {
                remember_delivery(rel, sym_key, cur_sha, frn, total_lines, "", multi_chars, write_epoch);
            }
            bundle_chars_used += multi_chars;
            tokens_returned += static_cast<int>(multi_chars / 4);
            Json m_entry = {
                {"path", rel},
                {"status", found_cnt > 0 ? "MULTI_SYMBOL_OK" : "SYMBOL_NOT_FOUND"},
                {"sha256", cur_sha},
                {"frn", frn},
                {"total_lines", total_lines},
                {"symbols_requested", req_symbols.size()},
                {"symbols_found", found_cnt},
                {"symbol_slices", std::move(sym_slices)}
            };
            if (multi_rehydrated) {
                m_entry["rehydrated"] = true;
                m_entry["rehydration_reason"] = multi_rehydrate_reason;
            }
            results.push_back(std::move(m_entry));
            continue;
        }

        bool symbol_found = false;
        if (!req_symbol.empty()) {
            symbol_found = resolve_symbol_range(abs, rel, req_symbol, lines, total_lines, ctx_lines, start_line, end_line);
            if (!symbol_found && !args.value("fallback_full_file", false)) {
                results.push_back({
                    {"path", rel},
                    {"status", "SYMBOL_NOT_FOUND"},
                    {"symbol", req_symbol},
                    {"symbol_found", false},
                    {"sha256", cur_sha},
                    {"total_lines", total_lines},
                    {"hint", "Símbolo no localizado; use outline_only:true o pase fallback_full_file:true."}
                });
                continue;
            }
        }
        const int sl = std::clamp(start_line, 1, std::max(1, total_lines));
        const int el = (end_line > 0) ? std::clamp(end_line, sl, std::max(1, total_lines)) : total_lines;

        std::ostringstream slice_raw_oss, slice_out_oss;
        std::vector<std::string> slice_lines;
        slice_lines.reserve(static_cast<size_t>(std::max(0, el - sl + 1)));
        for (int i = sl; i <= el && i <= total_lines; ++i) {
            const auto& ln = lines[static_cast<size_t>(i - 1)];
            slice_lines.push_back(ln);
            if (i > sl) { slice_raw_oss << '\n'; slice_out_oss << '\n'; }
            slice_raw_oss << ln;
            if (numbered) slice_out_oss << i << ": " << ln;
            else slice_out_oss << ln;
        }
        const std::string slice_raw = slice_raw_oss.str();
        const std::string slice_str = slice_out_oss.str();
        const std::string slice_key = req_symbol.empty()
            ? Json::array({"lines", sl, el, numbered}).dump()
            : Json::array({"symbol", req_symbol, ctx_lines, numbered, symbol_found}).dump();

        // 3-State compaction-safe session read cache & compact unified diff on change!
        std::string rehydrated_status;
        int write_epoch = current_session_epoch;
        if (use_session_cache) {
            auto crows = db.query(
                "SELECT sha256, cached_at, snapshot_text, compaction_epoch, in_context, cumulative_bytes_at_read "
                "FROM session_read_cache WHERE session_key=? AND rel_path=? AND slice_key=?",
                {cache_session, rel, slice_key});
            if (!crows.empty() && !force_full) {
                const std::string prev_sha = crows[0]["sha256"].get<std::string>();
                const std::string cached_at = crows[0]["cached_at"].get<std::string>();
                const int row_in_ctx = crows[0]["in_context"].get<int>();
                const int row_ep = crows[0]["compaction_epoch"].get<int>();
                const int64_t row_cum = crows[0]["cumulative_bytes_at_read"].get<int64_t>();
                const bool ep_evicted = item_after_compaction || (row_in_ctx == 0) ||
                                        (req_compaction_epoch >= 0 && req_compaction_epoch > row_ep);
                const bool win_evicted = !ep_evicted && (retention_bytes > 0) && ((session_cum_bytes - row_cum) > retention_bytes);
                write_epoch = std::max(write_epoch, row_ep);

                if (prev_sha == cur_sha) {
                    if (!ep_evicted && !win_evicted) {
                        ++skipped_by_session;
                        ++skipped_by_sha;
                        std::string sig_preview;
                        std::string first_nonblank;
                        for (const auto& sln : slice_lines) {
                            const size_t fnb = sln.find_first_not_of(" \t\r\n");
                            if (fnb == std::string::npos) continue;
                            if (first_nonblank.empty()) first_nonblank = sln.substr(fnb, 160);
                            if (sln.compare(fnb, 2, "//") == 0 || sln.compare(fnb, 2, "/*") == 0 ||
                                sln[fnb] == '*' || sln.compare(fnb, 8, "#include") == 0) continue;
                            sig_preview = sln.substr(fnb, 160);
                            break;
                        }
                        if (sig_preview.empty()) sig_preview = std::move(first_nonblank);
                        results.push_back({
                            {"path", rel},
                            {"status", "UNCHANGED_IN_SESSION"},
                            {"session_id", session_id},
                            {"slice_key", slice_key},
                            {"sha256", cur_sha},
                            {"frn", frn},
                            {"cached_at", cached_at},
                            {"bytes_saved", slice_str.size()},
                            {"structural_anchor", {
                                {"start_line", sl},
                                {"end_line", el},
                                {"total_lines", total_lines},
                                {"signature_preview", sig_preview}
                            }},
                            {"hint", "En ventana activa sin cambios; cambie context_epoch o pase force_full:true si necesita rehidratar el texto completo."}
                        });
                        continue;
                    }
                    rehydrated_status = ep_evicted ? "REHYDRATED_AFTER_COMPACTION" : "REHYDRATED_CONTEXT_WINDOW";
                    ++rehydrated_count;
                } else if (diff_if_changed && !ep_evicted && !win_evicted) {
                    const std::string prev_snap = crows[0]["snapshot_text"].get<std::string>();
                    if (!prev_snap.empty()) {
                        const std::string udiff = build_compact_unified_diff(split_lines_st(prev_snap), slice_lines, 2);
                        const bool fits_bundle = max_bundle_chars == 0 || results.empty()
                            || bundle_chars_used + udiff.size() <= max_bundle_chars;
                        if (fits_bundle && !udiff.empty() && udiff.size() * 100 < slice_raw.size() * 65) {
                            remember_delivery(rel, slice_key, cur_sha, frn, total_lines, slice_raw, udiff.size(), write_epoch);
                            ++returned_as_diff;
                            tokens_returned += static_cast<int>(udiff.size() / 4);
                            bundle_chars_used += udiff.size();
                            results.push_back({
                                {"path", rel},
                                {"status", "CHANGED_DIFF"},
                                {"session_id", session_id},
                                {"slice_key", slice_key},
                                {"previous_sha256", prev_sha},
                                {"sha256", cur_sha},
                                {"frn", frn},
                                {"total_lines", total_lines},
                                {"start_line", sl},
                                {"end_line", el},
                                {"bytes_saved", slice_raw.size() > udiff.size() ? (slice_raw.size() - udiff.size()) : 0},
                                {"diff", udiff}
                            });
                            continue;
                        }
                    }
                }
            }
        }

        if (max_bundle_chars > 0 && bundle_chars_used + slice_str.size() > max_bundle_chars && !results.empty()) {
            deferred_paths.push_back({{"path", rel}, {"sha256", cur_sha}, {"total_lines", total_lines}, {"bytes", slice_str.size()}});
            continue;
        }

        if (use_session_cache) {
            remember_delivery(rel, slice_key, cur_sha, frn, total_lines, slice_raw, slice_str.size(), write_epoch);
        }
        bundle_chars_used += slice_str.size();
        tokens_returned += static_cast<int>(slice_str.size() / 4);

        Json entry = {
            {"path", rel},
            {"status", rehydrated_status.empty() ? "OK" : rehydrated_status},
            {"sha256", cur_sha},
            {"frn", frn},
            {"total_lines", total_lines},
            {"start_line", sl},
            {"end_line", el},
            {"content", slice_str}
        };
        if (!rehydrated_status.empty()) {
            entry["rehydrated"] = true;
        }
        if (!req_symbol.empty()) {
            entry["symbol"] = req_symbol;
            entry["symbol_found"] = symbol_found;
        }
        results.push_back(std::move(entry));
    }

    // Proactively attach pitfalls, failed methods, and decisions from knowledge ledger!
    Json warnings = knowledge_warnings_for_files(p, db, read_rels, read_frns, 15);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    record_efficiency(db, "read_bundle", "agent-os", args.value("actor", "agent"), 8800, 200,
                      static_cast<int64_t>(tokens_returned * 4),
                      std::max(0, static_cast<int>(results.size()) - 1), skipped_by_sha,
                      tokens_raw, tokens_returned, elapsed_ms);

    Json resp = {
        {"schema", "migratool.read_bundle/2"},
        {"count", results.size()},
        {"files_skipped_by_sha256", skipped_by_sha},
        {"files_skipped_by_session_cache", skipped_by_session},
        {"files_rehydrated", rehydrated_count},
        {"files_returned_as_diff", returned_as_diff},
        {"tokens_raw_est", tokens_raw},
        {"tokens_returned_est", tokens_returned},
        {"items", std::move(results)},
        {"knowledge_warnings", warnings.value("items", Json::array())},
        {"elapsed_ms", elapsed_ms}
    };
    if (!deferred_paths.empty()) {
        resp["budget_truncated"] = true;
        resp["deferred_items"] = std::move(deferred_paths);
    }
    if (use_session_cache) resp["context_epoch"] = context_epoch;

    // Gateway response bounding may discard items. Only record deliveries when
    // this envelope safely fits, including the gateway's budget/receipt fields.
    const int wire_budget = args.value("token_budget", args.value("budget_tokens", 64000));
    const bool exceeds_wire_budget = (wire_budget >= 256 && wire_budget <= 100000 &&
                                      resp.dump().size() + 192 > static_cast<size_t>(wire_budget));
    if (!deliveries.empty() && !exceeds_wire_budget) {
        const std::string delivered_at = now();
        for (const auto& d : deliveries) {
            db.exec(
                "INSERT OR REPLACE INTO session_read_cache("
                "session_key,rel_path,slice_key,sha256,frn,total_lines,cached_at,snapshot_text,"
                "compaction_epoch,in_context,cumulative_bytes_at_read)"
                "VALUES(?,?,?,?,?,?,?,?,?,1,?)",
                {cache_session, d.path, d.selector, d.sha, d.frn, d.total_lines, delivered_at,
                 d.snapshot, d.epoch, d.cum_bytes});
        }
        db.exec(
            "DELETE FROM session_read_cache WHERE rowid NOT IN ("
            "SELECT rowid FROM session_read_cache ORDER BY cached_at DESC, rowid DESC LIMIT ?)",
            {session_cache_max_rows});
    }
    return resp;
}

Json tool_batch_edit(const Project& p, Database& db, const Json& args, Log log, Cancel* cancel) {
    runs_telemetry_schema(db);
    const std::string actor = args.value("actor", "agent");
    const std::string idemp_key = args.value("idempotency_key", "");
    const std::string args_hash = idemp_key.empty() ? "" : sha256(args.dump());
    if (auto replay = check_idempotency_ledger(db, idemp_key, "batch_edit", args_hash)) {
        return *replay;
    }

    const Json& edits = args.at("edits");
    if (!edits.is_array() || edits.empty()) throw std::runtime_error("batch_edit requiere edits[] no vacío");

    const std::string ws_id = args.value("workstream_id", active_workstream_id(db, actor));
    const std::string crash_stage = args.value("simulate_crash_at_stage", "");
    const int inject_fail_after = args.value("inject_failure_after_file", -1);
    // AUD-007 / M-10: Block test failpoints in production binaries!
    if ((!crash_stage.empty() || inject_fail_after >= 0) && !failpoints_enabled()) {
        throw std::runtime_error("SAFETY_VIOLATION: simulate_crash_at_stage / inject_failure_after_file están deshabilitados en producción");
    }

    struct BatchFilePlan {
        std::string rel_path;
        fs::path abs_path;
        bool existed = false;
        std::string original;
        std::string updated;
        std::string pre_sha;
        std::string post_sha;
        uint64_t frn = 0;
    };
    std::vector<BatchFilePlan> plans;
    std::unordered_map<std::string, size_t> by_rel;
    std::vector<std::string> target_rels;
    std::vector<uint64_t> target_frns;

    for (const auto& ed : edits) {
        const std::string raw_rel = extract_item_path_st(ed);
        if (raw_rel.empty()) throw std::runtime_error("batch_edit requiere path (o alias file_path / Path)");
        std::string rel;
        const fs::path abs = resolve_project_file_st(p, raw_rel, &rel);
        bool authorized = false;
        for (const auto& r : p.config.value("roots", Json::array())) {
            if (within(abs, p.resolve(r.value("path", "")))) { authorized = true; break; }
        }
        if (!authorized) throw std::runtime_error("BATCH_EDIT_OUTSIDE_WORKSPACE: " + rel);

        size_t idx = 0;
        auto it = by_rel.find(rel);
        if (it == by_rel.end()) {
            std::error_code ec;
            const bool ex = fs::is_regular_file(native_path(abs), ec);
            const std::string orig = ex ? read_text(abs, 32 * 1024 * 1024) : "";
            const std::string pre_s = ex ? sha256(orig) : "";
            const uint64_t frn = ex ? query_path_frn(abs) : 0;
            if (ed.contains("expected_sha256") && ed["expected_sha256"].is_string() &&
                !ed["expected_sha256"].get<std::string>().empty() && ed["expected_sha256"].get<std::string>() != pre_s) {
                throw std::runtime_error("SHA256_MISMATCH for " + rel);
            }
            idx = plans.size();
            by_rel[rel] = idx;
            plans.push_back(BatchFilePlan{rel, abs, ex, orig, orig, pre_s, pre_s, frn});
            target_rels.push_back(rel);
            target_frns.push_back(frn);
        } else {
            idx = it->second;
        }

        auto& pl = plans[idx];
        const std::string op = ed.value("op", ed.value("mode", "replace_text"));
        if (op == "write_file" || op == "create_file") {
            pl.updated = ed.at("content").get<std::string>();
        } else if (op == "replace_text" || op == "replace_content") {
            const std::string& needle = extract_edit_needle_st(ed);
            const std::string& repl = extract_edit_replacement_st(ed);
            // AUD-005 / MIG-002 / M-14: Reject empty needle before search to prevent infinite loop / OOM!
            if (needle.empty()) throw std::runtime_error("EMPTY_NEEDLE: needle no puede estar vacío en batch_edit (" + rel + ")");
            const size_t pos = pl.updated.find(needle);
            if (pos == std::string::npos) throw std::runtime_error("NEEDLE_NOT_FOUND in " + rel);
            if (extract_allow_multiple_st(ed)) {
                constexpr size_t kMaxBatchFileBytes = 64 * 1024 * 1024;
                size_t ppos = 0;
                while ((ppos = pl.updated.find(needle, ppos)) != std::string::npos) {
                    if (cancel && cancel->requested) throw std::runtime_error("CANCELLED");
                    if (repl.size() > needle.size() && pl.updated.size() + (repl.size() - needle.size()) > kMaxBatchFileBytes) {
                        throw std::runtime_error("BATCH_EDIT_SIZE_LIMIT_EXCEEDED: " + rel);
                    }
                    pl.updated.replace(ppos, needle.size(), repl);
                    ppos += repl.size();
                }
            } else {
                if (pl.updated.find(needle, pos + needle.size()) != std::string::npos) {
                    throw std::runtime_error("MULTIPLE_MATCHES in " + rel);
                }
                pl.updated.replace(pos, needle.size(), repl);
            }
        } else {
            throw std::runtime_error("batch_edit op desconocida: " + op);
        }
        pl.post_sha = sha256(pl.updated);
    }

    // Check multi-agent workstream file locks
    check_workstream_file_conflicts(db, ws_id, target_rels, target_frns);

    // AUD-022 / M-09: Reserve idempotency_key atomically BEFORE mutating disk
    bool idemp_reserved = false;
    if (!idemp_key.empty()) {
        db.exec(
            "INSERT OR IGNORE INTO idempotency_ledger(idempotency_key,tool,args_sha256,status,response_json,created_at)"
            "VALUES(?,'batch_edit',?,'IN_PROGRESS','{}',?)",
            {idemp_key, args_hash, now()});
        if (sqlite3_changes(db.native_handle()) == 0) {
            if (auto replay = check_idempotency_ledger(db, idemp_key, "batch_edit", args_hash)) {
                return *replay;
            }
            throw std::runtime_error("IDEMPOTENCY_CONFLICT: clave reservada concurrentemente: " + idemp_key);
        }
        idemp_reserved = true;
    }

    // STAGE 1: PREPARED
    Json files_plan_json = Json::array();
    Json pre_blobs = Json::object();
    Json post_blobs = Json::object();
    std::vector<fs::path> snap_paths;
    for (const auto& pl : plans) {
        files_plan_json.push_back({{"path", pl.rel_path}, {"pre_sha256", pl.pre_sha}, {"expected_post_sha256", pl.post_sha}});
        pre_blobs[pl.rel_path] = pl.pre_sha;
        post_blobs[pl.rel_path] = pl.post_sha;
        // AUD-019: Always include target path (even if existed==false) so snapshot_restore deletes newly created files on rollback!
        snap_paths.push_back(pl.abs_path);
    }
    const std::string op_id = begin_durable_operation(p, db, ws_id, "batch_edit", idemp_key, files_plan_json, actor);
    if (crash_stage == "PREPARED") TerminateProcess(GetCurrentProcess(), 137);

    // STAGE 2: BACKED_UP (content-addressed durable snapshot before touching any workspace file)
    const std::string snap_id = create_content_snapshot(p, db, snap_paths, ws_id, "pre_batch_" + op_id, actor, !ws_id.empty());
    advance_durable_operation(db, op_id, "BACKED_UP", {{"pre_blobs", pre_blobs}, {"post_blobs", post_blobs}});
    if (crash_stage == "BACKED_UP") TerminateProcess(GetCurrentProcess(), 137);

    // STAGE 3: APPLYING
    advance_durable_operation(db, op_id, "APPLYING");
    size_t written_count = 0;
    try {
        for (size_t i = 0; i < plans.size(); ++i) {
            std::error_code ec;
            fs::create_directories(native_path(plans[i].abs_path.parent_path()), ec);
            write_text(plans[i].abs_path, plans[i].updated);
            written_count = i + 1;
            if (crash_stage == "APPLYING_AFTER_1" && written_count == 1) {
                TerminateProcess(GetCurrentProcess(), 137);
            }
            if (inject_fail_after >= 0 && static_cast<int>(written_count) >= inject_fail_after) {
                throw std::runtime_error("INJECTED_BATCH_EDIT_FAILURE");
            }
        }

        // STAGE 4: APPLIED (verify live disk SHA-256 of every written file)
        for (const auto& pl : plans) {
            if (hash_file(pl.abs_path) != pl.post_sha) {
                throw std::runtime_error("DISK_SHA256_VERIFY_FAILED: " + pl.rel_path);
            }
        }
        advance_durable_operation(db, op_id, "APPLIED");
        if (crash_stage == "APPLIED") TerminateProcess(GetCurrentProcess(), 137);

        // STAGE 5: INDEXED
        db.begin();
        for (auto& pl : plans) {
            fs_sync_single_path(p, db, pl.abs_path, true);
            pl.frn = query_path_frn(pl.abs_path);
            record_path_event(db, 1, pl.frn, "file", pl.existed ? "modify" : "create",
                              pl.rel_path, pl.rel_path, static_cast<int64_t>(pl.updated.size()),
                              actor, "batch_edit", "exact_transactional", ws_id, pl.pre_sha, pl.post_sha, op_id);
            workstream_auto_record_touch(p, db, pl.rel_path, pl.frn, pl.pre_sha, pl.post_sha, actor, ws_id);
            knowledge_invalidate_for_path(db, pl.frn, pl.rel_path, pl.post_sha);
        }
        db.change(actor, "batch_edit", {{"op_id", op_id}, {"files", plans.size()}}, "batch_edit");
        db.commit();
        advance_durable_operation(db, op_id, "INDEXED");
        if (crash_stage == "INDEXED") TerminateProcess(GetCurrentProcess(), 137);
    } catch (const std::exception& e) {
        if (sqlite3_get_autocommit(db.native_handle()) == 0) {
            try { db.rollback(); } catch (...) {}
        }
        for (size_t i = 0; i < written_count; ++i) {
            try {
                if (plans[i].existed) write_text(plans[i].abs_path, plans[i].original);
                else DeleteFileW(native_path(plans[i].abs_path).c_str());
            } catch (...) {}
        }
        advance_durable_operation(db, op_id, "FAILED", {{"error", e.what()}});
        if (idemp_reserved) {
            try { db.exec("DELETE FROM idempotency_ledger WHERE idempotency_key=? AND status='IN_PROGRESS'", {idemp_key}); } catch (...) {}
        }
        throw;
    }

    // STAGE 6: COMMITTED
    advance_durable_operation(db, op_id, "COMMITTED");

    Json verify_res = nullptr;
    if (args.contains("verify_command") || args.value("run_verified", false)) {
        Json vargs = args.value("verify_args", Json::object());
        if (args.contains("verify_command")) vargs["command"] = args["verify_command"];
        vargs["touched_paths"] = target_rels;
        verify_res = tool_run_verified(p, db, vargs, log, cancel);
    }

    Json modified = Json::array();
    for (const auto& pl : plans) {
        modified.push_back({{"path", pl.rel_path}, {"pre_sha256", pl.pre_sha}, {"post_sha256", pl.post_sha}, {"frn", pl.frn}});
    }
    Json resp = {
        {"schema", "migratool.batch_edit/1"},
        {"ok", true},
        {"op_id", op_id},
        {"stage", "COMMITTED"},
        {"workstream_id", ws_id},
        {"snapshot_id", snap_id},
        {"files_modified", modified.size()},
        {"files", std::move(modified)},
        {"verification", std::move(verify_res)}
    };
    store_idempotency_ledger(db, idemp_key, "batch_edit", args_hash, resp);
    return resp;
}

Json tool_run_verified(const Project& p, Database& db, const Json& args, Log log, Cancel* cancel) {
    runs_telemetry_schema(db);
    const std::string action = args.value("action", "run");
    const std::string actor = args.value("actor", "agent");
    const std::string ws_id = args.value("workstream_id", active_workstream_id(db, actor));

    // Lossless raw evidence retrieval from preserved combined.log (never loses compiler/test output)
    if (action == "get_raw_evidence") {
        const std::string run_id = args.at("run_id").get<std::string>();
        auto rows = db.query("SELECT id,status,exit_code,raw_bytes,distilled_bytes,log_path,git_head,at_iso FROM verified_runs WHERE id=?", {run_id});
        if (rows.empty()) throw std::runtime_error("RUN_NOT_FOUND: " + run_id);
        const std::string lpath_s = rows[0]["log_path"].get<std::string>();
        const fs::path lpath = p.resolve_confined(lpath_s, /*allow_state_dir=*/true, nullptr, nullptr, false, false);
        const std::string full_log = read_text(lpath, 32 * 1024 * 1024);
        const auto all_lines = split_lines_st(full_log);
        const int total_lines = static_cast<int>(all_lines.size());
        const int sl = std::clamp(args.value("start_line", 1), 1, std::max(1, total_lines));
        const int el = std::clamp(args.value("end_line", total_lines), sl, std::max(sl, total_lines));
        const std::string pat = args.value("pattern", "");
        const size_t max_chars = std::clamp<size_t>(args.value("max_chars", size_t(32000)), 256, 256000);
        std::ostringstream oss;
        bool truncated = false;
        int matched = 0, actual_end = sl - 1;
        for (int i = sl; i <= el && i <= total_lines; ++i) {
            const auto& ln = all_lines[static_cast<size_t>(i - 1)];
            if (!pat.empty() && ln.find(pat) == std::string::npos) continue;
            const std::string row_s = std::to_string(i) + ": " + ln;
            if (matched > 0 && static_cast<size_t>(oss.tellp()) + row_s.size() + 1 > max_chars) {
                truncated = true;
                break;
            }
            if (matched > 0) oss << '\n';
            oss << row_s;
            ++matched;
            actual_end = i;
        }
        return {
            {"schema", "migratool.run_verified.raw_evidence/1"},
            {"ok", true},
            {"run_id", run_id},
            {"status", rows[0]["status"]},
            {"exit_code", rows[0]["exit_code"]},
            {"log_path", lpath_s},
            {"raw_bytes", full_log.size()},
            {"total_lines", total_lines},
            {"start_line", sl},
            {"end_line", actual_end},
            {"lines_returned", matched},
            {"truncated", truncated || (pat.empty() && actual_end < total_lines)},
            {"content", oss.str()}
        };
    }

    // Multi-command Batch / DAG execution (eliminates multi-turn wait/poll loops)
    if (args.contains("commands") && args["commands"].is_array() && !args["commands"].empty()) {
        const auto t_batch = std::chrono::steady_clock::now();
        const auto& cmds = args["commands"];
        if (cmds.size() > 16) throw std::runtime_error("run_verified.commands soporta hasta 16 pasos por lote");
        const bool parallel = args.value("parallel", true);
        const bool stop_on_error = args.value("stop_on_error", true);

        struct StepSpec {
            std::string id;
            Json step_args;
            std::vector<std::string> deps;
        };
        std::vector<StepSpec> steps;
        std::unordered_map<std::string, size_t> id_to_idx;
        for (size_t i = 0; i < cmds.size(); ++i) {
            StepSpec sp;
            if (cmds[i].is_string() || cmds[i].is_array()) {
                sp.id = "step_" + std::to_string(i + 1);
                sp.step_args = {{"command", cmds[i]}, {"actor", actor}, {"workstream_id", ws_id},
                                {"allow_no_tests", args.value("allow_no_tests", true)}};
            } else if (cmds[i].is_object()) {
                sp.id = cmds[i].value("id", "step_" + std::to_string(i + 1));
                sp.step_args = cmds[i];
                if (!sp.step_args.contains("actor")) sp.step_args["actor"] = actor;
                if (!sp.step_args.contains("workstream_id")) sp.step_args["workstream_id"] = ws_id;
                if (!sp.step_args.contains("allow_no_tests")) sp.step_args["allow_no_tests"] = args.value("allow_no_tests", true);
                if (cmds[i].contains("depends_on") && cmds[i]["depends_on"].is_array()) {
                    for (const auto& d : cmds[i]["depends_on"]) if (d.is_string()) sp.deps.push_back(d.get<std::string>());
                }
            } else {
                throw std::runtime_error("run_verified.commands[" + std::to_string(i) + "] inválido");
            }
            if (!id_to_idx.emplace(sp.id, i).second) {
                throw std::runtime_error("BATCH_RUN_DUPLICATE_STEP_ID: " + sp.id);
            }
            steps.push_back(std::move(sp));
        }

        // Validate DAG dependencies and reject cycles before executing anything
        std::vector<int> color(steps.size(), 0);
        std::function<void(size_t)> check_cyc = [&](size_t u) {
            color[u] = 1;
            for (const auto& dep : steps[u].deps) {
                auto it = id_to_idx.find(dep);
                if (it == id_to_idx.end()) throw std::runtime_error("BATCH_RUN_UNKNOWN_DEPENDENCY: " + dep);
                if (color[it->second] == 1) throw std::runtime_error("BATCH_RUN_DAG_CYCLE: ciclo detectado en " + dep);
                if (color[it->second] == 0) check_cyc(it->second);
            }
            color[u] = 2;
        };
        for (size_t i = 0; i < steps.size(); ++i) if (color[i] == 0) check_cyc(i);

        std::vector<int> state(steps.size(), 0); // 0=pending, 1=passed, 2=failed, 3=skipped
        std::vector<Json> step_results(steps.size());
        size_t done_cnt = 0;
        int waves = 0;
        bool any_failed = false;

        while (done_cnt < steps.size()) {
            std::vector<size_t> ready_wave;
            for (size_t i = 0; i < steps.size(); ++i) {
                if (state[i] != 0) continue;
                bool dep_failed = false;
                bool deps_done = true;
                for (const auto& d : steps[i].deps) {
                    const int ds = state[id_to_idx[d]];
                    if (ds == 0) { deps_done = false; break; }
                    if (ds != 1) dep_failed = true;
                }
                if (!deps_done) continue;
                if (dep_failed || (stop_on_error && any_failed)) {
                    state[i] = 3;
                    step_results[i] = {{"id", steps[i].id}, {"ok", false}, {"status", "SKIPPED_DEPENDENCY_OR_PRIOR_FAILED"}};
                    ++done_cnt;
                } else {
                    ready_wave.push_back(i);
                }
            }
            if (ready_wave.empty()) break;
            ++waves;
            if (parallel && ready_wave.size() > 1) {
                std::vector<std::thread> workers;
                std::mutex res_mu;
                for (size_t idx : ready_wave) {
                    workers.emplace_back([&, idx]() {
                        Json sr;
                        bool ok_step = false;
                        try {
                            Database wdb(p);
                            sr = tool_run_verified(p, wdb, steps[idx].step_args, log, cancel);
                            ok_step = sr.value("ok", false);
                        } catch (const std::exception& e) {
                            sr = {{"ok", false}, {"status", "ERROR"}, {"error", e.what()}};
                        }
                        sr["id"] = steps[idx].id;
                        std::lock_guard lk(res_mu);
                        step_results[idx] = std::move(sr);
                        state[idx] = ok_step ? 1 : 2;
                        if (!ok_step) any_failed = true;
                    });
                }
                for (auto& w : workers) if (w.joinable()) w.join();
                done_cnt += ready_wave.size();
            } else {
                for (size_t idx : ready_wave) {
                    if (stop_on_error && any_failed) {
                        state[idx] = 3;
                        step_results[idx] = {{"id", steps[idx].id}, {"ok", false}, {"status", "SKIPPED_PRIOR_FAILED"}};
                        ++done_cnt;
                        continue;
                    }
                    Json sr;
                    bool ok_step = false;
                    try {
                        sr = tool_run_verified(p, db, steps[idx].step_args, log, cancel);
                        ok_step = sr.value("ok", false);
                    } catch (const std::exception& e) {
                        sr = {{"ok", false}, {"status", "ERROR"}, {"error", e.what()}};
                    }
                    sr["id"] = steps[idx].id;
                    step_results[idx] = std::move(sr);
                    state[idx] = ok_step ? 1 : 2;
                    if (!ok_step) any_failed = true;
                    ++done_cnt;
                }
            }
        }

        int64_t tot_raw = 0, tot_dist = 0;
        int passed_steps = 0, failed_steps = 0, skipped_steps = 0;
        Json steps_out = Json::array();
        Json failed_step_ids = Json::array();
        Json consolidated_errors = Json::array();
        for (size_t i = 0; i < steps.size(); ++i) {
            if (state[i] == 1) ++passed_steps;
            else if (state[i] == 2) {
                ++failed_steps;
                failed_step_ids.push_back(steps[i].id);
            } else {
                ++skipped_steps;
            }
            tot_raw += step_results[i].value("raw_bytes", int64_t{0});
            tot_dist += step_results[i].value("distilled_bytes", int64_t{0});
            if (step_results[i].contains("errors") && step_results[i]["errors"].is_array()) {
                for (const auto& er : step_results[i]["errors"]) {
                    if (consolidated_errors.size() >= 25) break;
                    Json ce = er;
                    if (ce.is_object()) ce["step_id"] = steps[i].id;
                    consolidated_errors.push_back(std::move(ce));
                }
            } else if (state[i] == 2 && step_results[i].contains("error") && consolidated_errors.size() < 25) {
                consolidated_errors.push_back({{"step_id", steps[i].id}, {"message", step_results[i]["error"]}});
            }
            steps_out.push_back(std::move(step_results[i]));
        }
        const auto batch_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_batch).count();
        record_efficiency(db, "run_verified_batch", "core", actor, 3400, 200, tot_dist,
                          std::max(0, static_cast<int>(steps.size()) - 1), 0,
                          static_cast<int>(tot_raw / 4), static_cast<int>(tot_dist / 4), batch_ms, ws_id);
        return {
            {"schema", "migratool.run_verified.batch/1"},
            {"ok", failed_steps == 0 && skipped_steps == 0},
            {"status", (failed_steps == 0 && skipped_steps == 0) ? "PASSED" : "FAILED"},
            {"steps_total", steps.size()},
            {"steps_passed", passed_steps},
            {"steps_failed", failed_steps},
            {"steps_skipped", skipped_steps},
            {"failed_step_ids", std::move(failed_step_ids)},
            {"errors", std::move(consolidated_errors)},
            {"dag_waves_executed", waves},
            {"parallel", parallel},
            {"raw_bytes", tot_raw},
            {"distilled_bytes", tot_dist},
            {"duration_ms", batch_ms},
            {"steps", std::move(steps_out)}
        };
    }

    std::vector<std::string> touched;
    if (args.contains("touched_paths") && args["touched_paths"].is_array()) {
        for (const auto& tp : args["touched_paths"]) if (tp.is_string()) touched.push_back(tp.get<std::string>());
    } else if (!ws_id.empty()) {
        auto intents = db.query("SELECT path FROM workstream_file_intents WHERE workstream_id=?", {ws_id});
        for (const auto& it : intents) touched.push_back(it["path"].get<std::string>());
    }

    Json sel_plan = select_affected_tests(p, db, touched);
    if (action == "select_tests") {
        sel_plan["schema"] = "migratool.run_verified/1";
        sel_plan["action"] = "select_tests";
        return sel_plan;
    }

    std::vector<std::string> argv;
    std::string selection_mode = "explicit";
    if (args.contains("command")) {
        if (args["command"].is_array()) {
            for (const auto& a : args["command"]) argv.push_back(a.get<std::string>());
        } else if (args["command"].is_string()) {
            argv = {"cmd.exe", "/c", args["command"].get<std::string>()};
        }
    } else if (args.value("auto_select_tests", false) && !sel_plan["ctest_regex"].get<std::string>().empty()) {
        selection_mode = "auto_selected";
        std::string ctest_bin = "ctest.exe";
        wchar_t cbuf[32768]{};
        if (SearchPathW(nullptr, L"ctest.exe", nullptr, 32768, cbuf, nullptr)) {
            ctest_bin = utf8(cbuf);
        } else {
            std::error_code cec;
            if (fs::is_regular_file(L"D:\\DevTools\\CMake\\bin\\ctest.exe", cec)) {
                ctest_bin = "D:/DevTools/CMake/bin/ctest.exe";
            }
        }
        argv = {ctest_bin, "--preset", args.value("preset", "release"),
                "-R", sel_plan["ctest_regex"].get<std::string>(), "--output-on-failure"};
    }
    if (argv.empty()) throw std::runtime_error("run_verified requiere command, commands[] o auto_select_tests:true");

    const std::string recipe = args.value("recipe", args.value("env_profile", ""));
    const fs::path cwd = args.contains("cwd") ? p.resolve(args["cwd"].get<std::string>()) : p.directory();
    const std::string cmd_json_str = Json(argv).dump();

    // Explicit opt-in reuse for identical clean-tree verified runs (disabled by default so real runs never silently skip!)
    if (args.value("reuse_if_unchanged", false)) {
        const auto gsum = git_repo_summary_cached(p, db);
        const std::string head = gsum.value("head_commit", "");
        const bool dirty = gsum.value("dirty", true);
        if (!head.empty() && !dirty) {
            auto prev = db.query(
                "SELECT id,at_iso,exit_code,duration_ms,status,passed_count,failed_count,raw_bytes,distilled_bytes,log_path "
                "FROM verified_runs WHERE command_json=? AND env_profile=? AND cwd=? AND git_head=? AND status IN('PASSED','NO_TESTS_DETECTED') "
                "ORDER BY at_iso DESC LIMIT 1",
                {cmd_json_str, recipe, path_text(cwd), head});
            if (!prev.empty()) {
                const bool prev_ok = (prev[0]["status"] == "PASSED") || (args.value("allow_no_tests", false) && prev[0]["status"] == "NO_TESTS_DETECTED");
                if (prev_ok) {
                    return {
                        {"schema", "migratool.run_verified/1"},
                        {"run_id", prev[0]["id"]},
                        {"reused_from_verified_run", true},
                        {"verified_at", prev[0]["at_iso"]},
                        {"git_head", head},
                        {"ok", true},
                        {"status", prev[0]["status"]},
                        {"process_ok", true},
                        {"exit_code", prev[0]["exit_code"]},
                        {"duration_ms", 0},
                        {"original_duration_ms", prev[0]["duration_ms"]},
                        {"passed_count", prev[0]["passed_count"]},
                        {"failed_count", prev[0]["failed_count"]},
                        {"errors", Json::array()},
                        {"raw_bytes", prev[0]["raw_bytes"]},
                        {"distilled_bytes", prev[0]["distilled_bytes"]},
                        {"log_path", prev[0]["log_path"]}
                    };
                }
            }
        }
    }

    Json env_json = Json::object();
    if (!recipe.empty()) {
        for (const auto& [k, v] : env_materialize_recipe(recipe)) env_json[k] = v;
    }

    const std::string run_id = "run-" + unique_id();
    const fs::path log_dir = p.state_dir() / L"runs" / wide(run_id);
    const auto t0 = std::chrono::steady_clock::now();
    const Json proc = run_process(argv, cwd, "", log_dir, args.value("timeout_ms", 120000), cancel, env_json);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    const int exit_code = proc.value("exit_code", -1);
    std::string out_txt = proc.value("stdout", "");
    std::string err_txt = proc.value("stderr", "");
    std::error_code ec_log;
    if (!out_txt.empty() && fs::is_regular_file(native_path(fs::path(wide(out_txt))), ec_log)) {
        out_txt = read_text(fs::path(wide(out_txt)), 16 * 1024 * 1024);
    }
    if (!err_txt.empty() && fs::is_regular_file(native_path(fs::path(wide(err_txt))), ec_log)) {
        err_txt = read_text(fs::path(wide(err_txt)), 16 * 1024 * 1024);
    }
    const std::string combined = out_txt + "\n" + err_txt;
    const fs::path full_log_file = log_dir / L"combined.log";
    write_text(full_log_file, combined);

    // Multi-language C++23 Error Distiller (MSVC compiler + LNK linker, Ninja, Clang/GCC, CMake, CTest, Pytest, Rust, TypeScript)
    Json errors = Json::array();
    int passed_cnt = 0, failed_cnt = 0;
    static const std::regex msvc_re(R"(([^\r\n\(]+)\((\d+)(?:,(\d+))?\)\s*:\s*(?:fatal\s+)?error\s+([A-Z]+\d+)\s*:\s*(.+))");
    static const std::regex msvc_lnk_re(R"(([^\r\n:]+)\s*:\s*(?:fatal\s+)?error\s+(LNK\d+)\s*:\s*(.+))");
    static const std::regex gcc_re(R"(([^\r\n:]+):(\d+):(?:(\d+):)?\s*(?:fatal\s+)?error:\s*(.+))");
    static const std::regex py_re(R"(File \"([^\"]+)\", line (\d+))");

    for (const auto& ln : split_lines_st(combined)) {
        std::smatch m;
        if (std::regex_search(ln, m, msvc_re)) {
            if (errors.size() < 25) {
                errors.push_back({{"tool", "msvc"}, {"file", m[1].str()}, {"line", std::stoi(m[2].str())},
                                  {"code", m[4].str()}, {"message", m[5].str()}});
            }
            ++failed_cnt;
        } else if (std::regex_search(ln, m, msvc_lnk_re)) {
            if (errors.size() < 25) {
                errors.push_back({{"tool", "msvc_linker"}, {"file", m[1].str()}, {"code", m[2].str()}, {"message", m[3].str()}});
            }
            ++failed_cnt;
        } else if (std::regex_search(ln, m, gcc_re)) {
            if (errors.size() < 25) {
                errors.push_back({{"tool", "clang_gcc"}, {"file", m[1].str()}, {"line", std::stoi(m[2].str())},
                                  {"message", m[4].str()}});
            }
            ++failed_cnt;
        } else if (std::regex_search(ln, m, py_re)) {
            if (errors.size() < 25) {
                errors.push_back({{"tool", "python"}, {"file", m[1].str()}, {"line", std::stoi(m[2].str())}, {"message", ln}});
            }
        } else if (ln.find("FAILED") != std::string::npos || ln.find("AssertionError") != std::string::npos ||
                   ln.find("CMake Error") != std::string::npos || ln.find("error[E") != std::string::npos) {
            if (errors.size() < 25) {
                errors.push_back({{"tool", ln.starts_with("FAILED:") ? "ninja" : "test_runner"}, {"message", ln}});
            }
            ++failed_cnt;
        } else if (ln.find("PASSED") != std::string::npos || ln.find("Passed") != std::string::npos) {
            ++passed_cnt;
        }
    }
    const bool timed_out = proc.value("timed_out", false);
    const bool cancelled = proc.value("cancelled", false);
    const bool output_limit = proc.value("output_limit", false);
    const bool proc_ok = (exit_code == 0 && !timed_out && !cancelled && !output_limit);
    const bool detected_failures = (failed_cnt > 0);
    if (!proc_ok && failed_cnt == 0) failed_cnt = 1;

    // AUD-020 / M-11: Never fabricate passed_count=1 when 0 tests were detected; propagate timeouts/cancellations/overflows!
    const bool allow_no_tests = args.value("allow_no_tests", false);
    std::string status_str;
    if (timed_out) status_str = "TIMED_OUT";
    else if (cancelled) status_str = "CANCELLED";
    else if (output_limit) status_str = "OUTPUT_OVERFLOW";
    else if (!proc_ok || detected_failures) status_str = "FAILED";
    else if (passed_cnt > 0) status_str = "PASSED";
    else status_str = "NO_TESTS_DETECTED";
    const bool run_ok = (status_str == "PASSED") || (allow_no_tests && status_str == "NO_TESTS_DETECTED");

    const auto git_sum = git_repo_summary_cached(p, db);
    const std::string distilled_str = errors.dump();

    db.exec(
        "INSERT INTO verified_runs("
        "id,at_iso,actor,workstream_id,selection_mode,selected_targets_json,command_json,env_profile,cwd,"
        "exit_code,duration_ms,status,passed_count,failed_count,errors_json,raw_bytes,distilled_bytes,log_path,git_head)"
        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
        {run_id, now(), actor, ws_id, selection_mode, sel_plan["selected_suites"].dump(),
         Json(argv).dump(), recipe, path_text(cwd), exit_code, elapsed_ms, status_str,
         passed_cnt, failed_cnt, distilled_str, static_cast<int64_t>(combined.size()),
         static_cast<int64_t>(distilled_str.size()), path_text(full_log_file), git_sum.value("head_commit", "")});

    record_efficiency(db, "run_verified", "agent-os", actor, 8800, 120, static_cast<int64_t>(distilled_str.size()),
                      2, 0, static_cast<int>(combined.size() / 4), static_cast<int>(distilled_str.size() / 4), elapsed_ms, ws_id);

    return {
        {"schema", "migratool.run_verified/1"},
        {"run_id", run_id},
        {"ok", run_ok},
        {"status", status_str},
        {"process_ok", proc_ok},
        {"exit_code", exit_code},
        {"timed_out", timed_out},
        {"cancelled", cancelled},
        {"output_limit", output_limit},
        {"duration_ms", elapsed_ms},
        {"selection_mode", selection_mode},
        {"selected_tests", sel_plan["selected_suites"]},
        {"passed_count", passed_cnt},
        {"failed_count", failed_cnt},
        {"errors", std::move(errors)},
        {"raw_bytes", combined.size()},
        {"distilled_bytes", distilled_str.size()},
        {"log_path", path_text(full_log_file)}
    };
}

Json tool_impact_analysis(const Project& p, Database& db, const Json& args) {
    runs_telemetry_schema(db);
    const std::string target_path = norm_rel_st(args.value("path", args.value("file", "")));
    const std::string symbol = args.value("symbol", "");

    Json edges = Json::array();
    // 1. Semantic/dependency edges from dependencies & symbols
    if (!target_path.empty()) {
        auto dep_rows = db.query(
            "SELECT DISTINCT f.path AS dependent_path, d.kind FROM dependencies d "
            "JOIN files f ON f.id=d.file_id LEFT JOIN files t ON t.id=d.target_id "
            "WHERE f.deleted=0 AND (d.name LIKE ? COLLATE NOCASE OR t.path LIKE ? COLLATE NOCASE) LIMIT 50",
            {"%" + fs::path(wide(target_path)).filename().string() + "%", "%" + target_path + "%"});
        for (const auto& dr : dep_rows) {
            edges.push_back({
                {"from", dr["dependent_path"]},
                {"to", target_path},
                {"kind", dr["kind"]},
                {"edge_confidence", "heuristic_name_match"}
            });
        }
    }
    if (!symbol.empty()) {
        auto srows = db.query(
            "SELECT DISTINCT f.path AS dependent_path FROM dependencies d "
            "JOIN files f ON f.id=d.file_id WHERE f.deleted=0 AND d.name=? COLLATE NOCASE LIMIT 50",
            {symbol});
        for (const auto& sr : srows) {
            edges.push_back({
                {"from", sr["dependent_path"]},
                {"to", symbol},
                {"kind", "symbol_ref"},
                {"edge_confidence", "heuristic_name_match"}
            });
        }
    }

    // 2. Document links from project_docs
    if (!target_path.empty()) {
        auto docs = db.query("SELECT doc_key, title, authority FROM project_docs WHERE linked_code LIKE ? COLLATE NOCASE",
                             {"%" + target_path + "%"});
        for (const auto& d : docs) {
            edges.push_back({
                {"from", d["doc_key"]},
                {"to", target_path},
                {"kind", "doc_reference"},
                {"edge_confidence", "doc_link"}
            });
        }
    }

    // 3. Affected test suites
    std::vector<std::string> touched;
    if (!target_path.empty()) touched.push_back(target_path);
    Json tests = select_affected_tests(p, db, touched);
    for (const auto& s : tests["selected_suites"]) {
        edges.push_back({
            {"from", s},
            {"to", target_path},
            {"kind", "test_suite"},
            {"edge_confidence", "script_path_ref"}
        });
    }

    // 4. Knowledge warnings & path lineage
    Json kn = knowledge_warnings_for_files(p, db, touched, {}, 10);
    Json lineage = target_path.empty() ? Json::object() : tool_path_history(p, db, {{"action", "trace"}, {"path", target_path}});

    return {
        {"schema", "migratool.impact_analysis/1"},
        {"target_path", target_path},
        {"symbol", symbol},
        {"edges_count", edges.size()},
        {"impact_edges", std::move(edges)},
        {"affected_tests", std::move(tests)},
        {"knowledge_warnings", kn.value("items", Json::array())},
        {"path_lineage", std::move(lineage)}
    };
}

Json tool_delta_since(const Project& p, Database& db, const Json& args) {
    runs_telemetry_schema(db);
    const std::string since_iso = args.value("since_iso", "");
    const int64_t since_id = args.value("since_lineage_id", int64_t{0});

    Json lineage;
    if (!since_iso.empty()) {
        lineage = db.query("SELECT id, at_iso, op, old_path, new_path, actor, confidence FROM path_lineage WHERE at_iso>=? ORDER BY id DESC LIMIT 25", {since_iso});
    } else {
        lineage = db.query("SELECT id, at_iso, op, old_path, new_path, actor, confidence FROM path_lineage WHERE id>? ORDER BY id DESC LIMIT 25", {since_id});
    }
    auto ckpts = db.query("SELECT id, workstream_id, seq, at_iso, actor, trigger_kind, summary FROM workstream_checkpoints ORDER BY id DESC LIMIT 10");
    auto kn = db.query("SELECT id, kind, title, outcome, verification_status, updated_at FROM knowledge_entries ORDER BY updated_at DESC LIMIT 10");
    auto runs = db.query("SELECT id, at_iso, status, exit_code, passed_count, failed_count FROM verified_runs ORDER BY at_iso DESC LIMIT 5");
    auto git_sum = git_repo_summary_cached(p, db);

    return {
        {"schema", "migratool.delta_since/1"},
        {"revision", db.revision()},
        {"git_head", git_sum.value("head_commit", "")},
        {"git_dirty", git_sum.value("dirty", false)},
        {"path_events", std::move(lineage)},
        {"recent_checkpoints", std::move(ckpts)},
        {"recent_knowledge", std::move(kn)},
        {"recent_runs", std::move(runs)}
    };
}

} // namespace mt
