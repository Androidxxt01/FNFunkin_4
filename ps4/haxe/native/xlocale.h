#pragma once
// The PS4 (FreeBSD/musl-style) libc does not ship a separate <xlocale.h>.
// hxcpp's Sys.cpp includes it on non-glibc POSIX targets; everything it needs
// is already declared by <locale.h>.
#include <locale.h>
