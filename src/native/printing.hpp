#pragma once

#include "printing_protocol.hpp"
#include <gio/gio.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace hyprworks::printing {

void enumerate(GCancellable* cancel, const std::function<void(const Printer&)>& receive);
void print_document(GCancellable* cancel, int fd, const std::string& printer, const std::string& title,
    const std::vector<std::pair<std::string, std::string>>& options);

}
