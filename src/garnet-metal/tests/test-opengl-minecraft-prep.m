#define GL_SILENCE_DEPRECATION
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <OpenGL/gl3.h>
#import <QuartzCore/QuartzCore.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

static void failf(const char *msg) __attribute__((noreturn));
static void failf(const char *msg) {
    fprintf(stderr, "OPENGL_MINECRAFT_PREP_FAIL: %s\n", msg);
    exit(1);
}

static void require(BOOL cond, const char *msg) {
    if (!cond) failf(msg);
}

static void check_gl(const char *where) {
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        fprintf(stderr, "OPENGL_MINECRAFT_PREP_FAIL: glGetError=0x%04x at %s\n", (unsigned)err, where);
        exit(1);
    }
}

static void pump_events(void) {
    for (int i = 0; i < 8; i++) {
        NSEvent *ev = [NSApp nextEventMatchingMask:NSEventMaskAny
                                         untilDate:[NSDate dateWithTimeIntervalSinceNow:0.005]
                                            inMode:NSDefaultRunLoopMode
                                           dequeue:YES];
        if (!ev) break;
        [NSApp sendEvent:ev];
    }
    [NSApp updateWindows];
}

static GLuint compile_shader(GLenum type, const char *src, const char *label) {
    GLuint s = glCreateShader(type);
    require(s != 0, "glCreateShader failed");
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei len = 0;
        glGetShaderInfoLog(s, (GLsizei)sizeof(log), &len, log);
        fprintf(stderr, "OPENGL_MINECRAFT_PREP_FAIL: %s compile error: %s\n", label, log);
        exit(1);
    }
    return s;
}

static GLuint link_program(const char *vsSrc, const char *fsSrc, const char *label) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsSrc, label);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsSrc, label);
    GLuint prog = glCreateProgram();
    require(prog != 0, "glCreateProgram failed");
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048];
        GLsizei len = 0;
        glGetProgramInfoLog(prog, (GLsizei)sizeof(log), &len, log);
        fprintf(stderr, "OPENGL_MINECRAFT_PREP_FAIL: %s link error: %s\n", label, log);
        exit(1);
    }
    return prog;
}

typedef struct {
    float pos[3];
    float uv[2];
    float color[3];
} VoxelVertex;

typedef struct {
    float mvp[16];
    float params[4];
} FrameUBO;

static void make_cube(VoxelVertex outVerts[24], uint16_t outIdx[36],
                      float cx, float cy, float cz, float half,
                      float r, float g, float b) {
    static const float facePos[6][4][3] = {
        { { -1, -1, -1 }, {  1, -1, -1 }, {  1,  1, -1 }, { -1,  1, -1 } }, // front (-Z, CCW)
        { {  1, -1,  1 }, { -1, -1,  1 }, { -1,  1,  1 }, {  1,  1,  1 } }, // back  (+Z)
        { { -1, -1,  1 }, { -1, -1, -1 }, { -1,  1, -1 }, { -1,  1,  1 } }, // left  (-X)
        { {  1, -1, -1 }, {  1, -1,  1 }, {  1,  1,  1 }, {  1,  1, -1 } }, // right (+X)
        { { -1,  1, -1 }, {  1,  1, -1 }, {  1,  1,  1 }, { -1,  1,  1 } }, // top   (+Y)
        { { -1, -1,  1 }, {  1, -1,  1 }, {  1, -1, -1 }, { -1, -1, -1 } }, // bottom(-Y)
    };
    static const float uvs[4][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 1 } };
    for (int f = 0; f < 6; f++) {
        for (int v = 0; v < 4; v++) {
            VoxelVertex *dst = &outVerts[f * 4 + v];
            dst->pos[0] = cx + facePos[f][v][0] * half;
            dst->pos[1] = cy + facePos[f][v][1] * half;
            dst->pos[2] = cz + facePos[f][v][2] * half;
            dst->uv[0] = uvs[v][0];
            dst->uv[1] = uvs[v][1];
            dst->color[0] = r;
            dst->color[1] = g;
            dst->color[2] = b;
        }
        uint16_t base = (uint16_t)(f * 4);
        outIdx[f * 6 + 0] = base + 0;
        outIdx[f * 6 + 1] = base + 1;
        outIdx[f * 6 + 2] = base + 2;
        outIdx[f * 6 + 3] = base + 0;
        outIdx[f * 6 + 4] = base + 2;
        outIdx[f * 6 + 5] = base + 3;
    }
}

