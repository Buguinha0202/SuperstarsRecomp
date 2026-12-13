// The launcher's UPDATES page and the update check (launcher/updates.cpp; SuperWonders Update does the installing).
#pragma once
#include <cstdint>
#include <string>

namespace nx::launcher {

struct UpdateInfo {
    bool available = false;
    bool applying = false;
    bool restarting = false;
    bool failed = false;
    float progress = 0.0f;
    std::string current_ver;
    std::string new_ver;
    std::string title;
    std::string notes;  // formatted release notes ready for ImGui rendering
    std::string page_url;
    std::string step;
    std::string message;
    uint64_t zip_size = 0;
};

void updates_init(bool config_mode);  // once, when the launcher shows: starts the background check if it's on
void page_updates(float k);           // the page, inside the launcher's page child
bool updates_busy();                  // checking, downloading or installing: the launcher doesn't quit now
std::string updates_available_version();  // non-empty (e.g. "0.2.4") when a newer GitHub release is available
UpdateInfo updates_info();
void updates_start_apply();

}  // namespace nx::launcher
