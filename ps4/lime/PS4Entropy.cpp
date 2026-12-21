// language: C++, file: PS4Entropy.cpp, target: PS4 (OpenOrbis)
// Hardware entropy source for mbedtls on PS4.
//
// OpenOrbis libc's getrandom()/getentropy() are stubs returning -1/ENOSYS and
// the PS4 sandbox provides no /dev/urandom. The real CSPRNG is libSceRandom:
// load ORBIS_SYSMODULE_RANDOM and call sceRandomGetRandomNumber() in chunks
// of at most 64 bytes (the per-call SCE_RANDOM_MAX_SIZE limit).

#include <orbis/Sysmodule.h>

#include <stddef.h>

// mbedtls/include/mbedtls/entropy.h (mbedtls 2.28.2)
#define MBEDTLS_ERR_ENTROPY_SOURCE_FAILED -0x003C

// orbis/Random.h drops the parameters; the actual ABI is
// int sceRandomGetRandomNumber(void *buffer, size_t length) and 0 is success.
extern "C" int sceRandomGetRandomNumber(void *buffer, size_t length);

namespace {

constexpr size_t kRandomMaxRequest = 64;

int load_random_module()
{
    if (sceSysmoduleIsLoaded(ORBIS_SYSMODULE_RANDOM) == 0) {
        return 0;
    }
    const int rc = sceSysmoduleLoadModule(ORBIS_SYSMODULE_RANDOM);
    if (rc == 0 || sceSysmoduleIsLoaded(ORBIS_SYSMODULE_RANDOM) == 0) {
        return 0;
    }
    return rc;
}

}  // namespace

extern "C" int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len,
                                     size_t *olen)
{
    (void)data;

    if (olen == nullptr) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }
    *olen = 0;

    // Thread-safe one-time module load. If libSceRandom cannot be loaded the
    // poll fails closed, so TLS never falls back to weak entropy.
    static const int module_status = load_random_module();
    if (module_status != 0) {
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    }

    while (*olen < len) {
        const size_t remaining = len - *olen;
        const size_t chunk = remaining < kRandomMaxRequest ? remaining : kRandomMaxRequest;
        if (sceRandomGetRandomNumber(output + *olen, chunk) != 0) {
            return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        }
        *olen += chunk;
    }

    return 0;
}
