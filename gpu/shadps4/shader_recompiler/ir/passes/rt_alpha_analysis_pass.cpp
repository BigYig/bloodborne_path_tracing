// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: what decides a pixel shader's discard, for RT shadow rays through alpha-tested
// surfaces (leaf cards, grass, fences; docs/RT_SHADOWS.md, "Foliage"). Recognises
//   discard if threshold > tex.a * factor (+ terms without the texture, e.g. screen dither)
// where tex is sampled at (input.c * scale + offset) per coordinate and factor is an
// interpolated input (vertex alpha). Fills Info::rt_alpha; everything else leaves it invalid.
// RtAlbedoAnalysisPass reads the G-buffer albedo the same way (Info::rt_albedo, rt_program).

#include <bit>
#include <cstdio>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "shader_recompiler/ir/program.h"

namespace Shader::Optimization {

namespace {

using AlphaTest = InfoPersistent::RtAlphaTest;
constexpr int MaxDepth = 24;

/// The value behind bit casts between f32 and u32.
IR::Value Strip(IR::Value value) {
    while (const auto* inst = value.TryInst()) {
        const auto op = inst->GetOpcode();
        if (op != IR::Opcode::BitCastF32U32 && op != IR::Opcode::BitCastU32F32) {
            break;
        }
        value = inst->Arg(0);
    }
    return value;
}

/// A constant: an immediate or a constant-buffer dword at an immediate offset.
std::optional<AlphaTest::Term> Constant(IR::Value value) {
    value = Strip(value);
    if (value.IsImmediate()) {
        if (value.Type() == IR::Type::F32) {
            return AlphaTest::Term{AlphaTest::None, 0, value.F32()};
        }
        if (value.Type() == IR::Type::U32) {
            return AlphaTest::Term{AlphaTest::None, 0, std::bit_cast<float>(value.U32())};
        }
        return std::nullopt;
    }
    const auto* inst = value.Inst();
    if (inst->GetOpcode() != IR::Opcode::ReadConstBuffer || !inst->Arg(0).IsImmediate() ||
        !inst->Arg(1).IsImmediate()) {
        return std::nullopt;
    }
    const u32 buffer = inst->Arg(0).U32(), dword = inst->Arg(1).U32();
    if (buffer >= AlphaTest::None || dword > 0xffff) {
        return std::nullopt;
    }
    return AlphaTest::Term{u8(buffer), u16(dword), 0.0f};
}

/// An interpolated input component: an expression of attribute loads of one (param, component)
/// and barycentrics only (the per-vertex interpolation the frontend emits), or one load.
std::optional<std::pair<u8, u8>> Interpolated(const IR::Value& value, int depth = 0) {
    std::optional<std::pair<u8, u8>> found;
    bool ok = true;
    const auto visit = [&](auto&& self, const IR::Value& v, int d) -> void {
        if (!ok || d > MaxDepth) {
            ok = false;
            return;
        }
        const auto* inst = Strip(v).TryInst();
        if (!inst) {
            ok = false;
            return;
        }
        switch (inst->GetOpcode()) {
        case IR::Opcode::GetAttribute: {
            const auto attribute = inst->Arg(0).Attribute();
            if (IR::IsBarycentricCoord(attribute)) {
                return;
            }
            if (!IR::IsParam(attribute)) {
                ok = false;
                return;
            }
            const std::pair<u8, u8> which{u8(u32(attribute) - u32(IR::Attribute::Param0)),
                                          u8(inst->Arg(1).U32())};
            if (found && *found != which) {
                ok = false;
            }
            found = which;
            return;
        }
        case IR::Opcode::FPFma32:
        case IR::Opcode::FPSub32:
        case IR::Opcode::FPAdd32:
        case IR::Opcode::FPMul32:
            for (size_t i = 0; i < inst->NumArgs(); ++i) {
                self(self, inst->Arg(i), d + 1);
            }
            return;
        default:
            ok = false;
        }
    };
    visit(visit, value, depth);
    return ok ? found : std::nullopt;
}

/// coordinate = input.c * scale + offset (each optional), else nothing.
std::optional<AlphaTest::Coord> Affine(const IR::Value& value) {
    if (const auto input = Interpolated(value)) {
        return AlphaTest::Coord{input->first, input->second};
    }
    const auto* inst = Strip(value).TryInst();
    if (!inst) {
        return std::nullopt;
    }
    const auto op = inst->GetOpcode();
    if (op == IR::Opcode::FPMul32) {
        for (int side = 0; side < 2; ++side) {
            const auto scale = Constant(inst->Arg(side));
            auto rest = scale ? Affine(inst->Arg(1 - side)) : std::nullopt;
            if (rest && rest->scale.buffer == AlphaTest::None && rest->scale.value == 1.0f &&
                rest->offset.buffer == AlphaTest::None && rest->offset.value == 0.0f) {
                rest->scale = *scale;
                return rest;
            }
        }
        return std::nullopt;
    }
    if (op == IR::Opcode::FPAdd32) {
        for (int side = 0; side < 2; ++side) {
            const auto offset = Constant(inst->Arg(side));
            auto rest = offset ? Affine(inst->Arg(1 - side)) : std::nullopt;
            if (rest && rest->offset.buffer == AlphaTest::None && rest->offset.value == 0.0f) {
                rest->offset = *offset;
                return rest;
            }
        }
        return std::nullopt;
    }
    if (op == IR::Opcode::FPFma32) { // a * b + c
        const auto offset = Constant(inst->Arg(2));
        for (int side = 0; side < 2 && offset; ++side) {
            const auto scale = Constant(inst->Arg(side));
            const auto input = scale ? Interpolated(inst->Arg(1 - side)) : std::nullopt;
            if (input) {
                return AlphaTest::Coord{input->first, input->second, *scale, *offset};
            }
        }
    }
    return std::nullopt;
}

bool IsSample(IR::Opcode op) {
    return op == IR::Opcode::ImageSampleImplicitLod || op == IR::Opcode::ImageSampleExplicitLod;
}

bool IsCompare(IR::Opcode op) {
    switch (op) {
    case IR::Opcode::FPOrdGreaterThan32:
    case IR::Opcode::FPOrdGreaterThanEqual32:
    case IR::Opcode::FPOrdLessThan32:
    case IR::Opcode::FPOrdLessThanEqual32:
    case IR::Opcode::FPUnordGreaterThan32:
    case IR::Opcode::FPUnordGreaterThanEqual32:
    case IR::Opcode::FPUnordLessThan32:
    case IR::Opcode::FPUnordLessThanEqual32:
        return true;
    default:
        return false;
    }
}

/// Instructions `value` depends on, not looking into image samples.
void Slice(const IR::Value& value, std::unordered_set<const IR::Inst*>& out, int depth = 0) {
    const auto* inst = value.TryInst();
    if (!inst || depth > 4 * MaxDepth || !out.insert(inst).second || IsSample(inst->GetOpcode())) {
        return;
    }
    for (size_t i = 0; i < inst->NumArgs(); ++i) {
        Slice(inst->Arg(i), out, depth + 1);
    }
}

/// The alpha test behind one discard condition, or why not.
AlphaTest Analyze(const IR::Value& condition, const char*& why) {
    std::unordered_set<const IR::Inst*> slice;
    Slice(condition, slice);
    // The material sample: its alpha feeds the condition and its coordinates are affine in
    // interpolated inputs (screen-space dither samples divide by w and do not qualify).
    AlphaTest test{};
    const IR::Inst* alpha = nullptr;
    for (const auto* inst : slice) {
        if (inst->GetOpcode() != IR::Opcode::CompositeExtractF32x4 ||
            !inst->Arg(1).IsImmediate() || inst->Arg(1).U32() != 3) {
            continue;
        }
        const auto* sample = inst->Arg(0).TryInst();
        if (!sample || !IsSample(sample->GetOpcode()) || !sample->Arg(0).IsImmediate()) {
            continue;
        }
        const auto* coords = sample->Arg(1).TryInst();
        if (!coords || coords->GetOpcode() != IR::Opcode::CompositeConstructF32x2) {
            continue;
        }
        const auto u = Affine(coords->Arg(0)), v = Affine(coords->Arg(1));
        if (!u || !v) {
            continue;
        }
        if (alpha) {
            why = "two textures' alpha";
            return {};
        }
        alpha = inst;
        const u32 handle = sample->Arg(0).U32();
        test.image = u8(handle & 0xffff);
        test.sampler = u8((handle >> 16) & 0xffff);
        test.uv = {*u, *v};
    }
    if (!alpha) {
        why = "no texture alpha with affine coordinates";
        return {};
    }
    // The factor: alpha * interpolated input.
    for (const auto* inst : slice) {
        if (inst->GetOpcode() != IR::Opcode::FPMul32) {
            continue;
        }
        for (int side = 0; side < 2; ++side) {
            if (Strip(inst->Arg(side)).TryInst() != alpha) {
                continue;
            }
            if (const auto factor = Interpolated(inst->Arg(1 - side))) {
                test.factor_param = factor->first;
                test.factor_comp = factor->second;
            }
        }
    }
    // The threshold: a comparison of a constant with an expression of the alpha.
    for (const auto* inst : slice) {
        if (!IsCompare(inst->GetOpcode())) {
            continue;
        }
        for (int side = 0; side < 2; ++side) {
            const auto threshold = Constant(inst->Arg(side));
            if (!threshold) {
                continue;
            }
            std::unordered_set<const IR::Inst*> other;
            Slice(inst->Arg(1 - side), other);
            if (other.contains(alpha)) {
                test.threshold = *threshold;
            }
        }
    }
    test.valid = true;
    return test;
}

using Albedo = InfoPersistent::RtAlbedo;

/// Which arm of a Phi a pixel that was not discarded takes. In alpha-tested shaders the exports
/// sit under ifs built from the discard condition alone, left over by the structurizer
/// (if (!discard) { ...; if (!discard && !(!discard && !discard)) { dead } }). With the discard
/// condition false they are constants.
struct Paths {
    struct If {
        IR::Value cond;
        std::unordered_set<const IR::Block*> body;
    };
    std::unordered_map<const IR::Block*, If> by_header; ///< by the block the if follows
    std::unordered_set<const IR::Inst*> discards;      ///< DiscardCond conditions: false here

