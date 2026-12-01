#include "migratool/session_telemetry.hpp"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mt {
namespace {

std::string lower_st_tel(std::string_view sv) {
    std::string out(sv);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string norm_path_tel(std::string p) {
    while (!p.empty() && (p.front() == ' ' || p.front() == '"' || p.front() == '\'')) p.erase(0, 1);
    while (!p.empty() && (p.back() == ' ' || p.back() == '"' || p.back() == '\'')) p.pop_back();
    std::replace(p.begin(), p.end(), '/', '\\');
    return lower_st_tel(p);
}

std::string ext_tel(const std::string& p) {
    if (p.empty()) return "(none)";
    const auto slash = p.find_last_of("\\/");
    const auto dot = p.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "(noext)";
    return lower_st_tel(p.substr(dot));
}

bool is_image_ext_tel(const std::string& e) {
    return e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".webp" || e == ".bmp" || e == ".gif";
}

double round2(double v) { return std::round(v * 100.0) / 100.0; }
double pct_val(double num, double den) { return den > 0.0 ? round2(100.0 * num / den) : 0.0; }

Json quantiles_json(std::vector<int64_t>& vals) {
    if (vals.empty()) {
        return {{"count", 0}, {"sum_bytes", 0}, {"p50", 0}, {"p90", 0}, {"p99", 0}, {"max", 0}};
    }
    std::sort(vals.begin(), vals.end());
    int64_t sum = 0;
    for (auto v : vals) sum += v;
    const size_t n = vals.size();
    return {
        {"count", n},
        {"sum_bytes", sum},
        {"p50", vals[n / 2]},
        {"p90", vals[std::min(n - 1, static_cast<size_t>(static_cast<double>(n) * 0.90))]},
        {"p99", vals[std::min(n - 1, static_cast<size_t>(static_cast<double>(n) * 0.99))]},
        {"max", vals.back()}
    };
}

Json top_counter_json(const std::map<std::string, int64_t>& m, size_t limit = 15) {
    std::vector<std::pair<int64_t, std::string>> v;
    v.reserve(m.size());
    for (const auto& [k, c] : m) v.emplace_back(c, k);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
        return a.first != b.first ? (a.first > b.first) : (a.second < b.second);
    });
    Json out = Json::object();
    for (size_t i = 0; i < v.size() && i < limit; ++i) {
        out[v[i].second] = v[i].first;
    }
    return out;
}

bool word_present_ci(const std::string& low_hay, std::string_view low_needle) {
    size_t pos = 0;
    auto is_ident = [](char c) {
        unsigned char u = static_cast<unsigned char>(c);
        return std::isalnum(u) || c == '_' || c == '-';
    };
    while ((pos = low_hay.find(low_needle, pos)) != std::string::npos) {
        const bool left_ok = (pos == 0) || !is_ident(low_hay[pos - 1]);
        const size_t end = pos + low_needle.size();
        const bool right_ok = (end >= low_hay.size()) || !is_ident(low_hay[end]);
        if (left_ok && right_ok) return true;
        pos += low_needle.size();
    }
    return false;
}

void tally_shell_commands(const std::string& raw_cmd, std::map<std::string, int64_t>& cmds, int64_t& migratool_cli_hits) {
    const std::string low = lower_st_tel(raw_cmd);
    if (low.find("migratool-cli") != std::string::npos || low.find("migratool.exe") != std::string::npos) {
        ++migratool_cli_hits;
        ++cmds["migratool_cli"];
    }
    struct CmdCheck { const char* label; std::initializer_list<const char*> toks; };
    static const CmdCheck checks[] = {
        {"python", {"python", "python3", "python.exe"}},
        {"rg", {"rg", "rg.exe"}},
        {"grep", {"grep"}},
        {"Select-String", {"select-string"}},
        {"Select-Object", {"select-object"}},
        {"Get-Content", {"get-content", "cat"}},
        {"Get-ChildItem", {"get-childitem", "gci", "ls"}},
        {"Get-Item", {"get-item"}},
        {"Get-FileHash", {"get-filehash"}},
        {"Test-Path", {"test-path"}},
        {"Get-Process", {"get-process", "tasklist"}},
        {"Where-Object", {"where-object"}},
        {"ForEach-Object", {"foreach-object"}},
        {"ConvertTo-Json", {"convertto-json"}},
        {"ConvertFrom-Json", {"convertfrom-json"}},
        {"git", {"git", "git.exe"}},
        {"cmake", {"cmake", "cmake.exe"}},
        {"ctest", {"ctest", "ctest.exe"}},
        {"ninja", {"ninja", "ninja.exe"}},
        {"msbuild", {"msbuild", "msbuild.exe"}},
        {"head_tail_sed_wc", {"head", "tail", "sed", "awk", "wc", "find"}},
        {"sleep", {"start-sleep", "sleep"}},
    };
    for (const auto& ck : checks) {
        for (const char* tok : ck.toks) {
            if (word_present_ci(low, tok)) {
                ++cmds[ck.label];
                break;
            }
        }
    }
}

void scan_markdown_headings(const std::string& text, int& total_headings, std::map<std::string, int>& dup_headings) {
    std::map<std::string, int> counts;
    std::istringstream iss(text);
    std::string ln;
    while (std::getline(iss, ln)) {
        if (!ln.empty() && ln.back() == '\r') ln.pop_back();
        if (ln.size() >= 3 && ln[0] == '#') {
            size_t h = 0;
            while (h < ln.size() && h < 3 && ln[h] == '#') ++h;
            if (h >= 1 && h <= 3 && h < ln.size() && ln[h] == ' ') {
                std::string heading = ln.substr(0, std::min<size_t>(ln.size(), 80));
                ++counts[heading];
                ++total_headings;
            }
        }
    }
    for (const auto& [k, v] : counts) {
        if (v > 1) dup_headings[k] = v;
    }
}

std::string detect_platform(const fs::path& file_path) {
    std::ifstream in(native_path(file_path), std::ios::binary);
    if (!in) throw std::runtime_error("SESSION_FILE_OPEN_FAILED: " + path_text(file_path));
    std::string line;
    for (int i = 0; i < 40 && std::getline(in, line); ++i) {
        if (line.empty()) continue;
        auto j = Json::parse(line, nullptr, false);
        if (!j.is_object()) continue;
        const std::string t = j.value("type", "");
        if (t == "session_meta" || t == "turn_context" || t == "token_usage_record" ||
            (t == "response_item" && j.contains("payload"))) {
            return "codex";
        }
        if (t == "PLANNER_RESPONSE" || t == "USER_INPUT" || t == "CHECKPOINT" ||
            (j.contains("step_index") && j.contains("source"))) {
            return "antigravity";
        }
        if (t == "derived-from" || t == "assistant" || t == "user" || t == "api-request-shape" ||
            t == "bridge-session" || j.contains("sessionId")) {
            return "claude";
        }
    }
    return "unknown";
}

struct TurnBucket {
    int64_t turns = 0;
    int64_t input_tokens = 0;
    int64_t cached_tokens = 0;
    int64_t cache_creation_tokens = 0;
    int64_t output_tokens = 0;
    int64_t reasoning_tokens = 0;
    double quota_pct_delta = 0.0;
};

Json buckets_to_json(const std::map<std::string, TurnBucket>& buckets, int64_t tot_turns, int64_t tot_in, int64_t tot_out, double tot_quota) {
    Json out = Json::object();
    for (const auto& [k, b] : buckets) {
        out[k] = {
            {"turns", b.turns},
            {"turns_pct", pct_val(static_cast<double>(b.turns), static_cast<double>(tot_turns))},
            {"input_tokens", b.input_tokens},
            {"input_pct", pct_val(static_cast<double>(b.input_tokens), static_cast<double>(tot_in))},
            {"cached_tokens", b.cached_tokens},
            {"cache_creation_tokens", b.cache_creation_tokens},
            {"output_tokens", b.output_tokens},
            {"output_pct", pct_val(static_cast<double>(b.output_tokens), static_cast<double>(tot_out))},
            {"reasoning_tokens", b.reasoning_tokens},
            {"quota_pct_delta", round2(b.quota_pct_delta)},
            {"quota_share_pct", pct_val(b.quota_pct_delta, tot_quota)}
        };
    }
    return out;
}

// Quota samples are account-level observations. Pair only samples from the same
// identifiable counter window. A single response between samples is temporal
// association; outside activity and reporting delay remain possible.
struct QuotaObservation {
    Json previous_reset;
    std::string previous_counter, previous_timestamp;
    double previous_percent = -1.0;
    double observed = 0.0, unassigned = 0.0;
    int samples = 0, comparable = 0, rejected = 0;
    std::map<std::string, double> by_activity;

    void add(const Json& limits, const std::string& timestamp, double current,
             int64_t responses, const std::string& activity) {
        const Json& primary = limits.at("primary");
        const auto reset = primary.value("resets_at", Json());
        const auto window = primary.value("window_minutes", Json());
        const auto counter = limits.value("limit_id", Json()).dump();
        const bool has_window = window == 300
            && ((reset.is_number_integer() && reset.get<int64_t>() > 0)
                || (reset.is_string() && !reset.get_ref<const std::string&>().empty()));
        ++samples;
        if (previous_percent >= 0.0) {
            const bool pair = has_window && previous_reset == reset && previous_counter == counter
                && !timestamp.empty() && !previous_timestamp.empty() && timestamp >= previous_timestamp
                && current >= previous_percent;
            if (pair) {
                ++comparable;
                const double delta = current - previous_percent;
                observed += delta;
                if (delta > 0.0) {
                    if (responses == 1 && !activity.empty()) by_activity[activity] += delta;
                    else unassigned += delta;
                }
            } else ++rejected;
        }
        const bool valid_percent = current >= 0.0 && current <= 100.0;
        previous_reset = has_window && valid_percent ? reset : Json();
        previous_counter = counter;
        previous_timestamp = timestamp;
        previous_percent = valid_percent ? current : -1.0;
    }

    Json result() const {
        return {{"status", comparable ? "observed" : (samples ? "incomparable" : "unavailable")},
                {"window_minutes", 300}, {"samples", samples}, {"comparable_intervals", comparable},
                {"incomparable_intervals", rejected},
                {"observed_pct_points", comparable ? Json(round2(observed)) : Json()},
                {"unattributed_pct_points", comparable ? Json(round2(unassigned)) : Json()},
                {"temporal_association_pct_points", by_activity},
                {"causal_attribution", false}};
    }
};

static Json observed_quota(const Json& summary) {
    const auto obs = summary.find("quota_observation");
    if (obs == summary.end() || !obs->is_object()) return nullptr;
    return obs->value("observed_pct_points", Json());
}

struct ClaudeMsgMetric {
    int64_t inp = 0, cc = 0, cr = 0, out = 0, think = 0;
    int64_t tool_calls = 0;
    bool is_edit = false;
};

bool ranges_overlap_50pct_tel(int64_t s1, int64_t e1, int64_t s2, int64_t e2) {
    if ((s1 < 0 && e1 < 0) && (s2 < 0 && e2 < 0)) return true;
    const int64_t a1 = (s1 < 0) ? 1 : std::max<int64_t>(1, s1);
    const int64_t b1 = (e1 < 0) ? (s1 < 0 ? 1000000 : a1 + 800) : std::max<int64_t>(a1, e1);
    const int64_t a2 = (s2 < 0) ? 1 : std::max<int64_t>(1, s2);
    const int64_t b2 = (e2 < 0) ? (s2 < 0 ? 1000000 : a2 + 800) : std::max<int64_t>(a2, e2);
    const int64_t ov = std::max<int64_t>(0, std::min(b1, b2) - std::max(a1, a2) + 1);
    const int64_t len2 = std::max<int64_t>(1, b2 - a2 + 1);
    return ov * 2 >= len2;
}

bool extract_codex_bounds_fast_tel(const fs::path& fp, std::string& out_first, std::string& out_last) {
    out_first.clear();
    out_last.clear();
    std::ifstream in(native_path(fp), std::ios::binary);
    if (!in) return false;
    auto find_ts = [](const std::string& chunk, bool last_match) -> std::string {
        static constexpr std::string_view kKey = "\"timestamp\":\"";
        std::string found;
        size_t pos = 0;
        while ((pos = chunk.find(kKey, pos)) != std::string::npos) {
            pos += kKey.size();
            const size_t end = chunk.find('"', pos);
            if (end != std::string::npos && end > pos && (end - pos) <= 40) {
                found = chunk.substr(pos, end - pos);
                if (!last_match) return found;
            }
        }
        return found;
    };
    std::string head(8192, '\0');
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<size_t>(in.gcount()));
    out_first = find_ts(head, false);
    in.clear();
    in.seekg(0, std::ios::end);
    const std::streamoff sz = in.tellg();
    if (sz > 0) {
        const std::streamoff tail_sz = std::min<std::streamoff>(sz, 32768);
        in.seekg(sz - tail_sz, std::ios::beg);
        std::string tail(static_cast<size_t>(tail_sz), '\0');
        in.read(tail.data(), tail_sz);
        tail.resize(static_cast<size_t>(in.gcount()));
        out_last = find_ts(tail, true);
    }
    if (out_last.empty()) out_last = out_first;
    return !out_first.empty();
}

Json build_recommendations(const std::string& platform, const Json& summary) {
    Json recs = Json::array();
    auto add = [&](const std::string& id, const std::string& severity, const std::string& evidence, const std::string& action) {
        recs.push_back({{"id", id}, {"severity", severity}, {"evidence", evidence}, {"recommended_action", action}});
    };

    const int64_t mig_mcp = summary.value("migratool_mcp_calls", int64_t{0});
    const int64_t total_tc = summary.value("total_tool_calls", int64_t{0});
    if (total_tc >= 50 && mig_mcp == 0) {
        add("REC-ADOPT-CORE-MCP", "P1",
            "0 llamadas MCP a Migratool en " + std::to_string(total_tc) + " llamadas a herramientas.",
            "Conectar Migratool con --profile core --compact-wire (12 supertools, <4 KB / <1000 tok por turno; auto-resuelve rootUri o rutas absolutas sin --project fijo).");
    }

    const auto& cat = summary.value("turn_categories", Json::object());
    if (platform == "codex") {
        double wp_quota = 0.0;
        int64_t wp_turns = 0;
        if (cat.contains("wait_or_sleep_only")) {
            wp_quota += cat["wait_or_sleep_only"].value("quota_share_pct", 0.0);
            wp_turns += cat["wait_or_sleep_only"].value("turns", int64_t{0});
        }
        if (cat.contains("exec_poll_only")) {
            wp_quota += cat["exec_poll_only"].value("quota_share_pct", 0.0);
            wp_turns += cat["exec_poll_only"].value("turns", int64_t{0});
        }
        const std::string qconf = (summary.contains("quota_5h") && summary["quota_5h"].is_object())
            ? summary["quota_5h"].value("attribution_confidence", "SINGLE_FILE_UNCHECKED_CONCURRENCY")
            : "SINGLE_FILE_UNCHECKED_CONCURRENCY";
        if (wp_turns >= 20 || wp_quota >= 10.0) {
            const std::string conf_note = (qconf == "CONFOUNDED_CONCURRENT_SESSIONS")
                ? " (nota: cuota 5h compartida con sesión concurrente activa)"
                : ((qconf == "ISOLATED_SESSION_OBSERVED") ? " (sesión aislada verificada)" : "");
            add("REC-ELIMINATE-POLL-WAIT", "P0",
                std::to_string(wp_turns) + " turnos wait/poll asociados a " + std::to_string(round2(wp_quota)) + "% de cuota 5h" + conf_note + ".",
                "Consolidar pasos secuenciales en run_verified(commands[]) con supervisor IOCP Win32 en vez de esperar/sondear en rondas LLM.");
        }
        const int64_t trunc_outs = summary.contains("codex_execution") && summary["codex_execution"].is_object()
            ? summary["codex_execution"].value("truncated_outputs", int64_t{0}) : 0;
        if (trunc_outs >= 15) {
            add("REC-AVOID-OUTPUT-TRUNCATION", "P1",
                std::to_string(trunc_outs) + " salidas truncadas por Codex ('Warning: truncated output'), perdiendo señal útil.",
                "Usar run_verified (destilador de errores + log raw bajo demanda) o search_pattern(count_only/patterns[]) para salidas estructuradas sin truncado.");
        }
    }

    const int64_t compactions = summary.value("compactions", int64_t{0});
    const auto& rtax = summary.value("read_taxonomy", Json::object());
    const int64_t post_cp = rtax.value("post_compaction_amnesia_reread", rtax.value("post_compaction_reread", int64_t{0}));
    const int64_t post_cp_new = rtax.value("post_compaction_new_range_read", int64_t{0});
    const int64_t chunked = rtax.value("chunked_continuation_read", int64_t{0});
    if (post_cp >= 20 || compactions >= 3) {
        add("REC-STOP-COMPACTION-AMNESIA", "P0",
            std::to_string(compactions) + " compactación(es) y " + std::to_string(post_cp) +
            " relecturas del mismo rango sin cambios post-compactación (excluidas " + std::to_string(post_cp_new) + " lecturas de rango nuevo).",
            "Tras compactar, usar agent_wake(after_compaction:true, include_working_set:true) y solicitar los fragmentos necesarios con una context_epoch nueva o con force_full:true.");
    }
    if (chunked >= 20) {
        add("REC-SURGICAL-SYMBOL-READS", "P1",
            std::to_string(chunked) + " lecturas secuenciales troceadas sobre archivos largos.",
            "Sustituir lecturas por bloques de líneas por read_bundle con items[].symbol o outline_only:true + rango exacto.");
    }

    const int64_t img_reads = rtax.value("image_read", int64_t{0});
    if (img_reads >= 25) {
        add("REC-VISUAL-CONTACT-SHEET", "P1",
            std::to_string(img_reads) + " lecturas individuales de imágenes PNG/bitmap.",
            "Usar visual_audit / read_bundle(visual_mode) para descartar capturas idénticas por SHA-256/diff píxel y revisar hojas de contacto antes de abrir full-res.");
    }

    const auto& cmds = summary.value("top_commands", Json::object());
    const int64_t search_cmds = cmds.value("grep", int64_t{0}) + cmds.value("rg", int64_t{0}) + cmds.value("Select-String", int64_t{0});
    if (search_cmds >= 40) {
        add("REC-MULTI-PATTERN-SEARCH", "P1",
            std::to_string(search_cmds) + " invocaciones de búsqueda textual (grep/rg/Select-String) vía shell.",
            "Agrupar múltiples consultas en una sola llamada search_pattern(patterns:[...]) en un único pase multi-hilo.");
    }

    const int64_t first_ctx = summary.value("first_turn_context_tokens", int64_t{0});
    if (first_ctx >= 45000) {
        add("REC-TRIM-TURN1-CONTEXT", "P1",
            "Contexto inicial en Turno 1 = " + std::to_string(first_ctx) + " tokens antes de ejecutar trabajo.",
            "Desactivar servidores MCP ociosos, usar Migratool --profile core (<900 tok) y auditar AGENTS.md/CLAUDE.md con session_audit(action='audit_instructions').");
    }

    if (summary.value("duplicated_instruction_headings_count", 0) > 0) {
        add("REC-DEDUP-AGENTS-MD", "P1",
            "Se detectaron " + std::to_string(summary.value("duplicated_instruction_headings_count", 0)) + " encabezado(s) duplicados en las instrucciones inyectadas.",
            "Ejecutar session_audit(action='audit_instructions') para deduplicar AGENTS.md/CLAUDE.md y mover reglas verificables a hooks/herramientas deterministas.");
    }

    return recs;
}

