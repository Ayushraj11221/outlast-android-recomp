// Windows x64 exception unwinder (plain C++17). No Win32/Android calls.
#include "eh_unwind.h"

#include "../runtime/cpu_context.h"

namespace outlast {
namespace eh {
namespace {

constexpr int kMaxFrames = 256;
constexpr int kMaxChain = 16;

// ---------------------------------------------------------------- memory

bool rd(const Memory& m, uint64_t va, void* dst, size_t n) {
  if (!m.read || !n) return false;
  return m.read(va, dst, n);
}

template <typename T>
bool rd_val(const Memory& m, uint64_t va, T& out) {
  return rd(m, va, &out, sizeof(T));
}

bool rd_i32(const Memory& m, uint64_t va, int32_t& out) {
  return rd_val<int32_t>(m, va, out);
}

bool rd_u32(const Memory& m, uint64_t va, uint32_t& out) {
  return rd_val<uint32_t>(m, va, out);
}

// --------------------------------------------------------- .pdata lookup

struct RuntimeFunction {
  uint32_t begin = 0;
  uint32_t end = 0;
  uint32_t unwind = 0;
};

bool read_rf(const Memory& m, uint64_t va, RuntimeFunction& out) {
  return rd_val<RuntimeFunction>(m, va, out);
}

// ----------------------------------------------------------- unwind codes

enum {
  UWOP_PUSH_NONVOL = 0,
  UWOP_ALLOC_LARGE = 1,
  UWOP_ALLOC_SMALL = 2,
  UWOP_SET_FPREG = 3,
  UWOP_SAVE_NONVOL = 4,
  UWOP_SAVE_NONVOL_FAR = 5,
  UWOP_SAVE_XMM128 = 8,
  UWOP_SAVE_XMM128_FAR = 9,
  UWOP_PUSH_MACHFRAME = 10,
};

constexpr uint8_t kUnwEHandler = 0x1;
constexpr uint8_t kUnwUHandler = 0x2;
constexpr uint8_t kUnwChainInfo = 0x4;

struct UCode {
  uint8_t off = 0;
  uint8_t op = 0;
  uint8_t info = 0;
  uint32_t slots = 1;
  uint16_t s0 = 0;
  uint16_t s1 = 0;
};

bool parse_codes(const Memory& m, uint64_t va, uint32_t count,
                 std::vector<UCode>& out) {
  out.clear();
  uint32_t i = 0;
  while (i < count) {
    uint16_t w = 0;
    if (!rd_val<uint16_t>(m, va + (uint64_t)i * 2, w)) return false;
    UCode c;
    c.off = (uint8_t)(w & 0xFF);
    c.op = (uint8_t)((w >> 8) & 0xF);
    c.info = (uint8_t)((w >> 12) & 0xF);
    switch (c.op) {
      case UWOP_ALLOC_LARGE:
        c.slots = (c.info == 0) ? 2 : 3;
        break;
      case UWOP_SAVE_NONVOL:
      case UWOP_SAVE_XMM128:
      case UWOP_PUSH_MACHFRAME:
        c.slots = 2;
        break;
      case UWOP_SAVE_NONVOL_FAR:
      case UWOP_SAVE_XMM128_FAR:
        c.slots = 3;
        break;
      case 6:
      case 7:
        // Not defined for x64. Refuse the frame instead of guessing.
        return false;
      default:
        c.slots = 1;
        break;
    }
    if (i + c.slots > count) return false;
    if (c.slots >= 2) rd_val<uint16_t>(m, va + (uint64_t)(i + 1) * 2, c.s0);
    if (c.slots >= 3) rd_val<uint16_t>(m, va + (uint64_t)(i + 2) * 2, c.s1);
    out.push_back(c);
    i += c.slots;
  }
  return true;
}

// Apply one level of unwind codes. frame_base gets the establisher.
bool apply_codes(const Memory& m, const std::vector<UCode>& codes,
                 uint32_t prolog_off, bool apply_all, Regs& regs,
                 uint64_t& frame_base, uint8_t frame_reg, uint8_t frame_off) {
  // Pass A: compute the frame base.
  uint64_t rsp = regs.r[4];
  for (size_t k = 0; k < codes.size(); ++k) {
    const UCode& c = codes[k];
    if (!apply_all && c.off > prolog_off) continue;
    switch (c.op) {
      case UWOP_PUSH_NONVOL:
        rsp += 8;
        break;
      case UWOP_ALLOC_LARGE:
        if (c.info == 0) {
          rsp += (uint64_t)c.s0 * 8;
        } else {
          rsp += (uint64_t)c.s0 | ((uint64_t)c.s1 << 16);
        }
        break;
      case UWOP_ALLOC_SMALL:
        rsp += (uint64_t)c.info * 8 + 8;
        break;
      case UWOP_SET_FPREG:
        rsp = regs.r[frame_reg & 0xF] - (uint64_t)frame_off * 16;
        break;
      case UWOP_PUSH_MACHFRAME:
        return false;
      default:
        break;
    }
  }
  frame_base = rsp;

  // Pass B: restore registers.
  rsp = regs.r[4];
  for (size_t k = 0; k < codes.size(); ++k) {
    const UCode& c = codes[k];
    if (!apply_all && c.off > prolog_off) continue;
    switch (c.op) {
      case UWOP_PUSH_NONVOL: {
        uint64_t v = 0;
        if (!rd_val<uint64_t>(m, rsp + 8, v)) return false;
        rsp += 8;
        regs.r[c.info & 0xF] = v;
        break;
      }
      case UWOP_SAVE_NONVOL: {
        uint64_t v = 0;
        if (!rd_val<uint64_t>(m, frame_base + (uint64_t)c.s0 * 8, v))
          return false;
        regs.r[c.info & 0xF] = v;
        break;
      }
      case UWOP_SAVE_NONVOL_FAR: {
        uint64_t v = 0;
        uint64_t off = (uint64_t)c.s0 | ((uint64_t)c.s1 << 16);
        if (!rd_val<uint64_t>(m, frame_base + off, v)) return false;
        regs.r[c.info & 0xF] = v;
        break;
      }
      case UWOP_SAVE_XMM128: {
        uint64_t v[2] = {0, 0};
        if (!rd(m, frame_base + (uint64_t)c.s0 * 16, v, sizeof(v)))
          return false;
        regs.xmm_lo[c.info & 0xF] = v[0];
        break;
      }
      case UWOP_SAVE_XMM128_FAR: {
        uint64_t v[2] = {0, 0};
        uint64_t off = (uint64_t)c.s0 | ((uint64_t)c.s1 << 16);
        if (!rd(m, frame_base + off, v, sizeof(v))) return false;
        regs.xmm_lo[c.info & 0xF] = v[0];
        break;
      }
      case UWOP_PUSH_MACHFRAME:
        return false;
      default:
        break;
    }
  }
  regs.r[4] = frame_base;
  return true;
}

uint32_t align2(uint32_t count) { return (count + 1u) & ~1u; }

// Apply unwind info, following chained info. establisher is taken from the
// innermost level.
bool unwind_info(const Memory& m, Regs& regs, uint32_t info_rva,
                 uint32_t prolog_off, uint64_t& establisher,
                 uint64_t& handler_va, uint64_t& handler_data_va) {
  uint32_t rva = info_rva;
  uint32_t off = prolog_off;
  bool first = true;
  for (int depth = 0; depth < kMaxChain; ++depth) {
    uint8_t hdr[4] = {0, 0, 0, 0};
    if (!rd(m, m.image_base + rva, hdr, sizeof(hdr))) return false;
    const uint8_t version = (uint8_t)(hdr[0] & 0x7);
    const uint8_t flags = (uint8_t)(hdr[0] >> 3);
    const uint8_t count = hdr[2];
    const uint8_t frame_reg = (uint8_t)(hdr[3] & 0xF);
    const uint8_t frame_off = (uint8_t)(hdr[3] >> 4);
    if (version < 1 || version > 2) return false;

    std::vector<UCode> codes;
    if (!parse_codes(m, m.image_base + rva + 4, count, codes)) return false;
    uint64_t base = 0;
    if (!apply_codes(m, codes, off, !first, regs, base, frame_reg, frame_off))
      return false;
    if (first) {
      establisher = base;
      first = false;
    }

    const uint64_t after = (uint64_t)rva + 4 + (uint64_t)align2(count) * 2;
    if (flags & kUnwChainInfo) {
      RuntimeFunction rf;
      if (!read_rf(m, m.image_base + after, rf)) return false;
      rva = rf.unwind;
      off = 0xFFFFFFFFu;
      continue;
    }
    if (flags & (kUnwEHandler | kUnwUHandler)) {
      handler_va = m.image_base + after;
      handler_data_va = handler_va + 4;
    }
    return true;
  }
  return false;
}

// ----------------------------------------------------------- C++ metadata

struct FuncInfoRec {
  int32_t magic = 0;
  int32_t max_state = 0;
  int32_t disp_unwind_map = 0;
  uint32_t n_try = 0;
  int32_t disp_try_map = 0;
  uint32_t n_ip = 0;
  int32_t disp_ip_map = 0;
};

bool read_funcinfo(const Memory& m, uint64_t va, FuncInfoRec& f) {
  if (!rd_i32(m, va + 0, f.magic)) return false;
  if (f.magic != 0x19930520 && f.magic != 0x19930521 &&
      f.magic != 0x19930522)
    return false;
  if (!rd_i32(m, va + 4, f.max_state)) return false;
  if (!rd_i32(m, va + 8, f.disp_unwind_map)) return false;
  if (!rd_u32(m, va + 12, f.n_try)) return false;
  if (!rd_i32(m, va + 16, f.disp_try_map)) return false;
  if (!rd_u32(m, va + 20, f.n_ip)) return false;
  if (!rd_i32(m, va + 24, f.disp_ip_map)) return false;
  return true;
}

struct TryBlock {
  int32_t try_low = 0;
  int32_t try_high = 0;
  int32_t catch_high = 0;
  uint32_t n_catches = 0;
  int32_t disp_handler_array = 0;
};

struct HandlerType {
  uint32_t adjectives = 0;
  int32_t disp_type = 0;
  int32_t disp_catch_obj = 0;
  int32_t disp_of_handler = 0;
  int32_t disp_frame = 0;
};

int32_t ip_to_state(const Memory& m, const FuncInfoRec& f, uint64_t rip) {
  const int32_t ip = (int32_t)(uint32_t)(rip - m.image_base) - 1;
  int32_t state = -1;
  for (uint32_t i = 0; i < f.n_ip; ++i) {
    int32_t e_ip = 0;
    int32_t e_state = 0;
    const uint64_t at = m.image_base + (uint64_t)f.disp_ip_map + (uint64_t)i * 8;
    if (!rd_i32(m, at, e_ip) || !rd_i32(m, at + 4, e_state)) break;
    if (e_ip <= ip) state = e_state;
  }
  return state;
}

bool read_name(const Memory& m, uint64_t va, std::string& out, size_t max_len) {
  out.clear();
  for (size_t i = 0; i < max_len; ++i) {
    char ch = 0;
    if (!rd(m, va + i, &ch, 1)) return false;
    if (!ch) return true;
    out.push_back(ch);
  }
  return true;
}

// TypeDescriptor = {void* vtable; void* spare; char name[];}
bool read_type_name(const Memory& m, uint64_t desc_va, std::string& out) {
  return read_name(m, desc_va + 16, out, 512);
}

bool catch_type_matches(const Memory& m, uint64_t handler_desc_va,
                        uint64_t throw_info_va) {
  if (!throw_info_va) return false;
  std::string want;
  if (!read_type_name(m, handler_desc_va, want)) return false;
  int32_t disp_catchable = 0;
  if (!rd_i32(m, throw_info_va + 12, disp_catchable)) return false;
  if (!disp_catchable) return false;
  const uint64_t arr = m.image_base + (uint32_t)disp_catchable;
  int32_t n = 0;
  if (!rd_i32(m, arr, n)) return false;
  if (n <= 0 || n > 64) return false;
  for (int32_t i = 0; i < n; ++i) {
    int32_t disp_ct = 0;
    if (!rd_i32(m, arr + 4 + (uint64_t)i * 4, disp_ct)) return false;
    const uint64_t ct = m.image_base + (uint32_t)disp_ct;
    int32_t disp_type = 0;
    if (!rd_i32(m, ct + 4, disp_type)) return false;
    if (!disp_type) continue;
    std::string have;
    if (!read_type_name(m, m.image_base + (uint32_t)disp_type, have)) continue;
    if (have == want) return true;
  }
  return false;
}

// Walk the unwind map from state while state > limit.
void add_actions(const Memory& m, const FuncInfoRec& f, int32_t state,
                 uint64_t establisher, uint64_t frame_rsp, int32_t limit,
                 std::vector<UnwindAction>& out) {
  int32_t s = state;
  for (int guard = 0; s >= 0 && s > limit && guard < 4096; ++guard) {
    const uint64_t at = m.image_base + (uint64_t)f.disp_unwind_map + (uint64_t)s * 8;
    int32_t to_state = 0;
    int32_t disp_action = 0;
    if (!rd_i32(m, at, to_state) || !rd_i32(m, at + 4, disp_action)) return;
    if (disp_action) {
      UnwindAction a;
      a.funclet_va = m.image_base + (uint32_t)disp_action;
      a.establisher = establisher;
      a.frame_rsp = frame_rsp;
      out.push_back(a);
    }
    s = to_state;
  }
}

// Copy one guest register state into the lifted-function context.
void restore_regs(CPUContext& c, const Regs& r) {
  c.rax = r.r[0];
  c.rcx = r.r[1];
  c.rdx = r.r[2];
  c.rbx = r.r[3];
  c.rsp = r.r[4];
  c.rbp = r.r[5];
  c.rsi = r.r[6];
  c.rdi = r.r[7];
  c.r8 = r.r[8];
  c.r9 = r.r[9];
  c.r10 = r.r[10];
  c.r11 = r.r[11];
  c.r12 = r.r[12];
  c.r13 = r.r[13];
  c.r14 = r.r[14];
  c.r15 = r.r[15];
  c.rip = r.rip;
  for (int i = 0; i < 16; ++i) c.xmm[i].u64[0] = r.xmm_lo[i];
}

}  // namespace

// ---------------------------------------------------------------- public

bool find_runtime_function(const Memory& mem, uint64_t va, uint32_t& begin_rva,
                           uint32_t& end_rva, uint32_t& unwind_rva) {
  if (!mem.pdata_size || !mem.read) return false;
  const uint32_t count = mem.pdata_size / 12;
  if (!count) return false;
  if (va < mem.image_base) return false;
  const uint64_t rva64 = va - mem.image_base;
  if (rva64 > 0xFFFFFFFFull) return false;
  const uint32_t rva = (uint32_t)rva64;

  const uint64_t pd = mem.image_base + mem.pdata_rva;
  uint32_t lo = 0;
  uint32_t hi = count;
  RuntimeFunction rf;
  // Find the last entry with begin <= rva.
  while (lo < hi) {
    const uint32_t mid = lo + (hi - lo) / 2;
    RuntimeFunction cur;
    if (!read_rf(mem, pd + (uint64_t)mid * 12, cur)) return false;
    if (cur.begin <= rva) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  if (lo == 0) return false;
  if (!read_rf(mem, pd + (uint64_t)(lo - 1) * 12, rf)) return false;
  if (rva < rf.begin || rva >= rf.end) return false;
  begin_rva = rf.begin;
  end_rva = rf.end;
  unwind_rva = rf.unwind;
  return true;
}

bool virtual_unwind(const Memory& mem, const Regs& in, Regs& out,
                    uint64_t& establisher, uint64_t& handler_va,
                    uint64_t& handler_data_va) {
  out = in;
  establisher = 0;
  handler_va = 0;
  handler_data_va = 0;

  uint32_t begin = 0;
  uint32_t end = 0;
  uint32_t unwind = 0;
  if (!find_runtime_function(mem, in.rip, begin, end, unwind)) {
    // Leaf function: just pop the return address.
    uint64_t ra = 0;
    if (!rd_val<uint64_t>(mem, in.r[4], ra)) return false;
    out.rip = ra;
    out.r[4] = in.r[4] + 8;
    establisher = in.r[4];
    return true;
  }

  uint32_t prolog_off = 0;
  const uint64_t fb = mem.image_base + begin;
  if (in.rip > fb) {
    const uint64_t d = in.rip - fb;
    prolog_off = (d > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)d;
  }

  Regs regs = in;
  if (!unwind_info(mem, regs, unwind, prolog_off, establisher, handler_va,
                   handler_data_va))
    return false;

  uint64_t ra = 0;
  if (!rd_val<uint64_t>(mem, regs.r[4], ra)) return false;
  regs.rip = ra;
  regs.r[4] += 8;
  out = regs;
  return true;
}

CatchResult find_cxx_catch(const Memory& mem, const Regs& at_throw,
                           uint64_t throw_info_va, uint64_t exception_object) {
  (void)exception_object;
  CatchResult res;
  Regs cur = at_throw;

  for (int frames = 0; frames < kMaxFrames; ++frames) {
    uint64_t establisher = 0;
    uint64_t handler_va = 0;
    uint64_t handler_data_va = 0;
    Regs next;
    if (!virtual_unwind(mem, cur, next, establisher, handler_va,
                        handler_data_va))
      break;

    FuncInfoRec fi;
    bool have_fi = false;
    if (handler_va && handler_data_va) {
      int32_t fi_rva = 0;
      if (rd_i32(mem, handler_data_va, fi_rva) && fi_rva > 0) {
        have_fi = read_funcinfo(mem, mem.image_base + (uint32_t)fi_rva, fi);
      }
    }

    if (have_fi) {
      const int32_t state = ip_to_state(mem, fi, cur.rip);
      for (uint32_t t = 0; t < fi.n_try; ++t) {
        const uint64_t tb_va =
            mem.image_base + (uint64_t)fi.disp_try_map + (uint64_t)t * 20;
        TryBlock tb;
        if (!rd_i32(mem, tb_va + 0, tb.try_low)) break;
        if (!rd_i32(mem, tb_va + 4, tb.try_high)) break;
        if (!rd_i32(mem, tb_va + 8, tb.catch_high)) break;
        if (!rd_u32(mem, tb_va + 12, tb.n_catches)) break;
        if (!rd_i32(mem, tb_va + 16, tb.disp_handler_array)) break;
        if (state < tb.try_low || state > tb.try_high) continue;

        for (uint32_t h = 0; h < tb.n_catches && h < 64; ++h) {
          const uint64_t h_va = mem.image_base + (uint64_t)tb.disp_handler_array +
                                (uint64_t)h * 20;
          HandlerType ht;
          if (!rd_u32(mem, h_va + 0, ht.adjectives)) break;
          if (!rd_i32(mem, h_va + 4, ht.disp_type)) break;
          if (!rd_i32(mem, h_va + 8, ht.disp_catch_obj)) break;
          if (!rd_i32(mem, h_va + 12, ht.disp_of_handler)) break;
          if (!rd_i32(mem, h_va + 16, ht.disp_frame)) {
            ht.disp_frame = 0;
          }

          bool matches = false;
          if (ht.disp_type == 0) {
            matches = true;  // catch(...)
          } else {
            matches = catch_type_matches(mem, mem.image_base + (uint32_t)ht.disp_type,
                                         throw_info_va);
          }
          if (!matches) continue;

          res.found = true;
          res.establisher = establisher;
          res.catch_funclet_va = mem.image_base + (uint32_t)ht.disp_of_handler;
          {
            uint32_t fb = 0;
            uint32_t fe = 0;
            uint32_t fu = 0;
            if (find_runtime_function(mem, cur.rip, fb, fe, fu))
              res.func_begin_va = mem.image_base + fb;
          }
          res.catch_obj_disp = ht.disp_catch_obj;
          res.disp_frame = ht.disp_frame;
          res.adjectives = ht.adjectives;
          res.try_low = tb.try_low;
          res.try_high = tb.try_high;
          res.catch_high = tb.catch_high;
          res.frames_unwound = frames;
          res.regs_at_frame = cur;  // registers as they are inside the catching frame (not its caller's)
          add_actions(mem, fi, state, establisher, cur.r[4], tb.try_low - 1,
                      res.unwind_actions);
          return res;
        }
      }
      // No catch here: run this frame's destructors and keep going.
      add_actions(mem, fi, state, establisher, cur.r[4], -1,
                  res.unwind_actions);
    }

    res.frames_unwound = frames + 1;
    cur = next;
  }
  return res;
}

void run_unwind_actions(CatchResult& res, CPUContext* ctx) {
  if (ctx == nullptr) return;
  // add_actions() fills the list while it walks the unwind map from the state
  // at the throw site down to the target state, so the newest action (the one
  // closest to the throw) is first. Walk the list in that order.
  for (size_t k = 0; k < res.unwind_actions.size(); ++k) {
    const UnwindAction& a = res.unwind_actions[k];
    const uint64_t base = a.frame_rsp != 0 ? a.frame_rsp : res.regs_at_frame.r[4];
    // x64: the callee needs one return address slot at [rsp]. Push it only for
    // actions that carry a real frame rsp (from find_cxx_catch); a hand built
    // CatchResult may hold register values that are not readable.
    ctx->rsp = base;
    if (a.frame_rsp != 0) {
      ctx->rsp = base - 8;
      mem_write<uint64_t>(ctx->rsp, 0);
    }
    ctx->rdx = a.establisher;
    (void)g_func_table.dispatch(a.funclet_va, ctx);
    restore_regs(*ctx, res.regs_at_frame);
  }
}

}  // namespace eh
}  // namespace outlast
