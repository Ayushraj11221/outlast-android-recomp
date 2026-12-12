// Host test for shims/eh_unwind.cpp.
// Build: clang++ -std=c++17 tools/eh_test/eh_test.cpp shims/eh_unwind.cpp -o /tmp/eh_test
// Run:   /tmp/eh_test /path/to/OLGame.exe

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../shims/eh_unwind.h"
#include "../../runtime/cpu_context.h"

namespace {

using outlast::eh::CatchResult;
using outlast::eh::Memory;
using outlast::eh::Regs;

constexpr uint64_t kImageBase = 0x140000000ull;
// Fake guest stack so Memory::read can serve the synthetic stack frames.
constexpr uint64_t kStackVa = 0x7ff000000000ull;
constexpr size_t kStackSize = 16u << 20;

struct Section {
  uint32_t va = 0;
  uint32_t vsize = 0;
  uint32_t raw_ptr = 0;
  uint32_t raw_size = 0;
};

struct Image {
  std::vector<uint8_t> data;
  std::vector<Section> secs;
  uint32_t size_of_headers = 0;
  uint32_t pdata_rva = 0;
  uint32_t pdata_size = 0;
  std::vector<uint8_t> stack;

  bool byte_at(uint64_t va, uint8_t& out) const {
    if (va >= kStackVa && va < kStackVa + stack.size()) {
      out = stack[(size_t)(va - kStackVa)];
      return true;
    }
    if (va < kImageBase) return false;
    const uint64_t rva = va - kImageBase;
    if (rva < size_of_headers) {
      if (rva >= data.size()) return false;
      out = data[(size_t)rva];
      return true;
    }
    for (size_t i = 0; i < secs.size(); ++i) {
      const Section& s = secs[i];
      const uint64_t vs = s.vsize ? s.vsize : s.raw_size;
      if (rva < s.va || rva >= (uint64_t)s.va + vs) continue;
      const uint64_t off = rva - s.va;
      if (off < s.raw_size) {
        const uint64_t f = (uint64_t)s.raw_ptr + off;
        if (f >= data.size()) return false;
        out = data[(size_t)f];
      } else {
        out = 0;  // zero fill past the raw data
      }
      return true;
    }
    return false;
  }

  bool read(uint64_t va, void* dst, size_t n) const {
    uint8_t* o = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) {
      if (!byte_at(va + i, o[i])) return false;
    }
    return true;
  }
};

uint32_t u32(const uint8_t* p) { return *(const uint32_t*)(const void*)p; }
uint16_t u16(const uint8_t* p) { return *(const uint16_t*)(const void*)p; }

bool load_image(const char* path, Image& img) {
  FILE* f = fopen(path, "rb");
  if (!f) {
    printf("  cannot open %s\n", path);
    return false;
  }
  fseek(f, 0, SEEK_END);
  const long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0) {
    fclose(f);
    return false;
  }
  img.data.resize((size_t)size);
  const size_t got = fread(img.data.data(), 1, (size_t)size, f);
  fclose(f);
  if (got != (size_t)size) return false;
  if (img.data.size() < 0x200 || img.data[0] != 'M' || img.data[1] != 'Z')
    return false;

  const uint32_t pe = u32(&img.data[0x3C]);
  if (pe + 24 > img.data.size()) return false;
  if (memcmp(&img.data[pe], "PE\0\0", 4) != 0) return false;
  const uint8_t* coff = &img.data[pe + 4];
  const uint16_t nsec = u16(coff + 2);
  const uint16_t opt_size = u16(coff + 16);
  const uint8_t* opt = &img.data[pe + 24];
  if (u16(opt) != 0x20b) return false;  // PE32+
  img.size_of_headers = u32(opt + 60);
  const uint8_t* dir = opt + 112;
  img.pdata_rva = u32(dir + 3 * 8);
  img.pdata_size = u32(dir + 3 * 8 + 4);

  const uint8_t* sh = opt + opt_size;
  for (uint16_t i = 0; i < nsec; ++i) {
    const uint8_t* s = sh + (size_t)i * 40;
    Section sec;
    sec.vsize = u32(s + 8);
    sec.va = u32(s + 12);
    sec.raw_size = u32(s + 16);
    sec.raw_ptr = u32(s + 20);
    img.secs.push_back(sec);
  }
  img.stack.assign(kStackSize, 0);
  return true;
}

// Read a FuncInfo straight from the image for the printout in test 2.
struct Fi {
  bool ok = false;
  int32_t magic = 0;
  int32_t max_state = 0;
  int32_t disp_unwind_map = 0;
  uint32_t n_try = 0;
  int32_t disp_try_map = 0;
  uint32_t n_ip = 0;
  int32_t disp_ip_map = 0;
};

