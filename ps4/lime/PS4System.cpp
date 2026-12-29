#include <system/System.h>
#include <system/Clipboard.h>
#include <system/Mutex.h>
#include <ui/Cursor.h>
#include <ui/Gamepad.h>
#include <ui/Joystick.h>
#include <ui/Touch.h>
#include <ui/FileDialog.h>
#include <ui/KeyCode.h>
#include <utils/File.h>
#include <system/DisplayMode.h>
#include <math/Rectangle.h>
#include <orbis/libkernel.h>
#include <pthread.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" int32_t sceSystemServiceGetStatus(void *status);

namespace lime {
struct PS4SystemServiceStatus {
  int32_t eventNum;
  uint8_t isSystemUiOverlaid;
  uint8_t isInBackgroundExecution;
  uint8_t isCpuMode7CpuNormal;
  uint8_t isGameLiveStreamingOnAir;
  uint8_t isOutOfVrPlayArea;
  uint8_t reserved[256];
};

bool PS4IsInBackground() {
  PS4SystemServiceStatus st{};
  const int32_t rc = sceSystemServiceGetStatus(&st);
  if (rc != 0) {
    static bool logged = false;
    if (!logged) {
      logged = true;
      char buf[128];
      int n = snprintf(buf, sizeof(buf), "[lime-ps4] sceSystemServiceGetStatus failed: 0x%08x\n", (uint32_t)rc);
      if (n > 0) sceKernelDebugOutText(0, buf);
    }
    return false;
  }
  return st.isInBackgroundExecution != 0;
}

struct FileState { FILE *file; unsigned char *buf; size_t len; size_t pos; };
File::File(const char *path,const char *mode) {
  FILE *f = path ? fopen(path,mode) : nullptr;
  if (!f && path && path[0] != '/') {
    char full[1024];
    int n = snprintf(full, sizeof(full), "/app0/%s", path);
    if (n > 0 && (size_t)n < sizeof(full)) {
      f = fopen(full, mode);
    } else if (n >= (int)sizeof(full)) {
      char *dyn = (char *)malloc((size_t)n + 1);
      if (dyn) {
        if (snprintf(dyn, (size_t)n + 1, "/app0/%s", path) == n) {
          f = fopen(dyn, mode);
        }
        free(dyn);
      }
    }
  }
  handle = f ? new FileState{f, nullptr, 0, 0} : nullptr;
}
File::File(Bytes *b) {
  if (!b) { handle = nullptr; return; }
  if (b->length <= 0) { handle = new FileState{nullptr, nullptr, 0, 0}; return; }
  if (!b->b) { handle = nullptr; return; }
  unsigned char *copy = (unsigned char *)malloc((size_t)b->length);
  if (!copy) { handle = nullptr; return; }
  memcpy(copy, b->b, (size_t)b->length);
  handle = new FileState{nullptr, copy, (size_t)b->length, 0};
}
bool File::Close() { if(!handle)return false; auto*s=(FileState*)handle; if(s->file)fclose(s->file); if(s->buf)free(s->buf); delete s; handle=nullptr; return true; }
bool File::Flush() { auto*s=(FileState*)handle; return s&&s->file&&fflush(s->file)==0; }
size_t File::Read(void*p,size_t n) { auto*s=(FileState*)handle; if(!s)return 0; if(s->file)return fread(p,1,n,s->file); if(!s->buf||s->pos>=s->len)return 0; size_t left=s->len-s->pos, take=n<left?n:left; memcpy(p,s->buf+s->pos,take); s->pos+=take; return take; }
int64_t File::Seek(int64_t n,int w) { auto*s=(FileState*)handle; if(!s)return -1; if(s->file){if(fseeko(s->file,n,w))return -1; return ftello(s->file);} int64_t base=w==SEEK_SET?0:w==SEEK_CUR?(int64_t)s->pos:(int64_t)s->len; int64_t p=base+n; if(p<0)return -1; if(p>(int64_t)s->len)p=(int64_t)s->len; s->pos=(size_t)p; return p; }
int64_t File::Tell() { auto*s=(FileState*)handle; return !s?-1:s->file?ftello(s->file):(int64_t)s->pos; }
size_t File::Write(const void*p,size_t n) { auto*s=(FileState*)handle; return s&&s->file?fwrite(p,1,n,s->file):0; }

Mutex::Mutex(){auto*m=(pthread_mutex_t*)malloc(sizeof(pthread_mutex_t)); if(m&&pthread_mutex_init(m,nullptr)==0)mutex=m;else{free(m);mutex=nullptr;}}
Mutex::~Mutex(){if(mutex){pthread_mutex_destroy((pthread_mutex_t*)mutex);free(mutex);}}
void Mutex::Lock()const{if(mutex)pthread_mutex_lock((pthread_mutex_t*)mutex);}
bool Mutex::TryLock()const{return mutex&&pthread_mutex_trylock((pthread_mutex_t*)mutex)==0;}
void Mutex::Unlock()const{if(mutex)pthread_mutex_unlock((pthread_mutex_t*)mutex);}

const char *PS4GetStorageDirectory();
void PS4SyncSaveData();

char *System::GetDeviceModel(){return strdup("PlayStation 4");} char *System::GetDeviceVendor(){return strdup("Sony");}
char *System::GetPlatformLabel(){return strdup("PlayStation 4");} char *System::GetPlatformName(){return strdup("ps4");} char *System::GetPlatformVersion(){return strdup("1");}
bool System::GetAllowScreenTimeout(){return false;} bool System::SetAllowScreenTimeout(bool allow){return allow;}
char *System::GetDirectory(SystemDirectory t,const char*,const char*){return strdup(t==APPLICATION?"/app0/":PS4GetStorageDirectory());}
int System::GetNumDisplays(){return 1;}
void *System::GetDisplay(int id){if(id>0)return alloc_null();value d=alloc_empty_object();alloc_field(d,val_id("name"),alloc_string("PS4"));alloc_field(d,val_id("bounds"),Rectangle(0,0,1920,1080).Value());alloc_field(d,val_id("safeArea"),Rectangle(0,0,1920,1080).Value());alloc_field(d,val_id("dpi"),alloc_float(96));alloc_field(d,val_id("orientation"),alloc_int(0));DisplayMode m(1920,1080,RGBA32,60);alloc_field(d,val_id("currentMode"),(value)m.Value());value modes=alloc_array(1);val_array_set_i(modes,0,(value)m.Value());alloc_field(d,val_id("supportedModes"),modes);return d;}
int System::GetFirstGyroscopeSensorId(){return -1;} int System::GetFirstAccelerometerSensorId(){return -1;}
double System::GetTimer(){return (double)sceKernelGetProcessTime()*1000.0;}
SystemTheme System::GetTheme(){return UNKNOWN;} void System::OpenFile(const char*){} void System::OpenURL(const char*,const char*){}
const char *System::GetHint(const char*){return nullptr;}
void System::SetHint(const char *name,const char *){if(name&&strcmp(name,"ps4_sync_save")==0)PS4SyncSaveData();}
void System::GCEnterBlocking(){gc_enter_blocking();} void System::GCExitBlocking(){gc_exit_blocking();} void System::GCTryEnterBlocking(){gc_try_blocking();} void System::GCTryExitBlocking(){gc_try_unblocking();}

char *Clipboard::GetText(){return nullptr;} bool Clipboard::HasText(){return false;} bool Clipboard::SetText(const char*){return false;}
void *Cursor::GetSystemCursor(SystemCursor){return nullptr;}
value Touch::GetDevices(){return alloc_array(0);} const char *Touch::GetDeviceName(int){return "";} int Touch::GetDeviceType(int){return 0;}
void FileDialog::OpenDirectory(Window*,const char*,std::function<void(const char *const*,int,int)> cb,const char*,bool){if(cb)cb(nullptr,0,-1);}
void FileDialog::OpenFile(Window*,const char*,std::function<void(const char *const*,int,int)> cb,const char**,const char**,int,const char*,bool){if(cb)cb(nullptr,0,-1);}
void FileDialog::SaveFile(Window*,const char*,std::function<void(const char *const*,int,int)> cb,const char**,const char**,int,const char*){if(cb)cb(nullptr,0,-1);}
bool Gamepad::Connect(int id){return id==0;} bool Gamepad::Disconnect(int id){return id==0;} int Gamepad::GetInstanceID(int id){return id==0?0:-1;} void Gamepad::AddMapping(const char*){} char *Gamepad::GetDeviceGUID(int id){return id==0?strdup("030000004c050000c405000000010000"):nullptr;} const char *Gamepad::GetDeviceName(int){return "DualShock 4";} void Gamepad::Rumble(int,double,double,int){} void Gamepad::SetLED(int,int,int,int){}
bool Joystick::Connect(int){return false;} bool Joystick::Disconnect(int){return false;} int Joystick::GetInstanceID(int){return -1;} char *Joystick::GetDeviceGUID(int){return nullptr;} const char *Joystick::GetDeviceName(int){return "DualShock 4";} int Joystick::GetNumAxes(int){return 0;} int Joystick::GetNumButtons(int){return 0;} int Joystick::GetNumHats(int){return 0;} void Joystick::Rumble(int,double,double,int){} void Joystick::SetLED(int,int,int,int){}
int32_t KeyCode::FromScanCode(int32_t c){switch(c){case 79:return 0x4000004f;case 80:return 0x40000050;case 81:return 0x40000051;case 82:return 0x40000052;case 40:return 13;case 41:return 27;default:return c>=4&&c<=29?('a'+c-4):c;}}
int32_t KeyCode::ToScanCode(int32_t c){switch(c){case 0x4000004f:return 79;case 0x40000050:return 80;case 0x40000051:return 81;case 0x40000052:return 82;default:return c;}}
}
