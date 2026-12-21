// language: C++, file: PS4Application.cpp, target: PS4 (OpenOrbis / Piglet)
// Lime application/window backend on OpenOrbis Piglet (EGL 1.4 + OpenGL ES 2.0).
//
// Startup follows the OpenOrbis Piglet sample (samples/piglet) and the notes
// from PS4 homebrew ports packaged the same way:
//   - load the system modules first, then libScePigletv2VSH.sprx and the GLSL
//     shader compiler;
//   - this class of package gets ~768 MiB of direct memory and ~255 MiB of
//     flexible memory, not the gigabytes a retail game has. The sample's
//     configuration asks Piglet for 250 MiB system shared + 512 MiB video
//     shared = 762 MiB direct; with the executable image (~18 MiB of PT_LOAD)
//     and the loaded modules already mapped, sceCompositorInit fails with
//     "Out of memory" and eglGetDisplay returns EGL_NO_DISPLAY. Try a list of
//     smaller splits and keep the first one that comes up;
//   - every step is logged through sceKernelDebugOutText;
//   - any failure is fatal: log, flush and leave through
//     sceSystemServiceLoadExec("exit") (never _exit, see ps4ExitCleanly).
//     Never hand OpenFL a window without a current GL context: its shader
//     compilation then runs with no context and the process dies with SIGSYS.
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
#include <cstdarg>
#include <cstdint>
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
static int s_piglet = -1, s_shacc = -1, s_precompiled = -1;
static int s_pad = -1;
static uint32_t s_previousButtons = 0;
static bool s_running = true;

static void ps4Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Writes to the kernel debug sink (klog) and stderr so the line shows up
// regardless of which capture the console exposes.
static void ps4Log(const char *fmt, ...) {
  char line[512];
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  if (len <= 0) return;
  sceKernelDebugOutText(0, line);
  fputs(line, stderr);
  fflush(stderr);
}

// Clean shutdown on retail. libkernel_sys's `_exit` stub ends in syscall 0
// (nosys on PS4), so any exit() / _Exit() / return from main() dies with
// SIGSYS and shows up as CE-34878-0. Hand the shutdown to the shell instead;
// it closes the app asynchronously and never returns here.
[[noreturn]] static void ps4ExitCleanly(int status) {
  static bool exiting = false;
  if (exiting) {
    // Re-entered from within the teardown path: park instead of trapping.
    for (;;) sceKernelUsleep(1000000u);
  }
  exiting = true;
  ps4Log("[lime-ps4] exit(%d): sceSystemServiceLoadExec(\"exit\")\n", status);
  fflush(nullptr);
  int32_t rc = sceSystemServiceLoadExec("exit", nullptr);
  // It should not return. If it does, the process still must not reach
  // libkernel_sys's _exit stub, so stay parked until the shell reaps us.
  ps4Log("[lime-ps4] sceSystemServiceLoadExec returned 0x%08x; parking\n", (uint32_t)rc);
  fflush(nullptr);
  for (;;) sceKernelUsleep(1000000u);
}

[[noreturn]] static void ps4Fatal(const char *msg) {
  sceKernelDebugOutText(0, msg);
  fputs(msg, stderr);
  fflush(nullptr);
  ps4ExitCleanly(1);
}

static bool moduleDir(char *out, size_t outSize) {
  const char *sandbox = sceKernelGetFsSandboxRandomWord();
  if (!sandbox) return false;
  int n = snprintf(out, outSize, "/%s/common/lib", sandbox);
  return n > 0 && (size_t)n < outSize;
}

static int32_t loadModule(const char *path) {
  int moduleStart = 0;
  int32_t handle = (int32_t)sceKernelLoadStartModule(path, 0, nullptr, 0, nullptr, &moduleStart);
  if (handle < 0)
    ps4Log("[lime-ps4] module %s failed: 0x%08x\n", path, (uint32_t)handle);
  else
    ps4Log("[lime-ps4] module %s ok: handle %d, module_start %d\n", path, handle, moduleStart);
  return handle;
}

