// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#version 450

layout (location = 0) in vec2 uv;
layout (location = 0) out vec4 color;

layout (binding = 0) uniform sampler2D texSampler[2];

layout (push_constant) uniform settings {
    float gamma;
    bool hdr;
    // Above 0, the picture is sharpened by so much (up to 1): for one that is shown larger
    // than it was drawn, which blurs it.
    float sharpen;
    // The target encodes what it is given for display by itself (an sRGB image): it has to be
    // given linear light, or the picture would be encoded twice.
    bool linear_out;
    vec4 source_uv;
    vec4 overlay_uv;
    bool has_overlay;
    bool srgb_input;
    float deband;
} pp;

const float cutoff = 0.0031308, a = 1.055, b = 0.055, d = 12.92;
vec3 gamma(vec3 rgb) {
    return mix(
        a * pow(rgb, vec3(1.0 / (2.4 + 1.0 - pp.gamma))) - b,
        d * rgb / pp.gamma,
        lessThan(rgb, vec3(cutoff))
    );
}

// Interleaved gradient noise for blue-noise-like per-pixel sampling and dithering.
float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

vec3 sample_eye_srgb(vec2 at) {
    vec2 half_texel = 0.5 / vec2(textureSize(texSampler[0], 0));
    at = clamp(at, pp.source_uv.zw + half_texel,
               pp.source_uv.zw + pp.source_uv.xy - half_texel);
    vec3 rgb = textureLod(texSampler[0], at, 0.0).rgb;
    if (pp.srgb_input && !pp.hdr) {
        rgb = mix(pow(max(rgb + b, 0.0) / a, vec3(2.4)), rgb / d,
                  lessThan(rgb, vec3(d * cutoff)));
    }
    return gamma(rgb);
}

vec3 deband_eye_srgb(vec2 source, vec3 center) {
    vec2 texel = 1.0 / vec2(textureSize(texSampler[0], 0));
    float h1 = ign(gl_FragCoord.xy);
    float h2 = ign(gl_FragCoord.xy + vec2(17.0, 31.0));
    float ang = h1 * 6.2831853;
    float dist = (0.25 + 0.75 * h2) * 16.0 * pp.deband;
    vec2 o1 = vec2(cos(ang), sin(ang)) * dist * texel;
    vec2 o2 = vec2(-o1.y, o1.x);

    vec3 s0 = sample_eye_srgb(source + o1);
    vec3 s1 = sample_eye_srgb(source - o1);
    vec3 s2 = sample_eye_srgb(source + o2);
    vec3 s3 = sample_eye_srgb(source - o2);

    vec3 avg = 0.25 * (s0 + s1 + s2 + s3);
    vec3 max_diff = max(max(abs(s0 - center), abs(s1 - center)),
                        max(abs(s2 - center), abs(s3 - center)));
    vec3 avg_diff = abs(avg - center);

    float thresh = (6.0 / 255.0) * pp.deband;
    float md = max(max(max_diff.r, max_diff.g), max_diff.b);
    float ad = max(max(avg_diff.r, avg_diff.g), avg_diff.b);
    float w = smoothstep(thresh, thresh * 0.25, md) *
              smoothstep(thresh * 0.75, 0.0, ad);
    vec3 out_rgb = mix(center, avg, w);

    // Subtle triangular-PDF dither to prevent downstream encoder/8-bit re-banding.
    float dither_amp = pp.linear_out ? (0.20 / 255.0) : (0.50 / 255.0);
    out_rgb += (h1 + h2 - 1.0) * dither_amp * pp.deband;
    return clamp(out_rgb, 0.0, 1.0);
}

// Compose in the source color space before gamma conversion, including sharpening taps.
vec4 composed(vec2 at) {
    vec2 half_texel = 0.5 / vec2(textureSize(texSampler[0], 0));
    at = clamp(at, pp.source_uv.zw + half_texel,
               pp.source_uv.zw + pp.source_uv.xy - half_texel);
    vec4 result = textureLod(texSampler[0], at, 0.0);
    if (pp.srgb_input && !pp.hdr) {
        result.rgb = mix(pow(max(result.rgb + b, 0.0) / a, vec3(2.4)), result.rgb / d,
                         lessThan(result.rgb, vec3(d * cutoff)));
    }
    if (pp.has_overlay) {
        vec2 overlay_at = at * pp.overlay_uv.xy + pp.overlay_uv.zw;
        if (all(greaterThanEqual(overlay_at, vec2(0.0))) &&
            all(lessThanEqual(overlay_at, vec2(1.0)))) {
            vec4 over = textureLod(texSampler[1], overlay_at, 0.0);
            result.rgb = over.rgb + result.rgb * (1.0 - clamp(over.a, 0.0, 1.0));
        }
    }
    return result;
}

vec3 shown(vec2 at) {
    vec3 rgb = composed(at).rgb;
    return pp.hdr ? rgb : gamma(rgb);
}

void main() {
    vec2 source = uv * pp.source_uv.xy + pp.source_uv.zw;
    vec4 color_linear = composed(source);
    vec3 here = pp.hdr ? color_linear.rgb : gamma(color_linear.rgb);
    if (pp.deband > 0.0 && !pp.hdr) {
        vec3 eye_srgb = sample_eye_srgb(source);
        vec3 debanded = deband_eye_srgb(source, eye_srgb);
        if (pp.has_overlay) {
            vec2 overlay_at = source * pp.overlay_uv.xy + pp.overlay_uv.zw;
            if (all(greaterThanEqual(overlay_at, vec2(0.0))) &&
                all(lessThanEqual(overlay_at, vec2(1.0)))) {
                vec4 over = textureLod(texSampler[1], overlay_at, 0.0);
                // Preserve crisp UI overlay alpha over the debanded eye background.
                vec3 deband_lin = mix(pow((debanded + 0.055) / 1.055, vec3(2.4)), debanded / 12.92,
                                      lessThanEqual(debanded, vec3(0.04045)));
                here = gamma(over.rgb + deband_lin * (1.0 - clamp(over.a, 0.0, 1.0)));
            } else {
                here = debanded;
            }
        } else {
            here = debanded;
        }
    }
    if (pp.sharpen > 0.0) {
        // Contrast adaptive sharpening: a pixel is pushed away from the four next to it, the
        // more the less they differ already, and never beyond black or white.
        vec2 texel = 1.0 / vec2(textureSize(texSampler[0], 0));
        vec3 above = shown(source - vec2(0.0, texel.y));
        vec3 below = shown(source + vec2(0.0, texel.y));
        vec3 left = shown(source - vec2(texel.x, 0.0));
        vec3 right = shown(source + vec2(texel.x, 0.0));
        vec3 darkest = min(min(min(above, below), min(left, right)), here);
        vec3 brightest = max(max(max(above, below), max(left, right)), here);
        vec3 room = sqrt(clamp(min(darkest, 1.0 - brightest) / max(brightest, vec3(1e-5)),
                               0.0, 1.0));
        vec3 weight = room * (-1.0 / mix(8.0, 5.0, clamp(pp.sharpen, 0.0, 1.0)));
        here = clamp(((above + below + left + right) * weight + here) / (1.0 + 4.0 * weight),
                     0.0, 1.0);
    }
    if (pp.linear_out && !pp.hdr) {
        // Back to linear light, by the curve the target encodes with.
        here = mix(pow((here + 0.055) / 1.055, vec3(2.4)), here / 12.92,
                   lessThanEqual(here, vec3(0.04045)));
    }
    color = vec4(here, color_linear.a);
}
