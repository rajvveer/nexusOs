/* NexusOS games round: WGL / OpenGL test program (see wgcommon.h for the scene, the command line and the output).
 *
 *   wggl.exe [--hold S --quit-file P] [--size WxH] [--bench tri|fill --mode legacy|core --seconds N --vsync 0|1]
 *
 * Stages (each renders the scene, reads the back buffer with glReadPixels, checks it and swaps):
 *   legacy   OpenGL 1.1 fixed function: immediate mode, a display list, vertex arrays, lighting, texturing, depth, blending
 *   gl21     the same context: GLSL 1.20 program + vertex buffer objects
 *   front    drawn to GL_FRONT in two steps with glFlush / glFinish and no SwapBuffers (what wined3d does for every
 *            DirectDraw primary-surface update, and old OpenGL programs do); read back from GL_FRONT
 *   thread   the legacy scene drawn by a second thread (the context made current there)
 *   core33   a 3.3 core profile context (wglCreateContextAttribsARB): VAO, VBO, GLSL 3.30, rendering into a framebuffer
 *            object and glBlitFramebuffer to the window
 *   resized  the window grown to 800x600: the drawable follows
 * and: pixel formats, the versions the driver offers (highest core / compatibility context), WGL extensions, shared
 * contexts (wglShareLists), swap interval 1 and 0 (measured swap rates). */
#include "wgcommon.h"
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>

static HWND window; static HDC dc; static HGLRC legacy_context, core_context;
static int client_w, client_h;

#define GL_FUNCTIONS(X) \
    X(PFNGLGENBUFFERSPROC, glGenBuffers) X(PFNGLBINDBUFFERPROC, glBindBuffer) X(PFNGLBUFFERDATAPROC, glBufferData) X(PFNGLDELETEBUFFERSPROC, glDeleteBuffers) \
    X(PFNGLCREATESHADERPROC, glCreateShader) X(PFNGLSHADERSOURCEPROC, glShaderSource) X(PFNGLCOMPILESHADERPROC, glCompileShader) \
    X(PFNGLGETSHADERIVPROC, glGetShaderiv) X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog) X(PFNGLCREATEPROGRAMPROC, glCreateProgram) \
    X(PFNGLATTACHSHADERPROC, glAttachShader) X(PFNGLBINDATTRIBLOCATIONPROC, glBindAttribLocation) X(PFNGLLINKPROGRAMPROC, glLinkProgram) \
    X(PFNGLGETPROGRAMIVPROC, glGetProgramiv) X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog) X(PFNGLUSEPROGRAMPROC, glUseProgram) \
    X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation) X(PFNGLUNIFORM1IPROC, glUniform1i) X(PFNGLUNIFORM3FPROC, glUniform3f) X(PFNGLUNIFORM4FPROC, glUniform4f) \
    X(PFNGLUNIFORMMATRIX4FVPROC, glUniformMatrix4fv) X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer) \
    X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray) X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, glDisableVertexAttribArray) \
    X(PFNGLACTIVETEXTUREPROC, glActiveTexture) X(PFNGLDELETEPROGRAMPROC, glDeleteProgram) X(PFNGLDELETESHADERPROC, glDeleteShader)
#define GL_CORE_FUNCTIONS(X) \
    X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays) X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray) X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers) \
    X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer) X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D) \
    X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus) X(PFNGLBLITFRAMEBUFFERPROC, glBlitFramebuffer) \
    X(PFNGLGENRENDERBUFFERSPROC, glGenRenderbuffers) X(PFNGLBINDRENDERBUFFERPROC, glBindRenderbuffer) X(PFNGLRENDERBUFFERSTORAGEPROC, glRenderbufferStorage) \
    X(PFNGLFRAMEBUFFERRENDERBUFFERPROC, glFramebufferRenderbuffer) X(PFNGLGETSTRINGIPROC, glGetStringi) X(PFNGLGENERATEMIPMAPPROC, glGenerateMipmap)
#define DECLARE(type, name) static type p_##name;
GL_FUNCTIONS(DECLARE) GL_CORE_FUNCTIONS(DECLARE)
static PFNWGLCREATECONTEXTATTRIBSARBPROC p_wglCreateContextAttribsARB;
static PFNWGLSWAPINTERVALEXTPROC p_wglSwapIntervalEXT;
static PFNWGLGETSWAPINTERVALEXTPROC p_wglGetSwapIntervalEXT;
static PFNWGLGETEXTENSIONSSTRINGARBPROC p_wglGetExtensionsStringARB;

static const char* load_missing;
static void* load(const char* name) { void* p = (void*)wglGetProcAddress(name); if (!p && !load_missing) load_missing = name; return p; }
static int load_functions(int core) {
    load_missing = NULL;
#define LOAD(type, name) p_##name = (type)load(#name);
    GL_FUNCTIONS(LOAD)
    if (core) { GL_CORE_FUNCTIONS(LOAD) }
    return !load_missing;
}
static const char* gl_text(GLenum name) { const char* s = (const char*)glGetString(name); return s ? s : "(null)"; }
static int has_word(const char* list, const char* word) {
    size_t n = strlen(word); const char* p = list;
    while (p && (p = strstr(p, word))) { if ((p == list || p[-1] == ' ') && (p[n] == ' ' || !p[n])) return 1; p += n; }
    return 0;
}
static GLenum drain_errors(void) { GLenum first = GL_NO_ERROR, e; int guard = 0; while ((e = glGetError()) != GL_NO_ERROR && guard++ < 32) if (!first) first = e; return first; }

