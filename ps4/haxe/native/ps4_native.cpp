// Native PS4 bindings for the Haxe demo.
//
// Rendering is a trimmed-down version of the OpenOrbis "graphics" sample:
// direct-memory framebuffers registered with SceVideoOut. Input uses ScePad.
// The Haxe side calls these plain C functions through hxcpp externs.

#include "ps4_native.h"

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <ctime>

#include <orbis/libkernel.h>
#include <orbis/VideoOut.h>
#include <orbis/Pad.h>
#include <orbis/UserService.h>

namespace {

constexpr int kFrameWidth  = 1920;
constexpr int kFrameHeight = 1080;
constexpr int kFrameDepth  = 4;
constexpr int kFrameCount  = 2;
constexpr size_t kAlign    = 0x200000; // 2 MiB, same as the OpenOrbis sample

int      g_video = -1;
int      g_pad = -1;
int      g_active = 0;
int      g_buttons = 0;
int      g_prevButtons = 0;

void    *g_videoMem = nullptr;
uintptr_t g_videoMemSP = 0;
off_t    g_directMemOff = 0;
size_t   g_directMemSize = 0;

char    *g_frameBuffers[kFrameCount] = { nullptr, nullptr };
OrbisKernelEqueue g_flipQueue = 0;
OrbisVideoOutBufferAttribute g_attr;

inline uint32_t encode(int r, int g, int b) {
  return 0x80000000u | ((uint32_t)(r & 0xff) << 16) |
         ((uint32_t)(g & 0xff) << 8) | (uint32_t)(b & 0xff);
}

} // namespace