// Same system modules the OpenOrbis sample links and the working PS4 ports
// load before Piglet. Failures are logged and ignored: the ELF already pulls
// in what it links, this just fixes the load order.
static void loadSystemModules(const char *dir) {
  static const char *const names[] = {
    "libSceSysCore", "libSceMbus", "libSceIpmi", "libSceSystemService",
    "libSceUserService", "libSceAudioOut", "libScePad",
  };
  char path[320];
  for (const char *name : names) {
    snprintf(path, sizeof(path), "%s/%s.sprx", dir, name);
    loadModule(path);
  }
}

// Where PS4 homebrew puts a downloaded Piglet + libSceShaccVSH pair. Retail
// firmware ships Piglet without its runtime GLSL compiler; other ports load
// the matched pair from this directory when present.
static const char *const kUserModuleDir = "/data/self/system/common/lib";

static bool loadPigletModules() {
  char systemDir[256], pairDir[64], path[320];
  if (!moduleDir(systemDir, sizeof(systemDir))) {
    ps4Log("[lime-ps4] sceKernelGetFsSandboxRandomWord unavailable\n");
    return false;
  }

  snprintf(path, sizeof(path), "%s/libScePigletv2VSH.sprx", kUserModuleDir);
  if (access(path, F_OK) == 0) {
    s_piglet = loadModule(path);
    if (s_piglet >= 0) snprintf(pairDir, sizeof(pairDir), "%s", kUserModuleDir);
  }
  if (s_piglet < 0) {
    snprintf(path, sizeof(path), "%s/libScePigletv2VSH.sprx", systemDir);
    s_piglet = loadModule(path);
    if (s_piglet >= 0) snprintf(pairDir, sizeof(pairDir), "%s", systemDir);
  }
  if (s_piglet < 0) {
    ps4Log("[lime-ps4] could not load libScePigletv2VSH.sprx from %s or %s\n", kUserModuleDir, systemDir);
    return false;
  }

  // Runtime GLSL compiler. OpenFL compiles its shaders at startup, so without
  // it the context comes up but glCompileShader cannot work. Look next to the
  // Piglet that was loaded first, then in the other directory.
  const char *otherDir = strcmp(pairDir, kUserModuleDir) == 0 ? systemDir : kUserModuleDir;
  snprintf(path, sizeof(path), "%s/libSceShaccVSH.sprx", pairDir);
  s_shacc = loadModule(path);
  if (s_shacc < 0) {
    snprintf(path, sizeof(path), "%s/libSceShaccVSH.sprx", otherDir);
    s_shacc = loadModule(path);
  }
  if (s_shacc < 0) {
    ps4Log("[lime-ps4] libSceShaccVSH.sprx not found in %s or %s; runtime shader compilation will likely fail\n",
           pairDir, otherDir);
  }

  // Precompiled shader table loaded by the OpenOrbis sample. Optional for us.
  snprintf(path, sizeof(path), "%s/libScePrecompiledShaders.sprx", systemDir);
  s_precompiled = loadModule(path);
  return true;
}

// The OpenOrbis header declares the out parameters of the memory queries by
// value; cast to the real signatures.
static size_t largestFreeDirectBlock() {
  typedef int32_t (*AvailableDirectFn)(off_t, off_t, size_t, off_t *, size_t *);
  AvailableDirectFn fn = (AvailableDirectFn)(void *)sceKernelAvailableDirectMemorySize;
  off_t physicalAddress = 0;
  size_t size = 0;
  if (fn(0, (off_t)sceKernelGetDirectMemorySize(), 0, &physicalAddress, &size) < 0) return 0;
  return size;
}

static size_t freeFlexibleMemory() {
  typedef int32_t (*AvailableFlexibleFn)(size_t *);
  AvailableFlexibleFn fn = (AvailableFlexibleFn)(void *)sceKernelAvailableFlexibleMemorySize;
  size_t size = 0;
  if (fn(&size) < 0) return 0;
  return size;
}