/* ---- read back + verdict ---- */
static int read_and_verify_buffer(const char* stage, GLenum buffer) {
    unsigned char* pixels = malloc((size_t)client_w * client_h * 4); if (!pixels) return wg_check(0, stage, "out of memory");
    memset(pixels, 0x55, (size_t)client_w * client_h * 4);
    glPixelStorei(GL_PACK_ALIGNMENT, 1); glReadBuffer(buffer); glFinish();
    glReadPixels(0, 0, client_w, client_h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    GLenum error = drain_errors(); char what[96]; snprintf(what, sizeof(what), "%s: no OpenGL error", stage);
    wg_check(error == GL_NO_ERROR, what, error ? "glGetError=0x%04x" : NULL, error);
    int ok = wg_verify(stage, pixels, client_w, client_h, client_w * 4, 1, 0); free(pixels); return ok;
}
static int read_and_verify(const char* stage) { return read_and_verify_buffer(stage, GL_BACK); }
static int swap(const char* stage) {
    BOOL ok = SwapBuffers(dc); char what[96]; snprintf(what, sizeof(what), "%s: SwapBuffers", stage);
    return wg_check(ok, what, ok ? NULL : "error=%lu", GetLastError());
}

/* ---- stage legacy: OpenGL 1.1 ---- */
static GLuint legacy_texture, legacy_list;
static void legacy_quad(const struct wg_quad* q) {
    glBegin(GL_QUADS);
    glTexCoord2f(0, 0); glVertex3f(q->x0, q->y0, -q->z); glTexCoord2f(1, 0); glVertex3f(q->x1, q->y0, -q->z);
    glTexCoord2f(1, 1); glVertex3f(q->x1, q->y1, -q->z); glTexCoord2f(0, 1); glVertex3f(q->x0, q->y1, -q->z);
    glEnd();
}
static void legacy_setup(void) {
    glGenTextures(1, &legacy_texture); glBindTexture(GL_TEXTURE_2D, legacy_texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, wg_texture_rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP);
    legacy_list = glGenLists(1); glNewList(legacy_list, GL_COMPILE); glColor4f(1, 0, 0, 1); legacy_quad(&wg_quads[0]); glEndList();   /* red: a display list */
}
/* quads first..last-1 of the scene; clear: the background first */
static void legacy_draw_part(int first, int last, int clear) {
    glViewport(0, 0, client_w, client_h);
    glDisable(GL_SCISSOR_TEST); glDepthMask(GL_TRUE);
    glClearColor(WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1); glClearDepth(1.0);
    if (clear) glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION); glLoadIdentity(); glOrtho(0, 1, 1, 0, 0, 1);   /* window fractions, y down; depth = z */
    glMatrixMode(GL_MODELVIEW); glLoadIdentity();
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDisable(GL_CULL_FACE); glShadeModel(GL_SMOOTH);
    for (int i = first; i < last; i++) {
        const struct wg_quad* q = &wg_quads[i];
        if (i == 0) { glCallList(legacy_list); continue; }
        if (i == 1) {   /* green: vertex arrays */
            GLfloat v[12] = {q->x0, q->y0, -q->z, q->x1, q->y0, -q->z, q->x1, q->y1, -q->z, q->x0, q->y1, -q->z};
            glColor4f(q->r, q->g, q->b, q->a); glEnableClientState(GL_VERTEX_ARRAY); glVertexPointer(3, GL_FLOAT, 0, v);
            glDrawArrays(GL_QUADS, 0, 4); glDisableClientState(GL_VERTEX_ARRAY); continue;
        }
        if (q->kind == WG_LIT) {
            GLfloat zero[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1}, material[4] = {q->r, q->g, q->b, 1}, towards[4] = {0, WG_LIGHT_SIN, WG_LIGHT_COS, 0};
            glEnable(GL_LIGHTING); glEnable(GL_LIGHT0); glLightModelfv(GL_LIGHT_MODEL_AMBIENT, zero);
            glLightfv(GL_LIGHT0, GL_AMBIENT, zero); glLightfv(GL_LIGHT0, GL_DIFFUSE, white); glLightfv(GL_LIGHT0, GL_SPECULAR, zero); glLightfv(GL_LIGHT0, GL_POSITION, towards);
            glMaterialfv(GL_FRONT_AND_BACK, GL_AMBIENT, zero); glMaterialfv(GL_FRONT_AND_BACK, GL_DIFFUSE, material); glMaterialfv(GL_FRONT_AND_BACK, GL_SPECULAR, zero);
            glMaterialfv(GL_FRONT_AND_BACK, GL_EMISSION, zero);
            glNormal3f(0, 0, 1); legacy_quad(q); glDisable(GL_LIGHTING); continue;
        }
        if (q->kind == WG_TEXTURED) { glEnable(GL_TEXTURE_2D); glBindTexture(GL_TEXTURE_2D, legacy_texture); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE); }
        if (q->kind == WG_BLEND) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
        glColor4f(q->r, q->g, q->b, q->a); legacy_quad(q);
        glDisable(GL_TEXTURE_2D); glDisable(GL_BLEND);
    }
}
static void legacy_draw(void) { legacy_draw_part(0, WG_QUADS, 1); }
static int legacy_frame(void* unused) { (void)unused; legacy_draw(); return SwapBuffers(dc); }

