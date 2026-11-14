#version 120

// SFML's built-in vertex shader passes the texture coordinate in gl_TexCoord[0]
// and the vertex colour in gl_Color.
uniform sampler2D texture;   // set to sf::Shader::CurrentTexture
uniform vec2 resolution;     // texture size in pixels

float luma(vec3 c) {
    return dot(c, vec3(0.299, 0.587, 0.114));
}

void main() {
    vec2 uv = gl_TexCoord[0].xy;
    vec2 px = 1.0 / resolution;   // size of one texel in texture coordinates

    vec4 center = texture2D(texture, uv);
    float lC  = luma(center.rgb);
    float lNW = luma(texture2D(texture, uv + vec2(-1.0, -1.0) * px).rgb);
    float lNE = luma(texture2D(texture, uv + vec2( 1.0, -1.0) * px).rgb);
    float lSW = luma(texture2D(texture, uv + vec2(-1.0,  1.0) * px).rgb);
    float lSE = luma(texture2D(texture, uv + vec2( 1.0,  1.0) * px).rgb);

    float lMin = min(lC, min(min(lNW, lNE), min(lSW, lSE)));
    float lMax = max(lC, max(max(lNW, lNE), max(lSW, lSE)));

    // little contrast around this pixel: not an edge, leave it alone
    if (lMax - lMin < max(0.0312, lMax * 0.125)) {
        gl_FragColor = center * gl_Color;
        return;
    }

    // direction along the edge (perpendicular to the brightness gradient)
    vec2 dir = vec2(-((lNW + lNE) - (lSW + lSE)),
                     ((lNW + lSW) - (lNE + lSE)));
    float reduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
    float rcpMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + reduce);
    dir = clamp(dir * rcpMin, vec2(-8.0), vec2(8.0)) * px;

    // blend samples taken along the edge: a short blur (A) and a longer one (B)
    vec4 a = 0.5 * (texture2D(texture, uv + dir * (1.0 / 3.0 - 0.5)) +
                    texture2D(texture, uv + dir * (2.0 / 3.0 - 0.5)));
    vec4 b = a * 0.5 + 0.25 * (texture2D(texture, uv - dir * 0.5) +
                               texture2D(texture, uv + dir * 0.5));

    // if the long blur picked up colours from outside the local range, use the short one
    float lB = luma(b.rgb);
    gl_FragColor = ((lB < lMin || lB > lMax) ? a : b) * gl_Color;
}
