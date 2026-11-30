#pragma once
#include "migratool/gateway.hpp"
#include <optional>

namespace mt {

// Zero-dependency native Windows WIC visual inspection, pixel-accurate baseline diff,
// blank-frame detection, and lossless N-up contact sheet PNG composer.
// Preserves 100% full-resolution original images untouched.
Json tool_visual_audit(const std::optional<Project>& p, Database* db, const Json& args, Cancel* cancel = nullptr);

} // namespace mt