/* ---- shader scene (gl21: GLSL 1.20 on the compatibility context; core33: GLSL 3.30) ---- */
struct scene_vertex { float x, y, z, r, g, b, a, u, v, kind; };
static struct scene_vertex scene_vertices[WG_QUADS * 6];
static void scene_build(void) {
    for (int i = 0; i < WG_QUADS; i++) {
        const struct wg_quad* q = &wg_quads[i]; static const int corner[6] = {0, 1, 2, 0, 2, 3};
        for (int k = 0; k < 6; k++) {
            int c = corner[k]; float u = (c == 1 || c == 2) ? 1.0f : 0.0f, v = c >= 2 ? 1.0f : 0.0f;
            struct scene_vertex* o = &scene_vertices[i * 6 + k];
            o->x = (u ? q->x1 : q->x0) * 2 - 1; o->y = 1 - (v ? q->y1 : q->y0) * 2; o->z = q->z;
            o->r = q->r; o->g = q->g; o->b = q->b; o->a = q->a; o->u = u; o->v = v; o->kind = (float)q->kind;
        }
    }
}
static const char* vertex_120 =
    "#version 120\n"
    "attribute vec3 a_position; attribute vec4 a_color; attribute vec3 a_uvk;\n"
    "uniform vec3 u_light; varying vec4 v_color; varying vec3 v_uvk;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_position.xy, a_position.z * 2.0 - 1.0, 1.0);\n"
    "  float diffuse = max(dot(vec3(0.0, 0.0, 1.0), u_light), 0.0);\n"
    "  v_color = (a_uvk.z > 1.5 && a_uvk.z < 2.5) ? vec4(a_color.rgb * diffuse, a_color.a) : a_color;\n"
    "  v_uvk = a_uvk;\n"
    "}\n";
static const char* fragment_120 =
    "#version 120\n"
    "uniform sampler2D u_texture; varying vec4 v_color; varying vec3 v_uvk;\n"
    "void main() { gl_FragColor = (v_uvk.z > 0.5 && v_uvk.z < 1.5) ? texture2D(u_texture, v_uvk.xy) : v_color; }\n";
static const char* vertex_330 =
    "#version 330 core\n"
    "layout(location = 0) in vec3 a_position; layout(location = 1) in vec4 a_color; layout(location = 2) in vec3 a_uvk;\n"
    "uniform vec3 u_light; out vec4 v_color; out vec3 v_uvk;\n"
    "void main() {\n"
    "  gl_Position = vec4(a_position.xy, a_position.z * 2.0 - 1.0, 1.0);\n"
    "  float diffuse = max(dot(vec3(0.0, 0.0, 1.0), u_light), 0.0);\n"
    "  v_color = (a_uvk.z > 1.5 && a_uvk.z < 2.5) ? vec4(a_color.rgb * diffuse, a_color.a) : a_color;\n"
    "  v_uvk = a_uvk;\n"
    "}\n";
static const char* fragment_330 =
    "#version 330 core\n"
    "uniform sampler2D u_texture; in vec4 v_color; in vec3 v_uvk; out vec4 o_color;\n"
    "void main() { o_color = (v_uvk.z > 0.5 && v_uvk.z < 1.5) ? texture(u_texture, v_uvk.xy) : v_color; }\n";
