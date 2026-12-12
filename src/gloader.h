#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Minimal OpenGL ES 3.2 / desktop GL 3.3 subset needed to (a) hand a
 * resolver to projectM and (b) blit projectM's FBO texture to the EGL
 * surface ourselves.
 *
 * We deliberately do not pull in GL headers: EGL only guarantees that
 * eglGetProcAddress returns addresses for extension entry points, so
 * every symbol we use is resolved by name at runtime. Declaring the
 * types here keeps the app free of any GL header/version coupling and
 * avoids the __eglMustCastToProperFunctionPointerType dance. */

typedef int32_t  GLsizei;
typedef uint32_t GLuint;
typedef uint8_t  GLboolean;
typedef char     GLchar;
typedef float    GLfloat;
typedef int32_t  GLint;
typedef uint32_t GLenum;
typedef unsigned char GLubyte;

/* Boolean/false. */
#define GL_FALSE 0
#define GL_TRUE  1

/* Error codes. */
#define GL_NO_ERROR              0
#define GL_INVALID_ENUM          0x0500
#define GL_INVALID_VALUE         0x0501
#define GL_INVALID_OPERATION     0x0502
#define GL_OUT_OF_MEMORY         0x0505

/* Strings. */
#define GL_VENDOR                0x1F00
#define GL_RENDERER              0x1F01
#define GL_VERSION               0x1F02
#define GL_EXTENSIONS            0x1F03

/* Capability / state. */
#define GL_DEPTH_BUFFER_BIT      0x00000100
#define GL_COLOR_BUFFER_BIT      0x00004000
#define GL_TEXTURE_2D            0x0DE1
#define GL_TRIANGLE_STRIP        0x0005
#define GL_BLEND                 0x0BE2
#define GL_CULL_FACE             0x0B44

/* Data types. */
#define GL_BYTE                  0x1400
#define GL_UNSIGNED_BYTE         0x1401
#define GL_SHORT                 0x1402
#define GL_UNSIGNED_SHORT        0x1403
#define GL_INT                   0x1404
#define GL_UNSIGNED_INT          0x1405
#define GL_FLOAT                 0x1406
#define GL_HALF_FLOAT            0x140B

/* Buffer targets. */
#define GL_ARRAY_BUFFER          0x8892
#define GL_ELEMENT_ARRAY_BUFFER  0x8893
#define GL_PIXEL_UNPACK_BUFFER   0x88EC

/* Texture internals / formats. */
#define GL_ALPHA                 0x1906
#define GL_RGB                   0x1907
#define GL_RGBA                  0x1908
#define GL_LUMINANCE             0x1909
#define GL_LUMINANCE_ALPHA       0x190A

/* Min/mag filter. */
#define GL_NEAREST               0x2600
#define GL_LINEAR                0x2601
#define GL_NEAREST_MIPMAP_NEAREST 0x2700

/* Wrap. */
#define GL_CLAMP_TO_EDGE         0x812F
#define GL_MIRRORED_REPEAT       0x8370

/* Framebuffer objects. */
#define GL_FRAMEBUFFER           0x8D40
#define GL_READ_FRAMEBUFFER      0x8CA8
#define GL_DRAW_FRAMEBUFFER      0x8CA9
#define GL_RENDERBUFFER          0x8D41
#define GL_COLOR_ATTACHMENT0     0x8CE0
#define GL_DEPTH_ATTACHMENT      0x8D00
#define GL_FRAMEBUFFER_COMPLETE  0x8CD5
#define GL_FRAMEBUFFER_BINDING   0x8CA6
#define GL_MAX_RENDERBUFFER_SIZE 0x84E8

/* Texture object. */
#define GL_TEXTURE0              0x84C0
#define GL_TEXTURE1              0x84C1
#define GL_TEXTURE_BINDING_2D    0x8759
#define GL_TEXTURE_MIN_FILTER    0x2801
#define GL_TEXTURE_MAG_FILTER    0x2800
#define GL_TEXTURE_WRAP_S        0x2802
#define GL_TEXTURE_WRAP_T        0x2803
#define GL_UNPACK_ALIGNMENT      0x0CF5
#define GL_UNPACK_ROW_LENGTH     0x0CF2

