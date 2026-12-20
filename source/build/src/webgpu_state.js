// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 NBlood contributors.
// Scene pipeline and material resources for the WebGPU submission backend.
addToLibrary({
    $NBWebGPUState: {
        comparisons: ['never', 'less', 'equal', 'less-equal', 'greater', 'not-equal', 'greater-equal', 'always'],
        topologies: ['point-list', 'line-list', null, 'line-strip', 'triangle-list', 'triangle-strip'],
        stencilOperations: {
            0: 'zero',
            0x150a: 'invert',
            0x1e01: 'replace',
            0x1e02: 'increment-clamp',
            0x1e03: 'decrement-clamp',
            0x8507: 'increment-wrap',
            0x8508: 'decrement-wrap',
        },
        // GL_SRC_COLOR through GL_SRC_ALPHA_SATURATE, in GL enum order.
        colorBlendFactors: ['src', 'one-minus-src', 'src-alpha', 'one-minus-src-alpha',
                            'dst-alpha', 'one-minus-dst-alpha', 'dst', 'one-minus-dst', 'src-alpha-saturated'],
        alphaBlendFactors: ['src-alpha', 'one-minus-src-alpha', 'src-alpha', 'one-minus-src-alpha',
                            'dst-alpha', 'one-minus-dst-alpha', 'dst-alpha', 'one-minus-dst-alpha', 'one'],
        blendOperations: ['add', 'min', 'max', null, 'subtract', 'reverse-subtract'],
        filterNearest: 0x2600,
        filterLinear: 0x2601,
        filterLinearMipmapNearest: 0x2701,
        filterNearestMipmapLinear: 0x2702,
        filterLinearMipmapLinear: 0x2703,

        initialize(renderer) {
            const {device, uniformLayout} = renderer;
            const entries = [];
            for (let unit = 0; unit < 5; unit++) {
                entries.push({binding: unit * 2, visibility: GPUShaderStage.FRAGMENT, texture: {sampleType: 'float'}});
                entries.push({binding: unit * 2 + 1, visibility: GPUShaderStage.FRAGMENT, sampler: {type: 'filtering'}});
            }
            renderer.materialLayout = device.createBindGroupLayout({entries});
            renderer.pipelineLayout = device.createPipelineLayout({bindGroupLayouts: [uniformLayout, renderer.materialLayout]});
            renderer.pipelines = new Map();
            renderer.textures = new Map();
            renderer.samplers = new Map();
            renderer.materials = new Map();
            renderer.nextTextureSerial = 1;
            const white = this.createTexture(renderer, 1, 1);
            renderer.textures.set(0, white);
            device.queue.writeTexture({texture: white.gpuTexture}, new Uint8Array([255, 255, 255, 255]), {}, [1, 1]);
        },

        cache(cache, key, value, limit) {
            if (cache.size >= limit) cache.delete(cache.keys().next().value);
            cache.set(key, value);
            return value;
        },

        blendFactor(value, factors) {
            // The shared frontend has no glBlendColor, so GL's constant stays at zero.
            if (value === 0 || value === 0x8001 || value === 0x8003) return 'zero';
            return factors[value - 0x0300] || 'one';
        },

        getPipeline(renderer, state) {
            const topology = this.topologies[state.topology];
            if (!topology) throw new RangeError(`Unsupported WebGPU primitive topology: ${state.topology}`);
            const triangles = topology.startsWith('triangle');
            if (triangles && state.cull && state.cullFace === 0x0408) return null; // GL_FRONT_AND_BACK

            let cullMode = 'none';
            if (triangles && state.cull) cullMode = state.cullFace === 0x0404 ? 'front' : 'back';
            const frontFace = state.frontFace === 0x0900 ? 'cw' : 'ccw';
            const depthCompare = state.depthTest ? this.comparisons[state.depthFunc - 0x0200] : 'always';
            const depthWriteEnabled = !!(state.depthTest && state.depthWrite);
            const depthBias = triangles && state.depthBias ? Math.trunc(state.depthBiasUnits) : 0;
            const depthBiasSlopeScale = triangles && state.depthBias ? state.depthBiasFactor : 0;
            const unclippedDepth = !!(state.depthClamp && renderer.device.features.has('depth-clip-control'));
            const colorMask = state.colorMask & 15;
            const stencilReadMask = state.stencilTest ? state.stencilCompareMask & 255 : 255;
            const stencilWriteMask = state.stencilTest ? state.stencilWriteMask & 255 : 0;
            const stencilCompare = state.stencilTest ? this.comparisons[state.stencilFunc - 0x0200] : 'always';
            const stencilFail = state.stencilTest ? this.stencilOperations[state.stencilFail] || 'keep' : 'keep';
            const stencilDepthFail = state.stencilTest ? this.stencilOperations[state.stencilDepthFail] || 'keep' : 'keep';
            const stencilPass = state.stencilTest ? this.stencilOperations[state.stencilPass] || 'keep' : 'keep';
            const blendOperation = state.blend ? this.blendOperations[state.blendEquation - 0x8006] || 'add' : '';
            const usesBlendFactors = state.blend && blendOperation !== 'min' && blendOperation !== 'max';
            const blendSrc = usesBlendFactors ? state.blendSrc : 1;
            const blendDst = usesBlendFactors ? state.blendDst : 1;
            const voxelTarget = !!renderer.voxelIdView;
            const voxelWriteMask = state.writeVoxelId ? GPUColorWrite.RED : 0;

            const key = [topology, cullMode, frontFace, depthCompare, depthWriteEnabled, depthBias, depthBiasSlopeScale,
                         unclippedDepth, colorMask, stencilReadMask, stencilWriteMask, stencilCompare, stencilFail,
                         stencilDepthFail, stencilPass, blendOperation, blendSrc, blendDst, voxelTarget, voxelWriteMask].join(':');
            const cached = renderer.pipelines.get(key);
            if (cached) return cached;

            const target = {format: renderer.colorFormat, writeMask: colorMask};
            if (state.blend) {
                target.blend = {
                    color: {operation: blendOperation, srcFactor: this.blendFactor(blendSrc, this.colorBlendFactors),
                            dstFactor: this.blendFactor(blendDst, this.colorBlendFactors)},
                    alpha: {operation: blendOperation, srcFactor: this.blendFactor(blendSrc, this.alphaBlendFactors),
                            dstFactor: this.blendFactor(blendDst, this.alphaBlendFactors)},
                };
            }
            const targets = [target];
            if (voxelTarget) targets.push({format: 'r32uint', writeMask: voxelWriteMask});
            const stencil = {compare: stencilCompare, failOp: stencilFail, depthFailOp: stencilDepthFail, passOp: stencilPass};
            const pipeline = renderer.device.createRenderPipeline({
                layout: renderer.pipelineLayout,
                vertex: {
                    module: renderer.shader, entryPoint: 'vs_main',
                    buffers: [{
                        arrayStride: 80,
                        attributes: [0, 1, 2, 3, 4].map(shaderLocation => ({
                            shaderLocation, offset: shaderLocation * 16, format: 'float32x4',
                        })),
                    }],
                },
                fragment: {module: renderer.shader, entryPoint: voxelTarget ? 'fs_voxel' : 'fs_main', targets},
                primitive: {topology, frontFace, cullMode, unclippedDepth},
                depthStencil: {
                    format: renderer.depthFormat, depthCompare, depthWriteEnabled, depthBias, depthBiasSlopeScale,
                    stencilReadMask, stencilWriteMask, stencilFront: stencil, stencilBack: stencil,
                },
            });
            return this.cache(renderer.pipelines, key, pipeline, 256);
        },

        addressMode(value) {
            if (value === 0x2901) return 'repeat';
            if (value === 0x8370) return 'mirror-repeat';
            return 'clamp-to-edge';
        },

        sampler(renderer, min, mag, wrapS, wrapT, anisotropy) {
            const minLinear = min === this.filterLinear || min === this.filterLinearMipmapNearest || min === this.filterLinearMipmapLinear;
            const mipLinear = min === this.filterNearestMipmapLinear || min === this.filterLinearMipmapLinear;
            const minFilter = minLinear ? 'linear' : 'nearest';
            const magFilter = mag === this.filterLinear ? 'linear' : 'nearest';
            const mipmapFilter = mipLinear ? 'linear' : 'nearest';
            const addressModeU = this.addressMode(wrapS);
            const addressModeV = this.addressMode(wrapT);
            const allLinear = minFilter === 'linear' && magFilter === 'linear' && mipmapFilter === 'linear';
            const maxAnisotropy = allLinear ? Math.max(1, Math.min(16, Math.trunc(anisotropy) || 1)) : 1;
            const key = [minFilter, magFilter, mipmapFilter, addressModeU, addressModeV, maxAnisotropy].join(':');
            const cached = renderer.samplers.get(key);
            if (cached) return cached;
            const gpuSampler = renderer.device.createSampler({
                minFilter, magFilter, mipmapFilter, addressModeU, addressModeV, maxAnisotropy,
            });
            return this.cache(renderer.samplers, key, {gpuSampler, key}, 256);
        },

        getMaterial(renderer, samplersPtr) {
            // NativeSamplerState is eight consecutive 32-bit values.
            let index = samplersPtr >>> 2;
            let key = '';
            const resources = [];
            for (let unit = 0; unit < 5; unit++, index += 8) {
                const texture = renderer.textures.get(HEAPU32[index]) || renderer.textures.get(0);
                const min = HEAPU32[index + 1];
                const sampler = this.sampler(renderer, min, HEAPU32[index + 2], HEAPU32[index + 3],
                                             HEAPU32[index + 4], HEAPF32[index + 5]);
                const base = Math.max(0, Math.min(texture.lastLevel, Math.trunc(HEAPF32[index + 6])));
                const max = Math.min(texture.lastLevel, Math.trunc(HEAPF32[index + 7]));
                const count = min === this.filterNearest || min === this.filterLinear ? 1 : Math.max(1, max - base + 1);
                const viewKey = `${base}:${count}`;
                let view = texture.views.get(viewKey);
                if (!view) {
                    view = texture.gpuTexture.createView({baseMipLevel: base, mipLevelCount: count});
                    this.cache(texture.views, viewKey, view, 16);
                }
                // A reallocated texture can reuse the frontend ID, but never its bind groups.
                key += `/${texture.serial}:${viewKey}:${sampler.key}`;
                resources.push(view, sampler.gpuSampler);
            }
            const cached = renderer.materials.get(key);
            if (cached) return cached;
            const group = renderer.device.createBindGroup({
                layout: renderer.materialLayout,
                entries: resources.map((resource, binding) => ({resource, binding})),
            });
            return this.cache(renderer.materials, key, group, 2048);
        },

        createTexture(renderer, width, height) {
            const mipLevelCount = Math.floor(Math.log2(Math.max(width, height))) + 1;
            const gpuTexture = renderer.device.createTexture({
                size: [width, height], mipLevelCount, format: 'rgba8unorm',
                usage: GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_DST,
            });
            return {gpuTexture, width, height, mipLevelCount, lastLevel: 0, views: new Map(),
                    serial: renderer.nextTextureSerial++};
        },

        uploadTexture(renderer, id, level, width, height, rgbaPtr) {
            let texture = renderer.textures.get(id);
            if (!texture || texture.mipLevelCount <= level || Math.max(1, texture.width >> level) !== width ||
                Math.max(1, texture.height >> level) !== height) {
                const baseWidth = width * (2 ** level);
                const baseHeight = height * (2 ** level);
                const limit = renderer.device.limits.maxTextureDimension2D;
                if (baseWidth > limit || baseHeight > limit) throw new RangeError('WebGPU texture exceeds the device limit');
                const replacement = this.createTexture(renderer, baseWidth, baseHeight);
                if (texture) texture.gpuTexture.destroy();
                texture = replacement;
                renderer.textures.set(id, texture);
            }
            texture.lastLevel = level === 0 ? 0 : Math.max(texture.lastLevel, level);
            this.uploadRegion(renderer, id, level, 0, 0, width, height, rgbaPtr);
        },

        uploadRegion(renderer, id, level, x, y, width, height, rgbaPtr) {
            const texture = renderer.textures.get(id);
            const bytesPerRow = width * 4;
            const pointer = rgbaPtr >>> 0;
            const byteCount = bytesPerRow * height;
            const data = pointer ? HEAPU8.subarray(pointer, pointer + byteCount) : new Uint8Array(byteCount);
            renderer.device.queue.writeTexture({texture: texture.gpuTexture, mipLevel: level, origin: [x, y]},
                                               data, {bytesPerRow}, [width, height]);
        },

        deleteTexture(renderer, id) {
            if (!id) return;
            const texture = renderer.textures.get(id);
            if (!texture) return;
            texture.gpuTexture.destroy();
            renderer.textures.delete(id);
        },

        destroy(renderer) {
            for (const texture of renderer.textures.values()) texture.gpuTexture.destroy();
            renderer.textures.clear();
            renderer.pipelines.clear();
            renderer.samplers.clear();
            renderer.materials.clear();
        },
    },
});