static GLuint compile(const char* stage, GLenum type, const char* source) {
    GLuint shader = p_glCreateShader(type); GLint ok = 0; char log[512] = "";
    p_glShaderSource(shader, 1, &source, NULL); p_glCompileShader(shader); p_glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) p_glGetShaderInfoLog(shader, sizeof(log) - 1, NULL, log);
    char what[96]; snprintf(what, sizeof(what), "%s: %s shader compiles", stage, type == GL_VERTEX_SHADER ? "vertex" : "fragment");
    wg_check(ok, what, ok ? NULL : "%s", log); return shader;
}
static GLuint build_program(const char* stage, const char* vs, const char* fs, const char* names[3]) {
    GLuint v = compile(stage, GL_VERTEX_SHADER, vs), f = compile(stage, GL_FRAGMENT_SHADER, fs), program = p_glCreateProgram(); GLint ok = 0; char log[512] = "";
    p_glAttachShader(program, v); p_glAttachShader(program, f);
    for (GLuint i = 0; i < 3; i++) p_glBindAttribLocation(program, i, names[i]);
    p_glLinkProgram(program); p_glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) p_glGetProgramInfoLog(program, sizeof(log) - 1, NULL, log);
    char what[96]; snprintf(what, sizeof(what), "%s: program links", stage); wg_check(ok, what, ok ? NULL : "%s", log);
    p_glDeleteShader(v); p_glDeleteShader(f); return program;
}
struct shader_scene { GLuint program, buffer, texture, vao; };
static void shader_setup(struct shader_scene* s, const char* stage, int core) {
    static const char* names[3] = {"a_position", "a_color", "a_uvk"};
    scene_build();
    s->program = build_program(stage, core ? vertex_330 : vertex_120, core ? fragment_330 : fragment_120, names);
    if (core) { p_glGenVertexArrays(1, &s->vao); p_glBindVertexArray(s->vao); }
    p_glGenBuffers(1, &s->buffer); p_glBindBuffer(GL_ARRAY_BUFFER, s->buffer);
    p_glBufferData(GL_ARRAY_BUFFER, sizeof(scene_vertices), scene_vertices, GL_STATIC_DRAW);
    glGenTextures(1, &s->texture); glBindTexture(GL_TEXTURE_2D, s->texture); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, wg_texture_rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
static void shader_draw(const struct shader_scene* s, int width, int height) {
    glViewport(0, 0, width, height); glDisable(GL_SCISSOR_TEST); glDepthMask(GL_TRUE);
    glClearColor(WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1); glClearDepth(1.0); glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST); glDepthFunc(GL_LESS); glDisable(GL_CULL_FACE);
    p_glUseProgram(s->program);
    p_glUniform3f(p_glGetUniformLocation(s->program, "u_light"), 0, WG_LIGHT_SIN, WG_LIGHT_COS); p_glUniform1i(p_glGetUniformLocation(s->program, "u_texture"), 0);
    p_glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, s->texture);
    if (s->vao) p_glBindVertexArray(s->vao);
    p_glBindBuffer(GL_ARRAY_BUFFER, s->buffer);
    GLsizei stride = sizeof(struct scene_vertex);
    p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void*)0); p_glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, (void*)(3 * sizeof(float)));
    p_glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, (void*)(7 * sizeof(float)));
    for (GLuint i = 0; i < 3; i++) p_glEnableVertexAttribArray(i);
    for (int i = 0; i < WG_QUADS; i++) {
        if (wg_quads[i].kind == WG_BLEND) { glEnable(GL_BLEND); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); }
        glDrawArrays(GL_TRIANGLES, i * 6, 6); glDisable(GL_BLEND);
    }
    for (GLuint i = 0; i < 3; i++) p_glDisableVertexAttribArray(i);
    p_glBindBuffer(GL_ARRAY_BUFFER, 0); p_glUseProgram(0);   /* the legacy stages use client-side arrays again */
}
static struct shader_scene gl21_scene, core_scene;
static int gl21_frame(void* unused) { (void)unused; shader_draw(&gl21_scene, client_w, client_h); return SwapBuffers(dc); }
/* core33 renders into a framebuffer object and blits it to the window */
static GLuint core_fbo, core_color, core_depth; static int core_fbo_w, core_fbo_h;
static int core_fbo_setup(void) {
    core_fbo_w = client_w; core_fbo_h = client_h;
    p_glGenFramebuffers(1, &core_fbo); p_glBindFramebuffer(GL_FRAMEBUFFER, core_fbo);
    glGenTextures(1, &core_color); glBindTexture(GL_TEXTURE_2D, core_color);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, core_fbo_w, core_fbo_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, core_color, 0);
    p_glGenRenderbuffers(1, &core_depth); p_glBindRenderbuffer(GL_RENDERBUFFER, core_depth);
    p_glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, core_fbo_w, core_fbo_h);
    p_glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, core_depth);
    GLenum status = p_glCheckFramebufferStatus(GL_FRAMEBUFFER); p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return wg_check(status == GL_FRAMEBUFFER_COMPLETE, "core33: framebuffer object is complete", "status=0x%04x", status);
}
static void core_draw(void) {
    p_glBindFramebuffer(GL_FRAMEBUFFER, core_fbo); shader_draw(&core_scene, core_fbo_w, core_fbo_h);
    p_glBindFramebuffer(GL_READ_FRAMEBUFFER, core_fbo); p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glViewport(0, 0, client_w, client_h); glClearColor(1, 0, 1, 1); glClear(GL_COLOR_BUFFER_BIT);   /* magenta shows a blit that did nothing */
    p_glBlitFramebuffer(0, 0, core_fbo_w, core_fbo_h, 0, 0, client_w, client_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    p_glBindFramebuffer(GL_FRAMEBUFFER, 0);
}
static int core_frame(void* unused) { (void)unused; core_draw(); return SwapBuffers(dc); }

/* ---- the second thread ---- */
static DWORD WINAPI thread_main(void* result) {
    int* ok = result; *ok = 0;
    if (!wglMakeCurrent(dc, legacy_context)) { wg_check(0, "thread: wglMakeCurrent in a second thread", "error=%lu", GetLastError()); return 0; }
    legacy_draw(); *ok = read_and_verify("thread"); SwapBuffers(dc);
    wglMakeCurrent(NULL, NULL); return 0;
}

/* ---- context versions ---- */
static HGLRC create_version(int major, int minor, int profile) {
    int attributes[] = {WGL_CONTEXT_MAJOR_VERSION_ARB, major, WGL_CONTEXT_MINOR_VERSION_ARB, minor, WGL_CONTEXT_PROFILE_MASK_ARB, profile, 0};
    return p_wglCreateContextAttribsARB(dc, NULL, attributes);
}
static void probe_versions(void) {
    static const int versions[][2] = {{4, 6}, {4, 5}, {4, 4}, {4, 3}, {4, 2}, {4, 1}, {4, 0}, {3, 3}, {3, 2}};
    int core[2] = {0, 0}, compatibility[2] = {0, 0};
    for (unsigned i = 0; i < sizeof(versions) / sizeof(versions[0]); i++) {
        HGLRC c;
        if (!core[0] && (c = create_version(versions[i][0], versions[i][1], WGL_CONTEXT_CORE_PROFILE_BIT_ARB))) { core[0] = versions[i][0]; core[1] = versions[i][1]; wglDeleteContext(c); }
        if (!compatibility[0] && (c = create_version(versions[i][0], versions[i][1], WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB))) {
            compatibility[0] = versions[i][0]; compatibility[1] = versions[i][1]; wglDeleteContext(c); }
    }
    wg_say("INFO highest-core=%d.%d highest-compatibility=%d.%d", core[0], core[1], compatibility[0], compatibility[1]);
    wg_check(core[0] > 3 || (core[0] == 3 && core[1] >= 3), "a 3.3 or newer core profile context can be created", "highest=%d.%d", core[0], core[1]);
    HGLRC bad = create_version(9, 9, WGL_CONTEXT_CORE_PROFILE_BIT_ARB);
    wg_check(!bad, "an OpenGL 9.9 context is refused", bad ? "created" : NULL); if (bad) wglDeleteContext(bad);
}

/* ---- swap interval ---- */
static double swap_rate(int interval, int frames) {
    if (!p_wglSwapIntervalEXT || !p_wglSwapIntervalEXT(interval)) return -1;
    for (int i = 0; i < 3; i++) { legacy_draw(); SwapBuffers(dc); }
    double start = wg_now();
    for (int i = 0; i < frames; i++) { legacy_draw(); SwapBuffers(dc); wg_pump(); }
    glFinish(); double seconds = wg_now() - start; return seconds > 0 ? frames / seconds : 0;
}

/* ---- benchmarks ---- */
static void counter_draw(unsigned frame) {   /* scissored clears: the same in every profile */
    glEnable(GL_SCISSOR_TEST);
    for (int i = -1; i <= WG_COUNTER_BITS; i++) {
        int on = i < 0 ? 1 : i == WG_COUNTER_BITS ? 0 : (frame >> i) & 1;
        glScissor((i + 1) * WG_COUNTER_CELL, client_h - WG_COUNTER_CELL, WG_COUNTER_CELL, WG_COUNTER_CELL);
        glClearColor((float)on, (float)on, (float)on, 1); glClear(GL_COLOR_BUFFER_BIT);
    }
    glDisable(GL_SCISSOR_TEST);
}
static GLuint bench_texture_create(int core) {
    static unsigned char level[WG_BENCH_TEXTURE * WG_BENCH_TEXTURE * 4], next[WG_BENCH_TEXTURE * WG_BENCH_TEXTURE];
    GLuint texture; glGenTextures(1, &texture); glBindTexture(GL_TEXTURE_2D, texture); glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    wg_bench_texture(level);
    int size = WG_BENCH_TEXTURE;
    for (int l = 0; size >= 1; l++) {
        glTexImage2D(GL_TEXTURE_2D, l, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, level);
        if (size == 1) break;
        size = wg_mip_next(level, size, next); memcpy(level, next, (size_t)size * size * 4);
    }
    (void)core;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT); glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    return texture;
}
static const char* bench_vertex_330 =
    "#version 330 core\n"
    "layout(location = 0) in vec3 a_position; layout(location = 1) in vec3 a_normal; layout(location = 2) in vec2 a_uv;\n"
    "uniform mat4 u_world; uniform mat4 u_projection; uniform vec3 u_light; uniform vec4 u_color; uniform vec4 u_shift;\n"
    "out vec4 v_color; out vec2 v_uv;\n"
    "void main() {\n"
    "  gl_Position = u_projection * (u_world * vec4(a_position, 1.0));\n"
    "  vec3 n = normalize(mat3(u_world) * a_normal);\n"
    "  float d = u_light == vec3(0.0) ? 1.0 : 0.25 + 0.75 * max(dot(n, u_light), 0.0);\n"
    "  v_color = vec4(u_color.rgb * d, u_color.a); v_uv = a_uv + u_shift.xy;\n"
    "}\n";
