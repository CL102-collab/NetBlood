// SPDX-License-Identifier: GPL-2.0-only
// WebGPU command submission runs on the game worker that owns the canvas.
addToLibrary({
    $NBWebGPURenderer__deps: ['$NBWebGPUState', '$NBWebGPULighting', '$findCanvasEventTarget', '$UTF8ToString'],
    $NBWebGPURenderer: {
        current: null,
        vertexSize: 80,
        uniformSize: 576,
        effectsUniformSize: 400,
        colorBit: 0x4000,
        depthBit: 0x0100,
        stencilBit: 0x0400,
        voxelStencilBit: 0x40,

        async create(source, effectsSource, width, height) {
            const gpu = navigator.gpu;
            if (!gpu) throw new Error('WebGPU is unavailable on the game worker.');
            const target = findCanvasEventTarget('#canvas');
            const canvas = target?.offscreenCanvas || target || Module['canvas'];
            if (!canvas) throw new Error('The game worker does not own the canvas.');
            const adapter = await gpu.requestAdapter({powerPreference: 'high-performance'});
            if (!adapter) throw new Error('The browser could not find a WebGPU adapter.');
            const device = await adapter.requestDevice({
                requiredLimits: {maxTextureDimension2D: adapter.limits.maxTextureDimension2D},
            });
            const renderer = {
                canvas, device, encoder: null, pass: null,
                width: 0, height: 0, error: '',
                colorFormat: 'rgba8unorm', depthFormat: 'depth24plus-stencil8',
                vertexUsed: 0, uniformUsed: 0, uniformOffset: new Uint32Array(1),
                clearPipelines: new Map(),
            };
            const self = NBWebGPURenderer;
            const size = self.uniformSize;
            const alignment = device.limits.minUniformBufferOffsetAlignment;
            renderer.uniformStride = Math.ceil(size / alignment) * alignment;
            try {
                renderer.shader = await self.compileShader(device, 'Polymost', source);
                renderer.effectsShader = await self.compileShader(device, 'Polymost world effects', effectsSource);
                device.pushErrorScope('validation');
                try {
                    renderer.uniformLayout = device.createBindGroupLayout({
                        entries: [{binding: 0, visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
                            buffer: {type: 'uniform', hasDynamicOffset: true, minBindingSize: size}}],
                    });
                    renderer.uniformData = new Uint8Array(512 * 1024);
                    renderer.uniformBuffer = device.createBuffer({size: renderer.uniformData.length,
                        usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});
                    renderer.uniforms = device.createBindGroup({layout: renderer.uniformLayout,
                        entries: [{binding: 0, resource: {buffer: renderer.uniformBuffer, size}}]});
                    self.createVertexBuffer(renderer, 2 * 1024 * 1024);
                    NBWebGPUState.initialize(renderer);
                    self.createOutputPipelines(renderer, gpu.getPreferredCanvasFormat());
                    self.createWorldEffectsPipelines(renderer);
                    self.resize(renderer, width, height);
                    const context = canvas.getContext('webgpu');
                    if (!context) throw new Error('The browser could not create a WebGPU canvas context.');
                    renderer.context = context;
                    context.configure({device, format: renderer.canvasFormat, alphaMode: 'opaque'});
                } finally {
                    const validation = await device.popErrorScope();
                    if (validation) throw new Error(validation.message);
                }
            } catch (error) {
                NBWebGPURenderer.destroy(renderer);
                throw error;
            }
            const fail = message => {
                if (NBWebGPURenderer.current !== renderer || renderer.error) return;
                renderer.error = message;
                console.error(message);
            };
            device.lost.then(info => fail('WebGPU device lost: ' + info.message));
            device.addEventListener('uncapturederror', event => fail('WebGPU error: ' + event.error.message));
            NBWebGPURenderer.current = renderer;
            console.info('WebGPU renderer initialized.');
        },

        async compileShader(device, label, code) {
            const shader = device.createShaderModule({label, code});
            const diagnostics = await shader.getCompilationInfo();
            const error = diagnostics.messages.find(message => message.type === 'error');
            if (error) throw new Error(label + ' shader at line ' + error.lineNum + ': ' + error.message);
            return shader;
        },

        createVertexBuffer(renderer, size) {
            renderer.vertexBuffer?.destroy();
            renderer.vertexData = new Uint8Array(size);
            renderer.vertexBuffer = renderer.device.createBuffer({size,
                usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST});
        },

        createOutputPipelines(renderer, format) {
            const device = renderer.device;
            renderer.canvasFormat = format;
            renderer.outputShader = device.createShaderModule({label: 'Polymost output', code: `
                struct Clear { color: vec4f, depth: f32 }
                @group(0) @binding(0) var<uniform> clearValue: Clear;
                @group(0) @binding(1) var scene: texture_2d<f32>;
                @group(0) @binding(2) var sceneSampler: sampler;

                fn trianglePoint(i: u32) -> vec2f {
                    return vec2f(f32((i << 1u) & 2u), f32(i & 2u));
                }
                @vertex fn clearVertex(@builtin(vertex_index) i: u32) -> @builtin(position) vec4f {
                    return vec4f(trianglePoint(i) * 2.0 - 1.0, clearValue.depth, 1.0);
                }
                @fragment fn clearFragment() -> @location(0) vec4f {
                    return clearValue.color;
                }
                struct ClearOutput { @location(0) color: vec4f, @location(1) voxelId: u32 }
                @fragment fn clearVoxelFragment() -> ClearOutput {
                    return ClearOutput(clearValue.color, 0u);
                }
                struct Output {
                    @builtin(position) position: vec4f,
                    @location(0) uv: vec2f,
                }
                @vertex fn presentVertex(@builtin(vertex_index) i: u32) -> Output {
                    let point = trianglePoint(i);
                    return Output(vec4f(point * 2.0 - 1.0, 0.0, 1.0), vec2f(point.x, 1.0 - point.y));
                }
                @fragment fn presentFragment(input: Output) -> @location(0) vec4f {
                    return textureSample(scene, sceneSampler, input.uv);
                }
            `});
            renderer.clearLayout = device.createPipelineLayout({bindGroupLayouts: [renderer.uniformLayout]});
            renderer.presentPipeline = device.createRenderPipeline({
                layout: 'auto',
                vertex: {module: renderer.outputShader, entryPoint: 'presentVertex'},
                fragment: {module: renderer.outputShader, entryPoint: 'presentFragment', targets: [{format}]},
            });
            renderer.presentSampler = device.createSampler();
        },

        createWorldEffectsPipelines(renderer) {
            const {device, effectsShader: shader} = renderer;
            const size = NBWebGPURenderer.effectsUniformSize;
            const fragment = GPUShaderStage.FRAGMENT;
            const baseEntries = [
                {binding: 0, visibility: fragment, buffer: {type: 'uniform', hasDynamicOffset: true, minBindingSize: size}},
                {binding: 1, visibility: fragment, texture: {sampleType: 'depth'}},
                {binding: 2, visibility: fragment, texture: {sampleType: 'uint'}},
            ];
            for (const lighting of [false, true]) {
                const label = lighting ? 'Realtime lighting' : 'Ambient occlusion';
                const layout = device.createBindGroupLayout({entries: [...baseEntries, lighting
                    ? {binding: 4, visibility: fragment, texture: {sampleType: 'depth'}}
                    : {binding: 3, visibility: fragment, texture: {sampleType: 'uint'}}]});
                const pipeline = device.createRenderPipeline({label,
                    layout: device.createPipelineLayout({bindGroupLayouts: [layout]}),
                    vertex: {module: shader, entryPoint: 'worldEffectsVertex'},
                    fragment: {module: shader, entryPoint: lighting ? 'realtimeLightingFragment' : 'ambientOcclusionFragment',
                        targets: [{format: renderer.colorFormat, writeMask: GPUColorWrite.RED | GPUColorWrite.GREEN | GPUColorWrite.BLUE,
                            blend: {color: lighting ? {srcFactor: 'dst', dstFactor: 'one'} : {srcFactor: 'zero', dstFactor: 'src'},
                                alpha: {srcFactor: 'zero', dstFactor: 'one'}}}]},
                });
                renderer[lighting ? 'realtimeLighting' : 'ambientOcclusion'] = {layout, pipeline, bindings: null};
            }
            renderer.emptyVoxelIds = device.createTexture({label: 'Empty voxel IDs', size: [1, 1], format: 'r32uint',
                usage: GPUTextureUsage.TEXTURE_BINDING});
            renderer.emptyVoxelIdView = renderer.emptyVoxelIds.createView();
        },

        resize(renderer, width, height) {
            const limit = renderer.device.limits.maxTextureDimension2D;
            if (width <= 0 || height <= 0 || width > limit || height > limit)
                throw new Error('Unsupported WebGPU render resolution ' + width + '×' + height + '.');
            if (width === renderer.width && height === renderer.height) return;
            NBWebGPURenderer.flush(renderer);
            const device = renderer.device;
            const size = [width, height];
            renderer.color?.destroy();
            renderer.depth?.destroy();
            renderer.voxelIds?.destroy();
            renderer.voxelIds = renderer.voxelIdView = null;
            renderer.ambientOcclusion.bindings = renderer.realtimeLighting.bindings = null;
            renderer.color = device.createTexture({size, format: renderer.colorFormat,
                usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING | GPUTextureUsage.COPY_SRC});
            renderer.depth = device.createTexture({size, format: renderer.depthFormat,
                usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING});
            renderer.colorView = renderer.color.createView();
            renderer.depthView = renderer.depth.createView();
            renderer.sampledDepthView = renderer.depth.createView({aspect: 'depth-only'});
            renderer.sampledStencilView = renderer.depth.createView({aspect: 'stencil-only'});
            renderer.presentBindings = device.createBindGroup({
                layout: renderer.presentPipeline.getBindGroupLayout(0),
                entries: [{binding: 1, resource: renderer.colorView}, {binding: 2, resource: renderer.presentSampler}],
            });
            renderer.width = width;
            renderer.height = height;
            renderer.initialized = false;
        },

        destroy(renderer) {
            renderer.context?.unconfigure();
            renderer.color?.destroy();
            renderer.depth?.destroy();
            renderer.voxelIds?.destroy();
            renderer.emptyVoxelIds?.destroy();
            NBWebGPULighting.destroy(renderer);
            renderer.vertexBuffer?.destroy();
            renderer.uniformBuffer?.destroy();
            if (renderer.textures) NBWebGPUState.destroy(renderer);
            renderer.device.destroy();
        },

        beginScene(renderer, mask = 0, color = [0, 0, 0, 1], depth = 1, stencil = 0) {
            if (renderer.pass) return renderer.pass;
            const self = NBWebGPURenderer;
            renderer.encoder ||= renderer.device.createCommandEncoder();
            if (!renderer.initialized) {
                if (!(mask & self.colorBit)) color = [0, 0, 0, 1];
                if (!(mask & self.depthBit)) depth = 1;
                if (!(mask & self.stencilBit)) stencil = 0;
                mask |= self.colorBit | self.depthBit | self.stencilBit;
            }
            const attachment = {view: renderer.colorView, storeOp: 'store',
                loadOp: mask & self.colorBit ? 'clear' : 'load', clearValue: color};
            const depthStencilAttachment = {view: renderer.depthView, depthStoreOp: 'store', stencilStoreOp: 'store',
                depthLoadOp: mask & self.depthBit ? 'clear' : 'load', depthClearValue: depth,
                stencilLoadOp: mask & self.stencilBit ? 'clear' : 'load', stencilClearValue: stencil};
            const colorAttachments = [attachment];
            if (renderer.voxelIdView) {
                colorAttachments.push({view: renderer.voxelIdView, storeOp: 'store',
                    loadOp: renderer.voxelIdsInitialized ? 'load' : 'clear', clearValue: [0, 0, 0, 0]});
                renderer.voxelIdsInitialized = true;
            }
            renderer.pass = renderer.encoder.beginRenderPass({colorAttachments, depthStencilAttachment});
            renderer.initialized = true;
            return renderer.pass;
        },

        endScene(renderer) {
            if (!renderer.pass) return;
            renderer.pass.end();
            renderer.pass = null;
        },

        createVoxelTarget(renderer) {
            if (renderer.voxelIdView) return;
            NBWebGPURenderer.endScene(renderer);
            renderer.voxelIds = renderer.device.createTexture({label: 'Voxel instance IDs',
                size: [renderer.width, renderer.height], format: 'r32uint',
                usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING});
            renderer.voxelIdView = renderer.voxelIds.createView();
            renderer.voxelIdsInitialized = false;
            renderer.ambientOcclusion.bindings = null;
        },

        worldEffects(renderer, uniforms, x, y, width, height, shadowVertices, shadowVertexCount, lightCount, shadows) {
            if (renderer.error) return 0;
            const self = NBWebGPURenderer;
            const lighting = lightCount !== 0;
            const effect = lighting ? renderer.realtimeLighting : renderer.ambientOcclusion;
            if (lighting && !renderer.lighting)
                NBWebGPULighting.initialize(renderer, renderer.effectsShader);
            if (!effect.bindings) {
                effect.bindings = renderer.device.createBindGroup({layout: effect.layout, entries: [
                    {binding: 0, resource: {buffer: renderer.uniformBuffer, size: self.effectsUniformSize}},
                    {binding: 1, resource: renderer.sampledDepthView},
                    {binding: 2, resource: renderer.sampledStencilView},
                    lighting ? {binding: 4, resource: renderer.lighting.atlasView}
                        : {binding: 3, resource: renderer.voxelIdView || renderer.emptyVoxelIdView},
                ]});
            }

            // Shadow buffers can be overwritten only after their previous commands are submitted.
            if (shadows && renderer.lightingEncoder && renderer.lightingEncoder === renderer.encoder)
                self.flush(renderer);
            const offset = self.reserve(renderer, 0);
            renderer.uniformData.set(HEAPU8.subarray(uniforms, uniforms + self.effectsUniformSize), offset);
            const data = new Float32Array(renderer.uniformData.buffer, offset, self.effectsUniformSize / 4);
            data[15] = renderer.voxelIdView ? 1 : 0;
            data[34] = NBWebGPULighting.faceSize;
            data[35] = NBWebGPULighting.lightLimit;

            if (!renderer.initialized) self.beginScene(renderer);
            self.endScene(renderer);
            renderer.encoder ||= renderer.device.createCommandEncoder();
            if (shadows) {
                const vertices = HEAPU8.subarray(shadowVertices, shadowVertices + shadowVertexCount * NBWebGPULighting.vertexSize);
                NBWebGPULighting.drawShadows(renderer, data.subarray(36), vertices, shadowVertexCount, lightCount);
                renderer.lightingEncoder = renderer.encoder;
            }
            // Sample both depth/stencil aspects from the finished scene pass.
            // The color-only pass leaves depth, stencil and alpha intact for the HUD.
            const pass = renderer.encoder.beginRenderPass({colorAttachments: [{
                view: renderer.colorView, loadOp: 'load', storeOp: 'store',
            }]});
            pass.setPipeline(effect.pipeline);
            pass.setScissorRect(x, y, width, height);
            pass.setBindGroup(0, effect.bindings, renderer.uniformOffset);
            pass.draw(3);
            pass.end();
            return 1;
        },

        flush(renderer) {
            if (!renderer.encoder || renderer.error) return;
            NBWebGPURenderer.endScene(renderer);
            const queue = renderer.device.queue;
            if (renderer.vertexUsed)
                queue.writeBuffer(renderer.vertexBuffer, 0, renderer.vertexData, 0, renderer.vertexUsed);
            if (renderer.uniformUsed)
                queue.writeBuffer(renderer.uniformBuffer, 0, renderer.uniformData, 0, renderer.uniformUsed);
            queue.submit([renderer.encoder.finish()]);
            renderer.encoder = null;
            renderer.lightingEncoder = null;
            renderer.vertexUsed = 0;
            renderer.uniformUsed = 0;
        },

        reserve(renderer, vertexBytes) {
            if (renderer.vertexUsed + vertexBytes > renderer.vertexData.length ||
                renderer.uniformUsed + renderer.uniformStride > renderer.uniformData.length)
                NBWebGPURenderer.flush(renderer);
            if (vertexBytes > renderer.vertexData.length)
                NBWebGPURenderer.createVertexBuffer(renderer, vertexBytes);
            const offset = renderer.uniformUsed;
            renderer.uniformUsed += renderer.uniformStride;
            renderer.uniformOffset[0] = offset;
            return offset;
        },

        // The layout is checked by static assertions in webgpu_renderer.cpp.
        scissor(renderer, state) {
            if (!HEAPU8[state + 852]) return [0, 0, renderer.width, renderer.height];
            const offset = (state + 752) >>> 2;
            const x = HEAP32[offset], y = HEAP32[offset + 1];
            const width = HEAP32[offset + 2], height = HEAP32[offset + 3];
            const left = Math.max(0, x), top = Math.max(0, renderer.height - y - height);
            const right = Math.min(renderer.width, x + width), bottom = Math.min(renderer.height, renderer.height - y);
            return [left, top, Math.max(0, right - left), Math.max(0, bottom - top)];
        },

        colorMask(state) {
            return HEAPU8[state + 856] | (HEAPU8[state + 857] << 1) |
                (HEAPU8[state + 858] << 2) | (HEAPU8[state + 859] << 3);
        },

        draw(renderer, vertices, count, state) {
            if (renderer.error || !count) return;
            const self = NBWebGPURenderer;
            const scissor = self.scissor(renderer, state);
            const viewport = (state + 736) >>> 2;
            const x = HEAP32[viewport], width = HEAP32[viewport + 2], height = HEAP32[viewport + 3];
            const y = renderer.height - HEAP32[viewport + 1] - height;
            if (!scissor[2] || !scissor[3] || width <= 0 || height <= 0) return;
            const word = (state + 768) >>> 2;
            const flags = state + 848;
            const writeVoxelId = HEAPU8[flags] && HEAPU8[flags + 1] && HEAPU8[flags + 5] &&
                HEAPU32[word + 11] === 0x1e01 && HEAPU32[(state + 560) >>> 2] !== 0 &&
                !!(HEAPU32[word + 12] & HEAPU32[word + 14] & self.voxelStencilBit);
            if (writeVoxelId) self.createVoxelTarget(renderer);
            const pipeline = NBWebGPUState.getPipeline(renderer, {
                topology: HEAPU32[word], depthFunc: HEAPU32[word + 1], blendSrc: HEAPU32[word + 2],
                blendDst: HEAPU32[word + 3], blendEquation: HEAPU32[word + 4],
                cullFace: HEAPU32[word + 5], frontFace: HEAPU32[word + 6], polygonMode: HEAPU32[word + 7],
                stencilFunc: HEAPU32[word + 8], stencilFail: HEAPU32[word + 9],
                stencilDepthFail: HEAPU32[word + 10], stencilPass: HEAPU32[word + 11],
                stencilCompareMask: HEAPU32[word + 13], stencilWriteMask: HEAPU32[word + 14],
                depthBiasFactor: HEAPF32[word + 17], depthBiasUnits: HEAPF32[word + 18],
                depthTest: HEAPU8[flags], depthWrite: HEAPU8[flags + 1], blend: HEAPU8[flags + 2],
                cull: HEAPU8[flags + 3], stencilTest: HEAPU8[flags + 5],
                depthBias: HEAPU8[flags + 6], depthClamp: HEAPU8[flags + 7],
                colorMask: self.colorMask(state),
                writeVoxelId,
            });
            if (!pipeline) return;
            const bytes = count * self.vertexSize;
            const offset = self.reserve(renderer, bytes);
            const first = renderer.vertexUsed;
            renderer.vertexData.set(HEAPU8.subarray(vertices, vertices + bytes), first);
            renderer.vertexUsed += bytes;
            renderer.uniformData.set(HEAPU8.subarray(state, state + self.uniformSize), offset);
            const pass = self.beginScene(renderer);
            pass.setPipeline(pipeline);
            pass.setViewport(x, y, width, height, HEAPF32[word + 15], HEAPF32[word + 16]);
            pass.setScissorRect(...scissor);
            pass.setStencilReference(HEAPU32[word + 12] & 255);
            pass.setVertexBuffer(0, renderer.vertexBuffer, first, bytes);
            pass.setBindGroup(0, renderer.uniforms, renderer.uniformOffset);
            pass.setBindGroup(1, NBWebGPUState.getMaterial(renderer, state + 576));
            pass.draw(count);
        },

        clear(renderer, mask, colorPtr, depth, stencil, state) {
            if (renderer.error) return;
            const self = NBWebGPURenderer;
            const scissor = self.scissor(renderer, state);
            if (!scissor[2] || !scissor[3]) return;
            const colorMask = mask & self.colorBit ? self.colorMask(state) : 0;
            const depthWrite = !!((mask & self.depthBit) && HEAPU8[state + 849]);
            const stencilMask = mask & self.stencilBit ? HEAPU32[(state + 824) >>> 2] & 255 : 0;
            if (!colorMask && !depthWrite && !stencilMask) return;
            const color = HEAPF32.slice(colorPtr >>> 2, (colorPtr >>> 2) + 4);
            depth = Math.max(0, Math.min(1, depth));
            const full = !scissor[0] && !scissor[1] && scissor[2] === renderer.width && scissor[3] === renderer.height;
            if (full && (!colorMask || colorMask === 15) && (!stencilMask || stencilMask === 255)) {
                self.endScene(renderer);
                self.beginScene(renderer, (colorMask ? self.colorBit : 0) | (depthWrite ? self.depthBit : 0) |
                    (stencilMask ? self.stencilBit : 0), color, depth, stencil & 255);
                return;
            }
            // Attachment load clears cannot respect a scissor or channel/bit masks.
            const voxelTarget = !!renderer.voxelIdView;
            const key = colorMask | (Number(depthWrite) << 4) | (stencilMask << 5) | (Number(voxelTarget) << 13);
            let pipeline = renderer.clearPipelines.get(key);
            if (!pipeline) {
                const face = {compare: 'always', passOp: 'replace'};
                const targets = [{format: renderer.colorFormat, writeMask: colorMask}];
                if (voxelTarget) targets.push({format: 'r32uint', writeMask: 0});
                pipeline = renderer.device.createRenderPipeline({
                    layout: renderer.clearLayout,
                    vertex: {module: renderer.outputShader, entryPoint: 'clearVertex'},
                    fragment: {module: renderer.outputShader, entryPoint: voxelTarget ? 'clearVoxelFragment' : 'clearFragment', targets},
                    depthStencil: {format: renderer.depthFormat, depthWriteEnabled: depthWrite, depthCompare: 'always',
                        stencilFront: face, stencilBack: face, stencilWriteMask: stencilMask},
                });
                renderer.clearPipelines.set(key, pipeline);
            }
            const offset = self.reserve(renderer, 0);
            const data = new Float32Array(renderer.uniformData.buffer, offset, 5);
            data.set(color);
            data[4] = depth;
            const pass = self.beginScene(renderer);
            pass.setPipeline(pipeline);
            pass.setViewport(0, 0, renderer.width, renderer.height, 0, 1);
            pass.setScissorRect(...scissor);
            pass.setStencilReference(stencil & 255);
            pass.setBindGroup(0, renderer.uniforms, renderer.uniformOffset);
            pass.draw(3);
        },

        present(renderer, x, y, width, height) {
            if (renderer.error) return 0;
            const self = NBWebGPURenderer;
            if (!renderer.initialized) self.beginScene(renderer);
            self.endScene(renderer);
            if (!width || !height) {
                self.flush(renderer);
                return 1;
            }
            renderer.encoder ||= renderer.device.createCommandEncoder();
            const view = renderer.context.getCurrentTexture().createView();
            const pass = renderer.encoder.beginRenderPass({colorAttachments: [{
                view, loadOp: 'clear', storeOp: 'store', clearValue: [0, 0, 0, 1],
            }]});
            pass.setPipeline(renderer.presentPipeline);
            pass.setViewport(x, renderer.canvas.height - y - height, width, height, 0, 1);
            pass.setBindGroup(0, renderer.presentBindings);
            pass.draw(3);
            pass.end();
            self.flush(renderer);
            return 1;
        },

        copyColorToTexture(renderer, id, x, y, width, height) {
            if (renderer.error || !id || x < 0 || y < 0 || width <= 0 || height <= 0 ||
                x + width > renderer.width || y + height > renderer.height) return 0;
            const self = NBWebGPURenderer;
            let texture = renderer.textures.get(id);
            if (!texture || texture.width !== width || texture.height !== height) {
                if (texture) {
                    // Pending commands can still reference the old texture.
                    self.flush(renderer);
                    NBWebGPUState.deleteTexture(renderer, id);
                }
                texture = NBWebGPUState.createTexture(renderer, width, height, 1);
                renderer.textures.set(id, texture);
            }
            if (!renderer.initialized) self.beginScene(renderer);
            self.endScene(renderer);
            renderer.encoder ||= renderer.device.createCommandEncoder();
            renderer.encoder.copyTextureToTexture(
                {texture: renderer.color, origin: [x, renderer.height - y - height]},
                {texture: texture.gpuTexture}, [width, height]);
            return 1;
        },

        async readPixels(renderer, x, y, width, height, destination) {
            if (renderer.error || x < 0 || y < 0 || width < 0 || height < 0 ||
                x + width > renderer.width || y + height > renderer.height) return 0;
            if (!width || !height) return 1;
            const self = NBWebGPURenderer;
            if (!renderer.initialized) self.beginScene(renderer);
            self.endScene(renderer);
            renderer.encoder ||= renderer.device.createCommandEncoder();
            const rowSize = width * 4;
            const bytesPerRow = Math.ceil(rowSize / 256) * 256;
            const buffer = renderer.device.createBuffer({size: bytesPerRow * height,
                usage: GPUBufferUsage.COPY_DST | GPUBufferUsage.MAP_READ});
            try {
                renderer.encoder.copyTextureToBuffer(
                    {texture: renderer.color, origin: [x, renderer.height - y - height]},
                    {buffer, bytesPerRow}, [width, height]);
                self.flush(renderer);
                await buffer.mapAsync(GPUMapMode.READ);
                const pixels = new Uint8Array(buffer.getMappedRange());
                for (let row = 0; row < height; row++) {
                    const src = (height - row - 1) * bytesPerRow;
                    HEAPU8.set(pixels.subarray(src, src + rowSize), destination + row * rowSize);
                }
                return 1;
            } catch (error) {
                console.error('WebGPU framebuffer readback failed:', error);
                return 0;
            } finally {
                buffer.destroy();
            }
        },
    },

    nb_webgpu_create__deps: ['$NBWebGPURenderer', '$Asyncify', '$stringToUTF8'],
    nb_webgpu_create__async: true,
    nb_webgpu_create: (source, effectsSource, width, height, errorOut, errorSize) => Asyncify.handleAsync(async () => {
        try {
            await NBWebGPURenderer.create(UTF8ToString(source), UTF8ToString(effectsSource), width, height);
            return 1;
        } catch (error) {
            stringToUTF8(error.message || String(error), errorOut, errorSize);
            return 0;
        }
    }),

    nb_webgpu_destroy__deps: ['$NBWebGPURenderer'],
    nb_webgpu_destroy: () => {
        const renderer = NBWebGPURenderer.current;
        if (!renderer) return;
        NBWebGPURenderer.current = null;
        NBWebGPURenderer.destroy(renderer);
    },

    nb_webgpu_resize__deps: ['$NBWebGPURenderer'],
    nb_webgpu_resize: (width, height) => {
        try {
            NBWebGPURenderer.resize(NBWebGPURenderer.current, width, height);
            return 1;
        } catch (error) {
            console.error(error.message);
            return 0;
        }
    },

    nb_webgpu_canvas_size__deps: ['$NBWebGPURenderer'],
    nb_webgpu_canvas_size: (width, height) => {
        const canvas = NBWebGPURenderer.current.canvas;
        HEAP32[width >>> 2] = canvas.width;
        HEAP32[height >>> 2] = canvas.height;
    },

    nb_webgpu_present__deps: ['$NBWebGPURenderer'],
    nb_webgpu_present: (x, y, width, height) => {
        const renderer = NBWebGPURenderer.current;
        try {
            return NBWebGPURenderer.present(renderer, x, y, width, height);
        } catch (error) {
            renderer.error = 'WebGPU presentation failed: ' + (error.message || String(error));
            console.error(renderer.error);
            return 0;
        }
    },

    nb_webgpu_get_error__deps: ['$NBWebGPURenderer', '$stringToUTF8'],
    nb_webgpu_get_error: (out, size) =>
        stringToUTF8(NBWebGPURenderer.current.error || 'Unable to present the WebGPU frame.', out, size),

    nb_webgpu_flush__deps: ['$NBWebGPURenderer'],
    nb_webgpu_flush: () => NBWebGPURenderer.flush(NBWebGPURenderer.current),

    nb_webgpu_finish__deps: ['$NBWebGPURenderer', '$Asyncify'],
    nb_webgpu_finish__async: true,
    nb_webgpu_finish: () => Asyncify.handleAsync(async () => {
        const renderer = NBWebGPURenderer.current;
        if (renderer.error) return 0;
        try {
            NBWebGPURenderer.flush(renderer);
            await renderer.device.queue.onSubmittedWorkDone();
            return 1;
        } catch {
            return 0;
        }
    }),

    nb_webgpu_world_effects__deps: ['$NBWebGPURenderer'],
    nb_webgpu_world_effects: (uniforms, x, y, width, height, vertices, vertexCount, lightCount, shadows) => {
        const renderer = NBWebGPURenderer.current;
        try {
            return NBWebGPURenderer.worldEffects(renderer, uniforms, x, y, width, height, vertices, vertexCount, lightCount, shadows);
        } catch (error) {
            renderer.error = 'WebGPU world effects failed: ' + (error.message || String(error));
            console.error(renderer.error);
            return 0;
        }
    },

    nb_webgpu_draw__deps: ['$NBWebGPURenderer'],
    nb_webgpu_draw: (vertices, count, state) =>
        NBWebGPURenderer.draw(NBWebGPURenderer.current, vertices, count, state),

    nb_webgpu_clear__deps: ['$NBWebGPURenderer'],
    nb_webgpu_clear: (mask, color, depth, stencil, state) =>
        NBWebGPURenderer.clear(NBWebGPURenderer.current, mask, color, depth, stencil, state),

    nb_webgpu_upload__deps: ['$NBWebGPURenderer'],
    nb_webgpu_upload: (id, level, width, height, rgba) => {
        const renderer = NBWebGPURenderer.current;
        if (renderer.error) return;
        NBWebGPURenderer.flush(renderer);
        NBWebGPUState.uploadTexture(renderer, id, level, width, height, rgba);
    },

    nb_webgpu_upload_region__deps: ['$NBWebGPURenderer'],
    nb_webgpu_upload_region: (id, level, x, y, width, height, rgba) => {
        const renderer = NBWebGPURenderer.current;
        if (renderer.error) return;
        NBWebGPURenderer.flush(renderer);
        NBWebGPUState.uploadRegion(renderer, id, level, x, y, width, height, rgba);
    },

    nb_webgpu_copy_color_to_texture__deps: ['$NBWebGPURenderer'],
    nb_webgpu_copy_color_to_texture: (id, x, y, width, height) =>
        NBWebGPURenderer.copyColorToTexture(NBWebGPURenderer.current, id, x, y, width, height),

    nb_webgpu_delete_texture__deps: ['$NBWebGPURenderer'],
    nb_webgpu_delete_texture: id => {
        const renderer = NBWebGPURenderer.current;
        NBWebGPURenderer.flush(renderer);
        NBWebGPUState.deleteTexture(renderer, id);
    },

    nb_webgpu_read_pixels__deps: ['$NBWebGPURenderer', '$Asyncify'],
    nb_webgpu_read_pixels__async: true,
    nb_webgpu_read_pixels: (x, y, width, height, rgba) => Asyncify.handleAsync(() =>
        NBWebGPURenderer.readPixels(NBWebGPURenderer.current, x, y, width, height, rgba)),

    nb_webgpu_max_texture_size__deps: ['$NBWebGPURenderer'],
    nb_webgpu_max_texture_size: () => NBWebGPURenderer.current.device.limits.maxTextureDimension2D,
});
