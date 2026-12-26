#pragma once

#include <hyprworks/hyprland/workspaces.hpp>

namespace hyprworks { class Operation; }

namespace hyprworks::hyprland {

struct WindowRecord {
    std::string id, address, capture_id, app_class, title;
    std::optional<hyprworks::hyprland::Workspace> workspace;
    std::int64_t output = -1;
    int width = 0, height = 0;
    bool mapped = false, focused = false;
    bool operator==(const WindowRecord&) const = default;
};

inline constexpr std::string_view window_query = "[[BATCH]]j/clients;j/activewindow";
std::vector<WindowRecord> parse_windows(std::string_view reply, const std::string& prefix);
void list_windows(Operation& job);
void inspect(Operation& job, const std::string& query);
void command(Operation& job, const std::string& request);

}
