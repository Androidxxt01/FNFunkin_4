// PS4 audio backend:
// - Keeps decoder stubs only for formats not enabled in Build.xml (e.g. Opus,
//   or all decoders on minimal builds like ps4/flixel that do not set LIME_OGG
//   / LIME_DR_LIBS).
// - When LIME_OPENAL is defined, implements the OpenAL C API used by Lime's
//   OpenALBindings.cpp on top of a stereo 48 kHz S16 software mixer thread
//   feeding libSceAudioOut.
#include <media/decoders/FlacDecoder.h>
#include <media/decoders/MP3Decoder.h>
#include <media/decoders/OggDecoder.h>
#include <media/decoders/OpusDecoder.h>
#include <media/decoders/WavDecoder.h>

namespace lime
{

#define PS4_DECODER(NAME) \
	NAME##Decoder::~NAME##Decoder() {} \
	bool NAME##Decoder::Open(Resource *) { return false; } \
	size_t NAME##Decoder::Decode(void *, size_t, AudioFormat) { return 0; } \
	bool NAME##Decoder::Rewind() { return false; } \
	bool NAME##Decoder::Seek(int64_t) { return false; } \
	bool NAME##Decoder::CanSeek() { return false; } \
	int64_t NAME##Decoder::Tell() { return 0; } \
	int64_t NAME##Decoder::Total() { return 0; }

#ifndef LIME_OGG
	PS4_DECODER(Ogg)
#endif
#ifndef LIME_OPUS
	PS4_DECODER(Opus)
#endif
#ifndef LIME_DR_LIBS
	PS4_DECODER(Flac)
	PS4_DECODER(MP3)
	PS4_DECODER(Wav)
#endif

} // namespace lime

#ifdef LIME_OPENAL

#include <stdlib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <pthread.h>

#include <atomic>
#include <memory>
#include <unordered_map>
#include <vector>

#include <orbis/AudioOut.h>
#include <orbis/UserService.h>
#include <orbis/libkernel.h>

#include "AL/al.h"
#include "AL/alc.h"
#include "AL/alext.h"
#include "AL/efx.h"

struct ALCdevice
{
	int unused;
};

struct ALCcontext
{
	ALCdevice *device;
};

namespace
{

constexpr int kOutSampleRate = 48000;
constexpr size_t kOutFrames = 512; // ~10.67 ms per period (multiple of 256 for SceAudioOut)
constexpr double kMaxInterpUs = 15000.0;

struct PS4ALBuffer
{
	std::vector<int16_t> samples;
	int channels = 0;
	int sampleRate = kOutSampleRate;
	size_t frameCount = 0;
};

struct PS4ALSource
{
	ALint state = AL_INITIAL;
	ALuint bufferId = 0;
	std::vector<ALuint> queue;
	size_t queueProcessed = 0;
	double samplePos = 0.0;
	float gain = 1.0f;
	float pitch = 1.0f;
	float pos[3] = {0.0f, 0.0f, 0.0f};
	bool looping = false;
	uint64_t lastMixTimeUs = 0;
};

pthread_once_t g_mutexOnce = PTHREAD_ONCE_INIT;
pthread_mutex_t g_audioMutex;
bool g_mutexReady = false;

std::unordered_map<ALuint, std::shared_ptr<PS4ALBuffer>> g_buffers;
std::unordered_map<ALuint, PS4ALSource> g_sources;

ALuint g_nextBufferId = 1;
ALuint g_nextSourceId = 1;
ALuint g_nextDummyId = 1;
float g_listenerGain = 1.0f;

int32_t g_portHandle = -1;
bool g_threadStarted = false;
std::atomic<bool> g_running{false};
std::atomic<bool> g_paused{false};
pthread_t g_audioThread;

ALCdevice *g_device = nullptr;
ALCcontext *g_context = nullptr;
ALCcontext *g_currentContext = nullptr;

void ps4AudioLog(const char *fmt, ...)
{
	char buf[384];
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);
	if (n > 0)
	{
		sceKernelDebugOutText(0, buf);
	}
}

void initAudioMutexOnce()
{
	if (pthread_mutex_init(&g_audioMutex, nullptr) == 0)
	{
		g_mutexReady = true;
	}
}

void ensureAudioMutex()
{
	pthread_once(&g_mutexOnce, initAudioMutexOnce);
}

void lockAudio()
{
	ensureAudioMutex();
	if (g_mutexReady)
	{
		pthread_mutex_lock(&g_audioMutex);
	}
}

void unlockAudio()
{
	if (g_mutexReady)
	{
		pthread_mutex_unlock(&g_audioMutex);
	}
}

std::shared_ptr<PS4ALBuffer> getActiveBufferLocked(const PS4ALSource &src)
{
	ALuint id = 0;
	if (src.queue.empty())
	{
		id = src.bufferId;
	}
	else if (src.queueProcessed < src.queue.size())
	{
		id = src.queue[src.queueProcessed];
	}
	if (id == 0)
	{
		return nullptr;
	}
	auto it = g_buffers.find(id);
	if (it == g_buffers.end())
	{
		return nullptr;
	}
	return it->second;
}

bool sourceHasPlayableBufferLocked(const PS4ALSource &src)
{
	auto buf = getActiveBufferLocked(src);
	return buf && buf->frameCount > 0 && buf->sampleRate > 0 && buf->channels > 0;
}

