// language: C++, file: PS4Application.cpp, target: PS4 (OpenOrbis / SceVideoOut)
// Lime application/window backend on OpenOrbis without Piglet or EGL.
//
// OpenFL/Flixel draw through Lime's Cairo software path into a Cairo ARGB32
// image surface sized to the render resolution (default 1280x720, override
// with FUNKIN_PS4_RENDER=WxH). ContextFlip reads that surface, upscales it
// nearest-neighbor into a 1920x1080 direct-memory framebuffer registered with
// SceVideoOut and waits for the flip to land at VSYNC.
//
// Startup keeps the module load order from the working PS4 homebrew ports and
// logs every step through sceKernelDebugOutText. Any failure is fatal: log,
// flush and leave through sceSystemServiceLoadExec("exit") (never _exit, see
// ps4ExitCleanly).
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
#include <orbis/VideoOut.h>
#include <cairo.h>

#include <unistd.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace lime {

static constexpr int kOutputWidth = 1920;
static constexpr int kOutputHeight = 1080;
static constexpr int kFrameCount = 2;
static constexpr size_t kAlign = 0x200000; // 2 MiB, same as the OpenOrbis sample
static constexpr int kDefaultRenderWidth = 1280;
static constexpr int kDefaultRenderHeight = 720;
static constexpr uint64_t kStatsIntervalUs = 2000000; // log the average every 2 s

static int s_video = -1;
static OrbisKernelEqueue s_flipQueue = 0;
static void *s_videoMem = nullptr;
static off_t s_directMemOff = 0;
static size_t s_directMemSize = 0;
static char *s_frameBuffers[kFrameCount] = {nullptr, nullptr};
static OrbisVideoOutBufferAttribute s_attr{};
static int s_active = 0;
static int64_t s_frameId = 0;

static int s_renderWidth = kDefaultRenderWidth;
static int s_renderHeight = kDefaultRenderHeight;

static int s_pad = -1;
static uint32_t s_previousButtons = 0;
static bool s_running = true;

static uint64_t s_statStart = 0;
static uint64_t s_statFrames = 0;
static uint64_t s_statFrameUs = 0;
static uint64_t s_statRenderUs = 0;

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
// load first. Failures are logged and ignored: the ELF already pulls in what
// it links, this just fixes the load order.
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

// Render resolution comes from FUNKIN_PS4_RENDER="WxH" when set and valid,
// otherwise the window size the application asked for (project.xml, 1280x720),
// clamped to the 1920x1080 output. ContextFlip upscales with nearest-neighbor.
static void resolveRenderSize(int requestedW, int requestedH) {
  s_renderWidth = (requestedW >= 64 && requestedW <= kOutputWidth) ? requestedW : kDefaultRenderWidth;
  s_renderHeight = (requestedH >= 64 && requestedH <= kOutputHeight) ? requestedH : kDefaultRenderHeight;

  const char *env = getenv("FUNKIN_PS4_RENDER");
  if (!env || !env[0]) return;

  int w = 0, h = 0;
  char extra = 0;
  if (sscanf(env, "%dx%d%c", &w, &h, &extra) == 2 && w >= 64 && h >= 64 &&
      w <= kOutputWidth && h <= kOutputHeight) {
    s_renderWidth = w;
    s_renderHeight = h;
  } else {
    ps4Log("[lime-ps4] invalid FUNKIN_PS4_RENDER=\"%s\" (want WxH, 64..%d x 64..%d); keeping %dx%d\n",
           env, kOutputWidth, kOutputHeight, s_renderWidth, s_renderHeight);
  }
}

