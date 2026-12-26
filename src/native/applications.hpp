#pragma once

#include "operation.hpp"

namespace hyprworks::desktop {

void handlers(Operation&, const std::string& type);
void set_default(Operation&, const std::string& type, const std::string& id);
void associate(Operation&, const std::string& type, const std::string& id);
void dissociate(Operation&, const std::string& type, const std::string& id);
void open_uri(Operation&, const std::string& uri, const std::string& scope);
void startup(Operation&);
void enable_startup(Operation&, const std::string& id);
void disable_startup(Operation&, const std::string& id);

}
