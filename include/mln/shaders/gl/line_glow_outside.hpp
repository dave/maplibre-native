#pragma once

#include <mln/shaders/gl/line_glow_blur.hpp>

namespace mln {
namespace shaders {

template <>
struct ShaderSource<BuiltIn::LineGlowCoverageShader, gfx::Backend::Type::OpenGL> {
    static constexpr const char* name = "LineGlowCoverageShader";
    static constexpr const char* vertex = R"(layout (location = 0) in vec2 a_pos;
layout (std140) uniform LineGlowCoverageUBO {
    highp mat4 u_matrix;
};
void main() {
    gl_Position = u_matrix * vec4(a_pos, 0.0, 1.0);
}
)";
    static constexpr const char* fragment = R"(void main() {
    fragColor = vec4(1.0);
}
)";
};

template <>
struct ShaderSource<BuiltIn::LineGlowOutsideShader, gfx::Backend::Type::OpenGL> {
    static constexpr const char* name = "LineGlowOutsideShader";
    static constexpr auto vertex = ShaderSource<BuiltIn::LineGlowBlurShader, gfx::Backend::Type::OpenGL>::vertex;
    static constexpr const char* fragment = R"(in vec2 v_pos;
uniform sampler2D u_image;
uniform sampler2D u_coverage;
layout (std140) uniform LineGlowBlurUBO {
    highp float u_step_x;
    highp float u_step_y;
    highp float u_sigma;
    highp float u_opacity;
};
void main() {
    fragColor = texture(u_image, v_pos) * (1.0 - texture(u_coverage, v_pos).a) * u_opacity;
#ifdef OVERDRAW_INSPECTOR
    fragColor = vec4(0.0);
#endif
}
)";
};

} // namespace shaders
} // namespace mln