// Direct-memory double buffer registered with SceVideoOut, same sequence as
// the OpenOrbis graphics sample and ps4_native.cpp.
static bool createVideoOut() {
  s_video = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
  if (s_video < 0) {
    ps4Log("[lime-ps4] sceVideoOutOpen failed: 0x%08x\n", (uint32_t)s_video);
    return false;
  }

  int32_t rc = sceKernelCreateEqueue(&s_flipQueue, "fnf ps4 flip queue");
  if (rc < 0) {
    ps4Log("[lime-ps4] sceKernelCreateEqueue failed: 0x%08x\n", (uint32_t)rc);
    return false;
  }
  sceVideoOutAddFlipEvent(s_flipQueue, s_video, 0);

  const size_t frameBytes = (size_t)kOutputWidth * kOutputHeight * 4;
  s_directMemSize = (frameBytes * kFrameCount + kAlign - 1) & ~(kAlign - 1);

  rc = sceKernelAllocateDirectMemory(0, (off_t)sceKernelGetDirectMemorySize(), s_directMemSize,
                                     kAlign, 3, &s_directMemOff);
  if (rc < 0) {
    ps4Log("[lime-ps4] sceKernelAllocateDirectMemory(%u bytes) failed: 0x%08x\n",
           (unsigned)s_directMemSize, (uint32_t)rc);
    return false;
  }

  rc = sceKernelMapDirectMemory(&s_videoMem, s_directMemSize, 0x33, 0, s_directMemOff, kAlign);
  if (rc < 0) {
    ps4Log("[lime-ps4] sceKernelMapDirectMemory failed: 0x%08x\n", (uint32_t)rc);
    return false;
  }

  uintptr_t cursor = (uintptr_t)s_videoMem;
  for (int i = 0; i < kFrameCount; i++) {
    s_frameBuffers[i] = (char *)cursor;
    cursor += frameBytes;
  }

  sceVideoOutSetBufferAttribute(&s_attr, 0x80000000, 1, 0, kOutputWidth, kOutputHeight, kOutputWidth);

  rc = sceVideoOutRegisterBuffers(s_video, 0, (void **)s_frameBuffers, kFrameCount, &s_attr);
  if (rc != 0) {
    ps4Log("[lime-ps4] sceVideoOutRegisterBuffers failed: 0x%08x\n", (uint32_t)rc);
    return false;
  }

  sceVideoOutSetFlipRate(s_video, 0);
  s_active = 0;
  ps4Log("[lime-ps4] video out ready: handle %d, %dx%d, %d buffers, %u MiB direct\n",
         s_video, kOutputWidth, kOutputHeight, kFrameCount, (unsigned)(s_directMemSize >> 20));
  return true;
}

class PS4Application;
class PS4Window final : public Window {
public:
  PS4Window(Application *app, int width, int height, int flags) {
    currentApplication = app;
    this->flags = flags;
    w = width;
    h = height;
    id = 1;
  }

  int Alert(int, const char *, const char *, const char **, int) override { return 0; }
  bool SetVSyncMode(int) override { return true; }
  void Close() override { s_running = false; }

  void ContextFlip() override {
    if (s_video < 0 || s_frameBuffers[s_active] == nullptr || m_surface == nullptr) return;

    cairo_surface_t *surface = (cairo_surface_t *)m_surface;
    cairo_surface_flush(surface);

    const unsigned char *src = cairo_image_surface_get_data(surface);
    const int sw = cairo_image_surface_get_width(surface);
    const int sh = cairo_image_surface_get_height(surface);
    const int sstride = cairo_image_surface_get_stride(surface);
    if (src == nullptr || sw <= 0 || sh <= 0 || sstride <= 0) return;

    rebuildMaps(sw, sh);

    uint32_t *dst = (uint32_t *)s_frameBuffers[s_active];
    for (int y = 0; y < kOutputHeight; y++) {
      const uint32_t *srcRow = (const uint32_t *)(src + (size_t)m_srcY[y] * (size_t)sstride);
      uint32_t *dstRow = dst + (size_t)y * kOutputWidth;
      for (int x = 0; x < kOutputWidth; x++) {
        // Cairo ARGB32 is B,G,R,A premultiplied on little-endian, the same
        // byte order as the A8B8G8R8 VideoOut buffer; force the alpha byte
        // opaque so whatever Cairo left transparent shows as black.
        dstRow[x] = srcRow[m_srcX[x]] | 0xFF000000u;
      }
    }

    const int64_t frameId = s_frameId++;
    sceVideoOutSubmitFlip(s_video, s_active, ORBIS_VIDEO_OUT_FLIP_VSYNC, frameId);

    for (;;) {
      OrbisVideoOutFlipStatus status{};
      sceVideoOutGetFlipStatus(s_video, &status);
      if (status.flipArg == frameId) break;

      OrbisKernelEvent evt{};
      int count = 0;
      if (sceKernelWaitEqueue(s_flipQueue, &evt, 1, &count, nullptr) != 0) break;
    }

    s_active = (s_active + 1) % kFrameCount;
  }

