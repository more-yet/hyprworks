#pragma once

#include "operation.hpp"

namespace hyprworks::fs {

void enumerate(Operation&, const std::string& path);
void metadata(Operation&, const std::string& path);
void usage(Operation&, const std::string& path);
void copy(Operation&, const std::string& from, const std::string& to);
void move(Operation&, const std::string& from, const std::string& to);
void remove(Operation&, const std::string& path);
void permissions(Operation&, const std::string& path, unsigned mode);
void trash(Operation&, const std::string& path);
void list_trash(Operation&);
void restore(Operation&, const std::string& name);
void remove_trash(Operation&, const std::string& name);
void empty_trash(Operation&);
void list_archive(Operation&, const std::string& path);
void archive_directory(Operation&, const std::string& directory, const std::string& destination);
void extract(Operation&, const std::string& path, const std::string& directory);
void thumbnail(Operation&, const std::string& path);

}
