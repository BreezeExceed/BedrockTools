#include "vectorshader.hpp"
#include "core/GameHooks.hpp"
#include "core/memory/Hooks.hpp"
#include "modules/ModuleRegistry.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <pl/ModMenu.hpp>
#include <pl/ModMenuConfig.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

// Bedrock has no public shaderpack API (unlike Java's OptiFine/Iris), so there is no
// "drop this .fsh in a folder" route. This reuses MotionBlurModule's proven approach:
// hook glClear/glClearBufferfv/glClearBufferfi to find the one moment per frame right
// after the world has finished rendering but before the HUD is drawn, grab the scene
// colour into a texture, and run a single full-screen fragment shader over it — same
// trick as a desktop ReShade/SweetFX injector, just via Gloss/inline-hook instead of a
// DLL proxy. No camera history or depth buffer needed here (unlike motion blur), so the
// state machine below is the same detection logic with everything frame-to-frame
// (velocity, projection, previous camera) stripped out.
//
// The actual look (edge-detect -> green glow + scanlines) is an original shader written
// to approximate "oscilloscope vector lines", not a port of the uploaded VECTOR shader
// source — Bedrock's renderer doesn't expose the gbuffer/normal data that shaderpack's
// own composite passes rely on, so this is a from-scratch equivalent built on what's
// actually reachable here (the composited scene colour).

namespace {

using Clock = std::chrono::steady_clock;
VectorShaderModule* instance = nullptr;
void (*clearOriginal)(GLbitfield) = nullptr;
void (*clearBufferFvOriginal)(GLenum, GLint, const GLfloat*) = nullptr;
void (*clearBufferFiOriginal)(GLenum, GLint, GLfloat, GLint) = nullptr;
thread_local bool processing = false;
std::vector<bedrocktools::hooks::Handle> hooks;

struct GlState {
    GLint drawFramebuffer = 0;
    GLint readFramebuffer = 0;
    GLint program = 0;
    GLint vertexArray = 0;
    GLint activeTexture = 0;
    std::array<GLint, 4> viewport{};
    std::array<GLboolean, 4> colorMask{};
    GLint texture0 = 0;
    GLint sampler0 = 0;
    GLint unpackBuffer = 0;
    GLint texture1 = 0;
    GLint sampler1 = 0;
    std::array<GLboolean, 6> capabilities{};
    static constexpr std::array<GLenum, 6> names{
        GL_BLEND, GL_DEPTH_TEST, GL_STENCIL_TEST, GL_CULL_FACE, GL_SCISSOR_TEST, GL_RASTERIZER_DISCARD};

    GlState() {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFramebuffer);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFramebuffer);
        glGetIntegerv(GL_CURRENT_PROGRAM, &program);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vertexArray);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &activeTexture);
        glGetIntegerv(GL_VIEWPORT, viewport.data());
        glGetBooleanv(GL_COLOR_WRITEMASK, colorMask.data());
        for (std::size_t index = 0; index < names.size(); ++index) capabilities[index] = glIsEnabled(names[index]);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture0);
        glGetIntegerv(GL_SAMPLER_BINDING, &sampler0);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpackBuffer);
        glActiveTexture(GL_TEXTURE1);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture1);
        glGetIntegerv(GL_SAMPLER_BINDING, &sampler1);
        glActiveTexture(activeTexture);
    }

    ~GlState() {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFramebuffer);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, readFramebuffer);
        glUseProgram(program);
        glBindVertexArray(vertexArray);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture0);
        glBindSampler(0, sampler0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, texture1);
        glBindSampler(1, sampler1);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpackBuffer);
        glActiveTexture(activeTexture);
        glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
        glColorMask(colorMask[0], colorMask[1], colorMask[2], colorMask[3]);
        for (std::size_t index = 0; index < names.size(); ++index)
            capabilities[index] ? glEnable(names[index]) : glDisable(names[index]);
    }

    void prepare(GLuint vao) const {
        for (auto capability : names) glDisable(capability);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBindVertexArray(vao);
        glBindSampler(0, 0);  // the game's sampler can make our texture read as black
    }
};

