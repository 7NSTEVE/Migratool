#pragma once
#include "migratool/gateway.hpp"

namespace mt {

// Default root directory for external workspace metadata/catalogs (%LOCALAPPDATA%\Migratool\workspaces)
fs::path default_workspaces_root();

// Resolve a project selector (.json file, directory path, or registered workspace name/slug).
// When auto_register_dir is true and selector is an existing non-system directory, auto-creates
// an external workspace.json under default_workspaces_root() without polluting the target folder.
fs::path resolve_project_selector_or_dir(const std::string& selector, bool auto_register_dir = true, bool sync_on_create = false);

// Infer enclosing workspace/Git root from an absolute file or directory path and resolve/register its project file.
fs::path infer_project_from_target_path(const std::string& raw_target_path, bool sync_on_create = false);

// Activate or auto-create a workspace/archive/migration project from ANY folder or JSON path (zero root pollution!)
Json tool_activate_workspace(const Json& args, fs::path* out_project_file = nullptr, Log log = {}, Cancel* cancel = nullptr);

// List all registered projects/workspaces with live mode, entry count, catalog size, and session status
Json tool_list_workspaces(const Json& args = Json::object());

// Execute a read-only tool against another registered workspace (cross-project federated query)
Json tool_query_workspace(const Json& args, Log log = {}, Cancel* cancel = nullptr);

// Automatic workspace orientation (architecture, languages, build/test markers, top dirs -> persists _onboarding memory)
Json tool_onboard_workspace(const Project& p, Database& db, const Json& args = Json::object());

} // namespace mt
