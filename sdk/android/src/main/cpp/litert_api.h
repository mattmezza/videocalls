// Copyright 2024-2025 Google LLC
// SPDX-License-Identifier: Apache-2.0
// C API declarations used by Videocalls, adapted from LiteRT v2.3.0
// (https://github.com/google-ai-edge/LiteRT/tree/v2.3.0/litert/c).
#pragma once

#include <GLES3/gl31.h>
#include <cstddef>
#include <cstdint>

struct LiteRtEnvironmentT;
struct LiteRtModelT;
struct LiteRtOptionsT;
struct LiteRtOpaqueOptionsT;
struct LiteRtCompiledModelT;
struct LiteRtTensorBufferT;
struct LiteRtTensorBufferRequirementsT;
struct LiteRtSubgraphT;
struct LiteRtTensorT;
using LiteRtEnvironment = LiteRtEnvironmentT*;
using LiteRtModel = LiteRtModelT*;
using LiteRtOptions = LiteRtOptionsT*;
using LiteRtOpaqueOptions = LiteRtOpaqueOptionsT*;
using LiteRtCompiledModel = LiteRtCompiledModelT*;
using LiteRtTensorBuffer = LiteRtTensorBufferT*;
using LiteRtTensorBufferRequirements = LiteRtTensorBufferRequirementsT*;
using LiteRtSubgraph = LiteRtSubgraphT*;
using LiteRtTensor = LiteRtTensorT*;

enum LiteRtStatus : int { kLiteRtStatusOk = 0 };
enum LiteRtElementType : int { kLiteRtElementTypeFloat32 = 1 };
enum LiteRtTensorBufferType : int { kLiteRtTensorBufferTypeGlBuffer = 6 };
enum LiteRtAnyType : int { kLiteRtAnyTypeInt = 2 };
enum LiteRtEnvOptionTag : int {
    kLiteRtEnvOptionTagEglDisplay = 6,
    kLiteRtEnvOptionTagEglContext = 7,
};
constexpr int kLiteRtHwAcceleratorGpu = 1 << 1;

struct LiteRtAny {
    LiteRtAnyType type;
    union {
        bool bool_value;
        int64_t int_value;
        double real_value;
        const char* str_value;
        const void* ptr_value;
    };
};
struct LiteRtEnvOption {
    LiteRtEnvOptionTag tag;
    LiteRtAny value;
};
struct LiteRtLayout {
    unsigned int rank : 7;
    unsigned int has_strides : 1;
    int32_t dimensions[8];
    uint32_t strides[8];
};
struct LiteRtRankedTensorType {
    LiteRtElementType element_type;
    LiteRtLayout layout;
};
#ifdef __LP64__
static_assert(sizeof(LiteRtEnvOption) == 24);
#endif
static_assert(sizeof(LiteRtRankedTensorType) == 72);

extern "C" {
LiteRtStatus LiteRtCreateEnvironment(int, const LiteRtEnvOption*, LiteRtEnvironment*);
void LiteRtDestroyEnvironment(LiteRtEnvironment);
LiteRtStatus LiteRtCreateModelFromBuffer(LiteRtEnvironment, const void*, size_t, LiteRtModel*);
void LiteRtDestroyModel(LiteRtModel);
LiteRtStatus LiteRtGetModelSubgraph(LiteRtModel, size_t, LiteRtSubgraph*);
LiteRtStatus LiteRtGetSubgraphInput(LiteRtSubgraph, size_t, LiteRtTensor*);
LiteRtStatus LiteRtGetSubgraphOutput(LiteRtSubgraph, size_t, LiteRtTensor*);
LiteRtStatus LiteRtGetRankedTensorType(LiteRtTensor, LiteRtRankedTensorType*);
LiteRtStatus LiteRtCreateOptions(LiteRtOptions*);
void LiteRtDestroyOptions(LiteRtOptions);
LiteRtStatus LiteRtSetOptionsHardwareAccelerators(LiteRtOptions, int);
LiteRtStatus LiteRtCreateOpaqueOptions(const char*, void*, void (*)(void*), LiteRtOpaqueOptions*);
LiteRtStatus LiteRtAddOpaqueOptions(LiteRtOptions, LiteRtOpaqueOptions);
void LiteRtDestroyOpaqueOptions(LiteRtOpaqueOptions);
LiteRtStatus LiteRtCreateCompiledModel(LiteRtEnvironment, LiteRtModel, LiteRtOptions, LiteRtCompiledModel*);
LiteRtStatus LiteRtCompiledModelIsNonCpuFullyAccelerated(LiteRtCompiledModel, bool*);
LiteRtStatus LiteRtGetCompiledModelInputBufferRequirements(LiteRtCompiledModel, size_t, size_t, LiteRtTensorBufferRequirements*);
LiteRtStatus LiteRtGetCompiledModelOutputBufferRequirements(LiteRtCompiledModel, size_t, size_t, LiteRtTensorBufferRequirements*);
LiteRtStatus LiteRtGetNumTensorBufferRequirementsSupportedBufferTypes(LiteRtTensorBufferRequirements, int*);
LiteRtStatus LiteRtGetTensorBufferRequirementsSupportedTensorBufferType(LiteRtTensorBufferRequirements, int, LiteRtTensorBufferType*);
LiteRtStatus LiteRtGetTensorBufferRequirementsBufferSize(LiteRtTensorBufferRequirements, size_t*);
LiteRtStatus LiteRtGetTensorBufferRequirementsStrides(LiteRtTensorBufferRequirements, int*, const uint32_t**);
LiteRtStatus LiteRtCreateTensorBufferFromGlBuffer(LiteRtEnvironment, const LiteRtRankedTensorType*, GLenum, GLuint, size_t, size_t, void (*)(void*), LiteRtTensorBuffer*);
LiteRtStatus LiteRtRunCompiledModel(LiteRtCompiledModel, size_t, size_t, LiteRtTensorBuffer*, size_t, LiteRtTensorBuffer*);
void LiteRtDestroyTensorBuffer(LiteRtTensorBuffer);
void LiteRtDestroyCompiledModel(LiteRtCompiledModel);
const char* LiteRtGetStatusString(LiteRtStatus);
}