constexpr const char* vertexShader = R"(#version 300 es
precision highp float;
out vec2 uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Sobel edge-detect on scene luminance, drawn back as a glowing line colour over a
// mostly-dark background, with a soft vertical scanline modulation for the CRT feel.
constexpr const char* vectorFragmentShader = R"(#version 300 es
precision highp float;
precision highp sampler2D;
in vec2 uv;
layout(location = 0) out vec4 result;
uniform sampler2D scene;
uniform sampler2D oreMask;
uniform vec2 sceneSize;
uniform vec3 glowColor;
uniform float edgeStrength;
uniform float scanlineStrength;
uniform float backgroundMix;
uniform float time;

float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }

void main() {
    vec2 texel = 1.0 / sceneSize;
    vec4 ore = texture(oreMask, uv);
    if (ore.a < 0.5) { result = vec4(texture(scene, uv).rgb, 1.0); return; }  // world stays normal
    float tl = luma(texture(scene, uv + texel * vec2(-1.0,  1.0)).rgb);
    float tc = luma(texture(scene, uv + texel * vec2( 0.0,  1.0)).rgb);
    float tr = luma(texture(scene, uv + texel * vec2( 1.0,  1.0)).rgb);
    float ml = luma(texture(scene, uv + texel * vec2(-1.0,  0.0)).rgb);
    float mr = luma(texture(scene, uv + texel * vec2( 1.0,  0.0)).rgb);
    float bl = luma(texture(scene, uv + texel * vec2(-1.0, -1.0)).rgb);
    float bc = luma(texture(scene, uv + texel * vec2( 0.0, -1.0)).rgb);
    float br = luma(texture(scene, uv + texel * vec2( 1.0, -1.0)).rgb);

    float gx = -tl - 2.0 * ml - bl + tr + 2.0 * mr + br;
    float gy =  tl + 2.0 * tc + tr - bl - 2.0 * bc - br;
    float edge = clamp(sqrt(gx * gx + gy * gy) * edgeStrength, 0.0, 1.0);

    vec3 original = texture(scene, uv).rgb;
    vec3 background = original * backgroundMix;
    // Outline where the mask ends, so each ore is visible even on a flat surface.
    float inside = min(min(texture(oreMask, uv + texel * vec2(3.0, 0.0)).a, texture(oreMask, uv - texel * vec2(3.0, 0.0)).a),
                       min(texture(oreMask, uv + texel * vec2(0.0, 3.0)).a, texture(oreMask, uv - texel * vec2(0.0, 3.0)).a));
    vec3 lines = ore.rgb * max(edge, 1.0 - step(0.5, inside));
    background = mix(background, ore.rgb, 0.25);

    float scan = 0.65 + 0.35 * sin(uv.y * sceneSize.y * 3.14159265 + time * 4.0);
    lines *= mix(1.0, scan, scanlineStrength);

    result = vec4(background + lines, 1.0);
}
)";

GLuint compile(GLenum type, const char* source) {
    GLuint shader = glCreateShader(type);
    if (!shader) return 0;
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint success = GL_FALSE;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (success == GL_TRUE) return shader;
    std::array<char, 1024> message{};
    glGetShaderInfoLog(shader, message.size(), nullptr, message.data());
    __android_log_print(ANDROID_LOG_WARN, "BedrockTools", "Vector shader: %s", message.data());
    glDeleteShader(shader);
    return 0;
}

GLuint linkProgram(const char* fragmentSource) {
    GLuint vertex = compile(GL_VERTEX_SHADER, vertexShader);
    GLuint fragment = compile(GL_FRAGMENT_SHADER, fragmentSource);
    if (!vertex || !fragment) {
        if (vertex) glDeleteShader(vertex);
        if (fragment) glDeleteShader(fragment);
        return 0;
    }
    GLuint value = glCreateProgram();
    glAttachShader(value, vertex);
    glAttachShader(value, fragment);
    glLinkProgram(value);
    glDeleteShader(vertex);
    glDeleteShader(fragment);
    GLint success = GL_FALSE;
    glGetProgramiv(value, GL_LINK_STATUS, &success);
    if (success == GL_TRUE) return value;
    std::array<char, 1024> message{};
    glGetProgramInfoLog(value, message.size(), nullptr, message.data());
    __android_log_print(ANDROID_LOG_WARN, "BedrockTools", "Vector program: %s", message.data());
    glDeleteProgram(value);
    return 0;
}

GLuint makeSceneTexture(int width, int height) {
    GLuint value = 0;
    glGenTextures(1, &value);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, value);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    return value;
}

