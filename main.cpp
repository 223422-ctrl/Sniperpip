// SniperPiP native mod for LeviLauncher (Android arm64). UNTESTED.
// Hooks eglSwapBuffers inside libminecraftpe.so. When the sniper add-on shows its scope marker
// (a magenta block in the top-left corner), the finished frame is turned into a picture-in-picture
// lens: the centre is magnified and clean, everything outside is blurred and darkened.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <elf.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "SniperPiP", __VA_ARGS__)

// ---- tweak these -------------------------------------------------------------
static const float LENS_ZOOM   = 1.8f;   // extra zoom inside the lens
static const float LENS_RADIUS = 0.40f;  // lens radius as a fraction of screen height
static const float OUT_DARK    = 0.55f;  // brightness outside the lens
static const float OUT_LOD     = 2.5f;   // blur strength outside (higher = blurrier)
static const int   MARK[3]     = {255, 0, 254}; // marker colour painted by the add-on
// -------------------------------------------------------------------------------

typedef EGLBoolean (*SwapFn)(EGLDisplay, EGLSurface);
static SwapFn g_real = nullptr;
static GLuint g_prog = 0, g_tex = 0, g_vao = 0;
static int g_w = 0, g_h = 0, g_frame = 0;
static bool g_fail = false, g_scoped = false;
static GLint uRes, uR, uZoom, uT, uDark, uLod;

static const char* VS = "#version 300 es\n"
"void main(){vec2 p=vec2(float((gl_VertexID<<1)&2),float(gl_VertexID&2));gl_Position=vec4(p*2.0-1.0,0.0,1.0);}\n";

static const char* FS = "#version 300 es\nprecision highp float;\n"
"uniform sampler2D uTex;uniform vec2 uRes;uniform float uR,uZoom,uT,uDark,uLod;out vec4 o;\n"
"void main(){\n"
" vec2 fc=gl_FragCoord.xy;vec2 d=fc-0.5*uRes;vec2 uv=fc/uRes;\n"
" float ps=max(2.0,floor(uRes.y/220.0));\n"
" vec2 q=floor(d/ps)*ps+0.5*ps;float rq=length(q);\n"
" vec2 sway=vec2(sin(uT*0.9)*0.006+sin(uT*2.3)*0.002,cos(uT*0.7)*0.006)*uRes.y;\n"
" vec3 col;\n"
" if(rq<uR-ps){\n"
"  vec2 cuv=vec2(0.5)+(d+sway)/uRes/uZoom;\n"
"  col=texture(uTex,cuv).rgb;\n"
"  col*=1.0-0.25*smoothstep(0.7,1.0,rq/uR);\n"
"  float ax=abs(q.x),ay=abs(q.y);\n"
"  bool line=(ay<ps*0.6&&ax>ps*4.0)||(ax<ps*0.6&&ay>ps*4.0);\n"
"  bool thick=(ay<ps*1.6&&ax>uR*0.55)||(ax<ps*1.6&&ay>uR*0.55);\n"
"  bool dots=(abs(ax-ps*8.0)<ps*0.6&&ay<ps*2.1)||(abs(ax-ps*16.0)<ps*0.6&&ay<ps*2.1)||(abs(ay-ps*8.0)<ps*0.6&&ax<ps*2.1)||(abs(ay-ps*16.0)<ps*0.6&&ax<ps*2.1);\n"
"  if(line||thick||dots)col=vec3(0.02);\n"
"  if(rq<ps*1.2)col=vec3(0.8,0.0,0.0);\n"
" } else if(rq<uR+ps*4.0){\n"
"  float k=rq-uR;\n"
"  col=(k<0.0)?vec3(0.08):(k<ps)?vec3(0.55):(k<ps*3.0)?vec3(0.29):vec3(0.1);\n"
" } else {\n"
"  vec3 b=textureLod(uTex,uv,uLod).rgb;\n"
"  for(int i=0;i<8;i++){float a=0.785398*float(i);b+=textureLod(uTex,uv+vec2(cos(a),sin(a))*0.012,uLod).rgb;}\n"
"  b/=9.0;float g=dot(b,vec3(0.299,0.587,0.114));\n"
"  col=mix(vec3(g),b,0.7)*uDark;\n"
" }\n"
" o=vec4(col,1.0);}\n";

static GLuint compile(GLenum type, const char* src) {
  GLuint s = glCreateShader(type); glShaderSource(s, 1, &src, nullptr); glCompileShader(s);
  GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) { char log[512]; glGetShaderInfoLog(s, 512, nullptr, log); LOGI("shader error: %s", log); return 0; }
  return s;
}

static bool initGL() {
  GLuint v = compile(GL_VERTEX_SHADER, VS), f = compile(GL_FRAGMENT_SHADER, FS);
  if (!v || !f) return false;
  g_prog = glCreateProgram(); glAttachShader(g_prog, v); glAttachShader(g_prog, f); glLinkProgram(g_prog);
  GLint ok = 0; glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
  if (!ok) { LOGI("program link failed"); return false; }
  uRes = glGetUniformLocation(g_prog, "uRes"); uR = glGetUniformLocation(g_prog, "uR");
  uZoom = glGetUniformLocation(g_prog, "uZoom"); uT = glGetUniformLocation(g_prog, "uT");
  uDark = glGetUniformLocation(g_prog, "uDark"); uLod = glGetUniformLocation(g_prog, "uLod");
  glGenTextures(1, &g_tex); glGenVertexArrays(1, &g_vao);
  return true;
}

