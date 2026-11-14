/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPU Service backend on the GPU through YakoGL (CONFIG_MCUI_GPU_GL): EGL
 * and OpenGL ES 2.0 only, so the same file serves the PowerVR BXS-4-64 (AM62P,
 * where it has run) and the Vivante GC7000 (i.MX8MP, built only so far).
 *
 * Each app slot gets an EGL window surface over its own RGB565 surface
 * (the pages the app draws into; identity-mapped kernel memory, so the
 * pointer is the physical address) and a GL ES 2.0 context. The command
 * set of gpu_service.c (MCUI_GPU_OP_*) is translated into draws of one
 * per-vertex-colour program; a submit ends with eglSwapBuffers, which kicks
 * the GPU and waits for the frame, so the surface holds the result when the
 * syscall returns and the app presents it.
 *
 * Coordinates are the app's (pixels, origin top-left, y down); colours are
 * RGB565 as in the commands. The CPU also touches the surface (the app's
 * own drawing, the compositor's copy), so its cache is cleaned before the
 * GPU reads the previous content and invalidated after the GPU wrote.
 */
#include "supervisor.h"
#include <zephyr/cache.h>
#include <zephyr/logging/log.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <math.h>
#include <errno.h>

LOG_MODULE_REGISTER(gpu_gl, CONFIG_MCUI_LOG_LEVEL);

struct vtx {
	float x, y, z, w;
	float r, g, b, a;
};

struct slot_gl {
	bool ready;
	EGLSurface surf;
	EGLContext ctx;
	GLuint prog, vbo;
	struct gles_native_window win;
	uint32_t w, h;
};

static EGLDisplay s_dpy;
static EGLConfig s_cfg;
static bool s_egl_ready;
static struct slot_gl s_slots[MCUI_MAX_APPS];
/* the largest command: an arc ring, 2 degrees per segment */
#define ARC_STEP_DEG 2
#define MAX_VTX (2 * (360 / ARC_STEP_DEG + 1) + 8)
static struct vtx s_vtx[MAX_VTX];

static int egl_init(void)
{
	static const EGLint attribs[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE, 5, EGL_GREEN_SIZE, 6, EGL_BLUE_SIZE, 5, EGL_ALPHA_SIZE, 0, EGL_NONE,
	};
	EGLConfig cfgs[4];
	EGLint n = 0, v = 0;

	if (s_egl_ready) {
		return 0;
	}
	s_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(s_dpy, NULL, NULL) || !eglChooseConfig(s_dpy, attribs, cfgs, 4, &n)) {
		LOG_ERR("EGL init failed (0x%x)", eglGetError());
		return -ENODEV;
	}
	s_cfg = NULL;
	for (EGLint i = 0; i < n; i++) {
		eglGetConfigAttrib(s_dpy, cfgs[i], EGL_BUFFER_SIZE, &v);
		if (v == 16) {
			s_cfg = cfgs[i];
		}
	}
	if (!s_cfg) {
		LOG_ERR("no RGB565 EGL config");
		return -ENODEV;
	}
	s_egl_ready = true;
	return 0;
}

/* The colour program: position and one colour per vertex. YakoGL compiles
 * GLSL in process (CONFIG_YAKOGL_SHADERC_ONLINE, its default), so the text is
 * this file's; it is the ES 1.00 form of yakogl's tools/shaders/
 * gl_test_es100/passthrough.vert and interp_color.frag. The offline table and
 * gles_offline_shader_source(), which this file asked before, are in
 * measurement images only. */
static const char vs_src[] =
	"#version 100\n"
	"attribute vec4 a_pos;\n"
	"attribute vec4 a_color;\n"
	"varying vec4 v_color;\n"
	"void main() {\n"
	"    gl_Position = a_pos;\n"
	"    v_color = a_color;\n"
	"}\n";
static const char fs_src[] =
	"#version 100\n"
	"precision mediump float;\n"
	"varying vec4 v_color;\n"
	"void main() { gl_FragColor = v_color; }\n";