void hookAddress(std::uintptr_t target, void* detour, void** original) {
    if (!target) return;
    auto handle = bedrocktools::hooks::install(reinterpret_cast<void*>(target), detour, original);
    if (handle) hooks.push_back(handle);
}

void clearHook(GLbitfield mask) {
    if (instance && !processing) instance->beforeClear(mask);
    if (clearOriginal) clearOriginal(mask);
}

void clearBufferFvHook(GLenum buffer, GLint drawBuffer, const GLfloat* values) {
    if (instance && !processing && drawBuffer == 0)
        instance->beforeClear(buffer == GL_DEPTH ? GL_DEPTH_BUFFER_BIT : buffer == GL_COLOR ? GL_COLOR_BUFFER_BIT : 0);
    if (clearBufferFvOriginal) clearBufferFvOriginal(buffer, drawBuffer, values);
}

void clearBufferFiHook(GLenum buffer, GLint drawBuffer, GLfloat depth, GLint stencil) {
    if (instance && !processing && buffer == GL_DEPTH_STENCIL)
        instance->beforeClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    if (clearBufferFiOriginal) clearBufferFiOriginal(buffer, drawBuffer, depth, stencil);
}

}  // namespace

struct VectorShaderModule::State {
    std::atomic_bool worldActive{false};
    std::atomic_bool releaseRequested{false};
    std::atomic_bool reset{true};
    EGLContext context = EGL_NO_CONTEXT;
    EGLSurface surface = EGL_NO_SURFACE;
    GLuint sceneTexture = 0;
    GLuint sceneFramebuffer = 0;
    GLuint vao = 0;
    GLuint shaderProgram = 0;
    GLuint maskTexture = 0;
    GLuint maskFramebuffer = 0;
    int maskWidth = 0;
    int maskHeight = 0;
    bool maskReady = false;
    GLint maskPrevious = 0;
    GLint uScene = -1, uSceneSize = -1, uGlow = -1, uEdge = -1, uScanline = -1, uBackground = -1, uTime = -1;
    int width = 0;
    int height = 0;
    GLint worldFramebuffer = -1;
    GLint sceneStartProgram = 0;
    EGLint sceneSurfaceWidth = 0;
    EGLint sceneSurfaceHeight = 0;
    bool sceneStarted = false;
    bool processed = false;
    bool failed = false;
    Clock::time_point start{};

    void release() {
        if (sceneTexture) glDeleteTextures(1, &sceneTexture);
        if (sceneFramebuffer) glDeleteFramebuffers(1, &sceneFramebuffer);
        if (vao) glDeleteVertexArrays(1, &vao);
        if (shaderProgram) glDeleteProgram(shaderProgram);
        if (maskTexture) glDeleteTextures(1, &maskTexture);
        if (maskFramebuffer) glDeleteFramebuffers(1, &maskFramebuffer);
        forget();
    }

    void forget() {
        sceneTexture = sceneFramebuffer = vao = shaderProgram = 0;
        width = height = 0;
        maskTexture = maskFramebuffer = 0;
        maskWidth = maskHeight = 0;
        maskReady = false;
        failed = false;
    }

    bool initialize() {
        if (failed) return false;
        if (shaderProgram && vao) return true;
        shaderProgram = linkProgram(vectorFragmentShader);
        glGenVertexArrays(1, &vao);
        if (!shaderProgram || !vao) { failed = true; return false; }
        glUseProgram(shaderProgram);
        uScene = glGetUniformLocation(shaderProgram, "scene");
        uSceneSize = glGetUniformLocation(shaderProgram, "sceneSize");
        uGlow = glGetUniformLocation(shaderProgram, "glowColor");
        uEdge = glGetUniformLocation(shaderProgram, "edgeStrength");
        uScanline = glGetUniformLocation(shaderProgram, "scanlineStrength");
        uBackground = glGetUniformLocation(shaderProgram, "backgroundMix");
        uTime = glGetUniformLocation(shaderProgram, "time");
        glUniform1i(uScene, 0);
        glUniform1i(glGetUniformLocation(shaderProgram, "oreMask"), 1);
        start = Clock::now();
        return glGetError() == GL_NO_ERROR;
    }