double getSourceSecOffsetLocked(const PS4ALSource &src, bool allowInterp)
{
	if (src.queue.empty())
	{
		if (src.bufferId == 0) return 0.0;
		auto it = g_buffers.find(src.bufferId);
		if (it == g_buffers.end() || !it->second || it->second->sampleRate <= 0) return 0.0;
		const auto &buf = it->second;
		double frames = src.samplePos;
		if (allowInterp && g_portHandle > 0 && !g_paused.load(std::memory_order_acquire) &&
		    src.state == AL_PLAYING && src.lastMixTimeUs != 0)
		{
			uint64_t nowUs = sceKernelGetProcessTime();
			if (nowUs > src.lastMixTimeUs)
			{
				double dtUs = (double)(nowUs - src.lastMixTimeUs);
				if (dtUs > kMaxInterpUs) dtUs = kMaxInterpUs;
				double p = src.pitch > 0.001f ? (double)src.pitch : 1.0;
				frames += (dtUs / 1000000.0) * (double)buf->sampleRate * p;
			}
		}
		if (frames < 0.0) frames = 0.0;
		if (frames > (double)buf->frameCount) frames = (double)buf->frameCount;
		return frames / (double)buf->sampleRate;
	}

	double sec = 0.0;
	for (size_t i = 0; i < src.queueProcessed && i < src.queue.size(); i++)
	{
		auto it = g_buffers.find(src.queue[i]);
		if (it != g_buffers.end() && it->second && it->second->sampleRate > 0)
		{
			sec += (double)it->second->frameCount / (double)it->second->sampleRate;
		}
	}
	auto cur = getActiveBufferLocked(src);
	if (cur && cur->sampleRate > 0)
	{
		double frames = src.samplePos;
		if (allowInterp && g_portHandle > 0 && !g_paused.load(std::memory_order_acquire) &&
		    src.state == AL_PLAYING && src.lastMixTimeUs != 0)
		{
			uint64_t nowUs = sceKernelGetProcessTime();
			if (nowUs > src.lastMixTimeUs)
			{
				double dtUs = (double)(nowUs - src.lastMixTimeUs);
				if (dtUs > kMaxInterpUs) dtUs = kMaxInterpUs;
				double p = src.pitch > 0.001f ? (double)src.pitch : 1.0;
				frames += (dtUs / 1000000.0) * (double)cur->sampleRate * p;
			}
		}
		if (frames < 0.0) frames = 0.0;
		if (frames > (double)cur->frameCount) frames = (double)cur->frameCount;
		sec += frames / (double)cur->sampleRate;
	}
	return sec;
}

void setSourceSecOffsetLocked(PS4ALSource &src, double sec)
{
	if (sec < 0.0) sec = 0.0;
	if (src.queue.empty())
	{
		if (src.bufferId != 0)
		{
			auto it = g_buffers.find(src.bufferId);
			if (it != g_buffers.end() && it->second && it->second->sampleRate > 0)
			{
				double dur = (double)it->second->frameCount / (double)it->second->sampleRate;
				if (sec > dur) sec = dur;
				src.samplePos = sec * (double)it->second->sampleRate;
			}
			else
			{
				src.samplePos = 0.0;
			}
		}
		else
		{
			src.samplePos = 0.0;
		}
		src.lastMixTimeUs = sceKernelGetProcessTime();
		return;
	}

	double remaining = sec;
	size_t idx = 0;
	while (idx < src.queue.size())
	{
		auto it = g_buffers.find(src.queue[idx]);
		if (it == g_buffers.end() || !it->second || it->second->sampleRate <= 0)
		{
			idx++;
			continue;
		}
		double dur = (double)it->second->frameCount / (double)it->second->sampleRate;
		if (remaining < dur)
		{
			src.queueProcessed = idx;
			src.samplePos = remaining * (double)it->second->sampleRate;
			src.lastMixTimeUs = sceKernelGetProcessTime();
			return;
		}
		remaining -= dur;
		idx++;
	}
	src.queueProcessed = src.queue.size();
	src.samplePos = 0.0;
	src.lastMixTimeUs = sceKernelGetProcessTime();
}

