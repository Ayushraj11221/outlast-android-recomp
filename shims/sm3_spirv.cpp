// SM2/SM3 bytecode -> SPIR-V translator. See sm3_spirv.h for the interface contract.
//
// Design: every shader register lives in a Function-storage vec4 variable (the driver
// compiler promotes them to registers). Inputs are copied in at the top, outputs are
// copied to real Output variables right before OpReturn. Structured control flow is
// emitted for if/else/endif; loops/calls are rejected (none occur in Outlast's shaders).
#include "sm3_spirv.h"

#include <cstring>
#include <map>
#include <unordered_map>

namespace sm3 {
namespace {

// ---- SPIR-V constants (only what we use) ---------------------------------------
enum : uint16_t {
    OpExtInstImport = 11, OpExtInst = 12, OpMemoryModel = 14, OpEntryPoint = 15,
    OpExecutionMode = 16, OpCapability = 17, OpTypeVoid = 19, OpTypeBool = 20,
    OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23, OpTypeImage = 25,
    OpTypeSampledImage = 27, OpTypeArray = 28, OpTypeStruct = 30, OpTypePointer = 32,
    OpTypeFunction = 33, OpConstantTrue = 41, OpConstantFalse = 42, OpConstant = 43,
    OpConstantComposite = 44, OpFunction = 54, OpFunctionEnd = 56, OpVariable = 59,
    OpLoad = 61, OpStore = 62, OpAccessChain = 65, OpDecorate = 71,
    OpMemberDecorate = 72, OpVectorShuffle = 79, OpCompositeConstruct = 80,
    OpCompositeExtract = 81, OpImageSampleImplicitLod = 87, OpImageSampleExplicitLod = 88,
    OpImageSampleProjImplicitLod = 91, OpImageSampleProjExplicitLod = 92,
    OpConvertFToS = 110, OpConvertSToF = 111, OpFNegate = 127, OpIAdd = 128,
    OpFAdd = 129, OpFSub = 131, OpFMul = 133, OpFDiv = 136, OpDot = 148, OpAny = 154,
    OpLogicalNot = 168, OpSelect = 169, OpINotEqual = 171, OpFOrdEqual = 180,
    OpFOrdNotEqual = 182, OpFOrdLessThan = 184, OpFOrdGreaterThan = 186,
    OpFOrdLessThanEqual = 188, OpFOrdGreaterThanEqual = 190, OpSelectionMerge = 247,
    OpLabel = 248, OpBranch = 249, OpBranchConditional = 250, OpKill = 252, OpReturn = 253
};
enum : uint32_t {  // GLSL.std.450
    G_Round = 1, G_FAbs = 4, G_Floor = 8, G_Fract = 10, G_Sin = 13, G_Cos = 14,
    G_Pow = 26, G_Exp2 = 29, G_Log2 = 30, G_InverseSqrt = 32, G_FMin = 37, G_FMax = 40,
    G_FClamp = 43, G_FMix = 46
};
enum : uint32_t {
    SC_UniformConstant = 0, SC_Input = 1, SC_Uniform = 2, SC_Output = 3, SC_Function = 7,
    DEC_Block = 2, DEC_ArrayStride = 6, DEC_BuiltIn = 11, DEC_Location = 30,
    DEC_Binding = 33, DEC_DescriptorSet = 34, DEC_Offset = 35,
    BI_Position = 0, BI_FragCoord = 15, BI_FrontFacing = 17, BI_FragDepth = 22,
    EM_OriginUpperLeft = 7, EM_DepthReplacing = 12
};

// ---- D3D9 shader constants ---------------------------------------------------------
enum : uint32_t {
    R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR = 3, R_RASTOUT = 4, R_ATTROUT = 5,
    R_OUTPUT = 6, R_CONSTINT = 7, R_COLOROUT = 8, R_DEPTHOUT = 9, R_SAMPLER = 10,
    R_CONSTBOOL = 14, R_LOOP = 15, R_MISC = 17, R_PREDICATE = 19
};
enum : uint32_t {
    D_NOP = 0, D_MOV = 1, D_ADD = 2, D_SUB = 3, D_MAD = 4, D_MUL = 5, D_RCP = 6, D_RSQ = 7,
    D_DP3 = 8, D_DP4 = 9, D_MIN = 10, D_MAX = 11, D_SLT = 12, D_SGE = 13, D_EXP = 14,
    D_LOG = 15, D_LRP = 18, D_FRC = 19, D_RET = 28, D_DCL = 31, D_POW = 32, D_ABS = 35,
    D_NRM = 36, D_SINCOS = 37, D_IF = 40, D_IFC = 41, D_ELSE = 42, D_ENDIF = 43,
    D_MOVA = 46, D_DEFB = 47, D_DEFI = 48, D_TEXKILL = 65, D_TEXLD = 66, D_DEF = 81,
    D_CMP = 88, D_DP2ADD = 90, D_SETP = 94, D_TEXLDL = 95
};

struct Builder {
    uint32_t next_id = 1;
    std::vector<uint32_t> caps, ext, mem, entry, modes, annot, types, body, locals;
    std::map<std::vector<uint32_t>, uint32_t> type_cache;

    uint32_t id() { return next_id++; }

    static void put(std::vector<uint32_t>& v, uint16_t op, std::initializer_list<uint32_t> w) {
        v.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | op);
        v.insert(v.end(), w.begin(), w.end());
    }
    static void put_v(std::vector<uint32_t>& v, uint16_t op, const std::vector<uint32_t>& w) {
        v.push_back((static_cast<uint32_t>(w.size() + 1) << 16) | op);
        v.insert(v.end(), w.begin(), w.end());
    }

    // Deduplicated type/constant definition: key = {op, operands...}
    uint32_t def(uint16_t op, std::vector<uint32_t> ops) {
        std::vector<uint32_t> key;
        key.push_back(op);
        key.insert(key.end(), ops.begin(), ops.end());
        auto it = type_cache.find(key);
        if (it != type_cache.end()) return it->second;
        const uint32_t r = id();
        // Types have result id first; constants have (type, result id, ...).
        std::vector<uint32_t> w;
        const bool is_const = (op >= OpConstantTrue && op <= OpConstantComposite);
        if (is_const) {
            w.push_back(ops[0]);
            w.push_back(r);
            w.insert(w.end(), ops.begin() + 1, ops.end());
        } else {
            w.push_back(r);
            w.insert(w.end(), ops.begin(), ops.end());
        }
        put_v(types, op, w);
        type_cache.emplace(std::move(key), r);
        return r;
    }

