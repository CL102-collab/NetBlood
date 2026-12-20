// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 NBlood contributors.
// Derived from the WebGL variants of vulkan_polymost.vert and .frag.

// Keep the member order and 576-byte layout identical to NativeUniforms.
struct NativeUniforms {
    modelView: mat4x4f,
    projection: mat4x4f,
    textureMatrix: array<mat4x4f, 3>,
    rotation: mat4x4f,
    texturePosSize: vec4f,
    halfTexelPalswapPos: vec4f,
    palswapSizeClamp: vec4f,
    shadeNumVis: vec4f,
    fog: vec4f,
    fogColor: vec4f,
    effects: vec4f,
    npot: vec4f,
    correction: vec4f,
    misc: vec4f,
    fixedState: vec4f,
    voxelId: vec4u,
}

@group(0) @binding(0) var<uniform> u: NativeUniforms;
@group(1) @binding(0) var surfaceTexture: texture_2d<f32>;
@group(1) @binding(1) var surfaceSampler: sampler;
@group(1) @binding(2) var palswapTexture: texture_2d<f32>;
@group(1) @binding(3) var palswapSampler: sampler;
@group(1) @binding(4) var paletteTexture: texture_2d<f32>;
@group(1) @binding(5) var paletteSampler: sampler;
@group(1) @binding(6) var detailTexture: texture_2d<f32>;
@group(1) @binding(7) var detailSampler: sampler;
@group(1) @binding(8) var glowTexture: texture_2d<f32>;
@group(1) @binding(9) var glowSampler: sampler;

struct VertexInput {
    @location(0) position: vec4f,
    @location(1) color: vec4f,
    @location(2) texcoord0: vec4f,
    @location(3) texcoord3: vec4f,
    @location(4) texcoord4: vec4f,
}

struct VertexOutput {
    @builtin(position) position: vec4f,
    @location(0) color: vec4f,
    @location(1) distance: f32,
    @location(2) fogDistance: f32,
    @location(3) texcoord0: vec4f,
    @location(4) texcoord3: vec4f,
    @location(5) texcoord4: vec4f,
}

@vertex
fn vs_main(input: VertexInput) -> VertexOutput {
    let polymost = u.misc.w == 1.0;
    let vertex = select(input.position, u.rotation * input.position, polymost);
    let eyePosition = u.modelView * vertex;
    // Polymost and Duke64 receive a precomposed projection * modelView.
    var clipPosition = u.projection * select(eyePosition, vertex, polymost || u.misc.w == 4.0);
    if u.misc.w == 3.0 {
        clipPosition = input.position; // glsurface already submits clip coordinates.
    }

    var output: VertexOutput;
    output.position = vec4f(clipPosition.xy, (clipPosition.z + clipPosition.w) * 0.5, clipPosition.w);
    output.texcoord0 = u.textureMatrix[0] * input.texcoord0;
    if polymost {
        output.texcoord0 = mix(output.texcoord0, output.texcoord0.yxzw, u.effects.y);
    }
    output.texcoord3 = u.textureMatrix[1] * input.texcoord3;
    output.texcoord4 = u.textureMatrix[2] * input.texcoord4;
    if u.misc.w == 3.0 || u.misc.w == 4.0 {
        output.texcoord0 = input.texcoord0;
    }
    output.fogDistance = abs(eyePosition.z / eyePosition.w);
    output.distance = input.position.z;
    output.color = input.color;
    return output;
}

const basepalScale = 255.0 / 256.0;
const basepalOffset = 0.5 / 256.0;
const zeroOne = vec2f(0.0, 1.0);
const luma709 = vec4f(0.2126, 0.7152, 0.0722, 0.0);

