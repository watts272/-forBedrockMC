// shader_host.cpp —— 把 filter.vert / filter.frag 作为整屏后处理叠到游戏画面上
// 原理：hook eglSwapBuffers，在每帧提交前把画面拷到纹理，用着色器画回屏幕。
// 仅适用于 OpenGL ES 渲染（游戏设置里图形 API 选 OpenGL；Vulkan 下无效）。
//
// 依赖：Android NDK + 一个 inline hook 库（这里用 Dobby 的 DobbyHook 接口，
//       也可换成 ShadowHook 等，只需替换 install_hook 里一行）。

#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <time.h>
#include <stdio.h>
#include <string>
#include <fstream>
#include <sstream>

#include "dobby.h"   // 来自 Dobby 项目

#define TAG "ShaderHost"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

// 着色器文件位置：游戏自己的外部存储目录（游戏进程有读权限）。
// 把 filter.vert / filter.frag 放到这里。
static const char* VERT_PATH = "/sdcard/Android/data/com.mojang.minecraftpe/files/filter.vert";
static const char* FRAG_PATH = "/sdcard/Android/data/com.mojang.minecraftpe/files/filter.frag";

typedef EGLBoolean (*SwapFn)(EGLDisplay, EGLSurface);
static SwapFn g_origSwap = nullptr;

static bool   g_inited = false, g_failed = false;
static GLuint g_prog = 0, g_vao = 0, g_tex = 0;
static GLint  g_uRes = -1, g_uTime = -1, g_uScene = -1;
static int    g_w = 0, g_h = 0;
static double g_t0 = 0;

static double now_sec() {
    timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static bool read_file(const char* path, std::string& out) {
    std::ifstream f(path);
    if (!f) { LOGE("cannot open %s", path); return false; }
    std::stringstream ss; ss << f.rdbuf(); out = ss.str();
    return true;
}

static GLuint compile(GLenum type, const std::string& src) {
    GLuint s = glCreateShader(type);
    const char* p = src.c_str();
    glShaderSource(s, 1, &p, nullptr);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024]; glGetShaderInfoLog(s, sizeof log, nullptr, log);
        LOGE("shader compile failed: %s", log);
        glDeleteShader(s); return 0;
    }
    return s;
}

static bool init_gl() {
    std::string vs, fs;
    if (!read_file(VERT_PATH, vs) || !read_file(FRAG_PATH, fs)) return false;
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) return false;
    g_prog = glCreateProgram();
    glAttachShader(g_prog, v); glAttachShader(g_prog, f);
    glLinkProgram(g_prog);
    glDeleteShader(v); glDeleteShader(f);
    GLint ok = 0; glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024]; glGetProgramInfoLog(g_prog, sizeof log, nullptr, log);
        LOGE("link failed: %s", log); return false;
    }
    g_uRes   = glGetUniformLocation(g_prog, "uResolution");
    g_uTime  = glGetUniformLocation(g_prog, "uTime");
    g_uScene = glGetUniformLocation(g_prog, "uScene");
    glGenVertexArrays(1, &g_vao);
    glGenTextures(1, &g_tex);
    g_t0 = now_sec();
    LOGI("initialized");
    return true;
}

static void apply_filter(EGLDisplay dpy, EGLSurface surf) {
    EGLint w = 0, h = 0;
    eglQuerySurface(dpy, surf, EGL_WIDTH, &w);
    eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
    if (w <= 0 || h <= 0) return;

    // ---- 保存游戏的 GL 状态 ----
    GLint prog, vao, tex, atex, drawFbo, readFbo, vp[4];
    glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &atex);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &drawFbo);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &readFbo);
    glGetIntegerv(GL_VIEWPORT, vp);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
    GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST),
              cull = glIsEnabled(GL_CULL_FACE), scis = glIsEnabled(GL_SCISSOR_TEST),
              sten = glIsEnabled(GL_STENCIL_TEST);

    // ---- 拷贝当前画面（默认帧缓冲）到纹理 ----
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    if (w != g_w || h != g_h) {
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, w, h, 0);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g_w = w; g_h = h;
    } else {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
    }

    // ---- 全屏绘制 ----
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, w, h);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
    glUseProgram(g_prog);
    glUniform1i(g_uScene, 0);
    glUniform2f(g_uRes, (float)w, (float)h);
    glUniform1f(g_uTime, (float)(now_sec() - g_t0));
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);

    // ---- 还原状态 ----
    glBindVertexArray(vao);
    glUseProgram(prog);
    glBindTexture(GL_TEXTURE_2D, tex);
    glActiveTexture(atex);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, drawFbo);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, readFbo);
    glViewport(vp[0], vp[1], vp[2], vp[3]);
    if (blend) glEnable(GL_BLEND);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (cull)  glEnable(GL_CULL_FACE);
    if (scis)  glEnable(GL_SCISSOR_TEST);
    if (sten)  glEnable(GL_STENCIL_TEST);
}

static EGLBoolean my_swap(EGLDisplay dpy, EGLSurface surf) {
    if (!g_failed && eglGetCurrentContext() != EGL_NO_CONTEXT) {
        if (!g_inited) { g_inited = init_gl(); if (!g_inited) g_failed = true; }
        if (g_inited) apply_filter(dpy, surf);
    }
    return g_origSwap(dpy, surf);
}

static void install_hook() {
    if (DobbyHook((void*)eglSwapBuffers, (void*)my_swap, (void**)&g_origSwap) == 0)
        LOGI("eglSwapBuffers hooked");
    else
        LOGE("hook failed");
}

__attribute__((constructor)) static void on_load() { install_hook(); }
