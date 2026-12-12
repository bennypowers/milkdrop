#define _GNU_SOURCE
#include "gloader.h"
#include "util.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EGL only guarantees eglGetProcAddress for extension entry points unless
 * EGL_KHR_get_all_proc_addresses / EGL_KHR_client_get_all_proc_addresses is
 * advertised. Some drivers still expose core names, others do not, so we
 * fall back to dlsym on the already-loaded GL library. libGL and libEGL
 * are both linked into the process by the time we get here. */

static void *resolve_one(const char *name)
{
    void *proc = eglGetProcAddress(name);

    /* Some stacks return sentinel values for unsupported symbols. Treat
     * small integers as failure rather than a callable address. */
    if (proc) {
        uintptr_t raw = (uintptr_t)proc;
        if (raw <= 1u || raw == (uintptr_t)-1)
            proc = NULL;
    }

    if (!proc)
        proc = dlsym(RTLD_DEFAULT, name);

    if (!proc)
        proc = dlsym(RTLD_NEXT, name);

    return proc;
}

void *gl_get_proc_address(const char *name)
{
    if (!name)
        return NULL;
    return resolve_one(name);
}

/* Resolver handed to projectM. projectM resolves through this on its very
 * first call into the library, so it must not depend on app state. */
void *gl_resolver_load_proc(const char *name, void *user_data)
{
    (void)user_data;
    return resolve_one(name);
}
/* Each resolved pointer gets its own PFN_ typedef; passing the type name
 * explicitly avoids trying to strip the p_ variable prefix with ##. */
#define LOAD(var, type, symbol)                                                \
    do {                                                                       \
        var = (type)resolve_one(symbol);                                       \
        if (!var) {                                                            \
            log_error("missing GL entry point: %s", symbol);                   \
            return false;                                                      \
        }                                                                      \
    } while (0)

#define LOAD_OPTIONAL(var, type, symbol)                                       \
    do {                                                                       \
        var = (type)resolve_one(symbol);                                       \
        if (!var)                                                              \
            log_debug("optional GL entry point unavailable: %s", symbol);      \
    } while (0)

PFN_glGenFramebuffers p_glGenFramebuffers;
PFN_glBindFramebuffer p_glBindFramebuffer;
PFN_glFramebufferTexture2D p_glFramebufferTexture2D;
PFN_glCheckFramebufferStatus p_glCheckFramebufferStatus;
PFN_glGenTextures p_glGenTextures;
PFN_glBindTexture p_glBindTexture;
PFN_glTexImage2D p_glTexImage2D;
PFN_glReadPixels p_glReadPixels;
PFN_glTexParameteri p_glTexParameteri;
PFN_glViewport p_glViewport;
PFN_glClearColor p_glClearColor;
PFN_glClear p_glClear;
PFN_glEnable p_glEnable;
PFN_glDisable p_glDisable;
PFN_glDrawArrays p_glDrawArrays;
PFN_glGenBuffers p_glGenBuffers;
PFN_glBindBuffer p_glBindBuffer;
PFN_glBufferData p_glBufferData;
PFN_glEnableVertexAttribArray p_glEnableVertexAttribArray;
PFN_glVertexAttribPointer p_glVertexAttribPointer;
PFN_glDeleteFramebuffers p_glDeleteFramebuffers;
PFN_glDeleteTextures p_glDeleteTextures;
PFN_glDeleteBuffers p_glDeleteBuffers;
PFN_glGetString p_glGetString;
PFN_glGetError p_glGetError;
PFN_glGetStringi p_glGetStringi;
PFN_glGetIntegerv p_glGetIntegerv;
PFN_glFinish p_glFinish;
PFN_glGenVertexArrays p_glGenVertexArrays;
PFN_glBindVertexArray p_glBindVertexArray;
PFN_glDeleteVertexArrays p_glDeleteVertexArrays;
PFN_glCreateShader p_glCreateShader;
PFN_glShaderSource p_glShaderSource;
PFN_glCompileShader p_glCompileShader;
PFN_glGetShaderiv p_glGetShaderiv;
PFN_glGetShaderInfoLog p_glGetShaderInfoLog;
PFN_glDeleteShader p_glDeleteShader;
PFN_glCreateProgram p_glCreateProgram;
PFN_glAttachShader p_glAttachShader;
PFN_glBindAttribLocation p_glBindAttribLocation;
PFN_glLinkProgram p_glLinkProgram;
PFN_glGetProgramiv p_glGetProgramiv;
PFN_glGetProgramInfoLog p_glGetProgramInfoLog;
PFN_glUseProgram p_glUseProgram;
PFN_glDeleteProgram p_glDeleteProgram;
PFN_glGetUniformLocation p_glGetUniformLocation;
PFN_glUniform1i p_glUniform1i;
PFN_glUniform1f p_glUniform1f;
PFN_glActiveTexture p_glActiveTexture;

