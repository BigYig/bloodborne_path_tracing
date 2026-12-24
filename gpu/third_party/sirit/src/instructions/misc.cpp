/* This file is part of the sirit project.
 * Copyright (c) 2019 sirit
 * This software may be used and distributed according to the terms of the
 * 3-Clause BSD License
 */

#include "sirit/sirit.h"

#include "stream.h"

namespace Sirit {

Id Module::OpUndef(Id result_type) {
    code->Reserve(3);
    return *code << OpId{spv::Op::OpUndef, result_type} << EndOp{};
}

void Module::OpEmitVertex() {
    code->Reserve(1);
    *code << spv::Op::OpEmitVertex << EndOp{};
}

void Module::OpEndPrimitive() {
    code->Reserve(1);
    *code << spv::Op::OpEndPrimitive << EndOp{};
}

void Module::OpEmitStreamVertex(Id stream) {
    code->Reserve(2);
    *code << spv::Op::OpEmitStreamVertex << stream << EndOp{};
}

void Module::OpEndStreamPrimitive(Id stream) {
    code->Reserve(2);
    *code << spv::Op::OpEndStreamPrimitive << stream << EndOp{};
}

Id Module::OpReadClockKHR(Id result_type, Id scope) {
    code->Reserve(4);
    return *code << OpId{spv::Op::OpReadClockKHR, result_type} << scope << EndOp{};
}

Id Module::OpConvertUToAccelerationStructureKHR(Id result_type, Id address) {
    code->Reserve(4);
    return *code << OpId{spv::Op::OpConvertUToAccelerationStructureKHR, result_type} << address
                 << EndOp{};
}

void Module::OpRayQueryInitializeKHR(Id ray_query, Id accel, Id ray_flags, Id cull_mask,
                                     Id origin, Id t_min, Id direction, Id t_max) {
    code->Reserve(9);
    *code << spv::Op::OpRayQueryInitializeKHR << ray_query << accel << ray_flags << cull_mask
          << origin << t_min << direction << t_max << EndOp{};
}

Id Module::OpRayQueryProceedKHR(Id result_type, Id ray_query) {
    code->Reserve(4);
    return *code << OpId{spv::Op::OpRayQueryProceedKHR, result_type} << ray_query << EndOp{};
}

Id Module::OpRayQueryGetIntersectionTypeKHR(Id result_type, Id ray_query, Id intersection) {
    code->Reserve(5);
    return *code << OpId{spv::Op::OpRayQueryGetIntersectionTypeKHR, result_type} << ray_query
                 << intersection << EndOp{};
}

} // namespace Sirit