/* Vertex attrib. */
#define GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING 0x889F

/* Hints. */
#define GL_VENDOR_IBM_rasterpos_clip 0x9288

/* Buffer usage. */
#define GL_STREAM_DRAW            0x88E0
#define GL_STATIC_DRAW            0x88E4
#define GL_DYNAMIC_DRAW           0x88E8

/* Shader object. */
#define GL_VERTEX_SHADER          0x8B31
#define GL_FRAGMENT_SHADER        0x8B30
#define GL_COMPILE_STATUS         0x8B81
#define GL_LINK_STATUS            0x8B82
#define GL_INFO_LOG_LENGTH        0x8B84

/* The resolver signature projectM expects. Declared locally so this file
 * stays independent of the projectM headers. */
typedef void *(*gl_load_proc_fn)(const char *name, void *user_data);

/* Resolve one entry point by name. Returns NULL when unavailable.
 * Only called before projectM is created, so no locking is needed. */
void *gl_get_proc_address(const char *name);

/* Resolver callback for projectm_create_with_opengl_load_proc(). */
void *gl_resolver_load_proc(const char *name, void *user_data);

/* Load the subset the app itself needs. Returns false on hard failure
 * (a symbol the blit path cannot do without is missing). */
bool gl_load_app_functions(void);