static void renderLens(EGLDisplay dpy, EGLSurface surf) {
  if (g_fail || eglGetCurrentContext() == EGL_NO_CONTEXT) return;
  EGLint w = 0, h = 0;
  eglQuerySurface(dpy, surf, EGL_WIDTH, &w); eglQuerySurface(dpy, surf, EGL_HEIGHT, &h);
  if (w < 64 || h < 64) return;

  GLint fbo; glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  // look for the add-on's marker pixel (top-left) every 3rd frame, BEFORE we draw anything
  if (g_frame++ % 3 == 0) {
    unsigned char px[4] = {0, 0, 0, 0};
    glReadPixels(16, h - 16, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    g_scoped = abs(px[0] - MARK[0]) < 14 && abs(px[1] - MARK[1]) < 14 && abs(px[2] - MARK[2]) < 14;
  }
  if (!g_scoped) { glBindFramebuffer(GL_FRAMEBUFFER, fbo); return; }

  if (!g_prog && !initGL()) { g_fail = true; glBindFramebuffer(GL_FRAMEBUFFER, fbo); return; }

  // save the game's GL state
  GLint prog, vao, tex, atex, vp[4]; GLboolean cm[4];
  glGetIntegerv(GL_CURRENT_PROGRAM, &prog); glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &atex); glGetIntegerv(GL_VIEWPORT, vp); glGetBooleanv(GL_COLOR_WRITEMASK, cm);
  glActiveTexture(GL_TEXTURE0); glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
  GLboolean blend = glIsEnabled(GL_BLEND), depth = glIsEnabled(GL_DEPTH_TEST), cull = glIsEnabled(GL_CULL_FACE),
            scis = glIsEnabled(GL_SCISSOR_TEST), sten = glIsEnabled(GL_STENCIL_TEST);

  // "photo" of the finished frame
  glBindTexture(GL_TEXTURE_2D, g_tex);
  if (w != g_w || h != g_h) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, w, h, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    g_w = w; g_h = h;
  }
  glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, w, h);
  glGenerateMipmap(GL_TEXTURE_2D);

  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_CULL_FACE); glDisable(GL_SCISSOR_TEST); glDisable(GL_STENCIL_TEST);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  glViewport(0, 0, w, h);
  glUseProgram(g_prog); glBindVertexArray(g_vao);
  timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  glUniform2f(uRes, (float)w, (float)h); glUniform1f(uR, LENS_RADIUS * h); glUniform1f(uZoom, LENS_ZOOM);
  glUniform1f(uT, (float)(ts.tv_sec % 100000) + ts.tv_nsec / 1e9f); glUniform1f(uDark, OUT_DARK); glUniform1f(uLod, OUT_LOD);
  glDrawArrays(GL_TRIANGLES, 0, 3);

  // restore
  glBindVertexArray(vao); glUseProgram(prog); glBindTexture(GL_TEXTURE_2D, tex); glActiveTexture(atex);
  glViewport(vp[0], vp[1], vp[2], vp[3]); glColorMask(cm[0], cm[1], cm[2], cm[3]);
  if (blend) glEnable(GL_BLEND); if (depth) glEnable(GL_DEPTH_TEST); if (cull) glEnable(GL_CULL_FACE);
  if (scis) glEnable(GL_SCISSOR_TEST); if (sten) glEnable(GL_STENCIL_TEST);
  glBindFramebuffer(GL_FRAMEBUFFER, fbo);
}

static EGLBoolean hookSwap(EGLDisplay dpy, EGLSurface surf) {
  renderLens(dpy, surf);
  return g_real(dpy, surf);
}

// Replace every copy of the real eglSwapBuffers address inside libminecraftpe's writable data (its GOT).
static int scanCb(struct dl_phdr_info* info, size_t, void* arg) {
  const char* n = info->dlpi_name ? info->dlpi_name : "";
  if (!strstr(n, "minecraftpe")) return 0;
  const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE);
  for (int i = 0; i < info->dlpi_phnum; i++) {
    const ElfW(Phdr)& ph = info->dlpi_phdr[i];
    if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_W)) continue;
    uintptr_t s = (info->dlpi_addr + ph.p_vaddr + 7) & ~(uintptr_t)7, e = info->dlpi_addr + ph.p_vaddr + ph.p_memsz;
    for (uintptr_t a = s; a + 8 <= e; a += 8) {
      uintptr_t* slot = (uintptr_t*)a;
      if (*slot == (uintptr_t)g_real) {
        mprotect((void*)(a & ~(page - 1)), page, PROT_READ | PROT_WRITE);
        *slot = (uintptr_t)&hookSwap; (*(int*)arg)++;
      }
    }
  }
  return 0;
}

static void* installer(void*) {
  void* egl = dlopen("libEGL.so", RTLD_NOW);
  if (!egl) { LOGI("libEGL not found"); return nullptr; }
  g_real = (SwapFn)dlsym(egl, "eglSwapBuffers");
  if (!g_real) { LOGI("eglSwapBuffers not found"); return nullptr; }
  for (int i = 0; i < 300; i++) {            // wait up to 5 min for the game library to load
    int n = 0; dl_iterate_phdr(scanCb, &n);
    if (n > 0) { LOGI("hooked eglSwapBuffers (%d slots)", n); return nullptr; }
    sleep(1);
  }
  LOGI("gave up: eglSwapBuffers slot not found");
  return nullptr;
}

__attribute__((constructor)) static void onLoad() {
  pthread_t t; pthread_create(&t, nullptr, installer, nullptr); pthread_detach(t);
}