static void read_ndc_rgba(GLint bw, GLint bh, float nx, float ny, uint8_t rgba[4]) {
    GLint px = (GLint)lroundf((nx * 0.5f + 0.5f) * (float)(bw - 1));
    GLint py = (GLint)lroundf((ny * 0.5f + 0.5f) * (float)(bh - 1));
    if (px < 0) px = 0;
    if (py < 0) py = 0;
    if (px >= bw) px = bw - 1;
    if (py >= bh) py = bh - 1;
    glReadPixels(px, py, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    check_gl("glReadPixels");
}

static void verify_frame_pixels(GLint bw, GLint bh, const char *phase) {
    uint8_t bg[4], center[4], farRight[4], inst0[4], inst1[4], inst2[4], inst3[4];
    read_ndc_rgba(bw, bh, -0.85f, -0.85f, bg);
    read_ndc_rgba(bw, bh,  0.00f,  0.00f, center);
    read_ndc_rgba(bw, bh,  0.20f,  0.00f, farRight);
    read_ndc_rgba(bw, bh, -0.60f,  0.55f, inst0);
    read_ndc_rgba(bw, bh, -0.20f,  0.55f, inst1);
    read_ndc_rgba(bw, bh,  0.20f,  0.55f, inst2);
    read_ndc_rgba(bw, bh,  0.60f,  0.55f, inst3);

    printf("[%s %dx%d] bg=(%u,%u,%u) center=(%u,%u,%u) farRight=(%u,%u,%u) "
           "inst0=(%u,%u,%u) inst1=(%u,%u,%u) inst2=(%u,%u,%u) inst3=(%u,%u,%u)\n",
           phase, bw, bh,
           bg[0], bg[1], bg[2],
           center[0], center[1], center[2],
           farRight[0], farRight[1], farRight[2],
           inst0[0], inst0[1], inst0[2],
           inst1[0], inst1[1], inst1[2],
           inst2[0], inst2[1], inst2[2],
           inst3[0], inst3[1], inst3[2]);

    require(abs((int)bg[0] - 24) <= 8 && abs((int)bg[1] - 36) <= 8 && abs((int)bg[2] - 56) <= 8,
            "background clear color mismatch");
    require(center[1] > 150 && center[0] < 60 && center[2] < 80,
            "depth test failed: near green voxel did not occlude far red voxel");
    require(farRight[0] > 150 && farRight[1] < 60 && farRight[2] < 60,
            "glMultiDrawElementsBaseVertex second sub-mesh (far red) missing");
    require(inst0[2] > 140 && inst0[1] > 120 && inst0[0] < 60,
            "instanced voxel 0 (divisor-2 slot 0 cyan) mismatch");
    require(inst1[2] > 130 && inst1[1] > 100 && inst1[0] < 60,
            "instanced voxel 1 did not retain divisor-2 slot 0 cyan tint");
    require(inst2[0] > 140 && inst2[1] > 100 && inst2[2] < 60,
            "instanced voxel 2 did not advance divisor-2 to slot 1 amber tint");
    require(inst3[0] > 90 && inst3[0] < inst2[0] - 20,
            "2D texture array layer 1 modulation not observed on instanced voxel 3");
}

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL allowSoftware = NO;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--allow-software")) allowSoftware = YES;
        }

        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        [NSApp finishLaunching];

        const NSOpenGLPixelFormatAttribute attrs[] = {
            NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core,
            NSOpenGLPFADoubleBuffer,
            NSOpenGLPFAAccelerated,
            NSOpenGLPFANoRecovery,
            NSOpenGLPFAColorSize, 24,
            NSOpenGLPFAAlphaSize, 8,
            NSOpenGLPFADepthSize, 24,
            NSOpenGLPFAStencilSize, 8,
            0
        };
        NSOpenGLPixelFormat *pf = [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
        require(pf != nil, "NSOpenGLPixelFormat (OpenGL 4.1 Core + D24S8 + DoubleBuffer + Accelerated) returned nil");

        NSRect initialRect = NSMakeRect(0, 0, 640, 360);
        NSWindow *window = [[NSWindow alloc]
            initWithContentRect:initialRect
                      styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
                        backing:NSBackingStoreBuffered
                          defer:NO];
        window.releasedWhenClosed = NO;
        window.title = @"Garnet OpenGL 4.1 Minecraft Prep";

        NSOpenGLView *glView = [[NSOpenGLView alloc] initWithFrame:initialRect pixelFormat:pf];
        require(glView != nil, "NSOpenGLView creation failed");
        glView.wantsBestResolutionOpenGLSurface = YES;
        window.contentView = glView;
        [window center];
        [window makeKeyAndOrderFront:nil];
        pump_events();

        NSOpenGLContext *ctx = glView.openGLContext;
        require(ctx != nil, "NSOpenGLContext missing from NSOpenGLView");
        [ctx makeCurrentContext];
        GLint swapInterval = 0;
        [ctx setValues:&swapInterval forParameter:NSOpenGLContextParameterSwapInterval];
        [ctx update];

        const char *vendor = (const char *)glGetString(GL_VENDOR);
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        const char *version = (const char *)glGetString(GL_VERSION);
        const char *glsl = (const char *)glGetString(GL_SHADING_LANGUAGE_VERSION);
        GLint major = 0, minor = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &major);
        glGetIntegerv(GL_MINOR_VERSION, &minor);
        check_gl("glGetString/version");

        printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\nGL_SHADING_LANGUAGE_VERSION=%s\n",
               vendor ?: "(null)", renderer ?: "(null)", version ?: "(null)", glsl ?: "(null)");
        require(major == 4 && minor >= 1, "expected OpenGL 4.1 Core context");
        if (!allowSoftware) {
            require(renderer != NULL && strstr(renderer, "Apple Software Renderer") == NULL,
                    "fell back to Apple Software Renderer instead of Garnet Metal OpenGL");
        }

        // Program 1: Instanced voxel chunks with divisor-1 offset, divisor-2 biome tint,
        // sRGB mipmapped atlas, 2D texture array, and std140 UBO.
        const char *instVS =
            "#version 410 core\n"
            "layout(location = 0) in vec3 aPos;\n"
            "layout(location = 1) in vec2 aUV;\n"
            "layout(location = 2) in vec3 aChunkOffset;\n"
            "layout(location = 3) in vec4 aBiomeTint;\n"
            "layout(std140) uniform FrameUBO {\n"
            "    mat4 uMVP;\n"
            "    vec4 uParams;\n"
            "};\n"
            "out vec2 vUV;\n"
            "out vec4 vTint;\n"
            "flat out int vLayer;\n"
            "void main() {\n"
            "    vec3 p = aPos + aChunkOffset + vec3(uParams.x, 0.0, 0.0);\n"
            "    gl_Position = uMVP * vec4(p, 1.0);\n"
            "    vUV = aUV;\n"
            "    vTint = aBiomeTint * uParams.y;\n"
            "    vLayer = gl_InstanceID & 1;\n"
            "}\n";
        const char *instFS =
            "#version 410 core\n"
            "uniform sampler2D uAtlas;\n"
            "uniform sampler2DArray uBlockArray;\n"
            "in vec2 vUV;\n"
            "in vec4 vTint;\n"
            "flat in int vLayer;\n"
            "out vec4 oColor;\n"
            "void main() {\n"
            "    vec3 atlasSample = texture(uAtlas, vUV).rgb;\n"
            "    vec3 layerSample = texture(uBlockArray, vec3(vUV, float(vLayer))).rgb;\n"
            "    oColor = vec4(atlasSample * layerSample * vTint.rgb, 1.0);\n"
            "}\n";

        // Program 2: glMultiDrawElementsBaseVertex + depth test (Sodium chunk multi-draw profile).
        const char *multiVS =
            "#version 410 core\n"
            "layout(location = 0) in vec3 aPos;\n"
            "layout(location = 1) in vec2 aUV;\n"
            "layout(location = 2) in vec3 aColor;\n"
            "layout(std140) uniform FrameUBO {\n"
            "    mat4 uMVP;\n"
            "    vec4 uParams;\n"
            "};\n"
            "out vec3 vColor;\n"
            "void main() {\n"
            "    gl_Position = uMVP * vec4(aPos + vec3(uParams.x, 0.0, 0.0), 1.0);\n"
            "    vColor = aColor * uParams.y;\n"
            "}\n";
        const char *multiFS =
            "#version 410 core\n"
            "in vec3 vColor;\n"
            "out vec4 oColor;\n"
            "void main() {\n"
            "    oColor = vec4(vColor, 1.0);\n"
            "}\n";

        GLuint instProg = link_program(instVS, instFS, "instanced");
        GLuint multiProg = link_program(multiVS, multiFS, "multidraw");

        GLuint ubo = 0;
        glGenBuffers(1, &ubo);
        glBindBuffer(GL_UNIFORM_BUFFER, ubo);
        glBufferData(GL_UNIFORM_BUFFER, sizeof(FrameUBO), NULL, GL_DYNAMIC_DRAW);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, ubo);
        GLuint instBlock = glGetUniformBlockIndex(instProg, "FrameUBO");
        GLuint multiBlock = glGetUniformBlockIndex(multiProg, "FrameUBO");
        require(instBlock != GL_INVALID_INDEX && multiBlock != GL_INVALID_INDEX, "UBO block index lookup failed");
        glUniformBlockBinding(instProg, instBlock, 0);
        glUniformBlockBinding(multiProg, multiBlock, 0);
        check_gl("UBO setup");

        // sRGB 2D atlas with mipmaps.
        GLuint atlasTex = 0;
        glGenTextures(1, &atlasTex);
        glBindTexture(GL_TEXTURE_2D, atlasTex);
        uint8_t atlasPixels[64 * 64 * 4];
        for (int i = 0; i < 64 * 64; i++) {
            atlasPixels[i * 4 + 0] = 240;
            atlasPixels[i * 4 + 1] = 240;
            atlasPixels[i * 4 + 2] = 240;
            atlasPixels[i * 4 + 3] = 255;
        }
        glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlasPixels);
        glGenerateMipmap(GL_TEXTURE_2D);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        check_gl("sRGB atlas + mipmaps");

        // 2D texture array (2 layers) with mipmaps: layer 0 neutral white, layer 1 dimmed red/green.
        GLuint arrayTex = 0;
        glGenTextures(1, &arrayTex);
        glBindTexture(GL_TEXTURE_2D_ARRAY, arrayTex);
        uint8_t arrayPixels[2 * 32 * 32 * 4];
        for (int i = 0; i < 32 * 32; i++) {
            arrayPixels[i * 4 + 0] = 255;
            arrayPixels[i * 4 + 1] = 255;
            arrayPixels[i * 4 + 2] = 255;
            arrayPixels[i * 4 + 3] = 255;
            int j = 32 * 32 + i;
            arrayPixels[j * 4 + 0] = 160;
            arrayPixels[j * 4 + 1] = 200;
            arrayPixels[j * 4 + 2] = 255;
            arrayPixels[j * 4 + 3] = 255;
        }
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 32, 32, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, arrayPixels);
        glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        check_gl("2D texture array + mipmaps");

        glUseProgram(instProg);
        glUniform1i(glGetUniformLocation(instProg, "uAtlas"), 0);
        glUniform1i(glGetUniformLocation(instProg, "uBlockArray"), 1);

        // VAO 1: Instanced cube mesh + divisor-1 offsets + divisor-2 biome tints.
        VoxelVertex unitCube[24];
        uint16_t cubeIdx[36];
        make_cube(unitCube, cubeIdx, 0.0f, 0.0f, 0.0f, 0.14f, 1.0f, 1.0f, 1.0f);

        const float offsets[4][3] = {
            { -0.60f, 0.55f, 0.0f },
            { -0.20f, 0.55f, 0.0f },
            {  0.20f, 0.55f, 0.0f },
            {  0.60f, 0.55f, 0.0f },
        };
        const float biomeTints[2][4] = {
            { 0.08f, 0.85f, 0.96f, 1.0f }, // instances 0 & 1 (divisor 2 -> slot 0)
            { 0.96f, 0.72f, 0.08f, 1.0f }, // instances 2 & 3 (divisor 2 -> slot 1)
        };

        GLuint instVAO = 0, instVBO = 0, instEBO = 0, offVBO = 0, tintVBO = 0;
        glGenVertexArrays(1, &instVAO);
        glGenBuffers(1, &instVBO);
        glGenBuffers(1, &instEBO);
        glGenBuffers(1, &offVBO);
        glGenBuffers(1, &tintVBO);

        glBindVertexArray(instVAO);
        glBindBuffer(GL_ARRAY_BUFFER, instVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(unitCube), unitCube, GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, instEBO);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(cubeIdx), cubeIdx, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void *)offsetof(VoxelVertex, pos));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void *)offsetof(VoxelVertex, uv));

        glBindBuffer(GL_ARRAY_BUFFER, offVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(offsets), offsets, GL_STATIC_DRAW);
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(float) * 3, (void *)0);
        glVertexAttribDivisor(2, 1);

        glBindBuffer(GL_ARRAY_BUFFER, tintVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(biomeTints), biomeTints, GL_STATIC_DRAW);
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(float) * 4, (void *)0);
        glVertexAttribDivisor(3, 2);
        check_gl("instanced VAO + divisor 2");

        // VAO 2: Two sub-meshes in one VBO for glMultiDrawElementsBaseVertex + depth test.
        VoxelVertex multiVerts[48];
        uint16_t dummyIdx[36];
        make_cube(&multiVerts[0], dummyIdx, -0.04f, 0.0f, -0.30f, 0.18f, 0.08f, 0.90f, 0.16f); // Near Green
        make_cube(&multiVerts[24], dummyIdx,  0.08f, 0.0f,  0.40f, 0.18f, 0.92f, 0.10f, 0.10f); // Far Red

        GLuint multiVAO = 0, multiVBO = 0, multiEBO = 0;
        glGenVertexArrays(1, &multiVAO);
        glGenBuffers(1, &multiVBO);
        glGenBuffers(1, &multiEBO);

        glBindVertexArray(multiVAO);
        glBindBuffer(GL_ARRAY_BUFFER, multiVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(multiVerts), multiVerts, GL_STATIC_DRAW);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, multiEBO);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(cubeIdx), cubeIdx, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void *)offsetof(VoxelVertex, pos));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void *)offsetof(VoxelVertex, uv));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(VoxelVertex), (void *)offsetof(VoxelVertex, color));
        check_gl("multidraw VAO");

        const struct { CGFloat w, h; const char *label; } phases[3] = {
            { 640.0, 360.0, "initial-640x360" },
            { 960.0, 540.0, "resize-960x540" },
            { 854.0, 480.0, "resize-854x480" },
        };
        int totalFrames = 0;

        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LESS);
        glEnable(GL_CULL_FACE);
        glFrontFace(GL_CCW);
        glCullFace(GL_BACK);
        glEnable(GL_FRAMEBUFFER_SRGB);

        for (int p = 0; p < 3; p++) {
            if (p > 0) {
                [window setContentSize:NSMakeSize(phases[p].w, phases[p].h)];
                pump_events();
                [ctx update];
            }
            NSRect backing = [glView convertRectToBacking:glView.bounds];
            GLint bw = (GLint)lround(backing.size.width);
            GLint bh = (GLint)lround(backing.size.height);
            require(bw >= 320 && bh >= 240, "backing drawable dimensions collapsed after resize");

            for (int f = 0; f < 4; f++) {
                const BOOL verifyNow = (f == 3);
                FrameUBO uboData;
                memset(&uboData, 0, sizeof(uboData));
                uboData.mvp[0] = 1.0f; uboData.mvp[5] = 1.0f; uboData.mvp[10] = 1.0f; uboData.mvp[15] = 1.0f;
                uboData.params[0] = verifyNow ? 0.0f : 0.04f * sinf((float)totalFrames);
                uboData.params[1] = 1.0f;

                glBindBuffer(GL_UNIFORM_BUFFER, ubo);
                glBufferSubData(GL_UNIFORM_BUFFER, 0, sizeof(uboData), &uboData);

                glViewport(0, 0, bw, bh);
                // Clear with GL_FRAMEBUFFER_SRGB disabled so clear RGB bytes are linear exact.
                glDisable(GL_FRAMEBUFFER_SRGB);
                glClearColor(24.0f / 255.0f, 36.0f / 255.0f, 56.0f / 255.0f, 1.0f);
                glClearDepth(1.0);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
                glEnable(GL_FRAMEBUFFER_SRGB);

                // Draw 1: glMultiDrawElementsBaseVertex (Near Green first, Far Red second).
                const GLsizei counts[2] = { 36, 36 };
                const void *idxPtrs[2] = { (void *)0, (void *)0 };
                const GLint baseVerts[2] = { 0, 24 };
                glUseProgram(multiProg);
                glBindVertexArray(multiVAO);
                glMultiDrawElementsBaseVertex(GL_TRIANGLES, counts, GL_UNSIGNED_SHORT, idxPtrs, 2, baseVerts);

                // Draw 2: glDrawElementsInstanced with divisor-1 offsets and divisor-2 tints.
                glUseProgram(instProg);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, atlasTex);
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D_ARRAY, arrayTex);
                glBindVertexArray(instVAO);
                glDrawElementsInstanced(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, (void *)0, 4);

                GLsync sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
                require(sync != NULL, "glFenceSync returned NULL");
                GLenum waitRc = glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 2000000000ULL);
                glDeleteSync(sync);
                require(waitRc == GL_ALREADY_SIGNALED || waitRc == GL_CONDITION_SATISFIED,
                        "glClientWaitSync timed out or failed");
                check_gl("frame draw + fence");

                if (verifyNow) {
                    glReadBuffer(GL_BACK);
                    verify_frame_pixels(bw, bh, phases[p].label);
                }

                [ctx flushBuffer];
                pump_events();
                totalFrames++;
            }
        }

        glDeleteVertexArrays(1, &instVAO);
        glDeleteVertexArrays(1, &multiVAO);
        glDeleteBuffers(1, &instVBO);
        glDeleteBuffers(1, &instEBO);
        glDeleteBuffers(1, &offVBO);
        glDeleteBuffers(1, &tintVBO);
        glDeleteBuffers(1, &multiVBO);
        glDeleteBuffers(1, &multiEBO);
        glDeleteBuffers(1, &ubo);
        glDeleteTextures(1, &atlasTex);
        glDeleteTextures(1, &arrayTex);
        glDeleteProgram(instProg);
        glDeleteProgram(multiProg);
        [NSOpenGLContext clearCurrentContext];
        [window close];

        printf("OPENGL_MINECRAFT_PREP_PASS vendor=\"%s\" renderer=\"%s\" version=\"%s\" "
               "divisor2=1 multidraw=1 tex2darray=1 srgb_mips=1 depth=1 fence=1 resizes=2 frames=%d\n",
               vendor ?: "", renderer ?: "", version ?: "", totalFrames);
    }
    return 0;
}

#pragma clang diagnostic pop
