#pragma once

#include <cstdio>
#include <sstream>
#include <iostream>

// Minimal logging helper taken from the OpenOrbis toolchain hello_world sample
// (samples/_common/log.h). It lets the sample code stay unchanged while keeping
// this project self-contained.
extern std::stringstream debugLogStream;

class Log
{
public:
	Log(const std::string &funcName)
	{
		debugLogStream << funcName << ": ";
	}

	template <class T>
	Log &operator<<(const T &v)
	{
		debugLogStream << v;
		return *this;
	}

	~Log()
	{
		debugLogStream << std::endl;
		printf("%s", debugLogStream.str().c_str());

		// Clear the stream
		debugLogStream.str("");
	}
};

#define DEBUGLOG Log(__FUNCTION__)