    // Emit an instruction with a result into the body.
    uint32_t r(uint16_t op, uint32_t type, std::vector<uint32_t> ops) {
        const uint32_t res = id();
        std::vector<uint32_t> w{type, res};
        w.insert(w.end(), ops.begin(), ops.end());
        put_v(body, op, w);
        return res;
    }
    void n(uint16_t op, std::vector<uint32_t> ops) { put_v(body, op, ops); }
};

struct Translator {
    Builder b;
    Result* out = nullptr;
    bool is_vs = false;
    uint32_t major = 3;
    Options opt;
    uint32_t pc_var = 0;

    // types
    uint32_t t_void = 0, t_bool = 0, t_f = 0, t_i = 0, t_u = 0;
    uint32_t t_v2 = 0, t_v3 = 0, t_v4 = 0, t_bv4 = 0, t_iv4 = 0, t_uv4 = 0;
    uint32_t glsl = 0;
    uint32_t ubo_var = 0, ubo_struct = 0;

    std::unordered_map<uint32_t, uint32_t> regs;       // (type<<16|num) -> Function var
    std::unordered_map<uint32_t, uint32_t> defs;       // c# -> constant vec4
    std::unordered_map<uint32_t, uint32_t> bdefs;      // b# -> bool constant
    struct Samp { uint32_t var, img_type, dim; };
    std::unordered_map<uint32_t, Samp> samplers;
    struct OutVar { uint32_t reg_key, var, builtin_pos; bool is_pos; };
    std::vector<OutVar> out_vars;                      // copied at the end
    uint32_t color_out_var[4] = {0, 0, 0, 0};
    uint32_t depth_out_var = 0;
    std::vector<uint32_t> interface_ids;
    uint32_t frag_coord_var = 0;

    struct IfFrame { uint32_t else_label, merge_label; bool has_else; };
    std::vector<IfFrame> if_stack;
    std::string err;

    bool fail(const std::string& m) {
        if (err.empty()) err = m;
        return false;
    }

    // ---- constants ---------------------------------------------------------------
    uint32_t cf(float v) {
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        return b.def(OpConstant, {t_f, bits});
    }
    uint32_t ci(int32_t v) { return b.def(OpConstant, {t_i, static_cast<uint32_t>(v)}); }
    uint32_t cu(uint32_t v) { return b.def(OpConstant, {t_u, v}); }
    uint32_t cb(bool v) { return b.def(v ? OpConstantTrue : OpConstantFalse, {t_bool}); }
    uint32_t cvec4(float x, float y, float z, float w) {
        return b.def(OpConstantComposite, {t_v4, cf(x), cf(y), cf(z), cf(w)});
    }
    uint32_t cvec4_splat(float v) { return cvec4(v, v, v, v); }
    uint32_t cbvec4(bool x, bool y, bool z, bool w) {
        return b.def(OpConstantComposite, {t_bv4, cb(x), cb(y), cb(z), cb(w)});
    }

    uint32_t ptr(uint32_t sc, uint32_t type) { return b.def(OpTypePointer, {sc, type}); }

    // Push constant block {float hx, hy, alpha_ref, pad}; returns the variable id.
    uint32_t push_var() {
        if (pc_var) return pc_var;
        const uint32_t st = b.def(OpTypeStruct, {t_f, t_f, t_f, t_f});
        Builder::put(b.annot, OpDecorate, {st, DEC_Block});
        for (uint32_t i = 0; i < 4; ++i) Builder::put(b.annot, OpMemberDecorate, {st, i, DEC_Offset, i * 4});
        pc_var = b.id();
        Builder::put(b.types, OpVariable, {ptr(9 /*PushConstant*/, st), pc_var, 9});
        return pc_var;
    }
    uint32_t push_member(uint32_t m) {
        const uint32_t p = b.r(OpAccessChain, ptr(9, t_f), {push_var(), ci(static_cast<int32_t>(m))});
        return b.r(OpLoad, t_f, {p});
    }

    void setup_types() {
        t_void = b.def(OpTypeVoid, {});
        t_bool = b.def(OpTypeBool, {});
        t_f = b.def(OpTypeFloat, {32});
        t_i = b.def(OpTypeInt, {32, 1});
        t_u = b.def(OpTypeInt, {32, 0});
        t_v2 = b.def(OpTypeVector, {t_f, 2});
        t_v3 = b.def(OpTypeVector, {t_f, 3});
        t_v4 = b.def(OpTypeVector, {t_f, 4});
        t_bv4 = b.def(OpTypeVector, {t_bool, 4});
        t_iv4 = b.def(OpTypeVector, {t_i, 4});
        t_uv4 = b.def(OpTypeVector, {t_u, 4});
        glsl = b.id();
        Builder::put(b.ext, OpExtInstImport,
                     {glsl, 0x4c534c47u, 0x6474732eu, 0x3035342eu, 0u});  // "GLSL.std.450"
        // UBO: struct { vec4 f[256]; uvec4 b[16]; ivec4 i[16]; }
        const uint32_t arr_f = b.def(OpTypeArray, {t_v4, cu(256)});
        const uint32_t arr_b = b.def(OpTypeArray, {t_uv4, cu(16)});
        const uint32_t arr_i = b.def(OpTypeArray, {t_iv4, cu(16)});
        ubo_struct = b.def(OpTypeStruct, {arr_f, arr_b, arr_i});
        Builder::put(b.annot, OpDecorate, {arr_f, DEC_ArrayStride, 16});
        Builder::put(b.annot, OpDecorate, {arr_b, DEC_ArrayStride, 16});
        Builder::put(b.annot, OpDecorate, {arr_i, DEC_ArrayStride, 16});
        Builder::put(b.annot, OpDecorate, {ubo_struct, DEC_Block});
        Builder::put(b.annot, OpMemberDecorate, {ubo_struct, 0, DEC_Offset, 0});
        Builder::put(b.annot, OpMemberDecorate, {ubo_struct, 1, DEC_Offset, 4096});
        Builder::put(b.annot, OpMemberDecorate, {ubo_struct, 2, DEC_Offset, 4096 + 256});
        ubo_var = b.id();
        Builder::put(b.types, OpVariable, {ptr(SC_Uniform, ubo_struct), ubo_var, SC_Uniform});
        Builder::put(b.annot, OpDecorate, {ubo_var, DEC_DescriptorSet, 0});
        Builder::put(b.annot, OpDecorate, {ubo_var, DEC_Binding, is_vs ? 0u : 1u});
    }