void *audioMixThread(void *)
{
	int16_t outBuf[2][kOutFrames * 2];
	float mixBuf[kOutFrames * 2];
	int bufIdx = 0;
	bool loggedOutError = false;

	while (g_running.load(std::memory_order_acquire))
	{
		if (g_paused.load(std::memory_order_acquire) || g_portHandle <= 0)
		{
			sceKernelUsleep(10000);
			continue;
		}

		memset(mixBuf, 0, sizeof(mixBuf));

		lockAudio();
		const uint64_t nowUs = sceKernelGetProcessTime();
		const float masterGain = g_listenerGain;

		for (auto &kv : g_sources)
		{
			PS4ALSource &src = kv.second;
			if (src.state != AL_PLAYING) continue;

			std::shared_ptr<PS4ALBuffer> buf = getActiveBufferLocked(src);
			if (!buf || buf->frameCount == 0 || buf->sampleRate <= 0 || buf->channels <= 0)
			{
				src.state = AL_STOPPED;
				continue;
			}

			const double pitch = src.pitch > 0.001f ? (double)src.pitch : 1.0;
			double step = ((double)buf->sampleRate / (double)kOutSampleRate) * pitch;

			float totalGain = src.gain * masterGain;
			if (totalGain < 0.0f) totalGain = 0.0f;
			float pan = src.pos[0];
			if (pan < -1.0f) pan = -1.0f;
			else if (pan > 1.0f) pan = 1.0f;
			const float gainL = totalGain * (pan > 0.0f ? (1.0f - pan) : 1.0f);
			const float gainR = totalGain * (pan < 0.0f ? (1.0f + pan) : 1.0f);

			const bool hasQueue = !src.queue.empty();

			for (size_t i = 0; i < kOutFrames; i++)
			{
				while (src.samplePos >= (double)buf->frameCount)
				{
					if (!hasQueue)
					{
						if (src.looping)
						{
							src.samplePos = fmod(src.samplePos, (double)buf->frameCount);
							if (src.samplePos < 0.0) src.samplePos = 0.0;
							break;
						}
						else
						{
							src.samplePos = (double)buf->frameCount;
							src.state = AL_STOPPED;
							buf = nullptr;
							break;
						}
					}
					else
					{
						src.samplePos -= (double)buf->frameCount;
						src.queueProcessed++;
						if (src.queueProcessed >= src.queue.size())
						{
							src.samplePos = 0.0;
							src.state = AL_STOPPED;
							buf = nullptr;
							break;
						}
						buf = getActiveBufferLocked(src);
						if (!buf || buf->frameCount == 0 || buf->sampleRate <= 0 || buf->channels <= 0)
						{
							src.samplePos = 0.0;
							src.state = AL_STOPPED;
							buf = nullptr;
							break;
						}
						step = ((double)buf->sampleRate / (double)kOutSampleRate) * pitch;
					}
				}
				if (!buf) break;

				size_t idx = (size_t)src.samplePos;
				if (idx >= buf->frameCount) idx = buf->frameCount - 1;
				size_t idx1 = (idx + 1 < buf->frameCount) ? (idx + 1) : ((src.looping && !hasQueue) ? 0 : idx);
				const float frac = (float)(src.samplePos - (double)idx);

				float l = 0.0f;
				float r = 0.0f;
				if (buf->channels == 1)
				{
					float s0 = (float)buf->samples[idx] * (1.0f / 32768.0f);
					float s1 = (float)buf->samples[idx1] * (1.0f / 32768.0f);
					float s = s0 + (s1 - s0) * frac;
					l = s;
					r = s;
				}
				else
				{
					float l0 = (float)buf->samples[idx * 2] * (1.0f / 32768.0f);
					float r0 = (float)buf->samples[idx * 2 + 1] * (1.0f / 32768.0f);
					float l1 = (float)buf->samples[idx1 * 2] * (1.0f / 32768.0f);
					float r1 = (float)buf->samples[idx1 * 2 + 1] * (1.0f / 32768.0f);
					l = l0 + (l1 - l0) * frac;
					r = r0 + (r1 - r0) * frac;
				}

				mixBuf[i * 2] += l * gainL;
				mixBuf[i * 2 + 1] += r * gainR;
				src.samplePos += step;
			}

			src.lastMixTimeUs = nowUs;
		}
		unlockAudio();

		int16_t *out = outBuf[bufIdx];
		for (size_t j = 0; j < kOutFrames * 2; j++)
		{
			float v = mixBuf[j];
			if (v > 1.0f) v = 1.0f;
			else if (v < -1.0f) v = -1.0f;
			out[j] = (int16_t)(v * 32767.0f);
		}

		int32_t outRc = sceAudioOutOutput(g_portHandle, out);
		if (outRc < 0)
		{
			if (!loggedOutError)
			{
				loggedOutError = true;
				ps4AudioLog("[lime-ps4] sceAudioOutOutput failed: 0x%08x\n", (uint32_t)outRc);
			}
			sceKernelUsleep(10000);
		}

		bufIdx ^= 1;
	}

	return nullptr;
}

int16_t floatToS16(float s)
{
	if (s > 1.0f) s = 1.0f;
	else if (s < -1.0f) s = -1.0f;
	return (int16_t)(s * 32767.0f);
}

} // namespace