/* Convenience accessors for the app's own blit path. */
typedef void (*PFN_glGenFramebuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindFramebuffer)(GLenum, GLuint);
typedef void (*PFN_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFN_glCheckFramebufferStatus)(GLenum);
typedef void (*PFN_glGenTextures)(GLsizei, GLuint *);
typedef void (*PFN_glBindTexture)(GLenum, GLuint);
typedef void (*PFN_glTexImage2D)(GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void *);
typedef void (*PFN_glReadPixels)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*PFN_glTexParameteri)(GLenum, GLenum, GLint);
typedef void (*PFN_glViewport)(GLint, GLint, GLsizei, GLsizei);
typedef void (*PFN_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
typedef void (*PFN_glClear)(GLuint mask);
typedef void (*PFN_glEnable)(GLenum);
typedef void (*PFN_glDisable)(GLenum);
typedef void (*PFN_glDrawArrays)(GLenum, GLint, GLsizei);
typedef void (*PFN_glGenBuffers)(GLsizei, GLuint *);
typedef void (*PFN_glBindBuffer)(GLenum, GLuint);
typedef void (*PFN_glBufferData)(GLenum, size_t, const void *, GLenum);
typedef void (*PFN_glEnableVertexAttribArray)(GLuint);
typedef void (*PFN_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (*PFN_glDeleteFramebuffers)(GLsizei, const GLuint *);
typedef void (*PFN_glDeleteTextures)(GLsizei, const GLuint *);
typedef void (*PFN_glDeleteBuffers)(GLsizei, const GLuint *);
typedef const GLubyte *(*PFN_glGetString)(GLenum);
typedef GLenum (*PFN_glGetError)(void);
typedef const char *(*PFN_glGetStringi)(GLenum, GLuint);
typedef void (*PFN_glGetIntegerv)(GLenum, GLint *);
typedef void (*PFN_glFinish)(void);

typedef void (*PFN_glGenVertexArrays)(GLsizei, GLuint *);
typedef void (*PFN_glBindVertexArray)(GLuint);
typedef void (*PFN_glDeleteVertexArrays)(GLsizei, const GLuint *);
typedef GLuint (*PFN_glCreateShader)(GLenum);
typedef void (*PFN_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
typedef void (*PFN_glCompileShader)(GLuint);
typedef void (*PFN_glGetShaderiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_glDeleteShader)(GLuint);
typedef GLuint (*PFN_glCreateProgram)(void);
typedef void (*PFN_glAttachShader)(GLuint, GLuint);
typedef void (*PFN_glBindAttribLocation)(GLuint, GLuint, const GLchar *);
typedef void (*PFN_glLinkProgram)(GLuint);
typedef void (*PFN_glGetProgramiv)(GLuint, GLenum, GLint *);
typedef void (*PFN_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
typedef void (*PFN_glUseProgram)(GLuint);
typedef void (*PFN_glDeleteProgram)(GLuint);
typedef GLint (*PFN_glGetUniformLocation)(GLuint, const GLchar *);
typedef void (*PFN_glUniform1i)(GLint, GLint);
typedef void (*PFN_glUniform1f)(GLint, GLfloat);
typedef void (*PFN_glActiveTexture)(GLenum);

/* Populated by gl_load_app_functions(). */
extern PFN_glGenFramebuffers p_glGenFramebuffers;
extern PFN_glBindFramebuffer p_glBindFramebuffer;
extern PFN_glFramebufferTexture2D p_glFramebufferTexture2D;
extern PFN_glCheckFramebufferStatus p_glCheckFramebufferStatus;
extern PFN_glGenTextures p_glGenTextures;
extern PFN_glBindTexture p_glBindTexture;
extern PFN_glTexImage2D p_glTexImage2D;
extern PFN_glReadPixels p_glReadPixels;
extern PFN_glTexParameteri p_glTexParameteri;
extern PFN_glViewport p_glViewport;
extern PFN_glClearColor p_glClearColor;
extern PFN_glClear p_glClear;
extern PFN_glEnable p_glEnable;
extern PFN_glDisable p_glDisable;
extern PFN_glDrawArrays p_glDrawArrays;
extern PFN_glGenBuffers p_glGenBuffers;
extern PFN_glBindBuffer p_glBindBuffer;
extern PFN_glBufferData p_glBufferData;
extern PFN_glEnableVertexAttribArray p_glEnableVertexAttribArray;
extern PFN_glVertexAttribPointer p_glVertexAttribPointer;
extern PFN_glDeleteFramebuffers p_glDeleteFramebuffers;
extern PFN_glDeleteTextures p_glDeleteTextures;
extern PFN_glDeleteBuffers p_glDeleteBuffers;
extern PFN_glGetString p_glGetString;
extern PFN_glGetError p_glGetError;
extern PFN_glGetStringi p_glGetStringi;
extern PFN_glGetIntegerv p_glGetIntegerv;
extern PFN_glFinish p_glFinish;
extern PFN_glGenVertexArrays p_glGenVertexArrays;
extern PFN_glBindVertexArray p_glBindVertexArray;
extern PFN_glDeleteVertexArrays p_glDeleteVertexArrays;
extern PFN_glCreateShader p_glCreateShader;
extern PFN_glShaderSource p_glShaderSource;
extern PFN_glCompileShader p_glCompileShader;
extern PFN_glGetShaderiv p_glGetShaderiv;
extern PFN_glGetShaderInfoLog p_glGetShaderInfoLog;
extern PFN_glDeleteShader p_glDeleteShader;
extern PFN_glCreateProgram p_glCreateProgram;
extern PFN_glAttachShader p_glAttachShader;
extern PFN_glBindAttribLocation p_glBindAttribLocation;
extern PFN_glLinkProgram p_glLinkProgram;
extern PFN_glGetProgramiv p_glGetProgramiv;
extern PFN_glGetProgramInfoLog p_glGetProgramInfoLog;
extern PFN_glUseProgram p_glUseProgram;
extern PFN_glDeleteProgram p_glDeleteProgram;
extern PFN_glGetUniformLocation p_glGetUniformLocation;
extern PFN_glUniform1i p_glUniform1i;
extern PFN_glUniform1f p_glUniform1f;
extern PFN_glActiveTexture p_glActiveTexture;

/* True when the loaded context advertises the given extension. */
bool gl_has_extension(const char *name);

/* Human readable "GL <version> (<renderer>)", for logging. */
char *gl_describe_context(void);

/* Drain and report any pending GL error. Returns the first error code
 * seen, or GL_NO_ERROR. */
GLenum gl_drain_errors(void);