Json analyze_codex_file(const fs::path& file_path, Cancel* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    std::error_code ec;
    const int64_t file_bytes = static_cast<int64_t>(fs::file_size(native_path(file_path), ec));
    std::ifstream in(native_path(file_path), std::ios::binary);
    if (!in) throw std::runtime_error("SESSION_FILE_OPEN_FAILED: " + path_text(file_path));
    std::vector<char> io_buf(256 * 1024);
    in.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));

    int64_t lines = 0, parse_errors = 0;
    std::map<std::string, int64_t> models, tool_calls, js_tools, cmd_counts, mcp_calls;
    std::map<std::string, TurnBucket> cat_buckets;
    int64_t exec_blocks = 0, promise_all_blocks = 0, write_stdin_total = 0, write_stdin_empty = 0;
    int64_t wait_calls = 0, sleep_calls = 0, wait_yield_ms = 0, sleep_ms = 0;
    int64_t migratool_mcp = 0, migratool_cli = 0, tool_errors = 0;
    int64_t truncated_outputs = 0, yield_cells = 0, rejected_promises = 0;
    int64_t add_tools_count = 0, add_tools_bytes = 0, base_inst_bytes = 0, dev_msg_bytes = 0, init_user_inst_bytes = 0;
    int total_inst_headings = 0;
    std::map<std::string, int> dup_inst_headings;
    std::map<std::string, int64_t> read_exts, read_tax;
    std::unordered_map<std::string, int64_t> read_paths;
    std::unordered_set<std::string> seen_before_cp, seen_since_edit_or_cp, codex_edited_since_read;
    bool had_cp = false;
    bool explicit_cp_pending = false;
    int64_t total_reads = 0;
    int64_t tot_resp = 0, tot_in = 0, tot_cached = 0, tot_cw = 0, tot_out = 0, tot_reas = 0;
    int64_t info_total_in = 0;
    int64_t first_turn_in = 0, max_turn_in = 0, prev_in = 0, explicit_compactions = 0, inferred_drops = 0;
    int64_t measured_responses = 0;
    std::vector<int64_t> out_sizes;
    int64_t big_10k = 0, big_50k = 0, b64_imgs = 0, b64_bytes = 0;
    int64_t prev_turn_output_bytes = 0, cur_turn_output_bytes = 0;
    bool prev_turn_had_truncation = false, cur_turn_had_truncation = false;
    bool saw_token_usage_record = false;
    int64_t wait_pure_turns = 0, wait_after_big_turns = 0;
    double wait_pure_quota_delta = 0.0, wait_after_big_quota_delta = 0.0;
    int last_wait_kind = 0; // 0 = non-wait, 1 = pure still running, 2 = after large output (>10 KB)
    std::unordered_set<std::string> seen_rids;
    std::vector<std::string> pending_tools;
    bool pending_has_text = false;
    bool has_primary = false;
    double first_prim = 0.0, last_prim = 0.0, max_prim = 0.0, prev_prim = -1.0, tot_quota_delta = 0.0;
    int64_t prev_resets_at = 0;
    int resets_seen = 0;
    QuotaObservation quota;
    int64_t responses_since_meter = 0;
    std::string last_cat;
    std::string first_ts, last_ts;
    static const std::regex js_tool_re(R"(tools\.([A-Za-z0-9_]+)\s*\()");
    static const std::regex empty_poll_re(R"(write_stdin\([^)]*chars\s*:\s*['\"]{2})");

    auto record_codex_read_path = [&](const std::string& raw_p, bool force_image) {
        const std::string fp = norm_path_tel(raw_p);
        if (fp.empty() || fp.size() > 260) return;
        const std::string ext = ext_tel(fp);
        ++read_exts[ext];
        ++total_reads;
        if (force_image || is_image_ext_tel(ext)) {
            ++read_tax["image_read"];
            return;
        }
        const bool in_since = seen_since_edit_or_cp.contains(fp);
        if (read_paths[fp] == 0) {
            ++read_tax["first_read_in_session"];
        } else if (codex_edited_since_read.contains(fp)) {
            ++read_tax["post_edit_reread"];
            codex_edited_since_read.erase(fp);
        } else if (had_cp && seen_before_cp.contains(fp) && !in_since) {
            ++read_tax["post_compaction_reread"];
        } else if (in_since) {
            ++read_tax["reread_without_edit"];
        } else {
            ++read_tax["post_edit_reread"];
        }
        ++read_paths[fp];
        seen_since_edit_or_cp.insert(fp);
    };

    auto unescape_js_path = [](std::string s) {
        std::string out;
        out.reserve(s.size());
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size() && s[i + 1] == '\\') {
                out.push_back('\\');
                ++i;
            } else {
                out.push_back(s[i]);
            }
        }
        return out;
    };

    auto extract_codex_reads_and_patches = [&](const std::string& raw_in) {
        // 1. Track apply_patch file mutations so post-edit reads aren't misclassified (even across compactions)
        for (const char* marker : {"*** Update File: ", "*** Add File: "}) {
            const size_t mlen = std::strlen(marker);
            size_t pos = 0;
            while ((pos = raw_in.find(marker, pos)) != std::string::npos) {
                pos += mlen;
                size_t end = raw_in.find_first_of("\r\n\"'`", pos);
                if (end == std::string::npos) end = raw_in.size();
                // Also stop at JS-escaped \n or \r inside double-quoted JS string literals
                for (size_t e = pos; e + 1 < end; ++e) {
                    if (raw_in[e] == '\\' && (raw_in[e + 1] == 'n' || raw_in[e + 1] == 'r')) {
                        end = e;
                        break;
                    }
                }
                if (end > pos && (end - pos) < 260) {
                    const std::string fp = norm_path_tel(unescape_js_path(raw_in.substr(pos, end - pos)));
                    if (!fp.empty()) {
                        seen_since_edit_or_cp.erase(fp);
                        seen_before_cp.erase(fp);
                        codex_edited_since_read.insert(fp);
                    }
                }
                pos = end;
            }
        }
        // 2. Track view_image({path:...}) calls
        {
            size_t pos = 0;
            while ((pos = raw_in.find("view_image(", pos)) != std::string::npos) {
                pos += 11;
                size_t close = raw_in.find(')', pos);
                if (close == std::string::npos || close > pos + 320) close = std::min(raw_in.size(), pos + 320);
                const std::string seg = raw_in.substr(pos, close - pos);
                size_t q1 = seg.find_first_of("\"'");
                if (q1 != std::string::npos) {
                    const char q = seg[q1];
                    size_t q2 = seg.find(q, q1 + 1);
                    if (q2 != std::string::npos && q2 > q1 + 1) {
                        record_codex_read_path(unescape_js_path(seg.substr(q1 + 1, q2 - q1 - 1)), true);
                    } else {
                        ++read_tax["image_read"];
                        ++total_reads;
                    }
                } else {
                    ++read_tax["image_read"];
                    ++total_reads;
                }
                pos = close;
            }
        }
        // 3. Track PowerShell Get-Content -LiteralPath/-Path '...' or "..."
        {
            size_t pos = 0;
            while ((pos = raw_in.find("Get-Content", pos)) != std::string::npos) {
                pos += 11;
                size_t line_end = raw_in.find_first_of("\r\n;", pos);
                if (line_end == std::string::npos) line_end = raw_in.size();
                const size_t seg_end = std::min(line_end, pos + 300);
                const std::string seg = raw_in.substr(pos, seg_end - pos);
                size_t lp = seg.find("LiteralPath");
                if (lp == std::string::npos) lp = seg.find("-Path");
                size_t search_from = (lp != std::string::npos) ? lp : 0;
                size_t q1 = seg.find_first_of("'\"", search_from);
                if (q1 != std::string::npos) {
                    const char q = seg[q1];
                    size_t q2 = seg.find(q, q1 + 1);
                    if (q2 != std::string::npos && q2 > q1 + 1) {
                        const std::string cand = unescape_js_path(seg.substr(q1 + 1, q2 - q1 - 1));
                        if (cand.find('$') == std::string::npos && cand != "UTF8") {
                            record_codex_read_path(cand, false);
                        }
                    }
                }
                pos = seg_end;
            }
        }
    };

    auto scan_codex_output_text = [&](const std::string& s) {
        if (s.find("Script running with cell ID") != std::string::npos) ++yield_cells;
        if (s.find("Warning: truncated output") != std::string::npos) {
            ++truncated_outputs;
            cur_turn_had_truncation = true;
        }
        if (s.find("data:image/") != std::string::npos) { ++b64_imgs; b64_bytes += static_cast<int64_t>(s.size()); }
        // Count rejected promises in Promise.allSettled outputs
        for (const char* rej_tok : {"\"status\":\"rejected\"", "\"status\": \"rejected\""}) {
            const size_t rlen = std::strlen(rej_tok);
            size_t pos = 0;
            while ((pos = s.find(rej_tok, pos)) != std::string::npos) {
                ++rejected_promises;
                ++tool_errors;
                pos += rlen;
            }
        }
        // Fast scan for JSON "exit_code":<n> where n != 0
        {
            static constexpr std::string_view kExitKey = "\"exit_code\"";
            size_t pos = 0;
            while ((pos = s.find(kExitKey, pos)) != std::string::npos) {
                pos += kExitKey.size();
                while (pos < s.size() && (s[pos] == ' ' || s[pos] == ':' || s[pos] == '\t')) ++pos;
                if (pos < s.size() && (s[pos] == '-' || std::isdigit(static_cast<unsigned char>(s[pos])))) {
                    size_t end = pos;
                    if (s[end] == '-') ++end;
                    while (end < s.size() && std::isdigit(static_cast<unsigned char>(s[end]))) ++end;
                    const std::string num_s = s.substr(pos, end - pos);
                    if (num_s != "0") ++tool_errors;
                    pos = end;
                }
            }
        }
        // Legacy/plain CLI output markers
        if (s.find("Exit code:") != std::string::npos && s.find("Exit code: 0") == std::string::npos) ++tool_errors;
        if (s.find("Process exited with code ") != std::string::npos && s.find("Process exited with code 0") == std::string::npos) ++tool_errors;
    };

    auto mark_explicit_compaction = [&]() {
        if (!explicit_cp_pending) {
            ++explicit_compactions;
            had_cp = true;
            explicit_cp_pending = true;
            for (const auto& [rp, _] : read_paths) {
                if (!codex_edited_since_read.contains(rp)) seen_before_cp.insert(rp);
            }
            seen_since_edit_or_cp.clear();
        }
    };

    auto commit_codex_turn = [&](int64_t inp, int64_t cac, int64_t cw, int64_t out, int64_t reas, bool has_measured_usage) {
        ++tot_resp;
        if (has_measured_usage) ++measured_responses;
        tot_in += inp; tot_cached += cac; tot_cw += cw; tot_out += out; tot_reas += reas;
        if (first_turn_in == 0 && inp > 0) first_turn_in = inp;
        if (inp > max_turn_in) max_turn_in = inp;
        if (explicit_cp_pending) {
            explicit_cp_pending = false;
        } else if (prev_in > 40000 && inp > 0 && static_cast<double>(inp) < static_cast<double>(prev_in) * 0.45) {
            ++inferred_drops;
            if (explicit_compactions == 0) {
                had_cp = true;
                for (const auto& [rp, _] : read_paths) {
                    if (!codex_edited_since_read.contains(rp)) seen_before_cp.insert(rp);
                }
                seen_since_edit_or_cp.clear();
            }
        }
        if (inp > 0) prev_in = inp;

        std::string cat;
        if (pending_tools.empty()) {
            cat = pending_has_text ? "text_only" : "empty_or_other";
        } else if (std::all_of(pending_tools.begin(), pending_tools.end(), [](const auto& s) { return s == "wait" || s == "sleep"; })) {
            cat = "wait_or_sleep_only";
        } else if (std::any_of(pending_tools.begin(), pending_tools.end(), [](const auto& s) { return s == "exec_patch"; })) {
            cat = "code_edit_patch";
        } else if (std::all_of(pending_tools.begin(), pending_tools.end(), [](const auto& s) { return s == "exec_poll_only"; })) {
            cat = "exec_poll_only";
        } else if (std::any_of(pending_tools.begin(), pending_tools.end(), [](const auto& s) { return s == "exec_cmd"; })) {
            cat = "exec_read_run_cmd";
        } else {
            cat = "other_tools";
        }
        if (cat == "wait_or_sleep_only" || cat == "exec_poll_only") {
            if (cur_turn_output_bytes > 10000 || prev_turn_output_bytes > 10000 ||
                cur_turn_had_truncation || prev_turn_had_truncation) {
                ++wait_after_big_turns;
                last_wait_kind = 2;
            } else {
                ++wait_pure_turns;
                last_wait_kind = 1;
            }
        } else {
            last_wait_kind = 0;
        }
        prev_turn_output_bytes = cur_turn_output_bytes;
        cur_turn_output_bytes = 0;
        prev_turn_had_truncation = cur_turn_had_truncation;
        cur_turn_had_truncation = false;

        auto& b = cat_buckets[cat];
        ++b.turns; b.input_tokens += inp; b.cached_tokens += cac; b.cache_creation_tokens += cw;
        b.output_tokens += out; b.reasoning_tokens += reas;
        last_cat = cat;
        ++responses_since_meter;
        pending_tools.clear();
        pending_has_text = false;
    };

    std::string line;
    while (std::getline(in, line)) {
        if ((lines & 255) == 0 && cancel && cancel->requested) throw std::runtime_error("CANCELLED");
        ++lines;
        if (line.empty()) continue;
        Json o = Json::parse(line, nullptr, false);
        if (o.is_discarded() || !o.is_object()) { ++parse_errors; continue; }

        if (o.contains("timestamp") && o["timestamp"].is_string()) {
            const auto& ts = o["timestamp"].get_ref<const std::string&>();
            if (first_ts.empty()) first_ts = ts;
            last_ts = ts;
        }
        const std::string t = o.value("type", "");
        const Json* p = (o.contains("payload") && o["payload"].is_object()) ? &o["payload"] : nullptr;
        const std::string pt = p ? p->value("type", "") : "";

        if (t == "session_meta" && p) {
            if (p->contains("base_instructions")) {
                const auto& bi = (*p)["base_instructions"];
                if (bi.is_string()) base_inst_bytes = static_cast<int64_t>(bi.get_ref<const std::string&>().size());
                else if (bi.is_object() && bi.contains("text") && bi["text"].is_string())
                    base_inst_bytes = static_cast<int64_t>(bi["text"].get_ref<const std::string&>().size());
            }
        } else if (t == "turn_context" && p) {
            if (p->contains("model") && (*p)["model"].is_string()) ++models[(*p)["model"].get<std::string>()];
        } else if (t == "response_item" && p) {
            if (pt == "additional_tools" && p->contains("tools") && (*p)["tools"].is_array()) {
                add_tools_bytes += static_cast<int64_t>((*p)["tools"].dump().size());
                for (const auto& g : (*p)["tools"]) {
                    if (g.is_object() && g.contains("tools") && g["tools"].is_array())
                        add_tools_count += static_cast<int64_t>(g["tools"].size());
                    else ++add_tools_count;
                }
            } else if (pt == "message") {
                const std::string role = p->value("role", "");
                if (role == "assistant") {
                    pending_has_text = true;
                } else if (role == "developer" || (role == "user" && lines <= 30)) {
                    std::string txt;
                    if (p->contains("content") && (*p)["content"].is_array()) {
                        for (const auto& c : (*p)["content"]) {
                            if (c.is_object() && c.contains("text") && c["text"].is_string())
                                txt += c["text"].get_ref<const std::string&>();
                        }
                    } else if (p->contains("content") && (*p)["content"].is_string()) {
                        txt = (*p)["content"].get<std::string>();
                    }
                    if (role == "developer") {
                        dev_msg_bytes += static_cast<int64_t>(txt.size());
                    } else if (txt.find("AGENTS.md") != std::string::npos || txt.find("TOOLCHAIN_INVENTORY") != std::string::npos) {
                        init_user_inst_bytes += static_cast<int64_t>(txt.size());
                        scan_markdown_headings(txt, total_inst_headings, dup_inst_headings);
                    }
                }
            } else if (pt == "custom_tool_call" || pt == "function_call") {
                const std::string name = p->value("name", "unknown");
                ++tool_calls[name];
                const std::string lname = lower_st_tel(name);
                if (lname.find("migratool") != std::string::npos) ++migratool_mcp;
                if (name.find("__") != std::string::npos || name.starts_with("mcp")) ++mcp_calls[name];
                std::string raw_in;
                if (pt == "custom_tool_call" && p->contains("input")) {
                    raw_in = (*p)["input"].is_string() ? (*p)["input"].get<std::string>() : (*p)["input"].dump();
                } else if (p->contains("arguments")) {
                    raw_in = (*p)["arguments"].is_string() ? (*p)["arguments"].get<std::string>() : (*p)["arguments"].dump();
                }
                if (name == "exec") {
                    ++exec_blocks;
                    if (raw_in.find("Promise.all") != std::string::npos) ++promise_all_blocks;
                    for (std::sregex_iterator it(raw_in.begin(), raw_in.end(), js_tool_re), end; it != end; ++it) {
                        ++js_tools[(*it)[1].str()];
                    }
                    tally_shell_commands(raw_in, cmd_counts, migratool_cli);
                    extract_codex_reads_and_patches(raw_in);
                    const bool has_patch = raw_in.find("apply_patch") != std::string::npos;
                    const bool has_poll = raw_in.find("write_stdin") != std::string::npos;
                    if (has_poll) {
                        size_t pos = 0;
                        while ((pos = raw_in.find("write_stdin", pos)) != std::string::npos) { ++write_stdin_total; pos += 11; }
                        for (std::sregex_iterator it(raw_in.begin(), raw_in.end(), empty_poll_re), end; it != end; ++it) ++write_stdin_empty;
                    }
                    if (has_patch) pending_tools.push_back("exec_patch");
                    else if (has_poll && raw_in.find("exec_command") == std::string::npos) pending_tools.push_back("exec_poll_only");
                    else pending_tools.push_back("exec_cmd");
                } else if (name == "wait") {
                    ++wait_calls;
                    pending_tools.push_back("wait");
                    auto a = Json::parse(raw_in, nullptr, false);
                    if (a.is_object()) wait_yield_ms += a.value("yield_time_ms", int64_t{0});
                } else if (name == "sleep") {
                    ++sleep_calls;
                    pending_tools.push_back("sleep");
                    auto a = Json::parse(raw_in, nullptr, false);
                    if (a.is_object()) sleep_ms += a.value("duration_ms", int64_t{0});
                } else {
                    pending_tools.push_back(name);
                    if (name == "shell" || name == "exec_command" || name == "shell_command") {
                        tally_shell_commands(raw_in, cmd_counts, migratool_cli);
                        extract_codex_reads_and_patches(raw_in);
                    } else if (name == "view_image") {
                        auto a = Json::parse(raw_in, nullptr, false);
                        if (a.is_object() && a.contains("path") && a["path"].is_string()) {
                            record_codex_read_path(a["path"].get<std::string>(), true);
                        } else {
                            ++read_tax["image_read"];
                            ++total_reads;
                        }
                    }
                }
            } else if (pt == "custom_tool_call_output" || pt == "function_call_output") {
                int64_t sz = 0;
                if (p->contains("output")) {
                    const auto& out = (*p)["output"];
                    if (out.is_string()) {
                        const auto& s = out.get_ref<const std::string&>();
                        sz = static_cast<int64_t>(s.size());
                        scan_codex_output_text(s);
                    } else if (out.is_array()) {
                        for (const auto& it : out) {
                            if (!it.is_object()) continue;
                            const std::string itype = it.value("type", "");
                            if (itype == "input_image" || itype == "image" || it.contains("image_url")) {
                                const int64_t b = static_cast<int64_t>(it.dump().size());
                                ++b64_imgs; b64_bytes += b; sz += b;
                            } else if (it.contains("text") && it["text"].is_string()) {
                                const auto& ts = it["text"].get_ref<const std::string&>();
                                sz += static_cast<int64_t>(ts.size());
                                scan_codex_output_text(ts);
                            }
                        }
                    } else {
                        const std::string ds = out.dump();
                        sz = static_cast<int64_t>(ds.size());
                        scan_codex_output_text(ds);
                    }
                }
                out_sizes.push_back(sz);
                cur_turn_output_bytes += sz;
                if (sz > 10000) ++big_10k;
                if (sz > 50000) ++big_50k;
            } else if (pt == "compaction" || pt == "context_compacted") {
                mark_explicit_compaction();
            }
        } else if (t == "compacted" || t == "compaction") {
            mark_explicit_compaction();
        } else if (t == "token_usage_record" && p) {
            saw_token_usage_record = true;
            const std::string rid = p->value("response_id", "line_" + std::to_string(lines));
            if (!seen_rids.insert(rid).second) continue;
            const auto& u = p->contains("usage") && (*p)["usage"].is_object() ? (*p)["usage"] : Json::object();
            const bool has_measured =
                u.contains("input_tokens") && u["input_tokens"].is_number_integer() &&
                u.contains("output_tokens") && u["output_tokens"].is_number_integer();
            commit_codex_turn(
                u.value("input_tokens", int64_t{0}),
                u.value("cached_input_tokens", int64_t{0}),
                u.value("cache_write_input_tokens", int64_t{0}),
                u.value("output_tokens", int64_t{0}),
                u.value("reasoning_output_tokens", int64_t{0}),
                has_measured);
        } else if (t == "event_msg" && (pt == "compaction" || pt == "context_compacted")) {
            mark_explicit_compaction();
        } else if (t == "event_msg" && pt == "token_count" && p) {
            if (p->contains("info") && (*p)["info"].is_object()) {
                const auto& inf = (*p)["info"];
                if (inf.contains("total_token_usage") && inf["total_token_usage"].is_object()) {
                    const auto& tot_u = inf["total_token_usage"];
                    const int64_t ti = tot_u.value("input_tokens", int64_t{0});
                    if (!saw_token_usage_record && ti > info_total_in) {
                        const auto& lu = (inf.contains("last_token_usage") && inf["last_token_usage"].is_object())
                            ? inf["last_token_usage"] : Json::object();
                        const int64_t inp = lu.value("input_tokens", ti - info_total_in);
                        const int64_t cac = lu.value("cached_input_tokens", int64_t{0});
                        const int64_t cw = lu.value("cache_write_input_tokens", int64_t{0});
                        const int64_t out = lu.value("output_tokens", int64_t{0});
                        const int64_t reas = lu.value("reasoning_output_tokens", int64_t{0});
                        const bool has_measured =
                            (lu.contains("input_tokens") && lu["input_tokens"].is_number_integer() &&
                             lu.contains("output_tokens") && lu["output_tokens"].is_number_integer()) ||
                            (tot_u.contains("input_tokens") && tot_u["input_tokens"].is_number_integer() &&
                             tot_u.contains("output_tokens") && tot_u["output_tokens"].is_number_integer());
                        if (inp > 0 || out > 0) commit_codex_turn(inp, cac, cw, out, reas, has_measured);
                    }
                    if (ti > info_total_in) info_total_in = ti;
                }
            }
            if (p->contains("rate_limits") && (*p)["rate_limits"].is_object()) {
                const auto& rl = (*p)["rate_limits"];
                if (rl.contains("primary") && rl["primary"].is_object() && rl["primary"].contains("used_percent") && rl["primary"]["used_percent"].is_number()) {
                    const double pp = rl["primary"]["used_percent"].get<double>();
                    const int64_t rat = rl["primary"].contains("resets_at") && rl["primary"]["resets_at"].is_number_integer()
                        ? rl["primary"]["resets_at"].get<int64_t>() : 0;
                    if (!has_primary) { first_prim = pp; max_prim = pp; has_primary = true; }
                    last_prim = pp;
                    if (pp > max_prim) max_prim = pp;
                    if (prev_prim >= 0.0) {
                        const bool win_reset = (rat > 0 && prev_resets_at > 0 && (rat - prev_resets_at) > 600) ||
                                               (pp + 1.0 < prev_prim);
                        if (win_reset) {
                            ++resets_seen;
                        } else if (pp > prev_prim) {
                            const double delta = pp - prev_prim;
                            if (!last_cat.empty()) cat_buckets[last_cat].quota_pct_delta += delta;
                            tot_quota_delta += delta;
                            if (last_wait_kind == 1) wait_pure_quota_delta += delta;
                            else if (last_wait_kind == 2) wait_after_big_quota_delta += delta;
                        }
                    }
                    if (std::isfinite(pp) && pp >= 0.0 && pp <= 100.0) {
                        quota.add(rl, o.value("timestamp", ""), pp, responses_since_meter, last_cat);
                        responses_since_meter = 0;
                    }
                    prev_prim = pp;
                    if (rat > 0) prev_resets_at = rat;
                    // NOTE: Do NOT clear last_cat here! Codex emits delayed rate_limits updates a few ms after an initial delta=0 token_count.
                }
            }
        }
    }

    // Check concurrent Codex sessions in .codex/sessions tree when present so shared 5h rate-limit confounders are flagged
    bool checked_siblings = false;
    Json overlapping_codex = Json::array();
    if (!first_ts.empty() && !last_ts.empty() && lower_st_tel(path_text(file_path)).find(".codex") != std::string::npos) {
        fs::path sess_root;
        fs::path cur_p = file_path.parent_path();
        for (int up = 0; up < 5 && !cur_p.empty(); ++up) {
            if (lower_st_tel(path_text(cur_p.filename())) == "sessions") { sess_root = cur_p; break; }
            const fs::path par = cur_p.parent_path();
            if (par == cur_p) break;
            cur_p = par;
        }
        if (!sess_root.empty()) {
            checked_siblings = true;
            const fs::path self_canon = canonical_win32_path(file_path);
            std::error_code it_ec;
            for (fs::recursive_directory_iterator it(native_path(sess_root), fs::directory_options::skip_permission_denied, it_ec), end;
                 it != end; it.increment(it_ec)) {
                if (it_ec) { it_ec.clear(); continue; }
                if (!it->is_regular_file(it_ec)) continue;
                const fs::path sib = it->path();
                if (lower_st_tel(sib.extension().string()) != ".jsonl") continue;
                if (canonical_win32_path(sib) == self_canon) continue;
                std::string sf, sl;
                if (extract_codex_bounds_fast_tel(sib, sf, sl) && !(last_ts < sf || sl < first_ts)) {
                    overlapping_codex.push_back(path_text(sib.filename()));
                }
            }
        }
    }
    const std::string quota_conf = checked_siblings
        ? (overlapping_codex.empty() ? "ISOLATED_SESSION_OBSERVED" : "CONFOUNDED_CONCURRENT_SESSIONS")
        : "SINGLE_FILE_UNCHECKED_CONCURRENCY";

    int64_t total_tc = 0;
    for (const auto& [_, c] : tool_calls) total_tc += c;
    const int64_t edit_turns = cat_buckets.contains("code_edit_patch") ? cat_buckets["code_edit_patch"].turns : 0;
    const double non_edit_pct = pct_val(static_cast<double>(tot_resp - edit_turns), static_cast<double>(tot_resp));
    const double tok_xcheck = (info_total_in > 0 && tot_in > 0)
        ? round2(static_cast<double>(tot_in) / static_cast<double>(info_total_in))
        : 1.0;
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    Json dup_h_json = Json::object();
    for (const auto& [k, v] : dup_inst_headings) dup_h_json[k] = v;

    const int64_t compactions = explicit_compactions ? explicit_compactions : inferred_drops;
    Json res = {
        {"platform", "codex"},
        {"file_path", path_text(file_path)},
        {"file_name", path_text(file_path.filename())},
        {"size_bytes", file_bytes},
        {"lines", lines},
        {"parse_errors", parse_errors},
        {"first_timestamp", first_ts},
        {"last_timestamp", last_ts},
        {"models", top_counter_json(models, 10)},
        {"total_turns", tot_resp},
        {"total_tool_calls", total_tc},
        {"tokens", {
            {"measured_responses", measured_responses},
            {"input_tokens", tot_in},
            {"cached_input_tokens", tot_cached},
            {"uncached_input_tokens", std::max<int64_t>(0, tot_in - tot_cached)},
            {"cache_write_input_tokens", tot_cw},
            {"output_tokens", tot_out},
            {"reasoning_output_tokens", tot_reas}
        }},
        {"first_turn_context_tokens", first_turn_in},
        {"max_turn_context_tokens", max_turn_in},
        {"compactions", compactions},
        {"explicit_compactions", explicit_compactions},
        {"inferred_context_drops", inferred_drops},
        {"quota_observation", quota.result()},
        {"quota_5h", {
            {"measured", has_primary},
            {"first_pct", first_prim},
            {"last_pct", last_prim},
            {"max_pct", max_prim},
            {"resets_seen", resets_seen},
            {"resets_observed", resets_seen},
            {"cumulative_pct_delta", round2(tot_quota_delta)},
            {"method", "legacy_last_category_association"},
            {"concurrent_sessions_detected", !overlapping_codex.empty()},
            {"overlapping_sessions_count", overlapping_codex.size()},
            {"overlapping_sessions", std::move(overlapping_codex)},
            {"attribution_confidence", quota_conf}
        }},
        {"codex_execution", {
            {"exec_blocks", exec_blocks},
            {"promise_all_blocks", promise_all_blocks},
            {"promise_all_pct", pct_val(static_cast<double>(promise_all_blocks), static_cast<double>(exec_blocks))},
            {"wait_calls", wait_calls},
            {"wait_total_yield_ms", wait_yield_ms},
            {"wait_pure_still_running_turns", wait_pure_turns},
            {"wait_pure_quota_pct_delta", round2(wait_pure_quota_delta)},
            {"wait_after_large_output_turns", wait_after_big_turns},
            {"wait_after_large_output_quota_pct_delta", round2(wait_after_big_quota_delta)},
            {"sleep_calls", sleep_calls},
            {"sleep_total_ms", sleep_ms},
            {"write_stdin_total", write_stdin_total},
            {"write_stdin_empty_polls", write_stdin_empty},
            {"yield_cells", yield_cells},
            {"truncated_outputs", truncated_outputs},
            {"rejected_promises", rejected_promises},
            {"token_accounting_crosscheck_ratio", tok_xcheck},
            {"internal_js_tools", top_counter_json(js_tools, 12)}
        }},
        {"turn_categories", buckets_to_json(cat_buckets, tot_resp, tot_in, tot_out, tot_quota_delta)},
        {"non_edit_turn_pct", non_edit_pct},
        {"edit_turns", edit_turns},
        {"tokens_per_edit_turn", edit_turns > 0 ? ((tot_in + tot_out) / edit_turns) : 0},
        {"initial_overhead", {
            {"base_instructions_bytes", base_inst_bytes},
            {"developer_messages_bytes", dev_msg_bytes},
            {"initial_user_instructions_bytes", init_user_inst_bytes},
            {"additional_tools_count", add_tools_count},
            {"additional_tools_bytes", add_tools_bytes},
            {"duplicated_instruction_headings", std::move(dup_h_json)}
        }},
        {"duplicated_instruction_headings_count", static_cast<int>(dup_inst_headings.size())},
        {"top_tools", top_counter_json(tool_calls, 15)},
        {"top_commands", top_counter_json(cmd_counts, 15)},
        {"mcp_calls", top_counter_json(mcp_calls, 15)},
        {"migratool_mcp_calls", migratool_mcp},
        {"migratool_cli_calls", migratool_cli},
        {"tool_errors", tool_errors},
        {"base64_images", {{"count", b64_imgs}, {"bytes", b64_bytes}}},
        {"tool_outputs", quantiles_json(out_sizes)},
        {"outputs_over_10kb", big_10k},
        {"outputs_over_50kb", big_50k},
        {"read_distinct_paths", read_paths.size()},
        {"read_extensions", top_counter_json(read_exts, 12)},
        {"read_taxonomy", top_counter_json(read_tax, 10)},
        {"reread_pct", pct_val(static_cast<double>(read_tax["reread_without_edit"] + read_tax["post_compaction_reread"] + read_tax["post_edit_reread"]), static_cast<double>(total_reads))},
        {"elapsed_ms", elapsed_ms}
    };
    res["recommendations"] = build_recommendations("codex", res);
    return res;
}