    // ---- register variables ---------------------------------------------------------
    uint32_t reg_var(uint32_t type, uint32_t num) {
        const uint32_t key = (type << 16) | num;
        auto it = regs.find(key);
        if (it != regs.end()) return it->second;
        const bool pred = (type == R_PREDICATE);
        const uint32_t vt = pred ? t_bv4 : t_v4;
        const uint32_t v = b.id();
        Builder::put(b.locals, OpVariable,
                     {ptr(SC_Function, vt), v, SC_Function,
                      pred ? cbvec4(false, false, false, false) : cvec4_splat(0.0f)});
        regs.emplace(key, v);
        return v;
    }

    uint32_t load4(uint32_t var) { return b.r(OpLoad, t_v4, {var}); }

    uint32_t shuffle4(uint32_t v, uint32_t type, uint32_t sw) {  // sw: 4x2bit
        return b.r(OpVectorShuffle, type,
                   {v, v, sw & 3, (sw >> 2) & 3, (sw >> 4) & 3, (sw >> 6) & 3});
    }
    uint32_t comp(uint32_t v, uint32_t type, uint32_t c) { return b.r(OpCompositeExtract, type, {v, c}); }
    uint32_t splat(uint32_t s) { return b.r(OpCompositeConstruct, t_v4, {s, s, s, s}); }
    uint32_t fadd(uint32_t a, uint32_t c) { return b.r(OpFAdd, t_v4, {a, c}); }
    uint32_t fmul(uint32_t a, uint32_t c) { return b.r(OpFMul, t_v4, {a, c}); }
    uint32_t ext1(uint32_t type, uint32_t inst, std::vector<uint32_t> args) {
        std::vector<uint32_t> w{glsl, inst};
        w.insert(w.end(), args.begin(), args.end());
        return b.r(OpExtInst, type, w);
    }

    // Integer index for a (possibly relative) constant access.
    uint32_t const_index(uint32_t base, bool rel, uint32_t addr_tok) {
        if (!rel) return ci(static_cast<int32_t>(base));
        const uint32_t atype = ((addr_tok >> 28) & 7) | ((addr_tok >> 8) & 0x18);
        if (atype != R_ADDR) { fail("relative addressing via loop counter unsupported"); return ci(0); }
        const uint32_t a0 = load4(reg_var(R_ADDR, 0));
        const uint32_t c = (addr_tok >> 16) & 3;
        const uint32_t f = comp(a0, t_f, c);
        const uint32_t i = b.r(OpConvertFToS, t_i, {f});
        return b.r(OpIAdd, t_i, {i, ci(static_cast<int32_t>(base))});
    }

    uint32_t ubo_member_ptr(uint32_t member, uint32_t member_type, uint32_t idx) {
        return b.r(OpAccessChain, ptr(SC_Uniform, member_type), {ubo_var, ci(static_cast<int32_t>(member)), idx});
    }

    // ---- sources ---------------------------------------------------------------------
    // Reads a register as vec4 (before swizzle/modifier).
    uint32_t read_raw(uint32_t type, uint32_t num, bool rel, uint32_t addr_tok) {
        switch (type) {
            case R_TEMP:
            case R_INPUT:
            case R_ADDR:
            case R_MISC:
            case R_OUTPUT:
            case R_ATTROUT:
            case R_RASTOUT:
            case R_COLOROUT:
                return load4(reg_var(type, num));
            case R_CONST: {
                if (!rel) {
                    auto it = defs.find(num);
                    if (it != defs.end()) return it->second;
                    if (num + 1 > out->max_f_const) out->max_f_const = num + 1;
                } else {
                    out->max_f_const = 256;
                }
                const uint32_t idx = const_index(num, rel, addr_tok);
                return b.r(OpLoad, t_v4, {ubo_member_ptr(0, t_v4, idx)});
            }
            case R_CONSTINT: {
                out->uses_bool_int = true;
                const uint32_t iv = b.r(OpLoad, t_iv4, {ubo_member_ptr(2, t_iv4, ci(static_cast<int32_t>(num)))});
                return b.r(OpConvertSToF, t_v4, {iv});
            }
            default:
                fail("unsupported source register type " + std::to_string(type));
                return cvec4_splat(0.0f);
        }
    }

    uint32_t apply_srcmod(uint32_t v, uint32_t mod) {
        switch (mod) {
            case 0: return v;
            case 1: return b.r(OpFNegate, t_v4, {v});
            case 2: return b.r(OpFSub, t_v4, {v, cvec4_splat(0.5f)});                           // bias
            case 3: return b.r(OpFNegate, t_v4, {b.r(OpFSub, t_v4, {v, cvec4_splat(0.5f)})});  // bias+neg
            case 4: return b.r(OpFMul, t_v4, {b.r(OpFSub, t_v4, {v, cvec4_splat(0.5f)}), cvec4_splat(2.0f)});
            case 5: return b.r(OpFNegate, t_v4, {b.r(OpFMul, t_v4, {b.r(OpFSub, t_v4, {v, cvec4_splat(0.5f)}), cvec4_splat(2.0f)})});
            case 6: return b.r(OpFSub, t_v4, {cvec4_splat(1.0f), v});                          // 1-x
            case 7: return b.r(OpFMul, t_v4, {v, cvec4_splat(2.0f)});                          // x2
            case 8: return b.r(OpFNegate, t_v4, {b.r(OpFMul, t_v4, {v, cvec4_splat(2.0f)})});
            case 9: return b.r(OpFDiv, t_v4, {v, splat(comp(v, t_f, 2))});                     // /z
            case 10: return b.r(OpFDiv, t_v4, {v, splat(comp(v, t_f, 3))});                    // /w
            case 11: return ext1(t_v4, G_FAbs, {v});
            case 12: return b.r(OpFNegate, t_v4, {ext1(t_v4, G_FAbs, {v})});
            default:
                fail("unsupported source modifier " + std::to_string(mod));
                return v;
        }
    }