    explicit Paths(const IR::Program& program) {
        for (const IR::Block* block : program.blocks) {
            for (const IR::Inst& inst : block->Instructions()) {
                if (inst.GetOpcode() == IR::Opcode::DiscardCond) {
                    if (const auto* cond = inst.Arg(0).TryInst()) {
                        discards.insert(cond);
                    }
                }
            }
        }
        using Type = IR::AbstractSyntaxNode::Type;
        const IR::Block* current = nullptr;
        std::vector<const IR::Block*> open; // headers of the ifs around `current`
        for (const auto& node : program.syntax_list) {
            if (node.type == Type::Block) {
                current = node.data.block;
                for (const auto* header : open) {
                    by_header[header].body.insert(current);
                }
            } else if (node.type == Type::If) {
                by_header[current].cond = node.data.if_node.cond;
                open.push_back(current);
            } else if (node.type == Type::EndIf && !open.empty()) {
                open.pop_back();
            }
        }
    }

    std::optional<bool> Eval(const IR::Value& value, int depth = 0) const {
        if (value.IsImmediate()) {
            return value.U1();
        }
        const auto* inst = value.TryInst();
        if (!inst || depth > MaxDepth) {
            return std::nullopt;
        }
        if (discards.contains(inst)) {
            return false;
        }
        switch (inst->GetOpcode()) {
        case IR::Opcode::GetAttributeU1:
            // Rays see the side the camera usually does (capes: the outside's texture).
            if (inst->Arg(0).Attribute() == IR::Attribute::IsFrontFace) {
                return true;
            }
            return std::nullopt;
        case IR::Opcode::IEqual32:
        case IR::Opcode::INotEqual32: {
            const auto a = EvalInt(inst->Arg(0), depth + 1), b = EvalInt(inst->Arg(1), depth + 1);
            if (!a || !b) {
                return std::nullopt;
            }
            return (*a == *b) == (inst->GetOpcode() == IR::Opcode::IEqual32);
        }
        case IR::Opcode::ConditionRef:
            return Eval(inst->Arg(0), depth + 1);
        case IR::Opcode::LogicalNot:
            if (const auto a = Eval(inst->Arg(0), depth + 1)) {
                return !*a;
            }
            return std::nullopt;
        case IR::Opcode::LogicalAnd:
        case IR::Opcode::LogicalOr: {
            // A false operand decides an and, a true one an or.
            const bool is_and = inst->GetOpcode() == IR::Opcode::LogicalAnd;
            const auto a = Eval(inst->Arg(0), depth + 1), b = Eval(inst->Arg(1), depth + 1);
            if ((a && *a != is_and) || (b && *b != is_and)) {
                return !is_and;
            }
            if (a && b) {
                return is_and;
            }
            return std::nullopt;
        }
        default:
            return std::nullopt;
        }
    }

