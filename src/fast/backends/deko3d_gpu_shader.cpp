#include "fast/backends/deko3d_gpu_shader.h"

#include <cstdio>
#include <variant>

#include "fast/interpreter.h"

namespace Fast::Deko3dGpu {
namespace {
// Expression builder from the modern LUS Vulkan combiner. Both templates
// consume the same shade, per-draw inputs and texture operands.
#define DK_RAND_NOISE \
    "((random(vec3(floor(gl_FragCoord.xy * frameU.noise_scale), float(frameU.frame_count))) + 1.0) / 2.0)"

static const char* dk_shader_item_to_str(uint32_t item, bool with_alpha, bool only_alpha, bool inputs_have_alpha,
                                         bool first_cycle, bool hint_single_element) {
    static thread_local char buf[64];
    if (!only_alpha) {
        switch (item) {
            case SHADER_0:
                return with_alpha ? "vec4(0.0, 0.0, 0.0, 0.0)" : "vec3(0.0, 0.0, 0.0)";
            case SHADER_1:
                return with_alpha ? "vec4(1.0, 1.0, 1.0, 1.0)" : "vec3(1.0, 1.0, 1.0)";
            case SHADER_INPUT_1:
            case SHADER_INPUT_2:
            case SHADER_INPUT_3:
            case SHADER_INPUT_4:
            case SHADER_INPUT_5:
            case SHADER_INPUT_6:
                snprintf(buf, sizeof(buf), with_alpha ? "drawU.inputs[%d]" : "drawU.inputs[%d].rgb",
                         (int)(item - SHADER_INPUT_1));
                return buf;
            case SHADER_INPUT_7:
                return with_alpha || !inputs_have_alpha ? "vShade" : "vShade.rgb";
            case SHADER_TEXEL0:
                return first_cycle ? (with_alpha ? "texVal0" : "texVal0.rgb")
                                   : (with_alpha ? "texVal1" : "texVal1.rgb");
            case SHADER_TEXEL0A:
                return first_cycle
                           ? (hint_single_element ? "texVal0.a"
                                                  : (with_alpha ? "vec4(texVal0.a, texVal0.a, texVal0.a, texVal0.a)"
                                                                : "vec3(texVal0.a, texVal0.a, texVal0.a)"))
                           : (hint_single_element ? "texVal1.a"
                                                  : (with_alpha ? "vec4(texVal1.a, texVal1.a, texVal1.a, texVal1.a)"
                                                                : "vec3(texVal1.a, texVal1.a, texVal1.a)"));
            case SHADER_TEXEL1A:
                return first_cycle
                           ? (hint_single_element ? "texVal1.a"
                                                  : (with_alpha ? "vec4(texVal1.a, texVal1.a, texVal1.a, texVal1.a)"
                                                                : "vec3(texVal1.a, texVal1.a, texVal1.a)"))
                           : (hint_single_element ? "texVal0.a"
                                                  : (with_alpha ? "vec4(texVal0.a, texVal0.a, texVal0.a, texVal0.a)"
                                                                : "vec3(texVal0.a, texVal0.a, texVal0.a)"));
            case SHADER_TEXEL1:
                return first_cycle ? (with_alpha ? "texVal1" : "texVal1.rgb")
                                   : (with_alpha ? "texVal0" : "texVal0.rgb");
            case SHADER_COMBINED:
                return with_alpha ? "texel" : "texel.rgb";
            case SHADER_NOISE:
                return with_alpha ? "vec4(" DK_RAND_NOISE ", " DK_RAND_NOISE ", " DK_RAND_NOISE ", " DK_RAND_NOISE ")"
                                  : "vec3(" DK_RAND_NOISE ", " DK_RAND_NOISE ", " DK_RAND_NOISE ")";
            case SHADER_LOD_FRAC:
                return hint_single_element ? "lodFrac"
                                           : (with_alpha ? "vec4(lodFrac, lodFrac, lodFrac, lodFrac)"
                                                         : "vec3(lodFrac, lodFrac, lodFrac)");
        }
    } else {
        switch (item) {
            case SHADER_0:
                return "0.0";
            case SHADER_1:
                return "1.0";
            case SHADER_INPUT_1:
            case SHADER_INPUT_2:
            case SHADER_INPUT_3:
            case SHADER_INPUT_4:
            case SHADER_INPUT_5:
            case SHADER_INPUT_6:
                snprintf(buf, sizeof(buf), "drawU.inputs[%d].a", (int)(item - SHADER_INPUT_1));
                return buf;
            case SHADER_INPUT_7:
                return "vShade.a";
            case SHADER_TEXEL0:
            case SHADER_TEXEL0A:
                return first_cycle ? "texVal0.a" : "texVal1.a";
            case SHADER_TEXEL1A:
            case SHADER_TEXEL1:
                return first_cycle ? "texVal1.a" : "texVal0.a";
            case SHADER_COMBINED:
                return "texel.a";
            case SHADER_NOISE:
                return DK_RAND_NOISE;
            case SHADER_LOD_FRAC:
                return "lodFrac";
        }
    }
    return "";
}

static bool dk_get_bool(prism::ContextTypes* value) {
    if (std::holds_alternative<int>(*value)) {
        return std::get<int>(*value) == 1;
    }
    return false;
}

static prism::ContextTypes* dk_append_formula(prism::ContextTypes* _, prism::ContextTypes* a_arg,
                                              prism::ContextTypes* a_single, prism::ContextTypes* a_mult,
                                              prism::ContextTypes* a_mix, prism::ContextTypes* a_with_alpha,
                                              prism::ContextTypes* a_only_alpha, prism::ContextTypes* a_alpha,
                                              prism::ContextTypes* a_first_cycle) {
    auto c = std::get<prism::MTDArray<int>>(*a_arg);
    bool do_single = dk_get_bool(a_single);
    bool do_multiply = dk_get_bool(a_mult);
    bool do_mix = dk_get_bool(a_mix);
    bool with_alpha = dk_get_bool(a_with_alpha);
    bool only_alpha = dk_get_bool(a_only_alpha);
    bool opt_alpha = dk_get_bool(a_alpha);
    bool first_cycle = dk_get_bool(a_first_cycle);
    std::string out;
    if (do_single) {
        out += dk_shader_item_to_str(c.at(only_alpha, 3), with_alpha, only_alpha, opt_alpha, first_cycle, false);
    } else if (do_multiply) {
        out += dk_shader_item_to_str(c.at(only_alpha, 0), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += " * ";
        out += dk_shader_item_to_str(c.at(only_alpha, 2), with_alpha, only_alpha, opt_alpha, first_cycle, true);
    } else if (do_mix) {
        out += "mix(";
        out += dk_shader_item_to_str(c.at(only_alpha, 1), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += ", ";
        out += dk_shader_item_to_str(c.at(only_alpha, 0), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += ", ";
        out += dk_shader_item_to_str(c.at(only_alpha, 2), with_alpha, only_alpha, opt_alpha, first_cycle, true);
        out += ")";
    } else {
        out += "(";
        out += dk_shader_item_to_str(c.at(only_alpha, 0), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += " - ";
        out += dk_shader_item_to_str(c.at(only_alpha, 1), with_alpha, only_alpha, opt_alpha, first_cycle, false);
        out += ") * ";
        out += dk_shader_item_to_str(c.at(only_alpha, 2), with_alpha, only_alpha, opt_alpha, first_cycle, true);
        out += " + ";
        out += dk_shader_item_to_str(c.at(only_alpha, 3), with_alpha, only_alpha, opt_alpha, first_cycle, false);
    }
    return new prism::ContextTypes{ out };
}

} // namespace

VertexLayout DescribeVertices(const CCFeatures& cc) {
    VertexLayout layout;
    layout.components = { 4, 1, cc.usedTextures[0] ? uint8_t{ 2 } : uint8_t{ 0 },
                          cc.usedTextures[1] ? uint8_t{ 2 } : uint8_t{ 0 },
                          cc.opt_shade || cc.opt_lighting ? (cc.opt_alpha ? uint8_t{ 4 } : uint8_t{ 3 })
                                                          : uint8_t{ 0 } };
    for (size_t location = 0; location < layout.components.size(); ++location) {
        layout.offsets[location] = layout.stride;
        layout.stride += layout.components[location] * sizeof(float);
    }
    return layout;
}

std::string BuildShader(const CCFeatures& cc, bool vertex, const std::string& source, prism::IncludeFunc includes,
                        bool srgb) {
    prism::Processor processor;
    prism::ContextItems context = {
        { "BACKEND", "deko3d" },
        { "BACKEND_DEKO3D", true },
        { "srgb_mode", srgb },
        { "BACKEND_OPENGL", false },
        { "BACKEND_VULKAN", false },
        { "BACKEND_METAL", false },
        { "BACKEND_DIRECTX", false },
        { "VERTEX_SHADER", vertex ? 1 : 0 },
        { "o_c", M_ARRAY(cc.c, int, 2, 2, 4) },
        { "o_alpha", cc.opt_alpha },
        { "o_inputs", cc.numInputs },
        { "o_fog", cc.opt_fog },
        { "o_texture_edge", cc.opt_texture_edge },
        { "o_noise", cc.opt_noise },
        { "o_2cyc", cc.opt_2cyc },
        { "o_alpha_threshold", cc.opt_alpha_threshold },
        { "o_invisible", cc.opt_invisible },
        { "o_grayscale", cc.opt_grayscale },
        { "o_prim_depth", cc.opt_prim_depth },
        { "o_mip_lod", cc.opt_mip_lod },
        { "o_uses_lod",
          cc.opt_mip_lod || cc.uses_lod_frac || (cc.opt_tex_lod && cc.usedTextures[0] && cc.usedTextures[1]) },
        { "o_two_tile_lod", cc.opt_tex_lod && !cc.opt_mip_lod && cc.usedTextures[0] && cc.usedTextures[1] },
        { "o_shade", cc.opt_shade },
        { "o_lighting", cc.opt_lighting },
        { "o_point_lighting", cc.opt_point_lighting },
        { "o_texgen", cc.opt_texgen },
        { "o_texgen_linear", cc.opt_texgen_linear },
        { "o_textures", M_ARRAY(cc.usedTextures, bool, 2) },
        { "o_palette", M_ARRAY(cc.used_palette, bool, 2) },
        { "o_masks", M_ARRAY(cc.used_masks, bool, 2) },
        { "o_blend", M_ARRAY(cc.used_blend, bool, 2) },
        { "o_clamp", M_ARRAY(cc.clamp, bool, 2, 2) },
        { "o_do_mix", M_ARRAY(cc.do_mix, bool, 2, 2) },
        { "o_do_single", M_ARRAY(cc.do_single, bool, 2, 2) },
        { "o_do_multiply", M_ARRAY(cc.do_multiply, bool, 2, 2) },
        { "o_color_alpha_same", M_ARRAY(cc.color_alpha_same, bool, 2) },
        { "o_three_point_filtering", true },
        { "FILTER_THREE_POINT", FILTER_THREE_POINT },
        { "FILTER_LINEAR", FILTER_LINEAR },
        { "FILTER_NONE", FILTER_NONE },
        { "SHADER_0", SHADER_0 },
        { "SHADER_INPUT_1", SHADER_INPUT_1 },
        { "SHADER_INPUT_2", SHADER_INPUT_2 },
        { "SHADER_INPUT_3", SHADER_INPUT_3 },
        { "SHADER_INPUT_4", SHADER_INPUT_4 },
        { "SHADER_INPUT_5", SHADER_INPUT_5 },
        { "SHADER_INPUT_6", SHADER_INPUT_6 },
        { "SHADER_INPUT_7", SHADER_INPUT_7 },
        { "SHADER_TEXEL0", SHADER_TEXEL0 },
        { "SHADER_TEXEL0A", SHADER_TEXEL0A },
        { "SHADER_TEXEL1", SHADER_TEXEL1 },
        { "SHADER_TEXEL1A", SHADER_TEXEL1A },
        { "SHADER_1", SHADER_1 },
        { "SHADER_COMBINED", SHADER_COMBINED },
        { "SHADER_NOISE", SHADER_NOISE },
        { "append_formula", (InvokeFunc)dk_append_formula },
    };
    processor.populate(context);
    processor.load(source);
    processor.bind_include_loader(includes);
    return processor.process();
}

} // namespace Fast::Deko3dGpu
