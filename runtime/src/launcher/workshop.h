// Mods Workshop (launcher/workshop.h): curated GitHub JSON catalog + local .zip mod installer.
// Installs validated romfs-overlay mods into <data root>/mods/<id>/ (compatible with hle_fs.cpp mod_roots()).
#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace nx::launcher::workshop {

struct CatalogMod {
    std::string id;
    std::string name;
    std::string author;
    std::string version;
    std::string category;
    std::string description;
    std::string download_url;
    std::string image_url;
    std::string homepage;
    std::string sha256;
    uint64_t size_bytes = 0;
};

struct InstalledMeta {
    std::string id;
    std::string name;
    std::string author;
    std::string version;
    bool valid = false;
};

// ---- Pure / testable core helpers ----
std::string sanitize_mod_id(const std::string& raw);
bool parse_catalog_json(const std::string& json, std::vector<CatalogMod>& out, std::string& err);
bool install_zip_to_mods_dir(const std::filesystem::path& zip_path, const std::filesystem::path& mods_dir,
                             const std::string& mod_id, const InstalledMeta* meta, std::string& installed_id,
                             std::string& err);
InstalledMeta read_installed_meta(const std::filesystem::path& mods_dir, const std::string& id);
bool is_mod_installed(const std::filesystem::path& mods_dir, const std::string& id);
bool remove_mod_from_dir(const std::filesystem::path& mods_dir, const std::string& id, std::string& err);

#if !defined(NX_WORKSHOP_CORE_ONLY)
// ---- Launcher UI & async worker API ----
void refresh_catalog();
void trigger_local_zip_install(const std::string& zip_path);
bool consume_mods_dirty();
bool remove_installed_mod(const std::string& name);
std::string status_banner();
void release_textures();
void draw_workshop_tab(bool& mods_dirty);
#endif

}  // namespace nx::launcher::workshop
