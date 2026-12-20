// SPDX-License-Identifier: GPL-2.0-only
addToLibrary({
    $NBWebGPULighting: {
        faceSize: 256,
        faceCount: 6,
        lightLimit: 8,
        vertexSize: 12,

        initialize(renderer, shaderModule) {
            const self = NBWebGPULighting;
            const device = renderer.device;
            const lighting = renderer.lighting = {};
            const format = 'depth32float';
            const size = 32;
            const alignment = device.limits.minUniformBufferOffsetAlignment;
            lighting.uniformStride = Math.ceil(size / alignment) * alignment;
            lighting.uniformData = new Uint8Array(lighting.uniformStride * self.lightLimit * self.faceCount);
            lighting.uniformFloats = new Float32Array(lighting.uniformData.buffer);
            lighting.uniformWords = new Uint32Array(lighting.uniformData.buffer);
            lighting.uniformOffset = new Uint32Array(1);
            lighting.uniformBuffer = device.createBuffer({label: 'Point shadow face parameters',
                size: lighting.uniformData.length, usage: GPUBufferUsage.UNIFORM | GPUBufferUsage.COPY_DST});

            const layout = device.createBindGroupLayout({entries: [{binding: 5,
                visibility: GPUShaderStage.VERTEX | GPUShaderStage.FRAGMENT,
                buffer: {type: 'uniform', hasDynamicOffset: true, minBindingSize: size}}]});
            lighting.bindings = device.createBindGroup({layout, entries: [{binding: 5,
                resource: {buffer: lighting.uniformBuffer, size}}]});
            lighting.pipeline = device.createRenderPipeline({label: 'Point shadow atlas',
                layout: device.createPipelineLayout({bindGroupLayouts: [layout]}),
                vertex: {module: shaderModule, entryPoint: 'shadowVertex', buffers: [{arrayStride: self.vertexSize,
                    attributes: [{shaderLocation: 0, format: 'float32x3', offset: 0}]}]},
                fragment: {module: shaderModule, entryPoint: 'shadowFragment', targets: []},
                depthStencil: {format, depthWriteEnabled: true, depthCompare: 'less-equal'},
            });
            lighting.atlas = device.createTexture({label: 'Point shadow atlas',
                size: [self.faceSize * self.lightLimit, self.faceSize * self.faceCount], format,
                usage: GPUTextureUsage.RENDER_ATTACHMENT | GPUTextureUsage.TEXTURE_BINDING});
            lighting.atlasView = lighting.atlas.createView();
            return lighting.atlasView;
        },

        drawShadows(renderer, lights, shadowVertices, shadowVertexCount, lightCount) {
            const self = NBWebGPULighting;
            const device = renderer.device;
            const lighting = renderer.lighting;
            const vertexBytes = shadowVertexCount * self.vertexSize;
            const stride = lighting.uniformStride;
            if (vertexBytes) {
                const limit = device.limits.maxBufferSize;
                if (vertexBytes > limit) throw new Error('The WebGPU shadow mesh exceeds the available buffer size.');
                const capacity = lighting.vertexBuffer?.size ?? 0;
                if (vertexBytes > capacity) {
                    const size = Math.min(limit, Math.max(vertexBytes, capacity * 2, 256 * 1024));
                    const buffer = device.createBuffer({label: 'Point shadow geometry', size,
                        usage: GPUBufferUsage.VERTEX | GPUBufferUsage.COPY_DST});
                    lighting.vertexBuffer?.destroy();
                    lighting.vertexBuffer = buffer;
                }
                for (let light = 0; light < lightCount; ++light) {
                    const positionRadius = lights.subarray(light * 8, light * 8 + 4);
                    for (let face = 0; face < self.faceCount; ++face) {
                        const word = ((light * self.faceCount + face) * stride) / 4;
                        lighting.uniformFloats.set(positionRadius, word);
                        lighting.uniformWords[word + 4] = face;
                    }
                }
                // The caller submits the previous lighting encoder before reusing these buffers.
                device.queue.writeBuffer(lighting.vertexBuffer, 0, shadowVertices, 0, vertexBytes);
                device.queue.writeBuffer(lighting.uniformBuffer, 0, lighting.uniformData, 0, lightCount * self.faceCount * stride);
            }

            const pass = renderer.encoder.beginRenderPass({label: 'Point shadow atlas', colorAttachments: [],
                depthStencilAttachment: {view: lighting.atlasView, depthLoadOp: 'clear', depthStoreOp: 'store', depthClearValue: 1}});
            if (vertexBytes) {
                const faceSize = self.faceSize;
                pass.setPipeline(lighting.pipeline);
                pass.setVertexBuffer(0, lighting.vertexBuffer, 0, vertexBytes);
                for (let light = 0; light < lightCount; ++light) {
                    const x = light * faceSize;
                    for (let face = 0; face < self.faceCount; ++face) {
                        const y = face * faceSize;
                        pass.setViewport(x, y, faceSize, faceSize, 0, 1);
                        pass.setScissorRect(x, y, faceSize, faceSize);
                        lighting.uniformOffset[0] = (light * self.faceCount + face) * stride;
                        pass.setBindGroup(0, lighting.bindings, lighting.uniformOffset, 0, 1);
                        pass.draw(shadowVertexCount);
                    }
                }
            }
            pass.end();
        },

        destroy(renderer) {
            const lighting = renderer.lighting;
            if (!lighting) return;
            lighting.atlas?.destroy();
            lighting.vertexBuffer?.destroy();
            lighting.uniformBuffer?.destroy();
            renderer.lighting = null;
        },
    },
});