bool gl_load_app_functions(void)
{
    LOAD(p_glGetString, PFN_glGetString, "glGetString");
    LOAD(p_glGetError, PFN_glGetError, "glGetError");

    /* Blit path. */
    LOAD(p_glViewport, PFN_glViewport, "glViewport");
    LOAD(p_glClearColor, PFN_glClearColor, "glClearColor");
    LOAD(p_glClear, PFN_glClear, "glClear");
    LOAD(p_glDrawArrays, PFN_glDrawArrays, "glDrawArrays");
    LOAD(p_glGenFramebuffers, PFN_glGenFramebuffers, "glGenFramebuffers");
    LOAD(p_glBindFramebuffer, PFN_glBindFramebuffer, "glBindFramebuffer");
    LOAD(p_glFramebufferTexture2D, PFN_glFramebufferTexture2D, "glFramebufferTexture2D");
    LOAD(p_glCheckFramebufferStatus, PFN_glCheckFramebufferStatus, "glCheckFramebufferStatus");
    LOAD(p_glGenTextures, PFN_glGenTextures, "glGenTextures");
    LOAD(p_glBindTexture, PFN_glBindTexture, "glBindTexture");
    LOAD(p_glTexImage2D, PFN_glTexImage2D, "glTexImage2D");
    LOAD(p_glReadPixels, PFN_glReadPixels, "glReadPixels");
    LOAD(p_glTexParameteri, PFN_glTexParameteri, "glTexParameteri");

    /* Optional: needed only for the VBO-based fullscreen triangle. Without
     * them setup_blit leaves has_vbo false and the blit draws nothing (black
     * frame) rather than crashing; every GLES 3 stack provides them. */
    LOAD_OPTIONAL(p_glGenBuffers, PFN_glGenBuffers, "glGenBuffers");
    LOAD_OPTIONAL(p_glBindBuffer, PFN_glBindBuffer, "glBindBuffer");
    LOAD_OPTIONAL(p_glBufferData, PFN_glBufferData, "glBufferData");
    LOAD_OPTIONAL(p_glEnableVertexAttribArray, PFN_glEnableVertexAttribArray, "glEnableVertexAttribArray");
    LOAD_OPTIONAL(p_glVertexAttribPointer, PFN_glVertexAttribPointer, "glVertexAttribPointer");

    LOAD_OPTIONAL(p_glDeleteFramebuffers, PFN_glDeleteFramebuffers, "glDeleteFramebuffers");
    LOAD_OPTIONAL(p_glDeleteTextures, PFN_glDeleteTextures, "glDeleteTextures");
    LOAD_OPTIONAL(p_glDeleteBuffers, PFN_glDeleteBuffers, "glDeleteBuffers");
    LOAD_OPTIONAL(p_glEnable, PFN_glEnable, "glEnable");
    LOAD_OPTIONAL(p_glDisable, PFN_glDisable, "glDisable");
    LOAD_OPTIONAL(p_glGetStringi, PFN_glGetStringi, "glGetStringi");
    LOAD_OPTIONAL(p_glGetIntegerv, PFN_glGetIntegerv, "glGetIntegerv");
    LOAD_OPTIONAL(p_glFinish, PFN_glFinish, "glFinish");

    /* Shader path for the blit. GLES core profiles refuse to draw without a
     * program bound, so these are required, not optional. */
    LOAD(p_glCreateShader, PFN_glCreateShader, "glCreateShader");
    LOAD(p_glShaderSource, PFN_glShaderSource, "glShaderSource");
    LOAD(p_glCompileShader, PFN_glCompileShader, "glCompileShader");
    LOAD(p_glGetShaderiv, PFN_glGetShaderiv, "glGetShaderiv");
    LOAD(p_glCreateProgram, PFN_glCreateProgram, "glCreateProgram");
    LOAD(p_glAttachShader, PFN_glAttachShader, "glAttachShader");
    LOAD(p_glLinkProgram, PFN_glLinkProgram, "glLinkProgram");
    LOAD(p_glGetProgramiv, PFN_glGetProgramiv, "glGetProgramiv");
    LOAD(p_glUseProgram, PFN_glUseProgram, "glUseProgram");
    LOAD(p_glGetUniformLocation, PFN_glGetUniformLocation, "glGetUniformLocation");
    LOAD(p_glUniform1i, PFN_glUniform1i, "glUniform1i");
    LOAD(p_glUniform1f, PFN_glUniform1f, "glUniform1f");
    LOAD(p_glActiveTexture, PFN_glActiveTexture, "glActiveTexture");

    LOAD_OPTIONAL(p_glGetShaderInfoLog, PFN_glGetShaderInfoLog, "glGetShaderInfoLog");
    LOAD_OPTIONAL(p_glGetProgramInfoLog, PFN_glGetProgramInfoLog, "glGetProgramInfoLog");
    LOAD_OPTIONAL(p_glDeleteShader, PFN_glDeleteShader, "glDeleteShader");
    LOAD_OPTIONAL(p_glDeleteProgram, PFN_glDeleteProgram, "glDeleteProgram");
    LOAD_OPTIONAL(p_glBindAttribLocation, PFN_glBindAttribLocation, "glBindAttribLocation");
    LOAD_OPTIONAL(p_glGenVertexArrays, PFN_glGenVertexArrays, "glGenVertexArrays");
    LOAD_OPTIONAL(p_glBindVertexArray, PFN_glBindVertexArray, "glBindVertexArray");
    LOAD_OPTIONAL(p_glDeleteVertexArrays, PFN_glDeleteVertexArrays, "glDeleteVertexArrays");

    return true;
}