static GLuint build_program(void)
{
	const char *vs_text = vs_src;
	const char *fs_text = fs_src;
	GLuint vs, fs, prog;
	GLint ok = 0;

	vs = glCreateShader(GL_VERTEX_SHADER);
	fs = glCreateShader(GL_FRAGMENT_SHADER);
	prog = glCreateProgram();
	glShaderSource(vs, 1, &vs_text, NULL);
	glCompileShader(vs);
	glShaderSource(fs, 1, &fs_text, NULL);
	glCompileShader(fs);
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	/* the attribute arrays 0 and 1 of the draws below */
	glBindAttribLocation(prog, 0, "a_pos");
	glBindAttribLocation(prog, 1, "a_color");
	glLinkProgram(prog);
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[96];

		glGetProgramInfoLog(prog, sizeof(log), NULL, log);
		LOG_ERR("program link failed: %s", log);
		return 0;
	}
	return prog;
}

static int slot_open(struct app_slot *s)
{
	static const EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	struct slot_gl *g = &s_slots[s->index];
	int rc = egl_init();

	if (rc) {
		return rc;
	}
	g->w = PLAT_DISPLAY_W;
	g->h = MIN(PLAT_DISPLAY_H, s->surface_size / (PLAT_DISPLAY_W * 2));
	g->win.phys = (uintptr_t)s->surface;
	g->win.width = g->w;
	g->win.height = g->h;
	g->win.stride_bytes = g->w * 2;
	g->win.format = GLES_NATIVE_FORMAT_RGB565;
	/* in place: the CPU reads and writes the app's surface too, and
	 * EGL_BACK_BUFFER would draw into back buffers of EGL's own in the
	 * GPU pool instead (see rich_ui.c) */
	static const EGLint single_buffer[] = { EGL_RENDER_BUFFER, EGL_SINGLE_BUFFER, EGL_NONE };

	g->surf = eglCreateWindowSurface(s_dpy, s_cfg, &g->win, single_buffer);
	g->ctx = eglCreateContext(s_dpy, s_cfg, EGL_NO_CONTEXT, ctx_attribs);
	if (g->surf == EGL_NO_SURFACE || g->ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(s_dpy, g->surf, g->surf, g->ctx)) {
		LOG_ERR("slot %d: EGL surface/context failed (0x%x)", s->index, eglGetError());
		return -ENODEV;
	}
	g->prog = build_program();
	if (!g->prog) {
		return -ENODEV;
	}
	glUseProgram(g->prog);
	glGenBuffers(1, &g->vbo);
	glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
	glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, sizeof(struct vtx), (const void *)0);
	glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(struct vtx), (const void *)16);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glViewport(0, 0, (GLsizei)g->w, (GLsizei)g->h);
	g->ready = true;
	LOG_INF("slot %d: GPU surface %ux%u RGB565 at %p", s->index, g->w, g->h, s->surface);
	return 0;
}

void gpu_gl_slot_reset(struct app_slot *s)
{
	struct slot_gl *g = &s_slots[s->index];

	if (!g->ready) {
		return;
	}
	/* A frame may still be in flight (the app was stopped inside a submit):
	 * wait for it, so the GPU no longer writes the surface once the slot's
	 * memory is handed to the next app. YakoGL has one current context
	 * for the whole system, so it can be made current from this thread. */
	if (eglMakeCurrent(s_dpy, g->surf, g->surf, g->ctx)) {
		glFinish();
	}
	eglMakeCurrent(s_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroySurface(s_dpy, g->surf);
	eglDestroyContext(s_dpy, g->ctx);
	memset(g, 0, sizeof(*g));
}

/* ---- command translation ---- */

/* RGB565 packed colour -> normalised float channels. */
struct rgbf {
	float r, g, b;
};

static struct rgbf col565(int32_t c)
{
	return (struct rgbf){ ((c >> 11) & 0x1f) / 31.0f, ((c >> 5) & 0x3f) / 63.0f,
				    (c & 0x1f) / 31.0f };
}

static void put_vtx(const struct slot_gl *g, struct vtx *v, float x, float y, int32_t c565)
{
	struct rgbf c = col565(c565);

	v->x = 2.0f * x / (float)g->w - 1.0f;
	v->y = 1.0f - 2.0f * y / (float)g->h;
	v->z = 0.0f;
	v->w = 1.0f;
	v->r = c.r;
	v->g = c.g;
	v->b = c.b;
	v->a = 1.0f;
}

static void draw(GLenum mode, int n)
{
	glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(n * sizeof(struct vtx)), s_vtx, GL_STREAM_DRAW);
	glDrawArrays(mode, 0, n);
}

