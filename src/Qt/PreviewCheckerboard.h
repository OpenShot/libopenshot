// Copyright (c) 2026 OpenShot Studios, LLC
// SPDX-License-Identifier: LGPL-3.0-or-later
#ifndef OPENSHOT_PREVIEW_CHECKERBOARD_H
#define OPENSHOT_PREVIEW_CHECKERBOARD_H
namespace openshot {
// Display-only: input pixels are premultiplied RGBA. No second draw or texture.
inline const char* PreviewCheckerboardShader() {
    return R"glsl(
uniform bool checker_enabled;
uniform float checker_size;
uniform vec2 checker_origin;
vec4 preview_checkerboard(vec4 pixel) {
    if (!checker_enabled || pixel.a >= 1.0) return pixel;
    vec2 cell = floor(vec2(gl_FragCoord.x - checker_origin.x,
                          checker_origin.y - gl_FragCoord.y) / checker_size);
    float shade = mix(160.0 / 255.0, 208.0 / 255.0, mod(cell.x + cell.y, 2.0));
    return vec4(pixel.rgb + vec3(shade) * (1.0 - pixel.a), 1.0);
}
)glsl";
}
}
#endif
