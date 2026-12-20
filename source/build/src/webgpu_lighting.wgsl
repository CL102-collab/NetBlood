// SPDX-License-Identifier: GPL-2.0-only
// Mirrors the world reconstruction, attenuation and shadow filtering in realtime_lighting.glsl.

@group(0) @binding(4) var shadowAtlas: texture_depth_2d;

fn shadowVisibility(lightIndex: u32, fromLight: vec3f, radius: f32, diffuse: f32) -> f32 {
    if (effects.lightParams.y < 0.5) { return 1.0; }
    let a = abs(fromLight);
    var face: vec3f;
    var faceIndex: u32;
    if (a.x >= a.y && a.x >= a.z) {
        if (fromLight.x > 0.0) {
            faceIndex = 0u;
            face = vec3f(-fromLight.z, -fromLight.y, a.x);
        } else {
            faceIndex = 1u;
            face = vec3f(fromLight.z, -fromLight.y, a.x);
        }
    } else if (a.y >= a.z) {
        if (fromLight.y > 0.0) {
            faceIndex = 2u;
            face = vec3f(fromLight.x, fromLight.z, a.y);
        } else {
            faceIndex = 3u;
            face = vec3f(fromLight.x, -fromLight.z, a.y);
        }
    } else if (fromLight.z > 0.0) {
        faceIndex = 4u;
        face = vec3f(fromLight.x, -fromLight.y, a.z);
    } else {
        faceIndex = 5u;
        face = vec3f(-fromLight.x, -fromLight.y, a.z);
    }

    let faceSize = effects.lightParams.z;
    let faceOrigin = vec2f(f32(lightIndex), f32(faceIndex)) * faceSize;
    let facePixel = (face.xy / max(face.z, 0.000001) * 0.5 + 0.5) * faceSize;
    let receiver = length(fromLight) / radius;
    let bias = (0.35 + 1.25 * (1.0 - diffuse)) / faceSize;
    var visibility = 0.0;
    for (var y = -1; y <= 1; y++) {
        for (var x = -1; x <= 1; x++) {
            let pixel = clamp(facePixel + vec2f(f32(x), f32(y)), vec2f(0.5), vec2f(faceSize - 0.5));
            let depth = textureLoad(shadowAtlas, vec2i(faceOrigin + pixel), 0);
            visibility += select(0.0, 1.0, receiver - bias <= depth);
        }
    }
    return visibility / 9.0;
}

fn realtimeLighting(pixel: vec2f) -> vec3f {
    let depth = worldEffectDepth(pixel, 0u);
    if (depth >= 0.999999 || depth <= 0.0) { return vec3f(0.0); }

    let eye = worldEffectPosition(pixel, depth);
    let position = (effects.eyeToWorld * vec4f(eye, 1.0)).xyz;
    let dx = (effects.eyeToWorld * vec4f(worldEffectDerivative(pixel, vec2f(1.0, 0.0), eye, 0u), 0.0)).xyz;
    let dy = (effects.eyeToWorld * vec4f(worldEffectDerivative(pixel, vec2f(0.0, 1.0), eye, 0u), 0.0)).xyz;
    if (length(dx) < 1e-20 || length(dy) < 1e-20) { return vec3f(0.0); }
    var normal = cross(normalize(dx), normalize(dy));
    if (length(normal) < 0.00001) { return vec3f(0.0); }
    normal = normalize(normal);
    if (dot(normal, position - effects.eyeToWorld[3].xyz) > 0.0) { normal = -normal; }

    var illumination = vec3f(0.0);
    for (var i = 0u; i < u32(effects.lightParams.x); i++) {
        let light = effects.lights[i];
        let toLight = light.positionRadius.xyz - position;
        let distance = length(toLight);
        let radius = light.positionRadius.w;
        if (distance >= radius || distance < 0.000001) { continue; }
        let diffuse = max(dot(normal, toLight / distance), 0.0);
        if (diffuse <= 0.0) { continue; }
        let attenuation = 1.0 - distance / radius;
        let visibility = shadowVisibility(i, -toLight, radius, diffuse);
        illumination += light.color.rgb * light.color.a * (attenuation * attenuation * diffuse * visibility);
    }
    return clamp(illumination, vec3f(0.0), vec3f(1.0));
}

@fragment
fn realtimeLightingFragment(@builtin(position) fragmentPosition: vec4f) -> @location(0) vec4f {
    return vec4f(realtimeLighting(worldEffectPixel(fragmentPosition)), 0.0);
}

struct ShadowFace {
    light: vec4f,
    face: vec4u,
};
@group(0) @binding(5) var<uniform> shadowFace: ShadowFace;

struct ShadowVertexOutput {
    @builtin(position) position: vec4f,
    @location(0) fromLight: vec3f,
};

@vertex
fn shadowVertex(@location(0) position: vec3f) -> ShadowVertexOutput {
    let p = position - shadowFace.light.xyz;
    var face: vec3f;
    switch shadowFace.face.x {
        case 0u: { face = vec3f(-p.z, -p.y, p.x); }
        case 1u: { face = vec3f(p.z, -p.y, -p.x); }
        case 2u: { face = vec3f(p.x, p.z, p.y); }
        case 3u: { face = vec3f(p.x, -p.z, -p.y); }
        case 4u: { face = vec3f(p.x, -p.y, p.z); }
        default: { face = vec3f(-p.x, -p.y, -p.z); }
    }
    let farPlane = shadowFace.light.w;
    let nearPlane = max(0.001, farPlane / 4096.0);
    let z = farPlane * (face.z - nearPlane) / (farPlane - nearPlane);
    // WebGPU maps NDC +Y to the top of the atlas. Flip clip Y to preserve the
    // face coordinates used by the shared shadow algorithm when loading texels.
    return ShadowVertexOutput(vec4f(face.x, -face.y, z, face.z), p);
}

@fragment
fn shadowFragment(@location(0) fromLight: vec3f) -> @builtin(frag_depth) f32 {
    return min(length(fromLight) / shadowFace.light.w, 1.0);
}