Json analyze_claude_file(const fs::path& file_path, std::unordered_map<std::string, ClaudeMsgMetric>* out_msg_metrics, Cancel* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    std::error_code ec;
    const int64_t file_bytes = static_cast<int64_t>(fs::file_size(native_path(file_path), ec));
    std::ifstream in(native_path(file_path), std::ios::binary);
    if (!in) throw std::runtime_error("SESSION_FILE_OPEN_FAILED: " + path_text(file_path));
    std::vector<char> io_buf(256 * 1024);
    in.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));

    struct MsgUsage {
        int64_t inp = 0, cc = 0, cr = 0, out = 0, think = 0;
        bool has_explicit_id = false;
    };
    std::unordered_map<std::string, MsgUsage> msg_usage;
    std::unordered_map<std::string, std::vector<std::string>> msg_tools;
    std::unordered_set<std::string> seen_tool_use_ids;
    std::map<std::string, int64_t> models, tool_calls, mcp_calls, cmd_counts, read_exts, read_tax;
    std::unordered_map<std::string, int64_t> read_paths;
    std::unordered_map<std::string, std::vector<std::pair<int64_t, int64_t>>> all_ranges_read, ranges_before_cp;
    std::unordered_set<std::string> edited_since_read;
    std::unordered_map<std::string, std::set<std::pair<int64_t, int64_t>>> seen_since_edit;
    std::string last_read_path;
    bool had_cp = false;

    int64_t lines = 0, parse_errors = 0, compactions = 0, migratool_mcp = 0, migratool_cli = 0, tool_errors = 0;
    int64_t first_turn_ctx = 0, max_turn_ctx = 0, b64_imgs = 0, b64_bytes = 0, big_10k = 0, big_50k = 0;
    int64_t skipped_blob_lines = 0, dup_tool_use_skipped = 0;
    std::vector<int64_t> out_sizes;
    Json derived_from = Json::array();
    Json first_shape = Json::object();
    std::string first_ts, last_ts;

    std::string line;
    while (std::getline(in, line)) {
        if ((lines & 255) == 0 && cancel && cancel->requested) throw std::runtime_error("CANCELLED");
        ++lines;
        if (line.empty()) continue;

        // Fast skip of gigantic non-semantic request-blob lines (can be 70+ MB per file)
        if ((line.find("\"type\":\"api-request-blob\"") != std::string::npos ||
             line.find("\"type\":\"file-history-snapshot\"") != std::string::npos ||
             line.find("\"type\":\"file-history-delta\"") != std::string::npos) &&
            line.find("\"type\":\"assistant\"") == std::string::npos &&
            line.find("\"type\":\"user\"") == std::string::npos) {
            ++skipped_blob_lines;
            continue;
        }

        Json o = Json::parse(line, nullptr, false);
        if (o.is_discarded() || !o.is_object()) { ++parse_errors; continue; }

        if (o.contains("timestamp") && o["timestamp"].is_string()) {
            const auto& ts = o["timestamp"].get_ref<const std::string&>();
            if (first_ts.empty()) first_ts = ts;
            last_ts = ts;
        }
        const std::string t = o.value("type", "");
        const std::string sub = o.value("subtype", "");

        if (t == "derived-from" && o.contains("sessions")) {
            derived_from.push_back(o["sessions"]);
        } else if (t == "api-request-shape" && first_shape.empty() && o.contains("shape") && o["shape"].is_object()) {
            const auto& sh = o["shape"];
            const int64_t sys_b = sh.contains("system") ? static_cast<int64_t>(sh["system"].dump().size()) : 0;
            int64_t tools_b = 0, tools_cnt = 0, mcp_cnt = 0, mig_cnt = 0;
            std::map<std::string, int64_t> by_grp;
            if (sh.contains("tools") && sh["tools"].is_array()) {
                tools_cnt = static_cast<int64_t>(sh["tools"].size());
                for (const auto& tl : sh["tools"]) {
                    if (!tl.is_object()) continue;
                    const int64_t tb = static_cast<int64_t>(tl.dump().size());
                    tools_b += tb;
                    const std::string nm = tl.value("name", "unknown");
                    if (nm.starts_with("mcp__")) {
                        ++mcp_cnt;
                        if (lower_st_tel(nm).find("migratool") != std::string::npos) ++mig_cnt;
                        const size_t p2 = nm.find("__", 5);
                        const std::string grp = (p2 != std::string::npos) ? nm.substr(0, p2) : "mcp";
                        by_grp[grp] += tb;
                    } else {
                        by_grp["builtin"] += tb;
                    }
                }
            }
            first_shape = {
                {"tools_count", tools_cnt},
                {"tools_bytes", tools_b},
                {"tools_est_tokens", tools_b / 4},
                {"system_bytes", sys_b},
                {"system_est_tokens", sys_b / 4},
                {"mcp_tools_loaded", mcp_cnt},
                {"migratool_tools_loaded", mig_cnt},
                {"schema_bytes_by_group", top_counter_json(by_grp, 12)}
            };
        } else if (t == "system" && sub == "compact_boundary") {
            ++compactions;
            had_cp = true;
            for (const auto& [rp, rvec] : all_ranges_read) {
                if (!edited_since_read.contains(rp)) ranges_before_cp[rp] = rvec;
            }
            seen_since_edit.clear();
            // Preserve edited_since_read across compact_boundary so post-edit reads are never mislabeled as amnesia!
        } else if (t == "assistant" && o.contains("message") && o["message"].is_object()) {
            const auto& msg = o["message"];
            const bool has_exp_id = msg.contains("id") && msg["id"].is_string() && !msg["id"].get<std::string>().empty();
            const std::string mid = has_exp_id ? msg["id"].get<std::string>() : o.value("uuid", "line_" + std::to_string(lines));
            const std::string model = msg.value("model", o.value("requestedModel", ""));
            if (!model.empty()) ++models[model];
            if (msg.contains("usage") && msg["usage"].is_object() &&
                msg["usage"].contains("input_tokens") && msg["usage"]["input_tokens"].is_number_integer() &&
                msg["usage"].contains("output_tokens") && msg["usage"]["output_tokens"].is_number_integer()) {
                const auto& u = msg["usage"];
                const int64_t inp = u.value("input_tokens", int64_t{0});
                const int64_t cc = u.value("cache_creation_input_tokens", int64_t{0});
                const int64_t cr = u.value("cache_read_input_tokens", int64_t{0});
                const int64_t out = u.value("output_tokens", int64_t{0});
                int64_t th = 0;
                if (u.contains("output_tokens_details") && u["output_tokens_details"].is_object()) {
                    th = u["output_tokens_details"].value("thinking_tokens", int64_t{0});
                }
                auto it = msg_usage.find(mid);
                if (it == msg_usage.end() || out >= it->second.out) {
                    msg_usage[mid] = MsgUsage{inp, cc, cr, out, th, has_exp_id};
                    const int64_t ctx = inp + cc + cr;
                    if (first_turn_ctx == 0 && ctx > 0) first_turn_ctx = ctx;
                    if (ctx > max_turn_ctx) max_turn_ctx = ctx;
                }
            }
            if (msg.contains("content") && msg["content"].is_array()) {
                for (const auto& blk : msg["content"]) {
                    if (!blk.is_object() || blk.value("type", "") != "tool_use") continue;
                    const std::string tuid = blk.value("id", "");
                    if (!tuid.empty() && !seen_tool_use_ids.insert(tuid).second) {
                        ++dup_tool_use_skipped;
                        continue;
                    }
                    const std::string nm = blk.value("name", "unknown");
                    ++tool_calls[nm];
                    msg_tools[mid].push_back(nm);
                    if (nm.starts_with("mcp__")) ++mcp_calls[nm];
                    if (lower_st_tel(nm).find("migratool") != std::string::npos) ++migratool_mcp;
                    const Json inp_obj = blk.contains("input") && blk["input"].is_object() ? blk["input"] : Json::object();
                    if (nm == "Bash" || nm == "PowerShell") {
                        tally_shell_commands(inp_obj.value("command", ""), cmd_counts, migratool_cli);
                    } else if (nm == "Read") {
                        const std::string fp = norm_path_tel(inp_obj.value("file_path", ""));
                        const std::string ext = ext_tel(fp);
                        ++read_exts[ext];
                        const int64_t off = inp_obj.contains("offset") && inp_obj["offset"].is_number_integer() ? inp_obj["offset"].get<int64_t>() : -1;
                        const int64_t lim = inp_obj.contains("limit") && inp_obj["limit"].is_number_integer() ? inp_obj["limit"].get<int64_t>() : -1;
                        const int64_t r_sl = (off >= 0) ? std::max<int64_t>(1, off) : -1;
                        const int64_t r_el = (off >= 0) ? (r_sl + std::max<int64_t>(1, lim > 0 ? lim : 2000) - 1) : ((lim > 0) ? lim : -1);
                        if (is_image_ext_tel(ext)) {
                            ++read_tax["image_read"];
                        } else if (!fp.empty()) {
                            auto sit = seen_since_edit.find(fp);
                            const bool in_since_edit = (sit != seen_since_edit.end());
                            if (read_paths[fp] == 0) {
                                ++read_tax["first_read"];
                            } else if (in_since_edit && sit->second.contains({off, lim})) {
                                ++read_tax["exact_dup_no_edit"];
                            } else if (edited_since_read.contains(fp)) {
                                ++read_tax["other_reread_or_post_edit"];
                                edited_since_read.erase(fp);
                            } else if (had_cp && ranges_before_cp.contains(fp) && !in_since_edit) {
                                bool overlaps_prior = false;
                                for (const auto& [ps, pe] : ranges_before_cp[fp]) {
                                    if (ranges_overlap_50pct_tel(ps, pe, r_sl, r_el)) { overlaps_prior = true; break; }
                                }
                                if (overlaps_prior) ++read_tax["post_compaction_reread"];
                                else ++read_tax["post_compaction_new_range_read"];
                            } else if (fp == last_read_path && off >= 0) {
                                ++read_tax["chunked_continuation_read"];
                            } else {
                                ++read_tax["other_reread_or_post_edit"];
                            }
                            ++read_paths[fp];
                            seen_since_edit[fp].insert({off, lim});
                            if (all_ranges_read[fp].size() < 256) all_ranges_read[fp].push_back({r_sl, r_el});
                            last_read_path = fp;
                        }
                    } else if (nm == "Edit" || nm == "Write" || nm == "MultiEdit") {
                        const std::string fp = norm_path_tel(inp_obj.value("file_path", ""));
                        if (!fp.empty()) {
                            seen_since_edit.erase(fp);
                            ranges_before_cp.erase(fp);
                            all_ranges_read.erase(fp);
                            edited_since_read.insert(fp);
                        }
                    }
                }
            }
        } else if (t == "user" && o.contains("message") && o["message"].is_object()) {
            const auto& msg = o["message"];
            if (msg.contains("content") && msg["content"].is_array()) {
                for (const auto& blk : msg["content"]) {
                    if (!blk.is_object() || blk.value("type", "") != "tool_result") continue;
                    if (blk.value("is_error", false)) ++tool_errors;
                    int64_t sz = 0;
                    if (blk.contains("content")) {
                        const auto& c = blk["content"];
                        if (c.is_string()) {
                            sz = static_cast<int64_t>(c.get_ref<const std::string&>().size());
                        } else if (c.is_array()) {
                            for (const auto& it : c) {
                                if (!it.is_object()) continue;
                                if (it.value("type", "") == "image" && it.contains("source") && it["source"].is_object()) {
                                    const int64_t b = it["source"].contains("data") && it["source"]["data"].is_string()
                                        ? static_cast<int64_t>(it["source"]["data"].get_ref<const std::string&>().size()) : 0;
                                    ++b64_imgs; b64_bytes += b; sz += b;
                                } else {
                                    sz += static_cast<int64_t>(it.dump().size());
                                }
                            }
                        } else {
                            sz = static_cast<int64_t>(c.dump().size());
                        }
                    }
                    out_sizes.push_back(sz);
                    if (sz > 10000) ++big_10k;
                    if (sz > 50000) ++big_50k;
                }
            }
        }
    }

    std::map<std::string, TurnBucket> cat_buckets;
    int64_t tot_in = 0, tot_cc = 0, tot_cr = 0, tot_out = 0, tot_th = 0;
    for (const auto& [mid, u] : msg_usage) {
        tot_in += u.inp; tot_cc += u.cc; tot_cr += u.cr; tot_out += u.out; tot_th += u.think;
        const auto tit = msg_tools.find(mid);
        std::string cat;
        int64_t msg_tc = 0;
        if (tit == msg_tools.end() || tit->second.empty()) {
            cat = "text_only";
        } else {
            const auto& tl = tit->second;
            msg_tc = static_cast<int64_t>(tl.size());
            if (std::any_of(tl.begin(), tl.end(), [](const auto& s) { return s == "Edit" || s == "Write" || s == "MultiEdit"; }))
                cat = "edit_write";
            else if (std::all_of(tl.begin(), tl.end(), [](const auto& s) { return s == "Read" || s == "Grep" || s == "Glob"; }))
                cat = "read_search_only";
            else if (std::all_of(tl.begin(), tl.end(), [](const auto& s) { return s == "Bash" || s == "PowerShell"; }))
                cat = "shell_only";
            else if (std::all_of(tl.begin(), tl.end(), [](const auto& s) { return s.starts_with("mcp__ccd_turn__") || s == "ToolSearch" || s == "EnterPlanMode" || s == "ExitPlanMode"; }))
                cat = "meta_plan_only";
            else
                cat = "mixed_tools";
        }
        if (out_msg_metrics && u.has_explicit_id) {
            (*out_msg_metrics)[mid] = ClaudeMsgMetric{u.inp, u.cc, u.cr, u.out, u.think, msg_tc, cat == "edit_write"};
        }
        auto& b = cat_buckets[cat];
        ++b.turns; b.input_tokens += u.inp + u.cc + u.cr; b.cached_tokens += u.cr;
        b.cache_creation_tokens += u.cc; b.output_tokens += u.out; b.reasoning_tokens += u.think;
    }

    int64_t total_tc = 0;
    for (const auto& [_, c] : tool_calls) total_tc += c;
    const int64_t tot_reads = tool_calls.contains("Read") ? tool_calls["Read"] : 0;
    const int64_t reread_cnt = std::max<int64_t>(0, tot_reads - static_cast<int64_t>(read_paths.size()) - read_tax["image_read"] - read_tax["post_compaction_new_range_read"]);
    const int64_t tot_msgs = static_cast<int64_t>(msg_usage.size());
    const int64_t edit_turns = cat_buckets.contains("edit_write") ? cat_buckets["edit_write"].turns : 0;
    const double non_edit_pct = pct_val(static_cast<double>(tot_msgs - edit_turns), static_cast<double>(tot_msgs));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    Json res = {
        {"platform", "claude"},
        {"file_path", path_text(file_path)},
        {"file_name", path_text(file_path.filename())},
        {"size_bytes", file_bytes},
        {"lines", lines},
        {"skipped_blob_lines", skipped_blob_lines},
        {"duplicate_tool_use_blocks_skipped", dup_tool_use_skipped},
        {"parse_errors", parse_errors},
        {"first_timestamp", first_ts},
        {"last_timestamp", last_ts},
        {"derived_from_count", derived_from.size()},
        {"models", top_counter_json(models, 10)},
        {"total_turns", tot_msgs},
        {"total_tool_calls", total_tc},
        {"tokens", {
            {"measured_responses", tot_msgs},
            {"input_tokens", tot_in},
            {"cache_creation_input_tokens", tot_cc},
            {"cache_read_input_tokens", tot_cr},
            {"output_tokens", tot_out},
            {"thinking_tokens", tot_th}
        }},
        {"first_turn_context_tokens", first_turn_ctx},
        {"max_turn_context_tokens", max_turn_ctx},
        {"compactions", compactions},
        {"api_shape", std::move(first_shape)},
        {"turn_categories", buckets_to_json(cat_buckets, tot_msgs, tot_in + tot_cc + tot_cr, tot_out, 0.0)},
        {"non_edit_turn_pct", non_edit_pct},
        {"edit_turns", edit_turns},
        {"tokens_per_edit_turn", edit_turns > 0 ? ((tot_in + tot_cc + tot_cr + tot_out) / edit_turns) : 0},
        {"top_tools", top_counter_json(tool_calls, 15)},
        {"top_commands", top_counter_json(cmd_counts, 15)},
        {"mcp_calls", top_counter_json(mcp_calls, 15)},
        {"migratool_mcp_calls", migratool_mcp},
        {"migratool_cli_calls", migratool_cli},
        {"tool_errors", tool_errors},
        {"base64_images", {{"count", b64_imgs}, {"bytes", b64_bytes}}},
        {"tool_outputs", quantiles_json(out_sizes)},
        {"outputs_over_10kb", big_10k},
        {"outputs_over_50kb", big_50k},
        {"read_distinct_paths", read_paths.size()},
        {"read_extensions", top_counter_json(read_exts, 12)},
        {"read_taxonomy", top_counter_json(read_tax, 10)},
        {"reread_pct", pct_val(static_cast<double>(reread_cnt), static_cast<double>(tot_reads))},
        {"duplicated_instruction_headings_count", 0},
        {"elapsed_ms", elapsed_ms}
    };
    res["recommendations"] = build_recommendations("claude", res);
    return res;
}