fn colorCorrection(color: vec4f) -> vec4f {
    let correction = u.correction;
    let cc = vec4f(correction.x - 1.0, 0.5 * -(correction.y - 1.0), -(correction.z - 1.0), 1.0);
    return mat4x4f(zeroOne.yxxx, zeroOne.xyxx, zeroOne.xxyx, cc.xxxw)
           * mat4x4f(correction.ywww, correction.wyww, correction.wwyw, cc.yyyw)
           * mat4x4f((luma709.xxxw * cc.z) + correction.zwww,
                      (luma709.yyyw * cc.z) + correction.wzww,
                      (luma709.zzzw * cc.z) + correction.wwzw,
                      zeroOne.xxxy)
           * color;
}

fn npotCoordinate(original: vec2f) -> vec2f {
    var coord = mix(original, original.yx, u.effects.y);
    // GLSL mod rounds the quotient down, including for negative coordinates.
    let modY = coord.y - u.npot.y * floor(coord.y / u.npot.y);
    coord = vec2f(floor(modY) * u.npot.x + coord.x, floor(coord.y * u.npot.w) + modY);
    return mix(original, mix(coord, coord.yx, u.effects.y), u.npot.z);
}

fn polymostColor(input: VertexOutput) -> vec4f {
    let newCoord = npotCoordinate(input.texcoord0.xy);
    var texCoord = mix(fract(newCoord), clamp(newCoord, vec2f(0.0), vec2f(1.0)), u.palswapSizeClamp.zw);
    texCoord = clamp(u.texturePosSize.zw * texCoord, u.halfTexelPalswapPos.xy,
                     u.texturePosSize.zw - u.halfTexelPalswapPos.xy);
    var color = textureSampleGrad(surfaceTexture, surfaceSampler, u.texturePosSize.xy + texCoord,
                                  dpdx(input.texcoord0.xy), dpdy(input.texcoord0.xy));

    let shade = clamp(u.shadeNumVis.x + clamp(u.shadeNumVis.w * input.distance
                      - 0.5 * u.misc.y, 0.0, u.shadeNumVis.y), 0.0, u.shadeNumVis.y - 1.0);
    let shadeFrac = fract(shade);
    let colorIndex = textureSample(palswapTexture, palswapSampler, vec2f(color.r, floor(shade) * u.shadeNumVis.z)
                         * u.palswapSizeClamp.xy + u.halfTexelPalswapPos.zw).r
                     * basepalScale + basepalOffset;
    let colorIndexNext = textureSample(palswapTexture, palswapSampler, u.palswapSizeClamp.xy
                             * vec2f(color.r, (floor(shade) + 1.0) * u.shadeNumVis.z)
                             + u.halfTexelPalswapPos.zw).r
                         * basepalScale + basepalOffset;
    let palettedColor = textureSample(paletteTexture, paletteSampler, vec2f(colorIndex, 0.0));
    let palettedColorNext = textureSample(paletteTexture, paletteSampler, vec2f(colorIndexNext, 0.0));
    let palettedRgb = mix(palettedColor.rgb, palettedColorNext.rgb, shadeFrac * u.misc.y);
    var fullbright = mix(u.effects.y * palettedColor.a, 0.0, u.effects.x);
    color = mix(color, vec4f(palettedRgb, 1.0 - floor(color.r)), u.effects.y);

    var detailColor = textureSample(detailTexture, detailSampler, input.texcoord3.xy);
    detailColor = mix(vec4f(1.0), 2.0 * detailColor, u.effects.z * detailColor.a);
    color = mix(vec4f(color.rgb * detailColor.rgb, color.a), vec4f(1.0), u.effects.x);
    var rgb = mix(input.color.rgb * color.rgb, color.rgb, fullbright);

    fullbright = clamp(-(u.fog.x - 1.0), fullbright, 1.0);
    let fogFactor = clamp((u.fog.y - input.fogDistance) * u.fog.z, fullbright, 1.0);
    rgb = mix(u.fogColor.rgb, rgb, fogFactor);

    let glowColor = textureSample(glowTexture, glowSampler, npotCoordinate(input.texcoord4.xy));
    rgb = mix(rgb, glowColor.rgb, u.effects.w * glowColor.a * -(u.effects.x - 1.0));
    return colorCorrection(vec4f(pow(rgb, vec3f(u.misc.x)), color.a * input.color.a));
}