    bool allocate(int newWidth, int newHeight) {
        if (width == newWidth && height == newHeight && sceneTexture && sceneFramebuffer) return true;
        if (sceneTexture) glDeleteTextures(1, &sceneTexture);
        sceneTexture = makeSceneTexture(newWidth, newHeight);
        if (!sceneFramebuffer) glGenFramebuffers(1, &sceneFramebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, sceneFramebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, sceneTexture, 0);
        const bool complete = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
        if (!complete || glGetError() != GL_NO_ERROR) { width = height = 0; return false; }
        width = newWidth;
        height = newHeight;
        return true;
    }
};

VectorShaderModule::VectorShaderModule()
    : Module("Vector Shader", "Green oscilloscope-style edge-glow over the world (Bedrock take on the VECTOR shaderpack look)."),
      m_state(std::make_unique<State>()) {
    instance = this;
}

VectorShaderModule::~VectorShaderModule() {
    onDisable();
    for (auto handle : hooks) bedrocktools::hooks::remove(handle);
    hooks.clear();
    if (instance == this) instance = nullptr;
}

void VectorShaderModule::onInit() {
    void* library = bedrocktools::hooks::openLibrary("libGLESv2.so");
    if (library) {
        hookAddress(bedrocktools::hooks::symbol(library, "glClear"), reinterpret_cast<void*>(clearHook), reinterpret_cast<void**>(&clearOriginal));
        hookAddress(bedrocktools::hooks::symbol(library, "glClearBufferfv"), reinterpret_cast<void*>(clearBufferFvHook), reinterpret_cast<void**>(&clearBufferFvOriginal));
        hookAddress(bedrocktools::hooks::symbol(library, "glClearBufferfi"), reinterpret_cast<void*>(clearBufferFiHook), reinterpret_cast<void**>(&clearBufferFiOriginal));
        bedrocktools::hooks::closeLibrary(library);
    }
    bedrocktools::events::bus().subscribe<bedrocktools::events::ClientInstanceUpdateEvent>([this](auto& event) {
        void* client = event.clientInstance;
        void* player = nullptr;
        if (client) {
            const auto address = bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::ClientInstanceGetLocalPlayer);
            if (address) player = reinterpret_cast<void* (*)(void*)>(address)(client);
        }
        m_state->worldActive.store(player != nullptr && !ModuleRegistry::get().keybindBlocked(), std::memory_order_release);
        if (!player || ModuleRegistry::get().keybindBlocked()) m_state->reset.store(true, std::memory_order_release);
    });
}

void VectorShaderModule::onEnable() {
    m_state->reset.store(true, std::memory_order_release);
    m_active.store(true, std::memory_order_release);
}

void VectorShaderModule::onDisable() {
    m_active.store(false, std::memory_order_release);
    m_state->releaseRequested.store(true, std::memory_order_release);
    m_state->reset.store(true, std::memory_order_release);
}

void VectorShaderModule::onFrame() {
    auto& state = *m_state;
    if (eglGetCurrentContext() != state.context || eglGetCurrentSurface(EGL_DRAW) != state.surface) return;
    state.sceneStarted = false;
    state.processed = false;
    state.worldFramebuffer = -1;
}