  void ContextMakeCurrent() override {}

  void SetCairoSurface(void *surface) override {
    m_surface = surface;
    m_mappedWidth = -1;
    m_mappedHeight = -1;
    if (surface != nullptr) {
      cairo_surface_t *s = (cairo_surface_t *)surface;
      ps4Log("[lime-ps4] cairo surface %dx%d stride %d -> output %dx%d\n",
             cairo_image_surface_get_width(s), cairo_image_surface_get_height(s),
             cairo_image_surface_get_stride(s), kOutputWidth, kOutputHeight);
    }
  }

  void Focus() override {}
  void *GetHandle() override { return this; }
  void *GetContext() override { return m_surface; }
  int GetDisplay() override { return 0; }
  void GetDisplayMode(DisplayMode *m) override {
    m->width = w;
    m->height = h;
    m->refreshRate = 60;
  }
  int GetHeight() override { return h; }
  uint32_t GetID() override { return id; }
  bool GetMouseLock() override { return false; }
  float GetOpacity() override { return 1; }
  double GetScale() override { return 1; }
  bool GetTextInputEnabled() override { return false; }
  int GetWidth() override { return w; }
  int GetX() override { return 0; }
  int GetY() override { return 0; }
  void Move(int, int) override {}
  void ReadPixels(ImageBuffer *, Rectangle *) override {}
  void Resize(int width, int height) override {
    w = width;
    h = height;
    ps4Log("[lime-ps4] Resize(%d, %d): Cairo surface keeps its own size\n", width, height);
  }
  void SetMinimumSize(int, int) override {}
  void SetMaximumSize(int, int) override {}
  bool SetBorderless(bool) override { return true; }
  void SetCursor(SystemCursor) override {}
  void SetDisplayMode(DisplayMode *) override {}
  bool SetFullscreen(bool) override { return true; }
  void SetIcon(ImageBuffer *) override {}
  bool SetMaximized(bool) override { return false; }
  bool SetMinimized(bool) override { return false; }
  void SetMouseLock(bool) override {}
  void SetOpacity(float) override {}
  bool SetResizable(bool) override { return false; }
  void SetTextInputEnabled(bool) override {}
  void SetTextInputRect(Rectangle *) override {}
  const char *SetTitle(const char *) override { return "PS4"; }
  bool SetVisible(bool) override { return true; }
  bool SetAlwaysOnTop(bool) override { return false; }
  void WarpMouse(int, int) override {}

private:
  // Precompute dest->source column/row indices for the nearest-neighbor
  // upscale; rebuilt only when the Cairo surface dimensions change.
  void rebuildMaps(int sw, int sh) {
    if (sw == m_mappedWidth && sh == m_mappedHeight) return;
    for (int x = 0; x < kOutputWidth; x++) m_srcX[x] = (int)(((int64_t)x * sw) / kOutputWidth);
    for (int y = 0; y < kOutputHeight; y++) m_srcY[y] = (int)(((int64_t)y * sh) / kOutputHeight);
    m_mappedWidth = sw;
    m_mappedHeight = sh;
  }

  int w, h;
  uint32_t id;
  void *m_surface = nullptr;
  int m_mappedWidth = -1;
  int m_mappedHeight = -1;
  int m_srcX[kOutputWidth];
  int m_srcY[kOutputHeight];
};

class PS4Application final : public Application {
public:
  int Exec() override {
    Init();
    while (Update()) {}
    return 0;
  }
  void Init() override {}
  int Quit() override {
    s_running = false;
    return 0;
  }
  void SetFrameRate(double fps) override { frameUsec = fps > 0 ? (uint64_t)(1000000.0 / fps) : 16667; }

