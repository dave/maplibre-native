in vec2 v_pos;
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