static void logMemory(const char *stage) {
  size_t totalDirect = sceKernelGetDirectMemorySize();
  ps4Log("[lime-ps4] memory %s: direct total %u MiB, largest free direct block %u MiB, free flexible %u MiB\n",
         stage, (unsigned)(totalDirect >> 20), (unsigned)(largestFreeDirectBlock() >> 20),
         (unsigned)(freeFlexibleMemory() >> 20));
}

struct PigletConfigPlan {
  uint64_t systemShared;
  uint64_t videoShared;
  uint64_t flexible; // 0 -> do not use the flexible pool at all
  uint32_t drawCommandBuffer;
  uint32_t lcueResourceBuffer;
  uint64_t minFreeDirect; // skip when the largest free direct block is smaller
};

// Tried in order until eglGetDisplay() succeeds. The direct shared pools come
// out of the 768 MiB direct budget; flexible holds Piglet textures/render
// targets and competes with hxcpp's heap (musl malloc maps anonymous memory
// from the flexible pool).
static const PigletConfigPlan kPigletPlans[] = {
  // 128 + 256 MiB direct, leaves ~370 MiB of the budget for image and stacks.
  { 128ull << 20, 256ull << 20, 128ull << 20, 4u << 20, 4u << 20, 448ull << 20 },
  // 128 + 128 MiB direct.
  { 128ull << 20, 128ull << 20, 128ull << 20, 1u << 20, 1u << 20, 320ull << 20 },
  {  64ull << 20, 128ull << 20,  96ull << 20, 1u << 20, 1u << 20, 0 },
  {  64ull << 20, 128ull << 20,  64ull << 20, 1u << 20, 1u << 20, 0 },
  {  64ull << 20,  64ull << 20,  64ull << 20, 1u << 20, 1u << 20, 0 },
  // Last resort: no flexible pool, textures/render targets use the shared pools.
  {  64ull << 20, 128ull << 20,   0,          1u << 20, 1u << 20, 0 },
};

static const char *glString(GLenum name) {
  const char *value = (const char *)glGetString(name);
  return value ? value : "(null)";
}

static bool tryPigletPlan(const PigletConfigPlan &plan, int width, int height) {
  OrbisPglConfig config{};
  config.size = sizeof(config);
  config.flags = ORBIS_PGL_FLAGS_USE_COMPOSITE_EXT | 0x60;
  if (plan.flexible != 0) config.flags |= ORBIS_PGL_FLAGS_USE_FLEXIBLE_MEMORY;
  config.processOrder = 1;
  config.systemSharedMemorySize = plan.systemShared;
  config.videoSharedMemorySize = plan.videoShared;
  config.maxMappedFlexibleMemory = plan.flexible;
  config.drawCommandBufferSize = plan.drawCommandBuffer;
  config.lcueResourceBufferSize = plan.lcueResourceBuffer;
  config.dbgPosCmd_0x40 = (uint32_t)width;
  config.dbgPosCmd_0x44 = (uint32_t)height;
  config.dbgPosCmd_0x48 = 0;
  config.dbgPosCmd_0x4C = 0;
  config.unk_0x5C = 2;

  ps4Log("[lime-ps4] pgl config: system %u MiB, video %u MiB, flexible %u MiB, draw %u MiB, lcue %u MiB, flags 0x%x, order %u\n",
         (unsigned)(plan.systemShared >> 20), (unsigned)(plan.videoShared >> 20),
         (unsigned)(plan.flexible >> 20), (unsigned)(plan.drawCommandBuffer >> 20),
         (unsigned)(plan.lcueResourceBuffer >> 20), (unsigned)config.flags, (unsigned)config.processOrder);
  if (!scePigletSetConfigurationVSH(&config)) {
    ps4Log("[lime-ps4] scePigletSetConfigurationVSH rejected this configuration\n");
    return false;
  }

  ps4Log("[lime-ps4] eglGetDisplay\n");
  s_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (s_display == EGL_NO_DISPLAY) {
    ps4Log("[lime-ps4] eglGetDisplay failed (eglGetError 0x%x)\n", (unsigned)eglGetError());
    logMemory("after failed eglGetDisplay");
    return false;
  }
  ps4Log("[lime-ps4] eglGetDisplay ok\n");
  return true;
}

