// Print the DXIL-text IR that the direct C++ frontend builds for a pixel container.
// Used by native_pack_b32_f16_check.py to evaluate the emitted operations without a GPU.
// usage: native_pixel_ir_dump CONTAINER [--mesh86 | --mesh86-quad]
#include "gfx1013_compute_native.h"
#include <d3d12.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>

int main(int argc, char **argv) {
    const std::string profile = argc == 3 ? argv[2] : "";
    if (argc < 2 || argc > 3 || (argc == 3 && profile != "--mesh86" && profile != "--mesh86-quad"))
        return 2;
    std::ifstream file(argv[1], std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    try {
        const D3D12_ROOT_SIGNATURE_DESC1 root{};
        std::cout << x2w::translate_graphics_container(bytes, true, profile.empty() ? nullptr : &root,
                                                        profile == "--mesh86-quad").dxil_ir;
    } catch (const std::exception &error) {
        std::cerr << error.what() << "\n";
        return 1;
    }
    return 0;
}