Json analyze_antigravity_file(const fs::path& file_path, Cancel* cancel) {
    const auto t0 = std::chrono::steady_clock::now();
    std::error_code ec;
    const int64_t file_bytes = static_cast<int64_t>(fs::file_size(native_path(file_path), ec));
    std::ifstream in(native_path(file_path), std::ios::binary);
    if (!in) throw std::runtime_error("SESSION_FILE_OPEN_FAILED: " + path_text(file_path));
    std::vector<char> io_buf(256 * 1024);
    in.rdbuf()->pubsetbuf(io_buf.data(), static_cast<std::streamsize>(io_buf.size()));

    static const std::set<std::string> kMetaTools = {"update_focus", "update_steps", "manage_task", "task_boundary"};
    std::map<std::string, int64_t> models, tool_calls, mcp_calls, cmd_counts, read_exts, read_tax;
    std::map<std::string, TurnBucket> cat_buckets;
    std::unordered_map<std::string, int64_t> seen_all_paths;
    std::unordered_map<std::string, std::vector<std::pair<int64_t, int64_t>>> all_ranges_read, ranges_before_latest_cp, ranges_since_cp;
    std::unordered_set<std::string> edited_since_read;
    std::unordered_map<std::string, std::set<std::tuple<int64_t, int64_t, int64_t>>> seen_since_edit_or_cp;
    std::string last_path;
    int64_t last_end = -1;

    int64_t lines = 0, parse_errors = 0, planner_resps = 0, checkpoints = 0, verified_compactions = 0, measured_responses = 0;
    int64_t tot_in = 0, tot_cr = 0, tot_out = 0, thinking_chars = 0;
    int64_t cp_in = 0, cp_cr = 0, cp_out = 0;
    int64_t first_turn_ctx = 0, max_turn_ctx = 0, prev_ctx = 0, ctx_before_pending_cp = 0;
    bool pending_cp_verify = false;
    int64_t migratool_mcp = 0, migratool_cli = 0, cmd_nonzero = 0, big_10k = 0, big_50k = 0;
    std::vector<int64_t> out_sizes;
    std::string first_ts, last_ts;

    std::string line;
    while (std::getline(in, line)) {
        if ((lines & 255) == 0 && cancel && cancel->requested) throw std::runtime_error("CANCELLED");
        ++lines;
        if (line.empty()) continue;
        Json o = Json::parse(line, nullptr, false);
        if (o.is_discarded() || !o.is_object()) { ++parse_errors; continue; }

        if (o.contains("created_at") && o["created_at"].is_string()) {
            const auto& ts = o["created_at"].get_ref<const std::string&>();
            if (first_ts.empty()) first_ts = ts;
            last_ts = ts;
        }
        const std::string t = o.value("type", "");
        const auto read_ag_usage = [&](int64_t& out_in, int64_t& out_cr, int64_t& out_out, bool& has_measured) {
            const Json* tu = (o.contains("metadata") && o["metadata"].is_object() &&
                              o["metadata"].contains("token_usage") && o["metadata"]["token_usage"].is_object())
                ? &o["metadata"]["token_usage"] : &o;
            has_measured =
                (tu->contains("input_tokens") && (*tu)["input_tokens"].is_number_integer() &&
                 tu->contains("output_tokens") && (*tu)["output_tokens"].is_number_integer()) ||
                (o.contains("input_tokens") && o["input_tokens"].is_number_integer() &&
                 o.contains("output_tokens") && o["output_tokens"].is_number_integer());
            out_in = tu->value("input_tokens", o.value("input_tokens", int64_t{0}));
            out_cr = tu->value("cache_read_tokens", o.value("cache_read_tokens", int64_t{0}));
            out_out = tu->value("output_tokens", o.value("output_tokens", int64_t{0}));
        };
        if (t == "CHECKPOINT") {
            ++checkpoints;
            for (const auto& [fp, rvec] : all_ranges_read) {
                if (!edited_since_read.contains(fp)) ranges_before_latest_cp[fp] = rvec;
            }
            seen_since_edit_or_cp.clear();
            ranges_since_cp.clear();
            // IMPORTANT: Do NOT clear edited_since_read at CHECKPOINT! Post-edit rereads after a checkpoint are justified verification, not amnesia.
            if (prev_ctx > 0 && !pending_cp_verify) {
                ctx_before_pending_cp = prev_ctx;
                pending_cp_verify = true;
            }
            int64_t ci = 0, ccr = 0, co = 0;
            bool cp_has_measured = false;
            read_ag_usage(ci, ccr, co, cp_has_measured);
            cp_in += ci; cp_cr += ccr; cp_out += co;
        } else if (t == "PLANNER_RESPONSE") {
            ++planner_resps;
            std::string model = o.value("model", "");
            if (model.empty() && o.contains("metadata") && o["metadata"].is_object()) {
                model = o["metadata"].value("model", "");
            }
            if (!model.empty()) ++models[model];
            int64_t inp = 0, cr = 0, out = 0;
            bool has_measured = false;
            read_ag_usage(inp, cr, out, has_measured);
            if (has_measured) ++measured_responses;
            tot_in += inp; tot_cr += cr; tot_out += out;
            if (o.contains("thinking") && o["thinking"].is_string()) {
                thinking_chars += static_cast<int64_t>(o["thinking"].get_ref<const std::string&>().size());
            } else if (o.contains("planner_response") && o["planner_response"].is_object() &&
                       o["planner_response"].contains("thinking") && o["planner_response"]["thinking"].is_string()) {
                thinking_chars += static_cast<int64_t>(o["planner_response"]["thinking"].get_ref<const std::string&>().size());
            }
            const int64_t ctx = inp + cr;
            if (first_turn_ctx == 0 && ctx > 0) first_turn_ctx = ctx;
            if (ctx > max_turn_ctx) max_turn_ctx = ctx;
            if (pending_cp_verify && ctx > 0) {
                if (static_cast<double>(ctx) < static_cast<double>(ctx_before_pending_cp) * 0.85) {
                    ++verified_compactions;
                }
                pending_cp_verify = false;
            }
            if (ctx > 0) prev_ctx = ctx;

            std::vector<std::string> names, non_meta;
            const Json* tc_arr = nullptr;
            if (o.contains("tool_calls") && o["tool_calls"].is_array()) tc_arr = &o["tool_calls"];
            else if (o.contains("planner_response") && o["planner_response"].is_object() &&
                     o["planner_response"].contains("tool_calls") && o["planner_response"]["tool_calls"].is_array()) {
                tc_arr = &o["planner_response"]["tool_calls"];
            }
            if (tc_arr) {
                for (const auto& tc : *tc_arr) {
                    if (!tc.is_object()) continue;
                    const std::string nm = tc.value("name", "unknown");
                    names.push_back(nm);
                    if (!kMetaTools.contains(nm)) non_meta.push_back(nm);
                    ++tool_calls[nm];
                    const Json a = (tc.contains("args") && tc["args"].is_object()) ? tc["args"]
                        : ((tc.contains("arguments") && tc["arguments"].is_object()) ? tc["arguments"] : Json::object());
                    if (nm == "call_mcp_tool") {
                        const std::string srv = a.value("ServerName", "");
                        const std::string tn = a.value("ToolName", "");
                        ++mcp_calls[srv + ":" + tn];
                        if (lower_st_tel(srv).find("migratool") != std::string::npos) ++migratool_mcp;
                    } else if (lower_st_tel(nm).find("migratool") != std::string::npos) {
                        ++migratool_mcp;
                    } else if (nm == "run_command") {
                        tally_shell_commands(a.value("CommandLine", ""), cmd_counts, migratool_cli);
                    } else if (nm == "read_file" || nm == "view_file") {
                        const std::string fp = norm_path_tel(a.value("Path", a.value("AbsolutePath", "")));
                        const std::string ext = ext_tel(fp);
                        ++read_exts[ext];
                        const int64_t sl = a.contains("StartLine") && a["StartLine"].is_number_integer() ? a["StartLine"].get<int64_t>() : -1;
                        const int64_t el = a.contains("EndLine") && a["EndLine"].is_number_integer() ? a["EndLine"].get<int64_t>() : -1;
                        const int64_t bo = a.contains("ByteOffset") && a["ByteOffset"].is_number_integer() ? a["ByteOffset"].get<int64_t>() : -1;
                        if (is_image_ext_tel(ext)) {
                            ++read_tax["image_read"];
                        } else if (!fp.empty()) {
                            const auto sig = std::make_tuple(sl, el, bo);
                            auto sit = seen_since_edit_or_cp.find(fp);
                            const bool in_since = (sit != seen_since_edit_or_cp.end());
                            bool overlaps_since_cp = false;
                            if (ranges_since_cp.contains(fp)) {
                                for (const auto& [ss, se] : ranges_since_cp[fp]) {
                                    if (ranges_overlap_50pct_tel(ss, se, sl, el)) { overlaps_since_cp = true; break; }
                                }
                            }
                            if (seen_all_paths[fp] == 0) {
                                ++read_tax["first_read_in_session"];
                            } else if (in_since && sit->second.contains(sig)) {
                                ++read_tax["exact_dup_no_edit_no_cp"];
                            } else if (edited_since_read.contains(fp)) {
                                ++read_tax["post_edit_reread"];
                                edited_since_read.erase(fp);
                            } else if (ranges_before_latest_cp.contains(fp) && !overlaps_since_cp) {
                                bool overlaps_prior = false;
                                for (const auto& [ps, pe] : ranges_before_latest_cp[fp]) {
                                    if (ranges_overlap_50pct_tel(ps, pe, sl, el)) { overlaps_prior = true; break; }
                                }
                                if (overlaps_prior) ++read_tax["post_compaction_amnesia_reread"];
                                else ++read_tax["post_compaction_new_range_read"];
                            } else if (fp == last_path && (bo >= 0 || (sl >= 0 && last_end >= 0 && sl >= last_end - 20))) {
                                ++read_tax["chunked_continuation_read"];
                            } else {
                                ++read_tax["different_range_same_file"];
                            }
                            ++seen_all_paths[fp];
                            seen_since_edit_or_cp[fp].insert(sig);
                            if (all_ranges_read[fp].size() < 256) all_ranges_read[fp].push_back({sl, el});
                            if (!ranges_before_latest_cp.empty() && ranges_since_cp[fp].size() < 256) {
                                ranges_since_cp[fp].push_back({sl, el});
                            }
                            last_path = fp;
                            last_end = el;
                        }
                    } else if (nm == "edit_file" || nm == "write_file" || nm == "replace_file_content" || nm == "multi_replace_file_content") {
                        const std::string fp = norm_path_tel(a.value("Path", a.value("TargetFile", "")));
                        if (!fp.empty()) {
                            seen_since_edit_or_cp.erase(fp);
                            ranges_before_latest_cp.erase(fp);
                            ranges_since_cp.erase(fp);
                            all_ranges_read.erase(fp);
                            edited_since_read.insert(fp);
                        }
                    }
                }
            }

            std::string cat;
            if (names.empty()) cat = "text_only";
            else if (non_meta.empty()) cat = "meta_only";
            else if (std::any_of(non_meta.begin(), non_meta.end(), [](const auto& s) {
                return s == "edit_file" || s == "write_file" || s == "replace_file_content" || s == "multi_replace_file_content";
            })) cat = "edit_write";
            else if (std::all_of(non_meta.begin(), non_meta.end(), [](const auto& s) {
                return s == "read_file" || s == "view_file" || s == "grep_search" || s == "find_by_name";
            })) cat = "read_search_only";
            else if (std::all_of(non_meta.begin(), non_meta.end(), [](const auto& s) { return s == "run_command"; }))
                cat = "run_command_only";
            else cat = "mixed_tools";

            auto& b = cat_buckets[cat];
            ++b.turns; b.input_tokens += inp; b.cached_tokens += cr; b.output_tokens += out;
        } else if (t == "GENERIC" && o.contains("content") && o["content"].is_string()) {
            const auto& c = o["content"].get_ref<const std::string&>();
            const int64_t sz = static_cast<int64_t>(c.size());
            out_sizes.push_back(sz);
            if (sz > 10000) ++big_10k;
            if (sz > 50000) ++big_50k;
            if (c.find("Command exited with code ") != std::string::npos && c.find("Command exited with code 0") == std::string::npos) {
                ++cmd_nonzero;
            }
        }
    }

    int64_t total_tc = 0;
    for (const auto& [_, c] : tool_calls) total_tc += c;
    const int64_t tot_reads = (tool_calls.contains("read_file") ? tool_calls["read_file"] : 0) +
                              (tool_calls.contains("view_file") ? tool_calls["view_file"] : 0);
    const int64_t rereads = read_tax["post_compaction_amnesia_reread"] + read_tax["chunked_continuation_read"] +
                            read_tax["different_range_same_file"] + read_tax["post_edit_reread"] + read_tax["exact_dup_no_edit_no_cp"];
    const int64_t true_redundant_rereads = read_tax["post_compaction_amnesia_reread"] + read_tax["exact_dup_no_edit_no_cp"];
    const int64_t edit_turns = cat_buckets.contains("edit_write") ? cat_buckets["edit_write"].turns : 0;
    const double non_edit_pct = pct_val(static_cast<double>(planner_resps - edit_turns), static_cast<double>(planner_resps));
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();

    Json res = {
        {"platform", "antigravity"},
        {"file_path", path_text(file_path)},
        {"file_name", path_text(file_path.filename())},
        {"size_bytes", file_bytes},
        {"lines", lines},
        {"parse_errors", parse_errors},
        {"first_timestamp", first_ts},
        {"last_timestamp", last_ts},
        {"models", top_counter_json(models, 10)},
        {"total_turns", planner_resps},
        {"total_tool_calls", total_tc},
        {"tokens", {
            {"measured_responses", measured_responses},
            {"input_tokens", tot_in},
            {"cache_read_tokens", tot_cr},
            {"output_tokens", tot_out},
            {"thinking_tokens_est", thinking_chars / 4},
            {"checkpoint_input_tokens", cp_in},
            {"checkpoint_cache_read_tokens", cp_cr},
            {"checkpoint_output_tokens", cp_out}
        }},
        {"first_turn_context_tokens", first_turn_ctx},
        {"max_turn_context_tokens", max_turn_ctx},
        {"compactions", checkpoints},
        {"verified_compactions", verified_compactions},
        {"turn_categories", buckets_to_json(cat_buckets, planner_resps, tot_in, tot_out, 0.0)},
        {"non_edit_turn_pct", non_edit_pct},
        {"edit_turns", edit_turns},
        {"tokens_per_edit_turn", edit_turns > 0 ? ((tot_in + tot_cr + tot_out) / edit_turns) : 0},
        {"top_tools", top_counter_json(tool_calls, 15)},
        {"top_commands", top_counter_json(cmd_counts, 15)},
        {"mcp_calls", top_counter_json(mcp_calls, 15)},
        {"migratool_mcp_calls", migratool_mcp},
        {"migratool_cli_calls", migratool_cli},
        {"tool_errors", cmd_nonzero},
        {"tool_outputs", quantiles_json(out_sizes)},
        {"outputs_over_10kb", big_10k},
        {"outputs_over_50kb", big_50k},
        {"read_distinct_paths", seen_all_paths.size()},
        {"read_extensions", top_counter_json(read_exts, 12)},
        {"read_taxonomy", top_counter_json(read_tax, 10)},
        {"reread_pct", pct_val(static_cast<double>(rereads), static_cast<double>(tot_reads))},
        {"true_redundant_reread_pct", pct_val(static_cast<double>(true_redundant_rereads), static_cast<double>(tot_reads))},
        {"duplicated_instruction_headings_count", 0},
        {"elapsed_ms", elapsed_ms}
    };
    res["recommendations"] = build_recommendations("antigravity", res);
    return res;
}