static bool createPigletContext(int width, int height) {
  logMemory("before Piglet");

  bool haveDisplay = false;
  for (const PigletConfigPlan &plan : kPigletPlans) {
    if (plan.minFreeDirect != 0) {
      size_t largest = largestFreeDirectBlock();
      if (largest < plan.minFreeDirect) {
        ps4Log("[lime-ps4] skip plan %u+%u MiB: largest free direct block %u MiB < %u MiB\n",
               (unsigned)(plan.systemShared >> 20), (unsigned)(plan.videoShared >> 20),
               (unsigned)(largest >> 20), (unsigned)(plan.minFreeDirect >> 20));
        continue;
      }
    }
    if (tryPigletPlan(plan, width, height)) {
      haveDisplay = true;
      break;
    }
  }
  if (!haveDisplay) {
    ps4Log("[lime-ps4] eglGetDisplay failed with every Piglet configuration\n");
    return false;
  }
  logMemory("after eglGetDisplay");

  EGLint major = 0, minor = 0, count = 0;
  ps4Log("[lime-ps4] eglInitialize\n");
  if (!eglInitialize(s_display, &major, &minor)) {
    ps4Log("[lime-ps4] eglInitialize failed: 0x%x\n", (unsigned)eglGetError());
    return false;
  }
  ps4Log("[lime-ps4] EGL %d.%d\n", (int)major, (int)minor);

  ps4Log("[lime-ps4] eglBindAPI\n");
  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    ps4Log("[lime-ps4] eglBindAPI failed: 0x%x\n", (unsigned)eglGetError());
    return false;
  }

  // Swap interval 0 like the OpenOrbis sample. Setting interval 1 after
  // eglMakeCurrent has been reported to block eglSwapBuffers forever on
  // hardware; Update() already paces frames at frameUsec.
  if (!eglSwapInterval(s_display, 0)) {
    ps4Log("[lime-ps4] eglSwapInterval(0) failed: 0x%x\n", (unsigned)eglGetError());
  }

  const EGLint attrs[] = {EGL_RED_SIZE,8,EGL_GREEN_SIZE,8,EGL_BLUE_SIZE,8,EGL_ALPHA_SIZE,8,
    EGL_DEPTH_SIZE,0,EGL_STENCIL_SIZE,0,EGL_SAMPLE_BUFFERS,0,EGL_SAMPLES,0,
    EGL_RENDERABLE_TYPE,EGL_OPENGL_ES2_BIT,EGL_SURFACE_TYPE,EGL_WINDOW_BIT,EGL_NONE};
  EGLConfig config{};
  ps4Log("[lime-ps4] eglChooseConfig\n");
  if (!eglChooseConfig(s_display, attrs, &config, 1, &count) || count < 1) {
    ps4Log("[lime-ps4] eglChooseConfig failed: count %d, error 0x%x\n", (int)count, (unsigned)eglGetError());
    return false;
  }
  ps4Log("[lime-ps4] eglChooseConfig ok: %d config(s)\n", (int)count);

  s_nativeWindow.uID = 0;
  s_nativeWindow.uWidth = (uint32_t)width;
  s_nativeWindow.uHeight = (uint32_t)height;
  const EGLint win[] = {EGL_RENDER_BUFFER,EGL_BACK_BUFFER,EGL_NONE};
  ps4Log("[lime-ps4] eglCreateWindowSurface %dx%d\n", width, height);
  s_surface = eglCreateWindowSurface(s_display, config, &s_nativeWindow, win);
  if (s_surface == EGL_NO_SURFACE) {
    ps4Log("[lime-ps4] eglCreateWindowSurface failed: 0x%x\n", (unsigned)eglGetError());
    return false;
  }

  const EGLint ctx[] = {EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE};
  ps4Log("[lime-ps4] eglCreateContext\n");
  s_context = eglCreateContext(s_display, config, EGL_NO_CONTEXT, ctx);
  if (s_context == EGL_NO_CONTEXT) {
    ps4Log("[lime-ps4] eglCreateContext failed: 0x%x\n", (unsigned)eglGetError());
    return false;
  }

  ps4Log("[lime-ps4] eglMakeCurrent\n");
  if (!eglMakeCurrent(s_display, s_surface, s_surface, s_context)) {
    ps4Log("[lime-ps4] eglMakeCurrent failed: 0x%x\n", (unsigned)eglGetError());
    return false;
  }

  ps4Log("[lime-ps4] GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s\n",
         glString(GL_VENDOR), glString(GL_RENDERER), glString(GL_VERSION));
  OpenGLBindings::Init();
  ps4Log("[lime-ps4] Piglet context ready (EGL %d.%d, %dx%d)\n", (int)major, (int)minor, width, height);
  return true;
}

