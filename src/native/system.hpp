#pragma once

#include "operation.hpp"
#include <expected>

namespace hyprworks::system {

void sample(Operation&);
void processes(Operation&);
void printers(Operation&);
void jobs(Operation&);
void print(Operation&, const std::string& printer, const std::string& path);
void cancel_print(Operation&, const std::string& printer, int id);
void set_printer(Operation&, const std::string& printer);
void pause_printer(Operation&, const std::string& printer);
void resume_printer(Operation&, const std::string& printer);
void accounts(Operation&);
void create_user(Operation&, const std::string& user, const std::string& name);
void lock_user(Operation&, const std::string& user);
void unlock_user(Operation&, const std::string& user);
void set_real_name(Operation&, const std::string& user, const std::string& name);
void set_icon(Operation&, const std::string& user, const std::string& path);
void locale(Operation&);
void set_language(Operation&, const std::string& language);
void set_timezone(Operation&, const std::string& timezone);
void scopes(Operation&);
std::expected<void, std::string> launch_scope(const std::string& name, std::vector<std::string> arguments, const std::string& directory);
void limit(Operation&, const std::string& name, const std::string& property, std::uint64_t value);
void stop(Operation&, const std::string& name);

}
