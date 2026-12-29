#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace nx::profiles {
struct User {
    uint64_t lo = 1, hi = 0x4E58485553455231ull;
    std::string name = "Player";
    std::string icon;
};
struct Database {
    std::vector<User> users{User{}};
    size_t selected = 0;
    bool valid = true;
};
const User& current();
std::string sanitize_profile_name(std::string_view raw);
std::string effective_profile_name(std::string_view raw);
void write_profile_nickname(std::string_view raw, char* out, size_t out_size);
bool rename_current(const std::filesystem::path& root, const std::string& new_name);
Database load(const std::filesystem::path& root);
bool save(const std::filesystem::path& root, const Database& db);
bool valid_icon(const std::vector<uint8_t>& image);
User make_user(const Database& db, const std::string& name);
std::filesystem::path save_path(const std::filesystem::path& root, const User& user);
// Copies through a staging directory and preserves any old destination as a sibling backup.
bool copy_save(const std::filesystem::path& root, const User& source, const User& destination,
               std::filesystem::path& backup, std::string& error);
struct EmulatorSave {
    std::string label;
    std::filesystem::path path;
};
std::vector<EmulatorSave> detect_emulator_saves();
bool import_save(const std::filesystem::path& root, const std::filesystem::path& source_dir,
                 const User& destination, std::filesystem::path& backup, std::string& error);
std::string suggested_save_zip_name(const User& user);
bool export_save_zip(const std::filesystem::path& root, const User& source,
                     const std::filesystem::path& zip_path, std::string& error);
bool import_save_zip(const std::filesystem::path& root, const std::filesystem::path& zip_path,
                     const User& destination, std::filesystem::path& backup, std::string& error);
}