void VectorShaderModule::beforeClear(unsigned int mask) {
    auto& state = *m_state;
    if (state.releaseRequested.load(std::memory_order_acquire) && eglGetCurrentContext() == state.context && state.context != EGL_NO_CONTEXT) {
        GlState saved;
        state.release();
        state.releaseRequested.store(false, std::memory_order_release);
    }
    if (!m_active.load(std::memory_order_acquire) || !state.worldActive.load(std::memory_order_acquire)) return;
    const bool colorClear = (mask & GL_COLOR_BUFFER_BIT) != 0;
    if (!colorClear && (!(mask & GL_DEPTH_BUFFER_BIT) || !state.sceneStarted || state.processed)) return;

    EGLContext context = eglGetCurrentContext();
    EGLSurface surface = eglGetCurrentSurface(EGL_DRAW);
    EGLDisplay display = eglGetCurrentDisplay();
    if (context == EGL_NO_CONTEXT || surface == EGL_NO_SURFACE || display == EGL_NO_DISPLAY) return;
    const bool sameSurface = state.context == context && state.surface == surface;
    if (sameSurface && state.processed) return;
    if (state.context != context) {
        GLint major = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &major);
        if (major < 3) return;
    }

    GLint viewport[4]{};
    glGetIntegerv(GL_VIEWPORT, viewport);
    EGLint width = state.sceneSurfaceWidth;
    EGLint height = state.sceneSurfaceHeight;
    if ((colorClear || !sameSurface) &&
        (!eglQuerySurface(display, surface, EGL_WIDTH, &width) || !eglQuerySurface(display, surface, EGL_HEIGHT, &height))) return;
    if (viewport[0] != 0 || viewport[1] != 0 || viewport[2] != width || viewport[3] != height || width < 64 || height < 64) return;
    // Same guards as Motion Blur: skip partial (scissored) clears and targets without depth.
    if (glIsEnabled(GL_SCISSOR_TEST)) {
        GLint scissor[4]{};
        glGetIntegerv(GL_SCISSOR_BOX, scissor);
        if (scissor[0] > 0 || scissor[1] > 0 || scissor[0] + scissor[2] < width || scissor[1] + scissor[3] < height) return;
    }
    GLint depthBits = 0;
    glGetIntegerv(GL_DEPTH_BITS, &depthBits);
    if (depthBits == 0) return;

    if (!sameSurface) {
        if (state.context == context) state.release();
        else state.forget();
        state.context = context;
        state.surface = surface;
        state.sceneStarted = false;
        state.processed = false;
    }
    if (state.reset.exchange(false, std::memory_order_acq_rel)) {
        state.sceneStarted = false;
        state.processed = false;
    }

    GLint framebuffer = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &framebuffer);
    if (colorClear) {
        if (!state.processed) {
            state.sceneStarted = true;
            state.sceneSurfaceWidth = width;
            state.sceneSurfaceHeight = height;
            state.worldFramebuffer = framebuffer;
            glGetIntegerv(GL_CURRENT_PROGRAM, &state.sceneStartProgram);
        }
        return;
    }
    if (!state.sceneStarted || state.processed || framebuffer != state.worldFramebuffer) return;
    if (!state.maskReady) return;  // no ore drawn yet, leave the frame alone
    GLint sceneProgram = 0;
    glGetIntegerv(GL_CURRENT_PROGRAM, &sceneProgram);
    if (!sceneProgram || sceneProgram == state.sceneStartProgram) return;
    state.processed = true;

    if (glGetError() != GL_NO_ERROR) return;
    processing = true;
    struct ProcessingGuard { ~ProcessingGuard() { processing = false; } } processingGuard;
    GlState saved;
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    if (framebuffer) {
        GLint component = 0;
        glGetFramebufferAttachmentParameteriv(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_COMPONENT_TYPE, &component);
        if (component != GL_UNSIGNED_NORMALIZED) return;
    }
    if (!state.initialize() || !state.allocate(width, height)) return;
    saved.prepare(state.vao);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, framebuffer);
    GLint readBuffer = 0;
    glGetIntegerv(GL_READ_BUFFER, &readBuffer);
    glReadBuffer(framebuffer ? GL_COLOR_ATTACHMENT0 : GL_BACK);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, state.sceneFramebuffer);
    glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    const bool copied = glGetError() == GL_NO_ERROR;
    glReadBuffer(readBuffer);
    if (!copied) return;

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
    glViewport(0, 0, width, height);
    glUseProgram(state.shaderProgram);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, state.sceneTexture);
    glUniform2f(state.uSceneSize, static_cast<float>(width), static_cast<float>(height));
    glUniform3f(state.uGlow, m_glowR.load(std::memory_order_relaxed), m_glowG.load(std::memory_order_relaxed), m_glowB.load(std::memory_order_relaxed));
    glUniform1f(state.uEdge, m_edgeStrength.load(std::memory_order_relaxed));
    glUniform1f(state.uScanline, m_scanlineStrength.load(std::memory_order_relaxed));
    glUniform1f(state.uBackground, m_backgroundMix.load(std::memory_order_relaxed));
    glUniform1f(state.uTime, std::chrono::duration<float>(Clock::now() - state.start).count());
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, state.maskTexture);
    glBindSampler(1, 0);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    state.maskReady = false;
}

