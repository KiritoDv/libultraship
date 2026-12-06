#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include <prism/processor.h>

#include "fast/backends/gfx_rendering_api.h"

struct CCFeatures;

namespace Fast::Deko3dGpu {

enum UniformBinding : unsigned { FrameBinding = 0, DrawBinding = 1, LightBinding = 2, TransformBinding = 3 };

struct alignas(16) FrameUniforms {
    int32_t frameCount = 0;
    float noiseScale = 1.0f;
};

struct alignas(16) DrawUniforms {
    std::array<int32_t, 8> textureFiltering{};
    float primDepth = 0.0f;
    float maxLod = 0.0f;
    float padding[2]{};
    CombinerUniforms combiner{};
};

static_assert(sizeof(FrameUniforms) == 16 && offsetof(FrameUniforms, noiseScale) == 4);
static_assert(sizeof(DrawUniforms) == 304 && offsetof(DrawUniforms, combiner) == 48);
static_assert(sizeof(CombinerUniforms) == 256 && offsetof(CombinerUniforms, lod_params) == 240);
static_assert(sizeof(LightingUniforms) == 1728 && offsetof(LightingUniforms, num_lights) == 1712);
static_assert(sizeof(TransformUniforms) == 528 && offsetof(TransformUniforms, y_scale) == 512);

// Slots follow the shader locations. A zero component count means a disabled attribute.
struct VertexLayout {
    std::array<uint8_t, 5> components{};
    std::array<uint8_t, 5> offsets{};
    uint8_t stride = 0;
};

VertexLayout DescribeVertices(const CCFeatures& cc);
std::string BuildShader(const CCFeatures& cc, bool vertex, const std::string& source, prism::IncludeFunc includes,
                        bool srgb = false);

} // namespace Fast::Deko3dGpu
