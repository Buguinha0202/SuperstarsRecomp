#pragma once
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <vector>
namespace nx::profiles {
std::vector<uint8_t> builtin_icon(int index);
std::vector<uint8_t> import_icon(const std::filesystem::path& path);
std::vector<uint8_t> decode_icon_rgba(const std::filesystem::path& path, int out_size = 128);
std::vector<uint8_t> decode_image_rgba(const std::filesystem::path& path, int& out_w, int& out_h);
bool deflate_raw(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out);
bool inflate_raw(const uint8_t* src, size_t src_len, size_t expected_len, std::vector<uint8_t>& out);
}
