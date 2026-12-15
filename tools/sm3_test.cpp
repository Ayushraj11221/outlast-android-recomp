// Host test: translate every .bin in a directory, write .spv next to out dir, report stats.
// build: clang++ -std=c++20 -O1 -Ishims tools/sm3_test.cpp shims/sm3_spirv.cpp -o /tmp/sm3_test
// usage: sm3_test <dir with .bin> [out dir]
#include "sm3_spirv.h"

#include <dirent.h>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

static bool check_structure(const std::vector<uint32_t>& m, std::string& why) {
    if (m.size() < 6 || m[0] != 0x07230203u) { why = "bad header"; return false; }
    const uint32_t bound = m[3];
    size_t i = 5;
    bool in_fn = false, block_open = false;
    uint32_t last_op = 0;
    while (i < m.size()) {
        const uint32_t op = m[i] & 0xFFFF, wc = m[i] >> 16;
        if (wc == 0 || i + wc > m.size()) { why = "bad word count"; return false; }
        for (size_t k = 1; k < wc; ++k) (void)k;
        if (op == 54) in_fn = true;
        else if (op == 56) { if (block_open) { why = "unterminated block at fn end"; return false; } in_fn = false; }
        else if (in_fn) {
            if (op == 248) { if (block_open) { why = "label inside open block"; return false; } block_open = true; }
            else if (op == 249 || op == 250 || op == 252 || op == 253) { if (!block_open) { why = "terminator w/o block"; return false; } block_open = false; }
            else if (!block_open) { why = "instruction outside block op=" + std::to_string(op); return false; }
        }
        last_op = op;
        i += wc;
    }
    (void)last_op; (void)bound;
    return true;
}

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: %s dir [outdir]\n", argv[0]); return 2; }
    const std::string dir = argv[1];
    const std::string outdir = argc > 2 ? argv[2] : "";
    DIR* d = opendir(dir.c_str());
    if (!d) { std::perror("opendir"); return 2; }
    int ok = 0, bad = 0;
    std::map<std::string, int> errs;
    while (dirent* e = readdir(d)) {
        std::string n = e->d_name;
        if (n.size() < 4 || n.substr(n.size() - 4) != ".bin") continue;
        FILE* f = std::fopen((dir + "/" + n).c_str(), "rb");
        if (!f) continue;
        std::vector<uint32_t> w;
        uint32_t x;
        while (std::fread(&x, 4, 1, f) == 1) w.push_back(x);
        std::fclose(f);
        sm3::Result r;
        sm3::translate(w.data(), w.size(), r);
        std::string why;
        if (r.ok && !check_structure(r.spirv, why)) { r.ok = false; r.error = "structure: " + why; }
        if (r.ok) {
            ++ok;
            if (!outdir.empty()) {
                FILE* o = std::fopen((outdir + "/" + n.substr(0, n.size() - 4) + ".spv").c_str(), "wb");
                if (o) { std::fwrite(r.spirv.data(), 4, r.spirv.size(), o); std::fclose(o); }
            }
        } else {
            ++bad;
            ++errs[r.error];
            std::printf("FAIL %s: %s\n", n.c_str(), r.error.c_str());
        }
    }
    closedir(d);
    std::printf("ok=%d fail=%d\n", ok, bad);
    for (auto& kv : errs) std::printf("  %4d x %s\n", kv.second, kv.first.c_str());
    return bad ? 1 : 0;
}