std::string ab_verdict_tier(double savings_pct) {
    if (savings_pct < 0.0) return "REGRESSION";
    if (savings_pct < 5.0) return "MARGINAL_LT_5PCT";
    if (savings_pct < 15.0) return "MODEST_5_TO_15PCT";
    if (savings_pct < 30.0) return "CONSIDERABLE_15_TO_30PCT";
    if (savings_pct < 50.0) return "EXCELLENT_30_TO_50PCT";
    return "EXTRAORDINARY_GT_50PCT_VERIFY_PARITY";
}

Json audit_instruction_files(const std::optional<Project>& p, const Json& args) {
    std::vector<fs::path> files;
    if (args.contains("paths") && args["paths"].is_array()) {
        for (const auto& entry : args["paths"]) {
            if (!entry.is_string()) continue;
            fs::path fp(wide(entry.get<std::string>()));
            if (p.has_value() && !fp.is_absolute()) fp = p->resolve_confined(entry.get<std::string>(), true, nullptr, nullptr, false, false);
            std::error_code ec;
            if (fs::is_regular_file(native_path(fp), ec)) files.push_back(fp);
        }
    } else if (p.has_value()) {
        static const char* kCandidates[] = {"AGENTS.md", "CLAUDE.md", ".cursorrules", "GEMINI.md", ".github/copilot-instructions.md"};
        std::set<std::wstring> seen;
        auto check_dir = [&](const fs::path& dir) {
            for (const char* nm : kCandidates) {
                fs::path cand = dir / wide(nm);
                std::error_code ec;
                if (fs::is_regular_file(native_path(cand), ec)) {
                    fs::path canon = canonical_win32_path(cand);
                    if (seen.insert(canon.wstring()).second) files.push_back(canon);
                }
            }
        };
        check_dir(p->directory());
        for (const auto& r : p->config.value("roots", Json::array())) {
            if (r.is_object() && r.contains("path") && r["path"].is_string()) {
                check_dir(p->resolve(r["path"].get<std::string>()));
            }
        }
    }

    struct EnforceableRule { const char* id; const char* keyword; const char* deterministic_tool; };
    static const EnforceableRule kRules[] = {
        {"NO_MOCK_OR_STUB", "mock", "code_audit(action='gate_check' / 'scan_incremental')"},
        {"NO_FORCE_DELETE", "remove_all", "code_audit + multiagent_coordinator (Papelera/cuarentena)"},
        {"NO_UNVERIFIED_CLAIM", "verified", "code_audit(action='verify_claim') + run_verified"},
        {"FILE_LOCK_COORDINATION", "worktree", "worktree_inventory + workstream file intents"},
        {"BUILD_MANIFEST_TRACE", "sha256", "build_canonical + storage_audit"},
        {"TOOLCHAIN_PATHS", "d:\\devtools", "env_tools(action='summary'/'query') bajo demanda (evita tabla estática en prompt)"},
    };

    Json items = Json::array();
    int64_t total_bytes = 0, total_lines = 0;
    int total_dups = 0;
    for (const auto& fp : files) {
        const std::string content = read_text(fp, 4 * 1024 * 1024);
        int64_t lcount = 0;
        for (char c : content) if (c == '\n') ++lcount;
        if (!content.empty() && content.back() != '\n') ++lcount;
        int total_h = 0;
        std::map<std::string, int> dups;
        scan_markdown_headings(content, total_h, dups);
        const std::string low = lower_st_tel(content);
        Json offloadable = Json::array();
        for (const auto& er : kRules) {
            if (low.find(er.keyword) != std::string::npos) {
                offloadable.push_back({{"rule_class", er.id}, {"deterministic_enforcer", er.deterministic_tool}});
            }
        }
        Json dup_j = Json::object();
        for (const auto& [k, v] : dups) dup_j[k] = v;
        total_bytes += static_cast<int64_t>(content.size());
        total_lines += lcount;
        total_dups += static_cast<int>(dups.size());
        items.push_back({
            {"path", path_text(fp)},
            {"bytes", content.size()},
            {"lines", lcount},
            {"est_tokens_per_turn", content.size() / 4},
            {"exceeds_200_line_guideline", lcount > 200},
            {"headings_count", total_h},
            {"duplicated_headings_count", dups.size()},
            {"duplicated_headings", std::move(dup_j)},
            {"rules_offloadable_to_migratool", std::move(offloadable)}
        });
    }
    return {
        {"schema", "migratool.session_audit.instructions/1"},
        {"ok", true},
        {"files_audited", items.size()},
        {"total_bytes", total_bytes},
        {"total_lines", total_lines},
        {"total_est_tokens_per_turn", total_bytes / 4},
        {"total_duplicated_headings", total_dups},
        {"items", std::move(items)}
    };
}

fs::path user_profile_dir_tel() {
    wchar_t buf[32768]{};
    const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", buf, 32768);
    if (n > 0 && n < 32768) return fs::path(std::wstring(buf, n));
    return {};
}

std::string current_exe_path_tel() {
    wchar_t buf[32768]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, 32768);
    if (n > 0 && n < 32768) return path_text(fs::path(std::wstring(buf, n)));
    return "migratool-cli.exe";
}

