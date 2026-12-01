#include "migratool/agent_supertools.hpp"
#include "migratool/file_toolkit.hpp"
#include "migratool/gateway.hpp"
#include "migratool/session_telemetry.hpp"
#include "migratool/visual_audit.hpp"
#include "migratool/workspace_registry.hpp"
#include <wincodec.h>
#include <objbase.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace mt;

static int g_checks = 0;
static void check(bool cond, const std::string& msg) {
    ++g_checks;
    if (!cond) throw std::runtime_error("CHECK FAILED: " + msg);
}

static void write_test_png(const fs::path& out_path, uint32_t w, uint32_t h,
                           const std::function<void(uint32_t, uint32_t, uint8_t&, uint8_t&, uint8_t&)>& painter) {
    HRESULT hr_com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool uninit = (hr_com == S_OK || hr_com == S_FALSE);
    IWICImagingFactory* factory = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    check(SUCCEEDED(hr) && factory != nullptr, "WIC factory creation for test PNG");
    std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4, 255);
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t b = 0, g = 0, r = 0;
            painter(x, y, b, g, r);
            size_t off = (static_cast<size_t>(y) * w + x) * 4;
            buf[off + 0] = b; buf[off + 1] = g; buf[off + 2] = r; buf[off + 3] = 255;
        }
    }
    IWICStream* stream = nullptr;
    IWICBitmapEncoder* enc = nullptr;
    IWICBitmapFrameEncode* frame = nullptr;
    check(SUCCEEDED(factory->CreateStream(&stream)), "CreateStream");
    check(SUCCEEDED(stream->InitializeFromFilename(native_path(out_path).c_str(), GENERIC_WRITE)), "InitStream");
    check(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)), "CreateEncoder");
    check(SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)), "InitEncoder");
    check(SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)), "CreateNewFrame");
    check(SUCCEEDED(frame->Initialize(nullptr)), "InitFrame");
    check(SUCCEEDED(frame->SetSize(w, h)), "SetSize");
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    check(SUCCEEDED(frame->SetPixelFormat(&fmt)), "SetPixelFormat");
    check(SUCCEEDED(frame->WritePixels(h, w * 4, static_cast<UINT>(buf.size()), buf.data())), "WritePixels");
    check(SUCCEEDED(frame->Commit()), "FrameCommit");
    check(SUCCEEDED(enc->Commit()), "EncCommit");
    frame->Release();
    enc->Release();
    stream->Release();
    factory->Release();
    if (uninit) CoUninitialize();
}

static fs::path find_cli_exe(const fs::path& repo_root) {
    wchar_t exe_buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe_buf, MAX_PATH);
    const fs::path dir = fs::path(exe_buf).parent_path();
    std::error_code ec;
    for (const wchar_t* name : {L"migratool-cli.exe", L"migratool-cli-0.3.exe"}) {
        fs::path sibling = dir / name;
        if (fs::is_regular_file(sibling, ec)) return sibling;
    }
    return repo_root / L"build" / L"delivery" / L"bin" / L"migratool-cli.exe";
}

