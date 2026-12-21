// language: C++, file: PS4ThreadAtexit.cpp, target: PS4 (OpenOrbis)
// libc++abi's __cxa_thread_atexit() forwards to glibc's
// __cxa_thread_atexit_impl(), which PS4 libc does not export. The clang
// codegen for hxcpp's thread_local ThreadInfoHolder (src/hx/Thread.cpp)
// pulls that object in. Emulate glibc's per-thread destructor list with a
// pthread key: the key's destructor is the thread-exit hook, entries are
// pushed in registration order and run last-in first-out.

#include <pthread.h>
#include <stdlib.h>

namespace {

struct ThreadAtexitEntry {
    void (*dtor)(void *);
    void *obj;
    ThreadAtexitEntry *next;
};

pthread_key_t g_key;
pthread_once_t g_key_once = PTHREAD_ONCE_INIT;
int g_key_status = 0;

void run_thread_atexit(void *value)
{
    // Clear the slot before running destructors: registering another
    // thread_local from inside a destructor must land in a fresh list.
    pthread_setspecific(g_key, nullptr);

    auto *entry = static_cast<ThreadAtexitEntry *>(value);
    while (entry != nullptr) {
        ThreadAtexitEntry *next = entry->next;
        entry->dtor(entry->obj);
        free(entry);
        entry = next;
    }
}

void make_key()
{
    g_key_status = pthread_key_create(&g_key, run_thread_atexit);
}

}  // namespace

extern "C" __attribute__((visibility("default"))) int __cxa_thread_atexit_impl(
    void (*dtor)(void *), void *obj, void *dso_symbol)
{
    (void)dso_symbol;

    if (pthread_once(&g_key_once, make_key) != 0 || g_key_status != 0) {
        return -1;
    }

    auto *entry = static_cast<ThreadAtexitEntry *>(malloc(sizeof(ThreadAtexitEntry)));
    if (entry == nullptr) {
        return -1;
    }
    entry->dtor = dtor;
    entry->obj = obj;
    entry->next = static_cast<ThreadAtexitEntry *>(pthread_getspecific(g_key));
    if (pthread_setspecific(g_key, entry) != 0) {
        free(entry);
        return -1;
    }
    return 0;
}
