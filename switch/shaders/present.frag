#version 460
/* Shows the game's picture on the screen. mode: 0 and 1 use the sampler as it
 * is (nearest or linear), 2 also sharpens. */
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
layout(binding = 0) uniform sampler2D picture;
layout(std140, binding = 0) uniform Params { vec2 texel; float mode; float bgr; };
void main() {
    vec3 c = texture(picture, uv).rgb;
    if (mode > 1.5) {
        vec3 n = texture(picture, uv - vec2(0.0, texel.y)).rgb, s = texture(picture, uv + vec2(0.0, texel.y)).rgb;
        vec3 w = texture(picture, uv - vec2(texel.x, 0.0)).rgb, e = texture(picture, uv + vec2(texel.x, 0.0)).rgb;
        vec3 lo = min(c, min(min(n, s), min(w, e))), hi = max(c, max(max(n, s), max(w, e)));
        c = clamp(c + (c * 4.0 - n - s - w - e) * 0.25, lo, hi); /* no halos */
    }
    color = vec4(bgr > 0.5 ? c.bgr : c, 1.0);
}
