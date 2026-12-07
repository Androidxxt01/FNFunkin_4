// OpenOrbis' musl headers use 32-bit pthread attribute placeholders, while
// the PS4 libkernel pthread ABI reads/writes pointer-sized opaque attributes.
// Match that ABI before pthread.h asks musl's bits/alltypes.h to define them.
#ifndef __DEFINED_pthread_mutexattr_t
typedef void *pthread_mutexattr_t;
#define __DEFINED_pthread_mutexattr_t
#endif

#ifndef __DEFINED_pthread_condattr_t
typedef void *pthread_condattr_t;
#define __DEFINED_pthread_condattr_t
#endif

#ifndef __DEFINED_pthread_barrierattr_t
typedef void *pthread_barrierattr_t;
#define __DEFINED_pthread_barrierattr_t
#endif

#ifndef __DEFINED_pthread_spinlock_t
typedef unsigned long pthread_spinlock_t;
#define __DEFINED_pthread_spinlock_t
#endif