  bool Update() override {
    const uint64_t start = sceKernelGetProcessTime();

    ApplicationEvent app{};
    app.type = UPDATE;
    app.deltaTime = frameUsec / 1000000.0;
    ApplicationEvent::Dispatch(&app);
    pollPad();

    const uint64_t renderStart = sceKernelGetProcessTime();
    RenderEvent render{};
    render.type = RENDER;
    RenderEvent::Dispatch(&render);
    const uint64_t renderEnd = sceKernelGetProcessTime();

    const uint64_t elapsed = renderEnd - start;
    accumulateStats(elapsed, renderEnd - renderStart, renderEnd);

    if (elapsed < frameUsec) sceKernelUsleep((unsigned int)(frameUsec - elapsed));
    return s_running;
  }

  void pollPad() {
    if (s_pad < 0) return;
    OrbisPadData data{};
    if (scePadReadState(s_pad, &data) < 0) return;
    const uint32_t now = data.buttons;
    const uint32_t mask[] = {ORBIS_PAD_BUTTON_LEFT, ORBIS_PAD_BUTTON_RIGHT, ORBIS_PAD_BUTTON_UP,
                             ORBIS_PAD_BUTTON_DOWN, ORBIS_PAD_BUTTON_CROSS, ORBIS_PAD_BUTTON_CIRCLE};
    const int code[] = {37, 39, 38, 40, 0x0d, 0x1b};
    for (int i = 0; i < 6; i++) {
      if ((now ^ s_previousButtons) & mask[i]) {
        KeyEvent e{};
        e.keyCode = code[i];
        e.type = (now & mask[i]) ? KEY_DOWN : KEY_UP;
        e.windowID = 1;
        e.timestamp = sceKernelGetProcessTime() / 1000.0;
        KeyEvent::Dispatch(&e);
      }
    }
    s_previousButtons = now;
    if (now & ORBIS_PAD_BUTTON_OPTIONS) s_running = false;
  }

private:
  void accumulateStats(uint64_t frameUs, uint64_t renderUs, uint64_t now) {
    if (s_statStart == 0) s_statStart = now;
    s_statFrames++;
    s_statFrameUs += frameUs;
    s_statRenderUs += renderUs;
    const uint64_t span = now - s_statStart;
    if (span < kStatsIntervalUs) return;

    const unsigned long long frames = (unsigned long long)s_statFrames;
    const unsigned long long frameX100 = (unsigned long long)((s_statFrameUs * 100ULL) / (frames * 1000ULL));
    const unsigned long long renderX100 = (unsigned long long)((s_statRenderUs * 100ULL) / (frames * 1000ULL));
    const unsigned long long fpsX10 = (unsigned long long)((frames * 10000000ULL) / (span ? span : 1ULL));
    ps4Log("[lime-ps4] frame avg %llu.%02llu ms (render %llu.%02llu ms), %llu.%llu fps over %llu frames\n",
           frameX100 / 100ULL, frameX100 % 100ULL, renderX100 / 100ULL, renderX100 % 100ULL,
           fpsX10 / 10ULL, fpsX10 % 10ULL, frames);

    s_statStart = now;
    s_statFrames = 0;
    s_statFrameUs = 0;
    s_statRenderUs = 0;
  }

  uint64_t frameUsec = 16667;
};

Application *CreateApplication() {
  ps4Log("[lime-ps4] CreateApplication: start\n");
  uint32_t sys = sceSysmoduleLoadModuleInternal(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE);
  ps4Log("[lime-ps4] internal SYSTEM_SERVICE module: 0x%08x\n", sys);

  char dir[256];
  if (moduleDir(dir, sizeof(dir))) loadSystemModules(dir);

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

Window *MakeWindow(Application *app, int w, int h, int flags, const char *) {
  resolveRenderSize(w, h);
  ps4Log("[lime-ps4] render resolution %dx%d (output %dx%d)\n", s_renderWidth, s_renderHeight,
         kOutputWidth, kOutputHeight);

  if (!createVideoOut()) {
    ps4Fatal("[lime-ps4] SceVideoOut initialization failed; exiting before any render work\n");
  }

  int32_t splash = sceSystemServiceHideSplashScreen();
  ps4Log("[lime-ps4] sceSystemServiceHideSplashScreen: 0x%08x\n", (uint32_t)splash);
  return new PS4Window(app, s_renderWidth, s_renderHeight, flags);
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
