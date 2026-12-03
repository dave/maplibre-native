// Generated code, do not modify this file!
#pragma once
#include <mln/shaders/shader_source.hpp>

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

} // namespace shaders
} // namespace mln
