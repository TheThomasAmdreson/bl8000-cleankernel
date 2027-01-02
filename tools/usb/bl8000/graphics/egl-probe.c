// SPDX-License-Identifier: MIT
/* One foreground OpenGL ES probe. Make the real fragment shader render a
 * small FBO first, check its pixels, then submit directly to the primary
 * GBM surface. No EGL software fallback is a passing phone result. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#define W 1080u
#define H 2460u
#define PITCH 4352u
#define FRAMES 5
#define TICKET UINT64_C(0x424c313645474c00)

static volatile sig_atomic_t interrupted;
static void halt(int sig) { interrupted=sig; }
static void mark(const char *name)
{
	printf("egl_stage=%s\n",name);
}
static int64_t stamp(void)
{
	struct timespec t;
	if (clock_gettime(CLOCK_MONOTONIC,&t)) return -1;
	return (int64_t)t.tv_sec*1000000+t.tv_nsec/1000;
}

static bool active(int fd,uint32_t crtc,uint32_t fb)
{
	drmModeCrtc *s=drmModeGetCrtc(fd,crtc);
	if (!s) return false;
	bool ok=s->crtc_id==crtc && !!s->mode_valid==!!fb && s->buffer_id==fb &&
		(!fb || (s->width==W && s->height==H && !s->x && !s->y));
	drmModeFreeCrtc(s);
	return ok;
}

static int await_flip(int fd,uint32_t crtc,uint32_t fb,unsigned n,uint32_t *last)
{
	struct drm_mode_crtc_page_flip req={
		.crtc_id=crtc,.fb_id=fb,.flags=DRM_MODE_PAGE_FLIP_EVENT,.user_data=TICKET+n,
	};
	struct pollfd p={.fd=fd,.events=POLLIN};
	int64_t start=stamp();
	if (start<0 || interrupted || drmIoctl(fd,DRM_IOCTL_MODE_PAGE_FLIP,&req)) return -1;
	for (;;) {
		int64_t now=stamp();
		if (now<start || now-start>=1500000 || interrupted) return -1;
		int rc=poll(&p,1,(int)((1500000-(now-start)+999)/1000));
		if (rc<0 && errno==EINTR) continue;
		if (rc!=1 || p.revents!=POLLIN) return -1;
		unsigned char buf[256];
		struct drm_event_vblank e;
		ssize_t got=read(fd,buf,sizeof(buf));
		if (got<0 && (errno==EINTR || errno==EAGAIN)) continue;
		if (got!=(ssize_t)sizeof(e)) return -1;
		memcpy(&e,buf,sizeof(e));
		int64_t event=(int64_t)e.tv_sec*1000000+e.tv_usec;
		now=stamp();
		if (e.base.type!=DRM_EVENT_FLIP_COMPLETE || e.base.length!=sizeof(e) ||
		    e.crtc_id!=crtc || e.user_data!=req.user_data || !e.sequence ||
		    (*last && (int32_t)(e.sequence-*last)<=0) || e.tv_usec>=1000000 ||
		    event<start || event>now || now-start>1500000) return -1;
		*last=e.sequence;
		return active(fd,crtc,fb)?0:-1;
	}
}

static GLuint shader(GLenum type,const char *body)
{
	GLint ok=0;
	GLuint s=glCreateShader(type);
	if (!s) return 0;
	glShaderSource(s,1,&body,NULL);
	glCompileShader(s);
	glGetShaderiv(s,GL_COMPILE_STATUS,&ok);
	if (!ok) { glDeleteShader(s); return 0; }
	return s;
}

static GLuint program(void)
{
	const char *vs=
		"attribute vec2 vertex; varying mediump vec2 uv;"
		"void main(){ uv=vertex*0.5+0.5; gl_Position=vec4(vertex,0.0,1.0); }";
	const char *fs=
		"precision mediump float; varying mediump vec2 uv; uniform float step_x;"
		"void main(){ vec3 c;"
		"if (uv.y<0.5) c=uv.x<0.5?vec3(1.,0.,0.):vec3(0.,1.,0.);"
		"else c=uv.x<0.5?vec3(0.,0.,1.):vec3(1.,1.,0.);"
		"if(step_x>0.) {"
		"c=c*0.42+vec3(0.025,0.040,0.075);"
		"if(abs(uv.y-0.5)<0.115) c=vec3(0.05,0.09,0.16);"
		"if(abs(uv.x-step_x)<0.051&&abs(uv.y-0.5)<0.067)c=vec3(1.,1.,1.);"
		"} gl_FragColor=vec4(c,1.); }";
	GLuint v=shader(GL_VERTEX_SHADER,vs), f=shader(GL_FRAGMENT_SHADER,fs);
	GLuint pr=0;
	if (v && f) {
		GLint ok=0;
		pr=glCreateProgram();
		glAttachShader(pr,v); glAttachShader(pr,f);
		glBindAttribLocation(pr,0,"vertex");
		glLinkProgram(pr); glGetProgramiv(pr,GL_LINK_STATUS,&ok);
		if (!ok) { glDeleteProgram(pr); pr=0; }
	}
	if (v) glDeleteShader(v);
	if (f) glDeleteShader(f);
	return pr;
}

static int draw(GLuint p,int w,int h,float x)
{
	static const GLfloat vertices[]={-1,-1,3,-1,-1,3};
	glUseProgram(p);
	GLint phase=glGetUniformLocation(p,"step_x");
	if (phase<0) return -1;
	glUniform1f(phase,x);
	glDisable(GL_DITHER); glDisable(GL_BLEND);
	glViewport(0,0,w,h);
	glClearColor(0,0,0,1); glClear(GL_COLOR_BUFFER_BIT);
	glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,0,vertices);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLES,0,3);
	glDisableVertexAttribArray(0);
	mark("gl-finish-begin");
	glFinish();
	mark("gl-finish-done");
	return glGetError()==GL_NO_ERROR?0:-1;
}

static int verify_pixels(GLuint p)
{
	GLuint fb=0,tex=0;
	static const uint8_t expect[4][4]={{255,0,0,255},{0,255,0,255},
		{0,0,255,255},{255,255,0,255}};
	uint8_t rgba[32][32][4]={0};
	int rc=-1;
	glGenTextures(1,&tex);
	glBindTexture(GL_TEXTURE_2D,tex);
	glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
	glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,32,32,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);
	glGenFramebuffers(1,&fb);
	glBindFramebuffer(GL_FRAMEBUFFER,fb);
	glFramebufferTexture2D(GL_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,tex,0);
	if (glCheckFramebufferStatus(GL_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE ||
	    draw(p,32,32,0)) goto out;
	mark("read-pixels-begin");
	glReadPixels(0,0,32,32,GL_RGBA,GL_UNSIGNED_BYTE,rgba);
	mark("read-pixels-done");
	if (glGetError()!=GL_NO_ERROR) goto out;
	for (int y=0;y<32;y++)
		for (int x=0;x<32;x++)
			if (memcmp(rgba[y][x],expect[2*(y>=16)+(x>=16)],4)) goto out;
	rc=0;
out:
	glBindFramebuffer(GL_FRAMEBUFFER,0);
	glDeleteFramebuffers(1,&fb);
	glDeleteTextures(1,&tex);
	return rc;
}

struct page { struct gbm_bo *bo; uint32_t id,handle; };
static struct page *find_page(int fd,struct gbm_bo *bo,struct page pages[2])
{
	uint32_t handle=gbm_bo_get_handle(bo).u32;
	if (!handle || gbm_bo_get_width(bo)!=W || gbm_bo_get_height(bo)!=H ||
	    gbm_bo_get_format(bo)!=GBM_FORMAT_XRGB8888 ||
	    gbm_bo_get_plane_count(bo)!=1 || gbm_bo_get_stride(bo)!=PITCH ||
	    gbm_bo_get_offset(bo,0)) return NULL;
	for (int i=0;i<2;i++) {
		struct page *p=pages+i;
		if (p->bo==bo) return p->handle==handle?p:NULL;
		if (p->handle==handle) return NULL;
		if (!p->bo) {
			uint32_t handles[4]={handle}, strides[4]={PITCH}, offsets[4]={0};
			if (drmModeAddFB2(fd,W,H,GBM_FORMAT_XRGB8888,handles,strides,offsets,&p->id,0))
				return NULL;
			p->bo=bo;
			p->handle=handle;
			return p;
		}
	}
	return NULL;
}

static EGLConfig choose(EGLDisplay d)
{
	const EGLint attrs[]={EGL_SURFACE_TYPE,EGL_WINDOW_BIT,EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,
		EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,0,EGL_NONE};
	EGLConfig opts[96]; EGLint count=0;
	if (!eglChooseConfig(d,attrs,opts,96,&count)) return NULL;
	for (EGLint i=0;i<count;i++) {
		EGLint visual=0,samples=0;
		if (eglGetConfigAttrib(d,opts[i],EGL_NATIVE_VISUAL_ID,&visual) &&
		    (uint32_t)visual==GBM_FORMAT_XRGB8888 &&
		    eglGetConfigAttrib(d,opts[i],EGL_SAMPLES,&samples) && !samples)
			return opts[i];
	}
	return NULL;
}

/* Keep the checked ABI as an inspectable literal even if the compiler
 * folds strcmp into several immediate comparisons. */
