#include "litert_api.h"

#include <EGL/egl.h>
#include <dlfcn.h>
#include <jni.h>
#include <algorithm>
#include <array>
#include <memory>
#include <stdexcept>
#include <string>

namespace {
constexpr int kModelWidth = 256;
constexpr int kModelHeight = 256;

#define LITERT_FUNCTIONS(X)                                \
    X(LiteRtCreateEnvironment)                             \
    X(LiteRtDestroyEnvironment)                            \
    X(LiteRtCreateModelFromBuffer)                         \
    X(LiteRtDestroyModel)                                  \
    X(LiteRtGetModelSubgraph)                              \
    X(LiteRtGetSubgraphInput)                              \
    X(LiteRtGetSubgraphOutput)                             \
    X(LiteRtGetRankedTensorType)                           \
    X(LiteRtCreateOptions)                                 \
    X(LiteRtDestroyOptions)                                \
    X(LiteRtSetOptionsHardwareAccelerators)                \
    X(LiteRtCreateOpaqueOptions)                           \
    X(LiteRtAddOpaqueOptions)                              \
    X(LiteRtDestroyOpaqueOptions)                          \
    X(LiteRtCreateCompiledModel)                           \
    X(LiteRtCompiledModelIsNonCpuFullyAccelerated)         \
    X(LiteRtGetCompiledModelInputBufferRequirements)       \
    X(LiteRtGetCompiledModelOutputBufferRequirements)      \
    X(LiteRtGetNumTensorBufferRequirementsSupportedBufferTypes) \
    X(LiteRtGetTensorBufferRequirementsSupportedTensorBufferType) \
    X(LiteRtGetTensorBufferRequirementsBufferSize)         \
    X(LiteRtGetTensorBufferRequirementsStrides)            \
    X(LiteRtCreateTensorBufferFromGlBuffer)                \
    X(LiteRtRunCompiledModel)                              \
    X(LiteRtDestroyTensorBuffer)                           \
    X(LiteRtDestroyCompiledModel)                          \
    X(LiteRtGetStatusString)

class LiteRtApi {
    struct LibraryCloser {
        void operator()(void* handle) const { dlclose(handle); }
    };
    std::unique_ptr<void, LibraryCloser> library_;

public:
    LiteRtApi() : library_(dlopen("libLiteRt.so", RTLD_NOW | RTLD_LOCAL)) {
        if (!library_) throw std::runtime_error(dlerror());
#define IMPORT(name) \
        name = reinterpret_cast<decltype(name)>(dlsym(library_.get(), #name)); \
        if (!name) throw std::runtime_error("Missing LiteRT function " #name);
        LITERT_FUNCTIONS(IMPORT)
#undef IMPORT
    }

#define DECLARE(name) decltype(&::name) name = nullptr;
    LITERT_FUNCTIONS(DECLARE)
#undef DECLARE

    void check(LiteRtStatus status, const char* operation) const {
        if (status != kLiteRtStatusOk) {
            throw std::runtime_error(std::string(operation) + ": " + LiteRtGetStatusString(status));
        }
    }
};
#undef LITERT_FUNCTIONS

class Segmentation {
    LiteRtApi api_;
    LiteRtEnvironment environment_ = nullptr;
    LiteRtModel model_ = nullptr;
    LiteRtCompiledModel compiled_ = nullptr;
    LiteRtTensorBuffer input_ = nullptr;
    LiteRtTensorBuffer output_ = nullptr;
    std::array<GLuint, 2> buffers_{};

    void bind(LiteRtTensor tensor, LiteRtTensorBufferRequirements requirements,
              int channels, GLuint buffer, LiteRtTensorBuffer* binding) {
        LiteRtRankedTensorType type{};
        api_.check(api_.LiteRtGetRankedTensorType(tensor, &type), "Read camera model tensor type");
        const std::array<int, 4> dimensions = {1, kModelHeight, kModelWidth, channels};
        if (type.element_type != kLiteRtElementTypeFloat32 || type.layout.rank != dimensions.size() ||
            type.layout.has_strides || !std::equal(dimensions.begin(), dimensions.end(), type.layout.dimensions)) {
            throw std::runtime_error("Unexpected camera segmentation tensor format");
        }
        int count = 0;
        api_.check(api_.LiteRtGetNumTensorBufferRequirementsSupportedBufferTypes(requirements, &count),
                   "Query LiteRT buffer types");
        bool gl_supported = false;
        std::string reported_types;
        for (int index = 0; index < count; ++index) {
            LiteRtTensorBufferType kind;
            api_.check(api_.LiteRtGetTensorBufferRequirementsSupportedTensorBufferType(requirements, index, &kind),
                       "Read LiteRT buffer type");
            gl_supported |= kind == kLiteRtTensorBufferTypeGlBuffer;
            reported_types += " " + std::to_string(kind);
        }
        int stride_count = 0;
        const uint32_t* strides = nullptr;
        api_.check(api_.LiteRtGetTensorBufferRequirementsStrides(requirements, &stride_count, &strides),
                   "Read LiteRT buffer strides");
        const std::array<uint32_t, 4> packed = {
            uint32_t(kModelHeight * kModelWidth * channels), uint32_t(kModelWidth * channels), uint32_t(channels), 1};
        // The OpenGL backend uses a single zero as a sentinel for tightly packed storage.
        const bool packed_layout = stride_count == 0 || (stride_count == 1 && strides[0] == 0) ||
            (stride_count == int(packed.size()) && std::equal(packed.begin(), packed.end(), strides));
        if (!gl_supported || !packed_layout) {
            std::string reported_strides;
            for (int index = 0; index < stride_count; ++index) {
                reported_strides += " " + std::to_string(strides[index]);
            }
            throw std::runtime_error("LiteRT does not support packed OpenGL camera tensors (channels=" +
                std::to_string(channels) + ", types=" + reported_types + ", strides=" + reported_strides + ")");
        }
        size_t bytes = 0;
        api_.check(api_.LiteRtGetTensorBufferRequirementsBufferSize(requirements, &bytes), "Size LiteRT tensor buffer");
        bytes = std::max(bytes, sizeof(float) * kModelWidth * kModelHeight * channels);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffer);
        glBufferData(GL_SHADER_STORAGE_BUFFER, bytes, nullptr, GL_DYNAMIC_COPY);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        if (glGetError() != GL_NO_ERROR) throw std::runtime_error("Could not allocate OpenGL camera tensor");
        api_.check(api_.LiteRtCreateTensorBufferFromGlBuffer(environment_, &type, GL_SHADER_STORAGE_BUFFER,
                   buffer, bytes, 0, nullptr, binding), "Bind OpenGL camera tensor");
    }

public:
    ~Segmentation() {
        if (input_) api_.LiteRtDestroyTensorBuffer(input_);
        if (output_) api_.LiteRtDestroyTensorBuffer(output_);
        if (compiled_) api_.LiteRtDestroyCompiledModel(compiled_);
        if (model_) api_.LiteRtDestroyModel(model_);
        if (environment_) api_.LiteRtDestroyEnvironment(environment_);
        glDeleteBuffers(buffers_.size(), buffers_.data());
    }

    void initialize(const void* model_data, size_t size) {
        LiteRtEnvOption options[2] = {
            {kLiteRtEnvOptionTagEglDisplay, {kLiteRtAnyTypeInt, {}}},
            {kLiteRtEnvOptionTagEglContext, {kLiteRtAnyTypeInt, {}}},
        };
        options[0].value.int_value = reinterpret_cast<intptr_t>(eglGetCurrentDisplay());
        options[1].value.int_value = reinterpret_cast<intptr_t>(eglGetCurrentContext());
        api_.check(api_.LiteRtCreateEnvironment(2, options, &environment_), "Initialize LiteRT");
        api_.check(api_.LiteRtCreateModelFromBuffer(environment_, model_data, size, &model_), "Load camera model");
        LiteRtOptions compilation = nullptr;
        api_.check(api_.LiteRtCreateOptions(&compilation), "Create LiteRT options");
        std::unique_ptr<LiteRtOptionsT, decltype(api_.LiteRtDestroyOptions)> owned_options(compilation, api_.LiteRtDestroyOptions);
        api_.check(api_.LiteRtSetOptionsHardwareAccelerators(compilation, kLiteRtHwAcceleratorGpu), "Select LiteRT GPU");
        // LiteRT v2.3.0 serializes GPU-specific options as TOML. Force its OpenGL backend
        // so the input and output can use this context's shader storage buffers.
        static char gl_options[] = "backend = 3\n";
        LiteRtOpaqueOptions gpu = nullptr;
        api_.check(api_.LiteRtCreateOpaqueOptions("gpu_options", gl_options, [](void*) {}, &gpu),
                   "Create LiteRT GPU options");
        std::unique_ptr<LiteRtOpaqueOptionsT, decltype(api_.LiteRtDestroyOpaqueOptions)> owned_gpu(gpu, api_.LiteRtDestroyOpaqueOptions);
        api_.check(api_.LiteRtAddOpaqueOptions(compilation, gpu), "Apply LiteRT GPU options");
        owned_gpu.release();
        api_.check(api_.LiteRtCreateCompiledModel(environment_, model_, compilation, &compiled_), "Compile camera model for GPU");
        bool fully_accelerated = false;
        api_.check(api_.LiteRtCompiledModelIsNonCpuFullyAccelerated(compiled_, &fully_accelerated),
                   "Verify GPU camera segmentation");
        if (!fully_accelerated) throw std::runtime_error("The camera model could not run entirely on this GPU");
        LiteRtSubgraph subgraph = nullptr;
        LiteRtTensor input = nullptr;
        LiteRtTensor output = nullptr;
        api_.check(api_.LiteRtGetModelSubgraph(model_, 0, &subgraph), "Read camera model graph");
        api_.check(api_.LiteRtGetSubgraphInput(subgraph, 0, &input), "Read camera model input");
        api_.check(api_.LiteRtGetSubgraphOutput(subgraph, 0, &output), "Read camera model output");
        LiteRtTensorBufferRequirements input_requirements = nullptr;
        LiteRtTensorBufferRequirements output_requirements = nullptr;
        api_.check(api_.LiteRtGetCompiledModelInputBufferRequirements(compiled_, 0, 0, &input_requirements), "Read camera input requirements");
        api_.check(api_.LiteRtGetCompiledModelOutputBufferRequirements(compiled_, 0, 0, &output_requirements), "Read camera output requirements");
        glGenBuffers(buffers_.size(), buffers_.data());
        bind(input, input_requirements, 3, buffers_[0], &input_);
        bind(output, output_requirements, 1, buffers_[1], &output_);
    }

    std::array<jint, 2> buffers() const {
        return {static_cast<jint>(buffers_[0]), static_cast<jint>(buffers_[1])};
    }

    void run() {
        api_.check(api_.LiteRtRunCompiledModel(compiled_, 0, 1, &input_, 1, &output_), "Run GPU camera segmentation");
    }
};

void report(JNIEnv* env, const std::exception& failure) {
    env->ThrowNew(env->FindClass("java/lang/IllegalStateException"), failure.what());
}
}  // namespace

extern "C" JNIEXPORT jlong JNICALL
Java_com_github_mattmezza_videocalls_android_GpuCameraSegmentation_create(JNIEnv* env, jobject,
                                                                          jobject model, jintArray buffers) {
    try {
        const void* data = env->GetDirectBufferAddress(model);
        const jlong size = env->GetDirectBufferCapacity(model);
        if (!data || size <= 0) throw std::runtime_error("Camera model is unavailable");
        auto segmentation = std::make_unique<Segmentation>();
        segmentation->initialize(data, size);
        auto ids = segmentation->buffers();
        env->SetIntArrayRegion(buffers, 0, ids.size(), ids.data());
        if (env->ExceptionCheck()) return 0;
        return reinterpret_cast<jlong>(segmentation.release());
    } catch (const std::exception& failure) {
        report(env, failure);
        return 0;
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_github_mattmezza_videocalls_android_GpuCameraSegmentation_run(JNIEnv* env, jobject, jlong pointer) {
    try {
        reinterpret_cast<Segmentation*>(pointer)->run();
    } catch (const std::exception& failure) {
        report(env, failure);
    }
}

extern "C" JNIEXPORT void JNICALL
Java_com_github_mattmezza_videocalls_android_GpuCameraSegmentation_destroy(JNIEnv*, jobject, jlong pointer) {
    delete reinterpret_cast<Segmentation*>(pointer);
}