bool get32(const Image& img, uint64_t va, int32_t& out) {
  uint8_t b[4];
  for (int i = 0; i < 4; ++i) {
    if (!img.byte_at(va + i, b[i])) return false;
  }
  out = (int32_t)u32(b);
  return true;
}

bool load_fi(const Image& img, uint64_t va, Fi& f) {
  if (!get32(img, va + 0, f.magic)) return false;
  if (f.magic != 0x19930520 && f.magic != 0x19930521 &&
      f.magic != 0x19930522)
    return false;
  int32_t ntry = 0;
  int32_t nip = 0;
  if (!get32(img, va + 4, f.max_state)) return false;
  if (!get32(img, va + 8, f.disp_unwind_map)) return false;
  if (!get32(img, va + 12, ntry)) return false;
  if (!get32(img, va + 16, f.disp_try_map)) return false;
  if (!get32(img, va + 20, nip)) return false;
  if (!get32(img, va + 24, f.disp_ip_map)) return false;
  f.n_try = (uint32_t)ntry;
  f.n_ip = (uint32_t)nip;
  f.ok = true;
  return true;
}

int g_pass = 0;
int g_fail = 0;

void report(const char* name, bool ok) {
  printf("%s: %s\n", name, ok ? "PASS" : "FAIL");
  if (ok) {
    ++g_pass;
  } else {
    ++g_fail;
  }
}

// ---- fake funclets for the run_unwind_actions test
struct FuncletLog {
  int count = 0;
  int order[8] = {};
  uint64_t rdx[8] = {};
};

FuncletLog g_log;

void fake_funclet(int id, outlast::CPUContext* ctx) {
  if (g_log.count < 8) {
    g_log.order[g_log.count] = id;
    g_log.rdx[g_log.count] = ctx->rdx;
  }
  ++g_log.count;
  // Clobber state that run_unwind_actions must undo.
  ctx->rax = 0xDEAD0000ull + (uint64_t)id;
  ctx->rsp -= 0x40;
  ctx->rip = 0;
  ctx->xmm[3].u64[0] = 0xBADC0FFEEull;
}

