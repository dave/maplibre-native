// Generated code, do not modify this file!
#pragma once
#include <mln/shaders/shader_source.hpp>

namespace mln {
namespace shaders {

template <>
struct ShaderSource<BuiltIn::LineGlowOutsideShader, gfx::Backend::Type::OpenGL> {
    static constexpr const char* name = "LineGlowOutsideShader";
    static constexpr const char* vertex = R"(layout (location = 0) in vec2 a_pos;
out vec2 v_pos;

void main() {
    gl_Position = vec4(a_pos.x * 2.0 - 1.0, 1.0 - a_pos.y * 2.0, 0.0, 1.0);

    v_pos.x = a_pos.x;
    v_pos.y = 1.0 - a_pos.y;
}
)";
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
