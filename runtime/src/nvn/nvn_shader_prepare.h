#pragma once

#include <cstdint>

namespace nx::nvn {

struct ShaderCatalogStatus {
    bool has_catalog = false;
    bool prepared = false;
    uint64_t programs = 0;
};

void set_shader_precompile_enabled(bool on);
bool shader_precompile_enabled();
ShaderCatalogStatus shader_catalog_status();

// Reads the local game-derived shader program catalog and creates native Vulkan pipelines once.
bool prepare_shader_catalog(bool force = false);

}  // namespace nx::nvn