std::string norm_server_key_tel(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) {
        if (c == '-' || c == '_' || c == ' ') continue;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

Json find_duplicate_server_names(const std::vector<std::string>& names) {
    std::map<std::string, std::vector<std::string>> grouped;
    for (const auto& nm : names) grouped[norm_server_key_tel(nm)].push_back(nm);
    Json dups = Json::array();
    for (const auto& [norm, vec] : grouped) {
        if (vec.size() > 1) dups.push_back({{"normalized", norm}, {"servers", vec}});
    }
    return dups;
}

std::string trim_sv_tel(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(0, 1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

std::string unquote_toml_str(std::string s) {
    s = trim_sv_tel(std::move(s));
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        const bool dq = (s.front() == '"');
        s = s.substr(1, s.size() - 2);
        if (dq) {
            std::string out;
            out.reserve(s.size());
            for (size_t i = 0; i < s.size(); ++i) {
                if (s[i] == '\\' && i + 1 < s.size()) {
                    ++i;
                    if (s[i] == '\\' || s[i] == '"') out.push_back(s[i]);
                    else { out.push_back('\\'); out.push_back(s[i]); }
                } else {
                    out.push_back(s[i]);
                }
            }
            return out;
        }
    }
    return s;
}

Json inspect_migratool_args_flags(const std::string& cmd, const std::vector<std::string>& arg_list) {
    std::error_code ec;
    const bool cmd_exists = !cmd.empty() && fs::is_regular_file(native_path(fs::path(wide(cmd))), ec);
    std::string profile = "full_default";
    bool compact_wire = false;
    bool auto_cwd = false;
    for (size_t i = 0; i < arg_list.size(); ++i) {
        const std::string& a = arg_list[i];
        if (a == "--profile" && i + 1 < arg_list.size()) profile = lower_st_tel(arg_list[i + 1]);
        else if (a.starts_with("--profile=")) profile = lower_st_tel(a.substr(10));
        else if (a == "--compact-wire") compact_wire = true;
        else if (a == "--auto-cwd") auto_cwd = true;
    }
    return {
        {"command", cmd},
        {"command_exists_on_disk", cmd_exists},
        {"args", arg_list},
        {"profile", profile},
        {"uses_core_profile", profile == "core" || profile == "slim"},
        {"uses_compact_wire", compact_wire},
        {"uses_auto_cwd", auto_cwd}
    };
}

// Sanitized read-only MCP & instruction readiness audit (never reads or exposes env vars, keys, or tokens).
Json audit_host_readiness(const std::optional<Project>& p, const Json& args) {
    const fs::path home = user_profile_dir_tel();
    const std::string rec_exe = args.value("migratool_exe", current_exe_path_tel());

    auto resolve_opt_path = [&](const char* arg_key, const fs::path& def_path) -> fs::path {
        if (args.contains(arg_key) && args[arg_key].is_string()) {
            const std::string v = args[arg_key].get<std::string>();
            return v.empty() ? fs::path{} : fs::path(wide(v));
        }
        return def_path;
    };

    const fs::path codex_toml = resolve_opt_path("codex_config", home.empty() ? fs::path{} : (home / L".codex" / L"config.toml"));
    const fs::path claude_json = resolve_opt_path("claude_json", home.empty() ? fs::path{} : (home / L".claude.json"));
    const fs::path claude_settings = resolve_opt_path("claude_settings", home.empty() ? fs::path{} : (home / L".claude" / L"settings.json"));
    const fs::path agy_current = home.empty() ? fs::path{} : (home / L".gemini" / L"config" / L"mcp_config.json");
    const fs::path agy_legacy = home.empty() ? fs::path{} : (home / L".gemini" / L"antigravity" / L"mcp_config.json");
    std::error_code agy_ec;
    const fs::path agy_mcp = resolve_opt_path("antigravity_mcp_config",
        (!agy_current.empty() && fs::is_regular_file(native_path(agy_current), agy_ec)) ? agy_current : agy_legacy);

    Json issues = Json::array();
    auto add_issue = [&](const std::string& id, const std::string& platform, const std::string& severity,
                         const std::string& detail, const std::string& fix) {
        issues.push_back({{"id", id}, {"platform", platform}, {"severity", severity}, {"detail", detail}, {"recommended_fix", fix}});
    };

    // 1. Codex config.toml (sanitized TOML header + command/args parser; ignores env/bearer/headers)
    Json codex_rep = {{"config_path", path_text(codex_toml)}, {"exists", false}, {"total_mcp_servers", 0}, {"migratool_registered", false}};
    {
        std::error_code ec;
        if (!codex_toml.empty() && fs::is_regular_file(native_path(codex_toml), ec)) {
            codex_rep["exists"] = true;
            const std::string text = read_text(codex_toml, 2 * 1024 * 1024);
            std::istringstream iss(text);
            std::string ln;
            std::string cur_srv;
            bool in_env_subtable = false;
            std::vector<std::string> srv_names;
            std::set<std::string> srv_seen;
            std::string mig_cmd;
            std::vector<std::string> mig_args;
            while (std::getline(iss, ln)) {
                std::string t = trim_sv_tel(ln);
                if (t.empty() || t[0] == '#') continue;
                if (t.front() == '[' && t.back() == ']') {
                    const std::string hdr = trim_sv_tel(t.substr(1, t.size() - 2));
                    in_env_subtable = false;
                    cur_srv.clear();
                    if (hdr.starts_with("mcp_servers.")) {
                        std::string rest = hdr.substr(12);
                        const size_t dot = rest.find('.');
                        const std::string sname = unquote_toml_str(dot == std::string::npos ? rest : rest.substr(0, dot));
                        if (dot != std::string::npos) {
                            in_env_subtable = true;
                        } else {
                            cur_srv = sname;
                            if (srv_seen.insert(sname).second) srv_names.push_back(sname);
                        }
                    }
                    continue;
                }
                if (cur_srv.empty() || in_env_subtable) continue;
                if (lower_st_tel(cur_srv).find("migratool") == std::string::npos) continue;
                const size_t eq = t.find('=');
                if (eq == std::string::npos) continue;
                const std::string k = trim_sv_tel(t.substr(0, eq));
                const std::string v = trim_sv_tel(t.substr(eq + 1));
                if (k == "command") {
                    mig_cmd = unquote_toml_str(v);
                } else if (k == "args" && v.size() >= 2 && v.front() == '[' && v.back() == ']') {
                    auto arr = Json::parse(v, nullptr, false);
                    if (arr.is_array()) {
                        for (const auto& el : arr) if (el.is_string()) mig_args.push_back(el.get<std::string>());
                    } else {
                        // Simple comma split fallback for single-quoted TOML arrays
                        std::istringstream aiss(v.substr(1, v.size() - 2));
                        std::string tok;
                        while (std::getline(aiss, tok, ',')) {
                            std::string u = unquote_toml_str(tok);
                            if (!u.empty()) mig_args.push_back(u);
                        }
                    }
                }
            }
            const bool mig_reg = std::any_of(srv_names.begin(), srv_names.end(),
                                             [](const auto& s) { return lower_st_tel(s).find("migratool") != std::string::npos; });
            Json dups = find_duplicate_server_names(srv_names);
            codex_rep["total_mcp_servers"] = srv_names.size();
            codex_rep["server_names"] = srv_names;
            codex_rep["duplicate_server_names"] = dups;
            codex_rep["migratool_registered"] = mig_reg;
            if (mig_reg) {
                Json mcfg = inspect_migratool_args_flags(mig_cmd, mig_args);
                if (!mcfg.value("command_exists_on_disk", false)) {
                    add_issue("HOST-CODEX-STALE-EXE", "codex", "P0",
                              "Migratool en config.toml apunta a un binario inexistente: " + mig_cmd,
                              "Actualizar command en ~/.codex/config.toml al binario verificado.");
                }
                if (!mcfg.value("uses_core_profile", false)) {
                    add_issue("HOST-CODEX-FULL-PROFILE", "codex", "P1",
                              "Migratool en Codex no usa --profile core (perfil actual: " + mcfg.value("profile", "") + ").",
                              "Usar args = ['mcp', '--profile', 'core', '--compact-wire'] (<4 KB / <1000 tok).");
                }
                codex_rep["migratool_config"] = std::move(mcfg);
            } else {
                add_issue("HOST-CODEX-MIGRATOOL-MISSING", "codex", "P0",
                          "Migratool no está registrado en ~/.codex/config.toml (explica 0 llamadas MCP en sesiones Codex).",
                          "Añadir [mcp_servers.migratool] con --profile core --compact-wire.");
            }
            if (!dups.empty()) {
                add_issue("HOST-CODEX-DUPLICATE-MCP", "codex", "P1",
                          "Servidores MCP duplicados detectados en config.toml: " + dups.dump(),
                          "Eliminar entradas duplicadas para reducir la sobrecarga de esquema en Turno 1.");
            }
            if (srv_names.size() >= 10) {
                add_issue("HOST-CODEX-MCP-BLOAT", "codex", "P1",
                          std::to_string(srv_names.size()) + " servidores MCP globales activos en Codex.",
                          "Desactivar servidores ociosos (p. ej. CAD/3D fuera de proyectos 3D) para recortar el contexto inicial.");
            }
        }
    }

    // Helper for JSON mcpServers files (Claude & Antigravity; extracts ONLY names, command, args — NEVER env!)
    auto inspect_json_mcp_file = [&](const fs::path& cfg_path, const std::string& plat, bool include_project_scoped) -> Json {
        Json rep = {{"config_path", path_text(cfg_path)}, {"exists", false}, {"total_mcp_servers", 0}, {"migratool_registered", false}};
        std::error_code ec;
        if (cfg_path.empty() || !fs::is_regular_file(native_path(cfg_path), ec)) return rep;
        rep["exists"] = true;
        auto j = Json::parse(read_text(cfg_path, 4 * 1024 * 1024), nullptr, false);
        if (!j.is_object()) { rep["parse_error"] = true; return rep; }

        std::vector<std::string> srv_names;
        std::set<std::string> srv_seen;
        bool mig_reg = false;
        std::string mig_cmd;
        std::vector<std::string> mig_args;
        bool mig_disabled = false;

        auto scan_servers_obj = [&](const Json& obj) {
            if (!obj.is_object()) return;
            for (auto it = obj.begin(); it != obj.end(); ++it) {
                const std::string nm = it.key();
                if (srv_seen.insert(nm).second) srv_names.push_back(nm);
                if (lower_st_tel(nm).find("migratool") != std::string::npos && it.value().is_object()) {
                    mig_reg = true;
                    mig_cmd = it.value().value("command", "");
                    mig_disabled = it.value().value("disabled", false);
                    mig_args.clear();
                    if (it.value().contains("args") && it.value()["args"].is_array()) {
                        for (const auto& a : it.value()["args"]) if (a.is_string()) mig_args.push_back(a.get<std::string>());
                    }
                }
            }
        };

        if (j.contains("mcpServers")) scan_servers_obj(j["mcpServers"]);
        int project_scoped_servers = 0;
        if (include_project_scoped && j.contains("projects") && j["projects"].is_object()) {
            for (auto it = j["projects"].begin(); it != j["projects"].end(); ++it) {
                if (it.value().is_object() && it.value().contains("mcpServers") && it.value()["mcpServers"].is_object()) {
                    project_scoped_servers += static_cast<int>(it.value()["mcpServers"].size());
                    scan_servers_obj(it.value()["mcpServers"]);
                }
            }
        }
        Json dups = find_duplicate_server_names(srv_names);
        rep["total_mcp_servers"] = srv_names.size();
        rep["server_names"] = srv_names;
        rep["duplicate_server_names"] = dups;
        rep["migratool_registered"] = mig_reg;
        if (include_project_scoped) rep["project_scoped_mcp_entries"] = project_scoped_servers;
        if (mig_reg) {
            Json mcfg = inspect_migratool_args_flags(mig_cmd, mig_args);
            mcfg["disabled"] = mig_disabled;
            if (!mcfg.value("command_exists_on_disk", false)) {
                add_issue("HOST-" + lower_st_tel(plat) + "-STALE-EXE", plat, "P0",
                          "Migratool en " + path_text(cfg_path.filename()) + " apunta a un binario inexistente/obsoleto: " + mig_cmd,
                          "Actualizar command a la ruta real del binario compilado.");
            }
            if (!mcfg.value("uses_core_profile", false)) {
                add_issue("HOST-" + lower_st_tel(plat) + "-FULL-PROFILE", plat, "P1",
                          "Migratool en " + plat + " carga perfil '" + mcfg.value("profile", "") + "' (71 herramientas, ~21.5 KB) en vez de --profile core (12 herramientas, <4 KB).",
                          "Cambiar args a ['mcp', '--profile', 'core', '--compact-wire'].");
            }
            if (!mcfg.value("uses_compact_wire", false)) {
                add_issue("HOST-" + lower_st_tel(plat) + "-NO-COMPACT-WIRE", plat, "P2",
                          "Migratool en " + plat + " no activa --compact-wire (duplica structuredContent en respuestas JSON-RPC).",
                          "Añadir '--compact-wire' a args para reducir ~47% el tráfico de respuestas MCP.");
            }
            rep["migratool_config"] = std::move(mcfg);
        }
        if (!dups.empty()) {
            add_issue("HOST-" + lower_st_tel(plat) + "-DUPLICATE-MCP", plat, "P1",
                      "Servidores MCP duplicados en " + plat + ": " + dups.dump(),
                      "Consolidar entradas duplicadas.");
        }
        if (srv_names.size() >= 10) {
            add_issue("HOST-" + lower_st_tel(plat) + "-MCP-BLOAT", plat, "P1",
                      std::to_string(srv_names.size()) + " servidores MCP registrados en " + plat + ".",
                      "Mantener activos solo los servidores necesarios por proyecto para reducir tokens del Turno 1.");
        }
        return rep;
    };

    // 2. Claude Code (~/.claude.json & ~/.claude/settings.json)
    Json claude_j_rep = inspect_json_mcp_file(claude_json, "claude", true);
    Json claude_s_rep = inspect_json_mcp_file(claude_settings, "claude", false);
    const bool claude_has_mig = claude_j_rep.value("migratool_registered", false) || claude_s_rep.value("migratool_registered", false);
    if ((claude_j_rep.value("exists", false) || claude_s_rep.value("exists", false)) && !claude_has_mig) {
        add_issue("HOST-CLAUDE-MIGRATOOL-MISSING", "claude", "P0",
                  "Migratool no está registrado en ~/.claude.json ni ~/.claude/settings.json (explica 0 llamadas MCP en sesiones Claude).",
                  "Registrar migratool en mcpServers con ['mcp', '--profile', 'core', '--compact-wire'].");
    }

    // 3. Antigravity (current ~/.gemini/config/mcp_config.json or legacy ~/.gemini/antigravity/mcp_config.json)
    Json agy_rep = inspect_json_mcp_file(agy_mcp, "antigravity", false);
    if (!args.contains("antigravity_mcp_config") && agy_mcp == agy_current && !agy_legacy.empty()) {
        std::error_code ec;
        agy_rep["legacy_config_present"] = fs::is_regular_file(native_path(agy_legacy), ec);
    }
    if (agy_rep.value("exists", false) && !agy_rep.value("migratool_registered", false)) {
        add_issue("HOST-AGY-MIGRATOOL-MISSING", "antigravity", "P0",
                  "Migratool no está registrado en la configuración de Antigravity inspeccionada.",
                  "Registrar migratool en mcpServers con ['mcp', '--profile', 'core', '--compact-wire'].");
    }

    // 4. Host global instruction files audit
    Json inst_paths = Json::array();
    if (args.contains("instruction_paths") && args["instruction_paths"].is_array()) {
        inst_paths = args["instruction_paths"];
    } else if (!home.empty()) {
        for (const fs::path& cand : {home / L".codex" / L"AGENTS.md", home / L".claude" / L"CLAUDE.md", home / L".gemini" / L"GEMINI.md"}) {
            std::error_code ec;
            if (fs::is_regular_file(native_path(cand), ec)) inst_paths.push_back(path_text(cand));
        }
        if (p.has_value()) {
            for (const char* nm : {"AGENTS.md", "CLAUDE.md"}) {
                const fs::path pc = p->directory() / wide(nm);
                std::error_code ec;
                if (fs::is_regular_file(native_path(pc), ec)) inst_paths.push_back(path_text(pc));
            }
        }
    }
    Json inst_audit = audit_instruction_files(p, {{"paths", inst_paths}});
    for (const auto& it : inst_audit.value("items", Json::array())) {
        if (it.value("duplicated_headings_count", 0) > 0) {
            add_issue("HOST-INST-DUP-HEADINGS", "instructions", "P1",
                      "Encabezados duplicados (" + std::to_string(it.value("duplicated_headings_count", 0)) + ") en " + it.value("path", ""),
                      "Deduplicar secciones repetidas para evitar inyección redundante en cada turno.");
        }
        if (it.value("exceeds_200_line_guideline", false)) {
            add_issue("HOST-INST-OVER-200L", "instructions", "P2",
                      it.value("path", "") + " tiene " + std::to_string(it.value("lines", int64_t{0})) + " líneas (~" +
                      std::to_string(it.value("est_tokens_per_turn", int64_t{0})) + " tok/turno).",
                      "Compactar a <=200 líneas moviendo reglas verificables a Migratool/hooks y tablas a env_tools.");
        }
    }

    // Sanitized copy-paste configuration snippets (NEVER mutates host files automatically)
    const Json core_args = Json::array({"mcp", "--profile", "core", "--compact-wire", "--auto-cwd"});
    Json snippets = {
        {"codex_toml", "[mcp_servers.migratool]\ncommand = \"" + rec_exe + "\"\nargs = [\"mcp\", \"--profile\", \"core\", \"--compact-wire\", \"--auto-cwd\"]\n"},
        {"claude_mcp_json", {{"mcpServers", {{"migratool", {{"command", rec_exe}, {"args", core_args}}}}}}},
        {"antigravity_mcp_json", {{"mcpServers", {{"migratool", {{"command", rec_exe}, {"args", core_args}}}}}}}
    };

    const size_t bm1_core_b = agent_tools("core").dump().size();
    return {
        {"schema", "migratool.session_audit.host_readiness/1"},
        {"ok", true},
        {"read_only_sanitized", true},
        {"recommended_migratool_exe", rec_exe},
        {"verification_scope", "configuration_only"},
        {"core_profile_schema_bytes", bm1_core_b},
        {"core_profile_est_tokens_per_turn", bm1_core_b / 4},
        {"platforms", {
            {"codex", std::move(codex_rep)},
            {"claude", {{"claude_json", std::move(claude_j_rep)}, {"settings_json", std::move(claude_s_rep)}, {"migratool_registered", claude_has_mig}}},
            {"antigravity", std::move(agy_rep)}
        }},
        {"instructions_audit", std::move(inst_audit)},
        {"issues_count", issues.size()},
        {"issues", std::move(issues)},
        {"recommended_snippets", std::move(snippets)}
    };
}

Json build_fleet_summary(const Json& sessions, int64_t wall_ms, int workers_used, const Json* dedup_claude_totals = nullptr) {
    struct PlatRoll {
        int64_t sessions = 0, size_bytes = 0, turns = 0, edit_turns = 0, tool_calls = 0,
                in_tok = 0, cr_tok = 0, out_tok = 0, compactions = 0, tool_errors = 0,
                migratool_calls = 0, b64_images = 0, b64_bytes = 0, wait_poll_turns = 0,
                truncated_outputs = 0;
        double quota_5h_delta = 0.0, wait_poll_quota = 0.0;
    };
    PlatRoll all;
    std::map<std::string, PlatRoll> by_plat;
    std::vector<int64_t> dist_turns, dist_in_tok, dist_size;
    for (const auto& s : sessions) {
        if (!s.is_object()) continue;
        const std::string pl = s.value("platform", "unknown");
        const int64_t s_turns = s.value("total_turns", int64_t{0});
        const int64_t s_sz = s.value("size_bytes", int64_t{0});
        int64_t s_in = 0;
        if (s.contains("tokens") && s["tokens"].is_object()) {
            s_in = s["tokens"].value("input_tokens", int64_t{0});
        }
        dist_turns.push_back(s_turns);
        dist_in_tok.push_back(s_in);
        dist_size.push_back(s_sz);
        auto accum = [&](PlatRoll& r) {
            ++r.sessions;
            r.size_bytes += s_sz;
            r.turns += s_turns;
            r.edit_turns += s.value("edit_turns", int64_t{0});
            r.tool_calls += s.value("total_tool_calls", int64_t{0});
            if (s.contains("tokens") && s["tokens"].is_object()) {
                const auto& tok = s["tokens"];
                r.in_tok += tok.value("input_tokens", int64_t{0});
                r.cr_tok += tok.value("cache_read_tokens", tok.value("cache_read_input_tokens", tok.value("cached_input_tokens", int64_t{0})));
                r.out_tok += tok.value("output_tokens", int64_t{0});
            }
            r.compactions += s.value("compactions", int64_t{0});
            r.tool_errors += s.value("tool_errors", int64_t{0});
            r.migratool_calls += s.value("migratool_mcp_calls", int64_t{0}) + s.value("migratool_cli_calls", int64_t{0});
            if (s.contains("quota_5h") && s["quota_5h"].is_object()) {
                r.quota_5h_delta += s["quota_5h"].value("cumulative_pct_delta", 0.0);
            }
            if (s.contains("base64_images") && s["base64_images"].is_object()) {
                r.b64_images += s["base64_images"].value("count", int64_t{0});
                r.b64_bytes += s["base64_images"].value("bytes", int64_t{0});
            }
            if (s.contains("codex_execution") && s["codex_execution"].is_object()) {
                r.truncated_outputs += s["codex_execution"].value("truncated_outputs", int64_t{0});
            }
            if (s.contains("turn_categories") && s["turn_categories"].is_object()) {
                const auto& tc = s["turn_categories"];
                for (const char* wk : {"wait_or_sleep_only", "exec_poll_only"}) {
                    if (tc.contains(wk) && tc[wk].is_object()) {
                        r.wait_poll_turns += tc[wk].value("turns", int64_t{0});
                        r.wait_poll_quota += tc[wk].value("quota_pct_delta", 0.0);
                    }
                }
            }
        };
        accum(all);
        accum(by_plat[pl]);
    }
    auto to_j = [](const PlatRoll& r) -> Json {
        return {
            {"sessions", r.sessions},
            {"size_bytes", r.size_bytes},
            {"size_mb", round2(static_cast<double>(r.size_bytes) / 1048576.0)},
            {"total_turns", r.turns},
            {"edit_turns", r.edit_turns},
            {"non_edit_turn_pct", pct_val(static_cast<double>(r.turns - r.edit_turns), static_cast<double>(r.turns))},
            {"total_tool_calls", r.tool_calls},
            {"input_tokens", r.in_tok},
            {"cache_read_tokens", r.cr_tok},
            {"output_tokens", r.out_tok},
            {"compactions", r.compactions},
            {"tool_errors", r.tool_errors},
            {"migratool_calls", r.migratool_calls},
            {"base64_images_count", r.b64_images},
            {"base64_images_bytes", r.b64_bytes},
            {"quota_5h_pct_delta", round2(r.quota_5h_delta)},
            {"wait_poll_turns", r.wait_poll_turns},
            {"wait_poll_quota_share_pct", pct_val(r.wait_poll_quota, r.quota_5h_delta)},
            {"codex_truncated_outputs", r.truncated_outputs}
        };
    };
    Json bp = Json::object();
    for (const auto& [k, v] : by_plat) bp[k] = to_j(v);
    Json out = to_j(all);
    if (dedup_claude_totals != nullptr && dedup_claude_totals->is_object()) {
        const auto& dc = *dedup_claude_totals;
        const int64_t inf_turns = dc.value("fork_inflated_turns", int64_t{0});
        const int64_t inf_edit  = dc.value("fork_inflated_edit_turns", int64_t{0});
        const int64_t inf_tc    = dc.value("fork_inflated_tool_calls", int64_t{0});
        const int64_t inf_in    = dc.value("fork_inflated_input_tokens", int64_t{0});
        const int64_t inf_cr    = dc.value("fork_inflated_cache_read_tokens", int64_t{0});
        const int64_t inf_out   = dc.value("fork_inflated_output_tokens", int64_t{0});
        const int64_t dedup_turns = std::max<int64_t>(0, all.turns - inf_turns);
        const int64_t dedup_edit  = std::max<int64_t>(0, all.edit_turns - inf_edit);
        out["deduplicated_totals"] = {
            {"total_turns", dedup_turns},
            {"edit_turns", dedup_edit},
            {"non_edit_turn_pct", pct_val(static_cast<double>(dedup_turns - dedup_edit), static_cast<double>(dedup_turns))},
            {"total_tool_calls", std::max<int64_t>(0, all.tool_calls - inf_tc)},
            {"input_tokens", std::max<int64_t>(0, all.in_tok - inf_in)},
            {"cache_read_tokens", std::max<int64_t>(0, all.cr_tok - inf_cr)},
            {"output_tokens", std::max<int64_t>(0, all.out_tok - inf_out)},
            {"claude_fork_inflated_turns", inf_turns},
            {"claude_fork_inflated_input_tokens", inf_in},
            {"claude_fork_inflated_cache_read_tokens", inf_cr},
            {"claude_fork_inflated_output_tokens", inf_out}
        };
        if (bp.contains("claude") && bp["claude"].is_object()) {
            bp["claude"]["deduplicated_totals"] = dc;
        }
    }
    out["by_platform"] = std::move(bp);
    out["session_distributions"] = {
        {"turns", quantiles_json(dist_turns)},
        {"input_tokens", quantiles_json(dist_in_tok)},
        {"size_bytes", quantiles_json(dist_size)}
    };
    out["wall_clock_ms"] = wall_ms;
    out["workers_used"] = workers_used;
    const double mb = static_cast<double>(all.size_bytes) / 1048576.0;
    out["throughput_mb_s"] = (wall_ms > 0) ? round2(mb / (static_cast<double>(wall_ms) / 1000.0)) : 0.0;
    return out;
}

} // namespace

void session_telemetry_schema(Database& db) {
    if (db.integer("SELECT COUNT(*) FROM meta WHERE key='session_telemetry_schema' AND value='1'") != 0) return;
    const bool need_tx = (sqlite3_get_autocommit(db.native_handle()) != 0);
    if (need_tx) db.begin();
    try {
        if (db.integer("SELECT COUNT(*) FROM meta WHERE key='session_telemetry_schema' AND value='1'") == 0) {
            char* err = nullptr;
            const char* sql = R"sql(
CREATE TABLE IF NOT EXISTS session_telemetry_runs (
  session_key        TEXT PRIMARY KEY,
  file_path          TEXT NOT NULL,
  file_name          TEXT NOT NULL,
  file_sha256        TEXT NOT NULL,
  platform           TEXT NOT NULL,
  analyzed_at        TEXT NOT NULL,
  size_bytes         INTEGER NOT NULL DEFAULT 0,
  total_turns        INTEGER NOT NULL DEFAULT 0,
  total_tool_calls   INTEGER NOT NULL DEFAULT 0,
  input_tokens       INTEGER NOT NULL DEFAULT 0,
  cache_read_tokens  INTEGER NOT NULL DEFAULT 0,
  output_tokens      INTEGER NOT NULL DEFAULT 0,
  reasoning_tokens   INTEGER NOT NULL DEFAULT 0,
  quota_pct_delta    REAL NOT NULL DEFAULT 0.0,
  compactions        INTEGER NOT NULL DEFAULT 0,
  reread_pct         REAL NOT NULL DEFAULT 0.0,
  non_edit_turn_pct  REAL NOT NULL DEFAULT 0.0,
  migratool_calls    INTEGER NOT NULL DEFAULT 0,
  summary_json       TEXT NOT NULL
);
CREATE INDEX IF NOT EXISTS idx_session_telemetry_at ON session_telemetry_runs(analyzed_at DESC);
)sql";
            if (sqlite3_exec(db.native_handle(), sql, nullptr, nullptr, &err) != SQLITE_OK) {
                std::string msg = err ? err : sqlite3_errmsg(db.native_handle());
                if (err) sqlite3_free(err);
                throw std::runtime_error(msg);
            }
            db.exec("INSERT OR REPLACE INTO meta(key,value) VALUES('session_telemetry_schema','1')");
        }
        if (need_tx) db.commit();
    } catch (...) {
        if (need_tx) db.rollback();
        throw;
    }
}

