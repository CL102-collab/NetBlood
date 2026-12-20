// SPDX-License-Identifier: GPL-2.0-only
// WebGPU world effects. Contact shading mirrors ambient_occlusion.glsl.

struct WorldEffectLight {
    positionRadius: vec4f,
    color: vec4f,
}

// Match the 400-byte uniform layout in webgpu_renderer.cpp.
struct WorldEffects {
    projection: vec4f,
    depth: vec4f,
    viewport: vec4f,
    targetInfo: vec4f, // inverse size, AO strength, has voxel IDs
    eyeToWorld: mat4x4f,
    lightParams: vec4f,
    lights: array<WorldEffectLight, 8>,
}

@group(0) @binding(0) var<uniform> effects: WorldEffects;
@group(0) @binding(1) var sceneDepth: texture_depth_2d;
@group(0) @binding(2) var sceneStencil: texture_2d<u32>;
@group(0) @binding(3) var sceneVoxelIds: texture_2d<u32>;

const worldStencilBit = 0x80u;
const voxelStencilBit = 0x40u;
const emitterStencilBit = 0x20u;

@vertex
fn worldEffectsVertex(@builtin(vertex_index) vertexIndex: u32) -> @builtin(position) vec4f {
    let corner = vec2f(f32((vertexIndex << 1u) & 2u), f32(vertexIndex & 2u));
    return vec4f(corner * 2.0 - 1.0, 0.0, 1.0);
}

fn worldEffectSize() -> vec2f {
    // Recover exact dimensions so the reciprocal cannot shift an edge pixel
    // away from its half-integer center before testing the viewport bounds.
    return round(vec2f(1.0) / effects.targetInfo.xy);
}

fn worldEffectPixel(fragmentPosition: vec4f) -> vec2f {
    // Polymost reconstructs positions in its bottom-left viewport coordinates.
    return vec2f(fragmentPosition.x, worldEffectSize().y - fragmentPosition.y);
}

fn worldEffectTexel(pixel: vec2f) -> vec2i {
    return vec2i(i32(pixel.x), i32(worldEffectSize().y - pixel.y));
}

fn worldEffectInside(pixel: vec2f) -> bool {
    return all(pixel >= max(effects.viewport.xy, vec2f(0.5))) &&
           all(pixel < min(effects.viewport.xy + effects.viewport.zw, worldEffectSize()));
}

fn worldEffectDepth(pixel: vec2f, excludedMask: u32) -> f32 {
    if !worldEffectInside(pixel) { return 1.0; }
    let texel = worldEffectTexel(pixel);
    let stencil = textureLoad(sceneStencil, texel, 0).r;
    if (stencil & (worldStencilBit | excludedMask)) != worldStencilBit { return 1.0; }
    return textureLoad(sceneDepth, texel, 0);
}

fn worldEffectPosition(pixel: vec2f, depth: f32) -> vec3f {
    let ndc = (pixel - effects.viewport.xy) / effects.viewport.zw * 2.0 - 1.0;
    // The Polymost camera looks along positive eye Z, which is also clip W.
    let z = effects.depth.y / (2.0 * depth - 1.0 - effects.depth.x);
    return vec3f((ndc - effects.projection.zw) * z / effects.projection.xy, z);
}

fn worldEffectDerivative(pixel: vec2f, stepPixel: vec2f, position: vec3f, excludedMask: u32) -> vec3f {
    let beforeDepth = worldEffectDepth(pixel - stepPixel, excludedMask);
    let afterDepth = worldEffectDepth(pixel + stepPixel, excludedMask);
    if beforeDepth >= 0.999999 && afterDepth >= 0.999999 { return vec3f(0.0); }
    if beforeDepth >= 0.999999 { return worldEffectPosition(pixel + stepPixel, afterDepth) - position; }
    if afterDepth >= 0.999999 { return position - worldEffectPosition(pixel - stepPixel, beforeDepth); }
    let before = position - worldEffectPosition(pixel - stepPixel, beforeDepth);
    let after = worldEffectPosition(pixel + stepPixel, afterDepth) - position;
    // Prefer the neighbor on the same side of a foreground silhouette.
    return select(after, before, abs(before.z) < abs(after.z));
}

fn ambientVoxelId(pixel: vec2f) -> u32 {
    if effects.targetInfo.w == 0.0 { return 0u; }
    let texel = worldEffectTexel(pixel);
    if (textureLoad(sceneStencil, texel, 0).r & voxelStencilBit) == 0u { return 0u; }
    return textureLoad(sceneVoxelIds, texel, 0).r;
}

fn ambientOcclusion(pixel: vec2f) -> f32 {
    let depth = worldEffectDepth(pixel, emitterStencilBit);
    if depth >= 0.999999 || depth <= 0.0 { return 1.0; }

    let position = worldEffectPosition(pixel, depth);
    let dx = worldEffectDerivative(pixel, vec2f(1.0, 0.0), position, emitterStencilBit);
    let dy = worldEffectDerivative(pixel, vec2f(0.0, 1.0), position, emitterStencilBit);
    let dxLength = length(dx);
    let dyLength = length(dy);
    if dxLength < 1e-20 || dyLength < 1e-20 { return 1.0; }

    // Relative tangent lengths remain stable when the viewport changes size.
    var normal = cross(dx / dxLength, dy / dyLength);
    let normalLength = length(normal);
    if normalLength < 0.00001 { return 1.0; }
    normal /= normalLength;
    if dot(normal, position) > 0.0 { normal = -normal; }

    let radius = effects.depth.z;
    var radiusPixels = 0.5 * effects.viewport.zw * effects.projection.xy * radius / position.z;
    radiusPixels *= min(1.0, 64.0 / max(radiusPixels.x, radiusPixels.y));
    let centerId = ambientVoxelId(pixel);
    var occlusion = 0.0;
    for (var direction = 0; direction < 8; direction++) {
        let angle = f32(direction) * 0.78539816339;
        let ray = vec2f(cos(angle), sin(angle)) * radiusPixels;
        for (var ring = 0; ring < 2; ring++) {
            let scale = select(0.80, 0.35, ring == 0);
            let samplePixel = floor(pixel + ray * scale) + 0.5;
            let sampleDepth = worldEffectDepth(samplePixel, emitterStencilBit);
            if sampleDepth >= 0.999999 || sampleDepth <= 0.0 { continue; }
            if centerId != 0u && ambientVoxelId(samplePixel) == centerId { continue; }

            let delta = worldEffectPosition(samplePixel, sampleDepth) - position;
            let distanceToSample = length(delta);
            if distanceToSample <= radius * 0.001 || distanceToSample >= radius { continue; }
            let falloff = 1.0 - distanceToSample / radius;
            let horizon = max(dot(normal, delta / distanceToSample) - effects.depth.w, 0.0);
            occlusion += horizon * falloff * falloff;
        }
    }
    return clamp(1.0 - effects.targetInfo.z * occlusion / 16.0, 0.35, 1.0);
}

@fragment
fn ambientOcclusionFragment(@builtin(position) position: vec4f) -> @location(0) vec4f {
    return vec4f(vec3f(ambientOcclusion(worldEffectPixel(position))), 1.0);
}