extern "C" {

bool ps4_init(void) {
  g_video = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
  if (g_video < 0) {
    printf("[ps4] sceVideoOutOpen failed: %d\n", g_video);
    return false;
  }

  if (sceKernelCreateEqueue(&g_flipQueue, "fnf ps4 flip queue") < 0) {
    printf("[ps4] sceKernelCreateEqueue failed\n");
    return false;
  }
  if (sceVideoOutAddFlipEvent(g_flipQueue, g_video, 0) < 0) {
    // Without the flip event ps4_present would poll blind; fail early.
    printf("[ps4] sceVideoOutAddFlipEvent failed\n");
    return false;
  }

  const size_t frameBytes = (size_t)kFrameWidth * kFrameHeight * kFrameDepth;
  g_directMemSize = (frameBytes * kFrameCount + kAlign - 1) & ~(kAlign - 1);

  const size_t directTotal = sceKernelGetDirectMemorySize();
  if (directTotal == 0 || directTotal < g_directMemSize) {
    printf("[ps4] direct memory too small: need %zu, have %zu\n",
           g_directMemSize, directTotal);
    return false;
  }

  if (sceKernelAllocateDirectMemory(0, (off_t)directTotal,
                                    g_directMemSize, kAlign, 3,
                                    &g_directMemOff) < 0) {
    printf("[ps4] sceKernelAllocateDirectMemory failed\n");
    return false;
  }

  if (sceKernelMapDirectMemory(&g_videoMem, g_directMemSize, 0x33, 0,
                               g_directMemOff, kAlign) < 0 ||
      g_videoMem == nullptr) {
    printf("[ps4] sceKernelMapDirectMemory failed\n");
    return false;
  }

  g_videoMemSP = (uintptr_t)g_videoMem;
  for (int i = 0; i < kFrameCount; i++) {
    g_frameBuffers[i] = (char *)g_videoMemSP;
    g_videoMemSP += frameBytes;
  }

  sceVideoOutSetBufferAttribute(&g_attr, 0x80000000, 1, 0,
                                kFrameWidth, kFrameHeight, kFrameWidth);

  if (sceVideoOutRegisterBuffers(g_video, 0, (void **)g_frameBuffers,
                                 kFrameCount, &g_attr) != 0) {
    printf("[ps4] sceVideoOutRegisterBuffers failed\n");
    return false;
  }

  if (sceVideoOutSetFlipRate(g_video, 0) < 0) {
    printf("[ps4] sceVideoOutSetFlipRate failed (continuing)\n");
  }
  g_active = 0;

  // Pad is optional: the demo still renders if no controller is connected.
  if (scePadInit() == 0) {
    OrbisUserServiceInitializeParams param{};
    param.priority = ORBIS_KERNEL_PRIO_FIFO_LOWEST;
    if (sceUserServiceInitialize(&param) == 0) {
      int userId = -1;
      if (sceUserServiceGetInitialUser(&userId) == 0 && userId >= 0) {
        g_pad = scePadOpen(userId, 0, 0, nullptr);
      }
    }
  }
  printf("[ps4] init done (video=%d pad=%d)\n", g_video, g_pad);
  return true;
}

void ps4_shutdown(void) {
  if (g_pad >= 0) {
    scePadClose(g_pad);
    g_pad = -1;
  }
  if (g_video >= 0) {
    sceVideoOutUnregisterBuffers(g_video, 0);
    sceVideoOutClose(g_video);
    g_video = -1;
  }
  if (g_flipQueue != 0) {
    sceKernelDeleteEqueue(g_flipQueue);
    g_flipQueue = 0;
  }
  g_frameBuffers[0] = nullptr;
  g_frameBuffers[1] = nullptr;
}

void ps4_clear(int r, int g, int b) {
  if (g_video < 0 || g_active < 0 || g_active >= kFrameCount ||
      g_frameBuffers[g_active] == nullptr) {
    return;
  }
  uint32_t *pixels = (uint32_t *)g_frameBuffers[g_active];
  const uint32_t color = encode(r, g, b);
  const int count = kFrameWidth * kFrameHeight;
  for (int i = 0; i < count; i++) pixels[i] = color;
}

void ps4_draw_rect(int x, int y, int w, int h, int r, int g, int b) {
  if (g_video < 0 || w <= 0 || h <= 0 || g_active < 0 ||
      g_active >= kFrameCount || g_frameBuffers[g_active] == nullptr) {
    return;
  }

  int x0 = x < 0 ? 0 : x;
  int y0 = y < 0 ? 0 : y;
  int x1 = x + w;
  int y1 = y + h;
  if (x1 > kFrameWidth)  x1 = kFrameWidth;
  if (y1 > kFrameHeight) y1 = kFrameHeight;

  uint32_t *pixels = (uint32_t *)g_frameBuffers[g_active];
  const uint32_t color = encode(r, g, b);

  for (int yy = y0; yy < y1; yy++) {
    uint32_t *row = pixels + (size_t)yy * kFrameWidth;
    for (int xx = x0; xx < x1; xx++) row[xx] = color;
  }
}

void ps4_present(int frame_id) {
  if (g_video < 0 || g_active < 0 || g_active >= kFrameCount ||
      g_frameBuffers[g_active] == nullptr) {
    return;
  }

  if (sceVideoOutSubmitFlip(g_video, g_active, ORBIS_VIDEO_OUT_FLIP_VSYNC,
                            frame_id) < 0) {
    printf("[ps4] sceVideoOutSubmitFlip failed (frame %d)\n", frame_id);
    return;
  }

  // Bounded wait: 32 polls of 16 ms, then give up and advance the buffer so a
  // stuck flip does not freeze the demo.
  OrbisKernelUseconds timeout = 16000;
  for (int attempt = 0; attempt < 32; attempt++) {
    OrbisVideoOutFlipStatus status{};
    if (sceVideoOutGetFlipStatus(g_video, &status) < 0) break;
    if (status.flipArg == frame_id) break;

    OrbisKernelEvent evt{};
    int count = 0;
    if (sceKernelWaitEqueue(g_flipQueue, &evt, 1, &count, &timeout) != 0) {
      // Timeout is expected when the flip is still pending; keep polling.
    }
  }

  g_active = (g_active + 1) % kFrameCount;
}

void ps4_pad_update(void) {
  g_prevButtons = g_buttons;
  if (g_pad < 0) {
    g_buttons = 0;
    return;
  }

  OrbisPadData data{};
  if (scePadReadState(g_pad, &data) == 0) {
    g_buttons = (int)data.buttons;
  } else {
    g_buttons = 0;
  }
}

bool ps4_pad_cross_pressed(void) {
  return (g_buttons & ORBIS_PAD_BUTTON_CROSS) &&
         !(g_prevButtons & ORBIS_PAD_BUTTON_CROSS);
}

bool ps4_pad_options_pressed(void) {
  return (g_buttons & ORBIS_PAD_BUTTON_OPTIONS) &&
         !(g_prevButtons & ORBIS_PAD_BUTTON_OPTIONS);
}

void ps4_sleep_ms(int ms) {
  sceKernelUsleep((unsigned int)ms * 1000u);
}

// ---------------------------------------------------------------------------
// libc compatibility for the hxcpp runtime.
// ---------------------------------------------------------------------------

struct tm *localtime_r(const time_t *t, struct tm *out) {
  struct tm *r = localtime(t);
  if (!r) return nullptr;
  *out = *r;
  return out;
}

struct tm *gmtime_r(const time_t *t, struct tm *out) {
  struct tm *r = gmtime(t);
  if (!r) return nullptr;
  *out = *r;
  return out;
}

// libc++abi calls this for thread_local destructors. OpenOrbis libc does not
// provide it; hxcpp's thread_local holder can safely skip destruction here.
int __cxa_thread_atexit_impl(void (*dtor)(void *), void *obj, void *dso_symbol) {
  (void)dtor;
  (void)obj;
  (void)dso_symbol;
  return 0;
}

} // extern "C"
