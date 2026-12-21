// Lime application/window backend using the OpenOrbis Piglet EGL sample.
#include <app/Application.h>
#include <events/ApplicationEvent.h>
#include <events/KeyEvent.h>
#include <events/RenderEvent.h>
#include <system/DisplayMode.h>
#include <ui/Window.h>

#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/Pad.h>
#include <orbis/Pigletv2VSH.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>

namespace lime {

// Declared here instead of including OpenGLBindings.h: that header pulls in
// glad's gles2.h, whose PFN* typedefs collide with the toolchain's gl2ext.h.
class OpenGLBindings
{
  public:
	static bool Init();
};

static EGLDisplay s_display = EGL_NO_DISPLAY;
static EGLSurface s_surface = EGL_NO_SURFACE;
static EGLContext s_context = EGL_NO_CONTEXT;
static OrbisPglWindow s_nativeWindow{};
static int s_piglet = -1, s_shaders = -1;
static int s_pad = -1;
static uint32_t s_previousButtons = 0;
static bool s_running = true;

static bool loadPigletModules() {
  const char *sandbox = sceKernelGetFsSandboxRandomWord();
  if (!sandbox) return false;
  char path[256];
  int ret = snprintf(path, sizeof(path), "/%s/common/lib/", sandbox);
  if (ret < 0 || (size_t)ret >= sizeof(path)) return false;
  char piglet[320], shaders[320];
  snprintf(piglet, sizeof(piglet), "%slibScePigletv2VSH.sprx", path);
  snprintf(shaders, sizeof(shaders), "%slibScePrecompiledShaders.sprx", path);
  int result = 0;
  s_piglet = sceKernelLoadStartModule(piglet, 0, nullptr, 0, nullptr, &result);
  if (s_piglet < 0) { printf("[lime-ps4] Piglet load failed %x\n", s_piglet); return false; }
  s_shaders = sceKernelLoadStartModule(shaders, 0, nullptr, 0, nullptr, &result);
  if (s_shaders < 0) { printf("[lime-ps4] shader module load failed %x\n", s_shaders); return false; }
  return true;
}

static bool createPigletContext(int width, int height) {
  OrbisPglConfig pgl{};
  pgl.size = sizeof(pgl);
  pgl.flags = ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT | ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY | 0x60;
  pgl.processOrder = 1;
  pgl.systemSharedMemorySize = 250 * 1024 * 1024;
  pgl.videoSharedMemorySize = 512 * 1024 * 1024;
  pgl.maxMappedFlexibleMemory = 170 * 1024 * 1024;
  pgl.drawCommandBufferSize = 1 * 1024 * 1024;
  pgl.lcueResourceBufferSize = 1 * 1024 * 1024;
  pgl.dbgPosCmd_0x40 = width; pgl.dbgPosCmd_0x44 = height; pgl.unk_0x5C = 2;
  if (!scePigletSetConfigurationVSH(&pgl)) return false;

  s_nativeWindow = {0, (uint32_t)width, (uint32_t)height};
  s_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  EGLint major = 0, minor = 0, count = 0;
  if (s_display == EGL_NO_DISPLAY || !eglInitialize(s_display, &major, &minor) || !eglBindAPI(EGL_OPENGL_ES_API)) return false;
  const EGLint attrs[] = {EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,
    EGL_DEPTH_SIZE,0,EGL_STENCIL_SIZE,0,EGL_SAMPLE_BUFFERS,0,EGL_SAMPLES,0,
    EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,EGL_SURFACE_TYPE,EGL_WINDOW_BIT,EGL_NONE};
  EGLConfig config;
  if (!eglChooseConfig(s_display, attrs, &config, 1, &count) || count < 1) return false;
  const EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
  const EGLint win[] = {EGL_RENDER_BUFFER,EGL_BACK_BUFFER,EGL_NONE};
  s_surface = eglCreateWindowSurface(s_display, config, &s_nativeWindow, win);
  s_context = eglCreateContext(s_display, config, EGL_NO_CONTEXT, ctx);
  if (s_surface == EGL_NO_SURFACE || s_context == EGL_NO_CONTEXT || !eglMakeCurrent(s_display,s_surface,s_surface,s_context)) return false;
  eglSwapInterval(s_display, 1);
  OpenGLBindings::Init();
  return true;
}

class PS4Application;
class PS4Window final : public Window {
public:
  PS4Window(Application *app, int width, int height, int flags) {
    currentApplication=app; this->flags=flags; w=width; h=height; id=1;
    if (!createPigletContext(w,h)) printf("[lime-ps4] Piglet EGL initialization failed: %x\n", eglGetError());
  }
  int Alert(int,const char*,const char*,const char**,int) override { return 0; }
  bool SetVSyncMode(int mode) override { return eglSwapInterval(s_display, mode ? 1 : 0); }
  void Close() override { s_running=false; }
  void ContextFlip() override { eglSwapBuffers(s_display,s_surface); }
  void ContextMakeCurrent() override { eglMakeCurrent(s_display,s_surface,s_surface,s_context); }
  void Focus() override {}
  void *GetHandle() override { return &s_nativeWindow; }
  void *GetContext() override { return s_context; }
  int GetDisplay() override { return 0; }
  void GetDisplayMode(DisplayMode *m) override { m->width=w; m->height=h; m->refreshRate=60; }
  int GetHeight() override { return h; }
  uint32_t GetID() override { return id; }
  bool GetMouseLock() override { return false; }
  float GetOpacity() override { return 1; }
  double GetScale() override { return 1; }
  bool GetTextInputEnabled() override { return false; }
  int GetWidth() override { return w; }
  int GetX() override { return 0; }
  int GetY() override { return 0; }
  void Move(int,int) override {}
  void ReadPixels(ImageBuffer*,Rectangle*) override {}
  void Resize(int width,int height) override { w=width;h=height;glViewport(0,0,w,h); }
  void SetMinimumSize(int,int) override {}
  void SetMaximumSize(int,int) override {}
  bool SetBorderless(bool) override { return true; }
  void SetCursor(SystemCursor) override {}
  void SetDisplayMode(DisplayMode*) override {}
  bool SetFullscreen(bool) override { return true; }
  void SetIcon(ImageBuffer*) override {}
  bool SetMaximized(bool) override { return false; }
  bool SetMinimized(bool) override { return false; }
  void SetMouseLock(bool) override {}
  void SetOpacity(float) override {}
  bool SetResizable(bool) override { return false; }
  void SetTextInputEnabled(bool) override {}
  void SetTextInputRect(Rectangle*) override {}
  const char *SetTitle(const char*) override { return "PS4"; }
  bool SetVisible(bool) override { return true; }
  bool SetAlwaysOnTop(bool) override { return false; }
  void WarpMouse(int,int) override {}
private: int w,h; uint32_t id;
};

class PS4Application final : public Application {
public:
  int Exec() override { Init(); while (Update()) {} return 0; }
  void Init() override {}
  int Quit() override { s_running=false; return 0; }
  void SetFrameRate(double fps) override { frameUsec = fps > 0 ? (uint64_t)(1000000.0/fps) : 16667; }
  bool Update() override {
    uint64_t start=sceKernelGetProcessTime();
    ApplicationEvent app{}; app.type=UPDATE; app.deltaTime=frameUsec/1000000.0;
    ApplicationEvent::Dispatch(&app);
    pollPad();
    RenderEvent render{}; render.type=RENDER; RenderEvent::Dispatch(&render);
    uint64_t elapsed=sceKernelGetProcessTime()-start;
    if (elapsed<frameUsec) sceKernelUsleep((unsigned int)(frameUsec-elapsed));
    return s_running;
  }
  void pollPad() {
    if (s_pad < 0) return;
    OrbisPadData data{};
    if (scePadReadState(s_pad,&data)<0) return;
    uint32_t now=data.buttons;
    const uint32_t mask[]={ORBIS_PAD_BUTTON_LEFT,ORBIS_PAD_BUTTON_RIGHT,ORBIS_PAD_BUTTON_UP,ORBIS_PAD_BUTTON_DOWN,ORBIS_PAD_BUTTON_CROSS,ORBIS_PAD_BUTTON_CIRCLE};
    const int code[]={37,39,38,40,0x0d,0x1b};
    for (int i=0;i<6;i++) if ((now^s_previousButtons)&mask[i]) {
      KeyEvent e{}; e.keyCode=code[i]; e.type=(now&mask[i])?KEY_DOWN:KEY_UP; e.windowID=1; e.timestamp=sceKernelGetProcessTime()/1000.0; KeyEvent::Dispatch(&e);
    }
    s_previousButtons=now;
    if (now&ORBIS_PAD_BUTTON_OPTIONS) s_running=false;
  }
  uint64_t frameUsec=16667;
};

Application *CreateApplication() {
  sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
  sceSystemServiceHideSplashScreen();
  if (!loadPigletModules()) printf("[lime-ps4] required Piglet modules unavailable\n");
  if (scePadInit()==0) {
    if (sceUserServiceInitialize(nullptr)==0) { int user=-1; if (sceUserServiceGetInitialUser(&user)==0) s_pad=scePadOpen(user,0,0,nullptr); }
  }
  return new PS4Application();
}
Window *MakeWindow(Application *app,int w,int h,int flags,const char*) { return new PS4Window(app,w,h,flags); }
}
