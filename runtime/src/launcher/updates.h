// The launcher's UPDATES page and the update check (launcher/updates.cpp; SuperWonders Update does the installing).
#pragma once
#include <string>

namespace nx::launcher {

void updates_init(bool config_mode);  // once, when the launcher shows: starts the background check if it's on
void page_updates(float k);           // the page, inside the launcher's page child
bool updates_busy();                  // checking, downloading or installing: the launcher doesn't quit now
std::string updates_available_version();  // non-empty (e.g. "0.2.4") when a newer GitHub release is available

}  // namespace nx::launcher