    std::optional<u32> EvalInt(const IR::Value& value, int depth) const {
        if (value.IsImmediate()) {
            return value.Type() == IR::Type::U32 ? std::optional<u32>(value.U32()) : std::nullopt;
        }
        const auto* inst = value.TryInst();
        if (!inst || depth > MaxDepth || inst->GetOpcode() != IR::Opcode::SelectU32) {
            return std::nullopt;
        }
        const auto taken = Eval(inst->Arg(0), depth + 1);
        if (!taken) {
            return std::nullopt;
        }
        return EvalInt(inst->Arg(*taken ? 1 : 2), depth + 1);
    }

    /// The Phi's value for a surviving pixel, when it joins an if whose condition is known.
    std::optional<IR::Value> Arm(const IR::Inst& phi) const {
        if (phi.NumArgs() != 2) {
            return std::nullopt;
        }
        for (size_t side = 0; side < 2; ++side) {
            const auto it = by_header.find(phi.PhiBlock(side));
            if (it == by_header.end() || !it->second.body.contains(phi.PhiBlock(1 - side))) {
                continue;
            }
            const auto taken = Eval(it->second.cond);
            if (!taken) {
                return std::nullopt;
            }
            return phi.Arg(*taken ? 1 - side : side);
        }
        return std::nullopt;
    }
};

/// The factors of one exported albedo channel: a product of one texture channel, at most one
/// constant and at most one interpolated input (clamps looked through). A layer blended over the
/// texture with a constant weight, weight * (layer - texture) + texture, is left out (`overlay`).
struct Factors {
    const IR::Inst* extract = nullptr; ///< CompositeExtractF32x4 of an image sample
    std::optional<AlphaTest::Term> constant;
    std::optional<std::pair<u8, u8>> interpolated;
    std::optional<AlphaTest::Term> overlay;
    const IR::Inst* overlay_extract = nullptr; ///< the layer's channel, if its form is understood
    const Paths* paths = nullptr;              ///< Phis looked through (alpha-tested shaders)
};

/// The layer of lerp(base, layer.a * base + layer.c, weight), from the blend's difference
/// (layer.a * base + layer.c) - base: layer.c's CompositeExtractF32x4, else null.
const IR::Inst* OverlayLayer(const IR::Value& difference, const IR::Inst* base) {
    const auto extract_of = [](const IR::Value& v) -> const IR::Inst* {
        const auto* inst = Strip(v).TryInst();
        if (!inst || inst->GetOpcode() != IR::Opcode::CompositeExtractF32x4 ||
            !inst->Arg(1).IsImmediate()) {
            return nullptr;
        }
        const auto* sample = inst->Arg(0).TryInst();
        return sample && IsSample(sample->GetOpcode()) ? inst : nullptr;
    };
    const auto* sub = Strip(difference).TryInst();
    if (!sub || sub->GetOpcode() != IR::Opcode::FPSub32 || Strip(sub->Arg(1)).TryInst() != base) {
        return nullptr;
    }
    const auto* add = Strip(sub->Arg(0)).TryInst();
    if (!add || add->GetOpcode() != IR::Opcode::FPAdd32) {
        return nullptr;
    }
    for (int side = 0; side < 2; ++side) {
        const auto* mul = Strip(add->Arg(side)).TryInst();
        const auto* layer = extract_of(add->Arg(1 - side));
        if (!mul || mul->GetOpcode() != IR::Opcode::FPMul32 || !layer ||
            layer->Arg(0).Inst() == base->Arg(0).Inst() ||
            layer->Arg(1).U32() != base->Arg(1).U32()) {
            continue;
        }
        for (int m = 0; m < 2; ++m) {
            const auto* alpha = extract_of(mul->Arg(m));
            if (Strip(mul->Arg(1 - m)).TryInst() == base && alpha && alpha->Arg(1).U32() == 3 &&
                alpha->Arg(0).Inst() == layer->Arg(0).Inst()) {
                return layer;
            }
        }
    }
    return nullptr;
}

bool Collect(const IR::Value& value, Factors& f, std::string& why, int depth = 0) {
    if (depth > MaxDepth) {
        why = "too deep";
        return false;
    }
    if (const auto c = Constant(value)) {
        if (c->buffer == AlphaTest::None && c->value == 1.0f) {
            return true;
        }
        if (f.constant) {
            why = "two constants";
            return false;
        }
        f.constant = c;
        return true;
    }
    const auto* inst = Strip(value).TryInst();
    if (!inst) {
        why = "not an instruction";
        return false;
    }
    switch (inst->GetOpcode()) {
    case IR::Opcode::Phi:
        if (f.paths) {
            if (const auto arm = f.paths->Arm(*inst)) {
                return Collect(*arm, f, why, depth + 1);
            }
        }
        break;
    case IR::Opcode::FPMul32:
        return Collect(inst->Arg(0), f, why, depth + 1) && Collect(inst->Arg(1), f, why, depth + 1);
    case IR::Opcode::FPSaturate32:
    case IR::Opcode::FPClamp32:
        return Collect(inst->Arg(0), f, why, depth + 1);
    case IR::Opcode::FPAdd32:
        // base + weight * (... base ...): a layer blended over the base texture, as in the
        // character shader e21e283a (cb[24] * (overlay.a * base + overlay - base) + base). The
        // base is kept.
        for (int side = 0; side < 2 && !f.overlay; ++side) {
            const auto* blend = Strip(inst->Arg(1 - side)).TryInst();
            if (!blend || blend->GetOpcode() != IR::Opcode::FPMul32) {
                continue;
            }
            for (int k = 0; k < 2; ++k) {
                const auto weight = Constant(blend->Arg(k));
                Factors base = f;
                std::string base_why;
                if (!weight || !Collect(inst->Arg(side), base, base_why, depth + 1) ||
                    !base.extract) {
                    continue;
                }
                std::unordered_set<const IR::Inst*> slice;
                Slice(blend->Arg(1 - k), slice);
                if (slice.contains(base.extract)) {
                    f = base;
                    f.overlay = weight;
                    f.overlay_extract = OverlayLayer(blend->Arg(1 - k), base.extract);
                    return true;
                }
            }
        }
        break;
    case IR::Opcode::CompositeExtractF32x4: {
        const auto* sample = inst->Arg(0).TryInst();
        if (sample && IsSample(sample->GetOpcode()) && inst->Arg(1).IsImmediate()) {
            if (f.extract) {
                why = "two texture channels";
                return false;
            }
            f.extract = inst;
            return true;
        }
        break;
    }
    default:
        break;
    }
    if (const auto input = Interpolated(value)) {
        if (f.interpolated) {
            why = "two interpolated inputs";
            return false;
        }
        f.interpolated = input;
        return true;
    }
    why = std::string(IR::NameOf(inst->GetOpcode()));
    return false;
}

/// The albedo behind MRT 2's rgb exports, or why not.
Albedo AnalyzeAlbedo(const std::array<const IR::Inst*, 3>& exports, const Paths& paths,
                     std::string& why) {
    static const char names[] = "rgb";
    std::array<Factors, 3> f{};
    for (int c = 0; c < 3; ++c) {
        f[c].paths = &paths;
        if (!exports[c]) {
            why = std::string("no ") + names[c] + " export";
            return {};
        }
        std::string reason;
        if (!Collect(exports[c]->Arg(1), f[c], reason)) {
            why = std::string(1, names[c]) + ": " + reason;
            return {};
        }
        if (!f[c].extract) {
            why = std::string(1, names[c]) + ": no texture";
            return {};
        }
    }
    const auto* sample = f[0].extract->Arg(0).Inst();
    for (int c = 1; c < 3; ++c) {
        if (f[c].extract->Arg(0).Inst() != sample) {
            why = "channels from different samples";
            return {};
        }
        if (f[c].interpolated.has_value() != f[0].interpolated.has_value() ||
            (f[c].interpolated && f[c].interpolated->first != f[0].interpolated->first)) {
            why = "channels with different interpolated factors";
            return {};
        }
    }
    if (!sample->Arg(0).IsImmediate()) {
        why = "texture handle not immediate";
        return {};
    }
    const auto* coords = sample->Arg(1).TryInst();
    if (!coords || coords->GetOpcode() != IR::Opcode::CompositeConstructF32x2) {
        why = "coordinates not 2D";
        return {};
    }
    const auto u = Affine(coords->Arg(0)), v = Affine(coords->Arg(1));
    if (!u || !v) {
        why = "coordinates not affine in an input";
        return {};
    }
    Albedo albedo{};
    const u32 handle = sample->Arg(0).U32();
    albedo.image = u8(handle & 0xffff);
    albedo.sampler = u8((handle >> 16) & 0xffff);
    albedo.uv = {*u, *v};
    for (int c = 0; c < 3; ++c) {
        albedo.channel[c] = u8(f[c].extract->Arg(1).U32());
        if (f[c].constant) {
            albedo.tint[c] = *f[c].constant;
        }
        if (f[c].interpolated) {
            albedo.factor_param = f[c].interpolated->first;
            albedo.factor_comp[c] = f[c].interpolated->second;
        }
        if (f[c].overlay) {
            albedo.overlay = *f[c].overlay;
        }
    }
    // The layer: one sample for all three channels, in order, at affine coordinates.
    const IR::Inst* layer = f[0].overlay_extract ? f[0].overlay_extract->Arg(0).TryInst() : nullptr;
    for (int c = 0; c < 3 && layer; ++c) {
        if (!f[c].overlay_extract || f[c].overlay_extract->Arg(0).TryInst() != layer ||
            f[c].overlay_extract->Arg(1).U32() != u32(c)) {
            layer = nullptr;
        }
    }
    if (layer && layer->Arg(0).IsImmediate()) {
        const auto* layer_coords = layer->Arg(1).TryInst();
        if (layer_coords && layer_coords->GetOpcode() == IR::Opcode::CompositeConstructF32x2) {
            const auto lu = Affine(layer_coords->Arg(0)), lv = Affine(layer_coords->Arg(1));
            if (lu && lv) {
                const u32 layer_handle = layer->Arg(0).U32();
                albedo.overlay_image = u8(layer_handle & 0xffff);
                albedo.overlay_sampler = u8((layer_handle >> 16) & 0xffff);
                albedo.overlay_uv = {*lu, *lv};
            }
        }
    }
    albedo.valid = true;
    return albedo;
}

using Program = InfoPersistent::RtAlbedoProgram;

/// MRT 2's rgb as a Program (where AnalyzeAlbedo does not reproduce it): constants, interpolated
/// inputs (four at most), samples (three textures at most) and arithmetic; Phis through Paths.
class ProgramBuilder {
public:
    ProgramBuilder(Program& program, const Paths& paths) : p{program}, paths{paths} {}

