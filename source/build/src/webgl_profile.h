// SPDX-License-Identifier: GPL-2.0-only
#pragma once

#include <array>
#include <cstddef>
#include <cstdio>
#include <sstream>

#include <GLES3/gl3.h>
#include <emscripten/emscripten.h>
#include <emscripten/html5_webgl.h>
#include <webgl/webgl1_ext.h>

class WebGLProfile
{
public:
    struct Frame
    {
        double frameMs = 0, submitMs = 0, presentMs = 0, textureUploadMs = 0, gpuMs = -1;
        size_t vertexUploadBytes = 0, uniformUploadBytes = 0, textureUploadBytes = 0;
        unsigned submits = 0, draws = 0, vertexUploadCalls = 0, uniformUploadCalls = 0, textureUploadCalls = 0;
        GLuint gpuQuery = 0;
    };

    void start(EMSCRIPTEN_WEBGL_CONTEXT_HANDLE context, unsigned warmupFrames)
    {
        active = true;
        warmup = warmupFrames;
        lastPresentTime = emscripten_get_now();
        gpuTimer = emscripten_webgl_enable_extension(context, "EXT_disjoint_timer_query_webgl2");
    }

    Frame *beginWork()
    {
        if (!active || warmup || captured == frames.size())
            return nullptr;

        auto &frame = frames[captured];
        if (gpuTimer && !frame.gpuQuery && captured - resolved < 8)
        {
            glGenQueries(1, &frame.gpuQuery);
            if (frame.gpuQuery)
                glBeginQuery(GL_TIME_ELAPSED_EXT, frame.gpuQuery);
        }
        return &frame;
    }

    void endGpuFrame(Frame const *frame)
    {
        if (frame && frame->gpuQuery)
            glEndQuery(GL_TIME_ELAPSED_EXT);
    }

    void present(int width, int height, double presentStart)
    {
        if (!active)
            return;

        double const now = emscripten_get_now();
        double const frameTime = now - lastPresentTime;
        lastPresentTime = now;
        if (warmup)
        {
            --warmup;
            return;
        }

        if (captured < frames.size())
        {
            auto &frame = frames[captured++];
            frame.frameMs = frameTime;
            frame.presentMs = now - presentStart;
        }
        collectQueries();
        if (captured == frames.size() && (resolved == captured || ++drainFrames == 60))
        {
            print(width, height);
            reset();
        }
    }

    void reset()
    {
        if (!active)
            return;
        if (captured < frames.size() && frames[captured].gpuQuery)
            glEndQuery(GL_TIME_ELAPSED_EXT);
        for (auto &frame : frames)
            if (frame.gpuQuery)
                glDeleteQueries(1, &frame.gpuQuery);
        *this = {};
    }

private:
    void collectQueries()
    {
        while (resolved < captured)
        {
            auto &frame = frames[resolved];
            if (frame.gpuQuery)
            {
                GLuint available = GL_FALSE;
                glGetQueryObjectuiv(frame.gpuQuery, GL_QUERY_RESULT_AVAILABLE, &available);
                if (!available)
                    return;
                GLboolean disjoint = GL_FALSE;
                glGetBooleanv(GL_GPU_DISJOINT_EXT, &disjoint);
                if (disjoint)
                {
                    // Pending results may span the same disjoint interval.
                    for (; resolved < captured; ++resolved)
                    {
                        auto &pending = frames[resolved];
                        if (pending.gpuQuery)
                            glDeleteQueries(1, &pending.gpuQuery);
                        pending.gpuQuery = 0;
                    }
                    return;
                }
                GLuint64 nanoseconds = 0;
                glGetQueryObjectui64vEXT(frame.gpuQuery, GL_QUERY_RESULT, &nanoseconds);
                frame.gpuMs = static_cast<double>(nanoseconds) / 1000000.0;
                glDeleteQueries(1, &frame.gpuQuery);
                frame.gpuQuery = 0;
            }
            ++resolved;
        }
    }

    void print(int width, int height) const
    {
        std::ostringstream output;
        output << "WEBGL_PROFILE {\"width\":" << width << ",\"height\":" << height
               << ",\"gpuTimer\":" << (gpuTimer ? "true" : "false") << ",\"frames\":[";
        for (size_t index = 0; index < frames.size(); ++index)
        {
            auto const &frame = frames[index];
            if (index)
                output << ',';
            output << "{\"frameMs\":" << frame.frameMs << ",\"submitMs\":" << frame.submitMs
                   << ",\"presentMs\":" << frame.presentMs << ",\"textureUploadMs\":" << frame.textureUploadMs
                   << ",\"gpuMs\":";
            if (frame.gpuMs >= 0)
                output << frame.gpuMs;
            else
                output << "null";
            output << ",\"submits\":" << frame.submits << ",\"draws\":" << frame.draws
                   << ",\"vertexUploadCalls\":" << frame.vertexUploadCalls << ",\"vertexUploadBytes\":" << frame.vertexUploadBytes
                   << ",\"uniformUploadCalls\":" << frame.uniformUploadCalls << ",\"uniformUploadBytes\":" << frame.uniformUploadBytes
                   << ",\"textureUploadCalls\":" << frame.textureUploadCalls << ",\"textureUploadBytes\":" << frame.textureUploadBytes
                   << '}';
        }
        output << "]}";
        std::puts(output.str().c_str());
    }

    std::array<Frame, 300> frames;
    size_t captured = 0, resolved = 0;
    unsigned warmup = 0, drainFrames = 0;
    double lastPresentTime = 0;
    bool active = false, gpuTimer = false;
};