static const char expected_kernel[] = "4.19.191-bl8000-0.16";

int main(int argc,char **argv)
{
	(void)argv;
	int fd=-1,rc=1,cleanup=0;
	struct stat card,opened;
	struct utsname name;
	struct page pages[2]={{0}},*front=NULL;
	struct gbm_device *gbm=NULL;
	struct gbm_surface *window=NULL;
	struct gbm_bo *queued=NULL;
	drmModeRes *resources=NULL;
	drmModeConnector *connector=NULL;
	uint32_t crtc=0,seq=0;
	EGLDisplay display=EGL_NO_DISPLAY;
	EGLSurface surface=EGL_NO_SURFACE;
	EGLContext ctx=EGL_NO_CONTEXT;
	EGLint major=0,minor=0;
	GLuint pr=0;
	unsigned shown=0,pixels=0;
	bool live=false;
	const char *stage="identity";
	const EGLint attrs[]={EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
	setvbuf(stdout,NULL,_IOLBF,0);
	if (argc!=1 || getuid() || geteuid() || uname(&name) ||
	    strcmp(name.machine,"aarch64") || strcmp(name.release,expected_kernel) ||
	    lstat("/dev/dri/card0",&card) || !S_ISCHR(card.st_mode) ||
	    major(card.st_rdev)!=226 || minor(card.st_rdev)!=0) goto out;
	signal(SIGTERM,halt); signal(SIGINT,halt); signal(SIGHUP,halt);
	fd=open("/dev/dri/card0",O_RDWR|O_CLOEXEC|O_NONBLOCK|O_NOFOLLOW);
	if (fd<0 || fstat(fd,&opened) || opened.st_dev!=card.st_dev ||
	    opened.st_ino!=card.st_ino || opened.st_rdev!=card.st_rdev) goto out;
	drmVersionPtr v=drmGetVersion(fd);
	if (!v) goto out;
	bool exact=v->name && !strcmp(v->name,"bl8000-mt6877") &&
		   v->version_major==0 && v->version_minor==16;
	drmFreeVersion(v);
	if (!exact || !drmIsMaster(fd)) goto out;
	printf("egl_kernel=%s\n",expected_kernel);
	stage="display";
	resources=drmModeGetResources(fd);
	if (!resources || resources->count_crtcs!=1 || resources->count_connectors!=1) goto out;
	crtc=resources->crtcs[0];
	connector=drmModeGetConnector(fd,resources->connectors[0]);
	if (!connector || connector->connection!=DRM_MODE_CONNECTED ||
	    connector->connector_type!=DRM_MODE_CONNECTOR_DSI || connector->count_modes!=1 ||
	    connector->modes[0].hdisplay!=W || connector->modes[0].vdisplay!=H ||
	    !active(fd,crtc,0)) goto out;
	stage="gbm";
	gbm=gbm_create_device(fd);
	if (!gbm || strcmp(gbm_device_get_backend_name(gbm),"drm")) goto out;
	window=gbm_surface_create(gbm,W,H,GBM_FORMAT_XRGB8888,
				  GBM_BO_USE_SCANOUT|GBM_BO_USE_RENDERING);
	if (!window) goto out;
	stage="egl";
	PFNEGLGETPLATFORMDISPLAYEXTPROC platform=
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	if (!platform) goto out;
	display=platform(EGL_PLATFORM_GBM_KHR,gbm,NULL);
	if (display==EGL_NO_DISPLAY || !eglInitialize(display,&major,&minor) ||
	    !eglBindAPI(EGL_OPENGL_ES_API)) goto out;
	EGLConfig cfg=choose(display);
	if (!cfg) goto out;
	stage="context";
	ctx=eglCreateContext(display,cfg,EGL_NO_CONTEXT,attrs);
	if (ctx==EGL_NO_CONTEXT) goto out;
	surface=eglCreateWindowSurface(display,cfg,(EGLNativeWindowType)window,NULL);
	if (surface==EGL_NO_SURFACE || !eglMakeCurrent(display,surface,surface,ctx)) goto out;
	stage="renderer";
	const char *renderer=(const char*)glGetString(GL_RENDERER);
	const char *version=(const char*)glGetString(GL_VERSION);
	if (!renderer || !version || !strstr(renderer,"Mali-G68") ||
	    !strstr(renderer,"Panfrost") || strncmp(version,"OpenGL ES ",10)) goto out;
	printf("egl_identity=ok egl=%d.%d renderer=Mali-G68 backend=Panfrost api=GLES\n",
	       major,minor);
	stage="shader";
	mark("shader-build-begin");
	pr=program();
	mark("shader-build-done");
	if (!pr) goto out;
	stage="readback";
	mark("fbo-verify-begin");
	if (verify_pixels(pr)) goto out;
	mark("fbo-verify-done");
	pixels=1024;
	for (unsigned frame=0;frame<FRAMES;frame++) {
		stage="draw";
		mark("frame-draw-begin");
		if (interrupted || draw(pr,W,H,0.14f+0.18f*frame)) goto out;
		mark("frame-draw-done");
		stage="swap";
		mark("egl-swap-begin");
		if (!eglSwapBuffers(display,surface)) goto out;
		mark("egl-swap-done");
		stage="lock";
		mark("gbm-lock-begin");
		queued=gbm_surface_lock_front_buffer(window);
		mark("gbm-lock-done");
		if (!queued || (front && queued==front->bo)) goto out;
		struct page *page=find_page(fd,queued,pages);
		if (!page) goto out;
		if (!frame) {
			stage="modeset";
			mark("modeset-begin");
			if (drmModeSetCrtc(fd,crtc,page->id,0,0,&connector->connector_id,1,
			                   &connector->modes[0])) goto out;
			mark("modeset-done");
			live=true;
			if (!active(fd,crtc,page->id)) goto out;
		} else {
			stage="flip";
			mark("page-flip-begin");
			if (await_flip(fd,crtc,page->id,frame,&seq)) goto out;
			mark("page-flip-done");
		}
		if (front) gbm_surface_release_buffer(window,front->bo);
		front=page;
		queued=NULL;
		shown++;
		for (int i=0;i<6 && !interrupted;i++) usleep(100000);
	}
	if (!interrupted) { rc=0;stage="console"; }
out:
	if (live && (drmModeSetCrtc(fd,crtc,0,0,0,NULL,0,NULL) || !active(fd,crtc,0)))
		cleanup=1;
	for (int i=0;i<2;i++) if (pages[i].id && drmModeRmFB(fd,pages[i].id)) cleanup=1;
	if (queued && (!front || queued!=front->bo)) gbm_surface_release_buffer(window,queued);
	if (front) gbm_surface_release_buffer(window,front->bo);
	if (pr) glDeleteProgram(pr);
	if (display!=EGL_NO_DISPLAY && major) {
		if (!eglMakeCurrent(display,EGL_NO_SURFACE,EGL_NO_SURFACE,EGL_NO_CONTEXT)) cleanup=1;
		if (surface!=EGL_NO_SURFACE && !eglDestroySurface(display,surface)) cleanup=1;
		if (ctx!=EGL_NO_CONTEXT && !eglDestroyContext(display,ctx)) cleanup=1;
		if (!eglTerminate(display)) cleanup=1;
		eglReleaseThread();
	}
	if (window) gbm_surface_destroy(window);
	if (gbm) gbm_device_destroy(gbm);
	if (connector) drmModeFreeConnector(connector);
	if (resources) drmModeFreeResources(resources);
	if (fd>=0 && close(fd)) cleanup=1;
	printf("egl_probe=%s stage=%s pixels=%u shown=%u flips=%u sequence=%u cleanup=%d\n",
	       rc || cleanup ? "failed" : "ok",stage,pixels,shown,shown?shown-1:0,seq,cleanup);
	return rc || cleanup;
}