Json tool_session_audit(const std::optional<Project>& p, Database* db, const Json& args, Cancel* cancel) {
    const std::string action = args.value("action", args.value("op", "analyze"));
    if (db) session_telemetry_schema(*db);

    if (action == "audit_instructions") {
        return audit_instruction_files(p, args);
    }

    if (action == "host_readiness") {
        return audit_host_readiness(p, args);
    }

    if (action == "list" || action == "summary") {
        if (!db) throw std::runtime_error("session_audit(" + action + ") requiere un proyecto activo con catálogo SQLite");
        const int lim = std::clamp(args.value("limit", 50), 1, 500);
        auto rows = db->query(
            "SELECT session_key,file_path,file_name,platform,analyzed_at,size_bytes,total_turns,total_tool_calls,"
            "input_tokens,cache_read_tokens,output_tokens,reasoning_tokens,quota_pct_delta,compactions,"
            "reread_pct,non_edit_turn_pct,migratool_calls,summary_json FROM session_telemetry_runs ORDER BY analyzed_at DESC LIMIT ?",
            {lim});
        int64_t sum_turns = 0, sum_tc = 0, sum_in = 0, sum_cr = 0, sum_out = 0, sum_comp = 0, sum_mig = 0;
        for (auto& r : rows) {
            sum_turns += r.value("total_turns", int64_t{0});
            sum_tc += r.value("total_tool_calls", int64_t{0});
            sum_in += r.value("input_tokens", int64_t{0});
            sum_cr += r.value("cache_read_tokens", int64_t{0});
            sum_out += r.value("output_tokens", int64_t{0});
            sum_comp += r.value("compactions", int64_t{0});
            sum_mig += r.value("migratool_calls", int64_t{0});
            Json sj;
            if (r.contains("summary_json") && r["summary_json"].is_string()) {
                sj = Json::parse(r["summary_json"].get_ref<const std::string&>(), nullptr, false);
            }
            r.erase("summary_json");
            r["quota_pct_delta"] = sj.is_object() ? observed_quota(sj) : Json();
            r["quota_status"] = (sj.is_object() && sj.contains("quota_observation") && sj["quota_observation"].is_object())
                ? sj["quota_observation"].value("status", "unavailable") : "unknown_legacy";
            if (sj.is_object()) {
                if (sj.contains("quota_5h") && sj["quota_5h"].is_object()) {
                    r["quota_confidence"] = sj["quota_5h"].value("attribution_confidence", "");
                }
                if (sj.contains("read_taxonomy") && sj["read_taxonomy"].is_object()) {
                    const auto& rt = sj["read_taxonomy"];
                    r["true_amnesia_rereads"] = rt.value("post_compaction_amnesia_reread", rt.value("post_compaction_reread", int64_t{0}));
                    r["new_range_after_cp"] = rt.value("post_compaction_new_range_read", int64_t{0});
                }
                if (sj.contains("verified_compactions")) {
                    r["verified_compactions"] = sj.value("verified_compactions", int64_t{0});
                }
            }
        }
        return {
            {"schema", "migratool.session_audit/1"},
            {"action", action},
            {"ok", true},
            {"sessions_count", rows.size()},
            {"totals", {
                {"total_turns", sum_turns},
                {"total_tool_calls", sum_tc},
                {"input_tokens", sum_in},
                {"cache_read_tokens", sum_cr},
                {"output_tokens", sum_out},
                {"compactions", sum_comp},
                {"migratool_calls", sum_mig}
            }},
            {"items", std::move(rows)}
        };
    }

    struct AuditSource {
        fs::path path;
        int64_t bytes = 0;
        fs::file_time_type modified;
        std::string format, digest, key;
    };
    auto verify_source_stamp = [](const AuditSource& source) {
        const auto path = native_path(source.path);
        if (fs::file_size(path) != static_cast<uintmax_t>(source.bytes)
            || fs::last_write_time(path) != source.modified) {
            throw std::runtime_error("SESSION_SOURCE_CHANGED: use a fixed snapshot of " + path_text(source.path));
        }
    };
    auto inspect_source = [&](const fs::path& fp, const std::string& requested_format) {
        std::error_code ec;
        if (!fs::is_regular_file(native_path(fp), ec)) {
            throw std::runtime_error("SESSION_FILE_NOT_FOUND: " + path_text(fp));
        }
        AuditSource source;
        source.path = canonical_win32_path(fp);
        const auto path = native_path(source.path);
        source.bytes = static_cast<int64_t>(fs::file_size(path));
        source.modified = fs::last_write_time(path);
        source.format = requested_format.empty() ? detect_platform(source.path) : lower_st_tel(requested_format);
        source.digest = hash_file(source.path, cancel);
        verify_source_stamp(source);
        constexpr std::string_view version = "session_audit_parser/4";
        source.key = sha256(Json::array({version, source.format, source.digest,
                                        lower_st_tel(path_text(source.path))}).dump());
        return source;
    };

    auto persist_run = [&](const AuditSource& source, const Json& rep) {
        if (!db) return;
        const std::string plat = rep.value("platform", "unknown");
        const auto& tok = rep["tokens"];
        const int64_t inp = tok.value("input_tokens", int64_t{0});
        const int64_t cr = tok.value("cache_read_tokens", tok.value("cache_read_input_tokens", tok.value("cached_input_tokens", int64_t{0})));
        const int64_t out = tok.value("output_tokens", int64_t{0});
        const int64_t reas = tok.value("reasoning_output_tokens", tok.value("thinking_tokens", tok.value("thinking_tokens_est", int64_t{0})));
        const auto quota = observed_quota(rep);
        // The SQLite column is NOT NULL in older catalogs. summary_json preserves availability.
        const double qd = quota.is_number() ? quota.get<double>() : 0.0;
        const int64_t mig = rep.value("migratool_mcp_calls", int64_t{0}) + rep.value("migratool_cli_calls", int64_t{0});
        db->exec(
            "INSERT OR REPLACE INTO session_telemetry_runs("
            "session_key,file_path,file_name,file_sha256,platform,analyzed_at,size_bytes,total_turns,total_tool_calls,"
            "input_tokens,cache_read_tokens,output_tokens,reasoning_tokens,quota_pct_delta,compactions,reread_pct,"
            "non_edit_turn_pct,migratool_calls,summary_json)"
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
            {source.key, path_text(source.path), path_text(source.path.filename()), source.digest, plat, now(), source.bytes,
             rep.value("total_turns", int64_t{0}), rep.value("total_tool_calls", int64_t{0}),
             inp, cr, out, reas, qd, rep.value("compactions", int64_t{0}),
             rep.value("reread_pct", 0.0), rep.value("non_edit_turn_pct", 0.0), mig, rep.dump()});
    };

    auto parse_one_pure = [&](const AuditSource& source,
                              std::unordered_map<std::string, ClaudeMsgMetric>* claude_msgs) -> Json {
        verify_source_stamp(source);
        const auto& canon = source.path;
        const auto& plat = source.format;
        Json rep;
        if (plat == "codex") rep = analyze_codex_file(canon, cancel);
        else if (plat == "claude") rep = analyze_claude_file(canon, claude_msgs, cancel);
        else if (plat == "antigravity") rep = analyze_antigravity_file(canon, cancel);
        else throw std::runtime_error("UNSUPPORTED_TRANSCRIPT_FORMAT: no se pudo identificar codex/claude/antigravity en " + path_text(canon));
        verify_source_stamp(source);
        rep["session_key"] = source.key;
        rep["file_sha256"] = source.digest;
        if (!rep.contains("quota_observation")) rep["quota_observation"] = QuotaObservation{}.result();
        rep["cached_hit"] = false;
        return rep;
    };

    auto analyze_one = [&](const fs::path& fp, const std::string& forced_fmt, bool force_recompute,
                           std::unordered_map<std::string, ClaudeMsgMetric>* claude_msgs) -> Json {
        const auto source = inspect_source(fp, forced_fmt);
        if (db && !force_recompute && claude_msgs == nullptr) {
            auto cached = db->query("SELECT summary_json FROM session_telemetry_runs WHERE session_key=?", {source.key});
            if (!cached.empty()) {
                auto cj = Json::parse(cached[0]["summary_json"].get<std::string>(), nullptr, false);
                if (cj.is_object()) {
                    cj["cached_hit"] = true;
                    cj["session_key"] = source.key;
                    return cj;
                }
            }
        }
        Json rep = parse_one_pure(source, claude_msgs);
        persist_run(source, rep);
        return rep;
    };

    auto analyze_batch_parallel = [&](const std::vector<fs::path>& targets, const std::string& forced_fmt,
                                      bool force_recompute, bool serial_mode, int req_threads,
                                      Json& out_sessions, Json& out_fork_dedup, int64_t& out_wall_ms, int& out_workers) {
        const auto t_wall = std::chrono::steady_clock::now();
        const size_t n = targets.size();
        const bool track_claude_forks = (n > 1);

        struct JobItem {
            AuditSource source;
            bool cached = false;
            Json rep;
            std::unordered_map<std::string, ClaudeMsgMetric> claude_msgs;
            std::string err;
        };
        std::vector<JobItem> jobs(n);
        for (size_t i = 0; i < n; ++i) {
            jobs[i].source = inspect_source(targets[i], forced_fmt);
            if (db && !force_recompute && !track_claude_forks) {
                auto cached = db->query("SELECT summary_json FROM session_telemetry_runs WHERE session_key=?", {jobs[i].source.key});
                if (!cached.empty()) {
                    auto cj = Json::parse(cached[0]["summary_json"].get<std::string>(), nullptr, false);
                    if (cj.is_object()) {
                        cj["cached_hit"] = true;
                        cj["session_key"] = jobs[i].source.key;
                        jobs[i].rep = std::move(cj);
                        jobs[i].cached = true;
                    }
                }
            }
        }

        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        const int max_w = std::clamp(req_threads > 0 ? req_threads : static_cast<int>(std::min<unsigned>(4u, hw)), 1, 8);
        const int workers = (serial_mode || n <= 1) ? 1 : static_cast<int>(std::min<size_t>(static_cast<size_t>(max_w), n));
        out_workers = workers;

        if (workers == 1) {
            for (size_t i = 0; i < n; ++i) {
                if (jobs[i].cached) continue;
                jobs[i].rep = parse_one_pure(jobs[i].source, track_claude_forks ? &jobs[i].claude_msgs : nullptr);
            }
        } else {
            // Sort work order largest-first so big files start immediately (better load balance!)
            std::vector<size_t> work_order;
            work_order.reserve(n);
            for (size_t i = 0; i < n; ++i) if (!jobs[i].cached) work_order.push_back(i);
            std::sort(work_order.begin(), work_order.end(), [&](size_t a, size_t b) { return jobs[a].source.bytes > jobs[b].source.bytes; });

            std::atomic<size_t> cursor{0};
            std::vector<std::thread> pool;
            pool.reserve(static_cast<size_t>(workers));
            for (int w = 0; w < workers; ++w) {
                pool.emplace_back([&]() {
                    while (true) {
                        const size_t slot = cursor.fetch_add(1);
                        if (slot >= work_order.size()) break;
                        const size_t idx = work_order[slot];
                        try {
                            jobs[idx].rep = parse_one_pure(jobs[idx].source,
                                                           track_claude_forks ? &jobs[idx].claude_msgs : nullptr);
                        } catch (const std::exception& e) {
                            jobs[idx].err = e.what();
                        }
                    }
                });
            }
            for (auto& th : pool) if (th.joinable()) th.join();
            for (size_t i = 0; i < n; ++i) {
                if (!jobs[i].err.empty()) throw std::runtime_error(jobs[i].err);
            }
        }

        // Cross-session Codex timestamp interval overlap detection across batch jobs
        std::vector<size_t> codex_idxs;
        for (size_t i = 0; i < n; ++i) {
            if (jobs[i].rep.is_object() && jobs[i].rep.value("platform", "") == "codex") codex_idxs.push_back(i);
        }
        std::vector<bool> dirty_persist(n, false);
        for (size_t i = 0; i < n; ++i) dirty_persist[i] = !jobs[i].cached;
        if (codex_idxs.size() >= 2) {
            for (size_t a = 0; a < codex_idxs.size(); ++a) {
                const size_t idx = codex_idxs[a];
                auto& rep = jobs[idx].rep;
                if (!rep.contains("quota_5h") || !rep["quota_5h"].is_object()) continue;
                const std::string fa = rep.value("first_timestamp", "");
                const std::string la = rep.value("last_timestamp", "");
                std::set<std::string> ov_names;
                if (rep["quota_5h"].contains("overlapping_sessions") && rep["quota_5h"]["overlapping_sessions"].is_array()) {
                    for (const auto& el : rep["quota_5h"]["overlapping_sessions"]) {
                        if (el.is_string()) ov_names.insert(el.get<std::string>());
                    }
                }
                const size_t prev_ov_cnt = ov_names.size();
                if (!fa.empty() && !la.empty()) {
                    for (size_t b = 0; b < codex_idxs.size(); ++b) {
                        if (a == b) continue;
                        const size_t jdx = codex_idxs[b];
                        if (jobs[idx].source.key == jobs[jdx].source.key) continue;
                        const std::string fb = jobs[jdx].rep.value("first_timestamp", "");
                        const std::string lb = jobs[jdx].rep.value("last_timestamp", "");
                        if (!fb.empty() && !lb.empty() && !(la < fb || lb < fa)) {
                            ov_names.insert(path_text(jobs[jdx].source.path.filename()));
                        }
                    }
                }
                const std::string prev_conf = rep["quota_5h"].value("attribution_confidence", "");
                if (!ov_names.empty()) {
                    Json ov_arr = Json::array();
                    for (const auto& nm : ov_names) ov_arr.push_back(nm);
                    rep["quota_5h"]["concurrent_sessions_detected"] = true;
                    rep["quota_5h"]["overlapping_sessions_count"] = ov_arr.size();
                    rep["quota_5h"]["overlapping_sessions"] = std::move(ov_arr);
                    rep["quota_5h"]["attribution_confidence"] = "CONFOUNDED_CONCURRENT_SESSIONS";
                } else if (prev_conf == "SINGLE_FILE_UNCHECKED_CONCURRENCY" || prev_conf == "SINGLE_FILE_ONLY_UNVERIFIED") {
                    rep["quota_5h"]["attribution_confidence"] = "ISOLATED_SESSION_OBSERVED";
                }
                if (rep["quota_5h"].value("attribution_confidence", "") != prev_conf ||
                    ov_names.size() != prev_ov_cnt) {
                    rep["recommendations"] = build_recommendations("codex", rep);
                    dirty_persist[idx] = true;
                }
            }
        }

        if (db) {
            const bool need_tx = (sqlite3_get_autocommit(db->native_handle()) != 0);
            if (need_tx) db->begin();
            try {
                for (size_t i = 0; i < n; ++i) {
                    if (dirty_persist[i]) persist_run(jobs[i].source, jobs[i].rep);
                }
                if (need_tx) db->commit();
            } catch (...) {
                if (need_tx) db->rollback();
                throw;
            }
        }

        out_sessions = Json::array();
        std::vector<std::unordered_map<std::string, ClaudeMsgMetric>> claude_msg_maps;
        for (size_t i = 0; i < n; ++i) {
            if (track_claude_forks && jobs[i].rep.value("platform", "") == "claude" && !jobs[i].claude_msgs.empty()) {
                claude_msg_maps.push_back(std::move(jobs[i].claude_msgs));
            }
            out_sessions.push_back(std::move(jobs[i].rep));
        }

        out_fork_dedup = nullptr;
        if (claude_msg_maps.size() >= 2) {
            std::unordered_map<std::string, ClaudeMsgMetric> union_msgs;
            size_t sum_ids = 0;
            int64_t sum_inp = 0, sum_cc = 0, sum_cr = 0, sum_out = 0, sum_th = 0, sum_tc = 0, sum_edit = 0;
            for (const auto& mp : claude_msg_maps) {
                sum_ids += mp.size();
                for (const auto& [mid, m] : mp) {
                    sum_inp += m.inp;
                    sum_cc += m.cc;
                    sum_cr += m.cr;
                    sum_out += m.out;
                    sum_th += m.think;
                    sum_tc += m.tool_calls;
                    if (m.is_edit) ++sum_edit;
                    auto it = union_msgs.find(mid);
                    if (it == union_msgs.end()) {
                        union_msgs.emplace(mid, m);
                    } else {
                        it->second.inp = std::max(it->second.inp, m.inp);
                        it->second.cc = std::max(it->second.cc, m.cc);
                        it->second.cr = std::max(it->second.cr, m.cr);
                        it->second.out = std::max(it->second.out, m.out);
                        it->second.think = std::max(it->second.think, m.think);
                        it->second.tool_calls = std::max(it->second.tool_calls, m.tool_calls);
                        it->second.is_edit = it->second.is_edit || m.is_edit;
                    }
                }
            }
            int64_t uniq_inp = 0, uniq_cc = 0, uniq_cr = 0, uniq_out = 0, uniq_th = 0, uniq_tc = 0, uniq_edit = 0;
            for (const auto& [_, m] : union_msgs) {
                uniq_inp += m.inp;
                uniq_cc += m.cc;
                uniq_cr += m.cr;
                uniq_out += m.out;
                uniq_th += m.think;
                uniq_tc += m.tool_calls;
                if (m.is_edit) ++uniq_edit;
            }
            const size_t duplicated_across_forks = (sum_ids > union_msgs.size()) ? (sum_ids - union_msgs.size()) : 0;
            const int64_t sum_all_tok = sum_inp + sum_cc + sum_cr + sum_out;
            const int64_t uniq_all_tok = uniq_inp + uniq_cc + uniq_cr + uniq_out;
            const int64_t inf_all_tok = std::max<int64_t>(0, sum_all_tok - uniq_all_tok);
            out_fork_dedup = {
                {"claude_files_compared", claude_msg_maps.size()},
                {"sum_assistant_message_ids", sum_ids},
                {"unique_assistant_message_ids", union_msgs.size()},
                {"fork_duplicated_message_ids", duplicated_across_forks},
                {"fork_overlap_detected", duplicated_across_forks > 0},
                {"fork_message_inflation_pct", pct_val(static_cast<double>(duplicated_across_forks), static_cast<double>(sum_ids))},
                {"deduplicated_claude_totals", {
                    {"unique_turns", static_cast<int64_t>(union_msgs.size())},
                    {"sum_turns", static_cast<int64_t>(sum_ids)},
                    {"fork_inflated_turns", static_cast<int64_t>(duplicated_across_forks)},
                    {"unique_edit_turns", uniq_edit},
                    {"sum_edit_turns", sum_edit},
                    {"fork_inflated_edit_turns", std::max<int64_t>(0, sum_edit - uniq_edit)},
                    {"unique_tool_calls", uniq_tc},
                    {"sum_tool_calls", sum_tc},
                    {"fork_inflated_tool_calls", std::max<int64_t>(0, sum_tc - uniq_tc)},
                    {"unique_input_tokens", uniq_inp},
                    {"sum_input_tokens", sum_inp},
                    {"fork_inflated_input_tokens", std::max<int64_t>(0, sum_inp - uniq_inp)},
                    {"unique_cache_creation_tokens", uniq_cc},
                    {"sum_cache_creation_tokens", sum_cc},
                    {"unique_cache_read_tokens", uniq_cr},
                    {"sum_cache_read_tokens", sum_cr},
                    {"fork_inflated_cache_read_tokens", std::max<int64_t>(0, sum_cr - uniq_cr)},
                    {"unique_output_tokens", uniq_out},
                    {"sum_output_tokens", sum_out},
                    {"fork_inflated_output_tokens", std::max<int64_t>(0, sum_out - uniq_out)},
                    {"unique_thinking_tokens", uniq_th},
                    {"token_inflation_pct", pct_val(static_cast<double>(inf_all_tok), static_cast<double>(sum_all_tok))}
                }}
            };
        }
        out_wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_wall).count();
    };

    if (action == "discover") {
        const std::string want_plat = lower_st_tel(args.value("platform", "all"));
        const int64_t min_bytes = std::max<int64_t>(0, args.value("min_bytes", int64_t{102400}));
        const bool include_subagents = args.value("include_subagents", false);
        const int limit = std::clamp(args.value("limit", 20), 1, 100);
        const int limit_per_plat = std::clamp(args.value("limit_per_platform", 0), 0, 50);
        const std::string sort_by = lower_st_tel(args.value("sort", "size"));
        const std::string sampling = lower_st_tel(args.value("sampling", "top"));

        struct FoundFile {
            std::string platform;
            fs::path path;
            int64_t bytes = 0;
            int64_t mtime = 0;
            bool is_subagent = false;
        };
        std::vector<FoundFile> all_found;
        int64_t subagent_files = 0, subagent_bytes = 0;
        std::map<std::string, std::pair<int64_t, int64_t>> plat_corpus; // plat -> {files, bytes}
        struct StrataCounts { int64_t small_lt_1mb = 0, medium_1_to_15mb = 0, large_ge_15mb = 0; };
        std::map<std::string, StrataCounts> plat_strata;
        auto stratum_of = [](int64_t sz) -> int {
            if (sz >= 15LL * 1048576LL) return 0; // large_ge_15mb
            if (sz >= 1048576LL) return 1;        // medium_1_to_15mb
            return 2;                             // small_lt_1mb
        };

        auto scan_root = [&](const fs::path& root, const std::string& plat_hint) {
            std::error_code ec;
            if (root.empty() || !fs::is_directory(native_path(root), ec)) return;
            for (fs::recursive_directory_iterator it(native_path(root), fs::directory_options::skip_permission_denied, ec), end;
                 it != end; it.increment(ec)) {
                if (ec) { ec.clear(); continue; }
                if (!it->is_regular_file(ec)) continue;
                const fs::path fp = it->path();
                if (lower_st_tel(fp.extension().string()) != ".jsonl") continue;
                const std::string fname = lower_st_tel(path_text(fp.filename()));
                const std::string fstr_low = lower_st_tel(path_text(fp));
                if (plat_hint == "antigravity" && fname != "transcript_full.jsonl" && fname != "transcript.jsonl") continue;
                if (fname == "transcript.jsonl") {
                    std::error_code sib_ec;
                    if (fs::is_regular_file(native_path(fp.parent_path() / L"transcript_full.jsonl"), sib_ec)) continue;
                }
                const bool is_sub = (fstr_low.find("\\subagents\\") != std::string::npos || fstr_low.find("/subagents/") != std::string::npos);
                const int64_t sz = static_cast<int64_t>(it->file_size(ec));
                if (ec) { ec.clear(); continue; }
                const std::string pl = plat_hint.empty() ? detect_platform(fp) : plat_hint;
                if (want_plat != "all" && pl != want_plat) continue;
                if (is_sub) {
                    ++subagent_files;
                    subagent_bytes += sz;
                    if (!include_subagents) continue;
                }
                plat_corpus[pl].first += 1;
                plat_corpus[pl].second += sz;
                const int st = stratum_of(sz);
                if (st == 0) ++plat_strata[pl].large_ge_15mb;
                else if (st == 1) ++plat_strata[pl].medium_1_to_15mb;
                else ++plat_strata[pl].small_lt_1mb;
                if (sz < min_bytes) continue;
                WIN32_FILE_ATTRIBUTE_DATA fad{};
                int64_t mtime = 0;
                if (GetFileAttributesExW(native_path(fp).c_str(), GetFileExInfoStandard, &fad)) {
                    mtime = static_cast<int64_t>((static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) | fad.ftLastWriteTime.dwLowDateTime);
                }
                all_found.push_back(FoundFile{pl, fp, sz, mtime, is_sub});
            }
        };

        if (args.contains("dir") && args["dir"].is_string() && !args["dir"].get<std::string>().empty()) {
            scan_root(fs::path(wide(args["dir"].get<std::string>())), want_plat == "all" ? "" : want_plat);
        } else if (args.contains("roots") && args["roots"].is_array()) {
            for (const auto& r : args["roots"]) {
                if (r.is_string()) scan_root(fs::path(wide(r.get<std::string>())), want_plat == "all" ? "" : want_plat);
            }
        } else {
            const fs::path home = user_profile_dir_tel();
            if (!home.empty()) {
                if (want_plat == "all" || want_plat == "codex") scan_root(home / L".codex" / L"sessions", "codex");
                if (want_plat == "all" || want_plat == "claude") scan_root(home / L".claude" / L"projects", "claude");
                if (want_plat == "all" || want_plat == "antigravity") scan_root(home / L".gemini" / L"antigravity" / L"brain", "antigravity");
            }
        }

        std::sort(all_found.begin(), all_found.end(), [&](const FoundFile& a, const FoundFile& b) {
            if (sort_by == "mtime") return a.mtime != b.mtime ? (a.mtime > b.mtime) : (a.bytes > b.bytes);
            return a.bytes != b.bytes ? (a.bytes > b.bytes) : (a.mtime > b.mtime);
        });

        std::vector<FoundFile> selected;
        if (sampling == "stratified") {
            std::map<std::string, std::array<std::vector<FoundFile>, 3>> buckets;
            std::vector<std::string> plat_order;
            for (const auto& f : all_found) {
                if (!buckets.contains(f.platform)) plat_order.push_back(f.platform);
                buckets[f.platform][static_cast<size_t>(stratum_of(f.bytes))].push_back(f);
            }
            if (limit_per_plat > 0) {
                for (const auto& pl : plat_order) {
                    auto& b = buckets[pl];
                    std::array<size_t, 3> cur{0, 0, 0};
                    int taken_pl = 0;
                    while (taken_pl < limit_per_plat) {
                        bool progressed = false;
                        for (size_t st = 0; st < 3 && taken_pl < limit_per_plat; ++st) {
                            if (cur[st] < b[st].size()) {
                                selected.push_back(b[st][cur[st]++]);
                                ++taken_pl;
                                progressed = true;
                            }
                        }
                        if (!progressed) break;
                    }
                }
            } else {
                std::map<std::string, std::array<size_t, 3>> cur;
                while (static_cast<int>(selected.size()) < limit) {
                    bool progressed = false;
                    for (size_t st = 0; st < 3 && static_cast<int>(selected.size()) < limit; ++st) {
                        for (const auto& pl : plat_order) {
                            if (static_cast<int>(selected.size()) >= limit) break;
                            auto& b = buckets[pl];
                            if (cur[pl][st] < b[st].size()) {
                                selected.push_back(b[st][cur[pl][st]++]);
                                progressed = true;
                            }
                        }
                    }
                    if (!progressed) break;
                }
            }
        } else if (limit_per_plat > 0) {
            std::map<std::string, int> taken;
            for (const auto& f : all_found) {
                if (taken[f.platform] < limit_per_plat) {
                    selected.push_back(f);
                    ++taken[f.platform];
                }
            }
        } else {
            for (size_t i = 0; i < all_found.size() && static_cast<int>(i) < limit; ++i) selected.push_back(all_found[i]);
        }

        int64_t total_files_corpus = 0, total_bytes_corpus = 0;
        Json corpus_by_plat = Json::object();
        Json strata_by_plat = Json::object();
        StrataCounts total_strata;
        for (const auto& [pl, pr] : plat_corpus) {
            total_files_corpus += pr.first;
            total_bytes_corpus += pr.second;
            corpus_by_plat[pl] = {{"files", pr.first}, {"bytes", pr.second}, {"mb", round2(static_cast<double>(pr.second) / 1048576.0)}};
            const auto& sc = plat_strata[pl];
            total_strata.small_lt_1mb += sc.small_lt_1mb;
            total_strata.medium_1_to_15mb += sc.medium_1_to_15mb;
            total_strata.large_ge_15mb += sc.large_ge_15mb;
            strata_by_plat[pl] = {
                {"small_lt_1mb", sc.small_lt_1mb},
                {"medium_1_to_15mb", sc.medium_1_to_15mb},
                {"large_ge_15mb", sc.large_ge_15mb}
            };
        }

        Json cands = Json::array();
        std::vector<fs::path> analyze_paths;
        for (const auto& f : selected) {
            const int st = stratum_of(f.bytes);
            const char* st_name = (st == 0) ? "large_ge_15mb" : ((st == 1) ? "medium_1_to_15mb" : "small_lt_1mb");
            cands.push_back({
                {"platform", f.platform},
                {"path", path_text(f.path)},
                {"file_name", path_text(f.path.filename())},
                {"size_bytes", f.bytes},
                {"size_mb", round2(static_cast<double>(f.bytes) / 1048576.0)},
                {"stratum", st_name},
                {"is_subagent", f.is_subagent}
            });
            analyze_paths.push_back(f.path);
        }

        Json resp = {
            {"schema", "migratool.session_audit.discover/1"},
            {"action", "discover"},
            {"ok", true},
            {"sampling", sampling},
            {"corpus_inventory", {
                {"total_files", total_files_corpus},
                {"total_bytes", total_bytes_corpus},
                {"total_mb", round2(static_cast<double>(total_bytes_corpus) / 1048576.0)},
                {"subagent_files_seen", subagent_files},
                {"subagent_mb_seen", round2(static_cast<double>(subagent_bytes) / 1048576.0)},
                {"by_platform", std::move(corpus_by_plat)}
            }},
            {"strata_inventory", {
                {"small_lt_1mb", total_strata.small_lt_1mb},
                {"medium_1_to_15mb", total_strata.medium_1_to_15mb},
                {"large_ge_15mb", total_strata.large_ge_15mb},
                {"by_platform", std::move(strata_by_plat)}
            }},
            {"matching_min_bytes_count", all_found.size()},
            {"selected_count", cands.size()},
            {"candidates", std::move(cands)}
        };

        if (args.value("analyze", false) && !analyze_paths.empty()) {
            Json sessions, fork_dedup;
            int64_t wall_ms = 0;
            int workers = 1;
            analyze_batch_parallel(analyze_paths, args.value("format", ""), args.value("force", false),
                                   args.value("serial", false), args.value("threads", 0),
                                   sessions, fork_dedup, wall_ms, workers);
            const Json* dedup_ptr = (fork_dedup.is_object() && fork_dedup.contains("deduplicated_claude_totals"))
                ? &fork_dedup["deduplicated_claude_totals"] : nullptr;
            resp["fleet_summary"] = build_fleet_summary(sessions, wall_ms, workers, dedup_ptr);
            resp["claude_fork_deduplication"] = std::move(fork_dedup);
            if (!args.value("summary_only", false)) resp["sessions"] = std::move(sessions);
        }
        return resp;
    }

    if (action == "compare") {
        auto load_group = [&](const char* paths_key, const char* keys_key) -> Json {
            Json arr = Json::array();
            if (args.contains(paths_key) && args[paths_key].is_array()) {
                for (const auto& entry : args[paths_key]) {
                    if (entry.is_string()) arr.push_back(analyze_one(fs::path(wide(entry.get<std::string>())), args.value("format", ""), false, nullptr));
                }
            }
            if (db && args.contains(keys_key) && args[keys_key].is_array()) {
                for (const auto& entry : args[keys_key]) {
                    if (!entry.is_string()) continue;
                    auto r = db->query("SELECT summary_json FROM session_telemetry_runs WHERE session_key=?", {entry.get<std::string>()});
                    if (!r.empty()) arr.push_back(Json::parse(r[0]["summary_json"].get<std::string>()));
                }
            }
            return arr;
        };
        Json base_list = load_group("baseline_paths", "baseline_keys");
        Json cand_list = load_group("candidate_paths", "candidate_keys");
        if (base_list.empty() || cand_list.empty()) {
            throw std::runtime_error("session_audit(compare) requiere baseline_paths/baseline_keys y candidate_paths/candidate_keys");
        }
        auto agg = [](const Json& list) {
            struct A {
                double turns = 0, tool_calls = 0, input_tok = 0, cache_read = 0, output_tok = 0, reasoning_tok = 0,
                       quota_pct = 0, recorded_tokens = 0, compactions = 0, edit_turns = 0,
                       wait_poll_turns = 0, post_cp_rereads = 0;
                size_t quota_sessions = 0, token_sessions = 0;
                std::set<std::string> platforms;
            } a;
            for (const auto& s : list) {
                a.turns += static_cast<double>(s.value("total_turns", int64_t{0}));
                a.tool_calls += static_cast<double>(s.value("total_tool_calls", int64_t{0}));
                const auto& tok = s["tokens"];
                a.input_tok += static_cast<double>(tok.value("input_tokens", int64_t{0}));
                a.cache_read += static_cast<double>(tok.value("cache_read_tokens", tok.value("cache_read_input_tokens", tok.value("cached_input_tokens", int64_t{0}))));
                a.output_tok += static_cast<double>(tok.value("output_tokens", int64_t{0}));
                a.reasoning_tok += static_cast<double>(tok.value("reasoning_output_tokens", tok.value("thinking_tokens", tok.value("thinking_tokens_est", int64_t{0}))));
                const auto platform = s.value("platform", "");
                a.platforms.insert(platform);
                const auto quota = observed_quota(s);
                if (quota.is_number()) {
                    a.quota_pct += quota.get<double>();
                    ++a.quota_sessions;
                }
                const auto turns = s.value("total_turns", int64_t{0});
                if (turns > 0 && tok.value("measured_responses", int64_t{0}) == turns && !platform.empty()) {
                    const auto input = tok.value("input_tokens", int64_t{0});
                    const auto output = tok.value("output_tokens", int64_t{0});
                    const auto cached = tok.value("cache_read_tokens", tok.value("cache_read_input_tokens", int64_t{0}));
                    const auto written = tok.value("cache_creation_input_tokens", int64_t{0});
                    // Codex input already includes cached input. Reasoning is a subset of output.
                    a.recorded_tokens += static_cast<double>(input) + static_cast<double>(output);
                    if (platform != "codex")
                        a.recorded_tokens += static_cast<double>(cached) + static_cast<double>(written);
                    ++a.token_sessions;
                }
                a.compactions += static_cast<double>(s.value("compactions", int64_t{0}));
                a.edit_turns += static_cast<double>(s.value("edit_turns", int64_t{0}));
                const auto& cats = s.value("turn_categories", Json::object());
                if (cats.contains("wait_or_sleep_only")) a.wait_poll_turns += static_cast<double>(cats["wait_or_sleep_only"].value("turns", int64_t{0}));
                if (cats.contains("exec_poll_only")) a.wait_poll_turns += static_cast<double>(cats["exec_poll_only"].value("turns", int64_t{0}));
                const auto& rt = s.value("read_taxonomy", Json::object());
                a.post_cp_rereads += static_cast<double>(rt.value("post_compaction_amnesia_reread", rt.value("post_compaction_reread", int64_t{0})));
            }
            return a;
        };
        const auto ba = agg(base_list);
        const auto ca = agg(cand_list);
        auto metric_delta = [](std::optional<double> b, std::optional<double> c) -> Json {
            return {{"baseline", b ? Json(round2(*b)) : Json()},
                    {"candidate", c ? Json(round2(*c)) : Json()},
                    {"reduction_pct", b && c && *b > 0.0 ? Json(round2(100.0 * (*b - *c) / *b)) : Json()}};
        };
        const bool same_stratum = base_list.size() == cand_list.size() && ba.platforms.size() == 1
            && ba.platforms == ca.platforms && !ba.platforms.begin()->empty();
        auto covered_delta = [&](double b, double c, size_t b_count, size_t c_count) -> Json {
            return metric_delta(
                same_stratum && b_count == base_list.size() ? std::optional(b) : std::nullopt,
                same_stratum && c_count == cand_list.size() ? std::optional(c) : std::nullopt);
        };
        const auto quota_delta = covered_delta(ba.quota_pct, ca.quota_pct, ba.quota_sessions, ca.quota_sessions);
        const auto tokens_delta = covered_delta(ba.recorded_tokens, ca.recorded_tokens, ba.token_sessions, ca.token_sessions);
        Json primary_savings;
        std::string primary_metric = "unavailable", primary_unit;
        if (quota_delta.at("reduction_pct").is_number()) {
            primary_savings = quota_delta.at("reduction_pct");
            primary_metric = "quota_5h_observed";
            primary_unit = "percentage_points";
        } else if (tokens_delta.at("reduction_pct").is_number()) {
            primary_savings = tokens_delta.at("reduction_pct");
            primary_metric = "recorded_tokens";
            primary_unit = "tokens";
        }
        return {
            {"schema", "migratool.session_audit.compare/1"},
            {"ok", true},
            {"baseline_sessions", base_list.size()},
            {"candidate_sessions", cand_list.size()},
            {"primary_reduction_pct", primary_savings},
            {"engineering_verdict", primary_savings.is_number()
                ? ab_verdict_tier(primary_savings.get<double>()) : "INSUFFICIENT_COMPARABLE_DATA"},
            {"comparison_basis", {
                {"metric", primary_metric}, {"unit", primary_unit}, {"same_stratum", same_stratum},
                {"baseline_quota_sessions", ba.quota_sessions}, {"candidate_quota_sessions", ca.quota_sessions},
                {"baseline_token_sessions", ba.token_sessions}, {"candidate_token_sessions", ca.token_sessions},
                {"causal_attribution", false}
            }},
            {"metrics", {
                {"total_turns", metric_delta(ba.turns, ca.turns)},
                {"total_tool_calls", metric_delta(ba.tool_calls, ca.tool_calls)},
                {"input_tokens", metric_delta(ba.input_tok, ca.input_tok)},
                {"cache_read_tokens", metric_delta(ba.cache_read, ca.cache_read)},
                {"output_tokens", metric_delta(ba.output_tok, ca.output_tok)},
                {"reasoning_tokens", metric_delta(ba.reasoning_tok, ca.reasoning_tok)},
                {"quota_5h_pct_delta", quota_delta},
                {"recorded_tokens", tokens_delta},
                {"compactions", metric_delta(ba.compactions, ca.compactions)},
                {"wait_poll_turns", metric_delta(ba.wait_poll_turns, ca.wait_poll_turns)},
                {"post_compaction_rereads", metric_delta(ba.post_cp_rereads, ca.post_cp_rereads)},
                {"edit_turns", metric_delta(ba.edit_turns, ca.edit_turns)}
            }},
            {"parity_warning", "La reducción de consumo solo es válida si la paridad funcional (pruebas aprobadas, bugs y entregables verificados) se mantiene equivalente."}
        };
    }

    if (action != "analyze") {
        throw std::runtime_error("session_audit action inválida (use analyze|discover|host_readiness|list|summary|compare|audit_instructions): " + action);
    }

    std::vector<fs::path> targets;
    if (args.contains("path") && args["path"].is_string() && !args["path"].get<std::string>().empty()) {
        targets.emplace_back(wide(args["path"].get<std::string>()));
    }
    if (args.contains("paths") && args["paths"].is_array()) {
        for (const auto& entry : args["paths"]) {
            if (entry.is_string() && !entry.get<std::string>().empty()) {
                targets.emplace_back(wide(entry.get<std::string>()));
            }
        }
    }
    if (targets.empty()) {
        throw std::runtime_error("session_audit(analyze) requiere path o paths[] a archivos .jsonl");
    }

    Json sessions, fork_dedup;
    int64_t wall_ms = 0;
    int workers = 1;
    analyze_batch_parallel(targets, args.value("format", ""), args.value("force", false),
                           args.value("serial", false), args.value("threads", 0),
                           sessions, fork_dedup, wall_ms, workers);

    if (sessions.size() == 1) {
        Json single = std::move(sessions[0]);
        single["schema"] = "migratool.session_audit/1";
        single["ok"] = true;
        return single;
    }

    const Json* dedup_ptr = (fork_dedup.is_object() && fork_dedup.contains("deduplicated_claude_totals"))
        ? &fork_dedup["deduplicated_claude_totals"] : nullptr;
    Json resp = {
        {"schema", "migratool.session_audit/1"},
        {"action", "analyze"},
        {"ok", true},
        {"sessions_analyzed", sessions.size()},
        {"fleet_summary", build_fleet_summary(sessions, wall_ms, workers, dedup_ptr)},
        {"claude_fork_deduplication", std::move(fork_dedup)}
    };
    if (!args.value("summary_only", false)) resp["sessions"] = std::move(sessions);
    return resp;
}

} // namespace mt