int main(int argc, char** argv) {
    const fs::path repo_root = (argc > 1) ? fs::path(wide(argv[1])) : fs::current_path();
    const fs::path temp_base = fs::temp_directory_path() / wide("mt_sess_tel_" + unique_id());
    std::error_code ec;
    fs::create_directories(temp_base / L"src", ec);
    fs::create_directories(temp_base / L"logs", ec);
    fs::create_directories(temp_base / L"imgs", ec);
    fs::create_directories(temp_base / L"base_imgs", ec);

    try {
        // =====================================================================
        // 1. MCP PROFILES & BM1 GATES (--profile core <= 4000 B, agent-os <= 9000 B, full <= 22000 B)
        // =====================================================================
        const Json core_tools = agent_tools("core");
        const Json aos_tools = agent_tools("agent-os");
        const Json full_tools = agent_tools("full");
        const size_t core_b = core_tools.dump().size();
        const size_t aos_b = aos_tools.dump().size();
        const size_t full_b = full_tools.dump().size();
        std::cout << "[BM1] core=" << core_tools.size() << " tools (" << core_b << " B), "
                  << "agent-os=" << aos_tools.size() << " tools (" << aos_b << " B), "
                  << "full=" << full_tools.size() << " tools (" << full_b << " B)\n";
        check(core_tools.size() == 12, "core profile exposes exactly 12 high-leverage supertools");
        check(core_b <= 4000, "BM1 GATE: core profile <= 4,000 B (actual=" + std::to_string(core_b) + ")");
        check(aos_b <= 9000, "BM1 GATE: agent-os profile <= 9,000 B (actual=" + std::to_string(aos_b) + ")");
        check(full_b <= 22000, "BM1 GATE: full profile <= 22,000 B (actual=" + std::to_string(full_b) + ")");
        check(core_b * 5 < full_b, "core profile cuts schema bytes by >80% vs full");

        // Create workspace project
        const fs::path proj_file = temp_base / L"migration.json";
        Project p = Project::create(proj_file, "TelemetryTestProj", Json::array({
            {{"id", "src"}, {"role", "workspace"}, {"path", path_text(temp_base / L"src")}}
        }));
        p.config["mode"] = "workspace";
        p.save();

        // Populate a realistic C++ source file for symbol extraction, session read cache, diff & multi-pattern search
        std::ostringstream cpp;
        cpp << "#include <cmath>\n#include <vector>\n\n";
        for (int i = 0; i < 40; ++i) {
            cpp << "// Filler comment line " << i << " to simulate a large production header/source file.\n";
        }
        cpp << "int helper_alpha(int x) {\n    // TODO: optimize helper_alpha\n    return x * 2 + 1;\n}\n\n";
        for (int i = 0; i < 40; ++i) {
            cpp << "// Middle padding line " << i << " representing unrelated subsystem logic.\n";
        }
        cpp << "double compute_energy(double mass, double velocity) {\n"
            << "    // FIXME: add relativistic clamp\n"
            << "    return 0.5 * mass * velocity * velocity;\n"
            << "}\n\n";
        for (int i = 0; i < 30; ++i) {
            cpp << "// Trailing comment line " << i << "\n";
        }
        write_text(temp_base / L"src" / L"math.cpp", cpp.str());
        write_text(temp_base / L"src" / L"other.cpp", "// TODO: review other\nint helper_beta(int y) { return y + 3; }\n");

        // =====================================================================
        // 2. CONTEXT RETRIEVER V2: SYMBOL EXTRACTION, SESSION CACHE, DIFF & AGENT_WAKE WORKING SET
        // =====================================================================
        {
            Database db(p);
            // 2a. Symbol-only surgical extraction inside read_bundle
            auto rb_sym = tool_read_bundle(p, db, {
                {"items", Json::array({{{"path", "math.cpp"}, {"symbol", "compute_energy"}, {"context_lines", 1}}})},
                {"with_line_numbers", true}
            });
            check(rb_sym["items"].size() == 1 && rb_sym["items"][0]["status"] == "OK", "read_bundle symbol extraction OK");
            check(rb_sym["items"][0].value("symbol_found", false), "read_bundle resolved symbol compute_energy");
            check(rb_sym["items"][0]["content"].get<std::string>().find("compute_energy") != std::string::npos, "symbol content contains compute_energy");
            check(rb_sym["items"][0]["end_line"].get<int>() - rb_sym["items"][0]["start_line"].get<int>() < 20, "symbol extraction returns tight slice, not full 125-line file");

            // 2b. Context epochs, force_full and CHANGED_DIFF.
            const auto unscoped = tool_read_bundle(p, db, {{"paths", {"math.cpp"}}, {"session_id", "sess-test-1"}});
            const auto unscoped_again = tool_read_bundle(p, db, {{"paths", {"math.cpp"}}, {"session_id", "sess-test-1"}});
            check(unscoped.at("items").at(0).at("status") == "OK" &&
                  unscoped_again.at("items").at(0).at("status") == "OK",
                  "session ids alone cannot skip content when the caller's context is unknown");
            auto rb1 = tool_read_bundle(p, db, {{"paths", Json::array({"math.cpp"})}, {"session_id", "sess-test-1"}, {"context_epoch", "initial"}});
            check(rb1["items"][0]["status"] == "OK", "first session read returns OK");

            auto rb2 = tool_read_bundle(p, db, {{"paths", Json::array({"math.cpp"})}, {"session_id", "sess-test-1"}, {"context_epoch", "initial"}});
            check(rb2["items"][0]["status"] == "UNCHANGED_IN_SESSION", "second identical session read auto-skipped via SQLite session_read_cache");
            check(rb2.value("files_skipped_by_session_cache", 0) == 1, "files_skipped_by_session_cache == 1");
            check(rb2["items"][0].value("bytes_saved", size_t{0}) > 1000, "bytes_saved > 1000");

            const auto first_new_epoch = tool_read_bundle(p, db, {
                {"items", Json::array({{{"path", "math.cpp"}, {"known_sha256", rb1["items"][0]["sha256"]}}})},
                {"session_id", "sess-test-1"}, {"context_epoch", "after-compact"}
            });
            check(first_new_epoch["items"][0]["content"] == rb1["items"][0]["content"],
                  "first read after compaction returns the text even with the prior disk hash");
            const auto isolated = tool_read_bundle(p, db, {
                {"paths", {"math.cpp"}}, {"session_id", "another-session"}, {"context_epoch", "initial"}
            });
            check(isolated["items"][0]["status"] == "OK", "context epochs cannot share deliveries across sessions");
            const auto numbered = tool_read_bundle(p, db, {
                {"paths", {"math.cpp"}}, {"session_id", "sess-test-1"}, {"context_epoch", "initial"},
                {"with_line_numbers", true}
            });
            check(numbered["items"][0]["status"] == "OK", "rendered line-number selector has its own delivery");

            Json bounded_args = {{"paths", {"math.cpp"}}, {"session_id", "wire-budget"},
                                 {"context_epoch", "initial"}, {"token_budget", 256}};
            tool_read_bundle(p, db, bounded_args);
            bounded_args.erase("token_budget");
            const auto after_bounding = tool_read_bundle(p, db, bounded_args);
            check(after_bounding["items"][0]["status"] == "OK",
                  "an envelope exceeding the wire budget cannot create a cache hit");

            auto rb_force = tool_read_bundle(p, db, {{"paths", Json::array({"math.cpp"})}, {"session_id", "sess-test-1"}, {"context_epoch", "initial"}, {"force_full", true}});
            check(rb_force["items"][0]["status"] == "OK", "force_full:true bypasses session dedup cleanly");

            // Verify agent_wake working_set before external edit -> UNCHANGED
            auto wake1 = tool_agent_wake(p, db, {{"session_id", "sess-test-1"}, {"context_epoch", "initial"}});
            check(wake1["benchmark_metrics"]["BM1_schema_bytes_core"].get<size_t>() == core_b, "agent_wake reports live dynamic BM1 core bytes");
            check(wake1["benchmark_metrics"]["BM1_schema_bytes_full"].get<size_t>() == full_b, "agent_wake reports live dynamic BM1 full bytes");
            check(!wake1["working_set"].empty() && wake1["working_set"][0]["disk_state"] == "UNCHANGED", "agent_wake working_set reports UNCHANGED");

            // Modify 1 line of math.cpp externally
            std::string mod = cpp.str();
            const size_t pos = mod.find("0.5 * mass * velocity * velocity");
            check(pos != std::string::npos, "find formula in math.cpp");
            mod.replace(pos, 32, "0.5 * mass * velocity * velocity + 1.0");
            write_text(temp_base / L"src" / L"math.cpp", mod);

            // agent_wake now detects MODIFIED_SINCE_LAST_READ
            auto wake2 = tool_agent_wake(p, db, {{"session_id", "sess-test-1"}, {"context_epoch", "initial"}});
            check(wake2["working_set"][0]["disk_state"] == "MODIFIED_SINCE_LAST_READ", "agent_wake detects MODIFIED_SINCE_LAST_READ");

            // read_bundle with session_id returns compact CHANGED_DIFF instead of full 125-line file!
            auto rb_diff = tool_read_bundle(p, db, {{"paths", Json::array({"math.cpp"})}, {"session_id", "sess-test-1"}, {"context_epoch", "initial"}});
            check(rb_diff["items"][0]["status"] == "CHANGED_DIFF", "modified file returns compact CHANGED_DIFF");
            check(rb_diff.value("files_returned_as_diff", 0) == 1, "files_returned_as_diff == 1");
            const std::string diff_txt = rb_diff["items"][0]["diff"].get<std::string>();
            check(diff_txt.find("-    return 0.5 * mass * velocity * velocity;") != std::string::npos &&
                  diff_txt.find("+    return 0.5 * mass * velocity * velocity + 1.0;") != std::string::npos,
                  "CHANGED_DIFF contains exact old/new lines");
            check(diff_txt.size() < mod.size() / 3, "CHANGED_DIFF is dramatically smaller than full file");

            // 2c. Bundle token_budget defers remaining files cleanly + SYMBOL_NOT_FOUND guard
            auto rb_bud = tool_read_bundle(p, db, {{"paths", Json::array({"math.cpp", "other.cpp"})}, {"bundle_token_budget", 100}});
            check(rb_bud.value("budget_truncated", false) && rb_bud["deferred_items"].size() == 1,
                  "bundle_token_budget cleanly defers overflow items without silent drop");
            auto rb_missing_sym = tool_read_bundle(p, db, {{"items", Json::array({{{"path", "math.cpp"}, {"symbol", "nonexistent_fn_xyz"}}})}});
            check(rb_missing_sym["items"][0]["status"] == "SYMBOL_NOT_FOUND",
                  "missing symbol returns SYMBOL_NOT_FOUND instead of dumping whole file");
        }

        // =====================================================================
        // 3. SINGLE-PASS MULTI-PATTERN SEARCH (patterns[], count_only, files_only, raw_evidence_path)
        // =====================================================================
        {
            Database db(p);
            auto sp = tool_search_pattern(p, db, {
                {"patterns", Json::array({
                    "TODO",
                    "FIXME",
                    {{"name", "energy_fn"}, {"pattern", "compute_energy"}},
                    {{"name", "int_fn"}, {"pattern", "int\\s+helper_[a-z]+\\("}, {"is_regex", true}}
                })},
                {"preserve_raw_evidence", true}
            });
            check(sp["mode"] == "multi_pattern_single_pass", "multi-pattern single-pass mode active");
            check(sp["patterns_count"].get<int>() == 4, "4 patterns evaluated in 1 call");
            check(sp["single_pass_disk_reads"].get<int>() == 2, "only 2 files read once across all 4 patterns");
            check(sp["results_by_pattern"][0]["total_hits"].get<int>() == 2, "TODO found twice across 2 files");
            check(sp["results_by_pattern"][1]["total_hits"].get<int>() == 1, "FIXME found once");
            check(sp["results_by_pattern"][2]["total_hits"].get<int>() == 1, "compute_energy found once");
            check(sp["results_by_pattern"][3]["total_hits"].get<int>() == 2, "regex int helper_* found twice");
            check(sp.contains("raw_evidence_path") && fs::is_regular_file(fs::path(wide(sp["raw_evidence_path"].get<std::string>())), ec),
                  "preserve_raw_evidence saved valid raw JSON file");

            auto sp_cnt = tool_search_pattern(p, db, {{"patterns", Json::array({"TODO", "FIXME"})}, {"count_only", true}});
            check(sp_cnt["results_by_pattern"][0]["total_hits"].get<int>() == 2 && !sp_cnt["results_by_pattern"][0].contains("items"),
                  "count_only omits line items while reporting exact counts");
        }

        // =====================================================================
        // 4. RUN_VERIFIED BATCH/DAG + WIN32 IOCP + GET_RAW_EVIDENCE + NEGATIVE CYCLE/STOP_ON_ERROR
        // =====================================================================
        {
            Database db(p);
            auto batch = tool_run_verified(p, db, {
                {"parallel", true},
                {"allow_no_tests", true},
                {"commands", Json::array({
                    {{"id", "a"}, {"command", "echo ALPHA_LINE_1 && echo PASSED"}},
                    {{"id", "b"}, {"command", "echo BETA_LINE_1 && echo PASSED"}},
                    {{"id", "c"}, {"command", "echo GAMMA_LINE_1 && echo PASSED"}, {"depends_on", Json::array({"a", "b"})}}
                })}
            });
            check(batch.value("ok", false), "3-step parallel DAG batch run_verified passed");
            check(batch.value("dag_waves_executed", 0) == 2, "DAG executed in 2 waves (a+b parallel, then c)");
            check(batch.value("steps_passed", 0) == 3, "all 3 steps passed");

            // Retrieve lossless raw evidence from step a
            const std::string run_a_id = batch["steps"][0]["run_id"].get<std::string>();
            auto raw_ev = tool_run_verified(p, db, {{"action", "get_raw_evidence"}, {"run_id", run_a_id}, {"pattern", "ALPHA_LINE_1"}});
            check(raw_ev.value("ok", false) && raw_ev["content"].get<std::string>().find("ALPHA_LINE_1") != std::string::npos,
                  "get_raw_evidence retrieved lossless raw line from combined.log");

            // Negative test 1: DAG cycle rejection
            bool cyc_rejected = false;
            try {
                tool_run_verified(p, db, {
                    {"commands", Json::array({
                        {{"id", "x"}, {"command", "echo x"}, {"depends_on", Json::array({"y"})}},
                        {{"id", "y"}, {"command", "echo y"}, {"depends_on", Json::array({"x"})}}
                    })}
                });
            } catch (const std::exception& e) {
                cyc_rejected = std::string(e.what()).find("BATCH_RUN_DAG_CYCLE") != std::string::npos;
            }
            check(cyc_rejected, "run_verified rejects cyclic command DAG with BATCH_RUN_DAG_CYCLE");

            // Negative test 2: stop_on_error skips dependent step
            auto fail_batch = tool_run_verified(p, db, {
                {"parallel", false},
                {"stop_on_error", true},
                {"commands", Json::array({
                    {{"id", "bad"}, {"command", "exit /b 1"}},
                    {{"id", "after"}, {"command", "echo SHOULD_NOT_RUN"}, {"depends_on", Json::array({"bad"})}}
                })}
            });
            check(!fail_batch.value("ok", true) && fail_batch.value("steps_failed", 0) == 1 && fail_batch.value("steps_skipped", 0) == 1,
                  "stop_on_error skips downstream dependent step after failure");

            // IOCP timeout kill test
            auto t_proc = run_process({"cmd.exe", "/c", "ping -n 6 127.0.0.1 >nul"}, temp_base, "", temp_base / L"logs" / L"iocp_to", 300);
            check(t_proc.value("timed_out", false), "Win32 IOCP run_process cleanly enforces timeout and terminates job tree");
        }

        // =====================================================================
        // 5. UNIVERSAL SESSION FORENSIC ANALYZER (CODEX, CLAUDE FORKS, ANTIGRAVITY, A/B, INSTRUCTIONS)
        // =====================================================================
        // A positive increment within one reset window, then a reset and a measured zero.
        const fs::path meter_log = temp_base / L"logs" / L"meter.jsonl";
        {
            std::string contents;
            auto sample = [&](int pct, int reset, const char* timestamp) {
                contents += Json{{"type","event_msg"},{"timestamp",timestamp},{"payload",{
                    {"type","token_count"},{"rate_limits",{{"limit_id","fixture"},
                    {"primary",{{"used_percent",pct},{"window_minutes",300},{"resets_at",reset}}}}}
                }}}.dump() + "\n";
            };
            sample(7, 100, "2026-11-30T13:00:00Z");
            sample(9, 100, "2026-11-30T13:00:05Z");
            sample(14, 200, "2026-11-30T13:00:10Z");
            sample(14, 200, "2026-11-30T13:00:15Z");
            write_text(meter_log, contents);
            Database db(p);
            const Json analyze_args = {{"action","analyze"},{"path",path_text(meter_log)},{"format","codex"}};
            const auto before = tool_session_audit(std::optional<Project>(p), &db, analyze_args);
            check(before["quota_observation"]["observed_pct_points"] == 2.0 &&
                  before["quota_observation"]["unattributed_pct_points"] == 2.0 &&
                  before["quota_observation"]["incomparable_intervals"] == 1,
                  "quota counts the same window increment without assigning it to a response");
            auto legacy_report = before;
            legacy_report.erase("quota_observation");
            db.exec("UPDATE session_telemetry_runs SET summary_json=? WHERE session_key=?",
                    {legacy_report.dump(), before["session_key"].get<std::string>()});
            const auto legacy_list = tool_session_audit(std::optional<Project>(p), &db, {{"action", "list"}});
            check(legacy_list["items"][0]["quota_pct_delta"].is_null() &&
                  legacy_list["items"][0]["quota_status"] == "unknown_legacy",
                  "older catalogs remain readable and do not acquire a measured quota");
            const auto stamp = fs::last_write_time(meter_log);
            const auto pos = contents.find("\"used_percent\":9");
            check(pos != std::string::npos, "fixture has an editable sample");
            contents[pos + std::string("\"used_percent\":").size()] = '7';
            write_text(meter_log, contents);
            fs::last_write_time(meter_log, stamp);
            const auto after = tool_session_audit(std::optional<Project>(p), &db, analyze_args);
            check(after["quota_observation"]["observed_pct_points"] == 0.0 &&
                  after["file_sha256"] != before["file_sha256"] && !after["cached_hit"].get<bool>(),
                  "same size and timestamp edits invalidate the cache and preserve a measured zero");
        }
        const fs::path codex_log = temp_base / L"logs" / L"codex_sample.jsonl";
        {
            std::ostringstream s;
            s << Json{{"timestamp","2026-11-30T08:00:00Z"},{"type","session_meta"},{"payload",{{"base_instructions","base rules text"}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:01Z"},{"type","turn_context"},{"payload",{{"model","gpt-6.2-sol"}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:01Z"},{"type","response_item"},{"payload",{{"type","message"},{"role","user"},{"content",Json::array({{{"type","input_text"},{"text","AGENTS.md\n## 1. Veracidad\nfoo\n## 1. Veracidad\nbar"}}})}}}}.dump() << "\n";
            // Turn 1: exec with Promise.all + empty write_stdin poll
            s << Json{{"timestamp","2026-11-30T08:00:02Z"},{"type","response_item"},{"payload",{{"type","custom_tool_call"},{"name","exec"},{"call_id","c1"},{"input","await Promise.all([tools.exec_command({cmd:'rg foo'}), tools.write_stdin({chars:\"\"})])"}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:03Z"},{"type","token_usage_record"},{"payload",{{"response_id","r1"},{"usage",{{"input_tokens",450000},{"cached_input_tokens",400000},{"output_tokens",500},{"reasoning_output_tokens",200}}}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:03Z"},{"type","event_msg"},{"payload",{{"type","token_count"},{"rate_limits",{{"primary",{{"used_percent",10.0}}}}}}}}.dump() << "\n";
            // Turn 2: wait-only turn + compaction drop (450k -> 42k) + +6% quota burned!
            s << Json{{"timestamp","2026-11-30T08:00:10Z"},{"type","response_item"},{"payload",{{"type","function_call"},{"name","wait"},{"call_id","c2"},{"arguments","{\"yield_time_ms\":10000}"}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:11Z"},{"type","token_usage_record"},{"payload",{{"response_id","r2"},{"usage",{{"input_tokens",42000},{"cached_input_tokens",38000},{"output_tokens",150},{"reasoning_output_tokens",120}}}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:11Z"},{"type","event_msg"},{"payload",{{"type","token_count"},{"rate_limits",{{"primary",{{"used_percent",16.0}}}}}}}}.dump() << "\n";
            // Turn 3: apply_patch edit turn (+4% quota)
            s << Json{{"timestamp","2026-11-30T08:00:20Z"},{"type","response_item"},{"payload",{{"type","custom_tool_call"},{"name","exec"},{"call_id","c3"},{"input","tools.apply_patch({patch:'*** Update File: a.cpp'})"}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:21Z"},{"type","token_usage_record"},{"payload",{{"response_id","r3"},{"usage",{{"input_tokens",45000},{"cached_input_tokens",40000},{"output_tokens",600},{"reasoning_output_tokens",100}}}}}}.dump() << "\n";
            s << Json{{"timestamp","2026-11-30T08:00:21Z"},{"type","event_msg"},{"payload",{{"type","token_count"},{"rate_limits",{{"primary",{{"used_percent",20.0}}}}}}}}.dump() << "\n";
            write_text(codex_log, s.str());
        }

        const fs::path claude_a = temp_base / L"logs" / L"claude_a.jsonl";
        const fs::path claude_b = temp_base / L"logs" / L"claude_b.jsonl";
        {
            std::ostringstream sa;
            sa << Json{{"type","api-request-shape"},{"shape",{{"system","sys"},{"tools",Json::array({{{"name","Bash"}},{{"name","mcp__Claude_Browser__click"}}})}}}}.dump() << "\n";
            sa << Json{{"type","assistant"},{"message",{{"id","msg_shared_1"},{"model","claude-opus-5-5"},{"usage",{{"input_tokens",10},{"cache_creation_input_tokens",5000},{"cache_read_input_tokens",20000},{"output_tokens",300},{"output_tokens_details",{{"thinking_tokens",100}}}}},{"content",Json::array({{{"type","tool_use"},{"id","t1"},{"name","Read"},{"input",{{"file_path","C:/repo/a.cpp"}}}},{{"type","tool_use"},{"id","t2"},{"name","Read"},{"input",{{"file_path","C:/repo/shot.png"}}}}})}}}}.dump() << "\n";
            sa << Json{{"type","system"},{"subtype","compact_boundary"},{"compactMetadata",{{"preTokens",900000},{"postTokens",30000}}}}.dump() << "\n";
            sa << Json{{"type","assistant"},{"message",{{"id","msg_only_a"},{"model","claude-opus-5-5"},{"usage",{{"input_tokens",10},{"cache_creation_input_tokens",1000},{"cache_read_input_tokens",30000},{"output_tokens",400}}},{"content",Json::array({{{"type","tool_use"},{"id","t3"},{"name","Read"},{"input",{{"file_path","C:/repo/a.cpp"}}}},{{"type","tool_use"},{"id","t4"},{"name","Edit"},{"input",{{"file_path","C:/repo/a.cpp"}}}}})}}}}.dump() << "\n";
            write_text(claude_a, sa.str());
            std::ostringstream sb;
            sb << Json{{"type","derived-from"},{"sessions",Json::array({{{"id","claude_a"},{"via","fork"}}})}}.dump() << "\n";
            sb << Json{{"type","assistant"},{"message",{{"id","msg_shared_1"},{"model","claude-opus-5-5"},{"usage",{{"input_tokens",10},{"cache_creation_input_tokens",5000},{"cache_read_input_tokens",20000},{"output_tokens",300}}},{"content",Json::array({{{"type","tool_use"},{"id","t1"},{"name","Bash"},{"input",{{"command","grep TODO src/"}}}}})}}}}.dump() << "\n";
            write_text(claude_b, sb.str());
        }

        const fs::path agy_base = temp_base / L"logs" / L"agy_baseline.jsonl";
        const fs::path agy_opt = temp_base / L"logs" / L"agy_optimized.jsonl";
        {
            std::ostringstream s1;
            s1 << Json{{"type","PLANNER_RESPONSE"},{"model","gemini-4-neon-xhigh"},{"input_tokens",40000},{"cache_read_tokens",100000},{"output_tokens",500},{"tool_calls",Json::array({{{"name","read_file"},{"args",{{"Path","C:/repo/a.cpp"},{"StartLine",1},{"EndLine",200}}}}})}}.dump() << "\n";
            s1 << Json{{"type","PLANNER_RESPONSE"},{"model","gemini-4-neon-xhigh"},{"input_tokens",42000},{"cache_read_tokens",120000},{"output_tokens",500},{"tool_calls",Json::array({{{"name","read_file"},{"args",{{"Path","C:/repo/a.cpp"},{"StartLine",201},{"EndLine",400}}}}})}}.dump() << "\n";
            s1 << Json{{"type","CHECKPOINT"},{"input_tokens",2000},{"cache_read_tokens",50000},{"output_tokens",1000}}.dump() << "\n";
            s1 << Json{{"type","PLANNER_RESPONSE"},{"model","gemini-4-neon-xhigh"},{"input_tokens",38000},{"cache_read_tokens",80000},{"output_tokens",600},{"tool_calls",Json::array({{{"name","read_file"},{"args",{{"Path","C:/repo/a.cpp"},{"StartLine",1},{"EndLine",200}}}},{{"name","edit_file"},{"args",{{"Path","C:/repo/a.cpp"}}}}})}}.dump() << "\n";
            write_text(agy_base, s1.str());

            std::ostringstream s2;
            s2 << Json{{"type","PLANNER_RESPONSE"},{"model","gemini-4-neon-xhigh"},{"input_tokens",25000},{"cache_read_tokens",60000},{"output_tokens",450},{"tool_calls",Json::array({{{"name","call_mcp_tool"},{"args",{{"ServerName","migratool"},{"ToolName","read_bundle"}}}},{{"name","edit_file"},{"args",{{"Path","C:/repo/a.cpp"}}}}})}}.dump() << "\n";
            write_text(agy_opt, s2.str());
        }

        {
            Database db(p);
            auto cx = tool_session_audit(std::optional<Project>(p), &db, {{"action", "analyze"}, {"path", path_text(codex_log)}});
            check(cx["platform"] == "codex", "auto-detected codex transcript");
            check(cx["compactions"].get<int>() == 1, "detected 450k->42k compaction drop");
            check(cx["quota_5h"]["cumulative_pct_delta"].get<double>() == 10.0, "exact Codex 5h quota delta = 10.0 pp");
            check(cx["turn_categories"]["wait_or_sleep_only"]["quota_share_pct"].get<double>() == 60.0, "wait_or_sleep_only attributed 60% of quota delta");
            check(cx["duplicated_instruction_headings_count"].get<int>() == 1, "detected duplicated AGENTS.md heading");
            check(cx["codex_execution"]["write_stdin_empty_polls"].get<int>() == 1, "detected empty write_stdin polling");

            // Second call hits SQLite SHA-256 cache!
            auto cx_cached = tool_session_audit(std::optional<Project>(p), &db, {{"action", "analyze"}, {"path", path_text(codex_log)}});
            check(cx_cached.value("cached_hit", false), "unchanged transcript hits SQLite session_telemetry_runs cache");

            // Claude fork deduplication across 2 files
            auto cl = tool_session_audit(std::optional<Project>(p), &db, {{"action", "analyze"}, {"paths", Json::array({path_text(claude_a), path_text(claude_b)})}});
            check(cl["claude_fork_deduplication"]["fork_overlap_detected"].get<bool>(), "detected Claude fork overlap");
            check(cl["claude_fork_deduplication"]["fork_duplicated_message_ids"].get<int>() == 1, "exact duplicated message id count = 1");
            check(cl["sessions"][0]["read_taxonomy"]["post_compaction_reread"].get<int>() == 1, "Claude post_compaction_reread == 1");
            check(cl["sessions"][0]["read_taxonomy"]["image_read"].get<int>() == 1, "Claude image_read == 1");

            // Antigravity taxonomy + A/B compare
            auto ag = tool_session_audit(std::optional<Project>(p), &db, {{"action", "analyze"}, {"path", path_text(agy_base)}});
            check(ag["platform"] == "antigravity" && ag["compactions"].get<int>() == 1, "Antigravity checkpoint detected");
            check(ag["read_taxonomy"]["chunked_continuation_read"].get<int>() == 1, "Antigravity chunked_continuation_read == 1");
            check(ag["read_taxonomy"]["post_compaction_amnesia_reread"].get<int>() == 1, "Antigravity post_compaction_amnesia_reread == 1");

            auto cmp = tool_session_audit(std::optional<Project>(p), &db, {
                {"action", "compare"},
                {"baseline_paths", Json::array({path_text(agy_base)})},
                {"candidate_paths", Json::array({path_text(agy_opt)})}
            });
            check(cmp["primary_reduction_pct"].get<double>() > 50.0, "A/B compare measured >50% reduction");
            check(cmp["comparison_basis"]["metric"] == "recorded_tokens", "comparison declares its measured unit");
            check(cmp["metrics"]["quota_5h_pct_delta"]["baseline"].is_null(),
                  "an unsupported meter is unavailable rather than zero");
            const auto cross_host = tool_session_audit(std::optional<Project>(p), &db, {
                {"action", "compare"}, {"baseline_paths", {path_text(codex_log)}},
                {"candidate_paths", {path_text(agy_opt)}}
            });
            check(cross_host["primary_reduction_pct"].is_null(), "different providers are not a comparable stratum");
            const auto no_usage = temp_base / L"logs" / L"agy_no_usage.jsonl";
            write_text(no_usage, Json{{"type", "PLANNER_RESPONSE"}, {"tool_calls", Json::array()}}.dump() + "\n");
            const auto incomplete = tool_session_audit(std::optional<Project>(p), &db, {
                {"action", "compare"}, {"baseline_paths", {path_text(agy_base)}},
                {"candidate_paths", {path_text(no_usage)}}
            });
            check(incomplete["primary_reduction_pct"].is_null() &&
                  incomplete["metrics"]["recorded_tokens"]["candidate"].is_null(),
                  "missing token records cannot become a zero-cost candidate");
            check(cmp["engineering_verdict"] == "EXTRAORDINARY_GT_50PCT_VERIFY_PARITY", "A/B verdict tier matches ChatGPT §7 scale");

            auto cmp_reg = tool_session_audit(std::optional<Project>(p), &db, {
                {"action", "compare"},
                {"baseline_paths", Json::array({path_text(agy_opt)})},
                {"candidate_paths", Json::array({path_text(agy_base)})}
            });
            check(cmp_reg["engineering_verdict"] == "REGRESSION", "A/B compare flags negative delta as REGRESSION");

            // audit_instructions test
            const fs::path agents_md = temp_base / L"AGENTS.md";
            std::ostringstream am;
            am << "# Reglas\n## 1. Veracidad\nNo mock.\n## 1. Veracidad\nNo remove_all.\nD:\\DevTools\n";
            for (int i = 0; i < 210; ++i) am << "Line " << i << "\n";
            write_text(agents_md, am.str());
            auto inst = tool_session_audit(std::optional<Project>(p), &db, {{"action", "audit_instructions"}, {"paths", Json::array({path_text(agents_md)})}});
            check(inst["items"][0]["exceeds_200_line_guideline"].get<bool>(), "audit_instructions flags >200 line AGENTS.md");
            check(inst["items"][0]["duplicated_headings_count"].get<int>() == 1, "audit_instructions detects duplicated heading");
            check(inst["items"][0]["rules_offloadable_to_migratool"].size() >= 3, "audit_instructions flags rules enforceable by Migratool");
        }

        // =====================================================================
        // 6. NATIVE WINDOWS WIC VISUAL AUDIT (DIFF + BOUNDING BOX + BLANK + CONTACT SHEET)
        // =====================================================================
        {
            const fs::path base1 = temp_base / L"base_imgs" / L"view1.png";
            const fs::path base2 = temp_base / L"base_imgs" / L"view2.png";
            const fs::path cur1 = temp_base / L"imgs" / L"view1.png";
            const fs::path cur2 = temp_base / L"imgs" / L"view2.png";
            const fs::path blank = temp_base / L"imgs" / L"blank.png";
            const fs::path sheet = temp_base / L"imgs" / L"contact_sheet.png";

            auto grad = [](uint32_t x, uint32_t y, uint8_t& b, uint8_t& g, uint8_t& r) {
                r = static_cast<uint8_t>((x * 4) & 255);
                g = static_cast<uint8_t>((y * 5) & 255);
                b = static_cast<uint8_t>(((x + y) * 3) & 255);
            };
            write_test_png(base1, 64, 48, grad);
            write_test_png(cur1, 64, 48, grad); // identical to base1
            write_test_png(base2, 64, 48, grad);
            write_test_png(cur2, 64, 48, [&](uint32_t x, uint32_t y, uint8_t& b, uint8_t& g, uint8_t& r) {
                grad(x, y, b, g, r);
                if (x >= 20 && x < 30 && y >= 15 && y < 25) { r = 250; g = 10; b = 10; }
            });
            write_test_png(blank, 64, 48, [](uint32_t, uint32_t, uint8_t& b, uint8_t& g, uint8_t& r) { r = 255; g = 255; b = 255; });
            const std::string cur2_sha_before = hash_file(cur2);

            auto va = tool_visual_audit(std::nullopt, nullptr, {
                {"images", Json::array({path_text(cur1), path_text(cur2), path_text(blank)})},
                {"baseline_dir", path_text(temp_base / L"base_imgs")},
                {"contact_sheet_out", path_text(sheet)},
                {"cols", 2},
                {"thumb_width", 64},
                {"thumb_height", 48}
            });
            check(va.value("ok", false) && va.value("originals_untouched", false), "visual_audit succeeded without altering originals");
            check(va["items"][0]["status"] == "IDENTICAL_TO_BASELINE", "identical PNG skipped as IDENTICAL_TO_BASELINE");
            check(va["items"][1]["status"] == "CHANGED_VS_BASELINE" && va["items"][1]["diff_pixels"].get<int>() == 100,
                  "modified PNG detected exact 100 changed pixels");
            check(va["items"][1]["diff_bbox"]["x"].get<int>() == 20 && va["items"][1]["diff_bbox"]["y"].get<int>() == 15 &&
                  va["items"][1]["diff_bbox"]["w"].get<int>() == 10 && va["items"][1]["diff_bbox"]["h"].get<int>() == 10,
                  "exact pixel diff bounding box {20,15,10,10}");
            check(va["items"][2]["blank_or_uniform"].get<bool>(), "solid-white PNG flagged as blank_or_uniform");
            check(fs::is_regular_file(sheet, ec) && fs::file_size(sheet, ec) > 100, "contact sheet PNG generated cleanly");
            check(va["contact_sheet"]["cells"].size() == 3, "contact sheet reports 3 cell coordinate entries");
            check(hash_file(cur2) == cur2_sha_before, "original PNG SHA-256 100% untouched");
        }

        // =====================================================================
        // 7. LIVE MCP SUBPROCESS: --profile core --compact-wire + PROJECTLESS session_audit
        // =====================================================================
        {
            const fs::path cli = find_cli_exe(repo_root);
            if (fs::is_regular_file(cli, ec)) {
                SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
                HANDLE r_in = nullptr, w_in = nullptr, r_out = nullptr, w_out = nullptr;
                check(CreatePipe(&r_in, &w_in, &sa, 0) && CreatePipe(&r_out, &w_out, &sa, 0), "CreatePipe for live MCP test");
                SetHandleInformation(w_in, HANDLE_FLAG_INHERIT, 0);
                SetHandleInformation(r_out, HANDLE_FLAG_INHERIT, 0);
                HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
                STARTUPINFOW si{sizeof(si)};
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdInput = r_in; si.hStdOutput = w_out; si.hStdError = nul;
                PROCESS_INFORMATION pi{};
                std::wstring cmd = quote_arg(cli.wstring()) + L" mcp --profile core --compact-wire";
                const BOOL ok = CreateProcessW(cli.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, temp_base.c_str(), &si, &pi);
                CloseHandle(r_in); CloseHandle(w_out); CloseHandle(nul);
                check(ok != FALSE, "started MCP --profile core --compact-wire");
                CloseHandle(pi.hThread);

                std::string pending_buf;
                auto mcp_write = [&](const Json& msg) {
                    const std::string bytes = msg.dump() + "\n";
                    DWORD wr = 0;
                    check(WriteFile(w_in, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr) && wr == bytes.size(), "MCP write");
                };
                auto mcp_read = [&]() -> Json {
                    const auto start = GetTickCount64();
                    while (GetTickCount64() - start < 15000) {
                        const auto nl = pending_buf.find('\n');
                        if (nl != std::string::npos) {
                            auto ln = pending_buf.substr(0, nl);
                            pending_buf.erase(0, nl + 1);
                            return Json::parse(ln);
                        }
                        DWORD avail = 0;
                        if (!PeekNamedPipe(r_out, nullptr, 0, nullptr, &avail, nullptr)) break;
                        if (avail > 0) {
                            char buf[8192];
                            DWORD got = 0;
                            if (ReadFile(r_out, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) && got > 0) {
                                pending_buf.append(buf, got);
                            }
                        } else {
                            Sleep(10);
                        }
                    }
                    throw std::runtime_error("MCP timeout reading response");
                };

                mcp_write({{"jsonrpc","2.0"},{"id",1},{"method","initialize"},{"params",{{"protocolVersion","2025-11-25"},{"clientInfo",{{"name","test"}}}}}});
                auto r1 = mcp_read();
                check(r1["id"] == 1, "MCP initialize response received");
                mcp_write({{"jsonrpc","2.0"},{"method","notifications/initialized"}});
                mcp_write({{"jsonrpc","2.0"},{"id",2},{"method","tools/list"},{"params",Json::object()}});
                auto r2 = mcp_read();
                check(r2["result"]["tools"].size() == 12, "live MCP --profile core lists 12 tools");
                mcp_write({{"jsonrpc","2.0"},{"id",3},{"method","tools/call"},{"params",{{"name","session_audit"},{"arguments",{{"action","analyze"},{"path",path_text(codex_log)}}}}}});
                auto r3 = mcp_read();
                check(!r3["result"].value("isError", true), "projectless MCP session_audit succeeded");
                check(!r3["result"].contains("structuredContent"), "--compact-wire omits duplicate structuredContent");
                const auto parsed_body = Json::parse(r3["result"]["content"][0]["text"].get<std::string>());
                check(parsed_body["platform"] == "codex", "MCP session_audit returned valid codex analysis");

                CloseHandle(w_in);
                if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 99);
                CloseHandle(pi.hProcess);
                CloseHandle(r_out);
            }
        }

        // =====================================================================
        // 8. PHASE 2 CODEX ARRAY OUTPUT ERRORS, TRUNCATIONS, YIELDS & READ TAXONOMY
        // =====================================================================
        {
            const fs::path codex_p2 = temp_base / L"codex_p2.jsonl";
            write_text(codex_p2,
                "{\"type\":\"session_meta\",\"payload\":{\"base_instructions\":\"codex\"}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":\"tools.exec_command({cmd:\\\"Get-Content -LiteralPath 'src/alpha.cpp'\\\"})\\ntools.view_image({path:'ui/shot1.png'})\\n\"}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call_output\",\"output\":\"Script running with cell ID g9:1\\nWall time 1.0 seconds\\nOutput:\\n\"}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"function_call\",\"name\":\"wait\",\"arguments\":\"{\\\"yield_time_ms\\\":5000}\"}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"function_call_output\",\"output\":[{\"type\":\"input_text\",\"text\":\"Script completed\\n\"},{\"type\":\"input_text\",\"text\":\"Warning: truncated output (original token count: 9999)\\n{\\\"status\\\":\\\"fulfilled\\\",\\\"value\\\":{\\\"exit_code\\\":1}},{\\\"status\\\":\\\"rejected\\\"}\"}]}}\n"
                "{\"type\":\"token_usage_record\",\"payload\":{\"response_id\":\"cp2_1\",\"usage\":{\"input_tokens\":12000,\"cached_input_tokens\":8000,\"output_tokens\":200,\"reasoning_output_tokens\":50}}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":\"tools.exec_command({cmd:\\\"Get-Content -LiteralPath 'src/alpha.cpp'\\\"})\\n\"}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":\"tools.apply_patch({patch:\\\"*** Update File: src/alpha.cpp\\\\n\\\"})\\n\"}}\n"
                "{\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":\"tools.exec_command({cmd:\\\"Get-Content -LiteralPath 'src/alpha.cpp'\\\"})\\n\"}}\n"
                "{\"type\":\"token_usage_record\",\"payload\":{\"response_id\":\"cp2_2\",\"usage\":{\"input_tokens\":14000,\"cached_input_tokens\":10000,\"output_tokens\":300,\"reasoning_output_tokens\":70}}}\n");
            auto cp2 = tool_session_audit(std::nullopt, nullptr, {{"action", "analyze"}, {"path", path_text(codex_p2)}});
            check(cp2["tool_errors"].get<int>() == 2, "Codex input_text array detects non-zero exit_code + rejected promise");
            check(cp2["codex_execution"]["truncated_outputs"].get<int>() == 1, "Codex detects Warning: truncated output");
            check(cp2["codex_execution"]["yield_cells"].get<int>() == 1, "Codex detects Script running with cell ID");
            check(cp2["codex_execution"]["rejected_promises"].get<int>() == 1, "Codex detects rejected promise count");
            check(cp2["read_distinct_paths"].get<int>() == 1, "Codex tracks Get-Content distinct source paths");
            check(cp2["read_taxonomy"]["first_read_in_session"].get<int>() == 1, "Codex tracks first_read_in_session");
            check(cp2["read_taxonomy"]["reread_without_edit"].get<int>() == 1, "Codex tracks reread_without_edit");
            check(cp2["read_taxonomy"]["post_edit_reread"].get<int>() == 1, "Codex resets read tracking after apply_patch");
            check(cp2["read_taxonomy"]["image_read"].get<int>() == 1, "Codex tracks view_image reads");
            check(cp2["reread_pct"].get<double>() > 0.0, "Codex computes non-zero reread_pct");
        }

        // =====================================================================
        // 9. PHASE 2 PARALLEL BATCH ANALYZE + DISCOVER + HOST_READINESS (SANITIZED)
        // =====================================================================
        {
            const fs::path corpus_dir = temp_base / L"corpus";
            const fs::path sub_dir = corpus_dir / L"subagents";
            fs::create_directories(sub_dir, ec);
            fs::copy_file(codex_log, corpus_dir / L"c1.jsonl", fs::copy_options::overwrite_existing, ec);
            fs::copy_file(claude_a, corpus_dir / L"cl1.jsonl", fs::copy_options::overwrite_existing, ec);
            fs::copy_file(claude_b, corpus_dir / L"cl2.jsonl", fs::copy_options::overwrite_existing, ec);
            fs::copy_file(agy_base, corpus_dir / L"transcript_full.jsonl", fs::copy_options::overwrite_existing, ec);
            fs::copy_file(agy_base, corpus_dir / L"transcript.jsonl", fs::copy_options::overwrite_existing, ec); // sibling compact copy MUST be deduplicated
            fs::copy_file(claude_b, sub_dir / L"agent-sub1.jsonl", fs::copy_options::overwrite_existing, ec);

            auto disc_no_sub = tool_session_audit(std::nullopt, nullptr, {
                {"action", "discover"},
                {"dir", path_text(corpus_dir)},
                {"min_bytes", 1},
                {"analyze", true},
                {"threads", 2}
            });
            check(disc_no_sub.value("ok", false), "discover(analyze:true) succeeded");
            check(disc_no_sub["selected_count"].get<int>() == 4, "discover excludes subagents by default (4 main files)");
            check(disc_no_sub["corpus_inventory"]["subagent_files_seen"].get<int>() == 1, "discover records subagent_files_seen=1");
            check(disc_no_sub["fleet_summary"]["sessions"].get<int>() == 4, "fleet_summary aggregates all 4 analyzed sessions");
            check(disc_no_sub["fleet_summary"]["workers_used"].get<int>() == 2, "parallel batch used 2 worker threads");
            check(disc_no_sub["claude_fork_deduplication"]["fork_overlap_detected"].get<bool>(), "parallel discover preserves Claude fork dedup");

            auto disc_with_sub = tool_session_audit(std::nullopt, nullptr, {
                {"action", "discover"},
                {"dir", path_text(corpus_dir)},
                {"min_bytes", 1},
                {"include_subagents", true},
                {"analyze", false}
            });
            check(disc_with_sub["selected_count"].get<int>() == 5, "discover(include_subagents:true) includes subagent log");

            // Parallel vs serial exact parity check
            const Json batch_paths = Json::array({path_text(codex_log), path_text(claude_a), path_text(agy_base)});
            auto par_res = tool_session_audit(std::nullopt, nullptr, {{"action", "analyze"}, {"paths", batch_paths}, {"threads", 3}});
            auto ser_res = tool_session_audit(std::nullopt, nullptr, {{"action", "analyze"}, {"paths", batch_paths}, {"serial", true}});
            check(par_res["fleet_summary"]["total_turns"] == ser_res["fleet_summary"]["total_turns"], "parallel == serial total_turns");
            check(par_res["fleet_summary"]["total_tool_calls"] == ser_res["fleet_summary"]["total_tool_calls"], "parallel == serial total_tool_calls");

            // Sanitized host_readiness test with synthetic secrets that MUST NEVER leak!
            const fs::path synth_codex = temp_base / L"synth_codex.toml";
            const fs::path synth_claude = temp_base / L"synth_claude.json";
            const fs::path synth_agy = temp_base / L"synth_agy.json";
            const fs::path synth_inst = temp_base / L"SYNTH_AGENTS.md";
            write_text(synth_codex,
                "[mcp_servers.zoo_cad]\ncommand = \"zoo.exe\"\n[mcp_servers.zoo_cad.env]\nAPI_KEY = \"SUPER_SECRET_CODEX_TOKEN_999\"\n"
                "[mcp_servers.zoo-cad]\ncommand = \"zoo.exe\"\n");
            write_text(synth_claude,
                "{\"mcpServers\":{\"other_srv\":{\"command\":\"foo.exe\",\"env\":{\"SECRET\":\"SUPER_SECRET_CLAUDE_KEY_888\"}}}}");
            write_text(synth_agy,
                "{\"mcpServers\":{\"migratool\":{\"command\":\"Z:\\\\nonexistent\\\\build\\\\v2\\\\migratool-cli-0.3.exe\",\"args\":[\"mcp\"],\"env\":{\"TOKEN\":\"SUPER_SECRET_AGY_777\"}}}}");
            std::string long_inst = "# Rules\n## Section A\nline\n## Section A\n";
            for (int i = 0; i < 210; ++i) long_inst += "Rule line " + std::to_string(i) + "\n";
            write_text(synth_inst, long_inst);

            auto hr = tool_session_audit(std::nullopt, nullptr, {
                {"action", "host_readiness"},
                {"codex_config", path_text(synth_codex)},
                {"claude_json", path_text(synth_claude)},
                {"claude_settings", ""},
                {"antigravity_mcp_config", path_text(synth_agy)},
                {"instruction_paths", Json::array({path_text(synth_inst)})}
            });
            check(hr.value("ok", false) && hr.value("read_only_sanitized", false), "host_readiness succeeds read-only");
            check(!hr["platforms"]["codex"]["migratool_registered"].get<bool>(), "host_readiness detects missing Migratool in Codex");
            check(hr["platforms"]["codex"]["duplicate_server_names"].size() == 1, "host_readiness detects zoo_cad / zoo-cad duplicate");
            check(!hr["platforms"]["claude"]["migratool_registered"].get<bool>(), "host_readiness detects missing Migratool in Claude");
            check(hr["platforms"]["antigravity"]["migratool_registered"].get<bool>(), "host_readiness detects Migratool in Antigravity");
            check(!hr["platforms"]["antigravity"]["migratool_config"]["command_exists_on_disk"].get<bool>(), "host_readiness flags stale Antigravity exe path");
            check(!hr["platforms"]["antigravity"]["migratool_config"]["uses_core_profile"].get<bool>(), "host_readiness flags full default profile");
            check(!hr["platforms"]["antigravity"]["migratool_config"]["uses_compact_wire"].get<bool>(), "host_readiness flags missing --compact-wire");
            check(hr["issues_count"].get<int>() >= 7, "host_readiness surfaces all config + instruction issues");
            const std::string hr_dump = hr.dump();
            check(hr_dump.find("SUPER_SECRET_CODEX_TOKEN_999") == std::string::npos, "host_readiness NEVER leaks Codex TOML secrets");
            check(hr_dump.find("SUPER_SECRET_CLAUDE_KEY_888") == std::string::npos, "host_readiness NEVER leaks Claude JSON secrets");
            check(hr_dump.find("SUPER_SECRET_AGY_777") == std::string::npos, "host_readiness NEVER leaks Antigravity JSON secrets");
            check(hr["recommended_snippets"]["codex_toml"].get<std::string>().find("--profile") != std::string::npos, "host_readiness provides copy-paste core TOML snippet");
        }

        // =====================================================================
        // 10. PHASE 2 READ_BUNDLE MULTI-SYMBOL, COL-0 CTOR & LRU CACHE CAP
        // =====================================================================
        {
            Database db(p);
            const fs::path cls_src = temp_base / L"src" / L"widget.cpp";
            write_text(cls_src,
                "struct Widget {\n"
                "    int val;\n"
                "    Widget(int v);\n"
                "    int compute(int x);\n"
                "};\n"
                "Widget::Widget(int v)\n"
                "    : val(v) {\n"
                "    val += 1;\n"
                "}\n"
                "int Widget::compute(int x) {\n"
                "    return val + x;\n"
                "}\n");
            auto ms = tool_read_bundle(p, db, {
                {"session_id", "s-multi"}, {"context_epoch", "initial"},
                {"items", Json::array({{{"path", "widget.cpp"}, {"symbols", Json::array({"Widget::Widget", "Widget::compute", "Widget::missing"})}, {"context_lines", 0}}})}
            });
            check(ms["items"][0]["status"] == "MULTI_SYMBOL_OK", "read_bundle items[].symbols extracts multiple symbols in 1 read");
            check(ms["items"][0]["symbols_found"].get<int>() == 2, "found both col-0 constructor and qualified method");
            check(ms["items"][0]["symbol_slices"][0]["content"].get<std::string>().find("Widget::Widget") != std::string::npos, "col-0 ctor slice matched");
            check(ms["items"][0]["symbol_slices"][1]["content"].get<std::string>().find("return val + x") != std::string::npos, "method slice matched");
            check(ms["items"][0]["symbol_slices"][2]["status"] == "SYMBOL_NOT_FOUND", "missing symbol safely reported in multi-symbol slice");

            auto ms2 = tool_read_bundle(p, db, {
                {"session_id", "s-multi"}, {"context_epoch", "initial"},
                {"items", Json::array({{{"path", "widget.cpp"}, {"symbols", Json::array({"Widget::Widget", "Widget::compute", "Widget::missing"})}, {"context_lines", 0}}})}
            });
            check(ms2["items"][0]["status"] == "UNCHANGED_IN_SESSION", "multi-symbol read deduplicated by session cache on 2nd call");

            // LRU cap pruning check: force cap=10 and write 14 distinct slice keys
            for (int i = 1; i <= 14; ++i) {
                tool_read_bundle(p, db, {
                    {"session_id", "s-lru-" + std::to_string(i)}, {"context_epoch", "initial"},
                    {"session_cache_max_rows", 10},
                    {"items", Json::array({{{"path", "widget.cpp"}, {"start_line", 1}, {"end_line", 3}}})}
                });
            }
            const int64_t cache_rows = db.integer("SELECT COUNT(*) FROM session_read_cache");
            check(cache_rows <= 10, "session_read_cache LRU pruning enforces session_cache_max_rows cap");
        }

        // =====================================================================
        // 11. PHASE 2 RUN_VERIFIED MSVC LINKER LNK2019 & BATCH TOP-LEVEL ERRORS
        // =====================================================================
        {
            Database db(p);
            auto lnk_batch = tool_run_verified(p, db, {
                {"commands", Json::array({
                    {{"id", "ok_step"}, {"command", "echo PASSED: ok"}, {"allow_no_tests", false}},
                    {{"id", "lnk_fail"}, {"command", "echo foo.obj : error LNK2019: unresolved external symbol _bar & exit /b 1"}, {"allow_no_tests", true}}
                })},
                {"parallel", false},
                {"stop_on_error", false}
            }, {}, nullptr);
            check(!lnk_batch.value("ok", true), "batch fails when LNK2019 step fails");
            check(lnk_batch["failed_step_ids"].size() == 1 && lnk_batch["failed_step_ids"][0] == "lnk_fail", "batch bubbles up failed_step_ids");
            check(!lnk_batch["errors"].empty() && lnk_batch["errors"][0]["tool"] == "msvc_linker" &&
                  lnk_batch["errors"][0]["code"] == "LNK2019" && lnk_batch["errors"][0]["step_id"] == "lnk_fail",
                  "run_verified distills MSVC LNK2019 linker error and bubbles to top-level errors[]");
        }

        // =====================================================================
        // 12. V3.3.0 MULTI-AGENT CAUSAL TELEMETRY, REHYDRATION, ALIASES & PROJECTLESS MCP
        // =====================================================================
        {
            // 12a. Schema invariants: visual_audit in agent-os + run_verified command schema is NOT forced array
            bool found_va_aos = false;
            for (const auto& t : aos_tools) {
                if (t.value("name", "") == "visual_audit") found_va_aos = true;
            }
            check(found_va_aos, "agent-os profile exposes visual_audit in tools/list");
            for (const auto& prof_tools : {core_tools, full_tools}) {
                for (const auto& t : prof_tools) {
                    if (t.value("name", "") == "run_verified") {
                        const auto& cmd_prop = t["inputSchema"]["properties"]["command"];
                        check(!cmd_prop.contains("type") || cmd_prop["type"] != "array",
                              "run_verified command schema accepts string or array (never array-only)");
                    }
                }
            }

            // 12b. Workspace auto-resolution (file:// URI, target-path inference, unsafe drive-root rejection)
            std::string src_uri = "file:///" + path_text(temp_base);
            for (char& ch : src_uri) if (ch == '\\') ch = '/';
            fs::path resolved_proj_path = resolve_project_selector_or_dir(src_uri);
            Project resolved_from_uri = Project::load(resolved_proj_path);
            check(canonical_win32_path(resolved_from_uri.directory()) == canonical_win32_path(temp_base),
                  "resolve_project_selector_or_dir decodes file:// URI and binds migration.json");

            fs::path inferred_proj = infer_project_from_target_path(path_text(temp_base / L"src" / L"math.cpp"));
            check(!inferred_proj.empty() && fs::is_regular_file(inferred_proj, ec),
                  "infer_project_from_target_path discovers enclosing workspace from target file");

            bool rejected_drive_root = false;
            try {
                (void)resolve_project_selector_or_dir("C:\\");
            } catch (const std::exception& ex) {
                rejected_drive_root = std::string(ex.what()).find("WORKSPACE_ROOT_UNSAFE") != std::string::npos;
            }
            check(rejected_drive_root, "resolve_project_selector_or_dir rejects unsafe filesystem drive root");

            // 12c. 3-state compaction-safe session cache + structural_anchor + cross-agent aliases
            Database db(p);
            std::string math_uri = "file:///" + path_text(temp_base / L"src" / L"math.cpp");
            for (char& ch : math_uri) if (ch == '\\') ch = '/';

            auto rb_v33_1 = tool_read_bundle(p, db, {
                {"session_id", "sess-v33"},
                {"context_epoch", "ep1"},
                {"Path", math_uri},
                {"StartLine", 40},
                {"EndLine", 50}
            });
            check(rb_v33_1["items"][0]["status"] == "OK", "top-level Antigravity Path/StartLine/EndLine + file:// URI read OK");

            auto rb_v33_2 = tool_read_bundle(p, db, {
                {"session_id", "sess-v33"},
                {"context_epoch", "ep1"},
                {"items", Json::array({{{"file_path", "math.cpp"}, {"offset", 40}, {"limit", 11}}})}
            });
            check(rb_v33_2["items"][0]["status"] == "UNCHANGED_IN_SESSION",
                  "Claude file_path/offset/limit maps to identical canonical slice [40..50] in session_read_cache");
            check(rb_v33_2["items"][0].contains("structural_anchor") &&
                  rb_v33_2["items"][0]["structural_anchor"]["signature_preview"].get<std::string>().find("helper_alpha") != std::string::npos,
                  "UNCHANGED_IN_SESSION includes structural_anchor signature for zero-amnesia orientation");

            auto wake_cp = tool_agent_wake(p, db, {{"session_id", "sess-v33"}, {"context_epoch", "ep1"}, {"after_compaction", true}});
            check(wake_cp.value("compaction_rehydration_armed", false) &&
                  wake_cp.value("compaction_marked_evicted", int64_t{0}) >= 1,
                  "agent_wake(after_compaction:true) marks prior session reads evicted from active LLM context");

            auto rb_v33_rehyd = tool_read_bundle(p, db, {
                {"session_id", "sess-v33"},
                {"context_epoch", "ep1"},
                {"Path", "math.cpp"},
                {"StartLine", 40},
                {"EndLine", 50}
            });
            check(rb_v33_rehyd["items"][0]["status"] == "REHYDRATED_AFTER_COMPACTION" &&
                  rb_v33_rehyd["items"][0]["content"].get<std::string>().find("helper_alpha") != std::string::npos,
                  "post-compaction read rehydrates full content instead of starving compacted agent");

            // Push cumulative session bytes past a small retention window (200 B) and verify REHYDRATED_CONTEXT_WINDOW
            (void)tool_read_bundle(p, db, {
                {"session_id", "sess-v33"},
                {"context_epoch", "ep1"},
                {"paths", Json::array({"math.cpp"})}
            });
            auto rb_v33_win = tool_read_bundle(p, db, {
                {"session_id", "sess-v33"},
                {"context_epoch", "ep1"},
                {"context_window_retention_bytes", 200},
                {"Path", "math.cpp"},
                {"StartLine", 40},
                {"EndLine", 50}
            });
            check(rb_v33_win["items"][0]["status"] == "REHYDRATED_CONTEXT_WINDOW" &&
                  !rb_v33_win["items"][0]["content"].get<std::string>().empty(),
                  "evicted old read outside context_window_retention_bytes auto-rehydrates full content");

            // Cross-agent batch_edit aliases (Claude old_string/new_string + Antigravity Target/Replacement) + atomic negative test
            const fs::path alias_file = temp_base / L"src" / L"alias_edit.cpp";
            write_text(alias_file, "int a = 1;\nint b = 2;\n");
            auto be_ok = tool_batch_edit(p, db, {
                {"edits", Json::array({
                    {{"file_path", "alias_edit.cpp"}, {"old_string", "int a = 1;"}, {"new_string", "int a = 10;"}},
                    {{"Path", math_uri.substr(0, math_uri.rfind('/')) + "/alias_edit.cpp"}, {"Target", "int b = 2;"}, {"Replacement", "int b = 20;"}}
                })}
            });
            check(be_ok.value("ok", false) && read_text(alias_file, 4096) == "int a = 10;\nint b = 20;\n",
                  "batch_edit accepts Claude and Antigravity parameter aliases + file:// URI");

            bool be_rolled_back = false;
            try {
                auto be_fail = tool_batch_edit(p, db, {
                    {"edits", Json::array({
                        {{"file_path", "alias_edit.cpp"}, {"old_string", "int a = 10;"}, {"new_string", "int a = 999;"}},
                        {{"Path", "alias_edit.cpp"}, {"Target", "NON_EXISTENT_NEEDLE_XYZ"}, {"Replacement", "noop"}}
                    })}
                });
                be_rolled_back = !be_fail.value("ok", true);
            } catch (...) {
                be_rolled_back = true;
            }
            check(be_rolled_back && read_text(alias_file, 4096) == "int a = 10;\nint b = 20;\n",
                  "batch_edit rolls back atomically when a subsequent edit needle is missing");

            // 12d. Causal Codex telemetry: delayed token_count, resets_at jitter vs +5h rollover, single-counted compaction, wait split & concurrency
            const fs::path cx_dir = temp_base / L"codex_concurrent";
            fs::create_directories(cx_dir, ec);
            const fs::path cx_a = cx_dir / L"rollout-a.jsonl";
            const fs::path cx_b = cx_dir / L"rollout-b.jsonl";
            const fs::path cx_isolated = temp_base / L"logs" / L"rollout-isolated.jsonl";

            write_text(cx_a,
                "{\"timestamp\":\"2026-11-30T10:00:00Z\",\"type\":\"session_meta\",\"payload\":{\"base_instructions\":\"ok\"}}\n"
                // Turn 1: exec -> zero-delta token_count -> delayed positive token_count (+2s resets_at jitter = NO reset!)
                "{\"timestamp\":\"2026-11-30T10:01:00Z\",\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call\",\"name\":\"exec\",\"input\":\"tools.exec_command({cmd:\\\"ninja\\\"})\\n\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:01:02Z\",\"type\":\"response_item\",\"payload\":{\"type\":\"custom_tool_call_output\",\"output\":\"Warning: truncated output\\nScript running with cell ID c1\\n\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:01:03Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"total_token_usage\":{\"input_tokens\":0,\"cached_input_tokens\":0,\"output_tokens\":0,\"reasoning_output_tokens\":0},\"last_token_usage\":{\"input_tokens\":0,\"output_tokens\":0}},\"rate_limits\":{\"primary\":{\"used_percent\":10.0,\"resets_at\":1800000000}}}}\n"
                "{\"timestamp\":\"2026-11-30T10:01:04Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"total_token_usage\":{\"input_tokens\":50000,\"cached_input_tokens\":40000,\"output_tokens\":500,\"reasoning_output_tokens\":100},\"last_token_usage\":{\"input_tokens\":50000,\"output_tokens\":500}},\"rate_limits\":{\"primary\":{\"used_percent\":14.0,\"resets_at\":1800000002}}}}\n"
                // Turn 2: wait after truncated output + explicit compaction + token drop (single compaction!) + real +18000s 5h reset!
                "{\"timestamp\":\"2026-11-30T10:02:00Z\",\"type\":\"response_item\",\"payload\":{\"type\":\"function_call\",\"name\":\"wait\",\"arguments\":\"{\\\"yield_time_ms\\\":5000}\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:02:05Z\",\"type\":\"response_item\",\"payload\":{\"type\":\"function_call_output\",\"output\":\"Script running with cell ID c1\\nOutput:\\n\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:02:06Z\",\"type\":\"compaction\",\"payload\":{}}\n"
                "{\"timestamp\":\"2026-11-30T10:02:07Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"total_token_usage\":{\"input_tokens\":65000,\"cached_input_tokens\":50000,\"output_tokens\":700,\"reasoning_output_tokens\":150},\"last_token_usage\":{\"input_tokens\":15000,\"output_tokens\":200}},\"rate_limits\":{\"primary\":{\"used_percent\":2.0,\"resets_at\":1800018002}}}}\n"
                // Turn 3: pure still-running wait
                "{\"timestamp\":\"2026-11-30T10:03:00Z\",\"type\":\"response_item\",\"payload\":{\"type\":\"function_call\",\"name\":\"wait\",\"arguments\":\"{\\\"yield_time_ms\\\":5000}\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:03:05Z\",\"type\":\"response_item\",\"payload\":{\"type\":\"function_call_output\",\"output\":\"Script completed\\n\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:03:06Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"total_token_usage\":{\"input_tokens\":80000,\"cached_input_tokens\":62000,\"output_tokens\":800,\"reasoning_output_tokens\":180},\"last_token_usage\":{\"input_tokens\":15000,\"output_tokens\":100}},\"rate_limits\":{\"primary\":{\"used_percent\":5.0,\"resets_at\":1800018002}}}}\n");

            write_text(cx_b,
                "{\"timestamp\":\"2026-11-30T10:01:30Z\",\"type\":\"session_meta\",\"payload\":{\"base_instructions\":\"concurrent\"}}\n"
                "{\"timestamp\":\"2026-11-30T10:02:30Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"total_token_usage\":{\"input_tokens\":10000,\"cached_input_tokens\":5000,\"output_tokens\":100,\"reasoning_output_tokens\":20},\"last_token_usage\":{\"input_tokens\":10000,\"output_tokens\":100}},\"rate_limits\":{\"primary\":{\"used_percent\":12.0,\"resets_at\":1800000002}}}}\n");

            write_text(cx_isolated,
                "{\"timestamp\":\"2026-11-30T14:00:00Z\",\"type\":\"session_meta\",\"payload\":{\"base_instructions\":\"isolated\"}}\n"
                "{\"timestamp\":\"2026-11-30T14:05:00Z\",\"type\":\"event_msg\",\"payload\":{\"type\":\"token_count\",\"info\":{\"total_token_usage\":{\"input_tokens\":8000,\"cached_input_tokens\":4000,\"output_tokens\":100,\"reasoning_output_tokens\":10},\"last_token_usage\":{\"input_tokens\":8000,\"output_tokens\":100}},\"rate_limits\":{\"primary\":{\"used_percent\":20.0,\"resets_at\":1800036000}}}}\n");

            auto cx_batch = tool_session_audit(std::optional<Project>(p), &db, {
                {"action", "analyze"},
                {"paths", Json::array({path_text(cx_a), path_text(cx_b), path_text(cx_isolated)})},
                {"force", true}
            });
            const auto& cxa_rep = cx_batch["sessions"][0];
            const auto& cxi_rep = cx_batch["sessions"][2];
            check(cxa_rep["turn_categories"].contains("exec_read_run_cmd") &&
                  cxa_rep["turn_categories"]["exec_read_run_cmd"]["input_tokens"].get<int64_t>() == 50000 &&
                  cxa_rep["turn_categories"]["exec_read_run_cmd"]["quota_pct_delta"].get<double>() == 4.0,
                  "Codex delayed token_count after delta=0 attributes tokens and +4.0% quota delta to exec_read_run_cmd");
            check(cxa_rep["quota_5h"]["resets_observed"].get<int>() == 1,
                  "Codex ignores +-2s resets_at jitter and detects exact +18000s 5h window reset");
            check(cxa_rep["compactions"].get<int>() == 1,
                  "Codex explicit compaction + immediate token drop counted once (no double counting)");
            check(cxa_rep["codex_execution"]["wait_after_large_output_turns"].get<int>() == 1 &&
                  cxa_rep["codex_execution"]["wait_pure_still_running_turns"].get<int>() == 1,
                  "Codex splits wait_after_large_output_turns vs wait_pure_still_running_turns");
            check(cxa_rep["quota_5h"]["concurrent_sessions_detected"].get<bool>() &&
                  cxa_rep["quota_5h"]["attribution_confidence"] == "CONFOUNDED_CONCURRENT_SESSIONS",
                  "Codex overlapping session timestamps flagged as CONFOUNDED_CONCURRENT_SESSIONS");
            check(cxi_rep["quota_5h"]["attribution_confidence"] == "ISOLATED_SESSION_OBSERVED",
                  "Non-overlapping Codex session verified as ISOLATED_SESSION_OBSERVED");

            auto list_tel = tool_session_audit(std::optional<Project>(p), &db, {{"action", "list"}, {"limit", 10}});
            check(!list_tel["items"].empty() && list_tel["items"][0].contains("quota_confidence"),
                  "session_audit(list) surfaces lightweight quota_confidence for GUI View 34");

            // 12e. Claude intra-file duplicate tool_use.id dedup + cross-fork deduplicated_totals
            const fs::path cl_dup1 = temp_base / L"logs" / L"claude_fork1.jsonl";
            const fs::path cl_dup2 = temp_base / L"logs" / L"claude_fork2.jsonl";
            write_text(cl_dup1,
                "{\"type\":\"assistant\",\"message\":{\"id\":\"msg_f_shared\",\"model\":\"claude-opus-4-6\",\"usage\":{\"input_tokens\":2000,\"cache_creation_input_tokens\":500,\"cache_read_input_tokens\":10000,\"output_tokens\":150},\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_same_1\",\"name\":\"Read\",\"input\":{\"file_path\":\"src/math.cpp\",\"offset\":1,\"limit\":20}}]}}\n"
                "{\"type\":\"assistant\",\"message\":{\"id\":\"msg_f_shared\",\"model\":\"claude-opus-4-6\",\"usage\":{\"input_tokens\":2000,\"cache_creation_input_tokens\":500,\"cache_read_input_tokens\":10000,\"output_tokens\":300},\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_same_1\",\"name\":\"Read\",\"input\":{\"file_path\":\"src/math.cpp\",\"offset\":1,\"limit\":20}}]}}\n"
                "{\"type\":\"system\",\"subtype\":\"compact_boundary\"}\n"
                "{\"type\":\"assistant\",\"message\":{\"id\":\"msg_f_b1\",\"model\":\"claude-opus-4-6\",\"usage\":{\"input_tokens\":1000,\"cache_creation_input_tokens\":100,\"cache_read_input_tokens\":4000,\"output_tokens\":100},\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_new_range\",\"name\":\"Read\",\"input\":{\"file_path\":\"src/math.cpp\",\"offset\":80,\"limit\":25}}]}}\n");
            write_text(cl_dup2,
                "{\"type\":\"assistant\",\"message\":{\"id\":\"msg_f_shared\",\"model\":\"claude-opus-4-6\",\"usage\":{\"input_tokens\":2000,\"cache_creation_input_tokens\":500,\"cache_read_input_tokens\":10000,\"output_tokens\":300},\"content\":[{\"type\":\"tool_use\",\"id\":\"toolu_same_1\",\"name\":\"Read\",\"input\":{\"file_path\":\"src/math.cpp\",\"offset\":1,\"limit\":20}}]}}\n");

            auto cl_v33 = tool_session_audit(std::nullopt, nullptr, {
                {"action", "analyze"},
                {"paths", Json::array({path_text(cl_dup1), path_text(cl_dup2)})}
            });
            check(cl_v33["sessions"][0]["duplicate_tool_use_blocks_skipped"].get<int>() == 1 &&
                  cl_v33["sessions"][0]["total_tool_calls"].get<int>() == 2,
                  "Claude deduplicates repeated streaming tool_use.id blocks within transcript");
            check(cl_v33["sessions"][0]["read_taxonomy"].value("post_compaction_new_range_read", 0) == 1 &&
                  cl_v33["sessions"][0]["read_taxonomy"].value("post_compaction_reread", 0) == 0,
                  "Claude distinguishes post_compaction_new_range_read from true same-range amnesia reread");
            check(cl_v33["fleet_summary"].contains("deduplicated_totals") &&
                  cl_v33["fleet_summary"]["deduplicated_totals"]["input_tokens"].get<int64_t>() == 3000 &&
                  cl_v33["fleet_summary"]["input_tokens"].get<int64_t>() == 5000,
                  "fleet_summary.deduplicated_totals eliminates 2000 fork-duplicated Claude input tokens");

            // 12f. Antigravity post-edit across CHECKPOINT + range-aware post-compaction taxonomy
            const fs::path ag_v33 = temp_base / L"logs" / L"agy_v33_transcript_full.jsonl";
            write_text(ag_v33,
                "{\"step_index\":1,\"type\":\"PLANNER_RESPONSE\",\"planner_response\":{\"tool_calls\":["
                "{\"name\":\"read_file\",\"arguments\":{\"Path\":\"src/edited.cpp\",\"StartLine\":1,\"EndLine\":40}},"
                "{\"name\":\"edit_file\",\"arguments\":{\"Path\":\"src/edited.cpp\",\"Target\":\"a\",\"Replacement\":\"b\"}},"
                "{\"name\":\"read_file\",\"arguments\":{\"Path\":\"src/ranged.cpp\",\"StartLine\":1,\"EndLine\":40}}"
                "]},\"metadata\":{\"model\":\"MODEL_PLACEHOLDER_M47\",\"token_usage\":{\"input_tokens\":60000,\"cache_read_tokens\":10000,\"output_tokens\":400}}}\n"
                "{\"step_index\":2,\"type\":\"CHECKPOINT\",\"metadata\":{\"token_usage\":{\"input_tokens\":60000,\"cache_read_tokens\":10000,\"output_tokens\":800}}}\n"
                "{\"step_index\":3,\"type\":\"PLANNER_RESPONSE\",\"planner_response\":{\"tool_calls\":["
                "{\"name\":\"read_file\",\"arguments\":{\"Path\":\"src/edited.cpp\",\"StartLine\":1,\"EndLine\":40}},"
                "{\"name\":\"read_file\",\"arguments\":{\"Path\":\"src/ranged.cpp\",\"StartLine\":120,\"EndLine\":160}},"
                "{\"name\":\"read_file\",\"arguments\":{\"Path\":\"src/ranged.cpp\",\"StartLine\":5,\"EndLine\":35}}"
                "]},\"metadata\":{\"model\":\"MODEL_PLACEHOLDER_M47\",\"token_usage\":{\"input_tokens\":15000,\"cache_read_tokens\":5000,\"output_tokens\":300}}}\n");

            auto ag_rep = tool_session_audit(std::nullopt, nullptr, {{"action", "analyze"}, {"path", path_text(ag_v33)}});
            check(ag_rep["verified_compactions"].get<int>() == 1, "Antigravity verifies >=30% context drop across CHECKPOINT");
            check(ag_rep["read_taxonomy"].value("post_edit_reread", 0) == 1,
                  "Antigravity preserves edited_since_read across CHECKPOINT (post_edit_reread == 1)");
            check(ag_rep["read_taxonomy"].value("post_compaction_new_range_read", 0) == 1,
                  "Antigravity classifies disjoint post-CHECKPOINT range [120..160] as post_compaction_new_range_read");
            check(ag_rep["read_taxonomy"].value("post_compaction_amnesia_reread", 0) == 1,
                  "Antigravity classifies >=50% overlapping post-CHECKPOINT range [5..35] as post_compaction_amnesia_reread");

            // 12g. Stratified discovery across small (<1MB), medium (1..15MB), and large (>=15MB) strata
            const fs::path strat_dir = temp_base / L"strat_corpus";
            fs::create_directories(strat_dir, ec);
            auto write_sized_codex = [&](const fs::path& fp, size_t target_bytes) {
                std::string hdr = "{\"type\":\"session_meta\",\"payload\":{\"base_instructions\":\"s\"}}\n";
                std::ofstream out(native_path(fp), std::ios::binary);
                out.write(hdr.data(), static_cast<std::streamsize>(hdr.size()));
                std::string pad_line = "{\"type\":\"note\",\"pad\":\"" + std::string(4000, 'x') + "\"}\n";
                size_t written = hdr.size();
                while (written < target_bytes) {
                    out.write(pad_line.data(), static_cast<std::streamsize>(pad_line.size()));
                    written += pad_line.size();
                }
            };
            write_sized_codex(strat_dir / L"lg1.jsonl", 15 * 1048576 + 65536);
            write_sized_codex(strat_dir / L"lg2.jsonl", 15 * 1048576 + 131072);
            write_sized_codex(strat_dir / L"md1.jsonl", 1048576 + 32768);
            write_sized_codex(strat_dir / L"sm1.jsonl", 16384);

            auto disc_strat = tool_session_audit(std::nullopt, nullptr, {
                {"action", "discover"},
                {"dir", path_text(strat_dir)},
                {"min_bytes", 1},
                {"sampling", "stratified"},
                {"limit", 3}
            });
            check(disc_strat["selected_count"].get<int>() == 3, "stratified discover selects 3 files");
            bool has_lg = false, has_md = false, has_sm = false;
            for (const auto& c : disc_strat["candidates"]) {
                const std::string st = c.value("stratum", "");
                if (st == "large_ge_15mb") has_lg = true;
                if (st == "medium_1_to_15mb") has_md = true;
                if (st == "small_lt_1mb") has_sm = true;
            }
            check(has_lg && has_md && has_sm, "stratified discover samples all 3 size strata without top-N heavy bias");

            // 12h. Deterministic multi-threaded search_pattern ordering + candidates_capped
            const fs::path det_dir = temp_base / L"src" / L"det_search";
            fs::create_directories(det_dir, ec);
            for (int i = 0; i < 24; ++i) {
                char fn[32];
                std::snprintf(fn, sizeof(fn), "det_%02d.txt", i);
                write_text(det_dir / wide(fn), "line 1\nDET_ORDER_NEEDLE_" + std::to_string(i) + " SHARED_DET_TOKEN\n");
            }
            Json first_items;
            for (int run = 0; run < 4; ++run) {
                auto sr = tool_search_pattern(p, db, {
                    {"pattern", "SHARED_DET_TOKEN"},
                    {"path_prefix", "det_search"},
                    {"limit", 10}
                });
                check(sr.contains("candidates_capped") && !sr["candidates_capped"].get<bool>(), "search_pattern reports candidates_capped=false");
                check(sr["items"].size() == 10, "search_pattern respects limit=10");
                if (run == 0) first_items = sr["items"];
                else check(sr["items"] == first_items, "multi-threaded search_pattern returns 100% deterministic item order across runs");
            }
            check(first_items[0]["path"] == "det_search/det_00.txt" && first_items[9]["path"] == "det_search/det_09.txt",
                  "search_pattern orders truncated hits deterministically by sorted candidate path");

            // 12i. Live Projectless MCP Subprocess with initialize.rootUri + string command in run_verified
            const fs::path cli = find_cli_exe(repo_root);
            if (fs::is_regular_file(cli, ec)) {
                SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
                HANDLE r_in = nullptr, w_in = nullptr, r_out = nullptr, w_out = nullptr;
                check(CreatePipe(&r_in, &w_in, &sa, 0) && CreatePipe(&r_out, &w_out, &sa, 0), "CreatePipe for rootUri MCP test");
                SetHandleInformation(w_in, HANDLE_FLAG_INHERIT, 0);
                SetHandleInformation(r_out, HANDLE_FLAG_INHERIT, 0);
                HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
                STARTUPINFOW si{sizeof(si)};
                si.dwFlags = STARTF_USESTDHANDLES;
                si.hStdInput = r_in; si.hStdOutput = w_out; si.hStdError = nul;
                PROCESS_INFORMATION pi{};
                std::wstring cmd = quote_arg(cli.wstring()) + L" mcp --profile core --compact-wire";
                const BOOL ok = CreateProcessW(cli.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, repo_root.c_str(), &si, &pi);
                CloseHandle(r_in); CloseHandle(w_out); CloseHandle(nul);
                check(ok != FALSE, "started projectless MCP for rootUri auto-binding test");
                CloseHandle(pi.hThread);

                std::string pending_buf;
                auto mcp_write = [&](const Json& msg) {
                    const std::string bytes = msg.dump() + "\n";
                    DWORD wr = 0;
                    check(WriteFile(w_in, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr) && wr == bytes.size(), "MCP rootUri write");
                };
                auto mcp_read = [&]() -> Json {
                    const auto start = GetTickCount64();
                    while (GetTickCount64() - start < 15000) {
                        const auto nl = pending_buf.find('\n');
                        if (nl != std::string::npos) {
                            auto ln = pending_buf.substr(0, nl);
                            pending_buf.erase(0, nl + 1);
                            return Json::parse(ln);
                        }
                        DWORD avail = 0;
                        if (!PeekNamedPipe(r_out, nullptr, 0, nullptr, &avail, nullptr)) break;
                        if (avail > 0) {
                            char buf[8192];
                            DWORD got = 0;
                            if (ReadFile(r_out, buf, std::min<DWORD>(avail, sizeof(buf)), &got, nullptr) && got > 0) {
                                pending_buf.append(buf, got);
                            }
                        } else {
                            Sleep(10);
                        }
                    }
                    throw std::runtime_error("MCP rootUri timeout");
                };

                mcp_write({
                    {"jsonrpc", "2.0"}, {"id", 1}, {"method", "initialize"},
                    {"params", {{"protocolVersion", "2025-11-25"}, {"rootUri", src_uri}, {"clientInfo", {{"name", "codex-test"}}}}}
                });
                auto ri = mcp_read();
                check(ri["result"]["serverInfo"]["version"] == "3.3.0", "MCP serverInfo reports dynamic build version 3.3.0");
                mcp_write({{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});

                mcp_write({
                    {"jsonrpc", "2.0"}, {"id", 2}, {"method", "tools/call"},
                    {"params", {{"name", "read_bundle"}, {"arguments", {{"file_path", "alias_edit.cpp"}}}}}
                });
                auto r_rb = mcp_read();
                check(!r_rb["result"].value("isError", true), "projectless MCP auto-bound via initialize.rootUri executes read_bundle");

                mcp_write({
                    {"jsonrpc", "2.0"}, {"id", 3}, {"method", "tools/call"},
                    {"params", {{"name", "run_verified"}, {"arguments", {{"command", "echo MCP_STR_CMD_OK"}, {"allow_no_tests", true}}}}}
                });
                auto r_rv = mcp_read();
                check(!r_rv["result"].value("isError", true), "MCP run_verified executes string command cleanly");
                auto rv_body = Json::parse(r_rv["result"]["content"][0]["text"].get<std::string>());
                check(rv_body.value("ok", false), "MCP run_verified string command returned ok=true");

                CloseHandle(w_in);
                if (WaitForSingleObject(pi.hProcess, 10000) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 99);
                CloseHandle(pi.hProcess);
                CloseHandle(r_out);

                // Verify CLI --version identity & identical canonical vs -0.3 compatibility aliases
                auto ver_proc = run_process({path_text(cli), "--version"}, temp_base, "", temp_base / L"logs" / L"cli_ver", 10000);
                check(ver_proc.value("exit_code", -1) == 0, "migratool-cli --version exits cleanly");
                const auto ver_json = Json::parse(read_text(temp_base / L"logs" / L"cli_ver" / L"stdout.bin", 65536), nullptr, false);
                check(ver_json.is_object() && ver_json.value("version", "") == "3.3.0" &&
                      ver_json.contains("build") && ver_json["build"].value("version", "") == "3.3.0",
                      "migratool-cli --version reports dynamic CMake version 3.3.0");
                const fs::path bin_dir = cli.parent_path();
                if (fs::is_regular_file(bin_dir / L"migratool-cli.exe", ec) &&
                    fs::is_regular_file(bin_dir / L"migratool-cli-0.3.exe", ec)) {
                    check(hash_file(bin_dir / L"migratool-cli.exe") == hash_file(bin_dir / L"migratool-cli-0.3.exe"),
                          "migratool-cli.exe and migratool-cli-0.3.exe are byte-identical copies");
                }
                if (fs::is_regular_file(bin_dir / L"Migratool.exe", ec) &&
                    fs::is_regular_file(bin_dir / L"Migratool-0.3.exe", ec)) {
                    check(hash_file(bin_dir / L"Migratool.exe") == hash_file(bin_dir / L"Migratool-0.3.exe"),
                          "Migratool.exe and Migratool-0.3.exe are byte-identical copies");
                }
            }
        }

        fs::remove_all(temp_base, ec);
        std::cout << "session_telemetry_tests PASSED (" << g_checks << " checks)\n";
        return 0;
    } catch (const std::exception& e) {
        fs::remove_all(temp_base, ec);
        std::cerr << "session_telemetry_tests FAILED: " << e.what() << "\n";
        return 1;
    }
}