    bool Build(const std::array<const IR::Inst*, 3>& exports, std::string& why) {
        for (int c = 0; c < 3; ++c) {
            const auto reg = exports[c] ? Value(exports[c]->Arg(1), 0) : std::nullopt;
            if (!reg) {
                why = std::string(1, "rgb"[c]) + ": " + (exports[c] ? reason : "no export");
                return false;
            }
            p.outputs[c] = *reg;
        }
        p.valid = true;
        return true;
    }

private:
    std::optional<u8> Emit(Program::Op op) {
        if (p.count >= Program::MaxOps) {
            reason = "too many ops";
            return std::nullopt;
        }
        p.ops[p.count] = op;
        return p.count++;
    }

    std::optional<u8> Value(const IR::Value& value, int depth) {
        if (depth > 4 * MaxDepth) {
            reason = "too deep";
            return std::nullopt;
        }
        const auto* inst = Strip(value).TryInst();
        if (inst) {
            if (const auto it = memo.find(inst); it != memo.end()) {
                return it->second;
            }
        }
        std::optional<u8> reg;
        if (const auto c = Constant(value)) {
            reg = Emit({Program::Const, 0, 0, 0, *c});
        } else if (!inst) {
            reason = "not an instruction";
            return std::nullopt;
        } else {
            reg = Compute(*inst, value, depth);
        }
        if (reg && inst) {
            memo[inst] = *reg;
        }
        return reg;
    }

