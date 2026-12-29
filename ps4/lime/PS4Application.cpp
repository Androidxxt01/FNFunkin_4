// language: C++, file: PS4Application.cpp, target: PS4 (OpenOrbis / Piglet GLES2 + Cairo fallback)
// Lime application/window backend on OpenOrbis supporting two modes in one PKG:
//   1. Hardware GPU rendering via Piglet (EGL 1.4 + OpenGL ES 2.0) + Shacc
//      (libSceShaccVSH.sprx) runtime GLSL compiler when the matched pair is
//      available in /app0/sce_module, /data/self/system/common/lib, or the
//      system sandbox common/lib directory.
//   2. Automatic fallback to Lime's Cairo software renderer into a Cairo ARGB32
//      image surface presented through SceVideoOut when Shacc/Piglet are not
//      available, Piglet init fails, or /data/funkin/force_cairo exists.
//
// Startup keeps the module load order from the working PS4 homebrew ports and
// logs every step through sceKernelDebugOutText. A crash handler is installed
// from an ELF constructor so faults during static initialization are caught
// too: signal, fault address, registers and the last milestone are written to
// klog, then the shell is asked to close the app by its own app id through
// sceSystemServiceKillApp (never libkernel_sys _exit, see ps4ExitCleanly;
// LoadExec("exit") stays as the fallback).
#include <app/Application.h>
#include <events/ApplicationEvent.h>
#include <events/GamepadEvent.h>
#include <events/KeyEvent.h>
#include <events/RenderEvent.h>
#include <events/WindowEvent.h>
#include <system/DisplayMode.h>
#include <ui/Window.h>

