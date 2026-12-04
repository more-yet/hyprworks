#pragma once

namespace hyprworks::host::detail {

int reserve_child();
void release_child(int& slot) noexcept;
void adopt_child(int slot, int pidfd) noexcept;

}