    std::optional<u8> Compute(const IR::Inst& inst, const IR::Value& value, int depth) {
        const auto op = inst.GetOpcode();
        if (op == IR::Opcode::Phi) {
            const auto arm = paths.Arm(inst);
            if (!arm) {
                reason = "Phi";
                return std::nullopt;
            }
            return Value(*arm, depth + 1);
        }
        if (op == IR::Opcode::CompositeExtractF32x4) {
            const auto* sample = inst.Arg(0).TryInst();
            if (!sample || !IsSample(sample->GetOpcode()) || !inst.Arg(1).IsImmediate()) {
                reason = "extract of other than a sample";
                return std::nullopt;
            }
            const auto slot = Sample(*sample, depth);
            if (!slot) {
                return std::nullopt;
            }
            return Emit({Program::Channel, *slot, u8(inst.Arg(1).U32() & 3)});
        }
        if (const auto input = Interpolated(value)) {
            const auto slot = Param(input->first);
            if (!slot) {
                return std::nullopt;
            }
            return Emit({Program::Attr, u8(*slot * 4 + (input->second & 3))});
        }
        const auto args = [&](Program::Code code, size_t n) -> std::optional<u8> {
            std::array<u8, 3> regs{};
            for (size_t i = 0; i < n; ++i) {
                const auto reg = Value(inst.Arg(i), depth + 1);
                if (!reg) {
                    return std::nullopt;
                }
                regs[i] = *reg;
            }
            return Emit({code, regs[0], regs[1], regs[2]});
        };
        switch (op) {
        case IR::Opcode::FPAdd32:
            return args(Program::Add, 2);
        case IR::Opcode::FPSub32:
            return args(Program::Sub, 2);
        case IR::Opcode::FPMul32:
            return args(Program::Mul, 2);
        case IR::Opcode::FPMin32:
            return args(Program::Min, 2);
        case IR::Opcode::FPMax32:
            return args(Program::Max, 2);
        case IR::Opcode::FPFma32:
            return args(Program::Fma, 3);
        case IR::Opcode::FPClamp32:
            return args(Program::Clamp, 3);
        case IR::Opcode::FPNeg32:
            return args(Program::Neg, 1);
        case IR::Opcode::FPSqrt:
            return args(Program::Sqrt, 1);
        case IR::Opcode::FPSaturate32:
            return args(Program::Saturate, 1);
        case IR::Opcode::FPAbs32:
            return args(Program::Abs, 1);
        case IR::Opcode::FPRecip32:
            return args(Program::Recip, 1);
        case IR::Opcode::FPLog2:
            return args(Program::Log2, 1);
        case IR::Opcode::FPExp2:
            return args(Program::Exp2, 1);
        case IR::Opcode::FPFloor32:
            return args(Program::Floor, 1);
        case IR::Opcode::FPFract32:
            return args(Program::Fract, 1);
        case IR::Opcode::SelectF32: {
            // GCN's legacy multiply (0 * anything = 0): (a == 0 || b == 0) ? 0 : a * b. With
            // finite inputs that is the plain multiply.
            if (LegacyMultiply(inst)) {
                return Value(inst.Arg(2), depth + 1);
            }
            if (const auto taken = paths.Eval(inst.Arg(0))) {
                return Value(inst.Arg(*taken ? 1 : 2), depth + 1);
            }
            const auto cond = Condition(inst.Arg(0), depth + 1);
            const auto a = cond ? Value(inst.Arg(1), depth + 1) : std::nullopt;
            const auto b = a ? Value(inst.Arg(2), depth + 1) : std::nullopt;
            if (!b) {
                return std::nullopt;
            }
            return Emit({Program::Select, *cond, *a, *b});
        }
        default:
            reason = std::string(IR::NameOf(op));
            return std::nullopt;
        }
    }