#include <orbis/libkernel.h>
#include <orbis/Sysmodule.h>
#include <orbis/SystemService.h>
#include <orbis/UserService.h>
#include <orbis/Pad.h>
#include <orbis/VideoOut.h>
#include <orbis/Pigletv2VSH.h>
#include <orbis/_types/save_data.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <cairo.h>

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace lime {

// Declared here instead of including OpenGLBindings.h: that header pulls in
// glad's gles2.h, whose PFN* typedefs collide with OpenOrbis <GLES2/gl2ext.h>
// pulled in by <orbis/Pigletv2VSH.h>.
class OpenGLBindings {
public:
  static bool Init();
};

bool PS4IsInBackground();
const char *PS4GetStorageDirectory();
void PS4SyncSaveData();

static constexpr int kOutputWidth = 1280;
static constexpr int kOutputHeight = 720;
static constexpr int kFrameCount = 2;
static constexpr size_t kAlign = 0x200000; // 2 MiB, same as the OpenOrbis sample
static constexpr int kDefaultRenderWidth = 640;
static constexpr int kDefaultRenderHeight = 360;
static constexpr int kMaxPigletWidth = 1920;
static constexpr int kMaxPigletHeight = 1080;
static const char *const kBundledPigletDir = "/app0/sce_module";
static const char *const kUserPigletDir = "/data/self/system/common/lib";
static const char *const kForceCairoMarker = "/data/funkin/force_cairo";
static const char *const kSaveDirName = "FNFDATA01";
static constexpr uint64_t kSaveBlocks = 256; // 256 * 32 KiB = 8 MiB (>= MIN2 96)
static constexpr uint64_t kStatsIntervalUs = 2000000;   // average every 2 s
static constexpr uint64_t kHeartbeatIntervalUs = 1000000; // milestone every 1 s
static constexpr uint64_t kFlipTimeoutUs = 5000000;     // give up waiting for a flip after 5 s
static constexpr int kMilestoneSize = 192;
static constexpr size_t kAltStackSize = 64 * 1024;
static constexpr uint64_t kEbootBase = 0x400000ull;   // eboot PT_LOAD start
static constexpr uint64_t kEbootEnd = 0x161c000ull;   // end of the eboot image
static constexpr int kStackScanWords = 24;

static bool s_pigletModulesReady = false;
static bool s_usePiglet = false;
static int32_t s_piglet = -1;
static int32_t s_shacc = -1;
static int32_t s_precompiled = -1;
static EGLDisplay s_display = EGL_NO_DISPLAY;
static EGLSurface s_surface = EGL_NO_SURFACE;
static EGLContext s_context = EGL_NO_CONTEXT;
static OrbisPglWindow s_nativeWindow{};

typedef int32_t (*FnSaveDataInit3)(int32_t);
typedef int32_t (*FnSaveDataMount2)(const OrbisSaveDataMount2 *, OrbisSaveDataMountResult *);
typedef int32_t (*FnSaveDataUmount)(const OrbisSaveDataMountPoint *);
typedef int32_t (*FnSaveDataTerminate)(void);

static int32_t s_saveDataModule = -1;
static int32_t s_saveUserId = -1;
static FnSaveDataInit3 s_fnSaveDataInit3 = nullptr;
static FnSaveDataMount2 s_fnSaveDataMount2 = nullptr;
static FnSaveDataUmount s_fnSaveDataUmount = nullptr;
static FnSaveDataTerminate s_fnSaveDataTerminate = nullptr;
static bool s_saveMounted = false;
static OrbisSaveDataMountPoint s_saveMountPoint{};
// 3 levels beneath the persistent root so FlxSharedObject's
// Path.normalize('$directory/../../../$localPath') lands inside the mounted
// save root instead of escaping to the ephemeral per-launch sandbox root.
static char s_storageDir[256] = "/data/funkin/storage/FunkinCrew/Funkin/";

int32_t PS4GetPigletModuleHandle() {
  return s_piglet;
}

static int s_video = -1;
static OrbisKernelEqueue s_flipQueue = 0;
static void *s_videoMem = nullptr;
static off_t s_directMemOff = 0;
static size_t s_directMemSize = 0;
static char *s_frameBuffers[kFrameCount] = {nullptr, nullptr};
static OrbisVideoOutBufferAttribute s_attr{};
static int s_active = 0;
static int64_t s_frameId = 0;
static int64_t s_pendingFlipId = -1;

static int s_renderWidth = kDefaultRenderWidth;
static int s_renderHeight = kDefaultRenderHeight;

static int s_pad = -1;
static uint32_t s_previousButtons = 0;
static bool s_gamepadConnected = false;
static double s_previousAxes[6] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
static bool s_running = true;
static bool s_inBackground = false;

static uint64_t s_statStart = 0;
static uint64_t s_statFrames = 0;
static uint64_t s_statFrameUs = 0;
static uint64_t s_statRenderUs = 0;

static uint64_t s_totalFrames = 0;
static uint64_t s_lastHeartbeatUs = 0;

static bool s_firstFrameLogged = false;
static bool s_firstRenderStartLogged = false;
static bool s_firstRenderEndLogged = false;
static bool s_badSurfaceLogged = false;

// Last milestone, kept in two buffers so the signal handler always reads a
// complete string even if the fault interrupts ps4Milestone() mid-copy.
static char s_milestone[2][kMilestoneSize] = {
    "boot: before CreateApplication",
    "boot: before CreateApplication",
};
static uint32_t s_milestoneActive = 0;

// The PS4 kernel is FreeBSD, but OpenOrbis' <bits/signal.h> carries Linux
// signal numbers and SA_* flags. Install the handlers with the values the
// kernel actually reads: SA_SIGINFO=4 is SA_RESETHAND on FreeBSD, so the old
// handler was called old-style with garbage in info/context.
static constexpr int kFreeBsdSigIll = 4;
static constexpr int kFreeBsdSigAbrt = 6;
static constexpr int kFreeBsdSigFpe = 8;
static constexpr int kFreeBsdSigBus = 10;
static constexpr int kFreeBsdSigSegv = 11;
static constexpr int kFreeBsdSigSys = 12;
static constexpr int kFreeBsdSigPipe = 13;
static constexpr int kFreeBsdSaOnStack = 0x0001;
static constexpr int kFreeBsdSaSigInfo = 0x0040;

static const int kHandledSignals[] = {kFreeBsdSigSegv, kFreeBsdSigSys, kFreeBsdSigBus,
                                      kFreeBsdSigIll,  kFreeBsdSigAbrt, kFreeBsdSigFpe};
static const char *const kHandledSignalNames[] = {"SIGSEGV", "SIGSYS", "SIGBUS",
                                                 "SIGILL",  "SIGABRT", "SIGFPE"};
static constexpr size_t kHandledSignalCount = sizeof(kHandledSignals) / sizeof(kHandledSignals[0]);

// FreeBSD 9 amd64 structures delivered by the PS4 kernel. OpenOrbis'
// <ucontext.h> describes a Linux ucontext_t (gregs[23]), so the handler reads
// the kernel's structures through these local definitions instead.
struct FreeBsdStack {
  void *ss_sp;
  size_t ss_size;
  int32_t ss_flags;
};

struct FreeBsdSigSet {
  uint32_t __bits[4];
};

struct FreeBsdSigInfo {
  int32_t si_signo;
  int32_t si_errno;
  int32_t si_code;
  int32_t si_pid;
  uint32_t si_uid;
  int32_t si_status;
  void *si_addr;
};

struct FreeBsdSigAction {
  union {
    void (*handler)(int);
    void (*sigaction_fn)(int, void *, void *);
  } un;
  int32_t sa_flags;
  FreeBsdSigSet sa_mask;
};

struct FreeBsdMContext {
  uint64_t mc_onstack;
  uint64_t mc_rdi;
  uint64_t mc_rsi;
  uint64_t mc_rdx;
  uint64_t mc_rcx;
  uint64_t mc_r8;
  uint64_t mc_r9;
  uint64_t mc_rax;
  uint64_t mc_rbx;
  uint64_t mc_rbp;
  uint64_t mc_r10;
  uint64_t mc_r11;
  uint64_t mc_r12;
  uint64_t mc_r13;
  uint64_t mc_r14;
  uint64_t mc_r15;
  uint32_t mc_trapno;
  uint16_t mc_fs;
  uint16_t mc_gs;
  uint64_t mc_addr;
  uint32_t mc_flags;
  uint16_t mc_es;
  uint16_t mc_ds;
  uint64_t mc_err;
  uint64_t mc_rip;
  uint64_t mc_cs;
  uint64_t mc_rflags;
  uint64_t mc_rsp;
  uint64_t mc_ss;
};

struct FreeBsdUContext {
  FreeBsdSigSet uc_sigmask;
  FreeBsdMContext uc_mcontext;
  void *uc_link;
  FreeBsdStack uc_stack;
  int32_t uc_flags;
  int32_t __spare__[4];
};

static_assert(offsetof(FreeBsdStack, ss_size) == 0x08, "FreeBSD stack_t ss_size layout");
static_assert(offsetof(FreeBsdStack, ss_flags) == 0x10, "FreeBSD stack_t ss_flags layout");
static_assert(offsetof(FreeBsdSigInfo, si_code) == 0x08, "FreeBSD siginfo_t si_code layout");
static_assert(offsetof(FreeBsdSigInfo, si_addr) == 0x18, "FreeBSD siginfo_t si_addr layout");
static_assert(offsetof(FreeBsdSigAction, sa_flags) == 0x08, "FreeBSD sigaction sa_flags layout");
static_assert(offsetof(FreeBsdSigAction, sa_mask) == 0x0c, "FreeBSD sigaction sa_mask layout");
static_assert(sizeof(FreeBsdSigAction) == 0x20, "FreeBSD sigaction size");
static_assert(offsetof(FreeBsdMContext, mc_rip) == 0xa0, "FreeBSD mcontext_t mc_rip layout");
static_assert(offsetof(FreeBsdMContext, mc_rsp) == 0xb8, "FreeBSD mcontext_t mc_rsp layout");
static_assert(offsetof(FreeBsdUContext, uc_mcontext) == 0x10, "FreeBSD ucontext_t uc_mcontext layout");
static_assert(offsetof(FreeBsdUContext, uc_mcontext) + offsetof(FreeBsdMContext, mc_rip) == 0xb0,
              "FreeBSD ucontext_t mc_rip layout");
static_assert(offsetof(FreeBsdUContext, uc_mcontext) + offsetof(FreeBsdMContext, mc_rsp) == 0xc8,
              "FreeBSD ucontext_t mc_rsp layout");

static bool s_handlersInstalled = false;
static int32_t s_altStackRc = 0;
static int s_altStackErrno = 0;
static int s_altStackFirstErrno = 0;
static const char *s_altStackLayout = "none";
static bool s_useAltStack = false;
static int s_sigPipeRc = 0;
static int s_sigPipeErrno = 0;
static uint32_t s_sigActionFailedMask = 0;
static int s_sigActionErrno[kHandledSignalCount] = {0};
static uint8_t s_altStack[kAltStackSize] __attribute__((aligned(16)));
static volatile sig_atomic_t s_inSignalHandler = 0;

static void ps4Log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ps4Milestone(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ps4InstallSignalHandlers(bool quiet);

// Writes to the kernel debug sink (klog) only. Nothing goes to stdout or
// stderr: the PS4 sandbox has no reader on fd 1/2, so a write there fails with
// EPIPE and raised SIGPIPE, which killed the app right after the Cairo surface
// was created. SIGPIPE is also ignored in ps4InstallSignalHandlers, and the
// stdio entry points at the end of this file redirect Haxe/hxcpp output here.
static void ps4Log(const char *fmt, ...) {
  char line[512];
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  if (len <= 0) return;
  sceKernelDebugOutText(0, line);
}

// Records the last completed initialization/loop step. The signal handler
// prints it even when the fault happens in code that has no other context.
static void ps4Milestone(const char *fmt, ...) {
  char text[kMilestoneSize];
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(text, sizeof(text), fmt, args);
  va_end(args);
  if (len <= 0) return;

  size_t length = 0;
  while (length + 1 < sizeof(text) && text[length] != '\0') length++;

  uint32_t active = __atomic_load_n(&s_milestoneActive, __ATOMIC_RELAXED);
  uint32_t next = active ^ 1u;
  memcpy(s_milestone[next], text, length + 1);
  __atomic_store_n(&s_milestoneActive, next, __ATOMIC_RELEASE);

  ps4Log("[lime-ps4] milestone: %s\n", text);
}

// Called from ExternalInterface.cpp (Lime's image loader) so asset decoding
// during Haxe-side startup shows up in the same last-milestone slot the
// crash handler dumps.
void PS4Milestone(const char *text) {
  if (text == nullptr || text[0] == '\0') return;
  ps4Milestone("%s", text);
}

// Async-signal-safe string helpers: no stdio, no allocation. The buffers live
// on the dedicated signal stack (64 KiB), so a stack overflow still has room.
static void sigAppend(char **cursor, char *end, const char *text) {
  if (text == nullptr) text = "(null)";
  while (*text != '\0' && *cursor < end) *(*cursor)++ = *text++;
}

static void sigAppendU64(char **cursor, char *end, uint64_t value) {
  char digits[20];
  int count = 0;
  do {
    digits[count++] = (char)('0' + (value % 10u));
    value /= 10u;
  } while (value != 0 && count < (int)sizeof(digits));
  while (count > 0 && *cursor < end) *(*cursor)++ = digits[--count];
}

static void sigAppendHex(char **cursor, char *end, uint64_t value) {
  char digits[16];
  int count = 0;
  do {
    const int digit = (int)(value & 0xfu);
    digits[count++] = (char)(digit < 10 ? ('0' + digit) : ('a' + digit - 10));
    value >>= 4;
  } while (value != 0 && count < (int)sizeof(digits));
  while (count > 0 && *cursor < end) *(*cursor)++ = digits[--count];
}

static void sigAppendReg(char **cursor, char *end, const char *name, uint64_t value) {
  sigAppend(cursor, end, name);
  sigAppend(cursor, end, "=0x");
  sigAppendHex(cursor, end, value);
  sigAppend(cursor, end, " ");
}

// Rejects the small integers and non-canonical addresses that arrive when the
// kernel calls a handler without SA_SIGINFO, before any kernel structure is
// dereferenced. Alignment is the alignment of the structure about to be read.
static bool ps4SignalPointerValid(const void *ptr, size_t alignment) {
  const uintptr_t address = reinterpret_cast<uintptr_t>(ptr);
  if (address < 0x10000u) return false;
  if (address >= 0x0000800000000000ull) return false;
  if ((address & (alignment - 1u)) != 0) return false;
  return true;
}

static const char *signalName(int sig) {
  for (size_t i = 0; i < kHandledSignalCount; i++) {
    if (kHandledSignals[i] == sig) return kHandledSignalNames[i];
  }
  return "SIGUNKNOWN";
}

struct Ps4ExitRequest {
  int32_t bigAppId;
  int32_t miniAppId;
  int32_t appId;
  int32_t killRc;
  int32_t loadExecRc;
  bool usedLoadExec;
};

// Asks the shell to unload this app by its own app id. sceSystemServiceKillApp
// is the normal close path (the shell terminates the title; no bogus program
// is spawned). LoadExec("exit") stays only as a fallback for when the kill is
// refused: the shell then logs "Exit spawn failed : 0x80aa001a ELF path=exit"
// while it still unloads the app. Both requests are asynchronous, so callers
// park after this and wait for the shell.
static Ps4ExitRequest ps4RequestAppExit() {
  Ps4ExitRequest result{-1, -1, -1, -1, 0, false};
  result.bigAppId = sceSystemServiceGetAppIdOfBigApp();
  result.miniAppId = sceSystemServiceGetAppIdOfMiniApp();
  result.appId = result.bigAppId > 0 ? result.bigAppId : result.miniAppId;
  if (result.appId > 0) {
    result.killRc = sceSystemServiceKillApp((uint32_t)result.appId, -1, 0, 0);
    if (result.killRc >= 0) return result;
  }
  result.usedLoadExec = true;
  result.loadExecRc = sceSystemServiceLoadExec("exit", nullptr);
  return result;
}

// Signal context: SIGSEGV/SIGBUS/SIGILL/SIGSYS/SIGABRT/SIGFPE. Writes one
// self-contained block (header, GP registers, last milestone, exit path) and
// hands the shutdown to the shell. Never returns.
static void ps4SignalHandler(int sig, void *info, void *context) {
  if (__atomic_exchange_n(&s_inSignalHandler, 1, __ATOMIC_ACQ_REL) != 0) {
    // A fault inside the handler: park instead of looping through the same
    // corrupt state forever.
    for (;;) sceKernelUsleep(1000000u);
  }

  char line[1536];
  char *p = line;
  char *end = line + sizeof(line) - 1;

  uint32_t active = __atomic_load_n(&s_milestoneActive, __ATOMIC_ACQUIRE);
  const char *milestone = s_milestone[active & 1u];

  const bool infoValid = ps4SignalPointerValid(info, alignof(FreeBsdSigInfo));
  const bool contextValid = ps4SignalPointerValid(context, alignof(FreeBsdUContext));

  // Emit the header before touching info/context: if the kernel called the
  // handler old-style or a pointer is bad, the log still shows the SIGNAL.
  sigAppend(&p, end, "[lime-ps4] SIGNAL ");
  sigAppend(&p, end, signalName(sig));
  sigAppend(&p, end, " (");
  sigAppendU64(&p, end, (uint64_t)(uint32_t)sig);
  sigAppend(&p, end, ") info=0x");
  sigAppendHex(&p, end, (uint64_t)(uintptr_t)info);
  if (!infoValid) sigAppend(&p, end, " rejected");
  sigAppend(&p, end, " context=0x");
  sigAppendHex(&p, end, (uint64_t)(uintptr_t)context);
  if (!contextValid) sigAppend(&p, end, " rejected");
  sigAppend(&p, end, "\n");
  *p = '\0';
  sceKernelDebugOutText(0, line);

  if (infoValid) {
    const FreeBsdSigInfo *si = reinterpret_cast<const FreeBsdSigInfo *>(info);
    p = line;
    end = line + sizeof(line) - 1;
    sigAppend(&p, end, "[lime-ps4] SIGNAL info: signo=");
    sigAppendU64(&p, end, (uint64_t)(uint32_t)si->si_signo);
    sigAppend(&p, end, " code=");
    if (si->si_code < 0) {
      sigAppend(&p, end, "-");
      sigAppendU64(&p, end, (uint64_t)(-(int64_t)si->si_code));
    } else {
      sigAppendU64(&p, end, (uint64_t)si->si_code);
    }
    sigAppend(&p, end, " addr=0x");
    sigAppendHex(&p, end, (uint64_t)(uintptr_t)si->si_addr);
    sigAppend(&p, end, " errno=");
    sigAppendU64(&p, end, (uint64_t)(uint32_t)si->si_errno);
    sigAppend(&p, end, " pid=");
    sigAppendU64(&p, end, (uint64_t)(uint32_t)si->si_pid);
    sigAppend(&p, end, " uid=");
    sigAppendU64(&p, end, (uint64_t)si->si_uid);
    sigAppend(&p, end, " status=");
    sigAppendU64(&p, end, (uint64_t)(uint32_t)si->si_status);
    sigAppend(&p, end, "\n");
    *p = '\0';
    sceKernelDebugOutText(0, line);
  } else {
    sceKernelDebugOutText(0, "[lime-ps4] SIGNAL info: pointer rejected, not read\n");
  }

  uint64_t r8 = 0, r9 = 0, r10 = 0, r11 = 0, r12 = 0, r13 = 0, r14 = 0, r15 = 0;
  uint64_t rdi = 0, rsi = 0, rbp = 0, rbx = 0, rdx = 0, rax = 0, rcx = 0, rsp = 0;
  uint64_t rip = 0, eflags = 0, err = 0, trapno = 0, faultAddr = 0;

  if (contextValid) {
    const FreeBsdUContext *uc = reinterpret_cast<const FreeBsdUContext *>(context);
    const FreeBsdMContext *mc = &uc->uc_mcontext;
    r8 = mc->mc_r8;
    r9 = mc->mc_r9;
    r10 = mc->mc_r10;
    r11 = mc->mc_r11;
    r12 = mc->mc_r12;
    r13 = mc->mc_r13;
    r14 = mc->mc_r14;
    r15 = mc->mc_r15;
    rdi = mc->mc_rdi;
    rsi = mc->mc_rsi;
    rbp = mc->mc_rbp;
    rbx = mc->mc_rbx;
    rdx = mc->mc_rdx;
    rax = mc->mc_rax;
    rcx = mc->mc_rcx;
    rsp = mc->mc_rsp;
    rip = mc->mc_rip;
    eflags = mc->mc_rflags;
    err = mc->mc_err;
    trapno = (uint64_t)mc->mc_trapno;
    faultAddr = mc->mc_addr;
  } else {
    sceKernelDebugOutText(0, "[lime-ps4] SIGNAL regs: context pointer rejected, not read\n");
  }

  p = line;
  end = line + sizeof(line) - 1;
  sigAppend(&p, end, "[lime-ps4] SIGNAL regs: rip=0x");
  sigAppendHex(&p, end, rip);
  sigAppend(&p, end, " rsp=0x");
  sigAppendHex(&p, end, rsp);
  sigAppend(&p, end, " eflags=0x");
  sigAppendHex(&p, end, eflags);
  sigAppend(&p, end, " err=0x");
  sigAppendHex(&p, end, err);
  sigAppend(&p, end, " trap=0x");
  sigAppendHex(&p, end, trapno);
  sigAppend(&p, end, " addr=0x");
  sigAppendHex(&p, end, faultAddr);
  sigAppend(&p, end, "\n[lime-ps4] SIGNAL regs: ");
  sigAppendReg(&p, end, "rax", rax);
  sigAppendReg(&p, end, "rbx", rbx);
  sigAppendReg(&p, end, "rcx", rcx);
  sigAppendReg(&p, end, "rdx", rdx);
  sigAppendReg(&p, end, "rsi", rsi);
  sigAppendReg(&p, end, "rdi", rdi);
  sigAppendReg(&p, end, "rbp", rbp);
  sigAppend(&p, end, "\n[lime-ps4] SIGNAL regs: ");
  sigAppendReg(&p, end, "r8", r8);
  sigAppendReg(&p, end, "r9", r9);
  sigAppendReg(&p, end, "r10", r10);
  sigAppendReg(&p, end, "r11", r11);
  sigAppendReg(&p, end, "r12", r12);
  sigAppendReg(&p, end, "r13", r13);
  sigAppendReg(&p, end, "r14", r14);
  sigAppendReg(&p, end, "r15", r15);
  sigAppend(&p, end, "\n[lime-ps4] SIGNAL last milestone: ");
  sigAppend(&p, end, milestone);
  sigAppend(&p, end, "\n");
  *p = '\0';
  sceKernelDebugOutText(0, line);

  // Raw stack scan: the first 24 qwords at rsp, one line each. Values inside
  // the eboot image (0x400000-0x161c000) are tagged <eboot> so the log can be
  // fed to llvm-symbolizer without filtering by hand.
  const bool stackReadable = rsp >= 0x10000ull && rsp < 0x800000000000ull;
  const uint64_t *stack = (const uint64_t *)(uintptr_t)rsp;
  for (int i = 0; i < kStackScanWords; i++) {
    char item[160];
    char *q = item;
    char *qend = item + sizeof(item) - 1;
    sigAppend(&q, qend, "[lime-ps4] SIGNAL stack rsp+0x");
    sigAppendHex(&q, qend, (uint64_t)(i * 8));
    sigAppend(&q, qend, ": 0x");
    const uint64_t value = stackReadable ? stack[i] : 0;
    sigAppendHex(&q, qend, value);
    if (value >= kEbootBase && value < kEbootEnd) sigAppend(&q, qend, " <eboot>");
    sigAppend(&q, qend, "\n");
    *q = '\0';
    sceKernelDebugOutText(0, item);
  }

  const Ps4ExitRequest exit = ps4RequestAppExit();
  char tail[256];
  char *q = tail;
  char *qend = tail + sizeof(tail) - 1;
  sigAppend(&q, qend, "[lime-ps4] SIGNAL exit: ");
  if (exit.appId > 0) {
    sigAppend(&q, qend, "KillApp(appId=0x");
    sigAppendHex(&q, qend, (uint32_t)exit.appId);
    sigAppend(&q, qend, ", how=-1) -> 0x");
    sigAppendHex(&q, qend, (uint32_t)exit.killRc);
  } else {
    sigAppend(&q, qend, "no appId (big=0x");
    sigAppendHex(&q, qend, (uint32_t)exit.bigAppId);
    sigAppend(&q, qend, " mini=0x");
    sigAppendHex(&q, qend, (uint32_t)exit.miniAppId);
    sigAppend(&q, qend, ")");
  }
  if (exit.usedLoadExec) {
    sigAppend(&q, qend, "; fallback LoadExec(\"exit\") -> 0x");
    sigAppendHex(&q, qend, (uint32_t)exit.loadExecRc);
  }
  sigAppend(&q, qend, "; parking\n");
  *q = '\0';
  sceKernelDebugOutText(0, tail);
  for (;;) sceKernelUsleep(1000000u);
}

// Installed from an ELF constructor so faults during static initialization are
// covered; CreateApplication() calls it again with quiet=false to log status.
static void ps4InstallSignalHandlers(bool quiet) {
  if (!s_handlersInstalled) {
    s_handlersInstalled = true;

    // fd 1 and fd 2 have no reader inside the PS4 sandbox. Any write() there
    // raises SIGPIPE, whose default action terminates the process; ignoring
    // it turns those writes into a harmless EPIPE.
    FreeBsdSigAction ignorePipe{};
    ignorePipe.un.handler = SIG_IGN;
    ignorePipe.sa_flags = 0;
    s_sigPipeRc = sigaction(kFreeBsdSigPipe,
                            reinterpret_cast<const struct sigaction *>(&ignorePipe), nullptr);
    if (s_sigPipeRc != 0) s_sigPipeErrno = errno;

    // The PS4 kernel is FreeBSD-derived and reads stack_t as
    // {ss_sp, ss_size, ss_flags}. The OpenOrbis musl header declares
    // {ss_sp, ss_flags, ss_size}, so the kernel saw size=0 at offset 8 and
    // returned EINVAL (22). Try the header layout first, then the FreeBSD
    // layout; if neither works, keep the handlers but drop SA_ONSTACK so
    // crashes are still reported on the normal stack.
    stack_t stack{};
    stack.ss_sp = s_altStack;
    stack.ss_size = sizeof(s_altStack);
    stack.ss_flags = 0;
    errno = 0;
    s_altStackRc = sigaltstack(&stack, nullptr);
    if (s_altStackRc == 0) {
      s_altStackLayout = "abi";
      s_useAltStack = true;
    } else {
      s_altStackFirstErrno = errno;
      FreeBsdStack fbStack{};
      fbStack.ss_sp = s_altStack;
      fbStack.ss_size = sizeof(s_altStack);
      fbStack.ss_flags = 0;
      errno = 0;
      s_altStackRc = sigaltstack(reinterpret_cast<const stack_t *>(&fbStack), nullptr);
      if (s_altStackRc == 0) {
        s_altStackLayout = "freebsd";
        s_useAltStack = true;
      } else {
        s_altStackErrno = errno;
        s_altStackLayout = "none";
      }
    }

    // Use the FreeBSD sigaction layout: the toolchain header's struct
    // sigaction uses musl's 8-byte-aligned sigset_t, which pushes sa_mask
    // from offset 0x0c to 0x10. FreeBsdSigAction matches the kernel ABI.
    FreeBsdSigAction action{};
    action.un.sigaction_fn = ps4SignalHandler;
    action.sa_flags = kFreeBsdSaSigInfo | (s_useAltStack ? kFreeBsdSaOnStack : 0);
    for (size_t i = 0; i < kHandledSignalCount; i++) {
      if (sigaction(kHandledSignals[i], reinterpret_cast<const struct sigaction *>(&action),
                    nullptr) != 0) {
        s_sigActionFailedMask |= (1u << i);
        s_sigActionErrno[i] = errno;
      }
    }
  }

  if (quiet) return;

  ps4Log("[lime-ps4] SIGPIPE ignored: %s (%d, errno %d)\n",
         s_sigPipeRc == 0 ? "ok" : "failed", s_sigPipeRc, s_sigPipeErrno);
  ps4Log("[lime-ps4] altstack: %s via %s layout (rc %d, errno %d; abi layout errno %d)\n",
         s_useAltStack ? "ok" : "failed", s_altStackLayout, (int)s_altStackRc,
         s_altStackErrno, s_altStackFirstErrno);
  ps4Log("[lime-ps4] crash handlers: SA_ONSTACK %s, failed mask 0x%08x\n",
         s_useAltStack ? "on" : "off", s_sigActionFailedMask);
  for (size_t i = 0; i < kHandledSignalCount; i++) {
    if (s_sigActionFailedMask & (1u << i)) {
      ps4Log("[lime-ps4] sigaction(%s) failed: errno %d\n", kHandledSignalNames[i],
             s_sigActionErrno[i]);
    }
  }
}

__attribute__((constructor(101))) static void ps4InstallSignalHandlersEarly() {
  ps4InstallSignalHandlers(true);
}

// Clean shutdown on retail. libkernel_sys's `_exit` stub ends in syscall 0
// (nosys on PS4), so any exit() / _Exit() / return from main() dies with
// SIGSYS and shows up as CE-34878-0. Ask the shell to unload the title by its
// own app id through sceSystemServiceKillApp instead; LoadExec("exit") is only
// the fallback when the kill is refused. The shell closes the app
// asynchronously, so stay parked and never reach libkernel_sys's _exit stub.
static void ps4UnmountSaveData();

[[noreturn]] static void ps4ExitCleanly(int status) {
  static int exiting = 0;
  if (__atomic_exchange_n(&exiting, 1, __ATOMIC_ACQ_REL) != 0) {
    // Re-entered from within the teardown path: park instead of trapping.
    for (;;) sceKernelUsleep(1000000u);
  }
  ps4UnmountSaveData();
  const Ps4ExitRequest exit = ps4RequestAppExit();
  if (exit.appId > 0) {
    ps4Log("[lime-ps4] exit(%d): sceSystemServiceKillApp(appId=0x%08x, how=-1) -> 0x%08x\n",
           status, (uint32_t)exit.appId, (uint32_t)exit.killRc);
  } else {
    ps4Log("[lime-ps4] exit(%d): no appId (big=0x%08x, mini=0x%08x)\n",
           status, (uint32_t)exit.bigAppId, (uint32_t)exit.miniAppId);
  }
  if (exit.usedLoadExec) {
    ps4Log("[lime-ps4] exit(%d): fallback sceSystemServiceLoadExec(\"exit\") -> 0x%08x\n",
           status, (uint32_t)exit.loadExecRc);
  }
  ps4Log("[lime-ps4] exit: waiting for the shell to unload the app; parking\n");
  for (;;) sceKernelUsleep(1000000u);
}

[[noreturn]] static void ps4Fatal(const char *fmt, ...) {
  char line[512];
  va_list args;
  va_start(args, fmt);
  int len = vsnprintf(line, sizeof(line), fmt, args);
  va_end(args);
  if (len > 0) {
    sceKernelDebugOutText(0, line);
  }
  ps4ExitCleanly(1);
}

static bool moduleDir(char *out, size_t outSize) {
  const char *sandbox = sceKernelGetFsSandboxRandomWord();
  if (sandbox == nullptr) return false;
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

static int32_t loadInternalSysmodule(enum OrbisSysModuleInternal id, const char *label) {
  const int32_t rc = (int32_t)sceSysmoduleLoadModuleInternal(id);
  if (rc < 0)
    ps4Log("[lime-ps4] internal %s module failed: 0x%08x\n", label, (uint32_t)rc);
  else
    ps4Log("[lime-ps4] internal %s module: 0x%08x\n", label, (uint32_t)rc);
  return rc;
}

static void loadModuleByName(const char *dir, const char *name) {
  char path[320];
  const int n = snprintf(path, sizeof(path), "%s/%s.sprx", dir, name);
  if (n <= 0 || (size_t)n >= sizeof(path)) {
    ps4Log("[lime-ps4] module path truncated for %s; skipping\n", name);
    return;
  }
  loadModule(path);
}

// Same system modules the OpenOrbis sample links and the working PS4 ports
// load first. Failures are logged and ignored: the ELF already pulls in what
// it links, this just fixes the load order. libSceVideoOut and libSceNet are
// loaded through sceSysmoduleLoadModuleInternal in CreateApplication; the
// path load here is the fallback when that call fails (DT_NEEDED alone does
// not load them: the first imported call traps with 0xa0020101).
static void loadSystemModules(const char *dir, bool fallbackVideoOut, bool fallbackNet, bool fallbackAudioOut) {
  static const char *const names[] = {
    "libSceSysCore", "libSceMbus", "libSceIpmi", "libSceSystemService",
    "libSceUserService", "libScePad",
  };
  for (const char *name : names) loadModuleByName(dir, name);
  if (fallbackVideoOut) loadModuleByName(dir, "libSceVideoOut");
  if (fallbackNet) loadModuleByName(dir, "libSceNet");
  if (fallbackAudioOut) loadModuleByName(dir, "libSceAudioOut");
}

static void ps4MakeDir(const char *path) {
  if (mkdir(path, 0777) != 0 && errno != EEXIST) {
    ps4Log("[lime-ps4] mkdir(\"%s\") failed: errno %d\n", path, errno);
  }
}

static bool ps4ProbeWritableDir(const char *dir) {
  char probe[320];
  int n = snprintf(probe, sizeof(probe), "%s/.fnf_write_probe", dir);
  if (n <= 0 || (size_t)n >= sizeof(probe)) return false;
  int fd = open(probe, O_CREAT | O_WRONLY | O_TRUNC, 0666);
  if (fd < 0) {
    ps4Log("[lime-ps4] write probe open(\"%s\") failed: errno %d\n", probe, errno);
    return false;
  }
  const char tag[2] = {'O', 'K'};
  ssize_t wr = write(fd, tag, sizeof(tag));
  int wrErrno = errno;
  close(fd);
  unlink(probe);
  if (wr != (ssize_t)sizeof(tag)) {
    ps4Log("[lime-ps4] write probe write(\"%s\") failed: wr=%lld errno=%d\n",
           probe, (long long)wr, wrErrno);
    return false;
  }
  return true;
}

static void ps4PrepareStorageTree(const char *root) {
  char buf[288];
  ps4MakeDir(root);
  if (snprintf(buf, sizeof(buf), "%s/FunkinCrew", root) < (int)sizeof(buf)) ps4MakeDir(buf);
  if (snprintf(buf, sizeof(buf), "%s/storage", root) < (int)sizeof(buf)) ps4MakeDir(buf);
  if (snprintf(buf, sizeof(buf), "%s/storage/FunkinCrew", root) < (int)sizeof(buf)) ps4MakeDir(buf);
  if (snprintf(buf, sizeof(buf), "%s/storage/FunkinCrew/Funkin", root) < (int)sizeof(buf)) ps4MakeDir(buf);
  if (snprintf(buf, sizeof(buf), "%s/storage/FunkinCrew/Funkin/logs", root) < (int)sizeof(buf)) ps4MakeDir(buf);
}

static bool ps4MountSaveData(bool quiet) {
  if (s_saveMounted) return true;
  if (!s_fnSaveDataMount2 || s_saveUserId < 0) return false;

  OrbisSaveDataDirName dirName{};
  strncpy(dirName.data, kSaveDirName, sizeof(dirName.data) - 1);

  static const uint32_t kMountModes[] = {
    ORBIS_SAVE_DATA_MOUNT_MODE_RDWR | ORBIS_SAVE_DATA_MOUNT_MODE_CREATE2 | ORBIS_SAVE_DATA_MOUNT_MODE_DESTRUCT_OFF,
    ORBIS_SAVE_DATA_MOUNT_MODE_RDWR | ORBIS_SAVE_DATA_MOUNT_MODE_CREATE2,
    ORBIS_SAVE_DATA_MOUNT_MODE_RDWR | ORBIS_SAVE_DATA_MOUNT_MODE_CREATE,
    ORBIS_SAVE_DATA_MOUNT_MODE_RDWR,
  };

  OrbisSaveDataMountResult res{};
  int32_t rc = -1;
  uint32_t usedMode = 0;
  for (uint32_t mode : kMountModes) {
    OrbisSaveDataMount2 req{};
    req.userId = s_saveUserId;
    req.dirName = &dirName;
    req.blocks = kSaveBlocks;
    req.mountMode = mode;
    memset(&res, 0, sizeof(res));
    rc = s_fnSaveDataMount2(&req, &res);
    usedMode = mode;
    if (rc == 0 && res.mountPathName[0] == '/') break;
    // 0x809F0003 = already mounted, 0x809F0007 = exists (for CREATE), 0x809F0008 = not found
    if (!quiet) {
      ps4Log("[lime-ps4] sceSaveDataMount2(mode=0x%x) -> 0x%08x\n",
             (unsigned)mode, (uint32_t)rc);
    }
  }

  if (rc != 0 || res.mountPathName[0] != '/') {
    return false;
  }

  memset(&s_saveMountPoint, 0, sizeof(s_saveMountPoint));
  strncpy(s_saveMountPoint.data, res.mountPathName, sizeof(s_saveMountPoint.data) - 1);
  s_saveMounted = true;

  ps4PrepareStorageTree(s_saveMountPoint.data);
  snprintf(s_storageDir, sizeof(s_storageDir), "%s/storage/FunkinCrew/Funkin/", s_saveMountPoint.data);

  if (!quiet) {
    ps4Log("[lime-ps4] SaveData mounted at %s (mode=0x%x) -> storage=%s\n",
           s_saveMountPoint.data, (unsigned)usedMode, s_storageDir);
  }
  return true;
}

static void ps4UnmountSaveData() {
  if (!s_saveMounted || !s_fnSaveDataUmount) return;
  int32_t rc = s_fnSaveDataUmount(&s_saveMountPoint);
  s_saveMounted = false;
  if (rc != 0) {
    ps4Log("[lime-ps4] sceSaveDataUmount(%s) -> 0x%08x\n",
           s_saveMountPoint.data, (uint32_t)rc);
  }
}

void PS4SyncSaveData() {
  if (!s_saveMounted || !s_fnSaveDataUmount || !s_fnSaveDataMount2) return;
  // Unmounting commits the PFS save container to HDD so data survives abrupt
  // app close; immediately remount so subsequent reads/writes stay valid.
  int32_t umountRc = s_fnSaveDataUmount(&s_saveMountPoint);
  s_saveMounted = false;
  if (umountRc != 0) {
    ps4Log("[lime-ps4] SaveData sync umount(%s) -> 0x%08x\n",
           s_saveMountPoint.data, (uint32_t)umountRc);
  }
  if (!ps4MountSaveData(true)) {
    ps4Log("[lime-ps4] SaveData sync remount failed\n");
  }
}

const char *PS4GetStorageDirectory() {
  return s_storageDir;
}

static void ps4InitSaveStorage(const char *sysDir, int32_t userId) {
  s_saveUserId = userId;
  const int32_t saveInternalRc = loadInternalSysmodule(ORBIS_SYSMODULE_INTERNAL_SAVE_DATA, "SAVE_DATA");
  (void)saveInternalRc;

  if (sysDir && sysDir[0] != '\0') {
    char path[320];
    int n = snprintf(path, sizeof(path), "%s/libSceSaveData.sprx", sysDir);
    if (n > 0 && (size_t)n < sizeof(path)) {
      s_saveDataModule = loadModule(path);
    }
  }

  if (s_saveDataModule >= 0) {
    void *sym = nullptr;
    if (sceKernelDlsym(s_saveDataModule, "sceSaveDataInitialize3", &sym) == 0)
      s_fnSaveDataInit3 = reinterpret_cast<FnSaveDataInit3>(sym);
    sym = nullptr;
    if (sceKernelDlsym(s_saveDataModule, "sceSaveDataMount2", &sym) == 0)
      s_fnSaveDataMount2 = reinterpret_cast<FnSaveDataMount2>(sym);
    sym = nullptr;
    if (sceKernelDlsym(s_saveDataModule, "sceSaveDataUmount", &sym) == 0)
      s_fnSaveDataUmount = reinterpret_cast<FnSaveDataUmount>(sym);
    sym = nullptr;
    if (sceKernelDlsym(s_saveDataModule, "sceSaveDataTerminate", &sym) == 0)
      s_fnSaveDataTerminate = reinterpret_cast<FnSaveDataTerminate>(sym);
  }

  if (s_fnSaveDataInit3 && s_fnSaveDataMount2 && s_fnSaveDataUmount && userId >= 0) {
    int32_t initRc = s_fnSaveDataInit3(0);
    // 0x809F0001 = SCE_SAVE_DATA_ERROR_ALREADY_INITIALIZED
    ps4Log("[lime-ps4] sceSaveDataInitialize3 -> 0x%08x\n", (uint32_t)initRc);
    if (initRc == 0 || (uint32_t)initRc == 0x809F0001u) {
      if (ps4MountSaveData(false)) {
        char probeDir[288];
        snprintf(probeDir, sizeof(probeDir), "%s/storage/FunkinCrew", s_saveMountPoint.data);
        if (ps4ProbeWritableDir(probeDir)) {
          ps4Log("[lime-ps4] SaveData write probe OK (%s)\n", probeDir);
          return;
        }
        ps4Log("[lime-ps4] SaveData write probe failed; unmounting and trying /data/funkin\n");
        ps4UnmountSaveData();
      }
    }
  } else {
    ps4Log("[lime-ps4] libSceSaveData unavailable (mod=%d user=%d init=%p mount2=%p umount=%p)\n",
           s_saveDataModule, userId, (void *)s_fnSaveDataInit3,
           (void *)s_fnSaveDataMount2, (void *)s_fnSaveDataUmount);
  }

  // Fallback: probe /data/funkin directly.
  ps4PrepareStorageTree("/data/funkin");
  snprintf(s_storageDir, sizeof(s_storageDir), "/data/funkin/storage/FunkinCrew/Funkin/");
  const bool dataOk = ps4ProbeWritableDir("/data/funkin/storage/FunkinCrew");
  ps4Log("[lime-ps4] fallback storage=%s (writable=%s)\n", s_storageDir, dataOk ? "yes" : "no");
}

// Strict "WxH" parser: digits only, no sign, no trailing characters, and the
// result must fit [64..maxW] x [64..maxH]. Avoids sscanf("%d") overflow on a
// hostile or corrupt environment string.
static bool parseRenderSize(const char *text, int maxW, int maxH, int *width, int *height) {
  if (text == nullptr || text[0] == '\0') return false;
  int values[2] = {0, 0};
  const char *p = text;
  for (int part = 0; part < 2; part++) {
    if (*p < '0' || *p > '9') return false;
    long value = 0;
    while (*p >= '0' && *p <= '9') {
      value = value * 10 + (*p - '0');
      if (value > 100000) return false;
      p++;
    }
    values[part] = (int)value;
    if (part == 0) {
      if (*p != 'x' && *p != 'X') return false;
      p++;
    }
  }
  if (*p != '\0') return false;
  if (values[0] < 64 || values[0] > maxW || values[1] < 64 || values[1] > maxH) {
    return false;
  }
  *width = values[0];
  *height = values[1];
  return true;
}

// Render resolution comes from FUNKIN_PS4_RENDER="WxH" when set and valid,
// otherwise the window size the application asked for (clamped to maxW x maxH),
// or fallbackW x fallbackH when outside range.
static void resolveRenderSize(int requestedW, int requestedH, int maxW, int maxH,
                              int fallbackW, int fallbackH) {
  s_renderWidth = (requestedW >= 64 && requestedW <= maxW) ? requestedW : fallbackW;
  s_renderHeight = (requestedH >= 64 && requestedH <= maxH) ? requestedH : fallbackH;

  const char *env = getenv("FUNKIN_PS4_RENDER");
  if (env == nullptr || env[0] == '\0') return;

  int w = 0, h = 0;
  if (parseRenderSize(env, maxW, maxH, &w, &h)) {
    s_renderWidth = w;
    s_renderHeight = h;
  } else {
    ps4Log("[lime-ps4] invalid FUNKIN_PS4_RENDER=\"%s\" (want WxH, 64..%d x 64..%d); keeping %dx%d\n",
           env, maxW, maxH, s_renderWidth, s_renderHeight);
  }
}

// Loads a matched libScePigletv2VSH.sprx + libSceShaccVSH.sprx pair from the
// same directory. Pre-checking both files avoids loading retail Piglet
// without Shacc when falling back to Cairo software rendering.
static bool loadPigletModules() {
  if (access(kForceCairoMarker, F_OK) == 0) {
    ps4Log("[lime-ps4] %s present; forcing Cairo software fallback\n", kForceCairoMarker);
    return false;
  }

  char systemDir[256];
  const bool hasSystemDir = moduleDir(systemDir, sizeof(systemDir));

  const char *candidates[3] = {kBundledPigletDir, kUserPigletDir, hasSystemDir ? systemDir : nullptr};
  const char *selectedDir = nullptr;
  char pigletPath[320];
  char shaccPath[320];
  for (int i = 0; i < 3; i++) {
    const char *dir = candidates[i];
    if (dir == nullptr) continue;
    const int n1 = snprintf(pigletPath, sizeof(pigletPath), "%s/libScePigletv2VSH.sprx", dir);
    const int n2 = snprintf(shaccPath, sizeof(shaccPath), "%s/libSceShaccVSH.sprx", dir);
    if (n1 <= 0 || (size_t)n1 >= sizeof(pigletPath) || n2 <= 0 || (size_t)n2 >= sizeof(shaccPath)) {
      continue;
    }
    if (access(pigletPath, F_OK) == 0 && access(shaccPath, F_OK) == 0) {
      selectedDir = dir;
      break;
    }
  }

  if (selectedDir == nullptr) {
    char userPiglet[320];
    char userShacc[320];
    snprintf(userPiglet, sizeof(userPiglet), "%s/libScePigletv2VSH.sprx", kUserPigletDir);
    snprintf(userShacc, sizeof(userShacc), "%s/libSceShaccVSH.sprx", kUserPigletDir);
    const bool hasUserPiglet = access(userPiglet, F_OK) == 0;
    const bool hasUserShacc = access(userShacc, F_OK) == 0;
    ps4Log("[lime-ps4] Piglet+Shacc pair not found (in %s: Piglet=%s, Shacc=%s); "
           "copy both libScePigletv2VSH.sprx and libSceShaccVSH.sprx to %s/ for GPU rendering. "
           "Using Cairo software fallback.\n",
           kUserPigletDir, hasUserPiglet ? "yes" : "MISSING", hasUserShacc ? "yes" : "MISSING",
           kUserPigletDir);
    return false;
  }

  ps4Log("[lime-ps4] loading Piglet+Shacc pair from %s\n", selectedDir);
  s_piglet = loadModule(pigletPath);
  if (s_piglet < 0) {
    ps4Log("[lime-ps4] failed to load %s; falling back to Cairo\n", pigletPath);
    return false;
  }

  s_shacc = loadModule(shaccPath);
  if (s_shacc < 0) {
    ps4Log("[lime-ps4] failed to load %s; falling back to Cairo\n", shaccPath);
    return false;
  }

  if (hasSystemDir) {
    char precompiledPath[320];
    const int n = snprintf(precompiledPath, sizeof(precompiledPath),
                           "%s/libScePrecompiledShaders.sprx", systemDir);
    if (n > 0 && (size_t)n < sizeof(precompiledPath) && access(precompiledPath, F_OK) == 0) {
      s_precompiled = loadModule(precompiledPath);
    }
  }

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
  const size_t totalDirect = sceKernelGetDirectMemorySize();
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

// Tried in order until eglGetDisplay() succeeds. Using videoShared direct memory
// with flexible=0 gives Piglet up to 448 MiB for 4096x4096 FNF spritesheets
// while leaving the full ~255 MiB flexible pool + ~256 MiB direct memory free
// for hxcpp's GC heap and decoded audio buffers.
static const PigletConfigPlan kPigletPlans[] = {
  {  64ull << 20, 448ull << 20,   0,          4u << 20, 4u << 20, 544ull << 20 },
  {  64ull << 20, 384ull << 20,   0,          4u << 20, 4u << 20, 480ull << 20 },
  {  64ull << 20, 256ull << 20,   0,          2u << 20, 2u << 20, 352ull << 20 },
  { 128ull << 20, 256ull << 20, 160ull << 20, 2u << 20, 2u << 20, 448ull << 20 },
  {  64ull << 20, 128ull << 20, 128ull << 20, 1u << 20, 1u << 20, 0 },
  {  64ull << 20, 128ull << 20,   0,          1u << 20, 1u << 20, 0 },
};

static const char *glString(GLenum name) {
  const char *value = (const char *)glGetString(name);
  return value ? value : "(null)";
}

static void destroyPigletContext() {
  if (s_display != EGL_NO_DISPLAY) {
    eglMakeCurrent(s_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (s_surface != EGL_NO_SURFACE) {
      eglDestroySurface(s_display, s_surface);
      s_surface = EGL_NO_SURFACE;
    }
    if (s_context != EGL_NO_CONTEXT) {
      eglDestroyContext(s_display, s_context);
      s_context = EGL_NO_CONTEXT;
    }
    eglTerminate(s_display);
    s_display = EGL_NO_DISPLAY;
  }
  s_surface = EGL_NO_SURFACE;
  s_context = EGL_NO_CONTEXT;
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

static bool choosePigletConfig(EGLConfig *outConfig) {
  static const EGLint kDepthStencil[][2] = { { 24, 8 }, { 24, 0 }, { 16, 0 }, { 0, 0 } };
  for (const auto &ds : kDepthStencil) {
    const EGLint attrs[] = {
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_DEPTH_SIZE, ds[0], EGL_STENCIL_SIZE, ds[1],
      EGL_SAMPLE_BUFFERS, 0, EGL_SAMPLES, 0,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_NONE
    };
    EGLint count = 0;
    if (eglChooseConfig(s_display, attrs, outConfig, 1, &count) && count >= 1) {
      EGLint depth = 0, stencil = 0;
      eglGetConfigAttrib(s_display, *outConfig, EGL_DEPTH_SIZE, &depth);
      eglGetConfigAttrib(s_display, *outConfig, EGL_STENCIL_SIZE, &stencil);
      ps4Log("[lime-ps4] eglChooseConfig: requested depth %d / stencil %d, got depth %d / stencil %d\n",
             (int)ds[0], (int)ds[1], (int)depth, (int)stencil);
      return true;
    }
    ps4Log("[lime-ps4] eglChooseConfig(depth %d, stencil %d) failed: count %d, error 0x%x\n",
           (int)ds[0], (int)ds[1], (int)count, (unsigned)eglGetError());
  }
  return false;
}

static bool createPigletContext(int width, int height) {
  logMemory("before Piglet");

  bool haveDisplay = false;
  for (const PigletConfigPlan &plan : kPigletPlans) {
    if (plan.minFreeDirect != 0) {
      const size_t largest = largestFreeDirectBlock();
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

  EGLint major = 0, minor = 0;
  ps4Milestone("Piglet: eglInitialize");
  if (!eglInitialize(s_display, &major, &minor)) {
    ps4Log("[lime-ps4] eglInitialize failed: 0x%x\n", (unsigned)eglGetError());
    destroyPigletContext();
    return false;
  }
  ps4Log("[lime-ps4] EGL %d.%d\n", (int)major, (int)minor);

  ps4Milestone("Piglet: eglBindAPI");
  if (!eglBindAPI(EGL_OPENGL_ES_API)) {
    ps4Log("[lime-ps4] eglBindAPI failed: 0x%x\n", (unsigned)eglGetError());
    destroyPigletContext();
    return false;
  }

  // Keep swap interval 0: setting interval 1 after eglMakeCurrent has been
  // reported to hang eglSwapBuffers forever on PS4 hardware. Update() paces
  // frames at frameUsec.
  if (!eglSwapInterval(s_display, 0)) {
    ps4Log("[lime-ps4] eglSwapInterval(0) failed: 0x%x\n", (unsigned)eglGetError());
  }

  EGLConfig config{};
  if (!choosePigletConfig(&config)) {
    ps4Log("[lime-ps4] no usable EGL configuration\n");
    destroyPigletContext();
    return false;
  }

  s_nativeWindow.uID = 0;
  s_nativeWindow.uWidth = (uint32_t)width;
  s_nativeWindow.uHeight = (uint32_t)height;
  const EGLint winAttrs[] = {EGL_RENDER_BUFFER, EGL_BACK_BUFFER, EGL_NONE};
  ps4Milestone("Piglet: eglCreateWindowSurface %dx%d", width, height);
  s_surface = eglCreateWindowSurface(s_display, config, &s_nativeWindow, winAttrs);
  if (s_surface == EGL_NO_SURFACE) {
    ps4Log("[lime-ps4] eglCreateWindowSurface failed: 0x%x\n", (unsigned)eglGetError());
    destroyPigletContext();
    return false;
  }

  const EGLint ctxAttrs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
  ps4Milestone("Piglet: eglCreateContext");
  s_context = eglCreateContext(s_display, config, EGL_NO_CONTEXT, ctxAttrs);
  if (s_context == EGL_NO_CONTEXT) {
    ps4Log("[lime-ps4] eglCreateContext failed: 0x%x\n", (unsigned)eglGetError());
    destroyPigletContext();
    return false;
  }

  ps4Milestone("Piglet: eglMakeCurrent");
  if (!eglMakeCurrent(s_display, s_surface, s_surface, s_context)) {
    ps4Log("[lime-ps4] eglMakeCurrent failed: 0x%x\n", (unsigned)eglGetError());
    destroyPigletContext();
    return false;
  }

  GLint maxTexSize = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTexSize);
  ps4Log("[lime-ps4] GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s GL_MAX_TEXTURE_SIZE=%d\n",
         glString(GL_VENDOR), glString(GL_RENDERER), glString(GL_VERSION), (int)maxTexSize);
  ps4Log("[lime-ps4] GL_EXTENSIONS=%.384s\n", glString(GL_EXTENSIONS));

  if (!OpenGLBindings::Init()) {
    ps4Log("[lime-ps4] OpenGLBindings::Init failed; destroying Piglet context\n");
    destroyPigletContext();
    return false;
  }

  glViewport(0, 0, width, height);
  logMemory("after Piglet ready");
  ps4Milestone("Piglet ready: EGL %d.%d, %dx%d", (int)major, (int)minor, width, height);
  return true;
}

// Direct-memory double buffer registered with SceVideoOut, same sequence as
// the OpenOrbis graphics sample and ps4_native.cpp. Every sce* failure that
// leaves presentation unusable is logged and turns into a clean exit from
// MakeWindow().
static bool createVideoOut() {
  ps4Milestone("VideoOut: calling sceVideoOutOpen");
  s_video = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
  if (s_video < 0) {
    ps4Log("[lime-ps4] sceVideoOutOpen failed: 0x%08x\n", (uint32_t)s_video);
    return false;
  }
  ps4Milestone("VideoOut: opened handle %d", s_video);

  ps4Milestone("VideoOut: calling sceKernelCreateEqueue");
  int32_t rc = sceKernelCreateEqueue(&s_flipQueue, "fnf ps4 flip queue");
  if (rc < 0) {
    ps4Log("[lime-ps4] sceKernelCreateEqueue failed: 0x%08x\n", (uint32_t)rc);
    return false;
  }
  ps4Milestone("VideoOut: flip queue %p", (void *)s_flipQueue);

  ps4Milestone("VideoOut: calling sceVideoOutAddFlipEvent");
  rc = sceVideoOutAddFlipEvent(s_flipQueue, s_video, 0);
  if (rc < 0) {
    ps4Log("[lime-ps4] sceVideoOutAddFlipEvent failed: 0x%08x\n", (uint32_t)rc);
    return false;
  }
  ps4Milestone("VideoOut: flip event registered");

  const size_t frameBytes = (size_t)kOutputWidth * kOutputHeight * 4;
  s_directMemSize = (frameBytes * kFrameCount + kAlign - 1) & ~(kAlign - 1);

  ps4Milestone("VideoOut: calling sceKernelGetDirectMemorySize");
  const off_t directTotal = (off_t)sceKernelGetDirectMemorySize();
  if (directTotal <= 0 || (uint64_t)directTotal < (uint64_t)s_directMemSize) {
    ps4Log("[lime-ps4] direct memory too small: need %u bytes, have %lld\n",
           (unsigned)s_directMemSize, (long long)directTotal);
    return false;
  }

  ps4Milestone("VideoOut: calling sceKernelAllocateDirectMemory (%u bytes)",
               (unsigned)s_directMemSize);
  rc = sceKernelAllocateDirectMemory(0, directTotal, s_directMemSize,
                                     kAlign, 3, &s_directMemOff);
  if (rc < 0) {
    ps4Log("[lime-ps4] sceKernelAllocateDirectMemory(%u bytes) failed: 0x%08x\n",
           (unsigned)s_directMemSize, (uint32_t)rc);
    return false;
  }

  ps4Milestone("VideoOut: calling sceKernelMapDirectMemory");
  rc = sceKernelMapDirectMemory(&s_videoMem, s_directMemSize, 0x33, 0, s_directMemOff, kAlign);
  if (rc < 0 || s_videoMem == nullptr) {
    ps4Log("[lime-ps4] sceKernelMapDirectMemory failed: 0x%08x (base %p)\n",
           (uint32_t)rc, s_videoMem);
    return false;
  }

  uintptr_t cursor = (uintptr_t)s_videoMem;
  for (int i = 0; i < kFrameCount; i++) {
    s_frameBuffers[i] = (char *)cursor;
    cursor += frameBytes;
  }
  ps4Milestone("VideoOut: direct memory mapped (%u MiB, base %p)",
               (unsigned)(s_directMemSize >> 20), s_videoMem);

  ps4Milestone("VideoOut: calling sceVideoOutSetBufferAttribute");
  sceVideoOutSetBufferAttribute(&s_attr, 0x80000000, 1, 0, kOutputWidth, kOutputHeight, kOutputWidth);

  ps4Milestone("VideoOut: calling sceVideoOutRegisterBuffers");
  rc = sceVideoOutRegisterBuffers(s_video, 0, (void **)s_frameBuffers, kFrameCount, &s_attr);
  if (rc != 0) {
    ps4Log("[lime-ps4] sceVideoOutRegisterBuffers failed: 0x%08x\n", (uint32_t)rc);
    return false;
  }

  ps4Milestone("VideoOut: calling sceVideoOutSetFlipRate");
  rc = sceVideoOutSetFlipRate(s_video, 0);
  if (rc < 0) {
    // Not fatal: without a flip rate the driver falls back to its default,
    // but log it so a bad handle is visible before the first flip.
    ps4Log("[lime-ps4] sceVideoOutSetFlipRate failed: 0x%08x (continuing)\n", (uint32_t)rc);
  }

  s_active = 0;
  ps4Milestone("VideoOut ready: handle %d, %dx%d, %d buffers, %u MiB direct",
               s_video, kOutputWidth, kOutputHeight, kFrameCount,
               (unsigned)(s_directMemSize >> 20));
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
    if (s_usePiglet) {
      if (s_display != EGL_NO_DISPLAY && s_surface != EGL_NO_SURFACE) {
        if (!s_firstFrameLogged) {
          s_firstFrameLogged = true;
          ps4Milestone("first present: Piglet EGL swap %dx%d", w, h);
        }
        eglSwapBuffers(s_display, s_surface);
      }
      return;
    }

    if (s_video < 0 || s_active < 0 || s_active >= kFrameCount ||
        s_frameBuffers[s_active] == nullptr || m_surface == nullptr) {
      return;
    }

    cairo_surface_t *surface = (cairo_surface_t *)m_surface;
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
      if (!s_badSurfaceLogged) {
        s_badSurfaceLogged = true;
        ps4Log("[lime-ps4] ContextFlip: Cairo surface in error state (%d); skipping\n",
               (int)cairo_surface_status(surface));
      }
      return;
    }

    cairo_surface_flush(surface);

    const unsigned char *src = cairo_image_surface_get_data(surface);
    const int sw = cairo_image_surface_get_width(surface);
    const int sh = cairo_image_surface_get_height(surface);
    const int sstride = cairo_image_surface_get_stride(surface);
    if (src == nullptr || sw <= 0 || sh <= 0 || sstride <= 0 ||
        (int64_t)sstride < (int64_t)sw * 4) {
      if (!s_badSurfaceLogged) {
        s_badSurfaceLogged = true;
        ps4Log("[lime-ps4] ContextFlip: invalid Cairo surface data=%p %dx%d stride %d\n",
               src, sw, sh, sstride);
      }
      return;
    }

    rebuildMaps(sw, sh);

    if (!s_firstFrameLogged) {
      s_firstFrameLogged = true;
      ps4Milestone("first present: Cairo surface %dx%d stride %d -> output %dx%d",
                   sw, sh, sstride, kOutputWidth, kOutputHeight);
    }

    // Wait for the previous flip to complete before overwriting the back buffer
    // so CPU rendering overlaps with display scanout.
    if (s_pendingFlipId >= 0) {
      bool flipped = false;
      const uint64_t waitStart = sceKernelGetProcessTime();
      while (sceKernelGetProcessTime() - waitStart < kFlipTimeoutUs) {
        OrbisVideoOutFlipStatus status{};
        const int32_t statusRc = sceVideoOutGetFlipStatus(s_video, &status);
        if (statusRc < 0) {
          ps4Log("[lime-ps4] sceVideoOutGetFlipStatus failed: 0x%08x (frame %lld)\n",
                 (uint32_t)statusRc, (long long)s_pendingFlipId);
          ps4ExitCleanly(1);
        }
        if (status.flipArg >= s_pendingFlipId) {
          flipped = true;
          break;
        }

        OrbisKernelEvent evt{};
        int count = 0;
        uint32_t timeoutUs = 100000; // 100 ms
        const int32_t waitRc = sceKernelWaitEqueue(s_flipQueue, &evt, 1, &count, &timeoutUs);
        if (waitRc != 0 && (uint32_t)waitRc != ORBIS_KERNEL_ERROR_ETIMEDOUT) {
          static uint32_t waitErrors = 0;
          if (waitErrors++ < 3) {
            ps4Log("[lime-ps4] sceKernelWaitEqueue failed: 0x%08x (frame %lld); polling\n",
                   (uint32_t)waitRc, (long long)s_pendingFlipId);
          }
          break;
        }
      }
      if (!flipped) {
        static uint32_t flipTimeouts = 0;
        if (flipTimeouts++ < 3) {
          ps4Log("[lime-ps4] flip wait timed out (frame %lld, buffer %d); continuing\n",
                 (long long)s_pendingFlipId, s_active);
        }
      }
    }

    uint32_t *dst = (uint32_t *)s_frameBuffers[s_active];
    if (sw == kOutputWidth && sh == kOutputHeight && sstride == sw * 4) {
      const uint32_t *src32 = (const uint32_t *)src;
      const size_t pixelCount = (size_t)kOutputWidth * (size_t)kOutputHeight;
      for (size_t i = 0; i < pixelCount; i++) {
        dst[i] = src32[i] | 0xFF000000u;
      }
    } else if (sw * 2 == kOutputWidth && sh * 2 == kOutputHeight) {
      for (int y = 0; y < sh; y++) {
        const uint32_t *srcRow = (const uint32_t *)(src + (size_t)y * (size_t)sstride);
        uint32_t *dstRow0 = dst + (size_t)(y * 2) * kOutputWidth;
        uint32_t *dstRow1 = dstRow0 + kOutputWidth;
        for (int x = 0; x < sw; x++) {
          const uint32_t px = srcRow[x] | 0xFF000000u;
          dstRow0[x * 2] = px;
          dstRow0[x * 2 + 1] = px;
        }
        for (int x = 0; x < sw; x++) {
          const uint32_t px = srcRow[x] | 0xFF000000u;
          dstRow1[x * 2] = px;
          dstRow1[x * 2 + 1] = px;
        }
      }
    } else {
      for (int y = 0; y < kOutputHeight; y++) {
        const uint32_t *srcRow = (const uint32_t *)(src + (size_t)m_srcY[y] * (size_t)sstride);
        uint32_t *dstRow = dst + (size_t)y * kOutputWidth;
        for (int x = 0; x < kOutputWidth; x++) {
          dstRow[x] = srcRow[m_srcX[x]] | 0xFF000000u;
        }
      }
    }

    const int64_t frameId = s_frameId++;
    const int32_t submitRc = sceVideoOutSubmitFlip(s_video, s_active, ORBIS_VIDEO_OUT_FLIP_VSYNC, frameId);
    if (submitRc < 0) {
      ps4Log("[lime-ps4] sceVideoOutSubmitFlip failed: 0x%08x (frame %lld, buffer %d)\n",
             (uint32_t)submitRc, (long long)frameId, s_active);
      ps4ExitCleanly(1);
    }

    s_pendingFlipId = frameId;
    s_active = (s_active + 1) % kFrameCount;
  }

  void ContextMakeCurrent() override {
    if (s_usePiglet && s_display != EGL_NO_DISPLAY &&
        s_surface != EGL_NO_SURFACE && s_context != EGL_NO_CONTEXT) {
      eglMakeCurrent(s_display, s_surface, s_surface, s_context);
    }
  }

  void SetCairoSurface(void *surface) override {
    if (s_usePiglet) {
      ps4Log("[lime-ps4] SetCairoSurface(%p) ignored while Piglet GPU context is active\n", surface);
      return;
    }

    m_surface = surface;
    m_mappedWidth = -1;
    m_mappedHeight = -1;
    s_badSurfaceLogged = false;
    s_firstFrameLogged = false;
    s_firstRenderStartLogged = false;
    s_firstRenderEndLogged = false;
    if (surface == nullptr) {
      ps4Milestone("Cairo surface cleared");
      return;
    }

    cairo_surface_t *s = (cairo_surface_t *)surface;
    const cairo_status_t status = cairo_surface_status(s);
    if (status != CAIRO_STATUS_SUCCESS) {
      m_surface = nullptr;
      ps4Fatal("[lime-ps4] fatal: Cairo surface status %d\n", (int)status);
    }
    if (cairo_image_surface_get_format(s) != CAIRO_FORMAT_ARGB32) {
      m_surface = nullptr;
      ps4Fatal("[lime-ps4] fatal: Cairo surface is not ARGB32 (format %d)\n",
               (int)cairo_image_surface_get_format(s));
    }

    const int width = cairo_image_surface_get_width(s);
    const int height = cairo_image_surface_get_height(s);
    const int stride = cairo_image_surface_get_stride(s);
    const unsigned char *data = cairo_image_surface_get_data(s);
    if (width <= 0 || height <= 0 || data == nullptr || stride <= 0 ||
        (int64_t)stride < (int64_t)width * 4) {
      m_surface = nullptr;
      ps4Fatal("[lime-ps4] fatal: invalid Cairo surface data=%p %dx%d stride %d\n",
               data, width, height, stride);
    }

    ps4Milestone("Cairo surface %dx%d stride %d -> output %dx%d",
                 width, height, stride, kOutputWidth, kOutputHeight);
  }

  void Focus() override {}
  void *GetHandle() override { return s_usePiglet ? (void *)&s_nativeWindow : (void *)this; }
  void *GetContext() override { return s_usePiglet ? (void *)s_context : m_surface; }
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
    if (s_usePiglet) {
      glViewport(0, 0, w, h);
    }
    if (width != w || height != h) {
      // Keep the logical size tied to the backing surface (OrbisPglWindow or
      // Cairo ARGB32 buffer) so Stage/Flixel never drift from the framebuffer.
      ps4Log("[lime-ps4] Resize(%d, %d) ignored: %s surface keeps %dx%d\n",
             width, height, s_usePiglet ? "Piglet" : "Cairo", w, h);
    }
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
    const bool inBackground = PS4IsInBackground();
    if (inBackground != s_inBackground) {
      s_inBackground = inBackground;
      ps4Log("[lime-ps4] system execution state: %s\n",
             inBackground ? "background (suspend)" : "foreground (resume)");
      if (inBackground) {
        ps4UnmountSaveData();
      } else {
        ps4MountSaveData(true);
      }
      if (WindowEvent::callback != nullptr) {
        WindowEvent evt{};
        evt.windowID = 1;
        evt.type = inBackground ? WINDOW_DEACTIVATE : WINDOW_ACTIVATE;
        WindowEvent::Dispatch(&evt);
      }
      if (!inBackground) {
        lastUpdateUsec = sceKernelGetProcessTime();
      }
    }
    if (s_inBackground) {
      sceKernelUsleep(50000);
      return s_running;
    }

    const uint64_t start = sceKernelGetProcessTime();
    double deltaMs = frameUsec / 1000.0;
    if (lastUpdateUsec != 0 && start > lastUpdateUsec) {
      deltaMs = (double)(start - lastUpdateUsec) / 1000.0;
      if (deltaMs > 250.0) deltaMs = 250.0;
    }
    lastUpdateUsec = start;

    ApplicationEvent app{};
    app.type = UPDATE;
    app.deltaTime = deltaMs;
    ApplicationEvent::Dispatch(&app);
    pollPad();

    const uint64_t renderStart = sceKernelGetProcessTime();
    if (!s_firstRenderStartLogged) {
      s_firstRenderStartLogged = true;
      ps4Milestone("first frame start: Stage render");
    }
    RenderEvent render{};
    render.type = RENDER;
    RenderEvent::Dispatch(&render);
    if (!s_firstRenderEndLogged) {
      s_firstRenderEndLogged = true;
      ps4Milestone("first frame end: Stage render");
    }
    const uint64_t renderEnd = sceKernelGetProcessTime();

    const uint64_t elapsed = renderEnd - start;
    accumulateStats(elapsed, renderEnd - renderStart, renderEnd);
    noteHeartbeat(renderEnd);

    if (elapsed < frameUsec) sceKernelUsleep((unsigned int)(frameUsec - elapsed));
    return s_running;
  }

  void pollPad() {
    if (s_pad < 0) return;

    if (!s_gamepadConnected && GamepadEvent::callback != nullptr) {
      GamepadEvent conn{};
      conn.id = 0;
      conn.type = GAMEPAD_CONNECT;
      // Nanoseconds, matching System::GetTimer() and upstream SDL_GetTicksNS().
      conn.timestamp = (double)sceKernelGetProcessTime() * 1000.0;
      GamepadEvent::Dispatch(&conn);
      s_gamepadConnected = true;
      ps4Log("[lime-ps4] gamepad 0 connected (DualShock 4)\n");
    }

    OrbisPadData data{};
    if (scePadReadState(s_pad, &data) < 0) return;

    // Nanoseconds, matching System::GetTimer() and PreciseInputManager.
    const double ts = (double)sceKernelGetProcessTime() * 1000.0;
    const uint32_t now = data.buttons;
    static const uint32_t masks[] = {
        ORBIS_PAD_BUTTON_CROSS,     // 0: A
        ORBIS_PAD_BUTTON_CIRCLE,    // 1: B
        ORBIS_PAD_BUTTON_SQUARE,    // 2: X
        ORBIS_PAD_BUTTON_TRIANGLE,  // 3: Y
        ORBIS_PAD_BUTTON_TOUCH_PAD, // 4: BACK
        ORBIS_PAD_BUTTON_OPTIONS,   // 6: START
        ORBIS_PAD_BUTTON_L3,        // 7: LEFT_STICK
        ORBIS_PAD_BUTTON_R3,        // 8: RIGHT_STICK
        ORBIS_PAD_BUTTON_L1,        // 9: LEFT_SHOULDER
        ORBIS_PAD_BUTTON_R1,        // 10: RIGHT_SHOULDER
        ORBIS_PAD_BUTTON_UP,        // 11: DPAD_UP
        ORBIS_PAD_BUTTON_DOWN,      // 12: DPAD_DOWN
        ORBIS_PAD_BUTTON_LEFT,      // 13: DPAD_LEFT
        ORBIS_PAD_BUTTON_RIGHT      // 14: DPAD_RIGHT
    };
    static const int buttons[] = {0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12, 13, 14};
    for (int i = 0; i < 14; i++) {
      if ((now ^ s_previousButtons) & masks[i]) {
        GamepadEvent e{};
        e.id = 0;
        e.button = buttons[i];
        e.type = (now & masks[i]) ? GAMEPAD_BUTTON_DOWN : GAMEPAD_BUTTON_UP;
        e.timestamp = ts;
        GamepadEvent::Dispatch(&e);
      }
    }
    s_previousButtons = now;

    const double axes[6] = {
        ((double)data.leftStick.x - 128.0) / 128.0,
        ((double)data.leftStick.y - 128.0) / 128.0,
        ((double)data.rightStick.x - 128.0) / 128.0,
        ((double)data.rightStick.y - 128.0) / 128.0,
        (double)data.analogButtons.l2 / 255.0,
        (double)data.analogButtons.r2 / 255.0
    };
    for (int a = 0; a < 6; a++) {
      double diff = axes[a] - s_previousAxes[a];
      if (diff < 0.0) diff = -diff;
      if (diff > 0.02 || (axes[a] == 0.0 && s_previousAxes[a] != 0.0)) {
        s_previousAxes[a] = axes[a];
        GamepadEvent e{};
        e.id = 0;
        e.axis = a;
        e.axisValue = axes[a];
        e.type = GAMEPAD_AXIS_MOVE;
        e.timestamp = ts;
        GamepadEvent::Dispatch(&e);
      }
    }
  }

private:
  void noteHeartbeat(uint64_t now) {
    s_totalFrames++;
    if (s_lastHeartbeatUs == 0) s_lastHeartbeatUs = now;
    if (now - s_lastHeartbeatUs < kHeartbeatIntervalUs) return;
    s_lastHeartbeatUs = now;
    ps4Milestone("loop: frame %llu, mode %s, render %dx%d, video %d, buffer %d",
                 (unsigned long long)s_totalFrames, s_usePiglet ? "piglet" : "cairo",
                 s_renderWidth, s_renderHeight, s_video, s_active);
  }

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
  uint64_t lastUpdateUsec = 0;
};

Application *CreateApplication() {
  ps4InstallSignalHandlers(false);
  ps4Milestone("create application");

  int32_t sys = loadInternalSysmodule(ORBIS_SYSMODULE_INTERNAL_SYSTEM_SERVICE, "SYSTEM_SERVICE");
  ps4Milestone("internal system service module: 0x%08x", (uint32_t)sys);

  // libSceVideoOut and libSceNet are imported directly (sceVideoOut*,
  // sceNetGetDnsInfo) but DT_NEEDED does not get them loaded in the app
  // sandbox: the first sceVideoOut call traps 0xa0020101
  // PRX_NOT_RESOLVED_FUNCTION ("call to unpatched function") unless the
  // module is loaded first. Load both explicitly before any use.
  const int32_t videoOutModule = loadInternalSysmodule(ORBIS_SYSMODULE_INTERNAL_VIDEO_OUT, "VIDEO_OUT");
  ps4Milestone("internal video out module: 0x%08x", (uint32_t)videoOutModule);
  const int32_t netModule = loadInternalSysmodule(ORBIS_SYSMODULE_INTERNAL_NET, "NET");
  ps4Milestone("internal net module: 0x%08x", (uint32_t)netModule);
  const int32_t audioOutModule = loadInternalSysmodule(ORBIS_SYSMODULE_INTERNAL_AUDIOOUT, "AUDIO_OUT");
  ps4Milestone("internal audio out module: 0x%08x", (uint32_t)audioOutModule);

  char dir[256];
  const bool hasModuleDir = moduleDir(dir, sizeof(dir));
  if (hasModuleDir)
    loadSystemModules(dir, videoOutModule < 0, netModule < 0, audioOutModule < 0);
  else
    ps4Log("[lime-ps4] moduleDir failed; skipping system module preload\n");
  ps4Milestone("system modules loaded");

  s_pigletModulesReady = loadPigletModules();
  ps4Milestone("%s", s_pigletModulesReady ? "piglet+shacc modules ready"
                                          : "piglet+shacc unavailable; will use Cairo fallback");

  // sceUserServiceInitialize takes an optional priority struct; 700 is the
  // default FIFO priority other PS4 homebrew passes (nullptr is not always
  // accepted). Keep it decoupled from scePadInit() so AudioOut fallback can
  // still query the initial user even if pad initialization fails.
  struct UserServiceParams { int32_t priority; } userParams{700};
  int32_t padInit = scePadInit();
  int32_t userInit = sceUserServiceInitialize(&userParams);
  int32_t userId = -1;
  const bool userReady = (userInit == 0 || (uint32_t)userInit == 0x80960003u);
  if (userReady && sceUserServiceGetInitialUser(&userId) < 0) userId = -1;
  if (padInit == 0 && userId >= 0) s_pad = scePadOpen(userId, 0, 0, nullptr);
  ps4Log("[lime-ps4] pad init: scePadInit 0x%08x, sceUserServiceInitialize 0x%08x, user %d, handle %d\n",
         (uint32_t)padInit, (uint32_t)userInit, userId, s_pad);
  ps4Milestone("pad init: user %d, handle %d", userId, s_pad);

  ps4InitSaveStorage(hasModuleDir ? dir : nullptr, userId);
  ps4Milestone("save storage ready: %s", s_storageDir);

  ps4Milestone("application created");
  return new PS4Application();
}

Window *MakeWindow(Application *app, int w, int h, int flags, const char *) {
  ps4Milestone("make window: requested %dx%d", w, h);

  s_usePiglet = false;
  if (s_pigletModulesReady) {
    resolveRenderSize(w, h, kMaxPigletWidth, kMaxPigletHeight, 1280, 720);
    ps4Milestone("window: trying Piglet GPU %dx%d", s_renderWidth, s_renderHeight);
    if (createPigletContext(s_renderWidth, s_renderHeight)) {
      s_usePiglet = true;
    } else {
      ps4Log("[lime-ps4] Piglet context init failed; falling back to Cairo software rendering\n");
    }
  }

  if (!s_usePiglet) {
    resolveRenderSize(w, h, kOutputWidth, kOutputHeight, kDefaultRenderWidth, kDefaultRenderHeight);
    ps4Milestone("window: Cairo fallback render resolution %dx%d (output %dx%d)",
                 s_renderWidth, s_renderHeight, kOutputWidth, kOutputHeight);
    if (!createVideoOut()) {
      ps4Fatal("[lime-ps4] fatal: SceVideoOut initialization failed; exiting before any render work\n");
    }
  }

  int32_t splash = sceSystemServiceHideSplashScreen();
  ps4Log("[lime-ps4] sceSystemServiceHideSplashScreen: 0x%08x\n", (uint32_t)splash);
  ps4Milestone("splash hidden (0x%08x)", (uint32_t)splash);

  PS4Window *window = new PS4Window(app, s_renderWidth, s_renderHeight, flags);
  ps4Milestone("window created: %dx%d (%s)", s_renderWidth, s_renderHeight,
               s_usePiglet ? "piglet" : "cairo");
  return window;
}
}

// hxcpp's main returns -1 on an uncaught exception (and Lime's Exec returns 0
// on Options/quit); the C runtime then calls exit() -> _Exit() -> _exit().
// libc.a leaves `_exit` undefined, so the linker binds it to libkernel_sys,
// whose retail stub ends in syscall 0. Defining `_exit` in the executable
// interposes that import for libc.a and the hxcpp runtime alike, routing
// every exit path through the shell shutdown request.
extern "C" _Noreturn void _exit(int status) {
  lime::ps4ExitCleanly(status);
}

// --- process entry and process spawning -------------------------------------
// crt1.o takes `main` through the GOT, so --wrap=main routes the C runtime
// entry point here. hxcpp's generated main stores argc/argv into
// _hxcpp_argc/_hxcpp_argv and Sys.args() walks argv[1..argc-1]: forcing
// argc=1 with argv={"eboot.bin", NULL} makes Sys.args() return an empty list
// regardless of the process argument block the PS4 kernel passed in. Log the
// received values first; the crash handler covers a bad pointer there.
//
// fork() on PS4 behaves as a child returning 0 (rfork/rfork_thread), which
// sent hxcpp's Process.cpp into its child branch: execvp failed, it printed
// "Command not found : f" (wchar_t width mismatch) and called exit(1). Refuse
// fork() with ENOSYS so callers get -1/null and the hxcpp runtime never takes
// that branch.
static char s_ps4Arg0[] = "eboot.bin";
static char *s_ps4Argv[] = {s_ps4Arg0, nullptr};

extern "C" {

int __real_main(int argc, char **argv);

int __wrap_main(int argc, char **argv) {
  char firstArg[96];
  firstArg[0] = '\0';
  if (argv != nullptr && argc > 0 && argv[0] != nullptr) {
    size_t n = 0;
    while (n + 1 < sizeof(firstArg) && argv[0][n] != '\0') {
      firstArg[n] = argv[0][n];
      n++;
    }
    firstArg[n] = '\0';
  }
  lime::ps4Log("[lime-ps4] main: received argc=%d argv=%p argv[0]=\"%s\"\n",
              argc, (void *)argv, firstArg);
  if (argv != nullptr && argc > 0) {
    const int limit = argc > 8 ? 8 : argc;
    for (int i = 0; i < limit; i++) {
      if (argv[i] == nullptr) {
        lime::ps4Log("[lime-ps4] main: received argv[%d]=NULL\n", i);
      } else {
        lime::ps4Log("[lime-ps4] main: received argv[%d]=\"%.96s\"\n", i, argv[i]);
      }
    }
  }
  const int chdirRc = chdir("/app0");
  lime::ps4Log("[lime-ps4] main: chdir(\"/app0\") -> %d (errno %d)\n",
               chdirRc, chdirRc == 0 ? 0 : errno);
  lime::ps4Milestone("main: crt argc=%d argv[0]=\"%.64s\" -> forced argc=1", argc, firstArg);
  return __real_main(1, s_ps4Argv);
}

pid_t __wrap_fork(void) {
  static int logged = 0;
  if (__atomic_exchange_n(&logged, 1, __ATOMIC_RELAXED) == 0) {
    lime::ps4Log("[lime-ps4] fork() refused on PS4 (errno ENOSYS)\n");
  }
  errno = ENOSYS;
  return -1;
}

} // extern "C"

// --- stdio redirection -------------------------------------------------------
// Haxe's trace() ends up in hxcpp's __trace(), which calls printf() and then
// fflush(stdout) on this target, and hxcpp's error paths call fprintf(stderr,
// ...). fd 1 and fd 2 have no reader inside the PS4 sandbox, so those writes
// fail with EPIPE (and raised SIGPIPE before it was ignored).
//
// Do NOT define the libc names directly: libc.a members export extra aliases
// next to the public symbol (fwrite.lo has fwrite, weak fwrite_unlocked and
// __fwritex; fputs.lo has fputs and weak fputs_unlocked). A strong definition
// here collides with whichever alias pulls the member in. Instead the link
// passes --wrap=<name> for each function (ps4/haxe/toolchain/ps4-toolchain.xml)
// and these __wrap_<name> definitions receive every call. snprintf/vsnprintf
// are untouched: this file's logging depends on them.
extern "C" {

// Provided by the linker: --wrap=X turns every reference to __real_X into the
// original libc/libc++ definition of X.
int __real_vfprintf(FILE *stream, const char *fmt, va_list args);
int __real_fputs(const char *text, FILE *stream);
int __real_fputc(int c, FILE *stream);
size_t __real_fwrite(const void *ptr, size_t size, size_t count, FILE *stream);

static int ps4DebugWrite(const char *text, int length) {
  if (text == nullptr || length <= 0) return 0;
  char chunk[1000];
  int offset = 0;
  while (offset < length) {
    int take = length - offset;
    if (take > (int)sizeof(chunk) - 1) take = (int)sizeof(chunk) - 1;
    memcpy(chunk, text + offset, (size_t)take);
    chunk[take] = '\0';
    sceKernelDebugOutText(0, chunk);
    offset += take;
  }
  return length;
}

static int ps4DebugV(const char *fmt, va_list args) {
  if (fmt == nullptr) return 0;
  char buffer[1024];
  const int length = vsnprintf(buffer, sizeof(buffer), fmt, args);
  if (length <= 0) return length;
  const int clamped = length < (int)sizeof(buffer) ? length : (int)sizeof(buffer) - 1;
  return ps4DebugWrite(buffer, clamped);
}

// Only stdout/stderr are dead in the sandbox. A real file stream (Lime's
// File::Write uses fwrite, libc++ streams may pass any FILE*) must keep going
// to libc through __real_*; the console streams are the ones redirected to
// klog. This check also keeps musl's vsnprintf safe: it implements formatting
// by calling vfprintf() on a stack FILE* whose write callback fills the user
// buffer, so that stream fails the check and reaches __real_vfprintf instead
// of recursing back into ps4DebugV.
static bool ps4IsConsoleStream(FILE *stream) {
  return stream != nullptr && (stream == stdout || stream == stderr);
}

int __wrap_printf(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  const int length = ps4DebugV(fmt, args);
  va_end(args);
  return length;
}

int __wrap_vprintf(const char *fmt, va_list args) { return ps4DebugV(fmt, args); }

int __wrap_fprintf(FILE *stream, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  int length;
  if (ps4IsConsoleStream(stream)) {
    length = ps4DebugV(fmt, args);
  } else {
    length = __real_vfprintf(stream, fmt, args);
  }
  va_end(args);
  return length;
}

int __wrap_vfprintf(FILE *stream, const char *fmt, va_list args) {
  if (ps4IsConsoleStream(stream)) return ps4DebugV(fmt, args);
  return __real_vfprintf(stream, fmt, args);
}

int __wrap_fputs(const char *text, FILE *stream) {
  if (!ps4IsConsoleStream(stream)) return __real_fputs(text, stream);
  if (text == nullptr) return 0;
  size_t length = 0;
  while (text[length] != '\0') length++;
  return ps4DebugWrite(text, (int)length);
}

int __wrap_puts(const char *text) {
  if (text == nullptr) return 0;
  size_t length = 0;
  while (text[length] != '\0') length++;
  ps4DebugWrite(text, (int)length);
  ps4DebugWrite("\n", 1);
  return (int)length + 1;
}

int __wrap_fputc(int c, FILE *stream) {
  if (!ps4IsConsoleStream(stream)) return __real_fputc(c, stream);
  const char text[2] = {(char)c, '\0'};
  ps4DebugWrite(text, 1);
  return (unsigned char)c;
}

int __wrap_putchar(int c) {
  const char text[2] = {(char)c, '\0'};
  ps4DebugWrite(text, 1);
  return (unsigned char)c;
}

size_t __wrap_fwrite(const void *ptr, size_t size, size_t count, FILE *stream) {
  if (!ps4IsConsoleStream(stream)) return __real_fwrite(ptr, size, count, stream);
  if (ptr == nullptr || size == 0 || count == 0) return 0;
  const size_t bytes = size * count;
  const int length = bytes > 0x7fffffffu ? 0x7fffffff : (int)bytes;
  return ps4DebugWrite((const char *)ptr, length) > 0 ? bytes / size : 0;
}

void __wrap_perror(const char *prefix) {
  if (prefix != nullptr && prefix[0] != '\0') {
    ps4DebugWrite(prefix, (int)strlen(prefix));
    ps4DebugWrite(": ", 2);
  }
  const char *message = strerror(errno);
  if (message != nullptr) {
    ps4DebugWrite(message, (int)strlen(message));
    ps4DebugWrite("\n", 1);
  }
}

} // extern "C"
