#include <sstream>
#include <iostream>
#include <orbis/libkernel.h>

#include "log.h"

// Logging
std::stringstream debugLogStream;

int main(void)
{
    int sleepSeconds = 2;

    // No buffering
    setvbuf(stdout, NULL, _IONBF, 0);

    DEBUGLOG << "Hello world! Waiting " << sleepSeconds << " seconds!";
    sceKernelUsleep(sleepSeconds * 1000000);
    DEBUGLOG << "Done. Infinitely looping...";

    for (;;) {}
}