    /// `select` is the legacy multiply pattern (its third argument the multiply).
    static bool LegacyMultiply(const IR::Inst& select) {
        const auto zero = Constant(select.Arg(1));
        const auto* mul = Strip(select.Arg(2)).TryInst();
        const auto* either = Strip(select.Arg(0)).TryInst();
        if (!zero || zero->buffer != AlphaTest::None || zero->value != 0.0f || !mul ||
            mul->GetOpcode() != IR::Opcode::FPMul32 || !either ||
            either->GetOpcode() != IR::Opcode::LogicalOr) {
            return false;
        }
        for (int side = 0; side < 2; ++side) {
            const auto* eq = Strip(either->Arg(side)).TryInst();
            if (!eq || eq->GetOpcode() != IR::Opcode::FPOrdEqual32) {
                return false;
            }
            const auto rhs = Constant(eq->Arg(1));
            if (!rhs || rhs->buffer != AlphaTest::None || rhs->value != 0.0f) {
                return false;
            }
            const auto* operand = Strip(eq->Arg(0)).TryInst();
            if (operand != Strip(mul->Arg(0)).TryInst() &&
                operand != Strip(mul->Arg(1)).TryInst()) {
                return false;
            }
        }
        return true;
    }

    /// A condition as a register holding 1 or 0: float comparisons (unordered ones as
    /// ordered), not / and / or of them, and conditions Paths knows.
    std::optional<u8> Condition(const IR::Value& value, int depth) {
        if (depth > 4 * MaxDepth) {
            reason = "too deep";
            return std::nullopt;
        }
        if (const auto known = paths.Eval(value)) {
            return Emit({Program::Const, 0, 0, 0, {AlphaTest::None, 0, *known ? 1.0f : 0.0f}});
        }
        const auto* inst = value.TryInst();
        if (!inst) {
            reason = "condition not an instruction";
            return std::nullopt;
        }
        if (const auto it = memo.find(inst); it != memo.end()) {
            return it->second;
        }
        const auto compare = [&](Program::Code code, bool swap) -> std::optional<u8> {
            const auto a = Value(inst->Arg(swap ? 1 : 0), depth + 1);
            const auto b = a ? Value(inst->Arg(swap ? 0 : 1), depth + 1) : std::nullopt;
            if (!b) {
                return std::nullopt;
            }
            return Emit({code, *a, *b});
        };
        const auto logical = [&](Program::Code code) -> std::optional<u8> {
            const auto a = Condition(inst->Arg(0), depth + 1);
            const auto b = a ? Condition(inst->Arg(1), depth + 1) : std::nullopt;
            if (!b) {
                return std::nullopt;
            }
            return Emit({code, *a, *b});
        };
        std::optional<u8> reg;
        switch (inst->GetOpcode()) {
        case IR::Opcode::ConditionRef:
            return Condition(inst->Arg(0), depth + 1);
        case IR::Opcode::FPOrdLessThan32:
        case IR::Opcode::FPUnordLessThan32:
            reg = compare(Program::Less, false);
            break;
        case IR::Opcode::FPOrdGreaterThan32:
        case IR::Opcode::FPUnordGreaterThan32:
            reg = compare(Program::Less, true);
            break;
        case IR::Opcode::FPOrdLessThanEqual32:
        case IR::Opcode::FPUnordLessThanEqual32:
            reg = compare(Program::LessEqual, false);
            break;
        case IR::Opcode::FPOrdGreaterThanEqual32:
        case IR::Opcode::FPUnordGreaterThanEqual32:
            reg = compare(Program::LessEqual, true);
            break;
        case IR::Opcode::FPOrdEqual32:
        case IR::Opcode::FPUnordEqual32:
            reg = compare(Program::Equal, false);
            break;
        case IR::Opcode::FPOrdNotEqual32:
        case IR::Opcode::FPUnordNotEqual32:
            reg = compare(Program::NotEqual, false);
            break;
        case IR::Opcode::LogicalAnd:
            reg = logical(Program::Mul);
            break;
        case IR::Opcode::LogicalOr:
            reg = logical(Program::Max);
            break;
        case IR::Opcode::LogicalNot: {
            const auto a = Condition(inst->Arg(0), depth + 1);
            const auto zero =
                a ? Emit({Program::Const, 0, 0, 0, {AlphaTest::None, 0, 0.0f}}) : std::nullopt;
            reg = zero ? Emit({Program::Equal, *a, *zero}) : std::nullopt;
            break;
        }
        default:
            reason = "condition " + std::string(IR::NameOf(inst->GetOpcode()));
            return std::nullopt;
        }
        if (reg) {
            memo[inst] = *reg;
        }
        return reg;
    }