static void quad(const struct slot_gl *g, float x0, float y0, float x1, float y1, int32_t top,
		 int32_t bottom)
{
	put_vtx(g, &s_vtx[0], x0, y0, top);
	put_vtx(g, &s_vtx[1], x1, y0, top);
	put_vtx(g, &s_vtx[2], x0, y1, bottom);
	put_vtx(g, &s_vtx[3], x1, y0, top);
	put_vtx(g, &s_vtx[4], x1, y1, bottom);
	put_vtx(g, &s_vtx[5], x0, y1, bottom);
	draw(GL_TRIANGLES, 6);
}

static int exec_one(const struct slot_gl *g, const struct cluster_gpu_cmd *c)
{
	switch (c->op) {
	case CLUSTER_GPU_OP_CLEAR: {
		struct rgbf k = col565(c->a[0]);

		glClearColor(k.r, k.g, k.b, 1.0f);
		glClear(GL_COLOR_BUFFER_BIT);
		return 0;
	}
	case CLUSTER_GPU_OP_FILL_RECT:
		quad(g, (float)c->a[0], (float)c->a[1], (float)(c->a[0] + c->a[2]),
		     (float)(c->a[1] + c->a[3]), c->a[4], c->a[4]);
		return 0;
	case CLUSTER_GPU_OP_LINE:
		/* pixel centres, like the CPU rasteriser's end points */
		put_vtx(g, &s_vtx[0], c->a[0] + 0.5f, c->a[1] + 0.5f, c->a[4]);
		put_vtx(g, &s_vtx[1], c->a[2] + 0.5f, c->a[3] + 0.5f, c->a[4]);
		glLineWidth(1.0f);
		draw(GL_LINES, 2);
		return 0;
	case CLUSTER_GPU_OP_GRADIENT_V:
		quad(g, 0.0f, (float)c->a[0], (float)g->w, (float)(c->a[0] + c->a[1]), c->a[2], c->a[3]);
		return 0;
	case CLUSTER_GPU_OP_ARC: {
		/* a ring r-4..r from a0 to a1 degrees (screen angles: x = cos, y = sin) */
		float cx = (float)c->a[0], cy = (float)c->a[1], ro = (float)c->a[2], ri = ro - 4.0f;
		int a0 = c->a[3], a1 = c->a[4];
		int n = 0;

		if (a1 < a0) {
			a1 += 360;
		}
		for (int a = a0; a <= a1 && n + 2 <= MAX_VTX; a += ARC_STEP_DEG) {
			float rad = (float)a * (3.14159265f / 180.0f);
			float ca = cosf(rad), sa = sinf(rad);

			put_vtx(g, &s_vtx[n++], cx + ri * ca, cy + ri * sa, c->a[5]);
			put_vtx(g, &s_vtx[n++], cx + ro * ca, cy + ro * sa, c->a[5]);
		}
		draw(GL_TRIANGLE_STRIP, n);
		return 0;
	}
	default:
		return -EINVAL;
	}
}

int gpu_gl_exec(struct app_slot *s, const struct cluster_gpu_cmd *cmds, uint32_t n)
{
	struct slot_gl *g = &s_slots[s->index];
	size_t bytes;
	int rc;

	if (!g->ready) {
		rc = slot_open(s);
		if (rc) {
			return rc;
		}
	} else if (!eglMakeCurrent(s_dpy, g->surf, g->surf, g->ctx)) {
		return -ENODEV;
	}
	bytes = (size_t)g->w * g->h * 2u;
	/* what the CPU drew so far must be in memory before the GPU loads it */
	sys_cache_data_flush_range(s->surface, bytes);
	for (uint32_t i = 0; i < n; i++) {
		rc = exec_one(g, &cmds[i]);
		if (rc) {
			return rc;
		}
	}
	if (!eglSwapBuffers(s_dpy, g->surf)) {
		LOG_ERR("slot %d: eglSwapBuffers failed (0x%x)", s->index, eglGetError());
		return -EIO;
	}
	/* the GPU's pixels, for the app's CPU drawing and the compositor's copy */
	sys_cache_data_invd_range(s->surface, bytes);
	return 0;
}
