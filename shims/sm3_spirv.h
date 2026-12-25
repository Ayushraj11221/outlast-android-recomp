// SM2/SM3 (D3D9 vs_3_0 / ps_3_0) bytecode -> SPIR-V translator.
//
// Pure C++20, no dependencies, so it can be unit-tested on the host.
//
// Interface contract with the Vulkan backend (keep in sync with graphics code):
//   descriptor set 0
//     binding 0           : VS constants   (UBO, see ConstBlock below)
//     binding 1           : PS constants   (UBO, same layout)
//     binding 2  + s      : PS sampler s0..s15   (combined image sampler)
//     binding 18 + s      : VS sampler s0..s3    (combined image sampler)
//   ConstBlock (std140): vec4 f[256]; uvec4 b[16] (use .x != 0); ivec4 i[16];
//   VS inputs : location = v# register number (backend maps decl usage -> register
//               using Result::inputs).
//   VS outputs / PS inputs : location = io_location(usage, usageIndex), identical in
//               both stages so linking works without register matching.
//   PS outputs: location = oC# index.  oDepth -> FragDepth.
//   Clip space is left as written by the game (D3D z in [0,1]); the backend must use
//   a negative-height viewport (VK_KHR_maintenance1) for the Y flip and handle the
//   D3D9 half-pixel offset.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sm3 {

enum Usage : uint32_t {
    kPosition = 0, kBlendWeight = 1, kBlendIndices = 2, kNormal = 3, kPSize = 4,
    kTexCoord = 5, kTangent = 6, kBinormal = 7, kTessFactor = 8, kPositionT = 9,
    kColor = 10, kFog = 11, kDepth = 12, kSample = 13
};

struct IoDecl {
    uint32_t reg = 0;    // register number in the shader
    uint32_t usage = 0;  // Usage
    uint32_t index = 0;  // usage index
};

struct SamplerDecl {
    uint32_t reg = 0;
    uint32_t dim = 0;  // 2 = 2D, 3 = cube, 4 = volume
};

struct Result {
    bool ok = false;
    std::string error;
    bool is_vs = false;
    std::vector<uint32_t> spirv;
    std::vector<IoDecl> inputs;    // VS vertex attributes (location = reg)
    std::vector<IoDecl> outputs;   // VS outputs / PS inputs (location = io_location)
    std::vector<SamplerDecl> samplers;
    uint32_t color_outputs = 0;    // PS: bit n set when oC<n> is written
    bool writes_depth = false;
    bool packed_inputs = false;  // several semantics share one ps input register
    bool uses_vpos = false;
    bool uses_vface = false;
    uint32_t instruction_count = 0;
    uint32_t max_f_const = 0;     // highest float constant index read + 1 (256 when relative)
    bool uses_bool_int = false;   // reads b# or i# constants (needs the full block)
};

// Push constants (all stages, 16 bytes): float half_pixel_x, half_pixel_y, alpha_ref, pad.
//   half_pixel_x = 1 / viewport width, half_pixel_y = 1 / viewport height  (VS: D3D9 half-pixel offset)
//   alpha_ref    = D3DRS_ALPHAREF / 255                                    (PS: alpha test)
struct Options {
    uint32_t alpha_func = 0;  // PS only: D3DCMP_* (1 NEVER .. 8 ALWAYS); 0 or 8 = no test
};

// Location shared by VS output and PS input for a (usage, index) pair. Always < 16.
uint32_t io_location(uint32_t usage, uint32_t index) noexcept;

// Translate one shader. `tokens` points at the version token.
bool translate(const uint32_t* tokens, size_t token_count, Result& out, const Options& opt = Options{});

}  // namespace sm3
