#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <vector>

#include "nvn_pipeline.h"

namespace nx {
void log(const char*, ...) {}
}  // namespace nx

namespace nx::nvn {
uint32_t int_storage_image_format(uint32_t fmt, uint32_t kind);
}  // namespace nx::nvn

namespace {

constexpr uint32_t op(uint16_t code, uint16_t words) { return (uint32_t(words) << 16) | code; }

std::vector<uint32_t> make_storage_img_spirv(uint32_t img_format) {
    // Minimal valid SPIR-V 1.3 shader with a single 2D storage image at set 3, binding 33.
    return {
        0x07230203u, 0x00010300u, 0u, 11u, 0u,
        op(17, 2), 1u,                                // OpCapability Shader
        op(17, 2), 49u,                               // OpCapability StorageImageExtendedFormats (Rg32f / Rg32ui)
        op(14, 3), 0u, 1u,                            // OpMemoryModel Logical GLSL450
        op(15, 5), 5u, 1u, 0x6E69616Du, 0u,           // OpEntryPoint GLCompute %1 "main"
        op(16, 6), 1u, 17u, 1u, 1u, 1u,               // OpExecutionMode %1 LocalSize 1 1 1
        op(71, 4), 6u, 34u, 3u,                       // OpDecorate %6 DescriptorSet 3
        op(71, 4), 6u, 33u, 33u,                      // OpDecorate %6 Binding 33
        op(19, 2), 2u,                                // OpTypeVoid %2
        op(33, 3), 3u, 2u,                            // OpTypeFunction %3 %2
        op(22, 3), 4u, 32u,                           // OpTypeFloat %4 32
        op(25, 9), 5u, 4u, 1u, 0u, 0u, 0u, 2u, img_format,  // OpTypeImage %5 %f32 2D 0 0 0 2 <img_format>
        op(32, 4), 7u, 0u, 5u,                        // OpTypePointer %7 UniformConstant %5
        op(59, 4), 7u, 6u, 0u,                        // OpVariable %7 %6 UniformConstant
        op(54, 5), 2u, 1u, 0u, 3u,                    // OpFunction %2 %1 None %3
        op(248, 2), 8u,                               // OpLabel %8
        op(253, 1),                                   // OpReturn
        op(56, 1),                                    // OpFunctionEnd
    };
}

uint32_t find_patched_storage_format(const std::vector<uint32_t>& words, uint32_t expected_int_type_sign) {
    uint32_t int_id = 0;
    for (size_t i = 5; i < words.size();) {
        const uint32_t len = words[i] >> 16;
        const uint32_t code = words[i] & 0xFFFFu;
        if (code == 21 && len == 4 && words[i + 2] == 32 && words[i + 3] == expected_int_type_sign) {
            int_id = words[i + 1];
        } else if (code == 25 && len == 9 && words[i + 2] == int_id && words[i + 7] == 2) {
            return words[i + 8];
        }
        i += len;
    }
    return 0xFFFFFFFFu;
}

}  // namespace

int main() {
    using nx::nvn::int_storage_image_format;
    using nx::nvn::patch_int_textures;

    // Direct format mapping checks (exact SpvImageFormat values from spirv.h).
    assert(int_storage_image_format(6, 1) == 35);   // Rg32f -> Rg32ui
    assert(int_storage_image_format(6, 2) == 25);   // Rg32f -> Rg32i
    assert(int_storage_image_format(1, 1) == 30);   // Rgba32f -> Rgba32ui
    assert(int_storage_image_format(1, 2) == 21);   // Rgba32f -> Rgba32i
    assert(int_storage_image_format(3, 1) == 33);   // R32f -> R32ui
    assert(int_storage_image_format(3, 2) == 24);   // R32f -> R32i
    assert(int_storage_image_format(2, 1) == 31);   // Rgba16f -> Rgba16ui
    assert(int_storage_image_format(7, 2) == 26);   // Rg16f -> Rg16i
    assert(int_storage_image_format(8, 1) == 0);    // R11fG11fB10f -> Unknown
    assert(int_storage_image_format(11, 1) == 34);  // Rgb10A2 -> Rgb10a2ui
    assert(int_storage_image_format(11, 2) == 0);   // Rgb10A2 -> Unknown (sint)
    assert(int_storage_image_format(0, 1) == 0);    // Unknown -> Unknown
    assert(int_storage_image_format(35, 1) == 35);  // Already Rg32ui -> unchanged
    std::puts("[PASS] int_storage_image_format mappings");

    // End-to-end SPIR-V patch check for set 3 binding 33 (matches shader d7867fac334c3bba).
    const std::vector<uint32_t> in_rg32f = make_storage_img_spirv(6);
    std::vector<uint32_t> out_ui, out_si;
    const std::map<uint32_t, uint32_t> kinds_ui = {{(3u << 16) | 33u, 1u}};
    const std::map<uint32_t, uint32_t> kinds_si = {{(3u << 16) | 33u, 2u}};

    assert(patch_int_textures(in_rg32f, kinds_ui, out_ui));
    assert(find_patched_storage_format(out_ui, 0) == 35u);  // Rg32ui
    std::puts("[PASS] patch_int_textures rewrites Rg32f storage image to Rg32ui");

    assert(patch_int_textures(in_rg32f, kinds_si, out_si));
    assert(find_patched_storage_format(out_si, 1) == 25u);  // Rg32i
    std::puts("[PASS] patch_int_textures rewrites Rg32f storage image to Rg32i");

#if defined(_WIN32)
    // Optional validation via Vulkan SDK spirv-val if present.
    const char* spirv_val = "C:\\VulkanSDK\\1.4.363.0\\Bin\\spirv-val.exe";
    if (std::ifstream(spirv_val).good()) {
        const char* tmp_spv = "spirv_int_tex_test_tmp.spv";
        {
            std::ofstream f(tmp_spv, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(out_ui.data()), std::streamsize(out_ui.size() * 4));
        }
        const std::string cmd = std::string("\"") + spirv_val + "\" --target-env vulkan1.3 " + tmp_spv;
        const int rc = std::system(cmd.c_str());
        std::remove(tmp_spv);
        assert(rc == 0);
        std::puts("[PASS] spirv-val validated patched Rg32ui SPIR-V module");
    }
#endif

    std::puts("ALL SPIR-V INT TEXTURE FORMAT TESTS PASSED");
    return 0;
}
