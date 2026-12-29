// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>

namespace Vulkan::Rt {

namespace DirectMaterialDetail {

// Packed instruction codes from the albedo program interpreter.
enum Opcode : std::uint32_t {
    Constant = 0,
    Attr = 1,
    Sample = 2,
    Channel = 3,
    Add = 4,
    Sub = 5,
    Mul = 6,
    Neg = 8,
    Saturate = 10,
    Max = 12,
    Less = 20,
    Select = 24,
};

constexpr std::uint32_t Pack(std::uint32_t low, std::uint32_t a, std::uint32_t b,
                             std::uint32_t c) {
    return low | (a << 8) | (b << 16) | (c << 24);
}

constexpr std::uint32_t Op(Opcode code, std::uint32_t a = 0, std::uint32_t b = 0,
                           std::uint32_t c = 0) {
    return Pack(code, a, b, c);
}

// Each index is the instruction's output register. IDs follow the direct evaluators.
inline constexpr std::uint32_t SharedPrefix[] = {
    Op(Constant), Op(Constant), Op(Constant), Op(Attr, 2), // 0
    Op(Constant), Op(Mul, 3, 4), Op(Constant), Op(Add, 5, 6), // 4
    Op(Attr, 3), Op(Constant), Op(Mul, 8, 9), Op(Constant), // 8
    Op(Add, 10, 11), Op(Sample, 7, 12), Op(Channel), Op(Mul, 2, 14), // 12
    Op(Constant), Op(Add, 15, 16), Op(Less, 1, 17), Op(Neg, 17), // 16
    Op(Constant), Op(Attr, 7), Op(Sub, 20, 21), Op(Mul, 19, 22), // 20
    Op(Add, 23, 21), Op(Constant), Op(Sub, 25, 21), Op(Mul, 17, 26), // 24
    Op(Add, 27, 21), Op(Select, 18, 24, 28), Op(Max, 29, 29), Op(Saturate, 30), // 28
    Op(Mul, 31, 31), Op(Constant), Op(Mul, 32, 33), Op(Mul, 31, 32), // 32
    Op(Constant), Op(Mul, 35, 36), Op(Neg, 37), Op(Add, 34, 38), // 36
};

inline constexpr std::uint32_t Shape1Tail[] = {
    Op(Attr, 10), Op(Constant), Op(Mul, 40, 41), Op(Constant), // 40
    Op(Add, 42, 43), Op(Attr, 11), Op(Constant), Op(Mul, 45, 46), // 44
    Op(Constant), Op(Add, 47, 48), Op(Sample, 44, 49, 1), Op(Channel, 1), // 48
    Op(Attr, 8), Op(Constant), Op(Mul, 52, 53), Op(Constant), // 52
    Op(Add, 54, 55), Op(Attr, 9), Op(Constant), Op(Mul, 57, 58), // 56
    Op(Constant), Op(Add, 59, 60), Op(Sample, 56, 61, 2), Op(Channel, 2), // 60
    Op(Sub, 51, 63), Op(Mul, 39, 64), Op(Add, 65, 63), Op(Mul, 0, 66), // 64
    Op(Constant), Op(Channel, 1, 1), Op(Channel, 2, 1), Op(Sub, 69, 70), // 68
    Op(Mul, 39, 71), Op(Add, 72, 70), Op(Mul, 68, 73), Op(Constant), // 72
    Op(Channel, 1, 2), Op(Channel, 2, 2), Op(Sub, 76, 77), Op(Mul, 39, 78), // 76
    Op(Add, 79, 77), Op(Mul, 75, 80), // 80
};

inline constexpr std::uint32_t Shape2[] = {
    Op(Constant), Op(Attr, 3), Op(Attr, 6), Op(Constant), // 0
    Op(Mul, 2, 3), Op(Constant), Op(Add, 4, 5), Op(Attr, 7), // 4
    Op(Constant), Op(Mul, 7, 8), Op(Constant), Op(Add, 9, 10), // 8
    Op(Sample, 6, 11), Op(Channel), Op(Attr, 4), Op(Constant), // 12
    Op(Mul, 14, 15), Op(Constant), Op(Add, 16, 17), Op(Attr, 5), // 16
    Op(Constant), Op(Mul, 19, 20), Op(Constant), Op(Add, 21, 22), // 20
    Op(Sample, 18, 23, 1), Op(Channel, 1), Op(Sub, 13, 25), Op(Mul, 1, 26), // 24
    Op(Add, 27, 25), Op(Mul, 0, 28), Op(Constant), Op(Channel, 0, 1), // 28
    Op(Channel, 1, 1), Op(Sub, 31, 32), Op(Mul, 1, 33), Op(Add, 34, 32), // 32
    Op(Mul, 30, 35), Op(Constant), Op(Channel, 0, 2), Op(Channel, 1, 2), // 36
    Op(Sub, 38, 39), Op(Mul, 1, 40), Op(Add, 41, 39), Op(Mul, 37, 42), // 40
};

inline constexpr std::uint32_t Shape3Tail[] = {
    Op(Attr), Op(Constant), Op(Mul, 40, 41), Op(Constant), // 40
    Op(Add, 42, 43), Op(Attr, 1), Op(Constant), Op(Mul, 45, 46), // 44
    Op(Constant), Op(Add, 47, 48), Op(Sample, 44, 49, 1), Op(Channel, 1), // 48
    Op(Constant), Op(Mul, 40, 52), Op(Constant), Op(Add, 53, 54), // 52
    Op(Constant), Op(Mul, 45, 56), Op(Constant), Op(Add, 57, 58), // 56
    Op(Sample, 55, 59, 2), Op(Channel, 2), Op(Sub, 51, 61), Op(Mul, 39, 62), // 60
    Op(Add, 63, 61), Op(Mul, 0, 64), Op(Constant), Op(Channel, 1, 1), // 64
    Op(Channel, 2, 1), Op(Sub, 67, 68), Op(Mul, 39, 69), Op(Add, 70, 68), // 68
    Op(Mul, 66, 71), Op(Constant), Op(Channel, 1, 2), Op(Channel, 2, 2), // 72
    Op(Sub, 74, 75), Op(Mul, 39, 76), Op(Add, 77, 75), Op(Mul, 73, 78), // 76
};

constexpr bool Match(std::span<const std::uint32_t> words,
                     std::span<const std::uint32_t> instructions) {
    if (words.size() / 2 < instructions.size()) {
        return false;
    }
    for (std::size_t i = 0; i < instructions.size(); ++i) {
        if (words[2 * i] != instructions[i]) {
            return false;
        }
    }
    return true;
}

} // namespace DirectMaterialDetail

// A direct evaluator requires the same packed outputs and every instruction word.
// The second word of each instruction stays live in the surface table for constants.
constexpr std::uint32_t DirectMaterialId(std::uint32_t info,
                                         std::span<const std::uint32_t> words) {
    using namespace DirectMaterialDetail;
    switch (info) {
    case Pack(82, 67, 74, 81):
        return Match(words, SharedPrefix) &&
                       Match(words.subspan(2 * std::size(SharedPrefix)), Shape1Tail)
                   ? 1u
                   : 0u;
    case Pack(44, 29, 36, 43):
        return Match(words, Shape2) ? 2u : 0u;
    case Pack(80, 65, 72, 79):
        return Match(words, SharedPrefix) &&
                       Match(words.subspan(2 * std::size(SharedPrefix)), Shape3Tail)
                   ? 3u
                   : 0u;
    default:
        return 0u;
    }
}

} // namespace Vulkan::Rt