    std::optional<u8> Sample(const IR::Inst& sample, int depth) {
        if (const auto it = samples.find(&sample); it != samples.end()) {
            return it->second;
        }
        if (!sample.Arg(0).IsImmediate()) {
            reason = "texture handle not immediate";
            return std::nullopt;
        }
        const auto* coords = sample.Arg(1).TryInst();
        if (!coords || coords->GetOpcode() != IR::Opcode::CompositeConstructF32x2) {
            reason = "coordinates not 2D";
            return std::nullopt;
        }
        u8 slot = 0;
        while (slot < Program::MaxTextures && p.images[slot] != AlphaTest::None) {
            ++slot;
        }
        if (slot == Program::MaxTextures) {
            reason = "more than three textures";
            return std::nullopt;
        }
        const u32 handle = sample.Arg(0).U32();
        p.images[slot] = u8(handle & 0xffff);
        p.samplers[slot] = u8((handle >> 16) & 0xffff);
        const auto u = Value(coords->Arg(0), depth + 1);
        const auto v = u ? Value(coords->Arg(1), depth + 1) : std::nullopt;
        if (!u || !v || !Emit({Program::Sample, *u, *v, slot})) {
            return std::nullopt;
        }
        samples[&sample] = slot;
        return slot;
    }

    std::optional<u8> Param(u8 param) {
        for (u8 s = 0; s < Program::MaxInputs; ++s) {
            if (p.params[s] == param) {
                return s;
            }
            if (p.params[s] == AlphaTest::None) {
                p.params[s] = param;
                return s;
            }
        }
        reason = "more than four inputs";
        return std::nullopt;
    }