class PS4Application;
class PS4Window final : public Window {
public:
  PS4Window(Application *app, int width, int height, int flags) {
    currentApplication=app; this->flags=flags; w=width; h=height; id=1;
  }
  int Alert(int,const char*,const char*,const char**,int) override { return 0; }
  // eglSwapInterval(1) after eglMakeCurrent hung eglSwapBuffers on hardware;
  // the context stays at interval 0 (set in createPigletContext) and Update()
  // paces the loop at frameUsec.
  bool SetVSyncMode(int) override { return true; }
  void Close() override { s_running=false; }
  void ContextFlip() override { if (s_display != EGL_NO_DISPLAY && s_surface != EGL_NO_SURFACE) eglSwapBuffers(s_display,s_surface); }
  void ContextMakeCurrent() override { if (s_context != EGL_NO_CONTEXT) eglMakeCurrent(s_display,s_surface,s_surface,s_context); }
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
  ps4Log("[lime-ps4] CreateApplication: start\n");
  uint32_t sys = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
  ps4Log("[lime-ps4] internal SYSTEM_SERVICE module: 0x%08x\n", sys);

  char dir[256];
  if (moduleDir(dir, sizeof(dir))) loadSystemModules(dir);
  if (!loadPigletModules()) {
    ps4Fatal("[lime-ps4] required Piglet modules unavailable; exiting\n");
  }

  // sceUserServiceInitialize takes an optional priority struct; 700 is the
  // default FIFO priority other PS4 homebrew passes (nullptr is not always
  // accepted). Failures are logged, not fatal: the app runs without a pad.
  struct UserServiceParams { int32_t priority; } userParams{700};
  int32_t padInit = scePadInit();
  int32_t userInit = padInit == 0 ? sceUserServiceInitialize(&userParams) : -1;
  int32_t userId = -1;
  if (userInit == 0 && sceUserServiceGetInitialUser(&userId) < 0) userId = -1;
  if (userId >= 0) s_pad = scePadOpen(userId, 0, 0, nullptr);
  ps4Log("[lime-ps4] pad init: scePadInit 0x%08x, sceUserServiceInitialize 0x%08x, user %d, handle %d\n",
         (uint32_t)padInit, (uint32_t)userInit, userId, s_pad);
  return new PS4Application();
}

Window *MakeWindow(Application *app,int w,int h,int flags,const char*) {
  if (!createPigletContext(w,h)) {
    ps4Fatal("[lime-ps4] Piglet/EGL initialization failed; exiting before any GL work\n");
  }
  int32_t splash = sceSystemServiceHideSplashScreen();
  ps4Log("[lime-ps4] sceSystemServiceHideSplashScreen: 0x%08x\n", (uint32_t)splash);
  return new PS4Window(app,w,h,flags);
}
}

// hxcpp's main returns -1 on an uncaught exception (and Lime's Exec returns 0
// on Options/quit); the C runtime then calls exit() -> _Exit() -> _exit().
// libc.a leaves `_exit` undefined, so the linker binds it to libkernel_sys,
// whose retail stub ends in syscall 0. Defining `_exit` in the executable
// interposes that import for libc.a and the hxcpp runtime alike, routing
// every exit path through the system service.
extern "C" _Noreturn void _exit(int status) {
  lime::ps4ExitCleanly(status);
}
