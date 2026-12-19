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

#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define TAG "ShaderHost"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, TAG, __VA_ARGS__)

// 着色器文件位置：游戏自己的外部存储目录（游戏进程有读权限）。
// 把 filter.vert / filter.frag 放到这里。
// 默认优先用「.so 所在目录」，失败时退回下面的固定目录（可自行修改）。
#define FALLBACK_DIR "/sdcard/Android/data/com.mojang.minecraftpe/files/"
static std::string g_vertPathS = FALLBACK_DIR "filter.vert";
static std::string g_fragPathS = FALLBACK_DIR "filter.frag";
#define VERT_PATH g_vertPathS.c_str()
#define FRAG_PATH g_fragPathS.c_str()

static void resolve_paths();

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

#include <sys/stat.h>
static time_t g_lastMtime = 0;
static int    g_frame = 0;

static time_t file_mtime(const char* p) {
    struct stat st;
    return stat(p, &st) == 0 ? st.st_mtime : 0;
}

// 编译并替换着色器程序；失败时保留旧程序（调参写错了也不会黑屏/崩溃）
static bool reload_program() {
    std::string vs, fs;
    if (!read_file(VERT_PATH, vs) || !read_file(FRAG_PATH, fs)) return false;
    GLuint v = compile(GL_VERTEX_SHADER, vs), f = compile(GL_FRAGMENT_SHADER, fs);
    if (!v || !f) { if (v) glDeleteShader(v); if (f) glDeleteShader(f); return false; }
    GLuint p = glCreateProgram();
    glAttachShader(p, v); glAttachShader(p, f);
    glLinkProgram(p);
    glDeleteShader(v); glDeleteShader(f);
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024]; glGetProgramInfoLog(p, sizeof log, nullptr, log);
        LOGE("link failed: %s", log); glDeleteProgram(p); return false;
    }
    if (g_prog) glDeleteProgram(g_prog);
    g_prog = p;
    g_uRes   = glGetUniformLocation(g_prog, "uResolution");
    g_uTime  = glGetUniformLocation(g_prog, "uTime");
    g_uScene = glGetUniformLocation(g_prog, "uScene");
    g_lastMtime = file_mtime(FRAG_PATH);
    LOGI("shader (re)loaded");
    return true;
}

static bool init_gl() {
    const char* ver = (const char*)glGetString(GL_VERSION);
    LOGI("GL_VERSION: %s", ver ? ver : "(null)");
    if (!ver || !strstr(ver, "OpenGL ES 3")) { LOGE("context is not GLES3, abort"); return false; }
    if (!reload_program()) return false;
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
        glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 0, 0, w, h, 0);  // RGB 对有无 alpha 的表面都合法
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
        if (g_inited) {
            // 热重载：约每 30 帧检查一次 filter.frag 是否被修改
            if (++g_frame % 30 == 0) {
                time_t m = file_mtime(FRAG_PATH);
                if (m && m != g_lastMtime) reload_program();
            }
            apply_filter(dpy, surf);
        }
    }
    return g_origSwap(dpy, surf);
}

// ---- 无第三方依赖的 GOT/PLT hook：改写各已加载库里 eglSwapBuffers 的导入槽 ----
static int g_patched = 0;

static void patch_relocs(ElfW(Addr) base, const ElfW(Rela)* rel, size_t bytes,
                         const ElfW(Sym)* symtab, const char* strtab) {
    for (size_t i = 0; i < bytes / sizeof(ElfW(Rela)); i++) {
        unsigned type = ELF64_R_TYPE(rel[i].r_info);
        if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT) continue;
        const char* name = strtab + symtab[ELF64_R_SYM(rel[i].r_info)].st_name;
        if (strcmp(name, "eglSwapBuffers") != 0) continue;
        void** slot = (void**)(base + rel[i].r_offset);
        uintptr_t page = (uintptr_t)slot & ~(uintptr_t)(sysconf(_SC_PAGESIZE) - 1);
        if (mprotect((void*)page, sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE) != 0) continue;
        *slot = (void*)my_swap;
        g_patched++;
    }
}

static int phdr_cb(struct dl_phdr_info* info, size_t, void*) {
    // 只改游戏本体的导入表。系统库（如 libhwui）也会调用 eglSwapBuffers，
    // 误改它们会让我们的 GL 代码跑在别的线程/上下文里，导致崩溃。
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libminecraftpe")) return 0;
    const ElfW(Dyn)* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
            dyn = (const ElfW(Dyn)*)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    if (!dyn) return 0;

    auto fix = [&](uintptr_t v) { return v < (uintptr_t)info->dlpi_addr ? v + info->dlpi_addr : v; };
    const ElfW(Sym)* symtab = nullptr; const char* strtab = nullptr;
    const ElfW(Rela)* jmprel = nullptr; const ElfW(Rela)* rela = nullptr;
    size_t pltsz = 0, relasz = 0;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
            case DT_SYMTAB:   symtab = (const ElfW(Sym)*)fix(dyn->d_un.d_ptr); break;
            case DT_STRTAB:   strtab = (const char*)fix(dyn->d_un.d_ptr); break;
            case DT_JMPREL:   jmprel = (const ElfW(Rela)*)fix(dyn->d_un.d_ptr); break;
            case DT_PLTRELSZ: pltsz = dyn->d_un.d_val; break;
            case DT_RELA:     rela = (const ElfW(Rela)*)fix(dyn->d_un.d_ptr); break;
            case DT_RELASZ:   relasz = dyn->d_un.d_val; break;
        }
    }
    if (!symtab || !strtab) return 0;
    if (jmprel && pltsz) patch_relocs(info->dlpi_addr, jmprel, pltsz, symtab, strtab);
    if (rela && relasz)  patch_relocs(info->dlpi_addr, rela, relasz, symtab, strtab);
    return 0;
}

static void install_hook() {
    g_origSwap = (SwapFn)eglSwapBuffers;   // 真正的 libEGL 实现
    dl_iterate_phdr(phdr_cb, nullptr);
    if (g_patched > 0) LOGI("eglSwapBuffers hooked in %d slot(s)", g_patched);
    else               LOGE("hook failed: no eglSwapBuffers import found");
}

__attribute__((constructor)) static void on_load() { resolve_paths(); install_hook(); }

// 以本 .so 所在目录作为着色器目录
static void resolve_paths() {
    Dl_info info;
    if (dladdr((void*)&on_load, &info) && info.dli_fname) {
        std::string so = info.dli_fname;
        size_t slash = so.find_last_of('/');
        if (slash != std::string::npos) {
            std::string dir = so.substr(0, slash + 1);
            if (access((dir + "filter.frag").c_str(), R_OK) == 0 &&
                access((dir + "filter.vert").c_str(), R_OK) == 0) {
                g_vertPathS = dir + "filter.vert";
                g_fragPathS = dir + "filter.frag";
            }
        }
    }
    LOGI("shader dir: %s", g_fragPathS.c_str());
}