static const char* bench_fragment_330 =
    "#version 330 core\n"
    "uniform sampler2D u_texture; in vec4 v_color; in vec2 v_uv; out vec4 o_color;\n"
    "void main() { o_color = texture(u_texture, v_uv) * v_color; }\n";
static int bench(const char* scene, int core) {
    static struct wg_vertex cube[24]; static unsigned short index[36]; wg_cube(cube, index);
    static const struct wg_vertex full[4] = {{-1, -1, 0.5f, 0, 0, -1, 0, 0}, {1, -1, 0.5f, 0, 0, -1, 4, 0}, {1, 1, 0.5f, 0, 0, -1, 4, 3}, {-1, 1, 0.5f, 0, 0, -1, 0, 3}};
    static const unsigned short full_index[6] = {0, 1, 2, 0, 2, 3}; static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    int tri = !strcmp(scene, "tri"), flat = !strcmp(scene, "flat");   /* flat: nothing but a clear whose colour changes every frame */
    GLuint texture = bench_texture_create(core), program = 0, vao = 0, buffers[4] = {0};
    GLint u_world = -1, u_color = -1, u_shift = -1, u_light = -1;
    if (core) {
        static const char* names[3] = {"a_position", "a_normal", "a_uv"};
        program = build_program("bench", bench_vertex_330, bench_fragment_330, names);
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao); p_glGenBuffers(4, buffers);
        p_glBindBuffer(GL_ARRAY_BUFFER, buffers[tri ? 0 : 2]); p_glBufferData(GL_ARRAY_BUFFER, tri ? sizeof(cube) : sizeof(full), tri ? (const void*)cube : (const void*)full, GL_STATIC_DRAW);
        p_glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffers[tri ? 1 : 3]);
        p_glBufferData(GL_ELEMENT_ARRAY_BUFFER, tri ? sizeof(index) : sizeof(full_index), tri ? (const void*)index : (const void*)full_index, GL_STATIC_DRAW);
        GLsizei stride = sizeof(struct wg_vertex);
        p_glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (void*)0); p_glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (void*)(3 * sizeof(float)));
        p_glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (void*)(6 * sizeof(float)));
        for (GLuint i = 0; i < 3; i++) p_glEnableVertexAttribArray(i);
        p_glUseProgram(program);
        p_glUniformMatrix4fv(p_glGetUniformLocation(program, "u_projection"), 1, GL_FALSE, wg_bench_gl_projection);
        p_glUniform1i(p_glGetUniformLocation(program, "u_texture"), 0);
        u_world = p_glGetUniformLocation(program, "u_world"); u_color = p_glGetUniformLocation(program, "u_color");
        u_shift = p_glGetUniformLocation(program, "u_shift"); u_light = p_glGetUniformLocation(program, "u_light");
    } else {
        const struct wg_vertex* v = tri ? cube : full;
        glMatrixMode(GL_PROJECTION); glLoadMatrixf(wg_bench_gl_projection); glMatrixMode(GL_MODELVIEW); glLoadIdentity();
        GLfloat ambient[4] = {0.25f, 0.25f, 0.25f, 1}, diffuse[4] = {0.75f, 0.75f, 0.75f, 1}, towards[4] = {WG_BENCH_LIGHT_X, WG_BENCH_LIGHT_Y, WG_BENCH_LIGHT_Z, 0}, zero[4] = {0, 0, 0, 1};
        glLightModelfv(GL_LIGHT_MODEL_AMBIENT, zero); glLightfv(GL_LIGHT0, GL_AMBIENT, ambient); glLightfv(GL_LIGHT0, GL_DIFFUSE, diffuse); glLightfv(GL_LIGHT0, GL_POSITION, towards);
        glEnable(GL_LIGHT0); glEnable(GL_NORMALIZE); glEnable(GL_COLOR_MATERIAL); glColorMaterial(GL_FRONT_AND_BACK, GL_AMBIENT_AND_DIFFUSE);
        glEnable(GL_TEXTURE_2D); glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnableClientState(GL_VERTEX_ARRAY); glEnableClientState(GL_NORMAL_ARRAY); glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glVertexPointer(3, GL_FLOAT, sizeof(*v), &v->x); glNormalPointer(GL_FLOAT, sizeof(*v), &v->nx); glTexCoordPointer(2, GL_FLOAT, sizeof(*v), &v->u);
    }
    glBindTexture(GL_TEXTURE_2D, texture); glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA); glDisable(GL_CULL_FACE); glDepthFunc(GL_LESS);
    if (p_wglSwapIntervalEXT) p_wglSwapIntervalEXT(wg_args.vsync ? 1 : 0);
    glViewport(0, 0, client_w, client_h);
    wg_ready(window, "bench");
    double start = wg_now(), measure_from = start + 1.0, end = measure_from + wg_args.seconds; int frames = 0; unsigned shown = 0; double now;
    while ((now = wg_now()) < end && !wg_quit_requested("bench")) {
        double t = now - start;
        if (flat) glClearColor((float)(0.5 + 0.4 * sin(t * 2.0)), (float)(0.5 + 0.4 * sin(t * 1.3)), 0.4f, 1); else glClearColor(0.05f, 0.07f, 0.12f, 1);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        if (flat) {
        } else if (tri) {
            glEnable(GL_DEPTH_TEST); if (!core) glEnable(GL_LIGHTING); else p_glUniform3f(u_light, WG_BENCH_LIGHT_X, WG_BENCH_LIGHT_Y, WG_BENCH_LIGHT_Z);
            if (core) p_glUniform4f(u_shift, 0, 0, 0, 0);
            for (int i = 0; i < WG_BENCH_OBJECTS; i++) {
                float world[16], alpha; wg_bench_world(i, t, world, &alpha);
                if (alpha < 1) glEnable(GL_BLEND); else glDisable(GL_BLEND);
                if (core) { p_glUniformMatrix4fv(u_world, 1, GL_FALSE, world); p_glUniform4f(u_color, 1, 1, 1, alpha); }
                else { glLoadMatrixf(world); glColor4f(1, 1, 1, alpha); }
                glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, core ? (const void*)0 : (const void*)index);
            }
        } else {
            glDisable(GL_DEPTH_TEST); glEnable(GL_BLEND); if (!core) { glDisable(GL_LIGHTING); glLoadIdentity(); } else { p_glUniform3f(u_light, 0, 0, 0); p_glUniformMatrix4fv(u_world, 1, GL_FALSE, identity); }
            for (int k = 0; k < WG_BENCH_FILL_LAYERS; k++) {
                float r, g, b, shift; wg_bench_layer(k, t, &r, &g, &b, &shift);
                if (core) { p_glUniform4f(u_color, r, g, b, 0.3f); p_glUniform4f(u_shift, shift, shift * 0.5f, 0, 0); }
                else { glColor4f(r, g, b, 0.3f); glMatrixMode(GL_TEXTURE); glLoadIdentity(); glTranslatef(shift, shift * 0.5f, 0); glMatrixMode(GL_MODELVIEW); }
                glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, core ? (const void*)0 : (const void*)full_index);
            }
        }
        counter_draw(shown++);
        SwapBuffers(dc); wg_pump();
        if (now >= measure_from) frames++;
    }
    glFinish(); double seconds = wg_now() - measure_from; GLenum error = drain_errors();
    char extra[200]; snprintf(extra, sizeof(extra), "api=opengl mode=%s renderer=\"%s\" error=0x%04x", core ? "core" : "legacy", gl_text(GL_RENDERER), error);
    wg_bench_report(scene, client_w, client_h, wg_args.vsync, (struct wg_bench_result){frames, seconds}, extra);
    wg_check(error == GL_NO_ERROR && frames > 0, "benchmark ran without an OpenGL error", "frames=%d error=0x%04x", frames, error);
    return 0;
}