    // Parse a source operand at toks[pos] (advances pos). Returns swizzled+modified vec4.
    uint32_t src(const uint32_t* toks, size_t& pos, size_t end) {
        if (pos >= end) { fail("truncated source operand"); return cvec4_splat(0.0f); }
        const uint32_t t = toks[pos++];
        const uint32_t type = ((t >> 28) & 7) | ((t >> 8) & 0x18);
        const uint32_t num = t & 0x7FF;
        const bool rel = (t >> 13) & 1;
        uint32_t addr_tok = 0;
        if (rel) {
            if (pos >= end) { fail("truncated relative token"); return cvec4_splat(0.0f); }
            addr_tok = toks[pos++];
        }
        uint32_t v = read_raw(type, num, rel, addr_tok);
        const uint32_t sw = (t >> 16) & 0xFF;
        if (sw != 0xE4) v = shuffle4(v, t_v4, sw);
        return apply_srcmod(v, (t >> 24) & 0xF);
    }

    // ---- destinations -------------------------------------------------------------------
    struct Dst { uint32_t type, num, mask, resmod, shift; bool rel; };

    Dst parse_dst(const uint32_t* toks, size_t& pos, size_t end) {
        Dst d{};
        if (pos >= end) { fail("truncated dest operand"); return d; }
        const uint32_t t = toks[pos++];
        d.type = ((t >> 28) & 7) | ((t >> 8) & 0x18);
        d.num = t & 0x7FF;
        d.rel = (t >> 13) & 1;
        d.mask = (t >> 16) & 0xF;
        d.resmod = (t >> 20) & 0xF;
        d.shift = (t >> 24) & 0xF;
        if (d.rel) { pos++; fail("relative destination unsupported"); }
        return d;
    }

    uint32_t merge_mask(uint32_t old, uint32_t val, uint32_t vt, uint32_t mask) {
        if (mask == 0xF) return val;
        uint32_t sel[4];
        for (uint32_t c = 0; c < 4; ++c) sel[c] = (mask & (1u << c)) ? 4 + c : c;
        return b.r(OpVectorShuffle, vt, {old, val, sel[0], sel[1], sel[2], sel[3]});
    }

    // predicate: 0 = none, else the predicate source token (already read from stream)
    void write_dst(const Dst& d, uint32_t val, uint32_t pred_tok) {
        uint32_t v = val;
        if (d.shift) {
            int s = static_cast<int>(d.shift);
            if (s > 7) s -= 16;
            v = fmul(v, cvec4_splat(s >= 0 ? static_cast<float>(1 << s) : 1.0f / static_cast<float>(1 << -s)));
        }
        if (d.resmod & 1) v = ext1(t_v4, G_FClamp, {v, cvec4_splat(0.0f), cvec4_splat(1.0f)});
        const uint32_t var = reg_var(d.type, d.num);
        mark_output(d);
        uint32_t old = 0;
        if (d.mask != 0xF || pred_tok) old = load4(var);
        if (pred_tok) {
            uint32_t p = b.r(OpLoad, t_bv4, {reg_var(R_PREDICATE, 0)});
            const uint32_t sw = (pred_tok >> 16) & 0xFF;
            if (sw != 0xE4) p = shuffle4(p, t_bv4, sw);
            if (((pred_tok >> 24) & 0xF) == 13) p = b.r(OpLogicalNot, t_bv4, {p});
            v = b.r(OpSelect, t_v4, {p, v, old});
        }
        v = merge_mask(old, v, t_v4, d.mask);
        b.n(OpStore, {var, v});
    }

    void mark_output(const Dst& d) {
        if (d.type == R_COLOROUT && d.num < 4) out->color_outputs |= (1u << d.num);
        if (d.type == R_DEPTHOUT) out->writes_depth = true;
    }

    // ---- dcl -------------------------------------------------------------------------------
    uint32_t make_input_var(uint32_t location) {
        const uint32_t v = b.id();
        Builder::put(b.types, OpVariable, {ptr(SC_Input, t_v4), v, SC_Input});
        Builder::put(b.annot, OpDecorate, {v, DEC_Location, location});
        interface_ids.push_back(v);
        return v;
    }
    uint32_t make_output_var(uint32_t location) {
        const uint32_t v = b.id();
        Builder::put(b.types, OpVariable, {ptr(SC_Output, t_v4), v, SC_Output});
        Builder::put(b.annot, OpDecorate, {v, DEC_Location, location});
        interface_ids.push_back(v);
        return v;
    }

