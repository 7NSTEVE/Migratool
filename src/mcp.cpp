#include "migratool/gateway.hpp"
#include "migratool/scale.hpp"
#include "migratool/live.hpp"
#include "migratool/workspace_registry.hpp"
#include "migratool/lsp_client.hpp"
#include "migratool/env_registry.hpp"
#include "migratool/session_telemetry.hpp"
#include "migratool/visual_audit.hpp"
#include <atomic>
#include <condition_variable>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

namespace mt {
namespace {

bool is_read_only_mcp_tool(const std::string& name, const Json& args) {
    static const std::set<std::string> ro_tools = {
        "explore_tree", "find_files", "changes_feed", "search_pattern", "read_file",
        "verify_archive_vs_dir", "inspect_workspace_topology", "organize_verify",
        "query", "session_bootstrap", "migration_status", "project_context",
        "project_diagnostics", "next_tasks", "evidence_report", "history",
        "changes_since", "statistics", "connections", "get_task_context",
        "query_workspace", "job_status",
        "get_diagnostics", "find_implementations", "find_declaration",
        "delta_since", "repo_map", "impact_analysis", "path_history", "git_intel",
        "project_resume", "discover_replicas", "project_health"
    };
    if (ro_tools.contains(name)) return true;
    if (name == "read_bundle") {
        // read_bundle only writes when session_id/dedup_session caches snapshots into SQLite
        return !args.contains("session_id") && !args.value("dedup_session", false);
    }
    if (name == "storage_audit") {
        return !args.value("execute", false);
    }
    if (name == "worktree_inventory") {
        std::string act = args.value("action", args.value("op", "list"));
        return act == "list" || act == "get" || act == "audit" || act == "summary";
    }
    if (name == "build_canonical") {
        std::string act = args.value("action", args.value("op", "list"));
        return act == "list" || act == "get" || act == "verify";
    }
    if (name == "code_audit") {
        std::string act = args.value("action", args.value("op", "summary"));
        return act == "status" || act == "summary" || act == "file_report" || act == "search" || act == "verify_claim" || act == "gate_check";
    }
    if (name == "session_audit") {
        std::string act = args.value("action", args.value("op", "analyze"));
        if (act == "discover") return !args.value("analyze", false);
        return act == "list" || act == "summary" || act == "audit_instructions" || act == "compare" || act == "host_readiness";
    }
    if (name == "visual_audit") {
        return !args.contains("contact_sheet_out");
    }
    if (name == "env_tools") {
        std::string act = args.value("action", args.value("op", "summary"));
        return act == "summary" || act == "query" || act == "doctor" || act == "export_md";
    }
    if (name == "docs_hub") {
        std::string act = args.value("action", args.value("op", "list"));
        return act != "index" && act != "link";
    }
    if (name == "knowledge") {
        std::string act = args.value("action", args.value("op", "list"));
        return act == "list" || act == "search" || act == "get" || act == "for_files" || act == "warnings";
    }
    if (name == "workstream") {
        // AUD-040 / M-15: workstream(list) runs reconciliation writes; only inbox & snapshot_diff are strictly read-only!
        std::string act = args.value("action", args.value("op", "status"));
        return act == "inbox" || act == "snapshot_diff";
    }
    if (name == "run_verified") {
        std::string act = args.value("action", "run");
        return act == "select_tests" || act == "get_raw_evidence";
    }
    if (name == "find_duplicates") {
        // Read-only only when persist_cache is disabled; default writes to fs_hashes
        return !args.value("persist_cache", true);
    }
    if (name == "list_workspaces") {
        return args.value("action", "list") != "prune" || args.value("dry_run", false);
    }
    if (name == "memory") {
        std::string act = args.value("action", args.value("op", "list"));
        return act == "list" || act == "read" || act == "search";
    }
    if (name == "project_settings") {
        return args.value("action", "get") == "get";
    }
    if (name == "housekeep") {
        std::string act = args.value("action", "status");
        return act == "status" || act == "inspect" || act == "health" || args.value("dry_run", false);
    }
    return false;
}

} // namespace

int mcp_server(const Project& initial_project) {
    return mcp_server(std::optional<Project>(initial_project), "full", false, false);
}

namespace {

std::string extract_mcp_init_root_uri(const Json& params) {
    if (params.contains("workspaceFolders") && params["workspaceFolders"].is_array() && !params["workspaceFolders"].empty()) {
        const auto& wf0 = params["workspaceFolders"][0];
        if (wf0.is_object()) {
            if (wf0.contains("uri") && wf0["uri"].is_string() && !wf0["uri"].get<std::string>().empty())
                return wf0["uri"].get<std::string>();
            if (wf0.contains("path") && wf0["path"].is_string() && !wf0["path"].get<std::string>().empty())
                return wf0["path"].get<std::string>();
        }
    }
    if (params.contains("rootUri") && params["rootUri"].is_string() && !params["rootUri"].get<std::string>().empty())
        return params["rootUri"].get<std::string>();
    if (params.contains("rootPath") && params["rootPath"].is_string() && !params["rootPath"].get<std::string>().empty())
        return params["rootPath"].get<std::string>();
    return {};
}

std::string extract_target_path_hint(const Json& arguments) {
    if (!arguments.is_object()) return {};
    for (const char* k : {"cwd", "workspace_dir", "worktree_path", "path", "file_path", "Path", "TargetFile", "module_or_path"}) {
        if (arguments.contains(k) && arguments[k].is_string()) {
            const std::string& s = arguments[k].get_ref<const std::string&>();
            if (!s.empty() && fs::path(wide(s)).is_absolute()) return s;
        }
    }
    for (const char* ak : {"items", "paths", "files", "edits"}) {
        if (arguments.contains(ak) && arguments[ak].is_array() && !arguments[ak].empty()) {
            const auto& first = arguments[ak][0];
            if (first.is_string()) {
                const std::string& s = first.get_ref<const std::string&>();
                if (!s.empty() && fs::path(wide(s)).is_absolute()) return s;
            } else if (first.is_object()) {
                for (const char* pk : {"path", "file_path", "Path", "TargetFile", "file"}) {
                    if (first.contains(pk) && first[pk].is_string()) {
                        const std::string& s = first[pk].get_ref<const std::string&>();
                        if (!s.empty() && fs::path(wide(s)).is_absolute()) return s;
                    }
                }
            }
        }
    }
    return {};
}

} // namespace

int mcp_server(const std::optional<Project>& initial_project, const std::string& profile, bool compact_wire, bool auto_cwd) {
    if (!compact_wire) {
        wchar_t cw_buf[16]{};
        if (GetEnvironmentVariableW(L"MIGRATOOL_MCP_COMPACT_WIRE", cw_buf, 16) > 0 && wcscmp(cw_buf, L"1") == 0) {
            compact_wire = true;
        }
    }
    if (!auto_cwd) {
        wchar_t ac_buf[16]{};
        if (GetEnvironmentVariableW(L"MIGRATOOL_MCP_AUTO_CWD", ac_buf, 16) > 0 && wcscmp(ac_buf, L"1") == 0) {
            auto_cwd = true;
        }
    }
    // MCP stdio: negociación explícita + modo projectless opcional + auto-binding seguro + pool concurrente WAL (hasta 4 simultáneas).
    const std::set<std::string> supported = {"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
    std::mutex output_mutex, state_mutex;
    std::condition_variable state_cv;
    bool initialized = false, ready = false;
    std::string client = "unknown", protocol = "2025-11-25", connection = unique_id();
    fs::path active_project_file = initial_project ? initial_project->file : fs::path{};
    if (active_project_file.empty() && auto_cwd) {
        try {
            active_project_file = resolve_project_selector_or_dir(path_text(fs::current_path()), true, false);
        } catch (...) {}
    }
    std::unique_ptr<IndexWatcher> watcher;

    struct ActiveOp {
        std::shared_ptr<Cancel> cancel;
        bool is_write = false;
        std::thread worker;
        ~ActiveOp() {
            if (worker.joinable()) {
                if (worker.get_id() == std::this_thread::get_id()) worker.detach();
                else worker.join();
            }
        }
    };
    std::map<std::string, std::shared_ptr<ActiveOp>> in_flight;
    int active_reads = 0;
    bool active_write = false;
    std::vector<std::thread> finished_threads;

    auto id_key = [](const Json& id) { return id.dump(); };
    auto join_finished = [&]() {
        std::vector<std::thread> to_join;
        {
            std::lock_guard lk(state_mutex);
            to_join.swap(finished_threads);
        }
        for (auto& t : to_join) if (t.joinable()) t.join();
    };

    std::unique_ptr<Database> db;
    if (initial_project) {
        db = std::make_unique<Database>(*initial_project);
        db->exec("INSERT INTO connections(id,pid,client,opened)VALUES(?,?,?,?)",
                 {connection, GetCurrentProcessId(), client, now()});
    }
    auto send = [&](const Json& value) {
        std::lock_guard lock(output_mutex);
        std::cout << value.dump(-1, ' ', false, Json::error_handler_t::replace) << '\n' << std::flush;
    };
    auto error = [&](const Json& id, int code, const std::string& message) {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}});
    };
    auto response = [&](const Json& id, const Json& value) {
        send({{"jsonrpc", "2.0"}, {"id", id}, {"result", value}});
    };

    // AUD-015 / M-04: Bounded line reader (16 MiB cap enforced during reading, never unbounded allocation)
    constexpr size_t kMaxMcpLineBytes = 16 * 1024 * 1024;
    auto read_bounded_line = [&](std::string& out_line, bool& oversized) -> bool {
        out_line.clear();
        oversized = false;
        int ch = std::cin.get();
        if (ch == std::char_traits<char>::eof()) return false;
        while (ch != std::char_traits<char>::eof() && ch != '\n') {
            if (ch != '\r') {
                if (out_line.size() < kMaxMcpLineBytes) out_line.push_back(static_cast<char>(ch));
                else oversized = true;
            }
            ch = std::cin.get();
        }
        return true;
    };

    std::string line;
    bool oversized = false;
    while (read_bounded_line(line, oversized)) {
        join_finished();
        if (oversized) { error(nullptr, -32700, "Mensaje excede 16 MiB"); continue; }
        if (line.empty()) continue;
        Json request;
        try { request = Json::parse(line); } catch (...) { error(nullptr, -32700, "JSON inválido"); continue; }
        if (!request.is_object()) {
            error(nullptr, -32600, "Solicitud inválida: se esperaba objeto JSON");
            continue;
        }
        Json id = nullptr;
        const bool notification = !request.contains("id");
        if (!notification) {
            const auto& rid = request["id"];
            if (rid.is_string() || rid.is_number() || rid.is_null()) id = rid;
            else { error(nullptr, -32600, "Solicitud inválida: id debe ser string, number o null"); continue; }
        }
        if (!request.contains("jsonrpc") || !request["jsonrpc"].is_string() || request["jsonrpc"].get<std::string>() != "2.0" ||
            !request.contains("method") || !request["method"].is_string()) {
            error(id, -32600, "Solicitud inválida: jsonrpc='2.0' y method string requeridos");
            continue;
        }
        const std::string method = request["method"].get<std::string>();
        Json params = Json::object();
        if (request.contains("params")) {
            if (!request["params"].is_object()) {
                if (!notification) error(id, -32602, "params debe ser objeto JSON");
                continue;
            }
            params = request["params"];
        }
        try {
            if (method == "notifications/cancelled") {
                std::lock_guard lock(state_mutex);
                auto req_id = params.value("requestId", Json());
                if (auto it = in_flight.find(id_key(req_id)); it != in_flight.end()) {
                    it->second->cancel->requested = true;
                }
                continue;
            }
            if (method == "notifications/initialized") {
                if (initialized && !ready) {
                    ready = true;
                    if (!active_project_file.empty()) {
                        watcher = std::make_unique<IndexWatcher>(
                            Project::load(active_project_file), 900000,
                            [](const std::string& text) { std::cerr << text << '\n'; }, true);
                    }
                }
                continue;
            }
            if (notification) continue;
            if (method == "initialize") {
                if (initialized) { error(id, -32600, "Ya inicializado"); continue; }
                auto version = params.value("protocolVersion", "2025-11-25");
                if (!supported.contains(version)) version = "2025-11-25";
                initialized = true;
                protocol = version;
                client = params.value("clientInfo", Json::object()).value("name", "unknown");
                if (active_project_file.empty()) {
                    const std::string root_hint = extract_mcp_init_root_uri(params);
                    if (!root_hint.empty()) {
                        try {
                            active_project_file = resolve_project_selector_or_dir(root_hint, true, false);
                        } catch (...) {}
                    }
                }
                if (db) db->exec("UPDATE connections SET client=? WHERE id=?", {client, connection});
                const std::string ver_str = build_identity().value("version", "3.3.0");
                response(id, {
                    {"protocolVersion", version},
                    {"capabilities", {{"tools", {{"listChanged", false}}}}},
                    {"serverInfo", {{"name", "migratool"}, {"version", ver_str}}},
                    {"instructions",
                     "Migratool v" + ver_str + " — AI Agent Project OS, Multi-Agent Coordinator & Causal Telemetry Engine. "
                     "Flujo recomendado: agent_wake(include_working_set:true) -> repo_map / read_bundle(session_id, context_epoch, symbol, images) / search_pattern(patterns[]) -> batch_edit -> run_verified(commands[] / get_raw_evidence) -> code_audit -> session_audit(analyze/discover/compare). "
                     "Perfiles MCP: --profile core (12 herramientas, hasta 4000 bytes de esquema), --profile agent-os, --profile full; --compact-wire omite structuredContent duplicado; project acepta ruta de carpeta, .json o nombre de workspace. "
                     "env_tools, session_audit y visual_audit funcionan con o sin proyecto activo. Lecturas concurrentes WAL habilitadas (hasta 4 en paralelo)."}
                });
                continue;
            }
            if (method == "ping") { response(id, Json::object()); continue; }
            if (!initialized) { error(id, -32000, "Initialize requerido"); continue; }
            if (!ready) { error(id, -32000, "Falta notifications/initialized"); continue; }
            if (method == "tools/list") { response(id, {{"tools", agent_tools(profile)}}); continue; }
            if (method != "tools/call") { error(id, -32601, "Método no implementado: " + method); continue; }

            auto name = params.at("name").get<std::string>();
            bool known = false;
            for (const auto& tool : agent_tools("full")) if (tool["name"] == name) { known = true; break; }
            if (!known) { error(id, -32602, "Herramienta desconocida: " + name); continue; }

            auto arguments = params.value("arguments", Json::object());
            const bool is_ro = is_read_only_mcp_tool(name, arguments);

            auto op = std::make_shared<ActiveOp>();
            op->cancel = std::make_shared<Cancel>();
            op->is_write = !is_ro;
            const std::string key = id_key(id);
            fs::path default_project_snapshot;

            {
                std::unique_lock lock(state_mutex);
                if (in_flight.contains(key)) {
                    error(id, -32600, "DUPLICATE_REQUEST_ID: ya existe una operación activa con ese id");
                    continue;
                }
                if (!is_ro) {
                    if (active_write || active_reads > 0) {
                        state_cv.wait_for(lock, std::chrono::milliseconds(200),
                                          [&]() { return !active_write && active_reads == 0 && !in_flight.contains(key); });
                    }
                    if (in_flight.contains(key)) {
                        error(id, -32600, "DUPLICATE_REQUEST_ID: ya existe una operación activa con ese id");
                        continue;
                    }
                    if (active_write || active_reads > 0) {
                        error(id, -32000, "Otra operación de lectura o escritura está en curso; espere o cancele su requestId");
                        continue;
                    }
                } else {
                    if (active_write || active_reads >= 4) {
                        state_cv.wait_for(lock, std::chrono::milliseconds(200),
                                          [&]() { return !active_write && active_reads < 4 && !in_flight.contains(key); });
                    }
                    if (in_flight.contains(key)) {
                        error(id, -32600, "DUPLICATE_REQUEST_ID: ya existe una operación activa con ese id");
                        continue;
                    }
                    if (active_write) {
                        error(id, -32000, "Operación de escritura en curso; espere o cancele su requestId");
                        continue;
                    }
                    if (active_reads >= 4) {
                        error(id, -32000, "Máximo de 4 consultas de lectura concurrentes alcanzado; reintente");
                        continue;
                    }
                }
                if (is_ro) ++active_reads;
                else active_write = true;
                in_flight[key] = op;
                default_project_snapshot = active_project_file;

                // AUD-013 / M-03: Assign op->worker while still holding state_mutex (and roll back lane if std::thread throws!)
                try {
                    op->worker = std::thread([&, name, arguments, id, op, key, is_ro, default_project_snapshot]() {
                        std::unique_ptr<LiveSession> live;
                        auto token = op->cancel;
                        try {
                            Json result;
                            if (name == "activate_workspace") {
                                fs::path new_proj;
                                result = tool_activate_workspace(arguments, &new_proj,
                                                                 [](const std::string& m) { std::cerr << m << '\n'; }, token.get());
                                if (!new_proj.empty() && arguments.value("switch_active", true)) {
                                    std::lock_guard lk(state_mutex);
                                    active_project_file = new_proj;
                                    try {
                                        watcher = std::make_unique<IndexWatcher>(
                                            Project::load(active_project_file), 900000,
                                            [](const std::string& text) { std::cerr << text << '\n'; }, false);
                                    } catch (...) {}
                                }
                            } else if (name == "list_workspaces") {
                                result = tool_list_workspaces(arguments);
                            } else if (name == "query_workspace") {
                                result = tool_query_workspace(arguments, [](const std::string& m) { std::cerr << m << '\n'; }, token.get());
                            } else if (name == "env_tools" && default_project_snapshot.empty() && !arguments.contains("project")) {
                                result = tool_env_tools(std::nullopt, arguments);
                            } else if (name == "session_audit" && default_project_snapshot.empty() && !arguments.contains("project")) {
                                result = tool_session_audit(std::nullopt, nullptr, arguments, token.get());
                            } else if (name == "visual_audit" && default_project_snapshot.empty() && !arguments.contains("project")) {
                                result = tool_visual_audit(std::nullopt, nullptr, arguments, token.get());
                            } else {
                                fs::path selected = default_project_snapshot;
                                if (arguments.contains("project")) {
                                    if (!arguments["project"].is_string() || arguments["project"].get<std::string>().empty()) {
                                        throw std::runtime_error("project debe ser una ruta de carpeta, archivo .json o nombre de workspace registrado");
                                    }
                                    selected = resolve_project_selector_or_dir(arguments["project"].get<std::string>(), true, false);
                                    if (default_project_snapshot.empty() && !selected.empty()) {
                                        std::lock_guard lk(state_mutex);
                                        if (active_project_file.empty()) active_project_file = selected;
                                    }
                                }
                                if (selected.empty()) {
                                    const std::string target_hint = extract_target_path_hint(arguments);
                                    if (!target_hint.empty()) {
                                        try {
                                            selected = infer_project_from_target_path(target_hint, false);
                                            if (!selected.empty()) {
                                                std::lock_guard lk(state_mutex);
                                                if (active_project_file.empty()) active_project_file = selected;
                                            }
                                        } catch (...) {}
                                    }
                                }
                                if (selected.empty()) {
                                    throw std::runtime_error(
                                        "NO_ACTIVE_WORKSPACE: pase project:'<ruta_carpeta_o_json>' en esta llamada o ejecute activate_workspace({path:'<carpeta>'}).");
                                }
                                auto current = Project::load(selected);
                                auto request_args = arguments;
                                request_args.erase("project");
                                live = std::make_unique<LiveSession>(current, "MCP", name, request_args.value("actor", client));
                                result = agent_request(current, name, request_args,
                                                       [&live](const std::string& message) { std::cerr << message << '\n'; live->log(message); },
                                                       token.get());
                                live->finish(token->requested ? 1 : 0, result);
                            }

                            if (!token->requested) {
                                const auto payload = result.dump(-1, ' ', false, Json::error_handler_t::replace);
                                Json answer = {{"content", Json::array({{{"type", "text"}, {"text", payload}}})}, {"isError", false}};
                                if (!compact_wire && (protocol == "2025-06-18" || protocol == "2025-11-25")) answer["structuredContent"] = result;
                                response(id, answer);
                            }
                        } catch (const std::exception& e) {
                            try { if (live) live->finish(1, {{"error", e.what()}}); } catch (...) {}
                            try {
                                if (!token->requested) {
                                    // AUD-014: Always use error_handler_t::replace so non-UTF-8 Win32 error text never throws into std::terminate()!
                                    const std::string err_payload = Json{{"error", e.what()}}.dump(-1, ' ', false, Json::error_handler_t::replace);
                                    response(id, {{"content", Json::array({{{"type", "text"}, {"text", err_payload}}})}, {"isError", true}});
                                }
                            } catch (...) {}
                        } catch (...) {
                            try { if (live) live->finish(1, {{"error", "UNKNOWN_EXCEPTION"}}); } catch (...) {}
                            try {
                                if (!token->requested) {
                                    response(id, {{"content", Json::array({{{"type", "text"}, {"text", "{\"error\":\"UNKNOWN_EXCEPTION\"}"}}})}, {"isError", true}});
                                }
                            } catch (...) {}
                        }
                        try {
                            std::lock_guard lk(state_mutex);
                            if (is_ro) --active_reads;
                            else active_write = false;
                            if (op->worker.joinable()) {
                                finished_threads.push_back(std::move(op->worker));
                            }
                            if (auto it = in_flight.find(key); it != in_flight.end() && it->second == op) {
                                in_flight.erase(it);
                            }
                            state_cv.notify_all();
                        } catch (...) {}
                    });
                } catch (...) {
                    if (is_ro) --active_reads;
                    else active_write = false;
                    in_flight.erase(key);
                    state_cv.notify_all();
                    throw;
                }
            }
        } catch (const std::exception& e) {
            if (!notification) error(id, -32602, e.what());
        }
    }

    // Clean shutdown: cancel all in-flight tasks, join workers, stop watcher, terminate LSP child processes!
    std::vector<std::thread> remaining;
    {
        std::lock_guard lock(state_mutex);
        for (auto& [_, op] : in_flight) {
            op->cancel->requested = true;
            if (op->worker.joinable()) remaining.push_back(std::move(op->worker));
        }
        in_flight.clear();
        for (auto& t : finished_threads) remaining.push_back(std::move(t));
        finished_threads.clear();
    }
    for (auto& t : remaining) if (t.joinable()) t.join();
    watcher.reset();
    lsp_shutdown_all();
    if (db) db->exec("UPDATE connections SET closed=? WHERE id=?", {now(), connection});
    return 0;
}

} // namespace mt
