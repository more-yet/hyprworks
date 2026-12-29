#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace hyprworks::lua {

struct IconTheme {
    struct Directory {
        std::string path;
        double minimum, maximum;
    };
    struct Layer {
        std::vector<std::string> roots;
        std::vector<Directory> directories;
        std::vector<std::size_t> order;
        int pixels = 0;
    };
    std::string name;
    std::vector<Layer> layers;
    std::vector<std::string> fallback_paths;
    std::map<std::pair<std::string, int>, std::string> paths;
};

std::string icon_path(std::optional<IconTheme>& cache, const std::string& theme, const std::string& name, int pixels);

}