    bool do_dcl(const uint32_t* toks, size_t& pos, size_t end) {
        if (pos >= end) return fail("truncated dcl");
        const uint32_t info = toks[pos++];
        const Dst d = parse_dst(toks, pos, end);
        if (!err.empty()) return false;
        if (d.type == R_SAMPLER) {
            const uint32_t dim = (info >> 27) & 0xF;
            if (dim < 2 || dim > 4) return fail("bad sampler dcl type");
            const uint32_t dim_spv = (dim == 2) ? 1u : (dim == 3 ? 3u : 2u);
            const uint32_t img = b.def(OpTypeImage, {t_f, dim_spv, 0, 0, 0, 1, 0});
            const uint32_t simg = b.def(OpTypeSampledImage, {img});
            const uint32_t v = b.id();
            Builder::put(b.types, OpVariable, {ptr(SC_UniformConstant, simg), v, SC_UniformConstant});
            Builder::put(b.annot, OpDecorate, {v, DEC_DescriptorSet, 0});
            Builder::put(b.annot, OpDecorate, {v, DEC_Binding, (is_vs ? 18u : 2u) + d.num});
            samplers[d.num] = Samp{v, simg, dim};
            out->samplers.push_back({d.num, dim});
            return true;
        }
        const uint32_t usage = info & 0x1F;
        const uint32_t index = (info >> 16) & 0xF;
        if (d.type == R_MISC) {
            const uint32_t var = reg_var(R_MISC, d.num);
            if (d.num == 0) {  // vPos
                out->uses_vpos = true;
                frag_coord_var = b.id();
                Builder::put(b.types, OpVariable, {ptr(SC_Input, t_v4), frag_coord_var, SC_Input});
                Builder::put(b.annot, OpDecorate, {frag_coord_var, DEC_BuiltIn, BI_FragCoord});
                interface_ids.push_back(frag_coord_var);
                const uint32_t fc = load4(frag_coord_var);
                // D3D9 vPos is integer pixel coordinates; Vulkan FragCoord is at pixel centre.
                const uint32_t adj = b.r(OpFSub, t_v4, {fc, cvec4(0.5f, 0.5f, 0.0f, 0.0f)});
                b.n(OpStore, {var, adj});
            } else {  // vFace: +1 front, -1 back
                out->uses_vface = true;
                const uint32_t pv = b.id();
                Builder::put(b.types, OpVariable, {ptr(SC_Input, t_bool), pv, SC_Input});
                Builder::put(b.annot, OpDecorate, {pv, DEC_BuiltIn, BI_FrontFacing});
                interface_ids.push_back(pv);
                const uint32_t front = b.r(OpLoad, t_bool, {pv});
                const uint32_t f = b.r(OpSelect, t_f, {front, cf(1.0f), cf(-1.0f)});
                b.n(OpStore, {var, splat(f)});
            }
            return true;
        }
        if (d.type == R_INPUT) {
            const uint32_t loc = is_vs ? d.num : io_location(usage, index);
            const uint32_t iv = make_input_var(loc);
            // One register can carry several semantics (dcl_texcoord0 v0.xy + dcl_texcoord1
            // v0.zw, typical for lightmap UVs): write only the declared components.
            const uint32_t rv = reg_var(R_INPUT, d.num);
            uint32_t val = load4(iv);
            for (const auto& prev : out->outputs) out->packed_inputs |= !is_vs && prev.reg == d.num;
            if (d.mask != 0xF) val = merge_mask(load4(rv), val, t_v4, d.mask);
            b.n(OpStore, {rv, val});
            (is_vs ? out->inputs : out->outputs).push_back({d.num, usage, index});
            return true;
        }
        if (is_vs && (d.type == R_OUTPUT || d.type == R_ATTROUT || d.type == R_RASTOUT)) {
            const uint32_t key = (d.type << 16) | d.num;
            if (usage == kPosition || usage == kPositionT) {
                const uint32_t v = b.id();
                Builder::put(b.types, OpVariable, {ptr(SC_Output, t_v4), v, SC_Output});
                Builder::put(b.annot, OpDecorate, {v, DEC_BuiltIn, BI_Position});
                Builder::put(b.annot, OpDecorate, {v, 18 /*Invariant*/});  // depth-equal passes must match bit-exactly
                interface_ids.push_back(v);
                out_vars.push_back({key, v, 0, true});
            } else if (usage == kPSize) {
                // PointSize is not exported (would need the Vulkan capability); just track it.
                reg_var(d.type, d.num);
            } else {
                out_vars.push_back({key, make_output_var(io_location(usage, index)), 0, false});
            }
            reg_var(d.type, d.num);
            out->outputs.push_back({d.num, usage, index});
            return true;
        }
        return fail("unsupported dcl register type " + std::to_string(d.type));
    }

    // ---- texture sampling ----------------------------------------------------------------------
    uint32_t do_tex(uint32_t op_tok, bool explicit_lod, const uint32_t* toks, size_t& pos, size_t end, Dst& dst) {
        dst = parse_dst(toks, pos, end);
        const uint32_t coord = src(toks, pos, end);
        if (pos >= end) { fail("texld missing sampler"); return coord; }
        const uint32_t stok = toks[pos++];
        const uint32_t snum = stok & 0x7FF;
        auto it = samplers.find(snum);
        if (it == samplers.end()) { fail("texld of undeclared sampler"); return coord; }
        const Samp s = it->second;
        const bool project = (op_tok >> 16) & 1 && !explicit_lod;
        const bool bias = ((op_tok >> 16) & 2) && !explicit_lod;
        const uint32_t simg = b.r(OpLoad, s.img_type, {s.var});
        uint32_t res;
        const uint32_t cx = comp(coord, t_f, 0), cy = comp(coord, t_f, 1);
        const uint32_t cz = comp(coord, t_f, 2), cw = comp(coord, t_f, 3);
        if (s.dim == 2) {
            if (project) {
                const uint32_t c3 = b.r(OpCompositeConstruct, t_v3, {cx, cy, cw});
                res = b.r(OpImageSampleProjImplicitLod, t_v4, {simg, c3});
            } else {
                const uint32_t c2 = b.r(OpCompositeConstruct, t_v2, {cx, cy});
                if (explicit_lod || is_vs) {
                    res = b.r(OpImageSampleExplicitLod, t_v4, {simg, c2, 2u, explicit_lod ? cw : cf(0.0f)});
                } else if (bias) {
                    res = b.r(OpImageSampleImplicitLod, t_v4, {simg, c2, 1u, cw});
                } else {
                    res = b.r(OpImageSampleImplicitLod, t_v4, {simg, c2});
                }
            }
        } else {
            uint32_t c3 = b.r(OpCompositeConstruct, t_v3, {cx, cy, cz});
            if (project) {
                const uint32_t inv = b.r(OpFDiv, t_f, {cf(1.0f), cw});
                c3 = b.r(OpCompositeConstruct, t_v3, {b.r(OpFMul, t_f, {cx, inv}), b.r(OpFMul, t_f, {cy, inv}),
                                                      b.r(OpFMul, t_f, {cz, inv})});
            }
            if (explicit_lod || is_vs) {
                res = b.r(OpImageSampleExplicitLod, t_v4, {simg, c3, 2u, explicit_lod ? cw : cf(0.0f)});
            } else if (bias) {
                res = b.r(OpImageSampleImplicitLod, t_v4, {simg, c3, 1u, cw});
            } else {
                res = b.r(OpImageSampleImplicitLod, t_v4, {simg, c3});
            }
        }
        const uint32_t sw = (stok >> 16) & 0xFF;
        if (sw != 0xE4) res = shuffle4(res, t_v4, sw);
        return res;
    }

    // ---- comparisons -----------------------------------------------------------------------------
    uint16_t cmp_op(uint32_t code) {
        switch (code) {
            case 1: return OpFOrdGreaterThan;
            case 2: return OpFOrdEqual;
            case 3: return OpFOrdGreaterThanEqual;
            case 4: return OpFOrdLessThan;
            case 5: return OpFOrdNotEqual;
            case 6: return OpFOrdLessThanEqual;
            default: fail("bad comparison code"); return OpFOrdEqual;
        }
    }