int main(int argc, char** argv) {
    wg_parse(argc, argv, "gl");
    window = wg_window(wg_args.width, wg_args.height, wg_args.fullscreen); if (!window) return wg_summary();
    RECT client; GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    dc = GetDC(window);
    PIXELFORMATDESCRIPTOR wanted = {.nSize = sizeof(wanted), .nVersion = 1, .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER,
                                    .iPixelType = PFD_TYPE_RGBA, .cColorBits = 32, .cDepthBits = 24, .cStencilBits = 8, .iLayerType = PFD_MAIN_PLANE};
    int count = DescribePixelFormat(dc, 1, sizeof(wanted), NULL), format = ChoosePixelFormat(dc, &wanted);
    PIXELFORMATDESCRIPTOR got = {0}; if (format) DescribePixelFormat(dc, format, sizeof(got), &got);
    wg_say("INFO pixel-formats=%d chosen=%d color=%d depth=%d stencil=%d flags=0x%lx", count, format, got.cColorBits, got.cDepthBits, got.cStencilBits, got.dwFlags);
    if (!wg_check(format > 0 && got.cDepthBits >= 16 && (got.dwFlags & PFD_DOUBLEBUFFER), "ChoosePixelFormat finds a double-buffered RGBA format with depth", "format=%d error=%lu", format, GetLastError()))
        return wg_summary();
    if (!wg_check(SetPixelFormat(dc, format, &got), "SetPixelFormat", "error=%lu", GetLastError())) return wg_summary();
    legacy_context = wglCreateContext(dc);
    if (!wg_check(legacy_context != NULL, "wglCreateContext", "error=%lu", GetLastError())) return wg_summary();
    if (!wg_check(wglMakeCurrent(dc, legacy_context), "wglMakeCurrent", "error=%lu", GetLastError())) return wg_summary();
    wg_say("INFO vendor=\"%s\" renderer=\"%s\" version=\"%s\" glsl=\"%s\"", gl_text(GL_VENDOR), gl_text(GL_RENDERER), gl_text(GL_VERSION), gl_text(GL_SHADING_LANGUAGE_VERSION));
    GLint max_texture = 0; glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_texture); wg_say("INFO max-texture-size=%d", max_texture);
    p_wglGetExtensionsStringARB = (PFNWGLGETEXTENSIONSSTRINGARBPROC)(void*)wglGetProcAddress("wglGetExtensionsStringARB");
    const char* wgl_extensions = p_wglGetExtensionsStringARB ? p_wglGetExtensionsStringARB(dc) : "";
    wg_say("INFO wgl-extensions=\"%s\"", wgl_extensions ? wgl_extensions : "");
    p_wglCreateContextAttribsARB = (PFNWGLCREATECONTEXTATTRIBSARBPROC)(void*)wglGetProcAddress("wglCreateContextAttribsARB");
    p_wglSwapIntervalEXT = (PFNWGLSWAPINTERVALEXTPROC)(void*)wglGetProcAddress("wglSwapIntervalEXT");
    p_wglGetSwapIntervalEXT = (PFNWGLGETSWAPINTERVALEXTPROC)(void*)wglGetProcAddress("wglGetSwapIntervalEXT");

    if (wg_args.bench) {
        int core = wg_args.mode && !strcmp(wg_args.mode, "core");
        if (core) {
            if (!p_wglCreateContextAttribsARB || !(core_context = create_version(3, 3, WGL_CONTEXT_CORE_PROFILE_BIT_ARB)) || !wglMakeCurrent(dc, core_context) || !load_functions(1)) {
                wg_check(0, "benchmark: 3.3 core context", "missing=%s error=%lu", load_missing ? load_missing : "-", GetLastError()); return wg_summary(); }
        }
        bench(wg_args.bench, core); wglMakeCurrent(NULL, NULL); return wg_summary();
    }

    /* legacy */
    legacy_setup(); legacy_draw();
    if (read_and_verify("legacy")) {} swap("legacy"); wg_hold(window, "legacy", legacy_frame, NULL);

    /* gl21 */
    const char* version = gl_text(GL_VERSION);
    if (atof(version) >= 2.0 && load_functions(0)) {
        shader_setup(&gl21_scene, "gl21", 0); shader_draw(&gl21_scene, client_w, client_h);
        read_and_verify("gl21"); swap("gl21"); wg_hold(window, "gl21", gl21_frame, NULL);
    } else wg_check(0, "gl21: OpenGL 2.0 functions are available", "version=%s missing=%s", version, load_missing ? load_missing : "-");

    /* front: no SwapBuffers; the second step draws over what the first one left */
    glDrawBuffer(GL_FRONT);
    legacy_draw_part(0, 4, 1); glFlush();
    Sleep(100);
    legacy_draw_part(4, WG_QUADS, 0); glFinish();
    read_and_verify_buffer("front", GL_FRONT); wg_hold(window, "front", NULL, NULL);
    glDrawBuffer(GL_BACK); glReadBuffer(GL_BACK);

    /* swap interval */
    wg_check(has_word(wgl_extensions ? wgl_extensions : "", "WGL_EXT_swap_control") && p_wglSwapIntervalEXT, "WGL_EXT_swap_control is offered", NULL);
    if (p_wglSwapIntervalEXT && !wg_args.hidden) {
        double paced = swap_rate(1, 60), free_run = swap_rate(0, 120);
        wg_say("INFO swap-interval-1-fps=%.1f swap-interval-0-fps=%.1f", paced, free_run);
        wg_check(paced > 20 && paced < 200, "swap interval 1 paces SwapBuffers to the display (20..200 per second)", "fps=%.1f", paced);
        wg_check(free_run > 0, "swap interval 0 is accepted", "fps=%.1f", free_run);
        p_wglSwapIntervalEXT(1);
    }

    /* shared lists: a texture made in one context is usable in a second one */
    HGLRC second = wglCreateContext(dc);
    if (wg_check(second && wglShareLists(legacy_context, second), "wglShareLists with a second context", "error=%lu", GetLastError())) {
        wglMakeCurrent(dc, second); GLboolean shared = glIsTexture(legacy_texture);
        wg_check(shared, "the second context sees the first one's texture", NULL);
        wglMakeCurrent(dc, legacy_context);
    }
    if (second) wglDeleteContext(second);

    /* thread */
    wglMakeCurrent(NULL, NULL);
    int thread_ok = 0; HANDLE thread = CreateThread(NULL, 0, thread_main, &thread_ok, 0, NULL);
    if (thread) { while (WaitForSingleObject(thread, 20) == WAIT_TIMEOUT) wg_pump(); CloseHandle(thread); }
    wglMakeCurrent(dc, legacy_context);

    /* versions + core33 */
    if (wg_check(p_wglCreateContextAttribsARB != NULL, "WGL_ARB_create_context is offered", NULL)) {
        probe_versions();
        core_context = create_version(3, 3, WGL_CONTEXT_CORE_PROFILE_BIT_ARB);
        if (wg_check(core_context && wglMakeCurrent(dc, core_context), "core33: context is created and made current", "error=%lu", GetLastError())) {
            wg_say("INFO core-version=\"%s\" core-glsl=\"%s\"", gl_text(GL_VERSION), gl_text(GL_SHADING_LANGUAGE_VERSION));
            if (wg_check(load_functions(1), "core33: OpenGL 3.3 functions are available", "missing=%s", load_missing ? load_missing : "-")) {
                GLint n = 0; glGetIntegerv(GL_NUM_EXTENSIONS, &n); wg_say("INFO core-extensions=%d", n);
                shader_setup(&core_scene, "core33", 1);
                if (core_fbo_setup()) { core_draw(); read_and_verify("core33"); swap("core33"); wg_hold(window, "core33", core_frame, NULL); }
            }
            wglMakeCurrent(dc, legacy_context);
        }
    }

    /* resized */
    if (!wg_args.fullscreen) {
        RECT r = {0, 0, 800, 600}; DWORD style = (DWORD)GetWindowLongW(window, GWL_STYLE); AdjustWindowRect(&r, style, FALSE);
        SetWindowPos(window, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
        for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
        GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
        wg_check(client_w == 800 && client_h == 600, "resized: the client area is 800x600", "got=%dx%d", client_w, client_h);
        legacy_draw(); SwapBuffers(dc); legacy_draw();   /* the drawable takes the new size at a swap */
        read_and_verify("resized"); swap("resized"); wg_hold(window, "resized", legacy_frame, NULL);
    }

    wglMakeCurrent(NULL, NULL);
    if (core_context) wg_check(wglDeleteContext(core_context), "wglDeleteContext (core)", NULL);
    wg_check(wglDeleteContext(legacy_context), "wglDeleteContext", NULL);
    wg_check(!wglMakeCurrent(dc, (HGLRC)(ULONG_PTR)0x1234), "wglMakeCurrent refuses a handle that is no context", NULL);
    ReleaseDC(window, dc); DestroyWindow(window);
    return wg_summary();
}