    Program& p;
    const Paths& paths;
    std::unordered_map<const IR::Inst*, u8> memo;
    std::unordered_map<const IR::Inst*, u8> samples;
    std::string reason;
};

std::string TermName(const AlphaTest::Term& term) {
    char text[32];
    if (term.buffer == AlphaTest::None) {
        std::snprintf(text, sizeof(text), "%g", term.value);
    } else {
        std::snprintf(text, sizeof(text), "cb%u[%u]", term.buffer, term.dword);
    }
    return text;
}

} // namespace

void RtAlphaAnalysisPass(IR::Program& program) {
    auto& info = program.info;
    if (info.sw_stage != SwStage::Fragment || !info.has_discard) {
        return;
    }
    const char* why = "no conditional discard";
    for (IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::DiscardCond) {
                continue;
            }
            const auto test = Analyze(inst.Arg(0), why);
            if (test.valid) {
                info.rt_alpha = test;
                break;
            }
        }
        if (info.rt_alpha.valid) {
            break;
        }
    }
    static const char comps[] = "xyzw";
    const auto& t = info.rt_alpha;
    if (!t.valid) {
        std::printf("RT alpha: ps %016llx not reproduced (%s)\n", (unsigned long long)info.pgm_hash,
                    why);
        return;
    }
    std::printf("RT alpha: ps %016llx image %u sampler %u, uv (param%u.%c * %s + %s, "
                "param%u.%c * %s + %s), factor %s%u.%c, threshold %s\n",
                (unsigned long long)info.pgm_hash, t.image, t.sampler, t.uv[0].param,
                comps[t.uv[0].comp & 3], TermName(t.uv[0].scale).c_str(),
                TermName(t.uv[0].offset).c_str(), t.uv[1].param, comps[t.uv[1].comp & 3],
                TermName(t.uv[1].scale).c_str(), TermName(t.uv[1].offset).c_str(),
                t.factor_param == AlphaTest::None ? "none " : "param",
                t.factor_param == AlphaTest::None ? 0u : t.factor_param,
                comps[t.factor_comp & 3], TermName(t.threshold).c_str());
}

void RtAlbedoAnalysisPass(IR::Program& program) {
    auto& info = program.info;
    // G-buffer shaders only: MRT 2 (albedo) and MRT 4 (baked light) written.
    if (info.sw_stage != SwStage::Fragment || (info.mrt_mask & 0x14) != 0x14) {
        return;
    }
    // The last export of each channel (a shader exports once per path).
    std::array<const IR::Inst*, 3> exports{};
    u32 count = 0;
    for (IR::Block* block : program.blocks) {
        for (const IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() != IR::Opcode::SetAttribute ||
                inst.Arg(0).Attribute() != IR::Attribute::RenderTarget2 ||
                !inst.Arg(2).IsImmediate() || inst.Arg(2).U32() > 2) {
                continue;
            }
            exports[inst.Arg(2).U32()] = &inst;
            ++count;
        }
    }
    std::string why;
    if (count > 3) {
        why = "exported on several paths";
    } else {
        const Paths paths(program);
        info.rt_albedo = AnalyzeAlbedo(exports, paths, why);
        if (!info.rt_albedo.valid) {
            std::string program_why;
            if (ProgramBuilder(info.rt_program, paths).Build(exports, program_why)) {
                const auto& pr = info.rt_program;
                const auto id = [](u8 v) { return v == AlphaTest::None ? -1 : int(v); };
                std::printf("RT albedo: ps %016llx as a program (%s): %u ops, textures %d %d %d, "
                            "inputs param%d param%d param%d param%d\n",
                            (unsigned long long)info.pgm_hash, why.c_str(), pr.count,
                            id(pr.images[0]), id(pr.images[1]), id(pr.images[2]),
                            id(pr.params[0]), id(pr.params[1]), id(pr.params[2]),
                            id(pr.params[3]));
                return;
            }
            info.rt_program = {};
            why += "; as a program: " + program_why;
        }
    }
    static const char comps[] = "xyzw";
    const auto& a = info.rt_albedo;
    if (!a.valid) {
        std::printf("RT albedo: ps %016llx not reproduced (%s)\n",
                    (unsigned long long)info.pgm_hash, why.c_str());
        return;
    }
    std::printf("RT albedo: ps %016llx image %u sampler %u, uv (param%u.%c * %s + %s, "
                "param%u.%c * %s + %s), rgb = texture.%c%c%c x (%s %s %s), factor %s%u.%c%c%c, "
                "overlay weight %s, layer %s\n",
                (unsigned long long)info.pgm_hash, a.image, a.sampler, a.uv[0].param,
                comps[a.uv[0].comp & 3], TermName(a.uv[0].scale).c_str(),
                TermName(a.uv[0].offset).c_str(), a.uv[1].param, comps[a.uv[1].comp & 3],
                TermName(a.uv[1].scale).c_str(), TermName(a.uv[1].offset).c_str(),
                comps[a.channel[0] & 3], comps[a.channel[1] & 3], comps[a.channel[2] & 3],
                TermName(a.tint[0]).c_str(), TermName(a.tint[1]).c_str(),
                TermName(a.tint[2]).c_str(),
                a.factor_param == AlphaTest::None ? "none " : "param",
                a.factor_param == AlphaTest::None ? 0u : a.factor_param,
                comps[a.factor_comp[0] & 3], comps[a.factor_comp[1] & 3],
                comps[a.factor_comp[2] & 3], TermName(a.overlay).c_str(),
                a.overlay_image == 0xff
                    ? "not understood"
                    : (std::string("image ") + std::to_string(a.overlay_image) + " at param" +
                       std::to_string(a.overlay_uv[0].param) + "." +
                       comps[a.overlay_uv[0].comp & 3] + comps[a.overlay_uv[1].comp & 3] + " x " +
                       TermName(a.overlay_uv[0].scale) + " + " + TermName(a.overlay_uv[0].offset))
                          .c_str());
}

} // namespace Shader::Optimization