extern "C" {

// --- ALC functions ----------------------------------------------------------

ALC_API ALCdevice* ALC_APIENTRY alcOpenDevice(const ALCchar *) ALC_API_NOEXCEPT
{
	ensureAudioMutex();
	if (g_device != nullptr)
	{
		return g_device;
	}

	int32_t initRc = sceAudioOutInit();
	ps4AudioLog("[lime-ps4] sceAudioOutInit -> 0x%08x\n", (uint32_t)initRc);

	g_portHandle = sceAudioOutOpen(
		ORBIS_USER_SERVICE_USER_ID_SYSTEM,
		ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
		0,
		(uint32_t)kOutFrames,
		(uint32_t)kOutSampleRate,
		ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);

	if (g_portHandle <= 0)
	{
		int32_t sysRc = g_portHandle;
		OrbisUserServiceUserId uid = -1;
		int32_t uidRc = sceUserServiceGetInitialUser(&uid);
		if (uidRc == 0 && uid >= 0)
		{
			g_portHandle = sceAudioOutOpen(
				uid,
				ORBIS_AUDIO_OUT_PORT_TYPE_MAIN,
				0,
				(uint32_t)kOutFrames,
				(uint32_t)kOutSampleRate,
				ORBIS_AUDIO_OUT_PARAM_FORMAT_S16_STEREO);
		}
		ps4AudioLog("[lime-ps4] sceAudioOutOpen system=0x%08x uid=%d(0x%08x) -> handle=%d\n",
		            (uint32_t)sysRc, (int)uid, (uint32_t)uidRc, (int)g_portHandle);
	}
	else
	{
		ps4AudioLog("[lime-ps4] sceAudioOutOpen -> handle=%d (48kHz S16 stereo, %u frames)\n",
		            (int)g_portHandle, (unsigned)kOutFrames);
	}

	g_device = (ALCdevice *)calloc(1, sizeof(ALCdevice));
	if (g_device && g_portHandle > 0)
	{
		g_paused.store(false, std::memory_order_release);
		g_running.store(true, std::memory_order_release);
		if (pthread_create(&g_audioThread, nullptr, audioMixThread, nullptr) == 0)
		{
			g_threadStarted = true;
			ps4AudioLog("[lime-ps4] audio mixer thread started\n");
		}
		else
		{
			g_running.store(false, std::memory_order_release);
			ps4AudioLog("[lime-ps4] audio mixer pthread_create failed\n");
		}
	}

	return g_device;
}

ALC_API ALCboolean ALC_APIENTRY alcCloseDevice(ALCdevice *device) ALC_API_NOEXCEPT
{
	if (!device || device != g_device)
	{
		return ALC_FALSE;
	}

	if (g_threadStarted)
	{
		g_running.store(false, std::memory_order_release);
		pthread_join(g_audioThread, nullptr);
		g_threadStarted = false;
	}

	if (g_portHandle > 0)
	{
		sceAudioOutOutput(g_portHandle, nullptr);
		sceAudioOutClose(g_portHandle);
		g_portHandle = -1;
	}

	lockAudio();
	g_sources.clear();
	g_buffers.clear();
	unlockAudio();

	if (g_currentContext && g_currentContext->device == device)
	{
		g_currentContext = nullptr;
	}
	free(g_device);
	g_device = nullptr;
	return ALC_TRUE;
}

ALC_API ALCcontext* ALC_APIENTRY alcCreateContext(ALCdevice *device, const ALCint *) ALC_API_NOEXCEPT
{
	if (!device) return nullptr;
	if (!g_context)
	{
		g_context = (ALCcontext *)calloc(1, sizeof(ALCcontext));
	}
	if (g_context)
	{
		g_context->device = device;
	}
	return g_context;
}

ALC_API ALCboolean ALC_APIENTRY alcMakeContextCurrent(ALCcontext *context) ALC_API_NOEXCEPT
{
	g_currentContext = context;
	return ALC_TRUE;
}

ALC_API void ALC_APIENTRY alcProcessContext(ALCcontext *) ALC_API_NOEXCEPT
{
	g_paused.store(false, std::memory_order_release);
}

ALC_API void ALC_APIENTRY alcSuspendContext(ALCcontext *) ALC_API_NOEXCEPT
{
	g_paused.store(true, std::memory_order_release);
}

ALC_API void ALC_APIENTRY alcDestroyContext(ALCcontext *context) ALC_API_NOEXCEPT
{
	if (!context) return;
	if (g_currentContext == context) g_currentContext = nullptr;
	if (g_context == context)
	{
		free(g_context);
		g_context = nullptr;
	}
}

ALC_API ALCcontext* ALC_APIENTRY alcGetCurrentContext(void) ALC_API_NOEXCEPT
{
	return g_currentContext;
}

ALC_API ALCdevice* ALC_APIENTRY alcGetContextsDevice(ALCcontext *context) ALC_API_NOEXCEPT
{
	return context ? context->device : nullptr;
}

ALC_API ALCenum ALC_APIENTRY alcGetError(ALCdevice *) ALC_API_NOEXCEPT
{
	return ALC_NO_ERROR;
}

ALC_API ALCboolean ALC_APIENTRY alcIsExtensionPresent(ALCdevice *, const ALCchar *) ALC_API_NOEXCEPT
{
	return ALC_FALSE;
}

ALC_API const ALCchar* ALC_APIENTRY alcGetString(ALCdevice *, ALCenum param) ALC_API_NOEXCEPT
{
	switch (param)
	{
		case ALC_DEFAULT_DEVICE_SPECIFIER:
			return "PS4 AudioOut";
		case ALC_DEVICE_SPECIFIER:
			return "PS4 AudioOut\0";
		case ALC_CAPTURE_DEFAULT_DEVICE_SPECIFIER:
			return "";
		case ALC_CAPTURE_DEVICE_SPECIFIER:
			return "\0";
		case ALC_EXTENSIONS:
			return "";
		default:
			return "";
	}
}

ALC_API void ALC_APIENTRY alcGetIntegerv(ALCdevice *, ALCenum param, ALCsizei size, ALCint *values) ALC_API_NOEXCEPT
{
	if (!values || size <= 0) return;
	switch (param)
	{
		case ALC_MAJOR_VERSION:
			values[0] = 1;
			break;
		case ALC_MINOR_VERSION:
			values[0] = 1;
			break;
		case ALC_FREQUENCY:
			values[0] = kOutSampleRate;
			break;
		case ALC_REFRESH:
			values[0] = kOutSampleRate / (ALCint)kOutFrames;
			break;
		case ALC_SYNC:
			values[0] = ALC_FALSE;
			break;
		case ALC_MONO_SOURCES:
			values[0] = 255;
			break;
		case ALC_STEREO_SOURCES:
			values[0] = 255;
			break;
		case ALC_ATTRIBUTES_SIZE:
			values[0] = 1;
			break;
		case ALC_ALL_ATTRIBUTES:
			values[0] = 0;
			break;
		case ALC_CAPTURE_SAMPLES:
			values[0] = 0;
			break;
		default:
			values[0] = 0;
			break;
	}
}

ALC_API void ALC_APIENTRY alcDevicePauseSOFT(ALCdevice *) ALC_API_NOEXCEPT
{
	g_paused.store(true, std::memory_order_release);
}

ALC_API void ALC_APIENTRY alcDeviceResumeSOFT(ALCdevice *) ALC_API_NOEXCEPT
{
	g_paused.store(false, std::memory_order_release);
}

void ALC_APIENTRY alcEventCallbackSOFT(ALCEVENTPROCTYPESOFT, void *) ALC_API_NOEXCEPT {}

ALCboolean ALC_APIENTRY alcEventControlSOFT(ALCsizei, const ALCenum *, ALCboolean) ALC_API_NOEXCEPT
{
	return ALC_FALSE;
}

ALCboolean ALC_APIENTRY alcReopenDeviceSOFT(ALCdevice *, const ALCchar *, const ALCint *) ALC_API_NOEXCEPT
{
	return ALC_TRUE;
}

ALC_API ALCdevice* ALC_APIENTRY alcCaptureOpenDevice(const ALCchar *, ALCuint, ALCenum, ALCsizei) ALC_API_NOEXCEPT
{
	return nullptr;
}

ALC_API ALCboolean ALC_APIENTRY alcCaptureCloseDevice(ALCdevice *) ALC_API_NOEXCEPT
{
	return ALC_FALSE;
}

ALC_API void ALC_APIENTRY alcCaptureStart(ALCdevice *) ALC_API_NOEXCEPT {}
ALC_API void ALC_APIENTRY alcCaptureStop(ALCdevice *) ALC_API_NOEXCEPT {}
ALC_API void ALC_APIENTRY alcCaptureSamples(ALCdevice *, ALCvoid *, ALCsizei) ALC_API_NOEXCEPT {}

// --- AL global / state functions --------------------------------------------

AL_API void AL_APIENTRY alEnable(ALenum) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alDisable(ALenum) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsEnabled(ALenum) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alDistanceModel(ALenum) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alDopplerFactor(ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alDopplerVelocity(ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alSpeedOfSound(ALfloat) AL_API_NOEXCEPT {}

AL_API ALenum AL_APIENTRY alGetError(void) AL_API_NOEXCEPT
{
	return AL_NO_ERROR;
}

AL_API const ALchar* AL_APIENTRY alGetString(ALenum param) AL_API_NOEXCEPT
{
	switch (param)
	{
		case AL_VENDOR:
			return "FNFunkin PS4";
		case AL_VERSION:
			return "1.1";
		case AL_RENDERER:
			return "SceAudioOut Software Mixer";
		case AL_EXTENSIONS:
			return "AL_EXT_FLOAT32 AL_SOFT_source_latency";
		default:
			return "";
	}
}

AL_API ALboolean AL_APIENTRY alIsExtensionPresent(const ALchar *extname) AL_API_NOEXCEPT
{
	if (!extname) return AL_FALSE;
	if (strcmp(extname, "AL_EXT_FLOAT32") == 0) return AL_TRUE;
	if (strcmp(extname, "AL_SOFT_source_latency") == 0) return AL_TRUE;
	return AL_FALSE;
}

AL_API void* AL_APIENTRY alGetProcAddress(const ALchar *) AL_API_NOEXCEPT { return nullptr; }
AL_API ALenum AL_APIENTRY alGetEnumValue(const ALchar *) AL_API_NOEXCEPT { return 0; }

AL_API ALboolean AL_APIENTRY alGetBoolean(ALenum) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alGetBooleanv(ALenum, ALboolean *values) AL_API_NOEXCEPT { if (values) values[0] = AL_FALSE; }
AL_API ALint AL_APIENTRY alGetInteger(ALenum) AL_API_NOEXCEPT { return 0; }
AL_API void AL_APIENTRY alGetIntegerv(ALenum, ALint *values) AL_API_NOEXCEPT { if (values) values[0] = 0; }
AL_API ALfloat AL_APIENTRY alGetFloat(ALenum) AL_API_NOEXCEPT { return 0.0f; }
AL_API void AL_APIENTRY alGetFloatv(ALenum, ALfloat *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0f; }
AL_API ALdouble AL_APIENTRY alGetDouble(ALenum) AL_API_NOEXCEPT { return 0.0; }
AL_API void AL_APIENTRY alGetDoublev(ALenum, ALdouble *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0; }

// --- Listener functions -----------------------------------------------------

AL_API void AL_APIENTRY alListenerf(ALenum param, ALfloat value) AL_API_NOEXCEPT
{
	if (param == AL_GAIN)
	{
		lockAudio();
		g_listenerGain = value < 0.0f ? 0.0f : value;
		unlockAudio();
	}
}

AL_API void AL_APIENTRY alListener3f(ALenum, ALfloat, ALfloat, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListenerfv(ALenum, const ALfloat *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListeneri(ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListener3i(ALenum, ALint, ALint, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alListeneriv(ALenum, const ALint *) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alGetListenerf(ALenum param, ALfloat *value) AL_API_NOEXCEPT
{
	if (!value) return;
	if (param == AL_GAIN)
	{
		lockAudio();
		*value = g_listenerGain;
		unlockAudio();
	}
	else
	{
		*value = 0.0f;
	}
}

AL_API void AL_APIENTRY alGetListener3f(ALenum, ALfloat *v1, ALfloat *v2, ALfloat *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0.0f;
	if (v2) *v2 = 0.0f;
	if (v3) *v3 = 0.0f;
}

AL_API void AL_APIENTRY alGetListenerfv(ALenum, ALfloat *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0f; }
AL_API void AL_APIENTRY alGetListeneri(ALenum, ALint *value) AL_API_NOEXCEPT { if (value) *value = 0; }

AL_API void AL_APIENTRY alGetListener3i(ALenum, ALint *v1, ALint *v2, ALint *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0;
	if (v2) *v2 = 0;
	if (v3) *v3 = 0;
}

AL_API void AL_APIENTRY alGetListeneriv(ALenum, ALint *values) AL_API_NOEXCEPT { if (values) values[0] = 0; }

// --- Buffer functions -------------------------------------------------------

AL_API void AL_APIENTRY alGenBuffers(ALsizei n, ALuint *buffers) AL_API_NOEXCEPT
{
	if (n <= 0 || !buffers) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++)
	{
		ALuint id = g_nextBufferId++;
		if (id == 0) id = g_nextBufferId++;
		g_buffers[id] = std::make_shared<PS4ALBuffer>();
		buffers[i] = id;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alDeleteBuffers(ALsizei n, const ALuint *buffers) AL_API_NOEXCEPT
{
	if (n <= 0 || !buffers) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++)
	{
		if (buffers[i] != 0) g_buffers.erase(buffers[i]);
	}
	unlockAudio();
}

AL_API ALboolean AL_APIENTRY alIsBuffer(ALuint buffer) AL_API_NOEXCEPT
{
	lockAudio();
	ALboolean ok = (buffer != 0 && g_buffers.find(buffer) != g_buffers.end()) ? AL_TRUE : AL_FALSE;
	unlockAudio();
	return ok;
}

AL_API void AL_APIENTRY alBufferData(ALuint buffer, ALenum format, const ALvoid *data, ALsizei size, ALsizei samplerate) AL_API_NOEXCEPT
{
	if (buffer == 0 || samplerate <= 0 || size < 0) return;

	auto buf = std::make_shared<PS4ALBuffer>();
	buf->sampleRate = samplerate;

	if (data && size > 0)
	{
		switch (format)
		{
			case AL_FORMAT_MONO16:
			{
				size_t count = (size_t)size / 2;
				buf->channels = 1;
				buf->frameCount = count;
				buf->samples.resize(count);
				memcpy(buf->samples.data(), data, count * 2);
				break;
			}
			case AL_FORMAT_STEREO16:
			{
				size_t frames = (size_t)size / 4;
				buf->channels = 2;
				buf->frameCount = frames;
				buf->samples.resize(frames * 2);
				memcpy(buf->samples.data(), data, frames * 4);
				break;
			}
			case AL_FORMAT_MONO_FLOAT32:
			{
				size_t count = (size_t)size / 4;
				const float *src = (const float *)data;
				buf->channels = 1;
				buf->frameCount = count;
				buf->samples.resize(count);
				for (size_t i = 0; i < count; i++) buf->samples[i] = floatToS16(src[i]);
				break;
			}
			case AL_FORMAT_STEREO_FLOAT32:
			{
				size_t frames = (size_t)size / 8;
				const float *src = (const float *)data;
				buf->channels = 2;
				buf->frameCount = frames;
				buf->samples.resize(frames * 2);
				for (size_t i = 0; i < frames * 2; i++) buf->samples[i] = floatToS16(src[i]);
				break;
			}
			case AL_FORMAT_MONO8:
			{
				size_t count = (size_t)size;
				const uint8_t *src = (const uint8_t *)data;
				buf->channels = 1;
				buf->frameCount = count;
				buf->samples.resize(count);
				for (size_t i = 0; i < count; i++) buf->samples[i] = (int16_t)(((int)src[i] - 128) * 256);
				break;
			}
			case AL_FORMAT_STEREO8:
			{
				size_t frames = (size_t)size / 2;
				const uint8_t *src = (const uint8_t *)data;
				buf->channels = 2;
				buf->frameCount = frames;
				buf->samples.resize(frames * 2);
				for (size_t i = 0; i < frames * 2; i++) buf->samples[i] = (int16_t)(((int)src[i] - 128) * 256);
				break;
			}
			default:
				break;
		}
	}

	lockAudio();
	g_buffers[buffer] = std::move(buf);
	unlockAudio();
}

AL_API void AL_APIENTRY alBufferf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBuffer3f(ALuint, ALenum, ALfloat, ALfloat, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBufferfv(ALuint, ALenum, const ALfloat *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBufferi(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBuffer3i(ALuint, ALenum, ALint, ALint, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alBufferiv(ALuint, ALenum, const ALint *) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alGetBufferf(ALuint, ALenum, ALfloat *value) AL_API_NOEXCEPT { if (value) *value = 0.0f; }

AL_API void AL_APIENTRY alGetBuffer3f(ALuint, ALenum, ALfloat *v1, ALfloat *v2, ALfloat *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0.0f;
	if (v2) *v2 = 0.0f;
	if (v3) *v3 = 0.0f;
}

AL_API void AL_APIENTRY alGetBufferfv(ALuint, ALenum, ALfloat *values) AL_API_NOEXCEPT { if (values) values[0] = 0.0f; }

AL_API void AL_APIENTRY alGetBufferi(ALuint buffer, ALenum param, ALint *value) AL_API_NOEXCEPT
{
	if (!value) return;
	lockAudio();
	auto it = g_buffers.find(buffer);
	if (it == g_buffers.end() || !it->second)
	{
		*value = 0;
		unlockAudio();
		return;
	}
	const auto &buf = it->second;
	switch (param)
	{
		case AL_FREQUENCY:
			*value = buf->sampleRate;
			break;
		case AL_BITS:
			*value = 16;
			break;
		case AL_CHANNELS:
			*value = buf->channels;
			break;
		case AL_SIZE:
			*value = (ALint)(buf->samples.size() * sizeof(int16_t));
			break;
		default:
			*value = 0;
			break;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alGetBuffer3i(ALuint, ALenum, ALint *v1, ALint *v2, ALint *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0;
	if (v2) *v2 = 0;
	if (v3) *v3 = 0;
}

AL_API void AL_APIENTRY alGetBufferiv(ALuint buffer, ALenum param, ALint *values) AL_API_NOEXCEPT
{
	alGetBufferi(buffer, param, values);
}

// --- Source functions -------------------------------------------------------

AL_API void AL_APIENTRY alGenSources(ALsizei n, ALuint *sources) AL_API_NOEXCEPT
{
	if (n <= 0 || !sources) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++)
	{
		ALuint id = g_nextSourceId++;
		if (id == 0) id = g_nextSourceId++;
		g_sources[id] = PS4ALSource{};
		sources[i] = id;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alDeleteSources(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n <= 0 || !sources) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++)
	{
		if (sources[i] != 0) g_sources.erase(sources[i]);
	}
	unlockAudio();
}

AL_API ALboolean AL_APIENTRY alIsSource(ALuint source) AL_API_NOEXCEPT
{
	lockAudio();
	ALboolean ok = (source != 0 && g_sources.find(source) != g_sources.end()) ? AL_TRUE : AL_FALSE;
	unlockAudio();
	return ok;
}

AL_API void AL_APIENTRY alSourcef(ALuint source, ALenum param, ALfloat value) AL_API_NOEXCEPT
{
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		PS4ALSource &src = it->second;
		switch (param)
		{
			case AL_GAIN:
				src.gain = value < 0.0f ? 0.0f : value;
				break;
			case AL_PITCH:
				src.pitch = value < 0.001f ? 0.001f : value;
				break;
			case AL_SEC_OFFSET:
				setSourceSecOffsetLocked(src, (double)value);
				break;
			case AL_SAMPLE_OFFSET:
				if (value < 0.0f) value = 0.0f;
				src.samplePos = (double)value;
				src.lastMixTimeUs = sceKernelGetProcessTime();
				break;
			case AL_BYTE_OFFSET:
			{
				auto buf = getActiveBufferLocked(src);
				if (buf && buf->channels > 0)
				{
					double bytesPerFrame = (double)(buf->channels * 2);
					double f = value < 0.0f ? 0.0 : (double)value / bytesPerFrame;
					if (f > (double)buf->frameCount) f = (double)buf->frameCount;
					src.samplePos = f;
				}
				src.lastMixTimeUs = sceKernelGetProcessTime();
				break;
			}
			default:
				break;
		}
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSource3f(ALuint source, ALenum param, ALfloat v1, ALfloat v2, ALfloat v3) AL_API_NOEXCEPT
{
	if (param != AL_POSITION) return;
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		it->second.pos[0] = v1;
		it->second.pos[1] = v2;
		it->second.pos[2] = v3;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSourcefv(ALuint source, ALenum param, const ALfloat *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_POSITION)
	{
		alSource3f(source, param, values[0], values[1], values[2]);
	}
	else
	{
		alSourcef(source, param, values[0]);
	}
}

AL_API void AL_APIENTRY alSourcei(ALuint source, ALenum param, ALint value) AL_API_NOEXCEPT
{
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		PS4ALSource &src = it->second;
		switch (param)
		{
			case AL_BUFFER:
				src.queue.clear();
				src.queueProcessed = 0;
				src.bufferId = (ALuint)value;
				src.samplePos = 0.0;
				if (value == 0) src.state = AL_INITIAL;
				break;
			case AL_LOOPING:
				src.looping = (value != 0);
				break;
			case AL_SAMPLE_OFFSET:
				src.samplePos = value < 0 ? 0.0 : (double)value;
				src.lastMixTimeUs = sceKernelGetProcessTime();
				break;
			case AL_BYTE_OFFSET:
			{
				auto buf = getActiveBufferLocked(src);
				if (buf && buf->channels > 0)
				{
					double bytesPerFrame = (double)(buf->channels * 2);
					double f = value < 0 ? 0.0 : (double)value / bytesPerFrame;
					if (f > (double)buf->frameCount) f = (double)buf->frameCount;
					src.samplePos = f;
				}
				src.lastMixTimeUs = sceKernelGetProcessTime();
				break;
			}
			default:
				break;
		}
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSource3i(ALuint, ALenum, ALint, ALint, ALint) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alSourceiv(ALuint source, ALenum param, const ALint *values) AL_API_NOEXCEPT
{
	if (!values) return;
	alSourcei(source, param, values[0]);
}

AL_API void AL_APIENTRY alGetSourcef(ALuint source, ALenum param, ALfloat *value) AL_API_NOEXCEPT
{
	if (!value) return;
	lockAudio();
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		*value = 0.0f;
		unlockAudio();
		return;
	}
	const PS4ALSource &src = it->second;
	switch (param)
	{
		case AL_GAIN:
			*value = src.gain;
			break;
		case AL_PITCH:
			*value = src.pitch;
			break;
		case AL_SEC_OFFSET:
			*value = (ALfloat)getSourceSecOffsetLocked(src, true);
			break;
		case AL_SAMPLE_OFFSET:
			*value = (ALfloat)src.samplePos;
			break;
		case AL_BYTE_OFFSET:
		{
			auto buf = getActiveBufferLocked(src);
			*value = buf ? (ALfloat)(src.samplePos * (double)(buf->channels * 2)) : 0.0f;
			break;
		}
		default:
			*value = 0.0f;
			break;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alGetSource3f(ALuint source, ALenum param, ALfloat *v1, ALfloat *v2, ALfloat *v3) AL_API_NOEXCEPT
{
	if (param == AL_POSITION)
	{
		lockAudio();
		auto it = g_sources.find(source);
		if (it != g_sources.end())
		{
			if (v1) *v1 = it->second.pos[0];
			if (v2) *v2 = it->second.pos[1];
			if (v3) *v3 = it->second.pos[2];
			unlockAudio();
			return;
		}
		unlockAudio();
	}
	if (v1) *v1 = 0.0f;
	if (v2) *v2 = 0.0f;
	if (v3) *v3 = 0.0f;
}

AL_API void AL_APIENTRY alGetSourcefv(ALuint source, ALenum param, ALfloat *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_POSITION)
	{
		alGetSource3f(source, param, &values[0], &values[1], &values[2]);
	}
	else
	{
		alGetSourcef(source, param, values);
	}
}

AL_API void AL_APIENTRY alGetSourcedvSOFT(ALuint source, ALenum param, ALdouble *values) AL_API_NOEXCEPT
{
	if (!values) return;
	if (param == AL_SEC_OFFSET_LATENCY_SOFT)
	{
		lockAudio();
		auto it = g_sources.find(source);
		if (it != g_sources.end())
		{
			values[0] = getSourceSecOffsetLocked(it->second, true);
		}
		else
		{
			values[0] = 0.0;
		}
		unlockAudio();
		values[1] = (double)(kOutFrames * 2) / (double)kOutSampleRate;
	}
	else
	{
		values[0] = 0.0;
	}
}

AL_API void AL_APIENTRY alGetSourcei(ALuint source, ALenum param, ALint *value) AL_API_NOEXCEPT
{
	if (!value) return;
	lockAudio();
	auto it = g_sources.find(source);
	if (it == g_sources.end())
	{
		*value = 0;
		unlockAudio();
		return;
	}
	const PS4ALSource &src = it->second;
	switch (param)
	{
		case AL_SOURCE_STATE:
			*value = src.state;
			break;
		case AL_BUFFER:
			*value = src.queue.empty() ? (ALint)src.bufferId
			                           : (src.queueProcessed < src.queue.size() ? (ALint)src.queue[src.queueProcessed] : 0);
			break;
		case AL_BUFFERS_QUEUED:
			*value = (ALint)src.queue.size();
			break;
		case AL_BUFFERS_PROCESSED:
			*value = (ALint)src.queueProcessed;
			break;
		case AL_LOOPING:
			*value = src.looping ? AL_TRUE : AL_FALSE;
			break;
		case AL_SOURCE_TYPE:
			if (!src.queue.empty()) *value = AL_STREAMING;
			else if (src.bufferId != 0) *value = AL_STATIC;
			else *value = AL_UNDETERMINED;
			break;
		case AL_SAMPLE_OFFSET:
			*value = (ALint)src.samplePos;
			break;
		case AL_BYTE_OFFSET:
		{
			auto buf = getActiveBufferLocked(src);
			*value = buf ? (ALint)(src.samplePos * (double)(buf->channels * 2)) : 0;
			break;
		}
		default:
			*value = 0;
			break;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alGetSource3i(ALuint, ALenum, ALint *v1, ALint *v2, ALint *v3) AL_API_NOEXCEPT
{
	if (v1) *v1 = 0;
	if (v2) *v2 = 0;
	if (v3) *v3 = 0;
}

AL_API void AL_APIENTRY alGetSourceiv(ALuint source, ALenum param, ALint *values) AL_API_NOEXCEPT
{
	alGetSourcei(source, param, values);
}

AL_API void AL_APIENTRY alSourcePlay(ALuint source) AL_API_NOEXCEPT
{
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		PS4ALSource &src = it->second;
		if (src.state == AL_STOPPED)
		{
			src.samplePos = 0.0;
			src.queueProcessed = 0;
		}
		if (sourceHasPlayableBufferLocked(src))
		{
			src.state = AL_PLAYING;
			src.lastMixTimeUs = sceKernelGetProcessTime();
		}
		else
		{
			src.state = AL_STOPPED;
		}
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSourcePlayv(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n <= 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourcePlay(sources[i]);
}

AL_API void AL_APIENTRY alSourcePause(ALuint source) AL_API_NOEXCEPT
{
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end() && it->second.state == AL_PLAYING)
	{
		it->second.state = AL_PAUSED;
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSourcePausev(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n <= 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourcePause(sources[i]);
}

AL_API void AL_APIENTRY alSourceStop(ALuint source) AL_API_NOEXCEPT
{
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		PS4ALSource &src = it->second;
		src.state = AL_STOPPED;
		src.samplePos = 0.0;
		src.queueProcessed = src.queue.size();
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSourceStopv(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n <= 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourceStop(sources[i]);
}

AL_API void AL_APIENTRY alSourceRewind(ALuint source) AL_API_NOEXCEPT
{
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		PS4ALSource &src = it->second;
		src.state = AL_INITIAL;
		src.samplePos = 0.0;
		src.queueProcessed = 0;
		src.lastMixTimeUs = sceKernelGetProcessTime();
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSourceRewindv(ALsizei n, const ALuint *sources) AL_API_NOEXCEPT
{
	if (n <= 0 || !sources) return;
	for (ALsizei i = 0; i < n; i++) alSourceRewind(sources[i]);
}

AL_API void AL_APIENTRY alSourceQueueBuffers(ALuint source, ALsizei nb, const ALuint *buffers) AL_API_NOEXCEPT
{
	if (nb <= 0 || !buffers) return;
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end() && it->second.bufferId == 0)
	{
		for (ALsizei i = 0; i < nb; i++)
		{
			it->second.queue.push_back(buffers[i]);
		}
	}
	unlockAudio();
}

AL_API void AL_APIENTRY alSourceUnqueueBuffers(ALuint source, ALsizei nb, ALuint *buffers) AL_API_NOEXCEPT
{
	if (nb <= 0 || !buffers) return;
	lockAudio();
	auto it = g_sources.find(source);
	if (it != g_sources.end())
	{
		PS4ALSource &src = it->second;
		ALsizei count = nb;
		if ((size_t)count > src.queueProcessed) count = (ALsizei)src.queueProcessed;
		for (ALsizei i = 0; i < count; i++)
		{
			buffers[i] = src.queue[i];
		}
		if (count > 0)
		{
			src.queue.erase(src.queue.begin(), src.queue.begin() + count);
			src.queueProcessed -= (size_t)count;
		}
	}
	unlockAudio();
}

// --- EFX no-op stubs --------------------------------------------------------

AL_API void AL_APIENTRY alGenEffects(ALsizei n, ALuint *effects) AL_API_NOEXCEPT
{
	if (n <= 0 || !effects) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++) effects[i] = g_nextDummyId++;
	unlockAudio();
}
AL_API void AL_APIENTRY alDeleteEffects(ALsizei, const ALuint *) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsEffect(ALuint) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alEffecti(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alEffectiv(ALuint, ALenum, const ALint *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alEffectf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alEffectfv(ALuint, ALenum, const ALfloat *) AL_API_NOEXCEPT {}

AL_API void AL_APIENTRY alGenFilters(ALsizei n, ALuint *filters) AL_API_NOEXCEPT
{
	if (n <= 0 || !filters) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++) filters[i] = g_nextDummyId++;
	unlockAudio();
}
AL_API void AL_APIENTRY alDeleteFilters(ALsizei, const ALuint *) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsFilter(ALuint) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alFilteri(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alFilterf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alGetFilteri(ALuint, ALenum, ALint *iValue) AL_API_NOEXCEPT { if (iValue) *iValue = 0; }

AL_API void AL_APIENTRY alGenAuxiliaryEffectSlots(ALsizei n, ALuint *slots) AL_API_NOEXCEPT
{
	if (n <= 0 || !slots) return;
	lockAudio();
	for (ALsizei i = 0; i < n; i++) slots[i] = g_nextDummyId++;
	unlockAudio();
}
AL_API void AL_APIENTRY alDeleteAuxiliaryEffectSlots(ALsizei, const ALuint *) AL_API_NOEXCEPT {}
AL_API ALboolean AL_APIENTRY alIsAuxiliaryEffectSlot(ALuint) AL_API_NOEXCEPT { return AL_FALSE; }
AL_API void AL_APIENTRY alAuxiliaryEffectSloti(ALuint, ALenum, ALint) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alAuxiliaryEffectSlotiv(ALuint, ALenum, const ALint *) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alAuxiliaryEffectSlotf(ALuint, ALenum, ALfloat) AL_API_NOEXCEPT {}
AL_API void AL_APIENTRY alAuxiliaryEffectSlotfv(ALuint, ALenum, const ALfloat *) AL_API_NOEXCEPT {}

} // extern "C"

#endif // LIME_OPENAL