    // ---- main loop -----------------------------------------------------------------------------------
    bool run(const uint32_t* t, size_t count) {
        if (count < 2) return fail("shader too short");
        const uint32_t ver = t[0];
        if ((ver >> 16) == 0xFFFE) is_vs = true;
        else if ((ver >> 16) == 0xFFFF) is_vs = false;
        else return fail("bad version token");
        major = (ver >> 8) & 0xFF;
        if (major != 3) return fail("only shader model 3 supported");
        out->is_vs = is_vs;
        setup_types();

        size_t pos = 1;
        bool ended = false;
        while (pos < count && err.empty()) {
            const uint32_t tok = t[pos];
            const uint32_t op = tok & 0xFFFF;
            if (op == 0xFFFF) { ended = true; break; }
            if (op == 0xFFFE) { pos += 1 + ((tok >> 16) & 0x7FFF); continue; }
            const uint32_t len = (tok >> 24) & 0xF;
            size_t p = pos + 1;
            const size_t end = pos + 1 + len;
            if (end > count) return fail("instruction runs past end");
            const bool predicated = (tok >> 28) & 1;
            uint32_t pred_tok = 0;
            size_t body_end = end;
            if (predicated && len > 0) { pred_tok = t[end - 1]; body_end = end - 1; }
            ++out->instruction_count;

            switch (op) {
                case D_NOP: break;
                case D_DCL: if (!do_dcl(t, p, body_end)) return false; break;
                case D_DEF: {
                    const Dst d = parse_dst(t, p, body_end);
                    if (p + 4 > body_end) return fail("truncated def");
                    float f[4];
                    std::memcpy(f, &t[p], 16);
                    defs[d.num] = cvec4(f[0], f[1], f[2], f[3]);
                    break;
                }
                case D_DEFB: {
                    const Dst d = parse_dst(t, p, body_end);
                    if (p >= body_end) return fail("truncated defb");
                    bdefs[d.num] = cb(t[p] != 0);
                    break;
                }
                case D_DEFI: break;  // integer constants only matter for loops
                case D_MOV: case D_MOVA: {
                    Dst d = parse_dst(t, p, body_end);
                    uint32_t v = src(t, p, body_end);
                    if (op == D_MOVA) v = ext1(t_v4, G_Floor, {fadd(v, cvec4_splat(0.5f))});
                    write_dst(d, v, pred_tok);
                    break;
                }
                case D_ADD: case D_SUB: case D_MUL: case D_MIN: case D_MAX: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = src(t, p, body_end);
                    const uint32_t c = src(t, p, body_end);
                    uint32_t v;
                    if (op == D_ADD) v = b.r(OpFAdd, t_v4, {a, c});
                    else if (op == D_SUB) v = b.r(OpFSub, t_v4, {a, c});
                    else if (op == D_MUL) v = b.r(OpFMul, t_v4, {a, c});
                    else if (op == D_MIN) v = ext1(t_v4, G_FMin, {a, c});
                    else v = ext1(t_v4, G_FMax, {a, c});
                    write_dst(d, v, pred_tok);
                    break;
                }
                case D_MAD: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = src(t, p, body_end);
                    const uint32_t c = src(t, p, body_end);
                    const uint32_t e = src(t, p, body_end);
                    write_dst(d, fadd(fmul(a, c), e), pred_tok);
                    break;
                }
                case D_LRP: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t s0 = src(t, p, body_end);
                    const uint32_t s1 = src(t, p, body_end);
                    const uint32_t s2 = src(t, p, body_end);
                    write_dst(d, ext1(t_v4, G_FMix, {s2, s1, s0}), pred_tok);
                    break;
                }
                case D_CMP: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t s0 = src(t, p, body_end);
                    const uint32_t s1 = src(t, p, body_end);
                    const uint32_t s2 = src(t, p, body_end);
                    const uint32_t c = b.r(OpFOrdGreaterThanEqual, t_bv4, {s0, cvec4_splat(0.0f)});
                    write_dst(d, b.r(OpSelect, t_v4, {c, s1, s2}), pred_tok);
                    break;
                }
                case D_SLT: case D_SGE: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = src(t, p, body_end);
                    const uint32_t c = src(t, p, body_end);
                    const uint32_t cond = b.r(op == D_SLT ? OpFOrdLessThan : OpFOrdGreaterThanEqual, t_bv4, {a, c});
                    write_dst(d, b.r(OpSelect, t_v4, {cond, cvec4_splat(1.0f), cvec4_splat(0.0f)}), pred_tok);
                    break;
                }
                case D_DP3: case D_DP4: {
                    Dst d = parse_dst(t, p, body_end);
                    uint32_t a = src(t, p, body_end);
                    uint32_t c = src(t, p, body_end);
                    uint32_t r;
                    if (op == D_DP3) {
                        a = b.r(OpVectorShuffle, t_v3, {a, a, 0, 1, 2});
                        c = b.r(OpVectorShuffle, t_v3, {c, c, 0, 1, 2});
                    }
                    r = b.r(OpDot, t_f, {a, c});
                    write_dst(d, splat(r), pred_tok);
                    break;
                }
                case D_DP2ADD: {
                    Dst d = parse_dst(t, p, body_end);
                    uint32_t a = src(t, p, body_end);
                    uint32_t c = src(t, p, body_end);
                    const uint32_t e = src(t, p, body_end);
                    a = b.r(OpVectorShuffle, t_v2, {a, a, 0, 1});
                    c = b.r(OpVectorShuffle, t_v2, {c, c, 0, 1});
                    const uint32_t r = b.r(OpFAdd, t_f, {b.r(OpDot, t_f, {a, c}), comp(e, t_f, 0)});
                    write_dst(d, splat(r), pred_tok);
                    break;
                }
                case D_RCP: case D_RSQ: case D_EXP: case D_LOG: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = comp(src(t, p, body_end), t_f, 0);
                    uint32_t r;
                    if (op == D_RCP) r = b.r(OpFDiv, t_f, {cf(1.0f), a});
                    else if (op == D_RSQ) {
                        const uint32_t safe = ext1(t_f, G_FMax, {ext1(t_f, G_FAbs, {a}), cf(1e-12f)});
                        r = ext1(t_f, G_InverseSqrt, {safe});
                    } else if (op == D_EXP) {
                        r = ext1(t_f, G_Exp2, {a});
                    } else {
                        // Clamp away from 0 to avoid log2(0) -> NaN UB on Adreno (matches D_POW below).
                        const uint32_t safe = ext1(t_f, G_FMax, {ext1(t_f, G_FAbs, {a}), cf(1e-6f)});
                        r = ext1(t_f, G_Log2, {safe});
                    }
                    write_dst(d, splat(r), pred_tok);
                    break;
                }
                case D_POW: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = comp(src(t, p, body_end), t_f, 0);
                    const uint32_t c = comp(src(t, p, body_end), t_f, 0);
                    const uint32_t base = ext1(t_f, G_FMax, {ext1(t_f, G_FAbs, {a}), cf(1e-6f)});
                    write_dst(d, splat(ext1(t_f, G_Pow, {base, c})), pred_tok);
                    break;
                }
                case D_FRC: case D_ABS: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = src(t, p, body_end);
                    write_dst(d, ext1(t_v4, op == D_FRC ? G_Fract : G_FAbs, {a}), pred_tok);
                    break;
                }
                case D_NRM: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = src(t, p, body_end);
                    const uint32_t a3 = b.r(OpVectorShuffle, t_v3, {a, a, 0, 1, 2});
                    const uint32_t len2 = b.r(OpDot, t_f, {a3, a3});
                    const uint32_t rs = ext1(t_f, G_InverseSqrt, {ext1(t_f, G_FMax, {len2, cf(1e-30f)})});
                    write_dst(d, fmul(a, splat(rs)), pred_tok);
                    break;
                }
                case D_SINCOS: {
                    Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = comp(src(t, p, body_end), t_f, 0);
                    const uint32_t c = ext1(t_f, G_Cos, {a});
                    const uint32_t s = ext1(t_f, G_Sin, {a});
                    write_dst(d, b.r(OpCompositeConstruct, t_v4, {c, s, cf(0.0f), cf(0.0f)}), pred_tok);
                    break;
                }
                case D_SETP: {
                    const Dst d = parse_dst(t, p, body_end);
                    const uint32_t a = src(t, p, body_end);
                    const uint32_t c = src(t, p, body_end);
                    const uint32_t cmp = b.r(cmp_op((tok >> 16) & 7), t_bv4, {a, c});
                    const uint32_t var = reg_var(R_PREDICATE, d.num);
                    uint32_t v = cmp;
                    if (d.mask != 0xF) {
                        const uint32_t old = b.r(OpLoad, t_bv4, {var});
                        uint32_t sel[4];
                        for (uint32_t k = 0; k < 4; ++k) sel[k] = (d.mask & (1u << k)) ? 4 + k : k;
                        v = b.r(OpVectorShuffle, t_bv4, {old, cmp, sel[0], sel[1], sel[2], sel[3]});
                    }
                    b.n(OpStore, {var, v});
                    break;
                }
                case D_TEXLD: case D_TEXLDL: {
                    Dst d{};
                    const uint32_t v = do_tex(tok, op == D_TEXLDL, t, p, body_end, d);
                    if (!err.empty()) return false;
                    write_dst(d, v, pred_tok);
                    break;
                }
                case D_TEXKILL: {
                    const Dst d = parse_dst(t, p, body_end);
                    const uint32_t v = read_raw(d.type, d.num, false, 0);
                    const uint32_t v3 = b.r(OpVectorShuffle, t_v3, {v, v, 0, 1, 2});
                    const uint32_t lt = b.r(OpFOrdLessThan, b.def(OpTypeVector, {t_bool, 3}),
                                            {v3, b.def(OpConstantComposite, {t_v3, cf(0.0f), cf(0.0f), cf(0.0f)})});
                    const uint32_t any = b.r(OpAny, t_bool, {lt});
                    const uint32_t kill = b.id(), merge = b.id();
                    b.n(OpSelectionMerge, {merge, 0});
                    b.n(OpBranchConditional, {any, kill, merge});
                    b.n(OpLabel, {kill});
                    b.n(OpKill, {});
                    b.n(OpLabel, {merge});
                    break;
                }
                case D_IF: case D_IFC: {
                    uint32_t cond;
                    if (op == D_IF) {
                        if (p >= body_end) return fail("truncated if");
                        const uint32_t st = t[p++];
                        const uint32_t type = ((st >> 28) & 7) | ((st >> 8) & 0x18);
                        const uint32_t num = st & 0x7FF;
                        const uint32_t cidx = (st >> 16) & 3;
                        if (type == R_CONSTBOOL) {
                            auto it = bdefs.find(num);
                            if (it != bdefs.end()) {
                                cond = it->second;
                            } else {
                                out->uses_bool_int = true;
                                const uint32_t u = b.r(OpLoad, t_uv4, {ubo_member_ptr(1, t_uv4, ci(static_cast<int32_t>(num)))});
                                cond = b.r(OpINotEqual, t_bool, {comp(u, t_u, 0), cu(0)});
                            }
                        } else if (type == R_PREDICATE) {
                            const uint32_t pv = b.r(OpLoad, t_bv4, {reg_var(R_PREDICATE, num)});
                            cond = comp(pv, t_bool, cidx);
                        } else {
                            return fail("if on unsupported register type");
                        }
                        if (((st >> 24) & 0xF) == 13) cond = b.r(OpLogicalNot, t_bool, {cond});
                    } else {
                        const uint32_t a = comp(src(t, p, body_end), t_f, 0);
                        const uint32_t c = comp(src(t, p, body_end), t_f, 0);
                        cond = b.r(cmp_op((tok >> 16) & 7), t_bool, {a, c});
                    }
                    IfFrame f{b.id(), b.id(), false};
                    const uint32_t then_label = b.id();
                    b.n(OpSelectionMerge, {f.merge_label, 0});
                    b.n(OpBranchConditional, {cond, then_label, f.else_label});
                    b.n(OpLabel, {then_label});
                    if_stack.push_back(f);
                    break;
                }
                case D_ELSE: {
                    if (if_stack.empty()) return fail("else without if");
                    IfFrame& f = if_stack.back();
                    b.n(OpBranch, {f.merge_label});
                    b.n(OpLabel, {f.else_label});
                    f.has_else = true;
                    break;
                }
                case D_ENDIF: {
                    if (if_stack.empty()) return fail("endif without if");
                    const IfFrame f = if_stack.back();
                    if_stack.pop_back();
                    b.n(OpBranch, {f.merge_label});
                    if (!f.has_else) {
                        b.n(OpLabel, {f.else_label});
                        b.n(OpBranch, {f.merge_label});
                    }
                    b.n(OpLabel, {f.merge_label});
                    break;
                }
                case D_RET: break;  // only a trailing ret is valid; handled by end of function
                default:
                    return fail("unsupported opcode " + std::to_string(op));
            }
            if (!err.empty()) return false;
            if (p > end) return fail("operand overrun in opcode " + std::to_string(op));
            pos = end;
        }
        if (!ended) return fail("missing end token");
        if (!if_stack.empty()) return fail("unterminated if");
        if (!err.empty()) return false;
        finish();
        return err.empty();
    }

    // ---- epilogue + module assembly ----------------------------------------------------------------------------
    void finish() {
        // Copy outputs to their real variables.
        // PS alpha test (D3DRS_ALPHAFUNC): kill when the comparison fails.
        if (!is_vs && opt.alpha_func >= 1 && opt.alpha_func <= 7 && (out->color_outputs & 1u)) {
            const uint32_t a = comp(load4(reg_var(R_COLOROUT, 0)), t_f, 3);
            const uint32_t ref = push_member(2);
            uint32_t pass;
            switch (opt.alpha_func) {
                case 1: pass = cb(false); break;
                case 2: pass = b.r(OpFOrdLessThan, t_bool, {a, ref}); break;
                case 3: pass = b.r(OpFOrdEqual, t_bool, {a, ref}); break;
                case 4: pass = b.r(OpFOrdLessThanEqual, t_bool, {a, ref}); break;
                case 5: pass = b.r(OpFOrdGreaterThan, t_bool, {a, ref}); break;
                case 6: pass = b.r(OpFOrdNotEqual, t_bool, {a, ref}); break;
                default: pass = b.r(OpFOrdGreaterThanEqual, t_bool, {a, ref}); break;
            }
            const uint32_t kill = b.id(), merge = b.id();
            b.n(OpSelectionMerge, {merge, 0});
            b.n(OpBranchConditional, {pass, merge, kill});
            b.n(OpLabel, {kill});
            b.n(OpKill, {});
            b.n(OpLabel, {merge});
        }
        for (const OutVar& o : out_vars) {
            auto it = regs.find(o.reg_key);
            if (it == regs.end()) continue;
            uint32_t v = load4(it->second);
            if (o.is_pos) {  // D3D9 half-pixel offset: x -= w/width, y += w/height
                const uint32_t x = comp(v, t_f, 0), y = comp(v, t_f, 1), z = comp(v, t_f, 2), w = comp(v, t_f, 3);
                const uint32_t nx = b.r(OpFSub, t_f, {x, b.r(OpFMul, t_f, {w, push_member(0)})});
                const uint32_t ny = b.r(OpFAdd, t_f, {y, b.r(OpFMul, t_f, {w, push_member(1)})});
                v = b.r(OpCompositeConstruct, t_v4, {nx, ny, z, w});
            }
            b.n(OpStore, {o.var, v});
        }
        for (uint32_t i = 0; i < 4; ++i) {
            if (!(out->color_outputs & (1u << i))) continue;
            const uint32_t v = b.id();
            Builder::put(b.types, OpVariable, {ptr(SC_Output, t_v4), v, SC_Output});
            Builder::put(b.annot, OpDecorate, {v, DEC_Location, i});
            interface_ids.push_back(v);
            b.n(OpStore, {v, load4(reg_var(R_COLOROUT, i))});
        }
        if (out->writes_depth) {
            depth_out_var = b.id();
            Builder::put(b.types, OpVariable, {ptr(SC_Output, t_f), depth_out_var, SC_Output});
            Builder::put(b.annot, OpDecorate, {depth_out_var, DEC_BuiltIn, BI_FragDepth});
            interface_ids.push_back(depth_out_var);
            b.n(OpStore, {depth_out_var, comp(load4(reg_var(R_DEPTHOUT, 0)), t_f, 0)});
        }
        b.n(OpReturn, {});

        const uint32_t fn = b.id(), fn_type = b.def(OpTypeFunction, {t_void}), entry_label = b.id();
        std::vector<uint32_t> m;
        m.push_back(0x07230203u);
        m.push_back(0x00010000u);
        m.push_back(0u);
        m.push_back(0u);  // bound, patched below
        m.push_back(0u);
        Builder::put(m, OpCapability, {1});
        m.insert(m.end(), b.ext.begin(), b.ext.end());
        Builder::put(m, OpMemoryModel, {0, 1});
        std::vector<uint32_t> ep{is_vs ? 0u : 4u, fn, 0x6e69616du, 0u};  // "main"
        ep.insert(ep.end(), interface_ids.begin(), interface_ids.end());
        Builder::put_v(m, OpEntryPoint, ep);
        if (!is_vs) {
            Builder::put(m, OpExecutionMode, {fn, EM_OriginUpperLeft});
            if (out->writes_depth) Builder::put(m, OpExecutionMode, {fn, EM_DepthReplacing});
        }
        m.insert(m.end(), b.annot.begin(), b.annot.end());
        m.insert(m.end(), b.types.begin(), b.types.end());
        Builder::put(m, OpFunction, {t_void, fn, 0, fn_type});
        Builder::put(m, OpLabel, {entry_label});
        m.insert(m.end(), b.locals.begin(), b.locals.end());
        m.insert(m.end(), b.body.begin(), b.body.end());
        Builder::put(m, OpFunctionEnd, {});
        m[3] = b.next_id;
        out->spirv = std::move(m);
    }
};

}  // namespace

uint32_t io_location(uint32_t usage, uint32_t index) noexcept {
    switch (usage) {
        case kTexCoord:
            if (index < 10) return index;                     // 0..9
            return 16 + std::min<uint32_t>(index - 10, 5u);   // 16..21
        case kColor:
            if (index < 2) return 10 + index;                 // 10..11
            return 22 + std::min<uint32_t>(index - 2, 1u);    // 22..23
        case kFog: return 12;
        case kNormal: return 13;
        case kTangent: return 14;
        case kBinormal: return 15;
        case kPSize: return 24;
        default: return 25 + ((usage + index) & 3u);          // 25..28
    }
}

bool translate(const uint32_t* tokens, size_t token_count, Result& out, const Options& opt) {
    out = Result{};
    Translator tr;
    tr.out = &out;
    tr.opt = opt;
    const bool ok = tr.run(tokens, token_count);
    out.ok = ok;
    if (!ok) {
        out.error = tr.err.empty() ? "translation failed" : tr.err;
        out.spirv.clear();
    }
    return ok;
}

}  // namespace sm3