void fake_funclet_0(outlast::CPUContext* c) { fake_funclet(0, c); }
void fake_funclet_1(outlast::CPUContext* c) { fake_funclet(1, c); }
void fake_funclet_2(outlast::CPUContext* c) { fake_funclet(2, c); }

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    printf("usage: %s <path to OLGame.exe>\n", argv[0]);
    return 2;
  }

  Image img;
  if (!load_image(argv[1], img)) {
    printf("cannot load %s\n", argv[1]);
    return 2;
  }
  printf("image base 0x%llx, .pdata rva 0x%x size 0x%x (%u entries)\n",
         (unsigned long long)kImageBase, img.pdata_rva, img.pdata_size,
         img.pdata_size / 12);

  Memory mem;
  mem.image_base = kImageBase;
  mem.pdata_rva = img.pdata_rva;
  mem.pdata_size = img.pdata_size;
  mem.read = [&img](uint64_t va, void* dst, size_t n) {
    return img.read(va, dst, n);
  };

  const uint64_t probe = 0x140b8b5cbull;

  // ---- test 1: .pdata lookup
  printf("\nTest 1: find_runtime_function(0x%llx)\n", (unsigned long long)probe);
  uint32_t begin = 0;
  uint32_t end = 0;
  uint32_t unw = 0;
  bool t1 = false;
  if (outlast::eh::find_runtime_function(mem, probe, begin, end, unw)) {
    printf("  begin=0x%llx end=0x%llx unwind=0x%x\n",
           (unsigned long long)(kImageBase + begin),
           (unsigned long long)(kImageBase + end), unw);
    t1 = (kImageBase + begin == 0x140b8b4e0ull) &&
         (kImageBase + end == 0x140b8bf84ull);
    if (!t1) printf("  expected begin=0x140b8b4e0 end=0x140b8bf84\n");
  } else {
    printf("  no runtime function found\n");
  }
  report("Test 1", t1);

  // ---- test 2: FuncInfo of the function
  printf("\nTest 2: FuncInfo of 0x140b8b4e0\n");
  bool t2 = false;
  if (begin) {
    // Handler data RVA sits right after the unwind codes.
    uint8_t hdr[4] = {0, 0, 0, 0};
    const uint64_t ul = kImageBase + unw;
    if (img.read(ul, hdr, 4)) {
      const uint8_t flags = (uint8_t)(hdr[0] >> 3);
      const uint8_t count = hdr[2];
      const uint32_t aligned = ((uint32_t)count + 1u) & ~1u;
      const uint64_t after = ul + 4 + (uint64_t)aligned * 2;
      printf("  unwind flags=0x%x codes=%u handler_at=0x%llx\n", flags, count,
             (unsigned long long)after);
      if (flags & 0x3) {
        // after = RVA of the handler function; after+4 = FuncInfo RVA.
        int32_t handler_rva = 0;
        int32_t fi_rva = 0;
        get32(img, after, handler_rva);
        if (get32(img, after + 4, fi_rva)) {
          printf("  handler VA 0x%llx\n",
                 (unsigned long long)(kImageBase + (uint32_t)handler_rva));
          printf("  FuncInfo RVA 0x%x, VA 0x%llx\n", (uint32_t)fi_rva,
                 (unsigned long long)(kImageBase + (uint32_t)fi_rva));
          Fi fi;
          if (load_fi(img, kImageBase + (uint32_t)fi_rva, fi)) {
            printf("  FuncInfo magic=0x%x maxState=%d nTryBlocks=%u nIPMap=%u\n",
                   fi.magic, fi.max_state, fi.n_try, fi.n_ip);
            for (uint32_t t = 0; t < fi.n_try; ++t) {
              const uint64_t tb =
                  kImageBase + (uint64_t)fi.disp_try_map + (uint64_t)t * 20;
              int32_t low = 0, high = 0, ch = 0, ncatches = 0, harray = 0;
              get32(img, tb + 0, low);
              get32(img, tb + 4, high);
              get32(img, tb + 8, ch);
              get32(img, tb + 12, ncatches);
              get32(img, tb + 16, harray);
              printf("  try[%u] low=%d high=%d catchHigh=%d nCatches=%d\n", t,
                     low, high, ch, ncatches);
              for (int32_t h = 0; h < ncatches && h < 16; ++h) {
                const uint64_t hv =
                    kImageBase + (uint64_t)harray + (uint64_t)h * 20;
                int32_t adj = 0, dtyp = 0, dobj = 0, dhand = 0, dframe = 0;
                get32(img, hv + 0, adj);
                get32(img, hv + 4, dtyp);
                get32(img, hv + 8, dobj);
                get32(img, hv + 12, dhand);
                get32(img, hv + 16, dframe);
                printf("    catch[%d] adjectives=%d type=%s catchObj=%d "
                       "funclet=0x%llx frame=%d\n",
                       h, adj,
                       dtyp ? "typed" : "catch(...)", dobj,
                       (unsigned long long)(kImageBase + (uint32_t)dhand),
                       dframe);
                if (dtyp) {
                  std::string name;
                  for (int k = 0; k < 256; ++k) {
                    uint8_t ch2 = 0;
                    if (!img.byte_at(kImageBase + (uint32_t)dtyp + 16 + k, ch2))
                      break;
                    if (!ch2) break;
                    name.push_back((char)ch2);
                  }
                  printf("      type name \"%s\"\n", name.c_str());
                }
              }
            }
            // IP -> state for the probe.
            const int32_t ip = (int32_t)(uint32_t)(probe - kImageBase) - 1;
            int32_t state = -1;
            for (uint32_t i = 0; i < fi.n_ip; ++i) {
              const uint64_t at =
                  kImageBase + (uint64_t)fi.disp_ip_map + (uint64_t)i * 8;
              int32_t eip = 0, est = 0;
              if (!get32(img, at, eip) || !get32(img, at + 4, est)) break;
              if (eip <= ip) state = est;
            }
            printf("  IP 0x%llx -> ipRVA 0x%x -> state %d\n",
                   (unsigned long long)probe, (uint32_t)ip, state);
            t2 = true;
          } else {
            printf("  no FuncInfo at that RVA\n");
          }
        }
      } else {
        printf("  function has no handler\n");
      }
    }
  }
  report("Test 2", t2);

  // ---- test 3: synthetic unwind
  printf("\nTest 3: virtual_unwind on a synthetic stack\n");
  Regs in;
  in.rip = probe;
  in.r[4] = kStackVa + 0x1000;
  for (int i = 0; i < 16; ++i) in.r[i] = 0x1111000000000000ull + (uint64_t)i;
  in.r[4] = kStackVa + 0x1000;

  Regs out;
  uint64_t est = 0;
  uint64_t hva = 0;
  uint64_t hdat = 0;
  bool t3 = false;
  if (!outlast::eh::virtual_unwind(mem, in, out, est, hva, hdat)) {
    printf("  virtual_unwind returned false\n");
  } else {
    printf("  rsp 0x%llx -> 0x%llx, est=0x%llx handler=0x%llx data=0x%llx\n",
           (unsigned long long)in.r[4], (unsigned long long)out.r[4],
           (unsigned long long)est, (unsigned long long)hva,
           (unsigned long long)hdat);
    // Put a known return address where the unwind expects it, then retry.
    const uint64_t ret_va = out.r[4] - 8;
    const uint64_t sentinel = 0x140123456ull;
    if (ret_va >= kStackVa && ret_va + 8 <= kStackVa + img.stack.size()) {
      for (int i = 0; i < 8; ++i) {
        img.stack[(size_t)(ret_va - kStackVa + (uint64_t)i)] =
            (uint8_t)((sentinel >> (8 * i)) & 0xFF);
      }
    } else {
      printf("  return address slot outside the fake stack\n");
    }
    Regs out2;
    bool ok2 =
        outlast::eh::virtual_unwind(mem, in, out2, est, hva, hdat);
    printf("  second call: rip=0x%llx rsp=0x%llx est=0x%llx\n",
           (unsigned long long)out2.rip, (unsigned long long)out2.r[4],
           (unsigned long long)est);
    t3 = ok2 && out2.rip == sentinel && out2.r[4] == ret_va + 8;
    if (!t3) {
      printf("  expected rip=0x%llx rsp=0x%llx\n",
             (unsigned long long)sentinel, (unsigned long long)(ret_va + 8));
    }
  }
  report("Test 3", t3);

  // ---- test 4: run_unwind_actions with fake funclets
  printf("\nTest 4: run_unwind_actions with fake funclets\n");
  const uint64_t kFuncletBase = 0x140f0000000ull;
  outlast::g_func_table.register_func(kFuncletBase + 0x00, &fake_funclet_0);
  outlast::g_func_table.register_func(kFuncletBase + 0x10, &fake_funclet_1);
  outlast::g_func_table.register_func(kFuncletBase + 0x20, &fake_funclet_2);

  CatchResult cr;
  cr.found = true;
  for (int i = 0; i < 3; ++i) {
    outlast::eh::UnwindAction a;
    a.funclet_va = kFuncletBase + (uint64_t)i * 0x10;
    a.establisher = 0x7ff000001000ull + (uint64_t)i * 0x80;
    cr.unwind_actions.push_back(a);
  }
  for (int i = 0; i < 16; ++i) {
    cr.regs_at_frame.r[i] = 0x2222000000000000ull + (uint64_t)i;
  }
  cr.regs_at_frame.xmm_lo[3] = 0x5151515151515151ull;
  cr.regs_at_frame.rip = 0x14000abc0ull;

  outlast::CPUContext ctx;
  ctx.rdx = 0;
  ctx.rsp = 0x7ff000009000ull;

  outlast::eh::run_unwind_actions(cr, &ctx);
  printf("  calls=%d order=%d,%d,%d\n", g_log.count, g_log.order[0],
         g_log.order[1], g_log.order[2]);
  printf("  rax=0x%llx rsp=0x%llx rip=0x%llx xmm3=0x%llx\n",
         (unsigned long long)ctx.rax, (unsigned long long)ctx.rsp,
         (unsigned long long)ctx.rip,
         (unsigned long long)ctx.xmm[3].u64[0]);

  bool t4 = g_log.count == 3;
  t4 = t4 && g_log.order[0] == 0 && g_log.order[1] == 1 && g_log.order[2] == 2;
  for (int i = 0; i < 3; ++i) {
    if (g_log.rdx[i] != cr.unwind_actions[(size_t)i].establisher) {
      printf("  funclet %d got rdx=0x%llx, expected 0x%llx\n", i,
             (unsigned long long)g_log.rdx[i],
             (unsigned long long)cr.unwind_actions[(size_t)i].establisher);
      t4 = false;
    }
  }
  if (ctx.rax != cr.regs_at_frame.r[0] || ctx.rsp != cr.regs_at_frame.r[4] ||
      ctx.rip != cr.regs_at_frame.rip ||
      ctx.xmm[3].u64[0] != cr.regs_at_frame.xmm_lo[3]) {
    printf("  registers were not restored\n");
    t4 = false;
  }

  // A null context must do nothing.
  g_log.count = 0;
  outlast::eh::run_unwind_actions(cr, nullptr);
  if (g_log.count != 0) {
    printf("  null context still ran %d funclet(s)\n", g_log.count);
    t4 = false;
  }
  report("Test 4", t4);

  printf("\n%d passed, %d failed\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}