fn fixedColor(input: VertexOutput) -> vec4f {
    var color = input.color;
    if u.fixedState.x != 0.0 {
        let texel = textureSample(surfaceTexture, surfaceSampler, input.texcoord0.xy / input.texcoord0.w);
        color = select(color * texel, texel, u.fixedState.x == 2.0);
    }
    if u.fixedState.y != 0.0 {
        var fogFactor = clamp((u.fog.y - input.fogDistance) * u.fog.z, 0.0, 1.0);
        if i32(u.fixedState.w) == 0x0800 { // GL_EXP
            fogFactor = clamp(exp(-u.fog.x * input.fogDistance), 0.0, 1.0);
        } else if i32(u.fixedState.w) == 0x0801 { // GL_EXP2
            let densityDistance = u.fog.x * input.fogDistance;
            fogFactor = clamp(exp(-densityDistance * densityDistance), 0.0, 1.0);
        }
        color = vec4f(mix(u.fogColor.rgb, color.rgb, fogFactor), color.a);
    }
    return color;
}

fn videoColor(input: VertexOutput) -> vec4f {
    // Match the packed YUV conversion in animvpx.cpp.
    let yuv = textureSample(surfaceTexture, surfaceSampler, input.texcoord0.xy).rgb;
    let y = 1.1643 * (yuv.r - 0.0625);
    let cb = yuv.g - 0.5;
    let cr = yuv.b - 0.5;
    return vec4f(y + 1.5958 * cr, y - 0.39173 * cb - 0.81290 * cr, y + 2.017 * cb, 1.0);
}

fn surfaceColor(input: VertexOutput) -> vec4f {
    // Match glsurface.cpp's indexed framebuffer palette lookup.
    let color = textureSample(surfaceTexture, surfaceSampler, input.texcoord0.xy);
    let colorIndex = basepalScale * color.r + basepalOffset;
    let rgb = textureSample(paletteTexture, paletteSampler, vec2f(colorIndex, color.g)).rgb;
    return colorCorrection(vec4f(rgb, color.a));
}

fn realityColor(input: VertexOutput) -> vec4f {
    let coordinate = mix(input.texcoord0.xy, clamp(input.texcoord0.xy, vec2f(0.0), vec2f(0.999)), u.palswapSizeClamp.zw);
    let texel = textureSampleGrad(surfaceTexture, surfaceSampler, coordinate, dpdx(coordinate), dpdy(coordinate));
    let combined = vec4f(mix(u.effects.rgb, u.npot.rgb, texel.r), texel.a * input.color.a);
    return mix(texel * input.color, combined, u.misc.x);
}

fn alphaTest(alpha: f32) -> bool {
    let value = clamp(alpha, 0.0, 1.0);
    let reference = clamp(u.fog.w, 0.0, 1.0);
    switch i32(u.fixedState.z) {
        case 0x0200: { return false; }
        case 0x0201: { return value < reference; }
        case 0x0202: { return value == reference; }
        case 0x0203: { return value <= reference; }
        case 0x0204: { return value > reference; }
        case 0x0205: { return value != reference; }
        case 0x0206: { return value >= reference; }
        default: { return true; } // GL_ALWAYS
    }
}

fn shadeFragment(input: VertexOutput) -> vec4f {
    var color: vec4f;
    switch i32(u.misc.w) {
        case 1: { color = polymostColor(input); }
        case 2: { color = videoColor(input); }
        case 3: { color = surfaceColor(input); }
        case 4: { color = realityColor(input); }
        default: { color = fixedColor(input); }
    }
    if u.misc.z != 0.0 && !alphaTest(color.a) {
        discard;
    }
    return color;
}

@fragment
fn fs_main(input: VertexOutput) -> @location(0) vec4f {
    return shadeFragment(input);
}

struct VoxelOutput {
    @location(0) color: vec4f,
    @location(1) voxelId: u32,
}

@fragment
fn fs_voxel(input: VertexOutput) -> VoxelOutput {
    return VoxelOutput(shadeFragment(input), u.voxelId.x);
}