/* Cached extension list, built once from the current context. */
static char **extensions = NULL;
static size_t extension_count = 0;

static void build_extension_list(void)
{
    if (extensions)
        return;

    const char *all = (const char *)p_glGetString(GL_EXTENSIONS);

    if (p_glGetStringi && p_glGetIntegerv) {
        GLint n = 0;
        p_glGetIntegerv(0x821D /* GL_NUM_EXTENSIONS */, &n);
        if (n > 0) {
            extensions = calloc((size_t)n, sizeof(*extensions));
            if (extensions) {
                for (GLint i = 0; i < n; i++) {
                    const char *ext = (const char *)p_glGetStringi(GL_EXTENSIONS, (GLuint)i);
                    if (ext)
                        extensions[extension_count++] = strdup(ext);
                }
                if (extension_count > 0)
                    return;
            }
            extension_count = 0;
            free(extensions);
            extensions = NULL;
        }
    }

    if (!all)
        return;

    /* Monolithic fallback: one entry per whitespace-separated token. */
    size_t cap = 64;
    extensions = calloc(cap, sizeof(*extensions));
    if (!extensions)
        return;

    const char *p = all;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (!*p)
            break;

        const char *start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r')
            p++;

        size_t len = (size_t)(p - start);
        if (extension_count == cap) {
            cap *= 2;
            char **bigger = realloc(extensions, cap * sizeof(*extensions));
            if (!bigger)
                break;
            extensions = bigger;
        }
        char *copy = malloc(len + 1);
        if (!copy)
            break;
        memcpy(copy, start, len);
        copy[len] = '\0';
        extensions[extension_count++] = copy;
    }
}

bool gl_has_extension(const char *name)
{
    if (!name || !p_glGetString)
        return false;

    build_extension_list();

    for (size_t i = 0; i < extension_count; i++) {
        if (strcmp(extensions[i], name) == 0)
            return true;
    }
    return false;
}

char *gl_describe_context(void)
{
    const char *version = (const char *)p_glGetString(GL_VERSION);
    const char *renderer = (const char *)p_glGetString(GL_RENDERER);
    const char *vendor = (const char *)p_glGetString(GL_VENDOR);

    char *out = malloc(512);
    if (!out)
        return NULL;

    snprintf(out, 512, "%s (%s / %s)",
             version ? version : "?",
             vendor ? vendor : "?",
             renderer ? renderer : "?");
    return out;
}

GLenum gl_drain_errors(void)
{
    if (!p_glGetError)
        return GL_NO_ERROR;

    GLenum first = GL_NO_ERROR;
    for (int i = 0; i < 32; i++) {
        GLenum err = p_glGetError();
        if (err == GL_NO_ERROR)
            break;
        if (first == GL_NO_ERROR)
            first = err;
    }
    return first;
}