bool VectorShaderModule::maskBegin() {
    auto& state = *m_state;
    if (!m_active.load(std::memory_order_acquire) || state.context == EGL_NO_CONTEXT ||
        eglGetCurrentContext() != state.context) return false;
    GLint viewport[4]{};
    glGetIntegerv(GL_VIEWPORT, viewport);
    if (viewport[2] < 64 || viewport[3] < 64) return false;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &state.maskPrevious);
    if (!state.maskTexture || state.maskWidth != viewport[2] || state.maskHeight != viewport[3]) {
        GLint active = 0, bound = 0, unpack = 0;
        glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound);
        glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        if (state.maskTexture) glDeleteTextures(1, &state.maskTexture);
        state.maskTexture = makeSceneTexture(viewport[2], viewport[3]);
        glBindTexture(GL_TEXTURE_2D, bound);
        glActiveTexture(active);
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, unpack);
        if (!state.maskFramebuffer) glGenFramebuffers(1, &state.maskFramebuffer);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, state.maskFramebuffer);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, state.maskTexture, 0);
        state.maskWidth = viewport[2];
        state.maskHeight = viewport[3];
        state.maskReady = false;
    }
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, state.maskFramebuffer);
    if (!state.maskReady) {
        const GLfloat zero[4]{};
        const GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
        glDisable(GL_SCISSOR_TEST);
        processing = true;
        glClearBufferfv(GL_COLOR, 0, zero);
        processing = false;
        if (scissor) glEnable(GL_SCISSOR_TEST);
        state.maskReady = true;
    }
    return true;
}

void VectorShaderModule::maskEnd() {
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, m_state->maskPrevious);
}

bool vectorMaskBegin() { return instance && instance->maskBegin(); }
void vectorMaskEnd() { if (instance) instance->maskEnd(); }

void VectorShaderModule::onMenuRegistered() {
    using namespace pl::modmenu;
    ConfigSchemaBuilder schema;
    schema.defaultCategory("look").category("look", "Vector Look", "Edge glow and CRT feel");
    auto slider = [&](const char* key, const char* title, ConfigControlTypeV2 type, const char* low,
                      const char* high, const char* step, const char* description = "") {
        ConfigNodeV2 node;
        node.id = key;
        node.key = key;
        node.title = title;
        node.description = description;
        node.category = "look";
        node.type = type;
        node.minValue = low;
        node.maxValue = high;
        node.step = step;
        schema.node(std::move(node));
    };
    slider("edgeStrength", "Line Boldness", ConfigControlTypeV2::SliderFloat, "1", "20", "0.5",
        "How strongly edges get traced into glowing lines.");
    slider("glowR", "Glow Red", ConfigControlTypeV2::SliderFloat, "0", "1", "0.01");
    slider("glowG", "Glow Green", ConfigControlTypeV2::SliderFloat, "0", "1", "0.01");
    slider("glowB", "Glow Blue", ConfigControlTypeV2::SliderFloat, "0", "1", "0.01");
    slider("scanlineStrength", "Scanlines", ConfigControlTypeV2::SliderFloat, "0", "1", "0.05");
    slider("backgroundMix", "Background Visibility", ConfigControlTypeV2::SliderFloat, "0", "1", "0.05",
        "0 keeps the backdrop near-black; higher values let the original scene show through faintly.");
    pl::modmenu::setConfigSchemaJson(moduleId, schema.toJson());
}

void VectorShaderModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    m_edgeStrength.store(std::clamp(j.value("edgeStrength", m_edgeStrength.load()), 0.0f, 40.0f));
    m_glowR.store(std::clamp(j.value("glowR", m_glowR.load()), 0.0f, 1.0f));
    m_glowG.store(std::clamp(j.value("glowG", m_glowG.load()), 0.0f, 1.0f));
    m_glowB.store(std::clamp(j.value("glowB", m_glowB.load()), 0.0f, 1.0f));
    m_scanlineStrength.store(std::clamp(j.value("scanlineStrength", m_scanlineStrength.load()), 0.0f, 1.0f));
    m_backgroundMix.store(std::clamp(j.value("backgroundMix", m_backgroundMix.load()), 0.0f, 1.0f));
}

void VectorShaderModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["edgeStrength"] = m_edgeStrength.load();
    j["glowR"] = m_glowR.load();
    j["glowG"] = m_glowG.load();
    j["glowB"] = m_glowB.load();
    j["scanlineStrength"] = m_scanlineStrength.load();
    j["backgroundMix"] = m_backgroundMix.load();
}
